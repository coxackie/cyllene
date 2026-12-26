#include "comm.h"
#include "kernel.h"

#include <errno.h>
#include <poll.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>

struct CyHandler {
    CylleneCommFunc func;
    gpointer data;
    GDestroyNotify destroy;
};

static void handler_free(gpointer data)
{
    CyHandler *handler = data;
    if (handler->destroy)
        handler->destroy(handler->data);
}

void cy_comms_set_handler(CyComms *c, CylleneCommFunc func, gpointer data, GDestroyNotify destroy)
{
    CyHandler *old = c->handler;
    c->handler = NULL;
    if (func) {
        c->handler = g_rc_box_new(CyHandler);
        *c->handler = (CyHandler){ func, data, destroy };
    }
    /* Odd generations have a handler. Replacement must also invalidate any
     * delivery already read for the previous handler. */
    g_atomic_int_add(&c->generation, (old != NULL) == (func != NULL) ? 2 : 1);
    if (old)
        g_rc_box_release_full(old, handler_free);
}

void cy_comms_clear(CyComms *c)
{
    g_weak_ref_clear(&c->session);
    g_object_unref(c->stop);
    g_mutex_clear(&c->lock);
    g_free(c->request);
    for (guint i = 0; i < G_N_ELEMENTS(c->recent); i++)
        g_free(c->recent[i]);
    close(c->ack_fd);
}

/* Called on the startup context. A handler may remove itself in its callback. */
gboolean cy_comms_deliver(CyComms *c, const CyCommDelivery *d)
{
    g_autoptr(CylleneSession) session = g_weak_ref_get(&c->session);
    if (!session || g_cancellable_is_cancelled(c->stop) ||
        d->generation != g_atomic_int_get(&c->generation))
        return FALSE;
    const CyMessage *m = d->message;
    if (d->error || m->loss) {
        g_autoptr(GError) loss = d->error ? NULL :
            g_error_new_literal(G_IO_ERROR, G_IO_ERROR_INVALID_DATA, m->loss);
        g_signal_emit_by_name(session, "comm-error", d->request, d->error ? d->error : loss);
        return FALSE;
    }
    if (!c->handler)
        return FALSE;
    CylleneCommEvent event = {
        .type = cy_string(m->header, "msg_type"), .session = cy_string(m->parent, "session"),
        .request = cy_string(m->parent, "msg_id"), .header_json = m->header_json,
        .parent_json = m->parent_json, .metadata_json = m->metadata_json,
        .content_json = m->content_json, .buffers = m->buffers, .n_buffers = m->n_buffers,
    };
    CyHandler *handler = g_rc_box_acquire(c->handler);
    gboolean consumed = handler->func(&event, handler->data);
    g_rc_box_release_full(handler, handler_free);
    return consumed && !g_str_equal(event.type, "status");
}

typedef struct {
    CyComms *comms;
    const CyCommDelivery *delivery;
    gboolean dispatched;
} Passive;

static gboolean dispatch_passive(gpointer data)
{
    Passive *p = data;
    p->dispatched = TRUE;
    cy_comms_deliver(p->comms, p->delivery);
    return G_SOURCE_REMOVE;
}

static void acknowledge_passive(gpointer data)
{
    Passive *p = data;
    cy_delivery_ack(p->comms);
}

void cy_delivery_ack(CyComms *c)
{
    while (eventfd_write(c->ack_fd, 1) < 0 && errno == EINTR) {}
}

static void withdraw(GCancellable *stop, gpointer source)
{
    (void)stop;
    g_source_destroy(source);
}

/* Outside execution there is no request batch. Use the same single-flight
 * rule: do not read another message until the source's destroy notifier has
 * released this one. Watch the child even if the owner stops iterating. */
void cy_comms_forward(CyComms *c, const CyCommDelivery *delivery)
{
    cy_comms_forward_until(c, delivery, G_MAXINT64, c->stop, NULL);
}

gboolean cy_comms_forward_until(CyComms *c, const CyCommDelivery *delivery, gint64 deadline,
                                GCancellable *cancel, GError **error)
{
    Passive p = { .comms = c, .delivery = delivery };
    g_autoptr(GSource) source = g_idle_source_new();
    g_source_set_callback(source, dispatch_passive, &p, acknowledge_passive);
    g_source_attach(source, c->owner);
    cy_delivery_wait(c, source, deadline, cancel, error);
    return p.dispatched;
}

/* A destroy notification releases the borrowed data only after an in-flight
 * callback returns. Always take the acknowledgement, including on withdrawal. */
gboolean cy_delivery_wait(CyComms *c, GSource *source, gint64 deadline, GCancellable *cancel, GError **error)
{
    gulong id = g_cancellable_connect(c->stop, G_CALLBACK(withdraw), source, NULL);
    gulong cancel_id = cancel && cancel != c->stop ?
        g_cancellable_connect(cancel, G_CALLBACK(withdraw), source, NULL) : 0;
    struct pollfd fds[] = { { c->ack_fd, POLLIN, 0 }, { c->process->pidfd, POLLIN, 0 } };
    int rc;
    do {
        rc = poll(fds, G_N_ELEMENTS(fds), deadline == G_MAXINT64 ? -1 : cy_remaining_ms(deadline));
    } while ((rc < 0 && errno == EINTR) || (rc == 0 && g_get_monotonic_time() < deadline));
    int code = errno;
    if (rc <= 0 || fds[1].revents)
        g_source_destroy(source);
    eventfd_t ack;
    while (eventfd_read(c->ack_fd, &ack) < 0 && errno == EINTR) {}
    if (cancel_id)
        g_cancellable_disconnect(cancel, cancel_id);
    if (id)
        g_cancellable_disconnect(c->stop, id);
    if (g_cancellable_set_error_if_cancelled(cancel, error) ||
        g_cancellable_set_error_if_cancelled(c->stop, error))
        return FALSE;
    if (rc < 0)
        g_set_error(error, G_IO_ERROR, g_io_error_from_errno(code), "Waiting for delivery: %s", g_strerror(code));
    else if (fds[1].revents) {
        /* Without an error sink leave the status for the next kernel poll. */
        if (error && c->process->pid && (fds[1].revents & POLLIN))
            cy_process_unexpected_exit(c->process, error);
        else
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CLOSED, "Kernel unavailable during delivery");
    }
    else if (g_get_monotonic_time() >= deadline)
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT, "Kernel delivery timed out");
    else
        return TRUE;
    return FALSE;
}

static gboolean comm_type(const char *type)
{
    return type && (g_str_equal(type, "comm_open") || g_str_equal(type, "comm_msg") ||
                    g_str_equal(type, "comm_close"));
}

static gboolean output_type(const char *type)
{
    return g_str_equal(type, "stream") || g_str_equal(type, "error") ||
           g_str_equal(type, "display_data") || g_str_equal(type, "execute_result") ||
           g_str_equal(type, "update_display_data") || g_str_equal(type, "clear_output");
}

static void retire_locked(CyComms *c)
{
    c->deadline = 0;
    g_clear_pointer(&c->request, g_free);
    c->interrupt = FALSE;
    c->state = CYLLENE_COMM_READY;
    if (!c->closed)
        c->busy = c->interrupted = FALSE;
}

void cy_comms_reset(CyComms *c)
{
    g_autoptr(GMutexLocker) locker = g_mutex_locker_new(&c->lock);
    retire_locked(c);
}

/* Run can recover from missing idle, but cannot race an interrupt accepted
 * for a busy callback. Once issued, only idle or shutdown ends that wait. */
gboolean cy_comms_expire(CyComms *c)
{
    g_autoptr(GMutexLocker) locker = g_mutex_locker_new(&c->lock);
    if (c->busy && c->interrupt)
        return FALSE;
    retire_locked(c);
    return TRUE;
}

void cy_comms_close(CyComms *c)
{
    /* A failed Run can leave a live callback in front of it. Shutdown still
     * needs the worker's busy/interrupted flags to stop it before draining. */
    g_autoptr(GMutexLocker) locker = g_mutex_locker_new(&c->lock);
    c->closed = TRUE;
    retire_locked(c);
}

void cy_comms_route(CyComms *c, const CyMessage *m, const char *session,
                    const char *execution, CyCommDelivery *delivery)
{
    gint generation = g_atomic_int_get(&c->generation);
    const char *type = cy_string(m->header, "msg_type");
    if (!m->loss && !comm_type(type)) {
        const char *id = cy_string(m->parent, "msg_id");
        if (!type || !id || g_strcmp0(session, cy_string(m->parent, "session")))
            return;
        gboolean run = g_strcmp0(id, execution) == 0;
        if (!run && !g_strv_contains((const char *const *)c->recent, id))
            return;
        if (g_str_equal(type, "status")) {
            const char *state = cy_string(m->content, "execution_state");
            gboolean busy = g_strcmp0(state, "busy") == 0;
            gboolean idle = g_strcmp0(state, "idle") == 0;
            if (c->deadline && g_str_equal(id, c->request)) {
                if (idle) {
                    cy_comms_reset(c);
                } else if (busy) {
                    c->busy = TRUE;
                    g_mutex_lock(&c->lock);
                    if (c->state == CYLLENE_COMM_PENDING)
                        c->state = CYLLENE_COMM_BUSY;
                    g_mutex_unlock(&c->lock);
                }
            }
        } else if (!output_type(type)) {
            return;
        }
    }
    if (generation & 1)
        *delivery = (CyCommDelivery){ .message = m, .generation = generation };
}

static void report_error(CyComms *c, GError *error, gint64 deadline, GCancellable *cancel)
{
    CyCommDelivery d = { .request = c->request, .error = error,
                         .generation = g_atomic_int_get(&c->generation) };
    cy_comms_forward_until(c, &d, deadline, cancel, NULL);
}

gboolean cy_comms_tick(CyComms *c, CylleneKernel *kernel, gint64 deadline, GCancellable *cancel,
                       GError **failure)
{
    if (!c->deadline || g_cancellable_is_cancelled(c->stop))
        return TRUE;
    if (g_get_monotonic_time() >= c->deadline) {
        c->deadline = G_MAXINT64;
        g_mutex_lock(&c->lock);
        c->state = CYLLENE_COMM_TIMED_OUT;
        g_mutex_unlock(&c->lock);
        g_autoptr(GError) error = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
            "No idle for comm request; interrupt a busy callback, run a cell or restart");
        report_error(c, error, deadline, cancel);
    }
    g_mutex_lock(&c->lock);
    gboolean interrupt = c->interrupt && c->busy && !c->interrupted;
    g_mutex_unlock(&c->lock);
    if (interrupt && !g_cancellable_is_cancelled(c->stop)) {
        c->interrupted = TRUE;
        g_autoptr(GError) error = NULL;
        gint64 until = MIN(deadline, g_get_monotonic_time() + G_TIME_SPAN_SECOND);
        if (!cy_kernel_interrupt(kernel, until, cancel, &error)) {
            report_error(c, error, deadline, cancel);
            /* A control request without a confirmed reply may still land
             * after the callback's idle. Do not reuse this session. */
            g_propagate_error(failure, g_steal_pointer(&error));
            return FALSE;
        }
    }
    return TRUE;
}

typedef struct {
    char *type, *content, *metadata;
    GBytes **buffers;
    gsize n_buffers;
    guint timeout_ms;
    gint generation;
} Send;

static void send_free(gpointer data)
{
    Send *send = data;
    g_free(send->type);
    g_free(send->content);
    g_free(send->metadata);
    for (gsize i = 0; i < send->n_buffers; i++)
        g_bytes_unref(send->buffers[i]);
    g_free(send->buffers);
    g_free(send);
}

char *cy_comms_prepare(CyComms *c, GTask *task, const char *type, const char *content,
                       const char *metadata, GBytes *const *buffers, gsize n_buffers,
                       guint timeout_ms, GError **error)
{
    if (!metadata)
        metadata = "{}";
    /* Leave room for the generated header, delimiter and signature. Check
     * before retaining anything, including lengths supplied by the caller. */
    gsize remaining = CY_MAX_BYTES - 1024;
    if (!comm_type(type) || !content || (n_buffers && !buffers) || n_buffers > CY_MAX_BUFFERS)
        goto invalid;
    for (gsize i = 0; i < n_buffers; i++) {
        if (!buffers[i] || g_bytes_get_size(buffers[i]) > remaining)
            goto invalid;
        remaining -= g_bytes_get_size(buffers[i]);
    }
    gsize length = strnlen(content, remaining + 1);
    if (length > remaining)
        goto invalid;
    remaining -= length;
    if (strnlen(metadata, remaining + 1) > remaining)
        goto invalid;
    Send *send = g_new0(Send, 1);
    send->generation = g_atomic_int_get(&c->generation);
    send->type = g_strdup(type);
    send->metadata = g_strdup(metadata);
    send->content = g_strdup(content);
    send->n_buffers = n_buffers;
    send->buffers = g_new(GBytes *, n_buffers);
    for (gsize i = 0; i < n_buffers; i++)
        send->buffers[i] = g_bytes_ref(buffers[i]);
    send->timeout_ms = timeout_ms ? timeout_ms : 10000;
    g_task_set_task_data(task, send, send_free);
    /* The worker may have retired the gate while we copied the payload. */
    g_mutex_lock(&c->lock);
    if (c->closed) {
        g_mutex_unlock(&c->lock);
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CLOSED, "Session is closed");
        return NULL;
    }
    char *id = g_uuid_string_random();
    c->state = CYLLENE_COMM_PENDING;
    c->request = g_strdup(id);
    g_mutex_unlock(&c->lock);
    return id;

invalid:
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Invalid or oversized comm request");
    return NULL;
}

gboolean cy_comms_send(CyComms *c, GTask *task, const gint *executions, GError **error)
{
    Send *send = g_task_get_task_data(task);
    g_autoptr(JsonObject) content = cy_parse_object(send->content);
    g_autoptr(JsonObject) metadata = cy_parse_object(send->metadata);
    const char *id = cy_string(content, "comm_id");
    const char *target = cy_string(content, "target_name");
    if (!metadata || !id || !*id || (g_str_equal(send->type, "comm_open") && (!target || !*target))) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "Expected JSON objects, comm_id and (on open) target_name");
        return FALSE;
    }
    /* A Run may have arrived while validating a large payload. */
    if (g_atomic_int_get(executions) || send->generation != g_atomic_int_get(&c->generation) ||
        g_cancellable_is_cancelled(c->stop)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Comm send superseded");
        return FALSE;
    }
    if (!cy_wire_send_full(c->wire, CY_SHELL, c->request, send->type, "{}", send->content,
                           send->metadata, send->buffers, send->n_buffers, error))
        return FALSE;
    g_free(c->recent[c->next]);
    c->recent[c->next] = g_strdup(c->request);
    c->next = (c->next + 1) % (G_N_ELEMENTS(c->recent) - 1);
    c->deadline = g_get_monotonic_time() + (gint64)send->timeout_ms * 1000;
    return TRUE;
}
