/* Run only via n7-live: an ephemeral local kernelspec and in-memory history. */
#include <cyllene/cyllene.h>

#include <string.h>

#define CANARY "n7-private-value"

typedef struct {
    CylleneSession *session;
    GAsyncResult *ready;
    const char *expected_text;
    guint opened, closed;
    gboolean interrupted;
} Trial;

static void ready(GObject *source, GAsyncResult *result, gpointer data)
{
    Trial *t = data;
    g_assert_true(source == (GObject *)t->session);
    g_assert_null(t->ready);
    g_assert_cmpuint(t->opened, ==, t->closed);
    t->ready = g_object_ref(result);
}

static GAsyncResult *wait_ready(Trial *t)
{
    while (!t->ready)
        g_main_context_iteration(NULL, TRUE);
    return g_steal_pointer(&t->ready);
}

static void input(CylleneSession *session, CylleneInput *handle, CylleneInputEvent event, gpointer data)
{
    Trial *t = data;
    if (event == CYLLENE_INPUT_CLOSED) {
        t->closed++;
        return;
    }
    g_assert_cmpuint(t->opened, ==, t->closed);
    t->opened++;
    const char *prompt = cyllene_input_prompt(handle);
    gboolean wait = g_str_equal(prompt, "wait");
    gboolean password = g_str_equal(prompt, "masked") || wait;
    g_assert_cmpint(cyllene_input_password(handle), ==, password);
    if (wait) {
        g_assert_true(cyllene_session_cancel_input(session, handle, NULL));
        return;
    }
    const char *answer = password ? CANARY : g_str_equal(prompt, "empty") ? "" : "π😀";
    g_assert_true(cyllene_session_reply_input_take(session, handle, g_strdup(answer), strlen(answer), NULL));
}

static gboolean event(const CylleneEvent *event, gpointer data, GError **error)
{
    (void)error;
    Trial *t = data;
    g_assert_null(strstr(event->content_json, CANARY));
    g_assert_false(g_str_has_prefix(event->type, "input_"));
    g_assert_false(g_str_has_prefix(event->type, "history_"));
    if (t->expected_text && g_str_equal(event->type, "execute_result")) {
        JsonObject *bundle = json_object_get_object_member(event->content, "data");
        g_assert_cmpstr(json_object_get_string_member(bundle, "text/plain"), ==, t->expected_text);
        t->expected_text = NULL;
    }
    if (g_str_equal(event->type, "error"))
        t->interrupted |= g_strcmp0(json_object_get_string_member(event->content, "ename"), "KeyboardInterrupt") == 0;
    return TRUE;
}

static void execute(Trial *t, const char *code, gboolean interactive, gboolean store, CylleneResult expected)
{
    CylleneExecution options = { .timeout_ms = 7000, .on_event = event, .user_data = t };
    CylleneRunPolicy policy = CYLLENE_RUN_POLICY_INIT;
    policy.on_input = interactive ? input : NULL;
    policy.no_history = !store;
    policy.input_timeout_ms = 3000;
    cyllene_session_execute_full_async(t->session, code, &options, &policy, NULL, ready, t);
    g_autoptr(GAsyncResult) result = wait_ready(t);
    g_autoptr(GError) error = NULL;
    CylleneResult got = cyllene_session_execute_finish(t->session, result, &error);
    g_assert_no_error(error);
    g_assert_cmpint(got, ==, expected);
    g_assert_null(t->expected_text);
}

static CylleneHistory *history(Trial *t, CylleneHistoryRequest *r, guint count)
{
    cyllene_session_history_async(t->session, r, NULL, ready, t);
    g_autoptr(GAsyncResult) result = wait_ready(t);
    g_autoptr(GError) error = NULL;
    CylleneHistory *h = cyllene_session_history_finish(t->session, result, &error);
    g_assert_no_error(error);
    g_assert_true(cyllene_session_history_is_current(t->session, h, r->token));
    g_assert_cmpuint(cyllene_history_count(h), ==, count);
    for (guint i = 0; i < count; i++)
        g_assert_null(strstr(cyllene_history_row(h, i)->input, CANARY));
    return h;
}

int main(int argc, char **argv)
{
    g_assert_cmpint(argc, ==, 3);
    g_assert_true(g_str_has_prefix(argv[1], "cy-n7-") && g_uuid_string_is_valid(argv[1] + 6));
    g_autoptr(GPtrArray) specs = cyllene_discover();
    const CylleneSpec *spec = NULL;
    for (guint i = 0; i < specs->len; i++)
        if (g_str_equal(cyllene_spec_id(specs->pdata[i]), argv[1]))
            spec = specs->pdata[i];
    g_assert_nonnull(spec);
    Trial t = {0};
    cyllene_session_start_async(spec, NULL, CYLLENE_TRANSPORT_IPC, 12000, NULL, ready, &t);
    g_autoptr(GAsyncResult) start = wait_ready(&t);
    g_autoptr(GError) error = NULL;
    t.session = cyllene_session_start_finish(start, &error);
    g_assert_no_error(error);
    gboolean message = g_str_equal(argv[2], "message");
    g_assert_cmpint(cyllene_session_interrupt_mode(t.session), ==,
                    message ? CYLLENE_INTERRUPT_MESSAGE : CYLLENE_INTERRUPT_SIGNAL);
    t.expected_text = "':memory:'";
    execute(&t, "str(get_ipython().history_manager.hist_file)", FALSE, FALSE, CYLLENE_OK);
    execute(&t, "input('off')", FALSE, FALSE, CYLLENE_CELL_ERROR);
    t.expected_text = "(2, 0, 16)";
    execute(&t, "import getpass\nlen(input('plain')), len(input('empty')), len(getpass.getpass('masked'))",
            TRUE, FALSE, CYLLENE_OK);
    execute(&t, "getpass.getpass('wait')", TRUE, FALSE, CYLLENE_CELL_ERROR);
    g_assert_true(t.interrupted);
    t.expected_text = "2";
    execute(&t, "len(input('again'))", TRUE, FALSE, CYLLENE_OK);
    g_assert_cmpuint(t.opened, ==, 5);
    const char *marker = "n7_marker = 40";
    execute(&t, marker, FALSE, TRUE, CYLLENE_OK);
    execute(&t, "n7_marker + 2", FALSE, TRUE, CYLLENE_OK);
    execute(&t, marker, FALSE, TRUE, CYLLENE_OK);
    CylleneHistoryRequest r = CYLLENE_HISTORY_REQUEST_INIT;
    g_autoptr(CylleneHistory) tail = history(&t, &r, 3);
    g_assert_true(g_str_equal(cyllene_history_row(tail, 0)->input, marker));
    r.access = CYLLENE_HISTORY_RANGE;
    r.start = 1;
    r.stop = 3;
    r.output = TRUE;
    g_autoptr(CylleneHistory) range = history(&t, &r, 2);
    g_assert_true(JSON_NODE_HOLDS_NULL(cyllene_history_row(range, 0)->output));
    g_assert_true(g_str_equal(json_node_get_string(cyllene_history_row(range, 1)->output), "42"));
    r.access = CYLLENE_HISTORY_SEARCH;
    r.pattern = "n7_marker = *";
    r.raw = r.output = FALSE;
    r.unique = TRUE;
    g_autoptr(CylleneHistory) hits = history(&t, &r, 1);
    r.pattern = "n7_absent*";
    g_autoptr(CylleneHistory) empty = history(&t, &r, 0);
    const char *source = "_n7 = getpass.getpass('masked')";
    execute(&t, source, TRUE, TRUE, CYLLENE_OK);
    r = (CylleneHistoryRequest)CYLLENE_HISTORY_REQUEST_INIT;
    r.n = 1;
    g_autoptr(CylleneHistory) stored = history(&t, &r, 1);
    g_assert_true(g_str_equal(cyllene_history_row(stored, 0)->input, source));
    cyllene_session_shutdown_async(t.session, ready, &t);
    g_autoptr(GAsyncResult) stop = wait_ready(&t);
    g_assert_true(cyllene_session_shutdown_finish(t.session, stop, &error));
    g_assert_no_error(error);
    g_object_unref(t.session);
    g_print("N7 ipykernel/IPC (%s): stdin, interrupt/recovery and private history passed\n", argv[2]);
    return 0;
}
