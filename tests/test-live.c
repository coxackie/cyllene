/* Public API only: exercise two kernels in one process, one per thread. */
#include <cyllene/cyllene.h>

typedef struct {
    const CylleneSpec *spec;
    CylleneTransport transport;
    GAsyncQueue *started;
    gint64 expired_at;
} Trial;

static CylleneKernel *start(const Trial *trial)
{
    g_autoptr(GError) error = NULL;
    CylleneKernel *kernel = cyllene_kernel_start_with_transport(
        trial->spec, NULL, trial->transport, 30000, NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(kernel);
    return kernel;
}

static gboolean notify(const CylleneEvent *event, gpointer data, GError **error)
{
    (void)error;
    if (g_str_equal(event->type, "stream"))
        g_async_queue_push(data, g_strdup(event->session));
    return TRUE;
}

static gpointer timeout_worker(gpointer data)
{
    Trial *trial = data;
    g_autoptr(CylleneKernel) kernel = start(trial);
    g_autoptr(GError) error = NULL;
    CylleneExecution options = { .timeout_ms = 1500, .on_event = notify, .user_data = trial->started };
    const char *code = "import time; x = 99; print('ready', flush=True); time.sleep(30)";
    gint64 begin = g_get_monotonic_time();
    CylleneResult result = cyllene_kernel_execute(kernel, code, &options, NULL, &error);
    trial->expired_at = g_get_monotonic_time();
    g_assert_cmpint(result, ==, CYLLENE_FAILED);
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT);
    g_assert_cmpint(trial->expired_at - begin, >=, 1400 * G_TIME_SPAN_MILLISECOND);
    g_assert_cmpint(trial->expired_at - begin, <, 5 * G_TIME_SPAN_SECOND);
    g_clear_error(&error);

    /* Unlike an interrupt, an expired request must not accept another cell. */
    result = cyllene_kernel_execute(kernel, "1 + 1", NULL, NULL, &error);
    g_assert_cmpint(result, ==, CYLLENE_FAILED);
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_PENDING);
    g_clear_error(&error);
    g_assert_true(cyllene_kernel_shutdown(kernel, &error));
    g_assert_no_error(error);
    g_assert_true(cyllene_kernel_shutdown(kernel, &error));
    g_assert_no_error(error);
    return NULL;
}

typedef struct {
    CylleneTransport transport;
    GMainLoop *loop;
    GCancellable *interrupt;
    GCancellable *cancel;
    gboolean answered;
} AsyncTrial;

static void stopped(GObject *source, GAsyncResult *result, gpointer data)
{
    AsyncTrial *trial = data;
    g_autoptr(GError) error = NULL;
    g_assert_true(cyllene_session_shutdown_finish(CYLLENE_SESSION(source), result, &error));
    g_assert_no_error(error);
    g_main_loop_quit(trial->loop);
}

static const char state[] = "[x + 1, pid, os.getpid()]";

static gboolean check_state(const CylleneEvent *event, gpointer data, GError **error)
{
    (void)error;
    if (g_str_equal(event->type, "execute_result")) {
        JsonObject *bundle = json_object_get_object_member(event->content, "data");
        g_autoptr(JsonNode) result = json_from_string(json_object_get_string_member(bundle, "text/plain"), NULL);
        g_assert_true(result && JSON_NODE_HOLDS_ARRAY(result));
        JsonArray *values = json_node_get_array(result);
        g_assert_cmpuint(json_array_get_length(values), ==, 3);
        for (guint i = 0; i < 3; i++)
            g_assert_true(json_node_get_value_type(json_array_get_element(values, i)) == G_TYPE_INT64);
        g_assert_cmpint(json_array_get_int_element(values, 0), ==, 42);
        g_assert_cmpint(json_array_get_int_element(values, 1), ==, json_array_get_int_element(values, 2));
        *(gboolean *)data = TRUE;
    }
    return TRUE;
}

static gboolean observe(const CylleneEvent *event, gpointer data, GError **error)
{
    AsyncTrial *trial = data;
    g_assert_true(g_main_context_is_owner(g_main_loop_get_context(trial->loop)));
    if (g_str_equal(event->type, "stream")) {
        /* Interrupt once, then abandon the final running request. */
        if (trial->answered)
            g_cancellable_cancel(trial->cancel);
        else
            g_cancellable_cancel(trial->interrupt);
    }
    return check_state(event, &trial->answered, error);
}

static void cell_done(GObject *source, GAsyncResult *result, gpointer data)
{
    AsyncTrial *trial = data;
    CylleneSession *session = CYLLENE_SESSION(source);
    g_autoptr(GError) error = NULL;
    CylleneResult status = cyllene_session_execute_finish(session, result, &error);
    CylleneExecution options = { .timeout_ms = 5000, .on_event = observe, .user_data = trial };
    if (g_cancellable_is_cancelled(trial->cancel)) {
        g_assert_cmpint(status, ==, CYLLENE_FAILED);
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
        cyllene_session_shutdown_async(session, stopped, trial);
    } else if (trial->answered) {
        g_assert_no_error(error);
        g_assert_cmpint(status, ==, CYLLENE_OK);
        cyllene_session_execute_async(session, "print('running', flush=True); time.sleep(30)",
                                      &options, trial->cancel, cell_done, trial);
    } else {
        g_assert_no_error(error);
        g_assert_true(g_cancellable_is_cancelled(trial->interrupt));
        g_assert_cmpint(status, ==, CYLLENE_CELL_ERROR);
        cyllene_session_execute_async(session, state, &options, NULL, cell_done, trial);
    }
}

static void started(GObject *source, GAsyncResult *result, gpointer data)
{
    g_assert_null(source);
    AsyncTrial *trial = data;
    g_autoptr(GError) error = NULL;
    g_autoptr(CylleneSession) session = cyllene_session_start_finish(result, &error);
    g_assert_no_error(error);
    g_assert_nonnull(cyllene_session_info(session)->language_name);
    CylleneExecution options = { .timeout_ms = 5000, .interrupt = trial->interrupt,
                                 .on_event = observe, .user_data = trial };
    const char *code = "import os, time; pid = os.getpid(); x = 41; print('ready', flush=True); time.sleep(30)";
    cyllene_session_execute_async(session, code, &options, NULL, cell_done, trial);
}

static void discovered(GObject *source, GAsyncResult *result, gpointer data)
{
    g_assert_null(source);
    AsyncTrial *trial = data;
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) specs = cyllene_discover_finish(result, &error);
    g_assert_no_error(error);
    for (guint i = 0; i < specs->len; i++) {
        const CylleneSpec *spec = specs->pdata[i];
        if (g_str_equal(cyllene_spec_id(spec), "python3")) {
            cyllene_session_start_async(spec, NULL, trial->transport, 30000, NULL, started, trial);
            return;
        }
    }
    g_error("Missing python3 kernel");
}

static void async_trial(CylleneTransport transport)
{
    g_autoptr(GMainLoop) loop = g_main_loop_new(NULL, FALSE);
    g_autoptr(GCancellable) interrupt = g_cancellable_new();
    g_autoptr(GCancellable) cancel = g_cancellable_new();
    AsyncTrial trial = { .transport = transport, .loop = loop, .interrupt = interrupt, .cancel = cancel };
    cyllene_discover_async(NULL, discovered, &trial);
    g_main_loop_run(loop);
    g_assert_true(trial.answered);
}

int main(int argc, char **argv)
{
    g_assert_cmpint(argc, ==, 2);
    g_assert_true(g_str_equal(argv[1], "tcp") || g_str_equal(argv[1], "ipc"));
    g_autoptr(GPtrArray) specs = cyllene_discover();
    g_autoptr(GAsyncQueue) started = g_async_queue_new_full(g_free);
    Trial trial = { .started = started, .transport = g_str_equal(argv[1], "ipc")
        ? CYLLENE_TRANSPORT_IPC : CYLLENE_TRANSPORT_TCP };
    for (guint i = 0; i < specs->len; i++)
        if (g_str_equal(cyllene_spec_id(specs->pdata[i]), "python3"))
            trial.spec = specs->pdata[i];
    g_assert_nonnull(trial.spec);
    g_autoptr(CylleneKernel) kernel = start(&trial);
    g_autoptr(GError) error = NULL;
    /* Separate queues: a split stream in one session cannot wake the other. */
    g_autoptr(GAsyncQueue) primary = g_async_queue_new_full(g_free);
    CylleneExecution options = { .timeout_ms = 5000, .on_event = notify, .user_data = primary };
    const char *setup = "import os; pid = os.getpid(); x = 41; print('ready', flush=True)";
    CylleneResult result = cyllene_kernel_execute(kernel, setup, &options, NULL, &error);
    g_assert_no_error(error);
    g_assert_cmpint(result, ==, CYLLENE_OK);
    g_autofree char *first = g_async_queue_try_pop(primary);
    g_assert_nonnull(first);

    /* Wait for actual code execution, not a guessed startup delay. */
    GThread *worker = g_thread_new("deadline", timeout_worker, &trial);
    g_autofree char *second = g_async_queue_timeout_pop(started, 35 * G_TIME_SPAN_SECOND);
    g_assert_nonnull(second);
    g_assert_cmpstr(first, !=, second);
    gboolean answered = FALSE;
    options.on_event = check_state;
    options.user_data = &answered;
    result = cyllene_kernel_execute(kernel, state, &options, NULL, &error);
    gint64 finished = g_get_monotonic_time();
    g_thread_join(worker);
    g_assert_no_error(error);
    g_assert_cmpint(result, ==, CYLLENE_OK);
    g_assert_true(answered);
    g_assert_cmpint(finished, <, trial.expired_at);
    answered = FALSE;
    result = cyllene_kernel_execute(kernel, state, &options, NULL, &error);
    g_assert_no_error(error);
    g_assert_cmpint(result, ==, CYLLENE_OK);
    g_assert_true(answered);

    /* A dead kernel cannot send idle or a shell reply. Report its exit code. */
    result = cyllene_kernel_execute(kernel, "os._exit(37)", &options, NULL, &error);
    g_assert_cmpint(result, ==, CYLLENE_FAILED);
    g_assert_error(error, G_SPAWN_EXIT_ERROR, 37);
    g_clear_error(&error);
    g_assert_true(cyllene_kernel_shutdown(kernel, &error));
    g_assert_no_error(error);
    async_trial(trial.transport);
    return 0;
}
