#include "kernel.h"

#include "editor.h"
#include "pending.h"
#include "process.h"
#include "wire.h"

#include <errno.h>
#include <string.h>
#include <sys/eventfd.h>
#include <zmq.h>

struct _CylleneKernel {
    CyProcess process;
    CyWire wire;
    CyComms *comms;
    CyInputRun *input;  /* Active interactive execution only; never during drain. */
    guint turn, serviced;
    gint observations;
    CylleneKernelInfo info;
    char *active_id;
    CyPending pending;
    gboolean ready;
    gint disconnected;
};

gboolean cy_kernel_disconnected(const CylleneKernel *kernel)
{
    return g_atomic_int_get(&kernel->disconnected);
}

void cy_kernel_disconnect(CylleneKernel *kernel)
{
    g_atomic_int_set(&kernel->disconnected, TRUE);
    if (kernel->comms)
        cy_comms_close(kernel->comms);
}

static gint64 after_ms(guint ms)
{
    return g_get_monotonic_time() + (gint64)ms * 1000;
}

gboolean cy_pending_accept(CyPending *p, CyChannel channel, const CylleneEvent *event)
{
    if (!event->type || g_strcmp0(p->session, event->session) != 0 ||
        g_strcmp0(p->request, event->request) != 0)
        return FALSE;
    if (channel == CY_SHELL && g_str_equal(event->type, p->reply_type)) {
        if (p->replied)
            return FALSE;
        if (!event->content && (g_str_equal(event->type, "execute_reply") ||
                                g_str_equal(event->type, "kernel_info_reply"))) {
            p->invalid = TRUE;
            return FALSE;
        }
        p->replied = TRUE;
        p->ok = g_strcmp0(cy_string(event->content, "status"), "ok") == 0;
    } else if (channel == CY_IOPUB) {
        if (g_str_equal(event->type, p->reply_type))
            return FALSE;
        if (g_str_equal(event->type, "status")) {
            if (!event->content) {
                p->invalid = TRUE;
                return FALSE;
            }
            const char *state = cy_string(event->content, "execution_state");
            p->busy |= g_strcmp0(state, "busy") == 0;
            p->idle |= g_strcmp0(state, "idle") == 0;
        }
    } else {
        return FALSE;
    }
    return TRUE;
}

static gboolean invalid_status(GError **error)
{
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Truncated kernel status");
    return FALSE;
}

void cy_kernel_attach(CylleneKernel *k, CyComms *comms)
{
    k->comms = comms;
    comms->process = &k->process;
    comms->wire = &k->wire;
}

/* All session IOPub reads, including read-ahead, pass here before filtering.
 * A rejected multipart is a single loss notification, never a partial event. */
static gboolean receive_message(CylleneKernel *k, CyChannel channel, CyMessage *m,
                                 CyCommDelivery *delivery, GError **error)
{
    gboolean ok = cy_wire_receive(&k->wire, channel, m, error);
    if (channel != CY_IOPUB || m->reserved || !k->comms ||
        (!cy_comms_subscribed(k->comms) && !k->comms->deadline))
        return ok;
    if (!ok) {
        if (!cy_comms_subscribed(k->comms) || !error ||
            !g_error_matches(*error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA))
            return FALSE;
        g_clear_error(error);
        m->loss = "Invalid JSON in signed IOPub message";
    }
    if (cy_comms_subscribed(k->comms) && !m->loss &&
        (!m->metadata || !cy_string(m->header, "msg_type")))
        m->loss = "Invalid IOPub header or metadata";
    if (m->loss)
        cy_message_clear(m);
    cy_comms_route(k->comms, m, k->wire.session, k->active_id, delivery);
    /* Keep the parent for execution matching, but never deliver a partial status. */
    if (delivery->message && !m->loss && !m->content)
        m->loss = "Truncated kernel status";
    return TRUE;
}

/* The eventfd is a wakeup, not a queue length: dismissed queries can disappear. */
static void drain_wake(int fd)
{
    eventfd_t count;
    while (eventfd_read(fd, &count) < 0 && errno == EINTR) {}
}
gboolean cy_kernel_wait_for_command(CylleneKernel *k, int wake_fd, GError **error)
{
    CyComms *c = k->comms;
    if (k->process.pid && !cy_comms_tick(c, k, G_MAXINT64, c->stop, error))
        return FALSE;
    /* A dismissed idle query may already have reaped the child. */
    if (!k->process.pid || cy_kernel_disconnected(k)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CLOSED, "Kernel exited unexpectedly");
        return FALSE;
    }
    zmq_pollitem_t items[] = {
        { NULL, wake_fd, ZMQ_POLLIN, 0 },
        { NULL, k->process.pidfd, ZMQ_POLLIN, 0 },
        { k->wire.sockets[CY_STDIN], 0, ZMQ_POLLIN, 0 },
        { k->wire.sockets[CY_IOPUB], 0, ZMQ_POLLIN, 0 },
    };
    int count = cy_comms_subscribed(c) || c->deadline ? 4 : 3;
    int rc;
    do {
        int timeout = c->deadline && c->deadline != G_MAXINT64 ? cy_remaining_ms(c->deadline) : -1;
        rc = zmq_poll(items, count, timeout);
    } while (rc < 0 && zmq_errno() == EINTR);
    if (rc < 0) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "Waiting for kernel: %s", zmq_strerror(zmq_errno()));
        return FALSE;
    }
    if (items[0].revents) {
        drain_wake(wake_fd);
    } else if (items[1].revents) {
        cy_process_unexpected_exit(&k->process, error);
        return FALSE;
    } else if (items[2].revents || items[3].revents) {
        if (items[2].revents) {
            g_auto(CyMessage) stale = {0};
            if (!cy_wire_receive(&k->wire, CY_STDIN, &stale, error))
                return FALSE;
        }
        if (!items[3].revents)
            return TRUE;
        g_auto(CyMessage) message = {0};
        CyCommDelivery d = {0};
        if (!receive_message(k, CY_IOPUB, &message, &d, error))
            return FALSE;
        if (d.message) {
            /* A pidfd wake during delivery must beat any queued comm send.
             * Stop, on the other hand, has its own shutdown command. */
            g_autoptr(GError) failure = NULL;
            cy_comms_forward_until(c, &d, G_MAXINT64, c->stop, &failure);
            if (failure && !g_error_matches(failure, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
                g_propagate_error(error, g_steal_pointer(&failure));
                return FALSE;
            }
        }
    }
    return TRUE;
}

typedef enum { INPUT, RESPONSE, INTERRUPT, EXPIRED, FAILED, WOKEN } PollResult;

/* Watch the process and both cancellation tokens alongside the sockets. A
 * silent kernel must not prevent cancellation or require periodic wakeups. */
static PollResult poll_input(CylleneKernel *k, gboolean control, gint64 deadline,
                             GCancellable *cancel, GCancellable *interrupt,
                             CyChannel *channel, GError **error)
{
    if (g_cancellable_set_error_if_cancelled(cancel, error))
        return FAILED;
    if (g_get_monotonic_time() >= deadline)
        return EXPIRED;
    /* Unlike poll(2), zmq_poll doesn't promise to ignore negative fds. */
    zmq_pollitem_t items[8] = {
        { NULL, k->process.pidfd, ZMQ_POLLIN, 0 },
        { k->wire.sockets[control ? CY_CONTROL : CY_SHELL], 0, ZMQ_POLLIN, 0 },
        { k->wire.sockets[CY_IOPUB], 0, ZMQ_POLLIN, 0 },
        { k->wire.sockets[CY_STDIN], 0, ZMQ_POLLIN, 0 },
    };
    int count = control ? 2 : 4;
    int response = count;
    if (!control && k->input)
        items[count++] = (zmq_pollitem_t){ NULL, k->input->box->fd, ZMQ_POLLIN, 0 };
    int comm = count;
    if (!control && k->comms && k->comms->deadline)
        items[count++] = (zmq_pollitem_t){ NULL, k->comms->wake_fd, ZMQ_POLLIN, 0 };
    int cancel_fd = cancel ? g_cancellable_get_fd(cancel) : -1;
    int interrupt_fd = interrupt ? g_cancellable_get_fd(interrupt) : -1;
    if (cancel_fd >= 0)
        items[count++] = (zmq_pollitem_t){ NULL, cancel_fd, ZMQ_POLLIN, 0 };
    if (interrupt_fd >= 0)
        items[count++] = (zmq_pollitem_t){ NULL, interrupt_fd, ZMQ_POLLIN, 0 };
    int rc, code;
    if ((cancel && cancel_fd < 0) || (interrupt && interrupt_fd < 0)) {
        rc = -1;
        code = EMFILE;
    } else {
        do {
            int timeout = deadline == G_MAXINT64 ? -1 : cy_remaining_ms(deadline);
            rc = zmq_poll(items, count, timeout);
            code = zmq_errno();
        } while ((rc < 0 && code == EINTR) || (rc == 0 && g_get_monotonic_time() < deadline));
    }
    if (cancel_fd >= 0)
        g_cancellable_release_fd(cancel);
    if (interrupt_fd >= 0)
        g_cancellable_release_fd(interrupt);
    if (rc < 0) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "Polling kernel: %s", zmq_strerror(code));
        return FAILED;
    }
    if (items[0].revents) {
        cy_process_unexpected_exit(&k->process, error);
        return FAILED;
    }
    if (g_cancellable_set_error_if_cancelled(cancel, error))
        return FAILED;
    if (g_get_monotonic_time() >= deadline)
        return EXPIRED;
    if (g_cancellable_is_cancelled(interrupt))
        return INTERRUPT;
    if (control) {
        *channel = CY_CONTROL;
        return items[1].revents ? INPUT : WOKEN;
    }
    if (k->comms && k->comms->deadline && items[comm].revents) {
        drain_wake(k->comms->wake_fd);
        return WOKEN;
    }
    /* Rotate the three channels. At a response wake, give already-readable
     * terminal/conflict traffic one turn each, not an unbounded stream. */
    static const CyChannel channels[] = { CY_SHELL, CY_IOPUB, CY_STDIN };
    gboolean responding = k->input && items[response].revents;
    if (!responding)
        k->serviced = 0;
    for (guint i = 0; i < G_N_ELEMENTS(channels); i++) {
        guint n = (k->turn + i) % G_N_ELEMENTS(channels);
        if (!items[1 + n].revents || (k->serviced & (1u << n)))
            continue;
        if (responding)
            k->serviced |= 1u << n;
        k->turn = n + 1;
        *channel = channels[n];
        return INPUT;
    }
    k->serviced = 0;
    return responding ? RESPONSE : WOKEN;
}

static PollResult wait_for_input(CylleneKernel *k, gboolean control, gint64 deadline,
                                 GCancellable *cancel, GCancellable *interrupt,
                                 CyChannel *channel, GError **error)
{
    PollResult result;
    do {
        result = poll_input(k, control, deadline, cancel, interrupt, channel, error);
    } while (result == WOKEN);
    return result;
}

static CylleneEvent event_from(const CyMessage *message)
{
    return (CylleneEvent){
        .session = cy_string(message->parent, "session"),
        .request = cy_string(message->parent, "msg_id"),
        .type = cy_string(message->header, "msg_type"),
        .content = message->content,
        .content_json = message->content_json,
    };
}

static gboolean timed_out(GError **error, const char *phase)
{
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT, "Kernel %s timed out", phase);
    return FALSE;
}

static gboolean check_budget(GCancellable *cancel, gint64 deadline, const char *phase, GError **error)
{
    if (g_cancellable_set_error_if_cancelled(cancel, error))
        return FALSE;
    return g_get_monotonic_time() < deadline || timed_out(error, phase);
}

static const char **feature_names(JsonObject *content)
{
    JsonNode *node = json_object_get_member(content, "supported_features");
    if (!node || !JSON_NODE_HOLDS_ARRAY(node))
        return NULL;
    JsonArray *array = json_node_get_array(node);
    gsize length = json_array_get_length(array);
    const char **names = g_new0(const char *, length + 1);
    guint count = 0;
    for (guint i = 0; i < length; i++) {
        JsonNode *item = json_array_get_element(array, i);
        if (json_node_get_value_type(item) == G_TYPE_STRING)
            names[count++] = json_node_get_string(item);
    }
    return names;
}

static void save_info(CylleneKernel *k, CyMessage *reply)
{
    JsonObject *content = g_steal_pointer(&reply->content);
    json_object_seal(content);
    JsonNode *node = json_object_get_member(content, "language_info");
    JsonObject *language = node && JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
    k->info = (CylleneKernelInfo){
        .protocol_version = cy_string(content, "protocol_version"),
        .implementation = cy_string(content, "implementation"),
        .implementation_version = cy_string(content, "implementation_version"),
        .language_name = cy_string(language, "name"),
        .language_version = cy_string(language, "version"),
        .mimetype = cy_string(language, "mimetype"),
        .file_extension = cy_string(language, "file_extension"),
        .supported_features = feature_names(content),
        .content = content,
        .content_json = g_steal_pointer(&reply->content_json),
    };
}

CylleneInterruptMode cyllene_kernel_interrupt_mode(const CylleneKernel *kernel)
{
    return kernel->process.by_message ? CYLLENE_INTERRUPT_MESSAGE : CYLLENE_INTERRUPT_SIGNAL;
}

guint cyllene_kernel_observations(const CylleneKernel *kernel)
{
    return g_atomic_int_get(&kernel->observations);
}

void cy_kernel_observe(CylleneKernel *kernel, CylleneObservation observation)
{
    g_atomic_int_or(&kernel->observations, observation);
}

const CylleneKernelInfo *cyllene_kernel_info(const CylleneKernel *kernel)
{
    g_return_val_if_fail(kernel != NULL, NULL);
    return &kernel->info;
}

typedef struct {
    char *id;
    CyPending pending;
    CyMessage reply;
} Probe;

static void probe_clear(Probe *probe)
{
    g_free(probe->id);
    cy_message_clear(&probe->reply);
}
G_DEFINE_AUTO_CLEANUP_CLEAR_FUNC(Probe, probe_clear)

static gboolean handshake(CylleneKernel *k, gint64 deadline, GCancellable *cancel, GError **error)
{
    g_auto(Probe) retained = {0};
    gint64 retry_ms = 500;
    while (g_get_monotonic_time() < deadline) {
        g_auto(Probe) current = { .id = g_uuid_string_random() };
        current.pending = (CyPending){ .session = k->wire.session, .request = current.id,
                                       .reply_type = "kernel_info_reply" };
        if (!cy_wire_send(&k->wire, CY_SHELL, current.id, "kernel_info_request", "{}", error))
            return FALSE;
        gint64 partial = 0;
        for (;;) {
            CyChannel channel;
            gboolean early = !retained.id && current.pending.replied && !current.pending.busy;
            gint64 grace = (early ? 50 : retry_ms) * G_TIME_SPAN_MILLISECOND;
            gint64 wait_until = partial ? MIN(deadline, partial + grace) : deadline;
            PollResult result = wait_for_input(k, FALSE, wait_until, cancel, NULL, &channel, error);
            if (result == EXPIRED)
                break;
            if (result != INPUT)
                return FALSE;
            g_auto(CyMessage) message = {0};
            if (!cy_wire_receive(&k->wire, channel, &message, error))
                return FALSE;
            CylleneEvent event = event_from(&message);
            Probe *probe = retained.id && !g_strcmp0(event.request, retained.id) ? &retained : &current;
            if (!cy_pending_accept(&probe->pending, channel, &event)) {
                if (probe->pending.invalid)
                    return invalid_status(error);
                continue;
            }
            if (channel == CY_SHELL) {
                if (!probe->pending.ok) {
                    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                                        "Kernel rejected kernel_info_request");
                    return FALSE;
                }
                probe->reply.content = g_steal_pointer(&message.content);
                probe->reply.content_json = g_steal_pointer(&message.content_json);
            }
            if (cy_pending_done(&probe->pending)) {
                save_info(k, &probe->reply);
                return TRUE;
            }
            /* Either half can be missing. Retry the first reply promptly
             * without busy, but never keep extending the wait on traffic. */
            if (probe == &current && !partial && (channel == CY_SHELL || g_str_equal(event.type, "status")))
                partial = g_get_monotonic_time();
        }
        /* Keep one earlier candidate, preferring the first confirmed on both
         * channels. Back off retries without abandoning a late matching idle. */
        if (retained.id)
            retry_ms = MIN(retry_ms * 2, 4000);
        if (!retained.pending.busy || !retained.pending.replied) {
            probe_clear(&retained);
            retained = current;
            current = (Probe){0};
        }
    }
    return timed_out(error, "startup");
}

CylleneKernel *cyllene_kernel_start(const CylleneSpec *spec, const char *cwd,
                                    guint timeout_ms, GCancellable *cancellable, GError **error)
{
    return cyllene_kernel_start_with_transport(spec, cwd, CYLLENE_TRANSPORT_TCP, timeout_ms,
                                               cancellable, error);
}

CylleneKernel *cyllene_kernel_start_with_transport(const CylleneSpec *spec, const char *cwd,
                                                   CylleneTransport transport, guint timeout_ms,
                                                   GCancellable *cancellable, GError **error)
{
    g_return_val_if_fail(spec != NULL, NULL);
    if (g_cancellable_set_error_if_cancelled(cancellable, error))
        return NULL;
    gint64 deadline = after_ms(timeout_ms ? timeout_ms : 60000);
    g_autoptr(CylleneKernel) k = g_new0(CylleneKernel, 1);
    if (!cy_process_start(&k->process, spec, cwd, transport, error) ||
        !cy_wire_open(&k->wire, &k->process, error) ||
        !handshake(k, deadline, cancellable, error)) {
        g_prefix_error(error, "Starting kernel %s%s: ", cyllene_spec_id(spec),
                       transport == CYLLENE_TRANSPORT_IPC ? " over IPC" : "");
        return NULL;
    }
    k->ready = TRUE;
    return g_steal_pointer(&k);
}

gboolean cy_kernel_interrupt(CylleneKernel *k, gint64 deadline, GCancellable *cancel, GError **error)
{
    if (!k->process.by_message)
        return cy_process_interrupt(&k->process, error);

    g_autofree char *id = g_uuid_string_random();
    if (!cy_wire_send(&k->wire, CY_CONTROL, id, "interrupt_request", "{}", error))
        return FALSE;
    deadline = MIN(deadline, after_ms(5000));
    for (;;) {
        CyChannel channel;
        PollResult result = wait_for_input(k, TRUE, deadline, cancel, NULL, &channel, error);
        if (result == EXPIRED)
            return timed_out(error, "interrupt");
        if (result != INPUT)
            return FALSE;
        g_auto(CyMessage) message = {0};
        if (!cy_wire_receive(&k->wire, channel, &message, error))
            return FALSE;
        CylleneEvent event = event_from(&message);
        if (g_strcmp0(event.session, k->wire.session) || g_strcmp0(event.request, id) ||
            g_strcmp0(event.type, "interrupt_reply"))
            continue;
        if (g_strcmp0(cy_string(event.content, "status"), "ok") == 0)
            return TRUE;
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, "Kernel rejected interrupt");
        return FALSE;
    }
}

/* Only read ahead after a stream. Never wait to fill a batch, pass a shell
 * reply, or read beyond a status change. The final frame can exceed the byte
 * budget; keep it intact and stop there. */
static gboolean deliver_batch(CylleneKernel *k, CyEventBatch *batch, gsize last_size,
                              CyBatchFunc deliver, gpointer data, GError **error)
{
    CyMessage extra[G_N_ELEMENTS(batch->events) - 1] = {0};
    zmq_pollitem_t items[5] = {
        { k->wire.sockets[CY_SHELL], 0, ZMQ_POLLIN, 0 },
        { k->wire.sockets[CY_IOPUB], 0, ZMQ_POLLIN, 0 },
        { k->wire.sockets[CY_STDIN], 0, ZMQ_POLLIN, 0 },
    };
    int count = 3;
    if (k->input)
        items[count++] = (zmq_pollitem_t){ NULL, k->input->box->fd, ZMQ_POLLIN, 0 };
    if (k->comms)
        items[count++] = (zmq_pollitem_t){ NULL, k->comms->wake_fd, ZMQ_POLLIN, 0 };
    g_autoptr(GError) read_error = NULL;
    gsize remaining = 64 * 1024;
    while (batch->count < G_N_ELEMENTS(batch->events)) {
        const CylleneEvent *last = &batch->events[batch->count - 1];
        if (g_strcmp0(last->type, "stream"))
            break;
        remaining -= MIN(remaining, last_size);
        if (!remaining || zmq_poll(items, count, 0) != 1 || !(items[1].revents & ZMQ_POLLIN))
            break;
        CyMessage *message = &extra[batch->count - 1];
        CyCommDelivery *d = &batch->comms[batch->count];
        if (!receive_message(k, CY_IOPUB, message, d, &read_error))
            break;
        last_size = message->size;
        CylleneEvent next = event_from(message);
        if (cy_pending_accept(&k->pending, CY_IOPUB, &next)) {
            if (k->pending.idle)
                cy_input_revoke(k->input);
            batch->events[batch->count] = next;
        } else if (!d->message)
            break;
        batch->count++;
    }
    if (k->input && k->input->input)
        batch->deadline = MIN(batch->deadline, k->input->deadline);
    gboolean ok = deliver(batch, data, error);
    for (guint i = 0; i < G_N_ELEMENTS(extra); i++)
        cy_message_clear(&extra[i]);
    if (ok && read_error) {
        g_propagate_error(error, g_steal_pointer(&read_error));
        return FALSE;
    }
    return ok;
}

static gboolean collect(CylleneKernel *k, const CylleneExecution *options, CyBatchFunc batch,
                        gint64 deadline, GCancellable *cancel, GError **error)
{
    CyPending *p = &k->pending;
    while (!p->invalid && !cy_pending_done(p)) {
        gboolean can_interrupt = p->busy && !p->interrupted && !p->idle && !p->replied;
        CyInputRun *run = k->input;
        /* Present pre-busy prompts only after routing and delivering busy, so
         * an interrupt requested from the busy callback can suppress OPEN. */
        cy_input_update(run, p);
        gint64 until = run && run->input ? MIN(deadline, run->deadline) : deadline;
        CyChannel channel;
        PollResult result = wait_for_input(k, FALSE, until, cancel,
                                           can_interrupt ? options->interrupt : NULL,
                                           &channel, error);
        if (result == EXPIRED)
            return timed_out(error, "execution");
        if (result == FAILED)
            return FALSE;
        if (result == RESPONSE) {
            gboolean interrupt = FALSE;
            if (!cy_input_respond(run, &k->wire, &k->process, &interrupt, error))
                return FALSE;
            if (!interrupt)
                continue;
            result = INTERRUPT;
        }
        if (result == INTERRUPT) {
            cy_input_revoke(run);
            if (run)
                deadline = MIN(deadline, after_ms(5000));
            p->interrupted = TRUE;
            if (!cy_kernel_interrupt(k, deadline, cancel, error))
                return FALSE;
            continue;
        }
        g_auto(CyMessage) message = {0};
        CyCommDelivery d = {0};
        if (!receive_message(k, channel, &message, &d, error))
            return FALSE;
        if (channel == CY_STDIN) {
            if (!cy_input_route(run, k, p, &message, deadline, error))
                return FALSE;
            continue;
        }
        CylleneEvent event = event_from(&message);
        gboolean matched = cy_pending_accept(p, channel, &event);
        if (p->idle || p->replied)
            cy_input_revoke(run);
        if (!d.message && (!matched || !options->on_event))
            continue;
        if (batch) {
            CyEventBatch pending = { .comms = { d }, .count = 1,
                                     .deadline = deadline, .cancel = cancel };
            if (matched)
                pending.events[0] = event;
            if (!deliver_batch(k, &pending, message.size, batch, options->user_data, error))
                return FALSE;
        } else if (options->on_event && !options->on_event(&event, options->user_data, error)) {
            return FALSE;
        }
    }
    if (p->invalid)
        return invalid_status(error);
    /* The last callback may cancel or exhaust the budget without another poll. */
    return check_budget(cancel, deadline, "execution", error);
}

/* Idle queries have no execution callbacks or interrupt/drain state.
 * The owner is idle; on dismissal, later messages are filtered by their parent. */
gboolean cy_kernel_query(CylleneKernel *k, CyQuery *query, const char *request_type,
                          const char *reply_type, const char *content, CyMessage *reply,
                          GCancellable *cancel, GError **error)
{
    if (!k->ready || cy_kernel_disconnected(k) || k->active_id) {
        g_set_error_literal(error, G_IO_ERROR, k->active_id ? G_IO_ERROR_PENDING : G_IO_ERROR_CLOSED,
                            "Kernel is not idle");
        return FALSE;
    }
    if (!check_budget(cancel, query->deadline, request_type, error))
        return FALSE;
    CyPending pending = { .session = k->wire.session, .request = query->id, .reply_type = reply_type };
    if (!cy_wire_send(&k->wire, CY_SHELL, query->id, request_type, content, error))
        goto disconnected;
    while (!cy_pending_done(&pending)) {
        CyChannel channel;
        PollResult result = wait_for_input(k, FALSE, query->deadline, cancel, NULL, &channel, error);
        if (result == EXPIRED)
            return timed_out(error, request_type);
        if (result != INPUT) {
            if (k->process.pid && g_cancellable_is_cancelled(cancel))
                return FALSE;
            goto disconnected;
        }
        g_auto(CyMessage) message = {0};
        CyCommDelivery d = {0};
        if (!receive_message(k, channel, &message, &d, error))
            goto disconnected;
        if (d.message && !cy_comms_forward_until(k->comms, &d, query->deadline, cancel, NULL)) {
            gboolean dismissed = g_cancellable_set_error_if_cancelled(cancel, error);
            if (dismissed || g_get_monotonic_time() >= query->deadline) {
                query->comm = message;
                message = (CyMessage){0};
                query->comm_generation = d.generation;
                return dismissed ? FALSE : timed_out(error, request_type);
            }
            /* Child exit: let the pidfd report its status on the next poll. */
            continue;
        }
        CylleneEvent event = event_from(&message);
        if (cy_pending_accept(&pending, channel, &event) && channel == CY_SHELL) {
            *reply = message;
            message = (CyMessage){0};
        }
        if (pending.invalid)
            return invalid_status(error);
    }
    return check_budget(cancel, query->deadline, request_type, error);

disconnected:
    cy_kernel_disconnect(k);
    return FALSE;
}

/* Neither SIGINT nor interrupt_request identifies a shell request. Retire the
 * callback before sending Run, not when its busy eventually reaches IOPub. */
static gboolean finish_comm(CylleneKernel *k, gint64 deadline, GCancellable *cancel, GError **error)
{
    CyComms *c = k->comms;
    gint64 grace = 0, recovery = 0;
    while (c->deadline) {
        if (!check_budget(cancel, deadline, "execution", error) ||
            !cy_comms_tick(c, k, deadline, cancel, error))
            return FALSE;
        gint64 until = MIN(deadline, c->deadline);
        if (c->interrupted) {
            if (!recovery)
                recovery = after_ms(5000);
            if (g_get_monotonic_time() >= recovery)
                return timed_out(error, "comm interrupt recovery");
            until = MIN(until, recovery);
        } else if (c->deadline == G_MAXINT64) {
            /* A timed-out busy callback may still be interrupted just after
             * Run is queued. Without busy there is nothing safe to signal. */
            if (!grace)
                grace = after_ms(1000);
            if (!c->busy || g_get_monotonic_time() >= grace) {
                if (cy_comms_expire(c))
                    break;
                continue;
            }
            until = MIN(until, grace);
        }
        CyChannel channel;
        PollResult result = poll_input(k, FALSE, until, cancel, NULL, &channel, error);
        if (result == FAILED)
            return FALSE;
        if (result != INPUT)
            continue;
        g_auto(CyMessage) message = {0};
        CyCommDelivery d = {0};
        if (!receive_message(k, channel, &message, &d, error))
            return FALSE;
        if (d.message) {
            g_autoptr(GError) failure = NULL;
            cy_comms_forward_until(c, &d, deadline, cancel, &failure);
            if (failure) {
                g_propagate_error(error, g_steal_pointer(&failure));
                return FALSE;
            }
        }
    }
    return check_budget(cancel, deadline, "execution", error);
}

/* ZMQ_IMMEDIATE makes POLLOUT wait for this DEALER's own handshake. Shell
 * readiness alone says nothing about the reverse channel. No probe is sent. */
static gboolean prepare_stdin(CylleneKernel *k, gint64 deadline, GCancellable *cancel, GError **error)
{
    zmq_pollitem_t items[] = {
        { k->wire.sockets[CY_STDIN], 0, ZMQ_POLLOUT, 0 },
        { NULL, k->process.pidfd, ZMQ_POLLIN, 0 },
        { NULL, g_cancellable_get_fd(cancel), ZMQ_POLLIN, 0 },
    };
    if (items[2].fd < 0) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, "Cannot monitor stdin cancellation");
        return FALSE;
    }
    deadline = MIN(deadline, after_ms(5000));
    int rc;
    do {
        rc = zmq_poll(items, G_N_ELEMENTS(items), cy_remaining_ms(deadline));
    } while ((rc < 0 && zmq_errno() == EINTR) || (rc == 0 && g_get_monotonic_time() < deadline));
    g_cancellable_release_fd(cancel);
    if (g_cancellable_set_error_if_cancelled(cancel, error))
        return FALSE;
    if (rc > 0 && (items[1].revents & ZMQ_POLLIN)) {
        cy_process_unexpected_exit(&k->process, error);
        return FALSE;
    }
    if (!rc || g_get_monotonic_time() >= deadline)
        return timed_out(error, "stdin connection");
    if (rc < 0 || items[1].revents || !(items[0].revents & ZMQ_POLLOUT)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CLOSED, "Kernel stdin unavailable");
        return FALSE;
    }
    return TRUE;
}

static char *execute_content(const char *code, CyInputRun *run)
{
    g_autoptr(JsonObject) content = json_object_new();
    json_object_set_string_member(content, "code", code);
    json_object_set_boolean_member(content, "silent", FALSE);
    json_object_set_boolean_member(content, "store_history", !run || !run->policy.no_history);
    json_object_set_boolean_member(content, "allow_stdin", run && run->policy.on_input);
    json_object_set_boolean_member(content, "stop_on_error", TRUE);
    json_object_set_object_member(content, "user_expressions", json_object_new());
    return cy_object_json(content);
}

CylleneResult cyllene_kernel_execute(CylleneKernel *k, const char *code,
                                     const CylleneExecution *options,
                                     GCancellable *cancellable, GError **error)
{
    return cy_kernel_execute(k, code, options, NULL, NULL, cancellable, error);
}

CylleneResult cy_kernel_execute(CylleneKernel *k, const char *code,
                                const CylleneExecution *options, CyBatchFunc batch, CyInputRun *run,
                                GCancellable *cancellable, GError **error)
{
    g_return_val_if_fail(k && code, CYLLENE_FAILED);
    if (cy_kernel_disconnected(k)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CLOSED, "Kernel connection lost");
        return CYLLENE_FAILED;
    }
    if (!k->ready || k->active_id) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PENDING, "Kernel is not ready");
        return CYLLENE_FAILED;
    }
    if (g_cancellable_set_error_if_cancelled(cancellable, error))
        return CYLLENE_FAILED;
    const CylleneExecution defaults = {0};
    if (!options)
        options = &defaults;
    gint64 deadline = options->timeout_ms ? after_ms(options->timeout_ms) : G_MAXINT64;
    g_autofree char *content = execute_content(code, run);
    if (k->comms && k->comms->deadline && !finish_comm(k, deadline, cancellable, error))
        return CYLLENE_FAILED;
    if (run && run->policy.on_input) {
        if (!prepare_stdin(k, deadline, cancellable, error))
            return CYLLENE_FAILED;
        run->cancel = cancellable;
        run->interrupt = options->interrupt;
        k->input = run;
    }
    k->active_id = g_uuid_string_random();
    k->pending = (CyPending){ .session = k->wire.session, .request = k->active_id,
                              .reply_type = "execute_reply" };
    gboolean ok = cy_wire_send(&k->wire, CY_SHELL, k->active_id, "execute_request", content, error) &&
                  collect(k, options, batch, deadline, cancellable, error);
    cy_input_end(g_steal_pointer(&k->input));
    if (!ok)
        return CYLLENE_FAILED;
    g_clear_pointer(&k->active_id, g_free);
    return k->pending.ok ? CYLLENE_OK : CYLLENE_CELL_ERROR;
}

gboolean cyllene_kernel_shutdown(CylleneKernel *k, GError **error)
{
    g_return_val_if_fail(k != NULL, FALSE);
    gint64 deadline = 0;
    gboolean sent = TRUE;
    CyComms *c = g_steal_pointer(&k->comms);
    if (c)
        cy_comms_close(c);
    if (k->ready && k->process.pid) {
        deadline = after_ms(5000);
        g_autoptr(GError) drain_error = NULL;
        if (c && c->busy && !c->interrupted)
            cy_kernel_interrupt(k, after_ms(1000), NULL, &drain_error);
        if (k->process.pid && k->active_id) {
            /* Cancellation stops delivering events, not ownership of the
             * request. Let an interrupted cell drain before closing shell. */
            g_autoptr(GCancellable) interrupt = g_cancellable_new();
            g_cancellable_cancel(interrupt);
            CylleneExecution drain = { .interrupt = interrupt };
            g_clear_error(&drain_error);
            collect(k, &drain, NULL, after_ms(2000), NULL, &drain_error);
        }
        /* An already-dead leader cannot be acknowledging this shutdown. */
        if (k->process.pid && cy_process_wait_for_exit(&k->process, 0)) {
            cy_process_unexpected_exit(&k->process, error);
            sent = FALSE;
        } else if (k->process.pid) {
            g_autofree char *id = g_uuid_string_random();
            sent = cy_wire_send(&k->wire, CY_CONTROL, id, "shutdown_request",
                                "{\"restart\":false}", error);
        } else if (drain_error && !g_error_matches(drain_error, G_IO_ERROR, G_IO_ERROR_CLOSED)) {
            /* The drain already reaped this child. A normal exit during Stop
             * is fine, but close can no longer report an abnormal wait status. */
            g_propagate_error(error, g_steal_pointer(&drain_error));
            sent = FALSE;
        }
    }
    gboolean stopped = cy_process_close(&k->process, sent ? deadline : 0, sent ? error : NULL);
    cy_wire_close(&k->wire);
    g_clear_pointer(&k->active_id, g_free);
    k->ready = FALSE;
    return sent && stopped;
}

void cyllene_kernel_free(CylleneKernel *k)
{
    if (!k)
        return;
    cyllene_kernel_shutdown(k, NULL);
    g_free((gpointer)k->info.supported_features);
    g_free((gpointer)k->info.content_json);
    g_clear_pointer(&k->info.content, json_object_unref);
    g_free(k);
}
