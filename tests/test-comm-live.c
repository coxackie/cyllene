/* Opt-in public API probe. Only the producer snippets depend on a language. */
#include <cyllene/cyllene.h>


static const struct { const char *language, *code; } producers[] = {
    { "python", "import comm\n"
      "c = comm.create_comm('m7.probe', data={'value': 2})\n"
      "c.on_msg(lambda msg: c.send({'square': msg['content']['data']['value'] ** 2}))" },
    { "julia", "c = IJulia.Comm(\"m7.probe\"; data=Dict(\"value\"=>2));\n"
      "c.on_msg = msg -> IJulia.CommManager.send_comm(c, Dict(\"square\"=>msg.content[\"data\"][\"value\"]^2));" },
    { "r", "c <- IRkernel::comm_manager()$new_comm('m7.probe')\n"
      "c$open(list(value=2))\nc$on_msg(function(msg) c$send(list(square=msg$value^2)))" },
};

typedef struct {
    GAsyncResult *ready;
    char *id, *request;
    gboolean busy, idle, square, answer, failed;
    gint64 count;
} Probe;

static void done(GObject *source, GAsyncResult *result, gpointer data)
{
    (void)source;
    Probe *p = data;
    p->ready = g_object_ref(result);
}

static GAsyncResult *wait(Probe *p)
{
    while (!p->ready)
        g_main_context_iteration(NULL, TRUE);
    return g_steal_pointer(&p->ready);
}

static void failure(CylleneSession *session, const char *id, const GError *error, gpointer data)
{
    (void)session;
    Probe *p = data;
    p->failed = TRUE;
    g_printerr("%s: %s\n", id ? id : "IOPub", error->message);
}

static void exited(CylleneSession *session, const GError *error, gpointer data)
{
    failure(session, NULL, error, data);
}

static gboolean observe(const CylleneCommEvent *e, gpointer data)
{
    Probe *p = data;
    g_autoptr(JsonParser) parser = json_parser_new();
    g_assert_true(json_parser_load_from_data(parser, e->content_json, -1, NULL));
    JsonObject *obj = json_node_get_object(json_parser_get_root(parser));
    if (g_str_equal(e->type, "comm_open") &&
        !g_strcmp0(json_object_get_string_member(obj, "target_name"), "m7.probe")) {
        g_print("open parent=%s; ", e->request ? e->request : "absent");
        p->id = g_strdup(json_object_get_string_member(obj, "comm_id"));
    } else if (g_str_equal(e->type, "comm_msg") && p->id &&
               !g_strcmp0(json_object_get_string_member(obj, "comm_id"), p->id)) {
        JsonObject *payload = json_object_get_object_member(obj, "data");
        p->square = json_object_get_double_member(payload, "square") == 49;
        g_print("square=%.0f parent=%s; ", json_object_get_double_member(payload, "square"),
                e->request ? e->request : "absent");
    } else if (g_str_equal(e->type, "status") && p->request && !g_strcmp0(p->request, e->request)) {
        const char *state = json_object_get_string_member(obj, "execution_state");
        p->busy |= !g_strcmp0(state, "busy");
        p->idle |= !g_strcmp0(state, "idle");
    } else if (g_str_equal(e->type, "error")) {
        g_printerr("kernel error: %s\n", e->content_json);
        p->failed = TRUE;
    }
    return g_str_has_prefix(e->type, "comm_");
}

static gboolean output(const CylleneEvent *e, gpointer data, GError **error)
{
    (void)error;
    Probe *p = data;
    if (g_str_equal(e->type, "execute_reply"))
        p->count = json_object_get_int_member_with_default(e->content, "execution_count", -1);
    if (g_str_equal(e->type, "execute_result") || g_str_equal(e->type, "display_data")) {
        JsonObject *bundle = json_object_get_object_member(e->content, "data");
        const char *text = json_object_get_string_member_with_default(bundle, "text/plain", "");
        p->answer |= g_str_has_suffix(text, "42");
    }
    return TRUE;
}

static gboolean execute(CylleneSession *session, Probe *p, const char *code, GError **error)
{
    CylleneExecution options = { .timeout_ms = 30000, .on_event = output, .user_data = p };
    cyllene_session_execute_async(session, code, &options, NULL, done, p);
    g_autoptr(GAsyncResult) result = wait(p);
    return cyllene_session_execute_finish(session, result, error) == CYLLENE_OK && !p->failed;
}

static gboolean send_comm(CylleneSession *session, Probe *p, const char *type, GError **error)
{
    g_autoptr(JsonObject) obj = json_object_new();
    JsonObject *payload = json_object_new();
    json_object_set_string_member(obj, "comm_id", p->id);
    json_object_set_object_member(obj, "data", payload);
    if (g_str_equal(type, "comm_msg"))
        json_object_set_int_member(payload, "value", 7);
    g_autoptr(JsonNode) node = json_node_new(JSON_NODE_OBJECT);
    json_node_set_object(node, obj);
    g_autofree char *content = json_to_string(node, FALSE);
    g_free(p->request);
    p->busy = p->idle = FALSE;
    p->request = cyllene_session_send_comm_async(session, type, content, NULL, NULL, 0, 15000, done, p);
    g_autoptr(GAsyncResult) result = wait(p);
    if (!cyllene_session_send_comm_finish(session, result, error))
        return FALSE;
    while (!p->idle && !p->failed)
        g_main_context_iteration(NULL, TRUE);
    return p->busy && !p->failed && cyllene_session_comm_state(session) == CYLLENE_COMM_READY;
}

int main(int argc, char **argv)
{
    g_assert_cmpint(argc, ==, 4);
    const char *code = NULL;
    for (guint i = 0; i < G_N_ELEMENTS(producers); i++)
        if (!g_strcmp0(argv[3], producers[i].language))
            code = producers[i].code;
    g_assert_nonnull(code);
    g_autoptr(GPtrArray) specs = cyllene_discover();
    CylleneSpec *spec = NULL;
    for (guint i = 0; i < specs->len; i++)
        if (!g_strcmp0(argv[2], cyllene_spec_id(specs->pdata[i])))
            spec = specs->pdata[i];
    g_assert_nonnull(spec);
    CylleneTransport transport = g_str_equal(argv[1], "ipc") ? CYLLENE_TRANSPORT_IPC : CYLLENE_TRANSPORT_TCP;
    Probe p = {0};
    cyllene_session_start_async(spec, NULL, transport, 45000, NULL, done, &p);
    g_autoptr(GAsyncResult) started = wait(&p);
    g_autoptr(GError) error = NULL;
    g_autoptr(CylleneSession) session = cyllene_session_start_finish(started, &error);
    g_assert_no_error(error);
    g_signal_connect(session, "comm-error", G_CALLBACK(failure), &p);
    g_signal_connect(session, "kernel-exited", G_CALLBACK(exited), &p);
    cyllene_session_set_comm_handler(session, observe, &p, NULL);
    g_print("%s: ", argv[2]);
    gboolean ok = execute(session, &p, code, &error) && p.id;
    gint64 count = p.count;
    ok = ok && send_comm(session, &p, "comm_msg", &error) && p.square &&
         send_comm(session, &p, "comm_close", &error) && execute(session, &p, "6*7", &error) &&
         p.answer && p.count == count + 1;
    if (!ok)
        g_printerr("probe failed: %s (open=%d square=%d busy=%d idle=%d answer=%d counts=%ld/%ld)\n",
                   error ? error->message : "unexpected traffic", !!p.id, p.square, p.busy, p.idle,
                   p.answer, (long)count, (long)p.count);
    g_clear_error(&error);
    cyllene_session_shutdown_async(session, done, &p);
    g_autoptr(GAsyncResult) stopped = wait(&p);
    g_assert_true(cyllene_session_shutdown_finish(session, stopped, &error));
    g_assert_no_error(error);
    g_free(p.id);
    g_free(p.request);
    if (ok)
        g_print("close, 42 and count passed\n");
    return !ok;
}
