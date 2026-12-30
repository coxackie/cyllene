/* Run via the live driver. All queries and executions share one owned kernel. */
#include <cyllene/cyllene.h>
#include <string.h>

typedef struct {
    CylleneKernel *kernel;
    GError **error;
    char *session;
    guint count;
    guint64 token;
} Live;

typedef struct {
    Live *live;
    const char *expected;
    guint states, inputs, replies, results;
} Cell;

static gboolean observe(const CylleneEvent *event, gpointer data, GError **error)
{
    Cell *cell = data;
    Live *live = cell->live;
    JsonObject *content = event->content;
    if (!live->session)
        live->session = g_strdup(event->session);
    gboolean ok = g_str_equal(live->session, event->session);
    if (g_str_equal(event->type, "status")) {
        const char *state = json_object_get_string_member(content, "execution_state");
        ok &= g_strcmp0(state, cell->states++ ? "idle" : "busy") == 0;
    } else if (g_str_equal(event->type, "execute_input")) {
        cell->inputs++;
        ok &= json_object_get_int_member(content, "execution_count") == live->count;
    } else if (g_str_equal(event->type, "execute_reply")) {
        cell->replies++;
        ok &= json_object_get_int_member(content, "execution_count") == live->count;
    } else if (g_str_equal(event->type, "execute_result")) {
        cell->results++;
        JsonObject *bundle = json_object_get_object_member(content, "data");
        ok &= json_object_get_int_member(content, "execution_count") == live->count;
        ok &= g_strcmp0(json_object_get_string_member(bundle, "text/plain"), cell->expected) == 0;
    } else {
        ok = FALSE;
    }
    if (!ok)
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "Unexpected %s: %s", event->type, event->content_json);
    return ok;
}

static gboolean run(Live *live, const char *code, const char *expected)
{
    Cell cell = { .live = live, .expected = expected };
    CylleneExecution options = { .timeout_ms = 60000, .on_event = observe, .user_data = &cell };
    live->count++;
    return cyllene_kernel_execute(live->kernel, code, &options, NULL, live->error) == CYLLENE_OK &&
           cell.states == 2 && cell.inputs == 1 && cell.replies == 1 && cell.results == (expected != NULL);
}

static CylleneEditorRequest snapshot(Live *live, const char *code, glong cursor)
{
    if (cursor < 0)
        cursor = g_utf8_strlen(code, -1);
    return (CylleneEditorRequest){ .code = code, .cell_id = "editor", .revision = live->count,
        .token = ++live->token, .cursor_pos = cursor, .anchor = cursor, .timeout_ms = 20000 };
}

static gboolean same_request(Live *live, const CylleneEditorRequest *request, const CylleneEditorReply *reply)
{
    const CylleneEditorRequest *s = &reply->snapshot;
    return g_strcmp0(reply->session, live->session) == 0 && reply->request &&
           g_strcmp0(s->code, request->code) == 0 && g_strcmp0(s->cell_id, request->cell_id) == 0 &&
           s->revision == request->revision && s->token == request->token &&
           s->cursor_pos == request->cursor_pos && s->anchor == request->anchor;
}

static gboolean complete(Live *live, const char *code, glong cursor, gsize start, gsize end,
                         const char *match, const char *expected)
{
    CylleneEditorRequest request = snapshot(live, code, cursor);
    g_autoptr(CylleneCompletion) c = cyllene_kernel_complete(live->kernel, &request, NULL, live->error);
    if (!c || !same_request(live, &request, &c->reply) || !c->matches || !c->metadata)
        return FALSE;
    if (!match)
        return !c->matches[0];
    if (!g_strv_contains(c->matches, match) || c->cursor_start != start || c->cursor_end != end ||
        start > end || end > (gsize)g_utf8_strlen(code, -1))
        return FALSE;

    const char *from = g_utf8_offset_to_pointer(code, c->cursor_start);
    const char *to = g_utf8_offset_to_pointer(code, c->cursor_end);
    g_autofree char *prefix = g_strndup(code, from - code);
    g_autofree char *edited = g_strconcat(prefix, match, to, NULL);
    return g_str_equal(edited, expected);
}

static gboolean word(Live *live, const char *code, const char *match)
{
    return complete(live, code, -1, 0, g_utf8_strlen(code, -1), match, match);
}

static gboolean inspect(Live *live, const char *code, guint detail, const char *needle)
{
    CylleneEditorRequest request = snapshot(live, code, -1);
    g_autoptr(CylleneInspection) i = cyllene_kernel_inspect(live->kernel, &request, detail, NULL, live->error);
    if (!i || !same_request(live, &request, &i->reply) || !i->data || !i->metadata)
        return FALSE;
    if (!needle)
        return !i->found && !json_object_get_size(i->data) && !json_object_get_size(i->metadata);
    const char *text = json_object_get_string_member_with_default(i->data, "text/plain", NULL);
    return i->found && text && strstr(text, needle);
}

static gboolean completeness(Live *live, const char *code, CylleneCompletenessStatus status, const char *indent)
{
    CylleneEditorRequest request = snapshot(live, code, -1);
    g_autoptr(CylleneCompleteness) c = cyllene_kernel_is_complete(live->kernel, &request, NULL, live->error);
    return c && same_request(live, &request, &c->reply) && c->status == status && g_strcmp0(c->indent, indent) == 0;
}

/* Return instead of aborting so even a failed check releases the kernel. */
#define CHECK(test) do { if (!(test)) { g_printerr("%s:%d: %s failed\n", __FILE__, __LINE__, #test); return FALSE; } } while (0)

static gboolean python(Live *live)
{
    CHECK(run(live, "hits = 0\ndef editor_fn(arg):\n    \"\"\"Live editor docstring.\"\"\"\n"
                    "    global hits\n    hits += 1\n    return arg\n42", "42"));
    CHECK(complete(live, "# 😀 π\neditor_f", -1, 6, 14, "editor_fn", "# 😀 π\neditor_fn"));
    CHECK(inspect(live, "editor_fn", 0, "Live editor docstring."));
    CHECK(inspect(live, "editor_fn", 1, "editor_fn"));
    CHECK(inspect(live, "no_such_cyllene_editor_symbol", 0, NULL));
    CHECK(completeness(live, "1 + 1", CYLLENE_COMPLETE, NULL));
    CHECK(completeness(live, "1 + ]", CYLLENE_INVALID, NULL));
    CHECK(completeness(live, "if True:", CYLLENE_INCOMPLETE, "    "));
    CHECK(completeness(live, "editor_fn(1)", CYLLENE_COMPLETE, NULL));
    CHECK(run(live, "(hits, _)", "(0, 42)"));
    return TRUE;
}

static gboolean wolfram(Live *live)
{
    CHECK(run(live, "editorPath = $ContextPath; editorFn[arg_] := arg^2;", NULL));
    CHECK(word(live, "Integra", "Integrate"));
    CHECK(complete(live, "(* 😀 *)\nπ + Integra", -1, 12, 19, "Integrate", "(* 😀 *)\nπ + Integrate"));
    const char *middle = "2 + Integrate[x, x]";
    CHECK(complete(live, middle, 10, 4, 13, "Integrate", middle));
    CHECK(word(live, "System`Integra", "System`Integrate"));
    CHECK(word(live, "$Vers", "$Version"));
    CHECK(word(live, "editorF", "editorFn"));
    CHECK(word(live, "Global`editorF", "Global`editorFn"));
    CHECK(complete(live, "1 + \\[Alp", -1, 4, 9, "α", "1 + α"));
    CHECK(complete(live, "1 + \\[Alpha]", 9, 4, 12, "α", "1 + α"));
    CHECK(complete(live, "1 + ⋮alpha⋮", -1, 4, 11, "α", "1 + α"));
    CHECK(word(live, "\"Integra", NULL));
    CHECK(word(live, "(* nested (* x *) Integra", NULL));
    CHECK(word(live, "lysitheaNoSuchSymbol", NULL));

    CHECK(inspect(live, "Plot[", 0, "Plot[f, {x, xmin, xmax}]"));
    CHECK(inspect(live, "Plot[Sin[", 0, "Sin["));
    CHECK(inspect(live, "Plot[Sin[x], ", 0, "Plot[f, {x, xmin, xmax}]"));
    CHECK(inspect(live, "Plot", 1, "Context: System`"));
    CHECK(inspect(live, "editorFn", 0, "editorFn[arg_]"));
    CHECK(inspect(live, "lysitheaNoSuchSymbol", 0, NULL));
    CHECK(run(live, "{editorPath === $ContextPath, Names[\"lysitheaNoSuchSymbol\"]}", "{True, {}}"));

    CHECK(run(live, "hits = 0; delayed := (hits++; 99); 42", "42"));
    CHECK(inspect(live, "delayed", 0, "delayed"));
    CHECK(inspect(live, "hits++; lysitheaNoSuchSymbol", 0, NULL));
    CHECK(word(live, "delay", "delayed"));
    CHECK(completeness(live, "1 + 1", CYLLENE_COMPLETE, NULL));
    CHECK(completeness(live, "1 + ]", CYLLENE_INVALID, NULL));
    CHECK(completeness(live, "Plot[", CYLLENE_INCOMPLETE, "  "));
    CHECK(completeness(live, "Plot[\"[\", (* [ *)", CYLLENE_INCOMPLETE, "  "));
    CHECK(completeness(live, "Module[{},\n  Plot[Sin[x],", CYLLENE_INCOMPLETE, "    "));
    CHECK(run(live, "{hits, %}", "{0, 42}"));
    return TRUE;
}

int main(int argc, char **argv)
{
    if (argc != 3 || (!g_str_equal(argv[1], "tcp") && !g_str_equal(argv[1], "ipc")) ||
        (!g_str_equal(argv[2], "python3") && !g_str_equal(argv[2], "lysithea")))
        return 2;
    gboolean is_python = g_str_equal(argv[2], "python3");
    CylleneTransport transport = g_str_equal(argv[1], "ipc") ? CYLLENE_TRANSPORT_IPC : CYLLENE_TRANSPORT_TCP;
    if (!is_python && transport == CYLLENE_TRANSPORT_IPC)
        return 2;
    g_autoptr(GPtrArray) specs = cyllene_discover();
    const CylleneSpec *spec = NULL;
    for (guint i = 0; i < specs->len; i++)
        if (g_str_equal(cyllene_spec_id(specs->pdata[i]), argv[2]))
            spec = specs->pdata[i];
    if (!spec) {
        g_printerr("Missing kernelspec: %s\n", argv[2]);
        return 1;
    }
    g_autoptr(GError) error = NULL;
    g_autoptr(CylleneKernel) kernel = cyllene_kernel_start_with_transport(
        spec, g_get_tmp_dir(), transport, 60000, NULL, &error);
    Live live = { .kernel = kernel, .error = &error };
    gboolean ok = kernel && (is_python ? python(&live) : wolfram(&live));
    g_free(live.session);
    if (error) {
        g_printerr("%s: %s\n", argv[2], error->message);
        g_clear_error(&error);
    }
    if (kernel && !cyllene_kernel_shutdown(kernel, &error)) {
        g_printerr("Shutdown: %s\n", error->message);
        return 1;
    }
    return ok ? 0 : 1;
}
