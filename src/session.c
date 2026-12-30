#include <cyllene/cyllene.h>

#include "editor.h"
#include "kernel.h"
#include "spec.h"

#include <errno.h>
#include <sys/eventfd.h>
#include <unistd.h>

struct _CylleneSession {
    GObject parent_instance;
    GAsyncQueue *commands;
    CyComms *comms;  /* Owned by the worker through release. */
    int wake_fd;  /* Owned by the worker until it consumes release. */
    GCancellable *stop;
    CyMailbox mailbox;

    gint executions;  /* Atomic, includes queued and active executions. */
    GTask *queued_query;  /* Borrowed under the commands lock until dequeued. */
    GCancellable *dismiss;
    GCancellable *query_caller;  /* Dismissal can happen after finish(), before acceptance. */
    char *latest;
    /* Only startup fields and atomic state are read outside the worker. */
    CylleneKernel *kernel;
};

G_DEFINE_FINAL_TYPE(CylleneSession, cyllene_session, G_TYPE_OBJECT)

static char discover_tag, start_tag, execute_tag, history_tag, comm_tag, shutdown_tag, release;
static char editor_tags[CY_IS_COMPLETE + 1];
static guint kernel_exited;

static gboolean session_closed(CylleneSession *session)
{
    return cy_kernel_disconnected(session->kernel) || g_cancellable_is_cancelled(session->stop);
}

static void wake(CylleneSession *session)
{
    while (eventfd_write(session->wake_fd, 1) < 0 && errno == EINTR) {}
}

static void enqueue(CylleneSession *session, gpointer command, gboolean idle)
{
    /* Publish and wake under the same lock: even the last release must finish
     * writing before the worker can consume it and close the descriptor. */
    g_async_queue_lock(session->commands);
    if (idle)
        session->queued_query = command;
    g_async_queue_push_unlocked(session->commands, command);
    wake(session);
    g_async_queue_unlock(session->commands);
}

static void cyllene_session_finalize(GObject *object)
{
    CylleneSession *session = CYLLENE_SESSION(object);
    /* The worker owns a queue reference, not a reference to the idle session.
     * The last unref must never wait for process shutdown on the UI thread. */
    if (session->kernel) {
        g_cancellable_cancel(session->stop);
        cy_comms_set_handler(session->comms, NULL, NULL, NULL);
        enqueue(session, &release, FALSE);
    }
    if (session->mailbox.fd >= 0)
        close(session->mailbox.fd);
    g_mutex_clear(&session->mailbox.lock);
    g_async_queue_unref(session->commands);
    g_object_unref(session->stop);
    g_clear_object(&session->dismiss);
    g_clear_object(&session->query_caller);
    g_free(session->latest);
    G_OBJECT_CLASS(cyllene_session_parent_class)->finalize(object);
}

static void cyllene_session_class_init(CylleneSessionClass *klass)
{
    G_OBJECT_CLASS(klass)->finalize = cyllene_session_finalize;
    g_signal_new("comm-error", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
                 0, NULL, NULL, NULL, G_TYPE_NONE, 2, G_TYPE_STRING, G_TYPE_ERROR);
    kernel_exited = g_signal_new("kernel-exited", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
                                 0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_ERROR);
}

static void cyllene_session_init(CylleneSession *session)
{
    session->mailbox.fd = -1;
    session->commands = g_async_queue_new();
    session->stop = g_cancellable_new();
}

static void discover_worker(GTask *task, gpointer source, gpointer data, GCancellable *cancel)
{
    (void)source;
    (void)data;
    (void)cancel;
    if (!g_task_return_error_if_cancelled(task))
        g_task_return_pointer(task, cyllene_discover(), (GDestroyNotify)g_ptr_array_unref);
}

void cyllene_discover_async(GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data)
{
    g_autoptr(GTask) task = g_task_new(NULL, cancellable, callback, data);
    g_task_set_source_tag(task, &discover_tag);
    g_task_run_in_thread(task, discover_worker);
}

GPtrArray *cyllene_discover_finish(GAsyncResult *result, GError **error)
{
    g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);
    g_return_val_if_fail(g_async_result_is_tagged(result, &discover_tag), NULL);
    return g_task_propagate_pointer(G_TASK(result), error);
}

typedef struct {
    CylleneSpec *spec;
    char *cwd;
    CylleneTransport transport;
    guint timeout_ms;
} Startup;

static void startup_free(gpointer data)
{
    Startup *startup = data;
    cy_spec_unref(startup->spec);
    g_free(startup->cwd);
    g_free(startup);
}

typedef struct {
    char *code;
    CylleneExecution options;
    CyInputRun run;
    GAsyncReadyCallback callback;
} Request;

typedef struct {
    Request *request;
    CyComms *comms;
    const CyEventBatch *batch;
    guint next;
    GError *error;
} Delivery;

static void request_free(gpointer data)
{
    Request *request = data;
    g_free(request->code);
    g_clear_object(&request->options.interrupt);
    g_free(request);
}

static gboolean deliver_events(gpointer data)
{
    Delivery *delivery = data;
    const CyEventBatch *batch = delivery->batch;
    const CylleneExecution *options = &delivery->request->options;
    /* Share a turn across sessions even when callbacks are expensive. */
    gint64 until = g_get_monotonic_time() + 200;
    while (delivery->next < batch->count) {
        if (g_cancellable_is_cancelled(batch->cancel) || g_get_monotonic_time() >= batch->deadline)
            return G_SOURCE_REMOVE;
        const CylleneEvent *event = &batch->events[delivery->next];
        const CyCommDelivery *d = &batch->comms[delivery->next];
        gboolean consumed = d->message && cy_comms_deliver(delivery->comms, d);
        if (event->type && !consumed && options->on_event && !g_cancellable_is_cancelled(batch->cancel) &&
            !options->on_event(event, options->user_data, &delivery->error) && !delivery->error)
            g_set_error_literal(&delivery->error, G_IO_ERROR, G_IO_ERROR_FAILED, "Event callback failed");
        if (delivery->error)
            return G_SOURCE_REMOVE;
        delivery->next++;
        if (delivery->next < batch->count && g_get_monotonic_time() >= until)
            return G_SOURCE_CONTINUE;
    }
    return G_SOURCE_REMOVE;
}

static void acknowledge(gpointer data)
{
    Delivery *delivery = data;
    cy_delivery_ack(delivery->comms);
}

static gboolean forward_batch(const CyEventBatch *batch, gpointer data, GError **error)
{
    GTask *task = data;
    Request *request = g_task_get_task_data(task);
    CylleneSession *session = g_task_get_source_object(task);
    Delivery delivery = { .request = request, .comms = session->comms, .batch = batch };
    g_autoptr(GSource) source = g_idle_source_new();
    /* g_task_attach_source() would replace the idle priority with the task's
     * normal priority, starving redraws when several kernels stream at once. */
    g_source_set_callback(source, deliver_events, &delivery, acknowledge);
    g_source_attach(source, g_task_get_context(task));
    if (!cy_delivery_wait(session->comms, source, batch->deadline, batch->cancel, error)) {
        g_clear_error(&delivery.error);
        return FALSE;
    }
    if (delivery.error) {
        g_propagate_error(error, delivery.error);
        return FALSE;
    }
    return TRUE;
}

static void cancel_operation(GCancellable *source, gpointer data)
{
    (void)source;
    g_cancellable_cancel(data);
}

static CylleneResult execute_request(CylleneSession *session, GTask *task, GError **error)
{
    Request *request = g_task_get_task_data(task);
    CylleneExecution options = request->options;
    options.user_data = task;
    /* Shutdown must not cancel a caller-owned token shared with other work. */
    GCancellable *cancel = g_task_get_cancellable(task);
    g_autoptr(GCancellable) operation = g_cancellable_new();
    gulong stop_id = g_cancellable_connect(session->stop, G_CALLBACK(cancel_operation), operation, NULL);
    gulong cancel_id = cancel ? g_cancellable_connect(cancel, G_CALLBACK(cancel_operation), operation, NULL) : 0;
    CylleneResult result = cy_kernel_execute(session->kernel, request->code, &options, forward_batch,
                                             &request->run, operation, error);
    if (cancel_id)
        g_cancellable_disconnect(cancel, cancel_id);
    if (stop_id)
        g_cancellable_disconnect(session->stop, stop_id);
    return result;
}

typedef struct {
    CyQuery *query;
    GCancellable *dismiss;
} QueryTask;

static void query_task_free(gpointer data)
{
    QueryTask *idle = data;
    cy_query_free(idle->query);
    g_object_unref(idle->dismiss);
    g_free(idle);
}

/* Consumes the worker's task reference. */
static void serve_query(CylleneKernel *kernel, GTask *task)
{
    CylleneSession *session = g_task_get_source_object(task);
    CyComms *comms = session->comms;
    QueryTask *idle = g_task_get_task_data(task);
    GCancellable *caller = g_task_get_cancellable(task);
    gulong id = caller ? g_cancellable_connect(caller, G_CALLBACK(cancel_operation), idle->dismiss, NULL) : 0;
    g_autoptr(GError) error = NULL;
    gboolean history = g_task_get_source_tag(task) == &history_tag;
    gpointer result = history ? cy_history_run(kernel, idle->query, idle->dismiss, &error)
                              : cy_query_run(kernel, idle->query, idle->dismiss, &error);
    if (id)
        g_cancellable_disconnect(caller, id);
    if (result)
        g_task_return_pointer(task, result, history ? (GDestroyNotify)cyllene_history_free
                                                   : cy_query_destroy_notify(idle->query->kind));
    else
        g_task_return_error(task, g_steal_pointer(&error));

    /* Preserve IOPub order without pinning the session while its owner is
     * idle. Dropping the last reference must still withdraw this delivery. */
    g_auto(CyMessage) message = idle->query->comm;
    CyCommDelivery d = { .message = &message, .generation = idle->query->comm_generation };
    idle->query->comm = (CyMessage){0};
    g_object_unref(task);
    if (d.generation)
        cy_comms_forward(comms, &d);
}

typedef struct {
    GWeakRef session;
    GError *error;
} ExitNotice;

static void notice_free(gpointer data)
{
    ExitNotice *notice = data;
    g_weak_ref_clear(&notice->session);
    g_clear_error(&notice->error);
    g_free(notice);
}

static gboolean notify_exit(gpointer data)
{
    ExitNotice *notice = data;
    g_autoptr(CylleneSession) session = g_weak_ref_get(&notice->session);
    if (session && !g_cancellable_is_cancelled(session->stop))
        g_signal_emit(session, kernel_exited, 0, notice->error);
    return G_SOURCE_REMOVE;
}

static void reject_run(GTask *task)
{
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CLOSED, "Session is closed");
}

static void serve(CylleneKernel *kernel, GAsyncQueue *commands, int wake_fd,
                  GMainContext *owner, ExitNotice *notice)
{
    gboolean failed = FALSE;
    g_autoptr(GError) shutdown_error = NULL;
    for (;;) {
        g_async_queue_lock(commands);
        /* A query can detect idle death with more commands already queued.
         * Finish cleanup and post the exit notice before returning their errors. */
        gpointer command = NULL;
        if (failed)
            command = g_async_queue_pop_unlocked(commands);
        else if (!cy_kernel_disconnected(kernel))
            command = g_async_queue_try_pop_unlocked(commands);
        if (!command) {
            g_async_queue_unlock(commands);
            if (cy_kernel_wait_for_command(kernel, wake_fd, &notice->error))
                continue;
            /* Reap and release resources even if the caller isn't dispatching.
             * Only the notification belongs on the startup context. */
            failed = TRUE;
            cy_kernel_disconnect(kernel);
            g_autoptr(GError) cleanup = NULL;
            if (!cyllene_kernel_shutdown(kernel, &cleanup))
                g_prefix_error(&notice->error, "Kernel cleanup failed (%s). ", cleanup->message);
            g_autoptr(GSource) source = g_idle_source_new();
            g_source_set_priority(source, G_PRIORITY_DEFAULT);
            g_source_set_callback(source, notify_exit, g_steal_pointer(&notice), notice_free);
            g_source_attach(source, owner);
            continue;
        }
        if (command == &release) {
            g_async_queue_unlock(commands);
            if (notice)
                notice_free(notice);
            return;
        }
        g_autoptr(GTask) task = command;
        CylleneSession *session = g_task_get_source_object(task);
        if (task == session->queued_query)
            session->queued_query = NULL;
        g_async_queue_unlock(commands);

        gpointer tag = g_task_get_source_tag(task);
        if (tag == &execute_tag && !g_task_get_task_data(task)) {
            reject_run(task);  /* Already closed at submission, never admitted. */
            continue;
        }
        g_autoptr(GError) error = NULL;
        CylleneResult result = CYLLENE_FAILED;
        if (tag == &shutdown_tag) {
            failed = TRUE;  /* The pidfd will be closed, even on shutdown failure. */
            if (shutdown_error)
                error = g_steal_pointer(&shutdown_error);
            else if (cyllene_kernel_shutdown(kernel, &error))
                g_task_return_boolean(task, TRUE);
        } else if (g_cancellable_is_cancelled(session->stop)) {
            g_set_error_literal(&error, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Session is shutting down");
        } else if (failed || cy_kernel_disconnected(kernel)) {
            g_set_error_literal(&error, G_IO_ERROR, G_IO_ERROR_CLOSED, "Session requires shutdown");
        } else if (tag == &comm_tag) {
            if (g_atomic_int_get(&session->executions))
                g_set_error_literal(&error, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Run superseded comm send");
            else if (cy_comms_send(session->comms, task, &session->executions, &error)) {
                g_task_set_task_data(task, NULL, NULL);
                g_task_return_boolean(task, TRUE);
            }
        } else if (tag != &execute_tag) {
            serve_query(kernel, g_steal_pointer(&task));
            continue;
        } else if (!g_cancellable_set_error_if_cancelled(g_task_get_cancellable(task), &error)) {
            result = execute_request(session, task, &error);
            failed = result == CYLLENE_FAILED;
            if (failed) {
                cy_kernel_disconnect(kernel);
                /* Release a reaped child's connection before reporting failure,
                 * even if the owner retains the session. An interactive failure
                 * may also need to interrupt and reap a blocked shell. */
                Request *request = g_task_get_task_data(task);
                g_autoptr(GError) cleanup = NULL;
                if ((!session->comms->process->pid || request->run.policy.on_input) &&
                    !cyllene_kernel_shutdown(kernel, &cleanup)) {
                    /* Only a new exit during cleanup belongs to the first Stop,
                     * not the Run that was cancelled or already saw an exit. */
                    if (cleanup->domain == G_SPAWN_EXIT_ERROR || cleanup->domain == G_SPAWN_ERROR)
                        shutdown_error = g_steal_pointer(&cleanup);
                    else
                        g_prefix_error(&error, "Kernel cleanup failed (%s). ", cleanup->message);
                }
            }
        }
        if (tag == &execute_tag) {
            g_atomic_int_add(&session->executions, -1);
            if (result != CYLLENE_FAILED)
                g_task_return_int(task, result);
        }
        if (error) {
            if (tag == &comm_tag) {
                cy_comms_reset(session->comms);
                g_task_set_task_data(task, NULL, NULL);
            }
            g_task_return_error(task, g_steal_pointer(&error));
        }
    }
}

static gpointer session_worker(gpointer data)
{
    GTask *task = data;
    Startup *startup = g_task_get_task_data(task);
    g_autoptr(GError) error = NULL;
    g_autoptr(CylleneKernel) kernel = cyllene_kernel_start_with_transport(
        startup->spec, startup->cwd, startup->transport, startup->timeout_ms,
        g_task_get_cancellable(task), &error);
    if (!kernel) {
        g_task_return_error(task, g_steal_pointer(&error));
        g_object_unref(task);
        return NULL;
    }
    int wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    int ack_fd = wake_fd < 0 ? -1 : eventfd(0, EFD_CLOEXEC);
    int input_fd = ack_fd < 0 ? -1 : eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (input_fd < 0) {
        int code = errno;
        if (ack_fd >= 0)
            close(ack_fd);
        if (wake_fd >= 0)
            close(wake_fd);
        g_task_return_new_error(task, G_IO_ERROR, g_io_error_from_errno(code),
                                "Creating session wakeup: %s", g_strerror(code));
        g_object_unref(task);
        return NULL;
    }
    CylleneSession *session = g_object_new(CYLLENE_TYPE_SESSION, NULL);
    session->kernel = kernel;
    session->wake_fd = wake_fd;
    session->mailbox.fd = input_fd;
    ExitNotice *notice = g_new0(ExitNotice, 1);
    g_weak_ref_init(&notice->session, session);
    g_autoptr(GMainContext) owner = g_main_context_ref(g_task_get_context(task));
    CyComms comms = { .owner = owner, .stop = g_object_ref(session->stop),
                      .wake_fd = wake_fd, .ack_fd = ack_fd };
    g_weak_ref_init(&comms.session, session);
    session->comms = &comms;
    cy_kernel_attach(kernel, &comms);
    g_autoptr(GAsyncQueue) commands = g_async_queue_ref(session->commands);
    g_task_return_pointer(task, session, g_object_unref);
    g_object_unref(task);
    serve(kernel, commands, wake_fd, owner, notice);
    cyllene_kernel_shutdown(kernel, NULL);
    cy_comms_clear(&comms);
    close(wake_fd);
    return NULL;
}

void cyllene_session_start_async(const CylleneSpec *spec, const char *cwd,
                                 CylleneTransport transport, guint timeout_ms,
                                 GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data)
{
    g_return_if_fail(spec != NULL);
    GTask *task = g_task_new(NULL, cancellable, callback, data);
    g_task_set_source_tag(task, &start_tag);
    /* The engine checks cancellation itself. A late cancellation must not
     * replace a completed operation's result before finish() consumes it. */
    g_task_set_check_cancellable(task, FALSE);
    Startup *startup = g_new(Startup, 1);
    *startup = (Startup){ cy_spec_ref(spec), g_strdup(cwd), transport, timeout_ms };
    g_task_set_task_data(task, startup, startup_free);
    GError *error = NULL;
    GThread *worker = g_thread_try_new("cyllene-session", session_worker, task, &error);
    if (worker)
        g_thread_unref(worker);
    else {
        g_task_return_error(task, error);
        g_object_unref(task);
    }
}

CylleneSession *cyllene_session_start_finish(GAsyncResult *result, GError **error)
{
    g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);
    g_return_val_if_fail(g_async_result_is_tagged(result, &start_tag), NULL);
    return g_task_propagate_pointer(G_TASK(result), error);
}

const CylleneKernelInfo *cyllene_session_info(CylleneSession *session)
{
    g_return_val_if_fail(CYLLENE_IS_SESSION(session), NULL);
    return cyllene_kernel_info(session->kernel);
}

CylleneInterruptMode cyllene_session_interrupt_mode(CylleneSession *session)
{
    return cyllene_kernel_interrupt_mode(session->kernel);
}

guint cyllene_session_observations(CylleneSession *session)
{
    return cyllene_kernel_observations(session->kernel);
}

gboolean cyllene_session_stdin_ready(CylleneSession *session)
{
    return session->mailbox.fd >= 0 && !session_closed(session);
}

gboolean cyllene_session_reply_input_take(CylleneSession *session, CylleneInput *input,
                                          char *value, gsize length, GError **error)
{
    return cy_input_claim(session ? &session->mailbox : NULL, input, FALSE, value, length, error);
}

gboolean cyllene_session_cancel_input(CylleneSession *session, CylleneInput *input, GError **error)
{
    return cy_input_claim(session ? &session->mailbox : NULL, input, TRUE, NULL, 0, error);
}

/* The submitting context owns the latest identity. Only the cancellation
 * token crosses to the worker. Never signal the caller's own cancellable. */
static void dismiss_query(CylleneSession *session)
{
    if (!session->dismiss)
        return;
    g_cancellable_cancel(session->dismiss);
    g_clear_object(&session->dismiss);
    g_clear_object(&session->query_caller);
    g_clear_pointer(&session->latest, g_free);
    g_async_queue_lock(session->commands);
    GTask *queued = g_steal_pointer(&session->queued_query);
    if (queued)
        g_async_queue_remove_unlocked(session->commands, queued);
    g_async_queue_unlock(session->commands);
    if (queued) {
        g_task_return_new_error(queued, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Idle query superseded");
        g_object_unref(queued);
    }
}

void cyllene_session_set_comm_handler(CylleneSession *session, CylleneCommFunc func,
                                      gpointer data, GDestroyNotify destroy)
{
    g_return_if_fail(CYLLENE_IS_SESSION(session) && session->comms);
    cy_comms_set_handler(session->comms, func, data, destroy);
    wake(session);
}

CylleneCommState cyllene_session_comm_state(CylleneSession *session)
{
    g_return_val_if_fail(CYLLENE_IS_SESSION(session) && session->comms, CYLLENE_COMM_READY);
    CyComms *c = session->comms;
    g_mutex_lock(&c->lock);
    CylleneCommState state = c->state;
    g_mutex_unlock(&c->lock);
    return state;
}

gboolean cyllene_session_interrupt_comm(CylleneSession *session, const char *request)
{
    g_return_val_if_fail(CYLLENE_IS_SESSION(session) && session->comms && request, FALSE);
    CyComms *c = session->comms;
    g_mutex_lock(&c->lock);
    gboolean accepted = !session_closed(session) &&
                        !c->interrupt && !g_strcmp0(request, c->request);
    if (accepted)
        c->interrupt = TRUE;
    g_mutex_unlock(&c->lock);
    if (accepted)
        wake(session);
    return accepted;
}

char *cyllene_session_send_comm_async(CylleneSession *session, const char *type,
                                      const char *content_json, const char *metadata_json,
                                      GBytes *const *buffers, gsize n_buffers, guint timeout_ms,
                                      GAsyncReadyCallback callback, gpointer data)
{
    g_return_val_if_fail(CYLLENE_IS_SESSION(session) && session->comms, NULL);
    g_autoptr(GTask) task = g_task_new(session, NULL, callback, data);
    g_task_set_source_tag(task, &comm_tag);
    if (session_closed(session)) {
        g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CLOSED, "Session is closed");
        return NULL;
    }
    if (!cy_comms_subscribed(session->comms)) {
        g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_NOT_INITIALIZED, "No comm handler");
        return NULL;
    }
    if (g_atomic_int_get(&session->executions) || cyllene_session_comm_state(session) != CYLLENE_COMM_READY) {
        g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_PENDING, "Execution or comm pending");
        return NULL;
    }
    g_autoptr(GError) error = NULL;
    char *id = cy_comms_prepare(session->comms, task, type, content_json, metadata_json,
                               buffers, n_buffers, timeout_ms, &error);
    if (!id) {
        g_task_return_error(task, g_steal_pointer(&error));
        return NULL;
    }
    dismiss_query(session);
    enqueue(session, g_steal_pointer(&task), FALSE);
    return id;
}

gboolean cyllene_session_send_comm_finish(CylleneSession *session, GAsyncResult *result, GError **error)
{
    g_return_val_if_fail(g_task_is_valid(result, session), FALSE);
    g_return_val_if_fail(g_async_result_is_tagged(result, &comm_tag), FALSE);
    return g_task_propagate_boolean(G_TASK(result), error);
}

static void query_async(CylleneSession *session, CyQueryKind kind, const void *request,
                        guint detail, GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data)
{
    g_return_if_fail(CYLLENE_IS_SESSION(session) && session->kernel);
    g_autoptr(GTask) task = g_task_new(session, cancellable, callback, data);
    g_task_set_source_tag(task, kind == CY_HISTORY ? &history_tag : &editor_tags[kind]);
    if (session_closed(session)) {
        g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CLOSED, "Session is closed");
        return;
    }
    if (g_atomic_int_get(&session->executions) || cyllene_session_comm_state(session) != CYLLENE_COMM_READY) {
        g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_PENDING, "Execution or comm pending");
        return;
    }
    g_autoptr(GError) error = NULL;
    CyQuery *query = kind == CY_HISTORY ? cy_history_query_new(request, &error)
                                       : cy_query_new(kind, request, detail);
    if (!query) {
        g_task_return_error(task, g_steal_pointer(&error));
        return;
    }
    dismiss_query(session);
    QueryTask *idle = g_new0(QueryTask, 1);
    idle->query = query;
    idle->dismiss = g_cancellable_new();
    session->latest = g_strdup(idle->query->id);
    session->dismiss = g_object_ref(idle->dismiss);
    g_set_object(&session->query_caller, cancellable);
    g_task_set_task_data(task, idle, query_task_free);
    enqueue(session, g_steal_pointer(&task), TRUE);
}

static gpointer query_finish(CylleneSession *session, GAsyncResult *result, CyQueryKind kind, GError **error)
{
    g_return_val_if_fail(g_task_is_valid(result, session), NULL);
    gpointer tag = kind == CY_HISTORY ? &history_tag : &editor_tags[kind];
    g_return_val_if_fail(g_async_result_is_tagged(result, tag), NULL);
    QueryTask *idle = g_task_get_task_data(G_TASK(result));
    if (idle && g_cancellable_set_error_if_cancelled(idle->dismiss, error))
        return NULL;  /* A reply may already have been posted when Run won. */
    return g_task_propagate_pointer(G_TASK(result), error);
}

gboolean cyllene_session_editor_is_current(CylleneSession *session, const CylleneEditorReply *reply,
                                           const CylleneEditorRequest *current)
{
    g_return_val_if_fail(CYLLENE_IS_SESSION(session), FALSE);
    if (session_closed(session) || !reply || !current || !session->latest || g_cancellable_is_cancelled(session->query_caller) ||
        g_strcmp0(session->latest, reply->request) != 0)
        return FALSE;
    const CylleneEditorRequest *s = &reply->snapshot;
    return s->token == current->token && s->revision == current->revision &&
           s->cursor_pos == current->cursor_pos && s->anchor == current->anchor &&
           g_strcmp0(s->cell_id, current->cell_id) == 0 && g_strcmp0(s->code, current->code) == 0;
}

void cyllene_session_complete_async(CylleneSession *session, const CylleneEditorRequest *request,
                                    GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data)
{
    query_async(session, CY_COMPLETE, request, 0, cancellable, callback, data);
}

CylleneCompletion *cyllene_session_complete_finish(CylleneSession *session, GAsyncResult *result,
                                                   GError **error)
{
    return query_finish(session, result, CY_COMPLETE, error);
}

void cyllene_session_inspect_async(CylleneSession *session, const CylleneEditorRequest *request,
                                   guint detail_level, GCancellable *cancellable,
                                   GAsyncReadyCallback callback, gpointer data)
{
    query_async(session, CY_INSPECT, request, detail_level, cancellable, callback, data);
}

CylleneInspection *cyllene_session_inspect_finish(CylleneSession *session, GAsyncResult *result,
                                                 GError **error)
{
    return query_finish(session, result, CY_INSPECT, error);
}

void cyllene_session_is_complete_async(CylleneSession *session, const CylleneEditorRequest *request,
                                       GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data)
{
    query_async(session, CY_IS_COMPLETE, request, 0, cancellable, callback, data);
}

CylleneCompleteness *cyllene_session_is_complete_finish(CylleneSession *session, GAsyncResult *result,
                                                        GError **error)
{
    return query_finish(session, result, CY_IS_COMPLETE, error);
}

void cyllene_session_history_async(CylleneSession *session, const CylleneHistoryRequest *request,
                                   GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data)
{
    query_async(session, CY_HISTORY, request, 0, cancellable, callback, data);
}

CylleneHistory *cyllene_session_history_finish(CylleneSession *session, GAsyncResult *result,
                                               GError **error)
{
    return query_finish(session, result, CY_HISTORY, error);
}

gboolean cyllene_session_history_is_current(CylleneSession *session, const CylleneHistory *history,
                                            guint64 token)
{
    return history && !session_closed(session) && !g_cancellable_is_cancelled(session->query_caller) &&
           !g_strcmp0(session->latest, cyllene_history_request(history)) &&
           token == cyllene_history_token(history);
}

static gboolean dispatch_input(gpointer task)
{
    Request *request = g_task_get_task_data(task);
    cy_input_dispatch(&request->run);
    return G_SOURCE_REMOVE;
}

static void execute_completed(GObject *source, GAsyncResult *result, gpointer data)
{
    Request *request = g_task_get_task_data(G_TASK(result));
    if (request->run.policy.on_input)
        cy_input_dispatch(&request->run);
    if (request->callback)
        request->callback(source, result, data);
}

void cyllene_session_execute_async(CylleneSession *session, const char *code,
                                   const CylleneExecution *options, GCancellable *cancellable,
                                   GAsyncReadyCallback callback, gpointer data)
{
    cyllene_session_execute_full_async(session, code, options, NULL, cancellable, callback, data);
}

void cyllene_session_execute_full_async(CylleneSession *session, const char *code,
                                        const CylleneExecution *options, const CylleneRunPolicy *policy,
                                        GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data)
{
    g_return_if_fail(CYLLENE_IS_SESSION(session) && session->kernel && code);
    gboolean valid = !policy || (policy->struct_size >= sizeof *policy &&
                                 (!policy->on_input || (options && options->timeout_ms)));
    gboolean interactive = valid && policy && policy->on_input;
    gboolean closed = session_closed(session);
    GTask *task = g_task_new(session, cancellable, interactive && !closed ? execute_completed : callback, data);
    g_task_set_source_tag(task, &execute_tag);
    g_task_set_check_cancellable(task, FALSE);
    if (!valid) {
        g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                                "Invalid run policy or missing interactive execution timeout");
        g_object_unref(task);
        return;
    }
    if (closed) {
        if (g_cancellable_is_cancelled(session->stop)) {
            reject_run(task);
            g_object_unref(task);
        } else {
            /* Disconnect is visible before cleanup. Sequence the rejection
             * behind the worker's exit notice, without retaining code or
             * dismissing the query that may have detected the failure. */
            enqueue(session, task, FALSE);
        }
        return;
    }
    dismiss_query(session);
    g_atomic_int_inc(&session->executions);
    Request *request = g_new0(Request, 1);
    request->code = g_strdup(code);
    if (options)
        request->options = *options;
    if (request->options.interrupt)
        g_object_ref(request->options.interrupt);
    request->callback = callback;
    if (policy)
        request->run.policy = *policy;
    request->run.task = task;
    request->run.data = request->options.user_data;
    request->run.box = &session->mailbox;
    request->run.dispatch = dispatch_input;

    g_task_set_task_data(task, request, request_free);
    enqueue(session, task, FALSE);
}

CylleneResult cyllene_session_execute_finish(CylleneSession *session, GAsyncResult *result,
                                             GError **error)
{
    g_return_val_if_fail(g_task_is_valid(result, session), CYLLENE_FAILED);
    g_return_val_if_fail(g_async_result_is_tagged(result, &execute_tag), CYLLENE_FAILED);
    gssize value = g_task_propagate_int(G_TASK(result), error);
    return value < 0 ? CYLLENE_FAILED : (CylleneResult)value;
}

void cyllene_session_shutdown_async(CylleneSession *session, GAsyncReadyCallback callback,
                                    gpointer data)
{
    g_return_if_fail(CYLLENE_IS_SESSION(session) && session->kernel);
    GTask *task = g_task_new(session, NULL, callback, data);
    g_task_set_source_tag(task, &shutdown_tag);
    g_cancellable_cancel(session->stop);
    cy_comms_set_handler(session->comms, NULL, NULL, NULL);
    dismiss_query(session);
    enqueue(session, task, FALSE);
}

gboolean cyllene_session_shutdown_finish(CylleneSession *session, GAsyncResult *result,
                                         GError **error)
{
    g_return_val_if_fail(g_task_is_valid(result, session), FALSE);
    g_return_val_if_fail(g_async_result_is_tagged(result, &shutdown_tag), FALSE);
    return g_task_propagate_boolean(G_TASK(result), error);
}
