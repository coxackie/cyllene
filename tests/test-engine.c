#include "pending.h"
#include "spec.h"
#include "wire.h"

#include <errno.h>
#include <glib/gstdio.h>
#include <poll.h>
#include <signal.h>
#include <string.h>
#include <sys/pidfd.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>
#include <zmq.h>

static char *root;
static GPtrArray *specs;

static void fixture(const char *data, const char *id, const char *json)
{
    g_autofree char *dir = g_build_filename(data, "kernels", id, NULL);
    g_autofree char *path = g_build_filename(dir, "kernel.json", NULL);
    g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
    g_assert_true(g_file_set_contents(path, json, -1, NULL));
}

static void remove_tree(const char *path)
{
    g_autoptr(GDir) dir = g_dir_open(path, 0, NULL);
    if (!dir) {
        g_assert_cmpint(g_remove(path), ==, 0);
        return;
    }
    const char *name;
    while ((name = g_dir_read_name(dir))) {
        g_autofree char *child = g_build_filename(path, name, NULL);
        remove_tree(child);
    }
    g_assert_cmpint(g_rmdir(path), ==, 0);
}

static const CylleneSpec *find_spec(const char *id)
{
    for (guint i = 0; i < specs->len; i++)
        if (g_str_equal(cyllene_spec_id(specs->pdata[i]), id))
            return specs->pdata[i];
    return NULL;
}

static void peer_fixture(const char *id, const char *handshake, const char *mode)
{
    g_autofree char *json = g_strdup_printf(
        "{\"display_name\":\"Synthetic\",\"language\":\"test\",\"interrupt_mode\":\"%s\","
        "\"argv\":[\"{resource_dir}/peer\",\"{connection_file}\",\"%s\"]}", mode, handshake);
    fixture(root, id, json);
    g_autofree char *peer = g_test_build_filename(G_TEST_BUILT, "synthetic-kernel", NULL);
    g_autofree char *target = g_canonicalize_filename(peer, NULL);
    g_autofree char *link = g_build_filename(root, "kernels", id, "peer", NULL);
    g_assert_cmpint(symlink(target, link), ==, 0);
}

static void setup(void)
{
    root = g_dir_make_tmp("cyllene-test-XXXXXX", NULL);
    g_assert_nonnull(root);
    g_autofree char *user = g_build_filename(root, "user", NULL);
    g_autofree char *path = g_strconcat(":", root, "::", user, NULL);
    g_setenv("JUPYTER_PATH", path, TRUE);
    g_setenv("JUPYTER_DATA_DIR", user, TRUE);
    g_setenv("CYLLENE_TEST_ROOT", root, TRUE);
    fixture(root, "cy-test-command",
            "{\"display_name\":\"Preferred\",\"language\":\"test\",\"interrupt_mode\":\"message\","
            "\"argv\":[\"{resource_dir}/run\",\"--file={connection_file}\",\"{connection_file}\"],"
            "\"env\":{\"CY_TEST_DIR\":\"${CYLLENE_TEST_ROOT}/sub\"}}");
    fixture(user, "cy-test-command",
            "{\"display_name\":\"Shadowed\",\"language\":\"test\",\"argv\":[\"bad\"]}");
    fixture(user, "cy-test-invalid", "{\"display_name\":3,\"argv\":[false]}");
    fixture(user, "cy-test-placeholder",
            "{\"display_name\":\"Bad\",\"language\":\"test\",\"argv\":[\"false\"]}");
    fixture(user, "cy-test-mode",
            "{\"display_name\":\"Bad\",\"language\":\"test\",\"argv\":[\"false\"],\"interrupt_mode\":\"bad\"}");
    fixture(user, "cy-test-process",
            "{\"display_name\":\"Child\",\"language\":\"test\",\"env\":{\"CY_CHILD\":\"yes\"},"
            "\"argv\":[\"/bin/sh\",\"-c\",\"test $CY_CHILD = yes || exit 1; "
            "test $JPY_PARENT_PID = $PPID || exit 2; "
            "printf '%s\\\\n' $$ \\\"${0#--file=}\\\" > marker; "
            "if test -f exit-now; then exit 42; fi; exec sleep 30\",\"--file={connection_file}\"]}");
    peer_fixture("cy-synthetic", "missed-idle", "message");
    peer_fixture("cy-signal", "missed-idle", "signal");
    peer_fixture("cy-slow", "delayed-idle", "message");
    peer_fixture("cy-empty", "empty-features", "message");
    peer_fixture("cy-idle", "idle-exit", "message");
    peer_fixture("cy-helpers", "helpers", "message");
    peer_fixture("cy-overlap", "overlap", "message");
    peer_fixture("cy-lost", "lost-busy-idle", "message");
    specs = cyllene_discover();
}

static void discovery(void)
{
    for (guint i = 1; i < specs->len; i++)
        g_assert_cmpstr(cyllene_spec_id(specs->pdata[i-1]), <, cyllene_spec_id(specs->pdata[i]));
    g_assert_null(find_spec("cy-test-invalid"));
    const CylleneSpec *spec = find_spec("cy-test-command");
    g_assert_nonnull(spec);
    g_assert_cmpstr(cyllene_spec_display_name(spec), ==, "Preferred");
    g_assert_cmpstr(cyllene_spec_language(spec), ==, "test");
    g_auto(GStrv) argv = NULL;
    g_auto(GStrv) envp = NULL;
    gboolean by_message;
    g_assert_true(cy_spec_command(spec, "/a b", &argv, &envp, &by_message, NULL));
    g_assert_true(by_message);
    g_autofree char *exe = g_build_filename(root, "kernels/cy-test-command/run", NULL);
    g_autofree char *sub = g_build_filename(root, "sub", NULL);
    g_assert_cmpstr(argv[0], ==, exe);
    g_assert_cmpstr(argv[1], ==, "--file=/a b");
    g_assert_cmpstr(argv[2], ==, "/a b");
    g_assert_null(argv[3]);
    g_assert_cmpstr(g_environ_getenv(envp, "CY_TEST_DIR"), ==, sub);
}

static void bad_specs(void)
{
    g_autoptr(GError) error = NULL;
    g_assert_null(cyllene_kernel_start(find_spec("cy-test-mode"), NULL, 100, NULL, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
    g_clear_error(&error);
    g_assert_null(cyllene_kernel_start(find_spec("cy-test-placeholder"), NULL, 100, NULL, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
}

static void completion(void)
{
    g_autoptr(JsonObject) idle = json_object_new();
    g_autoptr(JsonObject) reply = json_object_new();
    json_object_set_string_member(idle, "execution_state", "idle");
    CylleneEvent events[] = { { "s", "r", "status", idle, NULL },
                              { "s", "r", "execute_reply", reply, NULL } };
    CyChannel channels[] = { CY_IOPUB, CY_SHELL };
    for (int ok = 0; ok <= 1; ok++) {
        json_object_set_string_member(reply, "status", ok ? "ok" : "error");
        for (int first = 0; first <= 1; first++) {
            CyPending p = { .session = "s", .request = "r", .reply_type = "execute_reply" };
            g_assert_true(cy_pending_accept(&p, channels[first], &events[first]));
            g_assert_false(cy_pending_done(&p));
            g_assert_true(cy_pending_accept(&p, channels[!first], &events[!first]));
            g_assert_true(cy_pending_done(&p));
            g_assert_cmpint(p.ok, ==, ok);
        }
    }
}

static void routing(void)
{
    CyPending p = { .session = "new", .request = "id", .reply_type = "execute_reply" };
    g_autoptr(JsonObject) content = json_object_new();
    json_object_set_string_member(content, "execution_state", "idle");
    CylleneEvent stale[] = {
        { "old", "id", "status", content, NULL }, { "new", "other", "status", content, NULL },
        { NULL, NULL, "status", content, NULL }, {0},
    };
    for (guint i = 0; i < G_N_ELEMENTS(stale); i++) {
        g_assert_false(cy_pending_accept(&p, CY_IOPUB, &stale[i]));
        stale[i].type = "execute_reply";
        g_assert_false(cy_pending_accept(&p, CY_SHELL, &stale[i]));
    }
    CylleneEvent event = { "new", "id", "status", content, NULL };
    g_assert_false(cy_pending_accept(&p, CY_SHELL, &event));
    json_object_set_string_member(content, "execution_state", "busy");
    g_assert_true(cy_pending_accept(&p, CY_IOPUB, &event));
    g_assert_true(p.busy);
    g_assert_false(p.replied);
    g_assert_false(p.idle);
}

typedef struct {
    GString *iopub;
    GString *reply;
    GCancellable *interrupt;
} Trace;

static gboolean record(const CylleneEvent *event, gpointer data, GError **error)
{
    (void)error;
    Trace *trace = data;
    g_assert_nonnull(event->content);
    if (g_str_equal(event->type, "execute_reply")) {
        g_string_append(trace->reply, cy_string(event->content, "status"));
        return TRUE;
    }
    const char *name = event->type;
    if (g_str_equal(name, "status")) {
        name = cy_string(event->content, "execution_state");
        if (trace->interrupt && g_str_equal(name, "busy"))
            g_cancellable_cancel(trace->interrupt);
    } else if (g_str_equal(name, "stream")) {
        g_assert_cmpstr(cy_string(event->content, "text"), ==, "late");
    } else if (g_str_equal(name, "vendor_reply")) {
        g_assert_cmpstr(event->content_json, ==, "{\"status\":\"a\\u0000b\"}");
    } else if (g_str_equal(name, "future_extension")) {
        g_assert_cmpint(json_object_get_int_member(event->content, "custom"), ==, 42);
    } else if (g_str_equal(name, "display_data")) {
        JsonObject *bundle = json_object_get_object_member(event->content, "data");
        g_assert_cmpstr(cy_string(bundle, "text/plain"), ==, "42");
        JsonObject *extra = json_object_get_object_member(bundle, "application/x-test");
        g_assert_cmpint(json_object_get_int_member(extra, "x"), ==, 1);
    }
    if (trace->iopub->len)
        g_string_append_c(trace->iopub, ' ');
    g_string_append(trace->iopub, name);
    return TRUE;
}

static void scenario(CylleneKernel *kernel, const char *code, CylleneResult expected,
                     const char *reply, const char *output)
{
    g_autoptr(GString) iopub = g_string_new(NULL);
    g_autoptr(GString) shell = g_string_new(NULL);
    g_autoptr(GCancellable) token = g_str_equal(code, "interrupt") ? g_cancellable_new() : NULL;
    Trace trace = { iopub, shell, token };
    CylleneExecution options = { .timeout_ms = expected == CYLLENE_FAILED ? 400 : 3000,
                                 .interrupt = token, .on_event = record, .user_data = &trace };
    g_autoptr(GError) error = NULL;
    CylleneResult result = cyllene_kernel_execute(kernel, code, &options, NULL, &error);
    if (expected == CYLLENE_FAILED)
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT);
    else
        g_assert_no_error(error);
    g_assert_cmpint(result, ==, expected);
    /* Check each channel independently: their delivery order is not guaranteed. */
    g_assert_cmpstr(shell->str, ==, reply);
    g_assert_cmpstr(iopub->str, ==, output);
}

static CylleneKernel *start_peer(const char *id, CylleneTransport transport)
{
    g_autoptr(GError) error = NULL;
    CylleneKernel *kernel = cyllene_kernel_start_with_transport(
        find_spec(id), root, transport, 5000, NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(kernel);
    return kernel;
}

static void delayed_idle(void)
{
    g_autoptr(CylleneKernel) kernel = start_peer("cy-slow", CYLLENE_TRANSPORT_IPC);
    const CylleneKernelInfo *info = cyllene_kernel_info(kernel);
    g_assert_null(info->supported_features);
    g_assert_null(info->language_name);
    scenario(kernel, "reply-first", CYLLENE_OK, "ok", "busy stream future_extension idle");
    g_autoptr(GError) error = NULL;
    g_assert_true(cyllene_kernel_shutdown(kernel, &error));
    g_assert_no_error(error);
}

static void kernel_info(void)
{
    g_autoptr(CylleneKernel) kernel = start_peer("cy-synthetic", CYLLENE_TRANSPORT_IPC);
    const CylleneKernelInfo *info = cyllene_kernel_info(kernel);
    g_assert_cmpstr(info->protocol_version, ==, "5.5");
    g_assert_cmpstr(info->implementation, ==, "synthetic");
    g_assert_cmpstr(info->implementation_version, ==, "1.2");
    g_assert_cmpstr(info->language_name, ==, "example");
    g_assert_cmpstr(info->language_version, ==, "3.4");
    g_assert_cmpstr(info->mimetype, ==, "text/x-example");
    g_assert_cmpstr(info->file_extension, ==, ".ex");
    g_assert_true(g_strv_contains(info->supported_features, "debugger"));
    g_assert_true(g_strv_contains(info->supported_features, "future feature"));
    g_assert_false(g_strv_contains(info->supported_features, "stale"));
    g_assert_true(json_object_is_immutable(info->content));
    g_assert_true(json_object_has_member(info->content, "vendor"));
    g_autoptr(GError) error = NULL;
    g_assert_true(cyllene_kernel_shutdown(kernel, &error));
    g_assert_no_error(error);
    g_assert_true(info == cyllene_kernel_info(kernel));
    g_assert_nonnull(strstr(info->content_json, "a\\u0000b"));
    g_assert_cmpstr(info->supported_features[1], ==, "future feature");
}

static char *info_output(const char *first, const char *second, const char *third, int status)
{
    g_autofree char *cli = g_test_build_filename(G_TEST_BUILT, "cyllene", NULL);
    g_autoptr(GError) error = NULL;
    g_autoptr(GSubprocess) child = g_subprocess_new(
        G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE, &error,
        cli, "info", first, second, third, NULL);
    g_assert_no_error(error);
    g_autofree char *out = NULL;
    g_autofree char *err = NULL;
    g_assert_true(g_subprocess_communicate_utf8(child, NULL, NULL, &out, &err, &error));
    g_assert_no_error(error);
    g_assert_true(g_subprocess_get_if_exited(child));
    g_assert_cmpint(g_subprocess_get_exit_status(child), ==, status);
    if (status)
        g_assert_nonnull(strstr(err, "Usage:"));
    else
        g_assert_cmpstr(err, ==, "");
    return g_steal_pointer(&out);
}

static void info_cli(void)
{
    g_autofree char *raw = info_output("cy-synthetic", "--tcp", NULL, 0);
    g_autoptr(JsonNode) result = json_from_string(raw, NULL);
    g_assert_nonnull(result);
    g_assert_cmpstr(cy_string(json_node_get_object(result), "implementation"), ==, "synthetic");
    g_assert_nonnull(strstr(raw, "a\\u0000b"));
    g_autofree char *text = info_output("--ipc", "cy-synthetic", "--plain", 0);
    g_assert_cmpstr(text, ==, "Protocol: 5.5\nImplementation: synthetic 1.2\nLanguage: example 3.4\n"
                             "MIME type: text/x-example\nFile extension: .ex\nFeatures: debugger, future feature\n");
    g_autofree char *empty = info_output("cy-empty", "--plain", NULL, 0);
    g_assert_nonnull(strstr(empty, "Language: not reported\n"));
    g_assert_nonnull(strstr(empty, "Features: none advertised\n"));
    g_autofree char *missing = info_output("--plain", "cy-slow", NULL, 0);
    g_assert_nonnull(strstr(missing, "Features: not reported\n"));
    g_autofree char *extra = info_output("cy-synthetic", "reply-first", NULL, 1);
    g_assert_cmpstr(extra, ==, "");
}

static void protocol(gconstpointer data)
{
    g_autoptr(CylleneKernel) kernel = start_peer("cy-synthetic", GPOINTER_TO_INT(data));
    scenario(kernel, "reply-first", CYLLENE_OK, "ok", "busy stream future_extension idle");
    scenario(kernel, "idle-first", CYLLENE_CELL_ERROR, "abort", "busy idle");
    scenario(kernel, "interrupt", CYLLENE_CELL_ERROR, "error", "busy error idle");
    scenario(kernel, "routing", CYLLENE_OK, "ok", "busy display_data idle");
    g_autoptr(GError) error = NULL;
    g_assert_true(cyllene_kernel_shutdown(kernel, &error));
    g_assert_no_error(error);
}

static void overlapping_probes(gconstpointer data)
{
    CylleneTransport transport = GPOINTER_TO_INT(data);
    const char *specs[] = { "cy-lost", "cy-overlap" };
    for (guint i = 0; i < G_N_ELEMENTS(specs); i++) {
        g_autoptr(CylleneKernel) kernel = start_peer(specs[i], transport);
        g_assert_cmpstr(cyllene_kernel_info(kernel)->implementation, ==, i ? "first" : "second");
        scenario(kernel, "reply-first", CYLLENE_OK, "ok", "busy stream future_extension idle");
        g_assert_true(cyllene_kernel_shutdown(kernel, NULL));
    }
}

static void unique_reply(gconstpointer data)
{
    g_autoptr(CylleneKernel) k = start_peer("cy-synthetic", GPOINTER_TO_INT(data));
    scenario(k, "wrong-channel", CYLLENE_OK, "ok", "busy stream idle");
    scenario(k, "duplicate", CYLLENE_CELL_ERROR, "error", "busy stream idle");
    scenario(k, "ok-first", CYLLENE_OK, "ok", "busy stream idle");
    scenario(k, "extensions", CYLLENE_OK, "ok", "busy vendor_reply stream idle");
    g_assert_true(cyllene_kernel_shutdown(k, NULL));
}

static void truncated_status(gconstpointer data)
{
    const char *cases[] = { "nul-status", "nul-idle" };
    for (guint i = 0; i < G_N_ELEMENTS(cases); i++) {
        g_autoptr(CylleneKernel) k = start_peer("cy-synthetic", GPOINTER_TO_INT(data));
        g_autoptr(GError) error = NULL;
        CylleneExecution options = { .timeout_ms = 2000 };
        g_assert_cmpint(cyllene_kernel_execute(k, cases[i], &options, NULL, &error), ==, CYLLENE_FAILED);
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
        g_clear_error(&error);
        g_assert_true(cyllene_kernel_shutdown(k, &error));
        g_assert_no_error(error);
    }
}

static void truncated_offsets(gconstpointer data)
{
    g_autoptr(CylleneKernel) k = start_peer("cy-synthetic", GPOINTER_TO_INT(data));
    const char *cases[] = { "nul-start", "nul-end", "nul-shadow" };
    for (guint i = 0; i < G_N_ELEMENTS(cases); i++) {
        CylleneEditorRequest request = { .code = cases[i], .cursor_pos = 1, .timeout_ms = 2000 };
        g_autoptr(GError) error = NULL;
        g_test_message("%s", request.code);
        g_assert_null(cyllene_kernel_complete(k, &request, NULL, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
    }
    CylleneEditorRequest request = { .code = "literal-match", .timeout_ms = 2000 };
    g_autoptr(CylleneCompletion) valid = cyllene_kernel_complete(k, &request, NULL, NULL);
    g_assert_nonnull(valid);
    g_assert_cmpint(valid->cursor_start, ==, 0);
    g_assert_cmpint(valid->cursor_end, ==, 0);
    g_assert_nonnull(strstr(valid->reply.content_json, "cursor_end\\u0000suffix"));
    g_assert_true(cyllene_kernel_shutdown(k, NULL));
}

static void truncated_match(gconstpointer data)
{
    g_autoptr(CylleneKernel) k = start_peer("cy-synthetic", GPOINTER_TO_INT(data));
    g_autoptr(GError) error = NULL;
    CylleneEditorRequest request = { .code = "nul-match", .timeout_ms = 2000 };
    g_assert_null(cyllene_kernel_complete(k, &request, NULL, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
    g_clear_error(&error);
    request.code = "nul-indent";
    g_assert_null(cyllene_kernel_is_complete(k, &request, NULL, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
    g_clear_error(&error);
    request.code = "literal-match";
    g_autoptr(CylleneCompletion) c = cyllene_kernel_complete(k, &request, NULL, &error);
    g_assert_no_error(error);
    g_assert_cmpstr(c->matches[0], ==, "abc\\u0000suffix");
    g_assert_cmpstr(c->matches[1], ==, "␀");
    g_assert_nonnull(strstr(c->reply.content_json, "a\\u0000b"));
    scenario(k, "extensions", CYLLENE_OK, "ok", "busy vendor_reply stream idle");
    g_assert_true(cyllene_kernel_shutdown(k, NULL));
}

static void incomplete(gconstpointer data)
{
    const char *missing = data;
    g_autoptr(CylleneKernel) kernel = start_peer("cy-synthetic", CYLLENE_TRANSPORT_IPC);
    if (g_str_equal(missing, "no-idle"))
        scenario(kernel, missing, CYLLENE_FAILED, "ok", "busy");
    else
        scenario(kernel, missing, CYLLENE_FAILED, "", "busy idle");
    g_autoptr(GError) error = NULL;
    g_assert_true(cyllene_kernel_shutdown(kernel, &error));
    g_assert_no_error(error);
}

typedef struct {
    GMainContext *context;
    GThread *thread;
    GSource *watchdog;
    CylleneSession *session;
    GAsyncResult *ready;
    guint completed;
    guint exits;
} SessionTest;

typedef struct {
    SessionTest *test;
    Trace trace;
    CylleneResult result;
    GError *error;
    guint order;
    guint exits_at_completion;
} Request;

static gboolean session_timeout(gpointer data)
{
    (void)data;
    g_error("Timed out waiting for a session callback");
}

static void session_context(SessionTest *test)
{
    test->thread = g_thread_self();
    test->context = g_main_context_new();
    g_main_context_push_thread_default(test->context);
    test->watchdog = g_timeout_source_new_seconds(15);
    g_source_set_callback(test->watchdog, session_timeout, NULL, NULL);
    g_source_attach(test->watchdog, test->context);
}

static void session_clear(SessionTest *test)
{
    g_clear_object(&test->session);
    g_source_destroy(test->watchdog);
    g_source_unref(test->watchdog);
    g_main_context_pop_thread_default(test->context);
    g_main_context_unref(test->context);
}

static void check_context(SessionTest *test)
{
    g_assert_true(g_thread_self() == test->thread);
    g_assert_true(g_main_context_get_thread_default() == test->context);
}

static void session_ready(GObject *source, GAsyncResult *result, gpointer data)
{
    SessionTest *test = data;
    check_context(test);
    g_assert_true(source == (GObject *)test->session);
    g_assert_null(test->ready);
    test->ready = g_object_ref(result);
}

static GAsyncResult *wait_ready(SessionTest *test)
{
    while (!test->ready)
        g_main_context_iteration(test->context, TRUE);
    return g_steal_pointer(&test->ready);
}

static void start_session(SessionTest *test, const char *id, CylleneTransport transport)
{
    session_context(test);
    cyllene_session_start_async(find_spec(id), root, transport, 5000, NULL, session_ready, test);
    g_autoptr(GAsyncResult) result = wait_ready(test);
    g_autoptr(GError) error = NULL;
    test->session = cyllene_session_start_finish(result, &error);
    g_assert_no_error(error);
    g_assert_nonnull(test->session);
}

static void session_start(SessionTest *test)
{
    start_session(test, "cy-synthetic", CYLLENE_TRANSPORT_IPC);
}

static void session_stop(SessionTest *test)
{
    gint64 start = g_get_monotonic_time();
    cyllene_session_shutdown_async(test->session, session_ready, test);
    g_assert_cmpint(g_get_monotonic_time() - start, <, G_TIME_SPAN_SECOND);
    g_assert_null(test->ready);
    g_autoptr(GAsyncResult) result = wait_ready(test);
    g_autoptr(GError) error = NULL;
    g_assert_true(cyllene_session_shutdown_finish(test->session, result, &error));
    g_assert_no_error(error);
}

static gboolean session_event(const CylleneEvent *event, gpointer data, GError **error)
{
    Request *request = data;
    check_context(request->test);
    g_assert_cmpuint(request->order, ==, 0);
    return record(event, &request->trace, error);
}

static void executed(GObject *source, GAsyncResult *result, gpointer data)
{
    Request *request = data;
    SessionTest *test = request->test;
    check_context(test);
    g_assert_true(source == (GObject *)test->session);
    g_assert_cmpuint(request->order, ==, 0);
    request->order = ++test->completed;
    request->exits_at_completion = test->exits;
    request->result = cyllene_session_execute_finish(test->session, result, &request->error);
}

static void submit(SessionTest *test, Request *request, const char *code,
                   GCancellable *interrupt, GCancellable *cancel)
{
    *request = (Request){ .test = test, .trace = { g_string_new(NULL), g_string_new(NULL), interrupt } };
    CylleneExecution options = { .timeout_ms = 3000, .interrupt = interrupt,
                                 .on_event = session_event, .user_data = request };
    cyllene_session_execute_async(test->session, code, &options, cancel, executed, request);
}

static void expect_request(Request *request, CylleneResult expected, int code,
                           const char *reply, const char *output)
{
    while (!request->order)
        g_main_context_iteration(request->test->context, TRUE);
    if (expected == CYLLENE_FAILED)
        g_assert_error(request->error, G_IO_ERROR, code);
    else
        g_assert_no_error(request->error);
    g_assert_cmpint(request->result, ==, expected);
    if (reply)
        g_assert_cmpstr(request->trace.reply->str, ==, reply);
    g_assert_cmpstr(request->trace.iopub->str, ==, output);
    g_clear_error(&request->error);
    g_string_free(request->trace.reply, TRUE);
    g_string_free(request->trace.iopub, TRUE);
}

static void session_fifo(void)
{
    SessionTest test = {0};
    session_start(&test);
    Request first, second, third;
    submit(&test, &first, "reply-first", NULL, NULL);
    submit(&test, &second, "idle-first", NULL, NULL);
    submit(&test, &third, "routing", NULL, NULL);
    expect_request(&first, CYLLENE_OK, 0, "ok", "busy stream future_extension idle");
    expect_request(&second, CYLLENE_CELL_ERROR, 0, "abort", "busy idle");
    expect_request(&third, CYLLENE_OK, 0, "ok", "busy display_data idle");
    g_assert_cmpuint(first.order, <, second.order);
    g_assert_cmpuint(second.order, <, third.order);
    session_stop(&test);
    session_clear(&test);
}

static void session_interrupt(void)
{
    SessionTest test = {0};
    session_start(&test);
    g_autoptr(GCancellable) interrupt = g_cancellable_new();
    g_autoptr(GCancellable) cancel = g_cancellable_new();
    Request active, queued, next;
    submit(&test, &active, "interrupt", interrupt, NULL);
    /* The peer waits for record() to interrupt on busy and rejects unknown cells. */
    submit(&test, &queued, "must-not-run", NULL, cancel);
    g_cancellable_cancel(cancel);
    expect_request(&active, CYLLENE_CELL_ERROR, 0, "error", "busy error idle");
    expect_request(&queued, CYLLENE_FAILED, G_IO_ERROR_CANCELLED, "", "");
    submit(&test, &next, "routing", NULL, NULL);
    expect_request(&next, CYLLENE_OK, 0, "ok", "busy display_data idle");
    session_stop(&test);
    session_clear(&test);
}

static void session_busy_shutdown(void)
{
    SessionTest test = {0};
    session_start(&test);
    Request active, queued, late;
    /* Wait for shutdown's drain to interrupt the active cell. */
    submit(&test, &active, "interrupt", NULL, NULL);
    submit(&test, &queued, "must-not-run", NULL, NULL);
    while (!active.trace.iopub->len)
        g_main_context_iteration(test.context, TRUE);
    g_assert_cmpstr(active.trace.iopub->str, ==, "busy");
    g_assert_cmpuint(active.order, ==, 0);
    session_stop(&test);
    expect_request(&active, CYLLENE_FAILED, G_IO_ERROR_CANCELLED, "", "busy");
    expect_request(&queued, CYLLENE_FAILED, G_IO_ERROR_CANCELLED, "", "");
    submit(&test, &late, "must-not-run", NULL, NULL);
    expect_request(&late, CYLLENE_FAILED, G_IO_ERROR_CLOSED, "", "");
    session_stop(&test);
    g_assert_cmpstr(cyllene_session_info(test.session)->implementation, ==, "synthetic");
    session_clear(&test);
}

static gboolean reject_event(const CylleneEvent *event, gpointer data, GError **error)
{
    check_context(data);
    g_assert_cmpstr(cy_string(event->content, "execution_state"), ==, "busy");
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NO_SPACE, "Output sink full");
    return FALSE;
}

static void session_event_error(void)
{
    SessionTest test = {0};
    session_start(&test);
    CylleneExecution options = { .timeout_ms = 3000, .on_event = reject_event, .user_data = &test };
    cyllene_session_execute_async(test.session, "interrupt", &options, NULL, session_ready, &test);
    g_autoptr(GAsyncResult) result = wait_ready(&test);
    g_autoptr(GError) error = NULL;
    g_assert_cmpint(cyllene_session_execute_finish(test.session, result, &error), ==, CYLLENE_FAILED);
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NO_SPACE);
    g_assert_cmpstr(error->message, ==, "Output sink full");
    Request late;
    submit(&test, &late, "must-not-run", NULL, NULL);
    expect_request(&late, CYLLENE_FAILED, G_IO_ERROR_CLOSED, "", "");
    session_stop(&test);
    session_clear(&test);
}

typedef struct {
    SessionTest *test;
    GCancellable *cancel;
    guint chunks, source, in_source;
    gboolean redrawn, idle, replied;
} Burst;

static gboolean redraw_once(gpointer data)
{
    Burst *burst = data;
    burst->redrawn = TRUE;
    return G_SOURCE_REMOVE;
}

static gboolean burst_event(const CylleneEvent *event, gpointer data, GError **error)
{
    (void)error;
    Burst *burst = data;
    check_context(burst->test);
    GSource *source = g_main_current_source();
    g_assert_cmpint(g_source_get_priority(source), >, G_PRIORITY_HIGH_IDLE + 20);
    if (g_str_equal(event->type, "execute_reply")) {
        burst->replied = TRUE;
    } else if (g_str_equal(event->type, "status")) {
        burst->idle = g_str_equal(cy_string(event->content, "execution_state"), "idle");
    } else {
        g_assert_cmpstr(event->type, ==, "stream");
        g_assert_false(burst->idle);
        if (burst->source != g_source_get_id(source)) {
            burst->source = g_source_get_id(source);
            burst->in_source = 0;
        }
        burst->in_source++;
        g_assert_cmpuint(burst->in_source, <=, 8);
        guint i = burst->chunks++;
        g_autofree char *expected = g_strdup_printf(
            "{\"name\":\"%s\",\"text\":\"%u\\u0000end\"}", i % 2 ? "stderr" : "stdout", i);
        g_assert_cmpstr(event->content_json, ==, expected);
        if (i == 0) {
            g_autoptr(GSource) redraw = g_idle_source_new();
            g_source_set_priority(redraw, G_PRIORITY_HIGH_IDLE + 20);
            g_source_set_callback(redraw, redraw_once, burst, NULL);
            g_source_attach(redraw, burst->test->context);
        }
        if (i >= 8)
            g_assert_true(burst->redrawn);
        if (burst->cancel && i == 10)
            g_cancellable_cancel(burst->cancel);
    }
    return TRUE;
}

static void session_burst(gconstpointer data)
{
    SessionTest test = {0};
    session_start(&test);
    g_autoptr(GCancellable) cancel = GPOINTER_TO_INT(data) ? g_cancellable_new() : NULL;
    Burst burst = { .test = &test, .cancel = cancel };
    CylleneExecution options = { .timeout_ms = 3000, .on_event = burst_event, .user_data = &burst };
    cyllene_session_execute_async(test.session, cancel ? "burst-interrupt" : "burst",
                                   &options, cancel, session_ready, &test);
    g_autoptr(GAsyncResult) result = wait_ready(&test);
    g_autoptr(GError) error = NULL;
    CylleneResult status = cyllene_session_execute_finish(test.session, result, &error);
    if (cancel) {
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
        g_assert_cmpint(status, ==, CYLLENE_FAILED);
    } else {
        g_assert_no_error(error);
        g_assert_cmpint(status, ==, CYLLENE_OK);
        g_assert_true(burst.idle && burst.replied);
    }
    session_stop(&test);
    g_assert_cmpuint(burst.chunks, ==, cancel ? 11 : 96);
    session_clear(&test);
}

static gboolean always_ready(gpointer data)
{
    (void)data;
    return G_SOURCE_CONTINUE;
}

static gboolean cancel_wait(gpointer data)
{
    g_cancellable_cancel(data);
    return G_SOURCE_REMOVE;
}

static void session_starved(gconstpointer data)
{
    SessionTest test = {0};
    session_start(&test);
    /* Prevent idle delivery indefinitely, but leave normal completions runnable. */
    g_autoptr(GSource) redraw = g_idle_source_new();
    g_source_set_priority(redraw, G_PRIORITY_HIGH_IDLE + 20);
    g_source_set_callback(redraw, always_ready, NULL, NULL);
    g_source_attach(redraw, test.context);
    g_autoptr(GCancellable) cancel = GPOINTER_TO_INT(data) ? g_cancellable_new() : NULL;
    if (cancel) {
        g_autoptr(GSource) timer = g_timeout_source_new(100);
        g_source_set_callback(timer, cancel_wait, cancel, NULL);
        g_source_attach(timer, test.context);
    }
    CylleneExecution options = { .timeout_ms = cancel ? 0 : 100, .on_event = reject_event, .user_data = &test };
    cyllene_session_execute_async(test.session, "interrupt", &options, cancel, session_ready, &test);
    g_autoptr(GAsyncResult) result = wait_ready(&test);
    g_autoptr(GError) error = NULL;
    g_assert_cmpint(cyllene_session_execute_finish(test.session, result, &error), ==, CYLLENE_FAILED);
    int code = cancel ? G_IO_ERROR_CANCELLED : G_IO_ERROR_TIMED_OUT;
    g_assert_error(error, G_IO_ERROR, code);
    g_source_destroy(redraw);
    session_stop(&test);
    session_clear(&test);
}

static void session_release(void)
{
    SessionTest test = {0};
    session_context(&test);
    cyllene_discover_async(NULL, session_ready, &test);
    g_autoptr(GAsyncResult) discovered = wait_ready(&test);
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) entries = cyllene_discover_finish(discovered, &error);
    g_assert_no_error(error);
    const CylleneSpec *spec = NULL;
    for (guint i = 0; i < entries->len; i++)
        if (g_str_equal(cyllene_spec_id(entries->pdata[i]), "cy-empty"))
            spec = entries->pdata[i];
    g_assert_nonnull(spec);
    cyllene_session_start_async(spec, root, CYLLENE_TRANSPORT_TCP, 5000, NULL, session_ready, &test);
    g_clear_pointer(&entries, g_ptr_array_unref);
    g_autoptr(GAsyncResult) started = wait_ready(&test);
    test.session = cyllene_session_start_finish(started, &error);
    g_assert_no_error(error);
    const CylleneKernelInfo *info = cyllene_session_info(test.session);
    pid_t pid = json_object_get_int_member(info->content, "test_pid");
    struct pollfd fd = { .fd = pidfd_open(pid, 0), .events = POLLIN };
    g_assert_cmpint(fd.fd, >=, 0);
    g_assert_cmpint(poll(&fd, 1, 0), ==, 0);
    /* The idle worker must not keep the session alive. No loop or join is
     * needed for fallback cleanup after the caller drops its last reference. */
    session_clear(&test);
    g_assert_cmpint(poll(&fd, 1, 6000), ==, 1);
    g_assert_true(fd.revents & POLLIN);
    close(fd.fd);
}

static void session_cancel_start(void)
{
    SessionTest test = {0};
    session_context(&test);
    g_autoptr(GCancellable) cancel = g_cancellable_new();
    cyllene_session_start_async(find_spec("cy-test-process"), root, CYLLENE_TRANSPORT_IPC,
                                5000, cancel, session_ready, &test);
    g_cancellable_cancel(cancel);
    g_autoptr(GAsyncResult) result = wait_ready(&test);
    g_autoptr(GError) error = NULL;
    g_assert_null(cyllene_session_start_finish(result, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    session_clear(&test);
}

static const CylleneEditorRequest cell = {
    .code = "(* 😀 *)\nπ + Integrate[x, x]", .cell_id = "cell-π",
    .revision = G_MAXUINT64 - 1, .token = G_MAXUINT64 - 2,
    .cursor_pos = 19, .anchor = 12, .timeout_ms = 3000
};

static void check_completion(const CylleneCompletion *result)
{
    g_assert_nonnull(result);
    const CylleneEditorReply *reply = &result->reply;
    const CylleneEditorRequest *snapshot = &reply->snapshot;
    g_assert_cmpstr(snapshot->code, ==, cell.code);
    g_assert_cmpstr(snapshot->cell_id, ==, cell.cell_id);
    g_assert_cmpuint(snapshot->revision, ==, cell.revision);
    g_assert_cmpuint(snapshot->token, ==, cell.token);
    g_assert_cmpuint(snapshot->cursor_pos, ==, cell.cursor_pos);
    g_assert_cmpuint(snapshot->anchor, ==, cell.anchor);
    g_assert_cmpuint(snapshot->timeout_ms, ==, cell.timeout_ms);
    g_assert_true(g_uuid_string_is_valid(reply->session));
    g_assert_true(g_uuid_string_is_valid(reply->request));
    g_assert_true(json_object_is_immutable(reply->message_metadata));
    JsonObject *query = json_object_get_object_member(reply->message_metadata, "query");
    g_assert_cmpstr(cy_string(query, "session"), ==, reply->session);
    g_assert_cmpstr(cy_string(query, "msg_id"), ==, reply->request);
    g_assert_true(json_object_is_immutable(reply->content));
    g_assert_true(json_object_is_immutable(result->metadata));
    JsonObject *vendor = json_object_get_object_member(result->metadata, "vendor");
    g_assert_cmpint(json_object_get_int_member(vendor, "rank"), ==, 7);
    g_assert_cmpuint(result->cursor_start, ==, 12);
    g_assert_cmpuint(result->cursor_end, ==, 21);  /* Past the caret, before [x, x]. */
    g_assert_cmpstr(result->matches[0], ==, "Integrate");
    g_assert_cmpstr(result->matches[1], ==, "Integral");
    g_assert_cmpstr(result->matches[2], ==, "α");
    g_assert_null(result->matches[3]);
}

static void editor_blocking(void)
{
    g_autoptr(CylleneKernel) kernel = start_peer("cy-synthetic", CYLLENE_TRANSPORT_TCP);
    g_autoptr(GError) error = NULL;
    scenario(kernel, "reply-first", CYLLENE_OK, "ok", "busy stream future_extension idle");
    CylleneEditorRequest request = cell;
    g_autofree char *code = g_strdup(cell.code);
    g_autofree char *id = g_strdup(cell.cell_id);
    request.code = code;
    request.cell_id = id;
    g_autoptr(CylleneCompletion) result = cyllene_kernel_complete(kernel, &request, NULL, &error);
    g_assert_no_error(error);
    code[0] = id[0] = '!';
    request = (CylleneEditorRequest){ .code = "Plot[", .cursor_pos = 5, .anchor = 5 };
    g_autoptr(CylleneInspection) help = cyllene_kernel_inspect(kernel, &request, 1, NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(help);
    g_assert_true(help->found);
    g_assert_true(json_object_is_immutable(help->data));
    g_assert_true(json_object_is_immutable(help->metadata));
    g_assert_cmpstr(cy_string(help->data, "text/plain"), ==, "<Plot> & π");
    JsonObject *json = json_object_get_object_member(help->data, "application/json");
    g_assert_cmpint(json_array_get_int_element(json_object_get_array_member(json, "points"), 1), ==, 3);
    JsonObject *meta = json_object_get_object_member(help->metadata, "application/json");
    g_assert_cmpint(json_object_get_int_member(meta, "width"), ==, 42);
    g_assert_nonnull(strstr(help->reply.content_json, "\"vendor\": \"a\\u0000b\""));

    const struct { const char *code; CylleneCompletenessStatus status; const char *indent; } cases[] = {
        { "1 + 1", CYLLENE_COMPLETE, NULL }, { "Plot[", CYLLENE_INCOMPLETE, " \t  " },
        { "bad-indent", CYLLENE_INCOMPLETE, NULL }, { "1 + ]", CYLLENE_INVALID, NULL },
        { "?", CYLLENE_UNKNOWN, NULL },
    };
    for (guint i = 0; i < G_N_ELEMENTS(cases); i++) {
        request = (CylleneEditorRequest){ .code = cases[i].code };
        g_autoptr(CylleneCompleteness) status = cyllene_kernel_is_complete(kernel, &request, NULL, &error);
        g_assert_no_error(error);
        g_assert_nonnull(status);
        g_assert_cmpint(status->status, ==, cases[i].status);
        g_assert_cmpstr(status->indent, ==, cases[i].indent);
    }
    scenario(kernel, "routing", CYLLENE_OK, "ok", "busy display_data idle");
    g_assert_true(cyllene_kernel_shutdown(kernel, &error));
    g_assert_no_error(error);
    g_clear_pointer(&kernel, cyllene_kernel_free);
    check_completion(result);
    g_assert_cmpstr(result->reply.session, ==, help->reply.session);
    g_assert_cmpstr(result->reply.request, !=, help->reply.request);
}

static void editor_errors(void)
{
    g_autoptr(CylleneKernel) kernel = start_peer("cy-synthetic", CYLLENE_TRANSPORT_IPC);
    g_autoptr(GError) error = NULL;
    const CylleneEditorRequest invalid[] = {
        { .code = NULL }, { .code = "\xff" }, { .code = "π", .cursor_pos = 2 },
        { .code = "π", .anchor = 2 },
    };
    for (guint i = 0; i < G_N_ELEMENTS(invalid); i++) {
        g_assert_null(cyllene_kernel_complete(kernel, &invalid[i], NULL, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
        g_clear_error(&error);
        g_assert_null(cyllene_kernel_inspect(kernel, &invalid[i], 0, NULL, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
        g_clear_error(&error);
        g_assert_null(cyllene_kernel_is_complete(kernel, &invalid[i], NULL, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
        g_clear_error(&error);
    }
    g_assert_null(cyllene_kernel_inspect(kernel, &cell, 2, NULL, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
    g_clear_error(&error);
    CylleneEditorRequest bad_help = { .code = "bad", .cursor_pos = 3, .anchor = 3 };
    g_assert_null(cyllene_kernel_inspect(kernel, &bad_help, 0, NULL, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
    g_clear_error(&error);
    CylleneEditorRequest request = { .code = "bad-status" };
    g_assert_null(cyllene_kernel_is_complete(kernel, &request, NULL, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
    g_clear_error(&error);

    const struct { const char *code; int error; } cases[] = {
        { "negative", G_IO_ERROR_INVALID_DATA }, { "reversed", G_IO_ERROR_INVALID_DATA },
        { "😀", G_IO_ERROR_INVALID_DATA }, { "fraction", G_IO_ERROR_INVALID_DATA },
        { "not-array", G_IO_ERROR_INVALID_DATA }, { "not-string", G_IO_ERROR_INVALID_DATA },
        { "no-status", G_IO_ERROR_INVALID_DATA }, { "bad-json", G_IO_ERROR_INVALID_DATA },
        { "reject", G_IO_ERROR_NOT_SUPPORTED },
        { "no-idle", G_IO_ERROR_TIMED_OUT }, { "no-reply", G_IO_ERROR_TIMED_OUT },
    };
    for (guint i = 0; i < G_N_ELEMENTS(cases); i++) {
        g_test_message("%s", cases[i].code);
        request.code = cases[i].code;
        request.timeout_ms = cases[i].error == G_IO_ERROR_TIMED_OUT ? 400 : 3000;
        g_assert_null(cyllene_kernel_complete(kernel, &request, NULL, &error));
        g_assert_error(error, G_IO_ERROR, cases[i].error);
        g_clear_error(&error);
        request.code = "";
        request.timeout_ms = 3000;
        g_autoptr(CylleneCompletion) fresh = cyllene_kernel_complete(kernel, &request, NULL, &error);
        g_assert_no_error(error);
        g_assert_nonnull(fresh);
        g_assert_nonnull(fresh->matches);
        g_assert_null(fresh->matches[0]);
    }
    scenario(kernel, "reply-first", CYLLENE_OK, "ok", "busy stream future_extension idle");
}

static CylleneCompletion *session_completion(SessionTest *test)
{
    CylleneEditorRequest request = cell;
    g_autofree char *code = g_strdup(cell.code);
    g_autofree char *id = g_strdup(cell.cell_id);
    request.code = code;
    request.cell_id = id;
    cyllene_session_complete_async(test->session, &request, NULL, session_ready, test);
    code[0] = id[0] = '!';
    request = (CylleneEditorRequest){0};
    g_assert_null(test->ready);
    g_autoptr(GAsyncResult) ready = wait_ready(test);
    g_autoptr(GError) error = NULL;
    CylleneCompletion *result = cyllene_session_complete_finish(test->session, ready, &error);
    g_assert_no_error(error);
    check_completion(result);
    g_assert_true(cyllene_session_editor_is_current(test->session, &result->reply, &cell));
    return result;
}

static void expect_completion_error(SessionTest *test, int code)
{
    g_autoptr(GAsyncResult) ready = wait_ready(test);
    g_autoptr(GError) error = NULL;
    g_assert_null(cyllene_session_complete_finish(test->session, ready, &error));
    g_assert_error(error, G_IO_ERROR, code);
}

static void kernel_exited(CylleneSession *session, const GError *error, gpointer data)
{
    SessionTest *test = data;
    check_context(test);
    g_assert_true(session == test->session);
    g_assert_nonnull(error);
    g_assert_nonnull(error->message);
    g_assert_cmpint(cyllene_session_comm_state(session), ==, CYLLENE_COMM_READY);
    g_assert_cmpuint(++test->exits, ==, 1);
}

static void assert_private_connection(const char *path)
{
    GStatBuf st;
    if (!path)
        g_error("Kernel started without a connection file path");
    g_assert_true(g_path_is_absolute(path));
    g_assert_cmpint(g_stat(path, &st), ==, 0);
    g_assert_true(S_ISREG(st.st_mode));
    g_assert_cmpint(st.st_mode & 0777, ==, 0600);
}

static void kill_idle_peer(SessionTest *test, CylleneTransport transport)
{
    const CylleneKernelInfo *info = cyllene_session_info(test->session);
    const char *path = cy_string(info->content, "test_path");
    pid_t pid = json_object_get_int_member(info->content, "test_pid");
    assert_private_connection(path);
    g_assert_cmpint(pid, >, 1);
    int fd = pidfd_open(pid, 0);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(pidfd_send_signal(fd, SIGKILL, NULL, 0), ==, 0);
    close(fd);

    /* Even when the caller is not dispatching, the worker must reap and clean
     * up. No follow-up request should be needed to discover the exit. */
    g_autofree char *dir = g_path_get_dirname(path);
    const char *owned = transport == CYLLENE_TRANSPORT_IPC ? dir : path;
    gint64 deadline = g_get_monotonic_time() + 3 * G_TIME_SPAN_SECOND;
    while (g_file_test(owned, G_FILE_TEST_EXISTS) && g_get_monotonic_time() < deadline)
        g_usleep(1000);
    g_assert_false(g_file_test(owned, G_FILE_TEST_EXISTS));
    g_assert_cmpint(kill(pid, 0), ==, -1);
    g_assert_cmpint(errno, ==, ESRCH);
    g_assert_cmpuint(test->exits, ==, 0);
}

static void session_idle_exit(gconstpointer data)
{
    CylleneTransport transport = GPOINTER_TO_INT(data);
    SessionTest test = {0};
    start_session(&test, "cy-idle", transport);
    g_signal_connect(test.session, "kernel-exited", G_CALLBACK(kernel_exited), &test);
    g_autoptr(CylleneCompletion) first = session_completion(&test);
    const CylleneKernelInfo *info = cyllene_session_info(test.session);
    kill_idle_peer(&test, transport);
    g_assert_false(cyllene_session_stdin_ready(test.session));  /* Before exit notice dispatch. */
    while (!test.exits)
        g_main_context_iteration(test.context, TRUE);
    g_assert_true(info == cyllene_session_info(test.session));
    g_assert_false(cyllene_session_editor_is_current(test.session, &first->reply, &cell));
    cyllene_session_complete_async(test.session, &cell, NULL, session_ready, &test);
    expect_completion_error(&test, G_IO_ERROR_CLOSED);
    Request run;
    submit(&test, &run, "reply-first", NULL, NULL);
    expect_request(&run, CYLLENE_FAILED, G_IO_ERROR_CLOSED, NULL, "");
    session_stop(&test);
    session_stop(&test);
    g_assert_cmpuint(test.exits, ==, 1);
    session_clear(&test);
}

static void session_exit_race(gconstpointer data)
{
    SessionTest test = {0};
    start_session(&test, "cy-idle", CYLLENE_TRANSPORT_IPC);
    g_signal_connect(test.session, "kernel-exited", G_CALLBACK(kernel_exited), &test);
    kill_idle_peer(&test, CYLLENE_TRANSPORT_IPC);
    g_assert_false(cyllene_session_stdin_ready(test.session));
    /* Submit before dispatching the notification, as when a click was already
     * queued. Shutdown wins silently; a racing Run still gets its own result. */
    if (GPOINTER_TO_INT(data)) {
        session_stop(&test);
        g_assert_cmpuint(test.exits, ==, 0);
    } else {
        Request run;
        submit(&test, &run, "must-not-run", NULL, NULL);
        expect_request(&run, CYLLENE_FAILED, G_IO_ERROR_CLOSED, "", "");
        /* A single main-context iteration can dispatch both callbacks. */
        g_assert_cmpuint(run.exits_at_completion, ==, 1);
        g_assert_cmpuint(test.exits, ==, 1);
        session_stop(&test);
        g_assert_cmpuint(test.exits, ==, 1);
    }
    session_clear(&test);
}

static void session_active_exit(void)
{
    SessionTest test = {0};
    session_start(&test);
    g_signal_connect(test.session, "kernel-exited", G_CALLBACK(kernel_exited), &test);
    cyllene_session_execute_async(test.session, "exit", NULL, NULL, session_ready, &test);
    g_autoptr(GAsyncResult) ready = wait_ready(&test);
    g_autoptr(GError) error = NULL;
    g_assert_cmpint(cyllene_session_execute_finish(test.session, ready, &error), ==, CYLLENE_FAILED);
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CLOSED);
    session_stop(&test);
    g_assert_cmpuint(test.exits, ==, 0);
    session_clear(&test);
}

static void assert_peer_cleaned(const CylleneKernelInfo *info, CylleneTransport transport)
{
    pid_t pid = json_object_get_int_member(info->content, "test_pid");
    g_assert_cmpint(pid, >, 1);
    siginfo_t status;
    g_assert_cmpint(waitid(P_PID, pid, &status, WEXITED | WNOHANG | WNOWAIT), ==, -1);
    g_assert_cmpint(errno, ==, ECHILD);
    const char *path = cy_string(info->content, "test_path");
    g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
    if (transport == CYLLENE_TRANSPORT_IPC) {
        g_autofree char *dir = g_path_get_dirname(path);
        g_assert_false(g_file_test(dir, G_FILE_TEST_EXISTS));
    }
}

typedef enum { CRASH, IDLE_EXIT, COOPERATIVE } HelperExit;

static void check_helpers(CylleneTransport transport, HelperExit mode)
{
    /* Adopt only for this test so even orphaned helpers can be reaped here. */
    int original;
    g_assert_cmpint(prctl(PR_GET_CHILD_SUBREAPER, &original), ==, 0);
    g_assert_cmpint(prctl(PR_SET_CHILD_SUBREAPER, 1), ==, 0);
    g_autoptr(CylleneKernel) k = start_peer("cy-helpers", transport);
    const CylleneKernelInfo *info = cyllene_kernel_info(k);
    pid_t leader = json_object_get_int_member(info->content, "test_pid");
    pid_t member = json_object_get_int_member(info->content, "member");
    pid_t detached = json_object_get_int_member(info->content, "detached");
    g_assert_cmpint(getpgid(member), ==, leader);
    g_assert_cmpint(getsid(detached), ==, detached);
    int member_fd = pidfd_open(member, 0), detached_fd = pidfd_open(detached, 0);
    g_assert_cmpint(member_fd, >=, 0);
    g_assert_cmpint(detached_fd, >=, 0);
    g_autoptr(GError) error = NULL;
    if (mode == CRASH) {
        CylleneExecution options = { .timeout_ms = 2000 };
        g_assert_cmpint(cyllene_kernel_execute(k, "crash", &options, NULL, &error), ==, CYLLENE_FAILED);
        g_assert_error(error, G_SPAWN_EXIT_ERROR, 37);
        g_clear_error(&error);
    } else if (mode == IDLE_EXIT) {
        /* Observe exit before Stop without consuming the engine's wait status. */
        struct pollfd fd = { .fd = pidfd_open(leader, 0), .events = POLLIN };
        g_assert_cmpint(fd.fd, >=, 0);
        g_assert_cmpint(pidfd_send_signal(fd.fd, SIGUSR1, NULL, 0), ==, 0);
        g_assert_cmpint(poll(&fd, 1, 1500), ==, 1);
        close(fd.fd);
        siginfo_t status = {0};
        g_assert_cmpint(waitid(P_PID, leader, &status, WEXITED | WNOHANG | WNOWAIT), ==, 0);
        g_assert_cmpint(status.si_code, ==, CLD_EXITED);
        g_assert_cmpint(status.si_status, ==, 0);
    }
    gboolean stopped = cyllene_kernel_shutdown(k, &error);
    assert_peer_cleaned(info, transport);
    g_assert_true(cyllene_kernel_shutdown(k, NULL));
    struct pollfd exited = { .fd = member_fd, .events = POLLIN };
    int observed = poll(&exited, 1, mode == COOPERATIVE ? 0 : 1500);
    struct pollfd other = { .fd = detached_fd, .events = POLLIN };
    int affected = poll(&other, 1, 0);
    if (!observed)
        pidfd_send_signal(member_fd, SIGTERM, NULL, 0);
    pidfd_send_signal(detached_fd, SIGTERM, NULL, 0);
    int group_status, detached_status;
    g_assert_cmpint(waitpid(member, &group_status, 0), ==, member);
    g_assert_cmpint(waitpid(detached, &detached_status, 0), ==, detached);
    close(member_fd);
    close(detached_fd);
    g_assert_cmpint(prctl(PR_SET_CHILD_SUBREAPER, original), ==, 0);
    g_assert_cmpint(observed, ==, mode != COOPERATIVE);
    g_assert_true(WIFSIGNALED(group_status));
    g_assert_cmpint(WTERMSIG(group_status), ==, mode == COOPERATIVE ? SIGTERM : SIGKILL);
    g_assert_cmpint(affected, ==, 0);
    g_assert_true(WIFSIGNALED(detached_status) && WTERMSIG(detached_status) == SIGTERM);
    g_assert_cmpint(stopped, ==, mode != IDLE_EXIT);
    if (mode == IDLE_EXIT)
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CLOSED);
    else
        g_assert_no_error(error);
}

static void crash_helpers(gconstpointer data)
{
    check_helpers(GPOINTER_TO_INT(data), CRASH);
}

static void idle_helpers(gconstpointer data)
{
    check_helpers(GPOINTER_TO_INT(data), COOPERATIVE);
    check_helpers(GPOINTER_TO_INT(data), IDLE_EXIT);
}

static void drain_exit(gconstpointer data)
{
    CylleneTransport transport = GPOINTER_TO_INT(data);
    g_autoptr(CylleneKernel) k = start_peer("cy-idle", transport);
    scenario(k, "interrupt-exit", CYLLENE_FAILED, "", "busy");
    g_autoptr(GError) error = NULL;
    g_assert_false(cyllene_kernel_shutdown(k, &error));
    g_assert_error(error, G_SPAWN_EXIT_ERROR, 42);
    assert_peer_cleaned(cyllene_kernel_info(k), transport);
    g_assert_true(cyllene_kernel_shutdown(k, NULL));
}

static void expect_stop_exit(SessionTest *test, CylleneTransport transport)
{
    cyllene_session_shutdown_async(test->session, session_ready, test);
    g_autoptr(GAsyncResult) result = wait_ready(test);
    g_autoptr(GError) error = NULL;
    g_assert_false(cyllene_session_shutdown_finish(test->session, result, &error));
    g_assert_error(error, G_SPAWN_EXIT_ERROR, 42);
    assert_peer_cleaned(cyllene_session_info(test->session), transport);
    g_assert_cmpuint(test->exits, ==, 0);
}

static void session_drain_exit(gconstpointer data)
{
    CylleneTransport transport = GPOINTER_TO_INT(data);
    SessionTest test = {0};
    start_session(&test, "cy-idle", transport);
    g_signal_connect(test.session, "kernel-exited", G_CALLBACK(kernel_exited), &test);
    Request active;
    submit(&test, &active, "interrupt-exit", NULL, NULL);
    while (!active.trace.iopub->len)
        g_main_context_iteration(test.context, TRUE);
    expect_stop_exit(&test, transport);
    expect_request(&active, CYLLENE_FAILED, G_IO_ERROR_CANCELLED, "", "busy");
    session_stop(&test);
    session_clear(&test);
}

static void session_interrupt_exit(gconstpointer data)
{
    CylleneTransport transport = GPOINTER_TO_INT(data);
    for (guint cycle = 0; cycle < 2; cycle++) {
        SessionTest test = {0};
        start_session(&test, "cy-idle", transport);
        g_signal_connect(test.session, "kernel-exited", G_CALLBACK(kernel_exited), &test);
        const CylleneKernelInfo *info = cyllene_session_info(test.session);
        assert_private_connection(cy_string(info->content, "test_path"));

        /* The peer exits only after the interrupt, with another Run already queued. */
        g_autoptr(GCancellable) interrupt = g_cancellable_new();
        CylleneExecution options = { .timeout_ms = 3000, .interrupt = interrupt };
        cyllene_session_execute_async(test.session, "interrupt-exit", &options, NULL, session_ready, &test);
        Request queued;
        submit(&test, &queued, "must-not-run", NULL, NULL);
        g_cancellable_cancel(interrupt);
        g_autoptr(GAsyncResult) result = wait_ready(&test);
        g_autoptr(GError) error = NULL;
        g_assert_cmpint(cyllene_session_execute_finish(test.session, result, &error), ==, CYLLENE_FAILED);
        g_assert_error(error, G_SPAWN_EXIT_ERROR, 42);
        assert_peer_cleaned(info, transport);
        expect_request(&queued, CYLLENE_FAILED, G_IO_ERROR_CLOSED, "", "");
        session_stop(&test);
        session_stop(&test);
        g_assert_cmpuint(test.exits, ==, 0);
        session_clear(&test);

        SessionTest fresh = {0};
        start_session(&fresh, "cy-idle", transport);
        Request run;
        submit(&fresh, &run, "reply-first", NULL, NULL);
        expect_request(&run, CYLLENE_OK, 0, "ok", "busy stream future_extension idle");
        session_stop(&fresh);
        assert_peer_cleaned(cyllene_session_info(fresh.session), transport);
        session_clear(&fresh);
    }
}

static void session_completeness(SessionTest *test)
{
    CylleneEditorRequest request = { .code = "Plot[", .cursor_pos = 5, .anchor = 5 };
    cyllene_session_is_complete_async(test->session, &request, NULL, session_ready, test);
    g_autoptr(GAsyncResult) checked = wait_ready(test);
    g_autoptr(GError) error = NULL;
    g_autoptr(CylleneCompleteness) status = cyllene_session_is_complete_finish(test->session, checked, &error);
    g_assert_no_error(error);
    g_assert_nonnull(status);
    g_assert_cmpint(status->status, ==, CYLLENE_INCOMPLETE);
    g_assert_cmpstr(status->indent, ==, " \t  ");
    g_assert_true(cyllene_session_editor_is_current(test->session, &status->reply, &request));
}

static void editor_session(void)
{
    SessionTest test = {0};
    session_start(&test);
    CylleneEditorRequest request = { .code = "absent", .cursor_pos = 6, .anchor = 6 };
    cyllene_session_inspect_async(test.session, &request, 0, NULL, session_ready, &test);
    g_autoptr(GAsyncResult) inspected = wait_ready(&test);
    g_autoptr(GError) error = NULL;
    g_autoptr(CylleneInspection) help = cyllene_session_inspect_finish(test.session, inspected, &error);
    g_assert_no_error(error);
    g_clear_object(&inspected);
    g_assert_nonnull(help);
    g_assert_false(help->found);
    g_assert_cmpuint(json_object_get_size(help->data), ==, 0);
    g_assert_true(cyllene_session_editor_is_current(test.session, &help->reply, &request));

    session_completeness(&test);
    g_assert_false(cyllene_session_editor_is_current(test.session, &help->reply, &request));

    g_autoptr(CylleneCompletion) first = session_completion(&test);
    CylleneEditorRequest stale[] = { cell, cell, cell, cell, cell, cell };
    stale[0].cell_id = "other";
    stale[1].revision++;
    stale[2].code = "(* 😀 *)\nπ + Integrate[y, x]";
    stale[3].cursor_pos--;
    stale[4].anchor++;
    stale[5].token++;
    for (guint i = 0; i < G_N_ELEMENTS(stale); i++)
        g_assert_false(cyllene_session_editor_is_current(test.session, &first->reply, &stale[i]));
    g_assert_true(cyllene_session_editor_is_current(test.session, &first->reply, &cell));
    g_autoptr(CylleneCompletion) second = session_completion(&test);
    g_assert_cmpstr(first->reply.request, !=, second->reply.request);
    g_assert_false(cyllene_session_editor_is_current(test.session, &first->reply, &cell));
    session_stop(&test);
    g_assert_false(cyllene_session_editor_is_current(test.session, &second->reply, &cell));
    session_clear(&test);

    session_start(&test);
    g_autoptr(CylleneCompletion) restarted = session_completion(&test);
    g_assert_cmpstr(second->reply.session, !=, restarted->reply.session);
    g_assert_false(cyllene_session_editor_is_current(test.session, &second->reply, &cell));
    session_stop(&test);
    session_clear(&test);
}

static void editor_async_errors(void)
{
    SessionTest test = {0};
    session_start(&test);
    g_autoptr(GError) error = NULL;
    cyllene_session_inspect_async(test.session, &cell, 2, NULL, session_ready, &test);
    g_autoptr(GAsyncResult) invalid = wait_ready(&test);
    g_assert_null(cyllene_session_inspect_finish(test.session, invalid, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
    const struct { const char *code; int error; } cases[] = {
        { "\xff", G_IO_ERROR_INVALID_ARGUMENT }, { "not-string", G_IO_ERROR_INVALID_DATA },
        { "reject", G_IO_ERROR_NOT_SUPPORTED },
        { "no-idle", G_IO_ERROR_TIMED_OUT }, { "no-reply", G_IO_ERROR_TIMED_OUT },
    };
    for (guint i = 0; i < G_N_ELEMENTS(cases); i++) {
        CylleneEditorRequest request = { .code = cases[i].code, .timeout_ms = 400 };
        cyllene_session_complete_async(test.session, &request, NULL, session_ready, &test);
        expect_completion_error(&test, cases[i].error);
    }
    g_autoptr(CylleneCompletion) fresh = session_completion(&test);
    Request run;
    submit(&test, &run, "reply-first", NULL, NULL);
    expect_request(&run, CYLLENE_OK, 0, "ok", "busy stream future_extension idle");
    g_assert_false(cyllene_session_editor_is_current(test.session, &fresh->reply, &cell));
    session_stop(&test);
    session_clear(&test);
}

/* Do not dispatch the result: wait for either a queued callback on our private
 * context or the peer's acknowledgement of a request it will leave unanswered. */
static void pending_editor(SessionTest *test, gboolean buffered, GCancellable *cancel)
{
    g_autofree char *marker = g_build_filename(root, "editor-waiting", NULL);
    CylleneEditorRequest request = { .code = buffered ? "" : "wait", .timeout_ms = 30000 };
    cyllene_session_complete_async(test->session, &request, cancel, session_ready, test);
    gint64 limit = g_get_monotonic_time() + 3 * G_TIME_SPAN_SECOND;
    while (!(buffered ? g_main_context_pending(test->context) : g_file_test(marker, G_FILE_TEST_EXISTS))) {
        g_assert_cmpint(g_get_monotonic_time(), <, limit);
        g_usleep(1000);
    }
    if (!buffered)
        g_assert_cmpint(g_remove(marker), ==, 0);
    g_assert_null(test->ready);
}

static void editor_cancel(void)
{
    SessionTest test = {0};
    session_start(&test);
    for (int buffered = 0; buffered <= 1; buffered++) {
        g_autoptr(GCancellable) cancel = g_cancellable_new();
        pending_editor(&test, buffered, cancel);
        g_cancellable_cancel(cancel);
        expect_completion_error(&test, G_IO_ERROR_CANCELLED);
    }
    g_autoptr(GCancellable) cancel = g_cancellable_new();
    cyllene_session_complete_async(test.session, &cell, cancel, session_ready, &test);
    g_autoptr(GAsyncResult) ready = wait_ready(&test);
    g_autoptr(GError) error = NULL;
    g_autoptr(CylleneCompletion) result = cyllene_session_complete_finish(test.session, ready, &error);
    g_assert_no_error(error);
    check_completion(result);
    g_assert_true(cyllene_session_editor_is_current(test.session, &result->reply, &cell));
    g_cancellable_cancel(cancel);
    g_assert_false(cyllene_session_editor_is_current(test.session, &result->reply, &cell));
    Request run;
    submit(&test, &run, "reply-first", NULL, NULL);
    expect_request(&run, CYLLENE_OK, 0, "ok", "busy stream future_extension idle");
    session_stop(&test);
    session_clear(&test);
}

static void editor_exit(void)
{
    SessionTest test = {0};
    session_start(&test);
    g_autoptr(CylleneCompletion) first = session_completion(&test);
    CylleneEditorRequest query = { .code = "exit" };
    cyllene_session_complete_async(test.session, &query, NULL, session_ready, &test);
    expect_completion_error(&test, G_IO_ERROR_CLOSED);
    g_assert_false(cyllene_session_editor_is_current(test.session, &first->reply, &cell));
    cyllene_session_complete_async(test.session, &cell, NULL, session_ready, &test);
    expect_completion_error(&test, G_IO_ERROR_CLOSED);
    Request run;
    submit(&test, &run, "reply-first", NULL, NULL);
    expect_request(&run, CYLLENE_FAILED, G_IO_ERROR_CLOSED, NULL, "");
    session_stop(&test);
    session_clear(&test);
}

static void editor_supersede(void)
{
    SessionTest test = {0};
    session_start(&test);
    SessionTest older = test;  /* Separate callback slot on the same context. */
    pending_editor(&older, FALSE, NULL);
    g_autoptr(CylleneCompletion) latest = session_completion(&test);
    expect_completion_error(&older, G_IO_ERROR_CANCELLED);
    pending_editor(&older, TRUE, NULL);
    g_assert_false(cyllene_session_editor_is_current(test.session, &latest->reply, &cell));
    session_completeness(&test);
    expect_completion_error(&older, G_IO_ERROR_CANCELLED);
    session_stop(&test);
    session_clear(&test);
}

static void editor_preempt(void)
{
    SessionTest test = {0};
    session_start(&test);
    SessionTest older = test;
    pending_editor(&older, FALSE, NULL);
    Request run, active;
    g_autoptr(GCancellable) interrupt = g_cancellable_new();
    submit(&test, &run, "reply-first", NULL, NULL);
    /* Run can't finish before event dispatch, so the second execution is queued. */
    submit(&test, &active, "interrupt", interrupt, NULL);
    active.trace.interrupt = NULL;  /* Hold busy until the second query is rejected. */
    CylleneEditorRequest query = { .code = "must-not-send" };
    cyllene_session_complete_async(test.session, &query, NULL, session_ready, &test);
    expect_completion_error(&test, G_IO_ERROR_PENDING);
    expect_completion_error(&older, G_IO_ERROR_CANCELLED);
    expect_request(&run, CYLLENE_OK, 0, "ok", "busy stream future_extension idle");

    while (!active.trace.iopub->len)
        g_main_context_iteration(test.context, TRUE);
    g_assert_cmpstr(active.trace.iopub->str, ==, "busy");
    cyllene_session_complete_async(test.session, &query, NULL, session_ready, &test);
    expect_completion_error(&test, G_IO_ERROR_PENDING);
    g_cancellable_cancel(interrupt);
    expect_request(&active, CYLLENE_CELL_ERROR, 0, "error", "busy error idle");

    pending_editor(&older, FALSE, NULL);
    session_stop(&test);
    expect_completion_error(&older, G_IO_ERROR_CANCELLED);
    session_clear(&test);
}

typedef struct {
    SessionTest test;
    GString *log;
    char *run, *request;
    guint losses, timeouts, destroyed;
    gboolean capture, preempt, missing_ack;
    Request next;
} CommTest;

static void comm_destroy(gpointer data)
{
    CommTest *t = data;
    check_context(&t->test);
    t->destroyed++;
}

static void comm_error(CylleneSession *session, const char *id, const GError *error, gpointer data)
{
    CommTest *t = data;
    check_context(&t->test);
    g_assert_true(session == t->test.session);
    if (id) {
        g_assert_cmpstr(id, ==, t->request);
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT);
        g_assert_cmpint(cyllene_session_comm_state(session), ==,
                        t->missing_ack ? CYLLENE_COMM_BUSY : CYLLENE_COMM_TIMED_OUT);
        t->timeouts++;
    } else {
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
        t->losses++;
        g_string_append_c(t->log, '!');
    }
}

static gboolean comm_event(const CylleneCommEvent *e, gpointer data)
{
    CommTest *t = data;
    check_context(&t->test);
    g_assert_nonnull(e->metadata_json);
    g_assert_nonnull(strstr(e->header_json, e->type));
    g_assert_nonnull(e->parent_json);
    g_assert_cmpuint(t->destroyed, ==, 0);
    char mark;
    if (g_str_equal(e->type, "comm_open")) {
        g_assert_null(e->request);
        g_assert_null(e->session);
        if (strstr(e->content_json, "unknown")) {
            mark = 'u';
            if (t->preempt) {
                /* The worker cannot dequeue either until this callback returns. */
                t->request = cyllene_session_send_comm_async(t->test.session, "comm_msg",
                    "{\"comm_id\":\"hang\"}", NULL, NULL, 0, 0, session_ready, &t->test);
                g_assert_nonnull(t->request);
                submit(&t->test, &t->next, "reply-first", NULL, NULL);
            }
        } else {
            g_assert_cmpstr(e->metadata_json, ==, "{ \"version\":\"2.1.0\" }");
            g_assert_nonnull(strstr(e->content_json, "a\\u0000b"));
            g_assert_cmpuint(e->n_buffers, ==, 3);
            g_assert_cmpmem(g_bytes_get_data(e->buffers[0], NULL), g_bytes_get_size(e->buffers[0]), "a\0\xff", 3);
            g_assert_cmpuint(g_bytes_get_size(e->buffers[1]), ==, 0);
            g_assert_cmpmem(g_bytes_get_data(e->buffers[2], NULL), g_bytes_get_size(e->buffers[2]), "abc", 3);
            mark = 'o';
        }
    } else if (g_str_equal(e->type, "comm_close")) {
        mark = 'c';
    } else if (g_str_equal(e->type, "comm_msg")) {
        if (strstr(e->content_json, "capture")) {
            t->capture = strstr(e->content_json, "true") != NULL;
            mark = t->capture ? '[' : ']';
        } else if (strstr(e->content_json, "late") || strstr(e->content_json, "old")) {
            g_assert_cmpstr(e->request, ==, t->run);
            mark = 'l';
        } else {
            g_assert_null(e->request);
            mark = 'm';
        }
    } else {
        g_assert_nonnull(e->session);
        g_assert_nonnull(e->request);
        if (!t->run && g_strcmp0(e->request, t->request))
            t->run = g_strdup(e->request);
        if (g_str_equal(e->type, "status")) {
            mark = strstr(e->content_json, "busy") ? 'b' : 'i';
        } else if (g_str_equal(e->type, "stream")) {
            g_assert_null(strstr(e->content_json, "stale"));
            g_assert_null(strstr(e->content_json, "orphan"));
            mark = 's';
        } else if (g_str_equal(e->type, "clear_output")) {
            mark = 'x';
        } else if (g_str_equal(e->type, "display_data")) {
            mark = 'd';
        } else if (g_str_equal(e->type, "execute_result")) {
            mark = 'r';
        } else if (g_str_equal(e->type, "update_display_data")) {
            g_assert_cmpstr(e->request, ==, t->request);
            mark = 'a';
        } else {
            g_assert_cmpstr(e->type, ==, "error");
            g_assert_cmpstr(e->request, ==, t->request);
            mark = 'e';
        }
    }
    g_string_append_c(t->log, mark);
    return t->capture || g_str_has_prefix(e->type, "comm_") || g_str_equal(e->type, "status");
}

static gboolean normal_event(const CylleneEvent *e, gpointer data, GError **error)
{
    (void)error;
    CommTest *t = data;
    check_context(&t->test);
    if (g_str_equal(e->type, "execute_reply"))
        return TRUE;
    g_assert_false(t->capture);
    if (g_str_equal(e->type, "status"))
        g_string_append_c(t->log, strstr(e->content_json, "busy") ? 'B' : 'I');
    else if (g_str_equal(e->type, "stream"))
        g_string_append_c(t->log, 'S');
    else {
        g_assert_cmpstr(e->type, ==, "execute_result");
        g_string_append_c(t->log, 'R');
    }
    return TRUE;
}

static void comm_start_with_transport(CommTest *t, const char *spec, CylleneTransport transport)
{
    start_session(&t->test, spec, transport);
    t->log = g_string_new(NULL);
    g_signal_connect(t->test.session, "comm-error", G_CALLBACK(comm_error), t);
    cyllene_session_set_comm_handler(t->test.session, comm_event, t, comm_destroy);
}

static void comm_start(CommTest *t, const char *spec)
{
    comm_start_with_transport(t, spec, CYLLENE_TRANSPORT_IPC);
}

static void comm_stop(CommTest *t)
{
    session_stop(&t->test);
    g_assert_cmpint(cyllene_session_comm_state(t->test.session), ==, CYLLENE_COMM_READY);
    session_clear(&t->test);
    g_assert_cmpuint(t->destroyed, ==, 1);
    g_free(t->run);
    g_free(t->request);
    g_string_free(t->log, TRUE);
}

static void comm_run(CommTest *t, const char *code)
{
    CylleneExecution options = { .timeout_ms = 3000, .on_event = normal_event, .user_data = t };
    cyllene_session_execute_async(t->test.session, code, &options, NULL, session_ready, &t->test);
    g_autoptr(GAsyncResult) result = wait_ready(&t->test);
    g_autoptr(GError) error = NULL;
    g_assert_cmpint(cyllene_session_execute_finish(t->test.session, result, &error), ==, CYLLENE_OK);
    g_assert_no_error(error);
}

static void comm_finish(CommTest *t, int expected)
{
    g_autoptr(GAsyncResult) result = wait_ready(&t->test);
    g_autoptr(GError) error = NULL;
    gboolean sent = cyllene_session_send_comm_finish(t->test.session, result, &error);
    if (expected) {
        g_assert_false(sent);
        g_assert_error(error, G_IO_ERROR, expected);
    } else {
        g_assert_true(sent);
        g_assert_no_error(error);
    }
}

static void comm_send(CommTest *t, const char *type, const char *id, guint timeout)
{
    g_autofree char *json = g_strdup_printf("{\"comm_id\":\"%s\",\"data\":{}}", id);
    g_free(t->request);
    t->request = cyllene_session_send_comm_async(t->test.session, type, json, NULL, NULL, 0,
                                                  timeout, session_ready, &t->test);
    g_assert_nonnull(t->request);
    json[0] = '!';
    comm_finish(t, 0);
}

static void comm_wait(CommTest *t, const char *suffix)
{
    while (!g_str_has_suffix(t->log->str, suffix))
        g_main_context_iteration(t->test.context, TRUE);
}

static void comm_truncated(gconstpointer data)
{
    CommTest t = {0};
    comm_start_with_transport(&t, "cy-synthetic", GPOINTER_TO_INT(data));
    comm_send(&t, "comm_msg", "nul-idle", 3000);
    comm_wait(&t, "si");
    g_assert_cmpstr(t.log->str, ==, "b!si");
    g_assert_cmpint(cyllene_session_comm_state(t.test.session), ==, CYLLENE_COMM_READY);
    Request run;
    submit(&t.test, &run, "nul-idle", NULL, NULL);
    expect_request(&run, CYLLENE_FAILED, G_IO_ERROR_INVALID_DATA, NULL, "busy stream");
    g_assert_cmpstr(t.log->str, ==, "b!sibs!");
    comm_stop(&t);
}

static void comm_drain_exit(gconstpointer data)
{
    CylleneTransport transport = GPOINTER_TO_INT(data);
    CommTest t = {0};
    comm_start_with_transport(&t, "cy-idle", transport);
    g_signal_connect(t.test.session, "kernel-exited", G_CALLBACK(kernel_exited), &t.test);
    comm_send(&t, "comm_msg", "interrupt-exit", 3000);
    comm_wait(&t, "b");
    expect_stop_exit(&t.test, transport);
    comm_stop(&t);
}

static void comm_capture(void)
{
    CommTest t = {0};
    comm_start(&t, "cy-synthetic");
    comm_run(&t, "comms");
    comm_wait(&t, "lu");
    /* Lower case = subscription, upper case = ordinary cell. No duplicates
     * inside capture, strict order even when a stream batch ends in a comm. */
    g_assert_cmpstr(t.log->str, ==, "bBosSsSsSsSmsSsSsSsSsSsSsSsSsSsSsSsS[xd]rRiIlu");
    comm_send(&t, "comm_close", "u", 0);
    comm_wait(&t, "bci");
    CylleneEditorRequest query = { .code = "comm-editor" };
    cyllene_session_is_complete_async(t.test.session, &query, NULL, session_ready, &t.test);
    g_autoptr(GAsyncResult) ready = wait_ready(&t.test);
    g_autoptr(GError) error = NULL;
    g_autoptr(CylleneCompleteness) result = cyllene_session_is_complete_finish(t.test.session, ready, &error);
    g_assert_no_error(error);
    g_assert_cmpint(result->status, ==, CYLLENE_UNKNOWN);
    g_assert_true(g_str_has_suffix(t.log->str, "bcim"));
    comm_send(&t, "comm_msg", "late", 0);
    comm_wait(&t, "blsxdria");
    g_assert_cmpint(cyllene_session_comm_state(t.test.session), ==, CYLLENE_COMM_READY);
    comm_stop(&t);
}

static void comm_limits(void)
{
    CommTest t = {0};
    comm_start(&t, "cy-synthetic");
    comm_run(&t, "loss");
    g_assert_cmpuint(t.losses, ==, 3);
    g_assert_cmpstr(t.log->str, ==, "bB!!!ciI");
    CylleneSession *s = t.test.session;
    g_assert_null(cyllene_session_send_comm_async(s, "execute_request", "{}", NULL, NULL, 0, 0, session_ready, &t.test));
    comm_finish(&t, G_IO_ERROR_INVALID_ARGUMENT);
    g_autofree char *bad = cyllene_session_send_comm_async(s, "comm_msg", "{", NULL, NULL, 0, 0, session_ready, &t.test);
    comm_finish(&t, G_IO_ERROR_INVALID_ARGUMENT);
    g_autoptr(GBytes) chunk = g_bytes_new_take(g_malloc0(CY_MAX_BYTES / CY_MAX_BUFFERS), CY_MAX_BYTES / CY_MAX_BUFFERS);
    GBytes *large[CY_MAX_BUFFERS];
    for (guint i = 0; i < G_N_ELEMENTS(large); i++)
        large[i] = chunk;
    g_assert_null(cyllene_session_send_comm_async(s, "comm_msg", "{}", NULL, large, CY_MAX_BUFFERS, 0, session_ready, &t.test));
    comm_finish(&t, G_IO_ERROR_INVALID_ARGUMENT);
    GBytes *parts[] = { g_bytes_new("a\0\xff", 3), g_bytes_new(NULL, 0), g_bytes_new("abc", 3) };
    t.request = cyllene_session_send_comm_async(s, "comm_open", "{\"comm_id\":\"id\",\"target_name\":\"probe\"}",
        "{ \"test\":1 }", parts, G_N_ELEMENTS(parts), 0, session_ready, &t.test);
    for (guint i = 0; i < G_N_ELEMENTS(parts); i++)
        g_bytes_unref(parts[i]);
    comm_finish(&t, 0);
    comm_wait(&t, "bi");  /* Neither a shell reply nor an echo. */
    cyllene_session_set_comm_handler(s, NULL, NULL, NULL);
    g_assert_cmpuint(t.destroyed, ==, 1);
    g_assert_null(cyllene_session_send_comm_async(s, "comm_msg", "{}", NULL, NULL, 0, 0, session_ready, &t.test));
    comm_finish(&t, G_IO_ERROR_NOT_INITIALIZED);
    comm_stop(&t);
}

static void comm_timeout(void)
{
    CommTest t = {0};
    comm_start(&t, "cy-synthetic");
    comm_send(&t, "comm_msg", "silent", 80);
    while (!t.timeouts)
        g_main_context_iteration(t.test.context, TRUE);
    g_assert_cmpint(cyllene_session_comm_state(t.test.session), ==, CYLLENE_COMM_TIMED_OUT);
    g_assert_null(cyllene_session_send_comm_async(t.test.session, "comm_msg", "{}", NULL, NULL, 0, 0, session_ready, &t.test));
    comm_finish(&t, G_IO_ERROR_PENDING);
    Request run;
    submit(&t.test, &run, "reply-first", NULL, NULL);
    expect_request(&run, CYLLENE_OK, 0, "ok", "busy stream future_extension idle");
    g_assert_cmpint(cyllene_session_comm_state(t.test.session), ==, CYLLENE_COMM_READY);
    comm_send(&t, "comm_msg", "hang", 100);
    comm_wait(&t, "b");
    g_assert_cmpint(cyllene_session_comm_state(t.test.session), ==, CYLLENE_COMM_BUSY);
    while (t.timeouts < 2)
        g_main_context_iteration(t.test.context, TRUE);
    submit(&t.test, &run, "reply-first", NULL, NULL);
    g_assert_false(cyllene_session_interrupt_comm(t.test.session, "stale"));
    g_assert_true(cyllene_session_interrupt_comm(t.test.session, t.request));
    g_assert_false(cyllene_session_interrupt_comm(t.test.session, t.request));
    expect_request(&run, CYLLENE_OK, 0, "ok", "busy stream future_extension idle");
    g_assert_true(g_str_has_suffix(t.log->str, "beibsi"));
    g_assert_false(cyllene_session_interrupt_comm(t.test.session, t.request));
    comm_stop(&t);
}

static void comm_handoff(gconstpointer data)
{
    CommTest t = {0};
    CylleneTransport transport = GPOINTER_TO_INT(data);
    gboolean signal = transport == CYLLENE_TRANSPORT_TCP;
    comm_start_with_transport(&t, signal ? "cy-signal" : "cy-synthetic", transport);
    g_assert_cmpint(cyllene_session_interrupt_mode(t.test.session), ==,
                    signal ? CYLLENE_INTERRUPT_SIGNAL : CYLLENE_INTERRUPT_MESSAGE);
    comm_send(&t, "comm_msg", "handoff", 100);
    comm_wait(&t, "b");
    while (!t.timeouts)
        g_main_context_iteration(t.test.context, TRUE);
    Request run;
    submit(&t.test, &run, "handoff", NULL, NULL);
    /* Pause delivery behind the final comm output. On the peer the next
     * execution is already busy, even though we have not processed idle. */
    g_autofree char *marker = g_build_filename(root, "next-cell-busy", NULL);
    gint64 until = g_get_monotonic_time() + 2500000;
    while (!g_file_test(marker, G_FILE_TEST_EXISTS)) {
        g_assert_cmpint(g_get_monotonic_time(), <, until);
        g_usleep(500);
    }
    g_assert_cmpint(g_remove(marker), ==, 0);
    g_assert_false(cyllene_session_interrupt_comm(t.test.session, t.request));
    expect_request(&run, CYLLENE_OK, 0, "ok", "busy idle");
    g_assert_cmpstr(t.log->str, ==, "bsibi");
    g_assert_cmpuint(t.timeouts, ==, 1);
    comm_stop(&t);
}

static void comm_preempt(void)
{
    CommTest t = { .preempt = TRUE };
    comm_start(&t, "cy-synthetic");
    comm_run(&t, "comms");
    comm_finish(&t, G_IO_ERROR_CANCELLED);
    expect_request(&t.next, CYLLENE_OK, 0, "ok", "busy stream future_extension idle");
    comm_send(&t, "comm_msg", "hang", 0);
    comm_wait(&t, "b");
    comm_stop(&t);  /* Stop interrupts the handler before shutdown. */
}

static void comm_closed(CommTest *t)
{
    CylleneSession *s = t->test.session;
    g_assert_cmpint(cyllene_session_comm_state(s), ==, CYLLENE_COMM_READY);
    g_assert_false(cyllene_session_interrupt_comm(s, t->request));
    g_assert_null(cyllene_session_send_comm_async(s, "comm_msg", "{\"comm_id\":\"id\",\"data\":{}}",
                                                  NULL, NULL, 0, 0, session_ready, &t->test));
    comm_finish(t, G_IO_ERROR_CLOSED);
}

static void comm_missing_ack(void)
{
    CommTest t = { .missing_ack = TRUE };
    comm_start(&t, "cy-synthetic");
    g_signal_connect(t.test.session, "kernel-exited", G_CALLBACK(kernel_exited), &t.test);
    comm_send(&t, "comm_msg", "no-ack", 0);
    comm_wait(&t, "b");
    g_assert_true(cyllene_session_interrupt_comm(t.test.session, t.request));
    while (!t.test.exits)
        g_main_context_iteration(t.test.context, TRUE);
    g_assert_cmpuint(t.timeouts, ==, 1);
    Request run;
    submit(&t.test, &run, "must-not-run", NULL, NULL);
    expect_request(&run, CYLLENE_FAILED, G_IO_ERROR_CLOSED, "", "");
    comm_closed(&t);
    comm_stop(&t);
}

static void comm_missing_idle(void)
{
    CommTest t = {0};
    comm_start(&t, "cy-synthetic");
    comm_send(&t, "comm_msg", "no-idle", 80);
    comm_wait(&t, "b");
    Request run;
    submit(&t.test, &run, "must-not-run", NULL, NULL);
    while (!t.timeouts)
        g_main_context_iteration(t.test.context, TRUE);
    g_assert_true(cyllene_session_interrupt_comm(t.test.session, t.request));
    expect_request(&run, CYLLENE_FAILED, G_IO_ERROR_TIMED_OUT, "", "");
    g_assert_cmpstr(t.log->str, ==, "be");
    g_assert_cmpuint(t.timeouts, ==, 1);
    comm_closed(&t);
    comm_stop(&t);
}

static void comm_exit(gconstpointer data)
{
    CylleneCommState state = GPOINTER_TO_INT(data);
    CommTest t = {0};
    comm_start(&t, "cy-idle");
    g_signal_connect(t.test.session, "kernel-exited", G_CALLBACK(kernel_exited), &t.test);
    comm_send(&t, "comm_msg", state == CYLLENE_COMM_BUSY ? "hang" : "silent",
              state == CYLLENE_COMM_TIMED_OUT ? 80 : 0);
    if (state == CYLLENE_COMM_BUSY)
        comm_wait(&t, "b");
    if (state == CYLLENE_COMM_TIMED_OUT)
        while (!t.timeouts)
            g_main_context_iteration(t.test.context, TRUE);
    g_assert_cmpint(cyllene_session_comm_state(t.test.session), ==, state);
    kill_idle_peer(&t.test, CYLLENE_TRANSPORT_IPC);
    while (!t.test.exits)
        g_main_context_iteration(t.test.context, TRUE);
    comm_closed(&t);
    comm_stop(&t);
    g_assert_cmpuint(t.test.exits, ==, 1);
    g_assert_cmpuint(t.timeouts, ==, state == CYLLENE_COMM_TIMED_OUT);
}

static void comm_failed_run(void)
{
    CommTest t = {0};
    comm_start(&t, "cy-synthetic");
    g_signal_connect(t.test.session, "kernel-exited", G_CALLBACK(kernel_exited), &t.test);
    comm_send(&t, "comm_msg", "hang", 0);
    comm_wait(&t, "b");
    /* Run expires behind the callback, before its request reaches the shell. */
    CylleneExecution options = { .timeout_ms = 100 };
    cyllene_session_execute_async(t.test.session, "interrupt", &options, NULL, session_ready, &t.test);
    g_autoptr(GAsyncResult) result = wait_ready(&t.test);
    g_autoptr(GError) error = NULL;
    g_assert_cmpint(cyllene_session_execute_finish(t.test.session, result, &error), ==, CYLLENE_FAILED);
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT);
    comm_closed(&t);
    comm_stop(&t);  /* The peer still expects an interrupt before shutdown. */
    g_assert_cmpuint(t.test.exits, ==, 0);
}

static void comm_death(void)
{
    CommTest t = {0};
    comm_start(&t, "cy-idle");
    g_signal_connect(t.test.session, "kernel-exited", G_CALLBACK(kernel_exited), &t.test);
    comm_run(&t, "comms");
    /* Hold the worker at the late IOPub delivery. The pidfd, not a dispatch
     * on this context, will release it with a send still in the queue. */
    gint64 limit = g_get_monotonic_time() + 2 * G_TIME_SPAN_SECOND;
    while (!g_main_context_pending(t.test.context)) {
        g_assert_cmpint(g_get_monotonic_time(), <, limit);
        g_usleep(1000);
    }
    t.request = cyllene_session_send_comm_async(t.test.session, "comm_msg", "{\"comm_id\":\"id\",\"data\":{}}",
                                                 NULL, NULL, 0, 0, session_ready, &t.test);
    g_assert_nonnull(t.request);
    g_assert_cmpint(cyllene_session_comm_state(t.test.session), ==, CYLLENE_COMM_PENDING);
    kill_idle_peer(&t.test, CYLLENE_TRANSPORT_IPC);
    comm_finish(&t, G_IO_ERROR_CLOSED);
    g_assert_cmpuint(t.test.exits, ==, 1);
    comm_closed(&t);
    comm_stop(&t);
    CommTest fresh = {0};
    comm_start(&fresh, "cy-synthetic");
    g_assert_cmpint(cyllene_session_comm_state(fresh.test.session), ==, CYLLENE_COMM_READY);
    comm_run(&fresh, "loss");
    g_assert_cmpstr(fresh.log->str, ==, "bB!!!ciI");
    comm_stop(&fresh);
}

static CylleneHistoryRequest search(const char *pattern)
{
    CylleneHistoryRequest r = CYLLENE_HISTORY_REQUEST_INIT;
    r.access = CYLLENE_HISTORY_SEARCH;
    r.pattern = pattern;
    r.unique = TRUE;
    r.n = 1;
    r.token = G_MAXUINT64;
    return r;
}

static void history_blocking(void)
{
    g_autoptr(CylleneKernel) k = start_peer("cy-idle", CYLLENE_TRANSPORT_TCP);
    g_assert_cmpuint(cyllene_kernel_observations(k), ==, 0);
    CylleneHistoryRequest r = CYLLENE_HISTORY_REQUEST_INIT;
    g_autoptr(GError) error = NULL;
    g_autoptr(CylleneHistory) tail = cyllene_kernel_history(k, &r, NULL, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(cyllene_history_count(tail), ==, 2);
    g_assert_true(g_uuid_string_is_valid(cyllene_history_session(tail)));
    g_assert_true(g_uuid_string_is_valid(cyllene_history_request(tail)));
    g_assert_cmpint(cyllene_history_row(tail, 0)->session, ==, -2);
    g_assert_cmpint(cyllene_history_row(tail, 0)->line, ==, 4294967297);
    g_assert_null(cyllene_history_row(tail, 0)->output);
    g_assert_null(cyllene_history_row(tail, 2));
    r.access = CYLLENE_HISTORY_RANGE;
    r.raw = FALSE;
    r.output = TRUE;
    r.session = -1;
    r.start = 1;
    r.stop = 3;
    g_autoptr(CylleneHistory) range = cyllene_kernel_history(k, &r, NULL, &error);
    g_assert_no_error(error);
    g_assert_cmpstr(cyllene_history_request(tail), !=, cyllene_history_request(range));
    g_assert_true(JSON_NODE_HOLDS_NULL(cyllene_history_row(range, 0)->output));
    JsonNode *out = cyllene_history_row(range, 1)->output;
    g_assert_true(json_node_is_immutable(out));
    g_assert_cmpstr(json_node_get_string(out), ==, "<out>");
    r = search("π*?");
    g_autoptr(CylleneHistory) empty = cyllene_kernel_history(k, &r, NULL, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(cyllene_history_count(empty), ==, 0);
    g_assert_cmpuint(cyllene_kernel_observations(k), ==, CYLLENE_OBSERVED_HISTORY_TAIL |
                     CYLLENE_OBSERVED_HISTORY_RANGE | CYLLENE_OBSERVED_HISTORY_SEARCH);
    g_clear_pointer(&k, cyllene_kernel_free);
    g_assert_cmpstr(cyllene_history_row(tail, 1)->input, ==, "aπ");
}

static void history_errors(void)
{
    g_autoptr(CylleneKernel) k = start_peer("cy-idle", CYLLENE_TRANSPORT_IPC);
    g_autoptr(GError) error = NULL;
    CylleneHistoryRequest invalid[] = {
        {0}, search(NULL), search("\xff"), CYLLENE_HISTORY_REQUEST_INIT, CYLLENE_HISTORY_REQUEST_INIT,
        CYLLENE_HISTORY_REQUEST_INIT, CYLLENE_HISTORY_REQUEST_INIT, CYLLENE_HISTORY_REQUEST_INIT,
    };
    invalid[3].n = 0;
    invalid[4].n = 101;
    invalid[5].access = invalid[6].access = invalid[7].access = CYLLENE_HISTORY_RANGE;
    invalid[5].start = G_MININT64;
    invalid[6].stop = G_MAXINT64;
    invalid[7].start = 1;
    for (guint i = 0; i < G_N_ELEMENTS(invalid); i++) {
        g_assert_null(cyllene_kernel_history(k, &invalid[i], NULL, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
        g_clear_error(&error);
    }
    const char *cases[] = { "bad-json", "bad-row", "bad-type", "bad-overflow", "bad-nul", "bad-output",
                            "too-many", "too-large", "reject", "abort", "no-idle", "no-reply" };
    for (guint i = 0; i < G_N_ELEMENTS(cases); i++) {
        CylleneHistoryRequest r = search(cases[i]);
        r.output = g_str_equal(cases[i], "bad-output");
        r.timeout_ms = i >= 10 ? 150 : 2000;
        int code = i >= 10 ? G_IO_ERROR_TIMED_OUT : i >= 8 ? G_IO_ERROR_FAILED : G_IO_ERROR_INVALID_DATA;
        g_assert_null(cyllene_kernel_history(k, &r, NULL, &error));
        g_assert_error(error, G_IO_ERROR, code);
        g_clear_error(&error);
    }
    g_assert_cmpuint(cyllene_kernel_observations(k), ==, 0);
    scenario(k, "reply-first", CYLLENE_OK, "ok", "busy stream future_extension idle");
}

static void history_error(SessionTest *test, int code)
{
    g_autoptr(GAsyncResult) ready = wait_ready(test);
    g_autoptr(GError) error = NULL;
    g_assert_null(cyllene_session_history_finish(test->session, ready, &error));
    g_assert_error(error, G_IO_ERROR, code);
}

static void waiting_history(SessionTest *test, GCancellable *cancel)
{
    CylleneHistoryRequest r = search("wait");
    cyllene_session_history_async(test->session, &r, cancel, session_ready, test);
    g_autofree char *marker = g_build_filename(root, "history-waiting", NULL);
    gint64 limit = g_get_monotonic_time() + 3 * G_TIME_SPAN_SECOND;
    while (!g_file_test(marker, G_FILE_TEST_EXISTS)) {
        g_assert_cmpint(g_get_monotonic_time(), <, limit);
        g_usleep(1000);
    }
    g_assert_cmpint(g_remove(marker), ==, 0);
}

static gboolean safe_comm(const CylleneCommEvent *event, gpointer data)
{
    guint *count = data;
    g_assert_false(g_str_has_prefix(event->type, "input_"));
    g_assert_false(g_str_has_prefix(event->type, "history_"));
    g_assert_null(strstr(event->content_json, "n7-canary"));
    if (g_str_equal(event->type, "comm_msg"))
        (*count)++;
    return FALSE;
}

static void withdraw_history_comm(SessionTest *t, gboolean cancel, guint *count)
{
    cyllene_session_set_comm_handler(t->session, safe_comm, count, NULL);
    g_autoptr(GCancellable) token = g_cancellable_new();
    CylleneHistoryRequest r = search("comm-wait");
    r.timeout_ms = cancel ? 3000 : 250;
    cyllene_session_history_async(t->session, &r, token, session_ready, t);
    /* Pause before the pending passive comm source can borrow the message. */
    gint64 limit = g_get_monotonic_time() + 2 * G_TIME_SPAN_SECOND;
    while (!g_main_context_pending(t->context)) {
        g_assert_cmpint(g_get_monotonic_time(), <, limit);
        g_usleep(1000);
    }
    if (cancel)
        g_cancellable_cancel(token);
    else
        g_usleep(350000);
    history_error(t, cancel ? G_IO_ERROR_CANCELLED : G_IO_ERROR_TIMED_OUT);
}

static void history_comm(gconstpointer data)
{
    SessionTest t = {0};
    session_start(&t);
    guint count = 0;
    withdraw_history_comm(&t, GPOINTER_TO_INT(data), &count);
    session_completeness(&t);  /* Barrier: the comm must precede the next query. */
    g_assert_cmpuint(count, ==, 1);
    session_stop(&t);
    session_clear(&t);
}

static void history_comm_replace(void)
{
    SessionTest t = {0};
    session_start(&t);
    guint old = 0, current = 0;
    withdraw_history_comm(&t, TRUE, &old);
    cyllene_session_set_comm_handler(t.session, safe_comm, &current, NULL);
    session_completeness(&t);
    g_assert_cmpuint(old, ==, 0);
    g_assert_cmpuint(current, ==, 0);
    session_stop(&t);
    session_clear(&t);
}

static void history_comm_release(void)
{
    SessionTest t = {0};
    start_session(&t, "cy-idle", CYLLENE_TRANSPORT_IPC);
    const CylleneKernelInfo *info = cyllene_session_info(t.session);
    pid_t pid = json_object_get_int_member(info->content, "test_pid");
    struct pollfd fd = { .fd = pidfd_open(pid, 0), .events = POLLIN };
    g_assert_cmpint(fd.fd, >=, 0);
    guint count = 0;
    withdraw_history_comm(&t, TRUE, &count);
    g_assert_cmpuint(count, ==, 0);
    /* Idle delivery must not pin the last session reference after finish. */
    session_clear(&t);
    g_assert_cmpint(poll(&fd, 1, 6000), ==, 1);
    g_assert_true(fd.revents & POLLIN);
    close(fd.fd);
}

static void history_exit(void)
{
    SessionTest test = {0};
    session_start(&test);
    g_signal_connect(test.session, "kernel-exited", G_CALLBACK(kernel_exited), &test);
    CylleneHistoryRequest r = search("exit");
    cyllene_session_history_async(test.session, &r, NULL, session_ready, &test);
    history_error(&test, G_IO_ERROR_CLOSED);
    g_assert_false(cyllene_session_stdin_ready(test.session));
    Request run;
    submit(&test, &run, "must-not-run", NULL, NULL);
    expect_request(&run, CYLLENE_FAILED, G_IO_ERROR_CLOSED, "", "");
    g_assert_cmpuint(run.exits_at_completion, ==, 1);
    session_stop(&test);
    session_clear(&test);
}

static void history_async(void)
{
    SessionTest t = {0};
    session_start(&t);
    SessionTest old = t;
    pending_editor(&old, FALSE, NULL);
    char pattern[] = "π*?";
    CylleneHistoryRequest r = search(pattern);
    cyllene_session_history_async(t.session, &r, NULL, session_ready, &t);
    pattern[0] = 0;
    expect_completion_error(&old, G_IO_ERROR_CANCELLED);
    g_autoptr(GAsyncResult) ready = wait_ready(&t);
    g_autoptr(GError) error = NULL;
    g_autoptr(CylleneHistory) h = cyllene_session_history_finish(t.session, ready, &error);
    g_assert_no_error(error);
    g_assert_true(cyllene_session_history_is_current(t.session, h, r.token));
    g_assert_false(cyllene_session_history_is_current(t.session, h, 0));
    g_assert_cmpuint(cyllene_history_token(h), ==, G_MAXUINT64);
    waiting_history(&old, NULL);
    g_assert_false(cyllene_session_history_is_current(t.session, h, r.token));
    session_completeness(&t);
    history_error(&old, G_IO_ERROR_CANCELLED);
    g_autoptr(GCancellable) cancel = g_cancellable_new();
    waiting_history(&old, cancel);
    g_cancellable_cancel(cancel);
    history_error(&old, G_IO_ERROR_CANCELLED);
    r = search("π*?");
    waiting_history(&old, NULL);
    cyllene_session_history_async(t.session, &r, NULL, session_ready, &t);
    history_error(&old, G_IO_ERROR_CANCELLED);
    g_autoptr(GAsyncResult) newest = wait_ready(&t);
    g_autoptr(CylleneHistory) current = cyllene_session_history_finish(t.session, newest, &error);
    g_assert_no_error(error);
    g_assert_true(cyllene_session_history_is_current(t.session, current, r.token));
    cyllene_session_history_async(t.session, &r, NULL, session_ready, &old);
    g_autoptr(GAsyncResult) buffered = wait_ready(&old);
    Request run;
    submit(&t, &run, "reply-first", NULL, NULL);
    g_assert_null(cyllene_session_history_finish(t.session, buffered, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    g_clear_error(&error);
    cyllene_session_history_async(t.session, &r, NULL, session_ready, &t);
    history_error(&t, G_IO_ERROR_PENDING);
    expect_request(&run, CYLLENE_OK, 0, "ok", "busy stream future_extension idle");
    guint count = 0;
    cyllene_session_set_comm_handler(t.session, safe_comm, &count, NULL);
    waiting_history(&old, NULL);
    g_autofree char *id = cyllene_session_send_comm_async(t.session, "comm_msg", "{\"comm_id\":\"silent\"}",
        NULL, NULL, 0, 100, session_ready, &t);
    g_assert_nonnull(id);
    history_error(&old, G_IO_ERROR_CANCELLED);
    g_autoptr(GAsyncResult) sent = wait_ready(&t);
    g_assert_true(cyllene_session_send_comm_finish(t.session, sent, &error));
    cyllene_session_history_async(t.session, &r, NULL, session_ready, &t);
    history_error(&t, G_IO_ERROR_PENDING);
    g_usleep(180000);
    g_assert_cmpint(cyllene_session_comm_state(t.session), ==, CYLLENE_COMM_TIMED_OUT);
    cyllene_session_history_async(t.session, &r, NULL, session_ready, &t);
    history_error(&t, G_IO_ERROR_PENDING);
    submit(&t, &run, "reply-first", NULL, NULL);
    expect_request(&run, CYLLENE_OK, 0, "ok", "busy stream future_extension idle");
    waiting_history(&old, NULL);
    session_stop(&t);
    history_error(&old, G_IO_ERROR_CANCELLED);
    session_clear(&t);
}

typedef struct {
    SessionTest *test;
    const char *code;
    GCancellable *interrupt;
    CylleneInput *held;
    guint opened, closed, streams, comms;
    gboolean terminal;
} InputTest;

static gboolean safe_event(const CylleneEvent *event, gpointer data, GError **error)
{
    (void)error;
    InputTest *t = data;
    check_context(t->test);
    g_assert_false(g_str_has_prefix(event->type, "input_"));
    g_assert_false(g_str_has_prefix(event->type, "history_"));
    g_assert_null(strstr(event->content_json, "n7-canary"));
    if (g_str_equal(event->type, "stream")) {
        t->streams++;
        if (g_str_equal(t->code, "stdin-race")) {
            /* The worker is waiting for this batch's acknowledgement. Both
             * wakes are guaranteed pending before it can commit a response. */
            g_assert_true(cyllene_session_reply_input_take(t->test->session, t->held,
                                                          g_strdup("n7-canary"), 9, NULL));
            g_cancellable_cancel(t->interrupt);
        }
    }
    if (g_str_equal(event->type, "execute_reply") ||
        !g_strcmp0(cy_string(event->content, "execution_state"), "idle"))
        t->terminal = TRUE;
    return TRUE;
}

static void stale(CylleneSession *s, CylleneInput *input)
{
    g_autoptr(GError) error = NULL;
    g_assert_false(cyllene_session_reply_input_take(s, input, g_strdup("late"), 4, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CLOSED);
}

static void on_input(CylleneSession *s, CylleneInput *input, CylleneInputEvent event, gpointer data)
{
    InputTest *t = data;
    check_context(t->test);
    g_assert_true(t->test->session == s);
    g_assert_null(t->test->ready);
    if (event == CYLLENE_INPUT_CLOSED) {
        g_assert_true(input == t->held);
        stale(s, input);
        t->closed++;
        if (g_str_has_prefix(t->code, "stdin-terminal"))
            g_cancellable_cancel(t->interrupt);  /* Too late: do not interrupt the next cell. */
        return;
    }
    g_assert_false(t->terminal);
    g_assert_cmpuint(t->opened, ==, t->closed);
    g_assert_true(g_uuid_string_is_valid(cyllene_input_session(input)));
    g_assert_true(g_uuid_string_is_valid(cyllene_input_execution(input)));
    g_assert_true(g_str_has_prefix(cyllene_input_id(input), "peer-"));
    if (t->held) {
        stale(s, t->held);
        g_assert_cmpstr(cyllene_input_id(input), !=, cyllene_input_id(t->held));
        g_clear_pointer(&t->held, cyllene_input_unref);
    }
    t->held = cyllene_input_ref(input);
    t->opened++;
}

static void begin_input(SessionTest *test, InputTest *t, const char *code, GCancellable *interrupt,
                        GCancellable *cancel, guint ms, gboolean events)
{
    *t = (InputTest){ .test = test, .code = code, .interrupt = interrupt };
    CylleneRunPolicy policy = CYLLENE_RUN_POLICY_INIT;
    policy.on_input = on_input;
    policy.no_history = TRUE;
    policy.input_timeout_ms = ms;
    CylleneExecution options = { .timeout_ms = 3000, .on_event = events ? safe_event : NULL,
                                 .interrupt = interrupt, .user_data = t };
    cyllene_session_execute_full_async(test->session, code, &options, &policy, cancel, session_ready, test);
}

static void end_input(InputTest *t, CylleneResult result, int code)
{
    g_autoptr(GAsyncResult) ready = wait_ready(t->test);
    g_assert_cmpuint(t->opened, ==, t->closed);
    g_autoptr(GError) error = NULL;
    g_assert_cmpint(cyllene_session_execute_finish(t->test->session, ready, &error), ==, result);
    if (result == CYLLENE_FAILED)
        g_assert_error(error, G_IO_ERROR, code);
    else
        g_assert_no_error(error);
    g_clear_pointer(&t->held, cyllene_input_unref);
}

static void wait_open(InputTest *t, guint n)
{
    while (t->opened < n && !t->test->ready)
        g_main_context_iteration(t->test->context, TRUE);
    g_assert_cmpuint(t->opened, ==, n);
}

static void input_round(gconstpointer transport)
{
    SessionTest test = {0};
    start_session(&test, "cy-idle", GPOINTER_TO_INT(transport));
    g_assert_true(cyllene_session_stdin_ready(test.session));
    g_assert_cmpint(cyllene_session_interrupt_mode(test.session), ==, CYLLENE_INTERRUPT_MESSAGE);
    g_assert_cmpuint(cyllene_session_observations(test.session), ==, 0);
    CylleneRunPolicy invalid = CYLLENE_RUN_POLICY_INIT;
    invalid.on_input = on_input;
    cyllene_session_execute_full_async(test.session, "must-not-run", NULL, &invalid, NULL, session_ready, &test);
    g_autoptr(GAsyncResult) rejected = wait_ready(&test);
    g_autoptr(GError) error = NULL;
    g_assert_cmpint(cyllene_session_execute_finish(test.session, rejected, &error), ==, CYLLENE_FAILED);
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
    g_clear_error(&error);
    InputTest t;
    cyllene_session_set_comm_handler(test.session, safe_comm, &t.comms, NULL);
    begin_input(&test, &t, "stdin-round", NULL, NULL, 0, TRUE);
    Request next;
    submit(&test, &next, "reply-first", NULL, NULL);
    const char *answers[] = { "α\"\\\t", "", "n7-canary" };
    for (guint i = 0; i < 3; i++) {
        wait_open(&t, i + 1);
        g_assert_cmpint(cyllene_input_password(t.held), ==, i == 2);
        g_assert_cmpstr(cyllene_input_prompt(t.held), ==, i == 2 ? "secret" : "π?");
        const char *bad[] = { "x\ny", "x\ry", "x\0y", "x\xffy", "\xe2\x80\xa8" };
        for (guint j = 0; j < G_N_ELEMENTS(bad); j++) {
            g_assert_false(cyllene_session_reply_input_take(test.session, t.held, g_memdup2(bad[j], 3), 3, &error));
            g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
            g_clear_error(&error);
        }
        g_assert_false(cyllene_session_reply_input_take(test.session, t.held, g_malloc0(16385), 16385, &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
        g_clear_error(&error);
        g_assert_true(cyllene_session_reply_input_take(test.session, t.held, g_strdup(answers[i]),
                                                      strlen(answers[i]), &error));
        g_assert_false(cyllene_session_cancel_input(test.session, t.held, &error));
        g_assert_true(g_error_matches(error, G_IO_ERROR, G_IO_ERROR_PENDING) ||
                      g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CLOSED));
        g_clear_error(&error);
    }
    g_autoptr(CylleneInput) old = cyllene_input_ref(t.held);
    end_input(&t, CYLLENE_OK, 0);
    g_assert_cmpuint(t.streams, ==, 24);
    g_assert_cmpuint(t.comms, ==, 1);
    g_assert_cmpuint(cyllene_session_observations(test.session), ==,
                     CYLLENE_OBSERVED_INPUT | CYLLENE_OBSERVED_PASSWORD);
    expect_request(&next, CYLLENE_OK, 0, "ok", "busy stream future_extension idle");
    session_stop(&test);
    g_assert_false(cyllene_session_stdin_ready(test.session));
    session_clear(&test);
    test = (SessionTest){0};
    session_start(&test);
    stale(test.session, old);
    g_assert_cmpuint(cyllene_session_observations(test.session), ==, 0);
    session_stop(&test);
    session_clear(&test);
}

static void input_interrupt(void)
{
    SessionTest test = {0};
    session_start(&test);
    const char *codes[] = { "stdin-early", "stdin-dismiss", "stdin-caught", "stdin-interrupt",
                            "stdin-terminal-idle", "stdin-terminal-reply" };
    for (guint i = 0; i < G_N_ELEMENTS(codes); i++) {
        g_autoptr(GCancellable) interrupt = g_cancellable_new();
        if (!i)
            g_cancellable_cancel(interrupt);
        InputTest t;
        begin_input(&test, &t, codes[i], interrupt, NULL, 0, TRUE);
        if (i > 0)
            wait_open(&t, 1);
        if (i == 1 || i == 2)
            g_assert_true(cyllene_session_cancel_input(test.session, t.held, NULL));
        if (i == 3)
            g_cancellable_cancel(interrupt);
        end_input(&t, i == 2 || i >= 4 ? CYLLENE_OK : CYLLENE_CELL_ERROR, 0);
        g_assert_cmpuint(t.opened, ==, i != 0);
    }
    session_stop(&test);
    session_clear(&test);
}

static void input_races(void)
{
    SessionTest a = {0};
    session_start(&a);
    SessionTest b = a;
    b.session = NULL;
    cyllene_session_start_async(find_spec("cy-idle"), root, CYLLENE_TRANSPORT_TCP, 3000, NULL,
                                session_ready, &b);
    g_autoptr(GAsyncResult) started = wait_ready(&b);
    b.session = cyllene_session_start_finish(started, NULL);
    g_assert_nonnull(b.session);
    InputTest first, second;
    begin_input(&a, &first, "stdin-dismiss", NULL, NULL, 0, TRUE);
    begin_input(&b, &second, "stdin-caught", NULL, NULL, 0, TRUE);
    wait_open(&first, 1);
    wait_open(&second, 1);
    stale(a.session, second.held);
    stale(b.session, first.held);
    g_assert_true(cyllene_session_cancel_input(a.session, first.held, NULL));
    g_assert_true(cyllene_session_cancel_input(b.session, second.held, NULL));
    end_input(&first, CYLLENE_CELL_ERROR, 0);
    end_input(&second, CYLLENE_OK, 0);
    session_stop(&b);
    g_object_unref(b.session);

    g_autoptr(GCancellable) interrupt = g_cancellable_new();
    begin_input(&a, &first, "stdin-race", interrupt, NULL, 0, TRUE);
    end_input(&first, CYLLENE_CELL_ERROR, 0);
    g_assert_cmpuint(first.streams, ==, 1);
    guint count = 0;
    cyllene_session_set_comm_handler(a.session, safe_comm, &count, NULL);
    g_autofree char *id = cyllene_session_send_comm_async(a.session, "comm_msg", "{\"comm_id\":\"hang\"}",
        NULL, NULL, 0, 3000, session_ready, &a);
    g_assert_nonnull(id);
    g_autoptr(GAsyncResult) sent = wait_ready(&a);
    g_assert_true(cyllene_session_send_comm_finish(a.session, sent, NULL));
    while (cyllene_session_comm_state(a.session) != CYLLENE_COMM_BUSY)
        g_main_context_iteration(a.context, TRUE);
    g_autoptr(GCancellable) early = g_cancellable_new();
    g_cancellable_cancel(early);
    begin_input(&a, &first, "stdin-early", early, NULL, 0, TRUE);
    g_assert_true(cyllene_session_interrupt_comm(a.session, id));
    end_input(&first, CYLLENE_CELL_ERROR, 0);
    g_assert_cmpuint(first.opened, ==, 0);
    g_assert_cmpint(cyllene_session_comm_state(a.session), ==, CYLLENE_COMM_READY);
    session_stop(&a);
    session_clear(&a);
}

static void input_limits(void)
{
    SessionTest test = {0};
    session_start(&test);
    InputTest t;
    begin_input(&test, &t, "stdin-limit", NULL, NULL, 0, FALSE);
    for (guint i = 1; i <= 64; i++) {
        wait_open(&t, i);
        g_assert_true(cyllene_session_reply_input_take(test.session, t.held, g_strdup(""), 0, NULL));
    }
    end_input(&t, CYLLENE_FAILED, G_IO_ERROR_INVALID_DATA);
    g_assert_cmpuint(t.opened, ==, 64);
    session_stop(&test);
    session_clear(&test);

    test = (SessionTest){0};
    session_start(&test);
    begin_input(&test, &t, "stdin-reject", NULL, NULL, 0, TRUE);
    wait_open(&t, 1);
    g_assert_true(cyllene_session_cancel_input(test.session, t.held, NULL));
    end_input(&t, CYLLENE_FAILED, G_IO_ERROR_FAILED);
    session_stop(&test);
    session_clear(&test);

    test = (SessionTest){0};
    session_start(&test);
    begin_input(&test, &t, "stdin-no-busy", NULL, NULL, 100, FALSE);
    end_input(&t, CYLLENE_FAILED, G_IO_ERROR_TIMED_OUT);
    g_assert_cmpuint(t.opened, ==, 0);
    session_stop(&test);
    session_clear(&test);
}

static void input_drain_exit(gconstpointer data)
{
    CylleneTransport transport = GPOINTER_TO_INT(data);
    SessionTest test = {0};
    start_session(&test, "cy-idle", transport);
    g_signal_connect(test.session, "kernel-exited", G_CALLBACK(kernel_exited), &test);
    InputTest run;
    begin_input(&test, &run, "stdin-drain-exit", NULL, NULL, 0, TRUE);
    wait_open(&run, 1);
    Request queued;
    submit(&test, &queued, "must-not-run", NULL, NULL);
    SessionTest stop = test;
    expect_stop_exit(&stop, transport);
    end_input(&run, CYLLENE_FAILED, G_IO_ERROR_CANCELLED);
    expect_request(&queued, CYLLENE_FAILED, G_IO_ERROR_CANCELLED, "", "");
    session_stop(&test);
    g_assert_cmpuint(test.exits, ==, 0);
    session_clear(&test);
}

static void input_idle_exit_shutdown(void)
{
    SessionTest test = {0};
    start_session(&test, "cy-idle", CYLLENE_TRANSPORT_IPC);
    g_signal_connect(test.session, "kernel-exited", G_CALLBACK(kernel_exited), &test);
    kill_idle_peer(&test, CYLLENE_TRANSPORT_IPC);
    InputTest run;
    begin_input(&test, &run, "must-not-run", NULL, NULL, 0, TRUE);
    /* Stop suppresses the notice, not the already rejected Run's result. */
    SessionTest stop = test;
    session_stop(&stop);
    end_input(&run, CYLLENE_FAILED, G_IO_ERROR_CLOSED);
    g_assert_cmpuint(run.opened, ==, 0);
    g_assert_cmpuint(test.exits, ==, 0);
    session_clear(&test);
}

static void input_exit_during_delivery(gconstpointer data)
{
    SessionTest test = {0};
    session_start(&test);
    InputTest t;
    begin_input(&test, &t, data, NULL, NULL, 0, TRUE);
    wait_open(&t, 1);
    /* Keep normal-priority notices runnable but never dispatch output. */
    g_autoptr(GSource) redraw = g_idle_source_new();
    g_source_set_priority(redraw, G_PRIORITY_HIGH_IDLE);
    g_source_set_callback(redraw, always_ready, NULL, NULL);
    g_source_attach(redraw, test.context);
    if (g_str_equal(data, "stdin-exit-error-stream")) {
        g_autoptr(GAsyncResult) result = wait_ready(&test);
        g_autoptr(GError) error = NULL;
        g_assert_cmpuint(t.closed, ==, 1);
        g_assert_cmpint(cyllene_session_execute_finish(test.session, result, &error), ==, CYLLENE_FAILED);
        g_assert_error(error, G_SPAWN_EXIT_ERROR, 42);
        g_clear_pointer(&t.held, cyllene_input_unref);
    } else {
        end_input(&t, CYLLENE_FAILED, G_IO_ERROR_CLOSED);
    }
    g_source_destroy(redraw);
    g_assert_cmpuint(t.streams, ==, 0);
    g_assert_false(cyllene_session_stdin_ready(test.session));
    cyllene_session_set_comm_handler(test.session, safe_comm, &t.comms, NULL);
    g_assert_null(cyllene_session_send_comm_async(test.session, "comm_msg", "{\"comm_id\":\"late\"}",
                                                 NULL, NULL, 0, 0, session_ready, &test));
    g_autoptr(GAsyncResult) refused = wait_ready(&test);
    g_autoptr(GError) error = NULL;
    g_assert_false(cyllene_session_send_comm_finish(test.session, refused, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CLOSED);
    session_stop(&test);
    session_clear(&test);
}

typedef struct {
    GCancellable *cancel;
    guint terminals;
} FinalEvent;

static gboolean delay_terminal(const CylleneEvent *event, gpointer data, GError **error)
{
    (void)error;
    FinalEvent *last = data;
    if (g_str_equal(event->type, "execute_reply") ||
        !g_strcmp0(cy_string(event->content, "execution_state"), "idle")) {
        if (++last->terminals == 2) {
            if (last->cancel)
                g_cancellable_cancel(last->cancel);
            else
                g_usleep(350000);
        }
    }
    return TRUE;
}

static void blocking_final_delivery(gconstpointer data)
{
    g_autoptr(CylleneKernel) k = start_peer("cy-idle", CYLLENE_TRANSPORT_IPC);
    g_autoptr(GCancellable) cancel = GPOINTER_TO_INT(data) ? g_cancellable_new() : NULL;
    FinalEvent last = { .cancel = cancel };
    CylleneExecution options = { .timeout_ms = 250, .on_event = delay_terminal, .user_data = &last };
    g_autoptr(GError) error = NULL;
    g_assert_cmpint(cyllene_kernel_execute(k, "reply-first", &options, cancel, &error), ==, CYLLENE_FAILED);
    g_assert_cmpuint(last.terminals, ==, 2);
    int code = cancel ? G_IO_ERROR_CANCELLED : G_IO_ERROR_TIMED_OUT;
    g_assert_error(error, G_IO_ERROR, code);
}

static void final_delivery(gconstpointer data)
{
    SessionTest t = {0};
    session_start(&t);
    g_autoptr(GCancellable) cancel = GPOINTER_TO_INT(data) ? g_cancellable_new() : NULL;
    FinalEvent last = { .cancel = cancel };
    CylleneExecution options = { .timeout_ms = 250, .on_event = delay_terminal, .user_data = &last };
    cyllene_session_execute_async(t.session, "reply-first", &options, cancel, session_ready, &t);
    g_autoptr(GAsyncResult) result = wait_ready(&t);
    g_autoptr(GError) error = NULL;
    g_assert_cmpuint(last.terminals, ==, 2);
    g_assert_cmpint(cyllene_session_execute_finish(t.session, result, &error), ==, CYLLENE_FAILED);
    int code = cancel ? G_IO_ERROR_CANCELLED : G_IO_ERROR_TIMED_OUT;
    g_assert_error(error, G_IO_ERROR, code);
    session_stop(&t);
    session_clear(&t);
}

static void input_failures(void)
{
    static const struct { const char *code; int reason; } cases[] = {
        { "stdin-bad", G_IO_ERROR_INVALID_DATA }, { "stdin-bad-nul", G_IO_ERROR_INVALID_DATA },
        { "stdin-bad-json", G_IO_ERROR_INVALID_DATA }, { "stdin-bad-conflict", G_IO_ERROR_INVALID_DATA },
        { "stdin-bad-buffer", G_IO_ERROR_INVALID_DATA }, { "stdin-bad-large", G_IO_ERROR_INVALID_DATA },
        { "stdin-bad-utf8", G_IO_ERROR_INVALID_DATA }, { "stdin-bad-duplicate", G_IO_ERROR_INVALID_DATA },
        { "stdin-timeout", G_IO_ERROR_TIMED_OUT }, { "stdin-starved", G_IO_ERROR_TIMED_OUT },
        { "stdin-cancel", G_IO_ERROR_CANCELLED }, { "stdin-stop", G_IO_ERROR_CANCELLED },
        { "stdin-exit", G_IO_ERROR_CLOSED },
    };
    for (guint i = 0; i < G_N_ELEMENTS(cases); i++) {
        const char *code = cases[i].code;
        gboolean stopping = g_str_equal(code, "stdin-stop");
        g_test_message("%s", code);
        SessionTest test = {0};
        start_session(&test, "cy-idle", CYLLENE_TRANSPORT_IPC);
        SessionTest stop = test;
        g_autoptr(GCancellable) cancel = g_cancellable_new();
        InputTest t;
        begin_input(&test, &t, code, NULL, cancel, cases[i].reason == G_IO_ERROR_TIMED_OUT ? 150 : 0, FALSE);
        Request next;
        submit(&test, &next, "must-not-run", NULL, NULL);
        if (g_str_equal(code, "stdin-starved"))
            g_usleep(350000);  /* The worker must withdraw the undispatched OPEN. */
        if (cases[i].reason == G_IO_ERROR_CANCELLED) {
            wait_open(&t, 1);
            if (!stopping)
                g_cancellable_cancel(cancel);
            else
                cyllene_session_shutdown_async(test.session, session_ready, &stop);
            stale(test.session, t.held);
        }
        end_input(&t, CYLLENE_FAILED, cases[i].reason);
        if (cases[i].reason == G_IO_ERROR_TIMED_OUT)
            g_assert_cmpuint(t.opened, ==, g_str_equal(code, "stdin-timeout"));
        expect_request(&next, CYLLENE_FAILED, stopping ? G_IO_ERROR_CANCELLED : G_IO_ERROR_CLOSED, "", "");
        if (stopping) {
            g_autoptr(GAsyncResult) stopped = wait_ready(&stop);
            g_assert_true(cyllene_session_shutdown_finish(test.session, stopped, NULL));
        }
        session_stop(&test);
        session_clear(&test);
    }
}

static void wire_messages(void)
{
    CyWire wire = { .context = zmq_ctx_new(), .key = "wire-test", .session = g_strdup("session") };
    void *sender = wire.sockets[CY_SHELL] = zmq_socket(wire.context, ZMQ_PAIR);
    void *receiver = wire.sockets[CY_IOPUB] = zmq_socket(wire.context, ZMQ_PAIR);
    g_assert_cmpint(zmq_bind(sender, "inproc://test"), ==, 0);
    g_assert_cmpint(zmq_connect(receiver, "inproc://test"), ==, 0);
    /* Independent HMAC-SHA256 fixture, including the original JSON whitespace. */
    const char *frames[] = {
        "topic", "<IDS|MSG>", "4abf2efe2ea960205abc2203cea229e53f240b3a09af8f9c69be0cd70c7e2908",
        "{\"msg_type\": \"stream\"}", "{}", "{}", "{\"text\":\"hi\"}", "buffer"
    };
    for (int changed = 0; changed <= 1; changed++) {
        if (changed)
            frames[5] = "{ }";
        for (guint i = 0; i < G_N_ELEMENTS(frames); i++) {
            int flags = i + 1 < G_N_ELEMENTS(frames) ? ZMQ_SNDMORE : 0;
            g_assert_cmpint(zmq_send(sender, frames[i], strlen(frames[i]), flags), >=, 0);
        }
        g_auto(CyMessage) m = {0};
        g_assert_true(cy_wire_receive(&wire, CY_IOPUB, &m, NULL));
        if (changed) {
            g_assert_null(m.header);
            g_assert_nonnull(m.loss);
            g_assert_cmpuint(m.n_buffers, ==, 0);
        } else {
            g_assert_cmpstr(cy_string(m.content, "text"), ==, "hi");
            g_assert_cmpstr(m.header_json, ==, frames[3]);
            g_assert_cmpstr(m.metadata_json, ==, frames[5]);
            g_assert_cmpuint(m.n_buffers, ==, 1);
            g_assert_cmpmem(g_bytes_get_data(m.buffers[0], NULL), g_bytes_get_size(m.buffers[0]), "buffer", 6);
        }
    }
    /* A single intact message over budget must not expose its valid prefix
     * or leave a trailing part in front of the next signed message. */
    frames[5] = "{}";
    for (guint i = 0; i < G_N_ELEMENTS(frames); i++)
        g_assert_cmpint(zmq_send(sender, frames[i], strlen(frames[i]), ZMQ_SNDMORE), >=, 0);
    g_autofree char *chunk = g_malloc0(CY_MAX_BYTES / 2);
    for (guint i = 0; i < 2; i++)
        g_assert_cmpint(zmq_send(sender, chunk, CY_MAX_BYTES / 2, ZMQ_SNDMORE), >=, 0);
    g_assert_cmpint(zmq_send(sender, "", 0, 0), ==, 0);
    g_auto(CyMessage) rejected = {0};
    g_assert_true(cy_wire_receive(&wire, CY_IOPUB, &rejected, NULL));
    g_assert_nonnull(rejected.loss);
    g_assert_null(rejected.header);
    g_assert_cmpuint(rejected.n_buffers, ==, 0);
    g_assert_true(cy_wire_send(&wire, CY_SHELL, "id", "test_request", "{}", NULL));
    g_auto(CyMessage) m = {0};
    g_assert_true(cy_wire_receive(&wire, CY_IOPUB, &m, NULL));
    g_assert_cmpstr(cy_string(m.header, "session"), ==, "session");
    g_assert_cmpstr(cy_string(m.header, "msg_id"), ==, "id");
    g_assert_cmpstr(cy_string(m.header, "msg_type"), ==, "test_request");
    cy_wire_close(&wire);
}

static void connection(gconstpointer data)
{
    CylleneTransport transport = GPOINTER_TO_INT(data);
    CyProcess p = {0};
    g_autoptr(GError) error = NULL;
    g_assert_true(cy_process_start(&p, find_spec("cy-test-process"), root, transport, &error));
    g_assert_no_error(error);
    g_autofree char *path = g_strdup(p.path);
    assert_private_connection(path);
    g_autoptr(JsonParser) parser = json_parser_new();
    g_assert_true(json_parser_load_from_file(parser, path, NULL));
    JsonObject *obj = json_node_get_object(json_parser_get_root(parser));
    g_autofree char *ipc_dir = NULL;
    if (transport == CYLLENE_TRANSPORT_IPC) {
        g_assert_cmpstr(cy_string(obj, "transport"), ==, "ipc");
        g_assert_cmpstr(cy_string(obj, "ip"), ==, p.ipc_prefix);
        g_assert_true(g_path_is_absolute(p.ipc_prefix));
        ipc_dir = g_path_get_dirname(path);
        g_autofree char *parent = g_path_get_dirname(p.ipc_prefix);
        g_assert_cmpstr(parent, ==, ipc_dir);
        GStatBuf st;
        g_assert_cmpint(g_stat(ipc_dir, &st), ==, 0);
        g_assert_cmpint(st.st_mode & 0777, ==, 0700);
    } else {
        g_assert_null(p.ipc_prefix);
        g_assert_cmpstr(cy_string(obj, "ip"), ==, "127.0.0.1");
        g_assert_cmpstr(cy_string(obj, "transport"), ==, "tcp");
    }
    g_assert_cmpstr(cy_string(obj, "signature_scheme"), ==, "hmac-sha256");
    g_assert_cmpuint(strlen(cy_string(obj, "key")), ==, 64);
    const char *ports[] = { "shell_port", "iopub_port", "control_port", "stdin_port", "hb_port" };
    for (guint i = 0; i < G_N_ELEMENTS(ports); i++) {
        gint64 port = json_object_get_int_member(obj, ports[i]);
        g_assert_cmpint(port, >, 0);
        if (ipc_dir) {
            g_assert_cmpint(port, ==, i + 1);
            /* Simulate all five leftover entries, including stdin and heartbeat. */
            g_autofree char *entry = g_strdup_printf("%s-%u", p.ipc_prefix, (guint)port);
            g_assert_true(g_file_set_contents(entry, "", 0, NULL));
        }
        for (guint j = 0; j < i; j++)
            g_assert_cmpint(port, !=, json_object_get_int_member(obj, ports[j]));
    }
    g_assert_false(cy_process_close(&p, 0, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT);
    g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
    if (ipc_dir)
        g_assert_false(g_file_test(ipc_dir, G_FILE_TEST_EXISTS));
}

static void invalid_transport(void)
{
    g_autoptr(GError) error = NULL;
    const CylleneSpec *spec = find_spec("cy-test-process");
    g_assert_null(cyllene_kernel_start_with_transport(spec, NULL, (CylleneTransport)99,
                                                      100, NULL, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
}

static void startup_failure(gboolean early, gboolean ipc)
{
    g_autofree char *dir = g_build_filename(root, ipc ? "ipc" : "tcp", early ? "exit" : "timeout", NULL);
    g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
    g_autofree char *marker = g_build_filename(dir, "marker", NULL);
    g_autofree char *trigger = g_build_filename(dir, "exit-now", NULL);
    if (early)
        g_assert_true(g_file_set_contents(trigger, "", 0, NULL));
    g_autoptr(GError) error = NULL;
    const CylleneSpec *spec = find_spec("cy-test-process");
    guint timeout = early ? 3000 : 300;
    if (ipc)
        g_assert_null(cyllene_kernel_start_with_transport(spec, dir, CYLLENE_TRANSPORT_IPC,
                                                          timeout, NULL, &error));
    else
        g_assert_null(cyllene_kernel_start(spec, dir, timeout, NULL, &error));
    if (early)
        g_assert_error(error, G_SPAWN_EXIT_ERROR, 42);
    else
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT);
    g_autofree char *text = NULL;
    g_assert_true(g_file_get_contents(marker, &text, NULL, NULL));
    g_auto(GStrv) lines = g_strsplit(text, "\n", 3);
    pid_t pid = g_ascii_strtoll(lines[0], NULL, 10);
    g_assert_cmpint(pid, >, 0);
    g_assert_true(g_path_is_absolute(lines[1]));
    g_assert_false(g_file_test(lines[1], G_FILE_TEST_EXISTS));
    if (ipc) {
        g_autofree char *parent = g_path_get_dirname(lines[1]);
        g_assert_false(g_file_test(parent, G_FILE_TEST_EXISTS));
    }
    g_assert_cmpint(kill(pid, 0), ==, -1);
    g_assert_cmpint(errno, ==, ESRCH);
}

static void startup_failures(gconstpointer data)
{
    gboolean ipc = GPOINTER_TO_INT(data) == CYLLENE_TRANSPORT_IPC;
    startup_failure(TRUE, ipc);
    startup_failure(FALSE, ipc);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    setup();
    g_test_add_func("/spec/discovery", discovery);
    g_test_add_func("/spec/bad-arguments", bad_specs);
    g_test_add_func("/session/both-channels", completion);
    g_test_add_func("/session/parent-routing", routing);
    g_test_add_func("/session/fifo", session_fifo);
    g_test_add_func("/session/interrupt-queued-cancel", session_interrupt);
    g_test_add_func("/session/busy-shutdown", session_busy_shutdown);
    g_test_add_func("/session/cancel-start", session_cancel_start);
    g_test_add_func("/session/event-error", session_event_error);
    g_test_add_data_func("/session/burst", GINT_TO_POINTER(FALSE), session_burst);
    g_test_add_data_func("/session/burst-cancel", GINT_TO_POINTER(TRUE), session_burst);
    g_test_add_data_func("/session/starved-timeout", GINT_TO_POINTER(FALSE), session_starved);
    g_test_add_data_func("/session/starved-cancel", GINT_TO_POINTER(TRUE), session_starved);
    g_test_add_func("/session/discover-release", session_release);
    g_test_add_data_func("/session/idle-exit/tcp", GINT_TO_POINTER(CYLLENE_TRANSPORT_TCP), session_idle_exit);
    g_test_add_data_func("/session/idle-exit/ipc", GINT_TO_POINTER(CYLLENE_TRANSPORT_IPC), session_idle_exit);
    g_test_add_data_func("/session/idle-exit/run", GINT_TO_POINTER(FALSE), session_exit_race);
    g_test_add_data_func("/session/idle-exit/shutdown", GINT_TO_POINTER(TRUE), session_exit_race);
    g_test_add_func("/session/idle-exit/interactive-stop", input_idle_exit_shutdown);
    g_test_add_func("/session/active-exit", session_active_exit);
    g_test_add_data_func("/session/interrupt-exit/tcp", GINT_TO_POINTER(CYLLENE_TRANSPORT_TCP), session_interrupt_exit);
    g_test_add_data_func("/session/interrupt-exit/ipc", GINT_TO_POINTER(CYLLENE_TRANSPORT_IPC), session_interrupt_exit);
    g_test_add_func("/editor/blocking", editor_blocking);
    g_test_add_func("/editor/errors", editor_errors);
    g_test_add_func("/editor/session", editor_session);
    g_test_add_func("/editor/async-errors", editor_async_errors);
    g_test_add_func("/editor/cancel", editor_cancel);
    g_test_add_func("/editor/exit", editor_exit);
    g_test_add_func("/editor/supersede", editor_supersede);
    g_test_add_func("/editor/preempt", editor_preempt);
    g_test_add_func("/comm/capture", comm_capture);
    g_test_add_func("/comm/limits", comm_limits);
    g_test_add_func("/comm/timeout-interrupt", comm_timeout);
    g_test_add_data_func("/comm/handoff-tcp", GINT_TO_POINTER(CYLLENE_TRANSPORT_TCP), comm_handoff);
    g_test_add_data_func("/comm/handoff-ipc", GINT_TO_POINTER(CYLLENE_TRANSPORT_IPC), comm_handoff);
    g_test_add_func("/comm/missing-interrupt-ack", comm_missing_ack);
    g_test_add_func("/comm/missing-interrupt-idle", comm_missing_idle);
    g_test_add_func("/comm/preempt-stop", comm_preempt);
    g_test_add_func("/comm/death-restart", comm_death);
    g_test_add_data_func("/comm/exit-pending", GINT_TO_POINTER(CYLLENE_COMM_PENDING), comm_exit);
    g_test_add_data_func("/comm/exit-busy", GINT_TO_POINTER(CYLLENE_COMM_BUSY), comm_exit);
    g_test_add_data_func("/comm/exit-timeout", GINT_TO_POINTER(CYLLENE_COMM_TIMED_OUT), comm_exit);
    g_test_add_func("/comm/failed-run", comm_failed_run);
    g_test_add_func("/history/blocking", history_blocking);
    g_test_add_func("/history/errors", history_errors);
    g_test_add_func("/history/async", history_async);
    g_test_add_func("/history/exit", history_exit);
    g_test_add_func("/history/comm-release", history_comm_release);
    g_test_add_func("/history/comm-replace", history_comm_replace);
    g_test_add_data_func("/history/comm-cancel", GINT_TO_POINTER(TRUE), history_comm);
    g_test_add_data_func("/history/comm-timeout", GINT_TO_POINTER(FALSE), history_comm);
    g_test_add_data_func("/input/exit-delivery", "stdin-exit-stream", input_exit_during_delivery);
    g_test_add_data_func("/input/crash-delivery", "stdin-exit-error-stream", input_exit_during_delivery);
    g_test_add_data_func("/protocol/final-cancel", GINT_TO_POINTER(TRUE), blocking_final_delivery);
    g_test_add_data_func("/protocol/final-timeout", GINT_TO_POINTER(FALSE), blocking_final_delivery);
    g_test_add_data_func("/session/final-cancel", GINT_TO_POINTER(TRUE), final_delivery);
    g_test_add_data_func("/session/final-timeout", GINT_TO_POINTER(FALSE), final_delivery);
    g_test_add_data_func("/input/tcp", GINT_TO_POINTER(CYLLENE_TRANSPORT_TCP), input_round);
    g_test_add_data_func("/input/ipc", GINT_TO_POINTER(CYLLENE_TRANSPORT_IPC), input_round);
    g_test_add_func("/input/interrupt", input_interrupt);
    g_test_add_func("/input/failures", input_failures);
    g_test_add_func("/input/races", input_races);
    g_test_add_func("/input/limits", input_limits);
    g_test_add_func("/wire/signed-frames", wire_messages);
    g_test_add_func("/info/snapshot", kernel_info);
    g_test_add_func("/info/cli", info_cli);
    g_test_add_data_func("/protocol/tcp", GINT_TO_POINTER(CYLLENE_TRANSPORT_TCP), protocol);
    g_test_add_data_func("/protocol/ipc", GINT_TO_POINTER(CYLLENE_TRANSPORT_IPC), protocol);
    g_test_add_func("/protocol/delayed-idle", delayed_idle);
    g_test_add_data_func("/protocol/no-idle", "no-idle", incomplete);
    g_test_add_data_func("/protocol/no-reply", "no-reply", incomplete);
    g_test_add_func("/process/invalid-transport", invalid_transport);
    g_test_add_data_func("/process/tcp/connection", GINT_TO_POINTER(CYLLENE_TRANSPORT_TCP), connection);
    g_test_add_data_func("/process/ipc/connection", GINT_TO_POINTER(CYLLENE_TRANSPORT_IPC), connection);
    g_test_add_data_func("/process/tcp/startup", GINT_TO_POINTER(CYLLENE_TRANSPORT_TCP), startup_failures);
    g_test_add_data_func("/process/ipc/startup", GINT_TO_POINTER(CYLLENE_TRANSPORT_IPC), startup_failures);
    const struct { const char *path; GTestDataFunc test; } both[] = {
        { "/process/crash-helpers", crash_helpers },
        { "/process/idle-helpers", idle_helpers },
        { "/input/drain-exit", input_drain_exit },
        { "/editor/truncated-offsets", truncated_offsets },
        { "/protocol/drain-exit", drain_exit },
        { "/session/drain-exit", session_drain_exit },
        { "/comm/drain-exit", comm_drain_exit },
        { "/comm/truncated-status", comm_truncated },
        { "/protocol/overlapping-probes", overlapping_probes },
        { "/protocol/unique-reply", unique_reply },
        { "/protocol/truncated-status", truncated_status },
        { "/editor/truncated-match", truncated_match },
    };
    for (guint i = 0; i < G_N_ELEMENTS(both); i++) {
        g_autofree char *tcp = g_strconcat(both[i].path, "/tcp", NULL);
        g_autofree char *ipc = g_strconcat(both[i].path, "/ipc", NULL);
        g_test_add_data_func(tcp, GINT_TO_POINTER(CYLLENE_TRANSPORT_TCP), both[i].test);
        g_test_add_data_func(ipc, GINT_TO_POINTER(CYLLENE_TRANSPORT_IPC), both[i].test);
    }
    int status = g_test_run();
    g_ptr_array_unref(specs);
    remove_tree(root);
    g_free(root);
    return status;
}
