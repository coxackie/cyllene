#include "cell.h"

#include <stdlib.h>

static const char *cli, *transport, *editor;
static const char *selected_transport(void)
{
    return transport ? transport : "tcp";
}

typedef Cell **Cells;

static void free_cells(Cells cells)
{
    for (guint i = 0; cells[i]; i++)
        cell_free(cells[i]);
    g_free(cells);
}
G_DEFINE_AUTO_CLEANUP_FREE_FUNC(Cells, free_cells, NULL)

static Cells run(const char *kernel, const char *const args[], const char *const expected[], Options options)
{
    guint n = 0;
    while (expected[n]) {
        if (!g_str_equal(expected[n], "ok"))
            options.status = 1;
        n++;
    }
    options.transport = transport;
    g_autoptr(GPtrArray) command = g_ptr_array_new();
    g_ptr_array_add(command, (char *)cli);
    g_ptr_array_add(command, "run");
    g_ptr_array_add(command, (char *)kernel);
    for (guint i = 0; args[i]; i++)
        g_ptr_array_add(command, (char *)args[i]);
    g_ptr_array_add(command, NULL);
    Client *client = start_client((const char *const *)command->pdata, options);
    Cells cells = g_new0(Cell *, n + 1);
    guint received = 0;
    char *line;
    while ((line = next_line(client))) {
        g_autoptr(JsonObject) event = parse_object(line);
        const char *session = field(event, "session"), *request = field(event, "request");
        guint i = 0;
        while (i < received && (!g_str_equal(cells[i]->session, session) ||
                                !g_str_equal(cells[i]->request, request)))
            i++;
        if (i == received) {
            check(received < n);
            cells[received++] = cell_new(event);
        }
        cell_add(cells[i], event);
    }
    finish_client(client);
    if (received != n)
        fail("%s: expected %u requests, got %u", kernel, n, received);
    for (guint i = 0; i < n; i++) {
        validate(cells[i], expected[i]);
        if (!g_strv_contains(args, "--restart"))
            check(g_str_equal(cells[i]->session, cells[0]->session));
    }
    return cells;
}

static void interrupted(Cell *cell, const char *exception)
{
    gint64 elapsed = cell->idle - cell->busy;
    if (elapsed < 0 || elapsed >= 6 * G_TIME_SPAN_SECOND)
        fail("Interrupt took %.2f s", elapsed / 1e6);
    if (exception) {
        JsonObject *error = one(cell, "error");
        /* IJulia may wrap InterruptException in LoadError. */
        if (!g_str_equal(field(error, "ename"), exception)) {
            g_autofree char *value = g_strdup(field(error, "evalue"));
            gsize n = strlen(value);
            while (n && value[n - 1] == ':')
                value[--n] = 0;
            check(g_str_equal(value, exception));
        }
    }
    check(!count(cell, "execute_result"));
}

static void kernel_info(const char *kernel, int grace)
{
    g_autofree char *text = capture(ARGS(cli, "info", kernel),
                                   (Options){ .transport = transport, .grace = grace });
    g_autoptr(JsonObject) info = parse_object(text);
    check(g_str_equal(field(info, "status"), "ok"));
    check(*field(info, "protocol_version") && *field(info, "implementation"));
    check(*field(object_field(info, "language_info"), "name"));
}

static void editor_checks(const char *kernel, int grace)
{
    if (!editor)
        return;
    g_free(capture(ARGS(editor, selected_transport(), kernel),
                   (Options){ .transport = transport, .timeout = 150, .grace = grace }));
    g_print("C API: %s editor checks passed\n", kernel);
}

static char *stdout_text(Cell *cell)
{
    check(cell->out->len == strlen(cell->out->str));
    return cell->out->str;
}

static int exited_pid(const char *text)
{
    guint64 pid;
    check(g_ascii_string_to_unsigned(text, 10, 1, G_MAXINT, &pid, NULL));
    g_autofree char *path = g_strdup_printf("/proc/%d", (int)pid);
    check(!g_file_test(path, G_FILE_TEST_EXISTS));
    return pid;
}

static void execution_count(Cell *cell, int expected)
{
    JsonNode *node = json_object_get_member(one(cell, "execute_result"), "execution_count");
    check(node && json_node_get_value_type(node) == G_TYPE_INT64 && json_node_get_int(node) == expected);
}

#define TRANSPORT "from ipykernel.kernelapp import IPKernelApp; print(IPKernelApp.instance().transport); "

static char *python_outputs(void)
{
    g_auto(Cells) c = run("python3", ARGS(
        TRANSPORT "1 + 1", "x = 41", "x + 1",
        "import sys; print('out'); print('α' + chr(0) + 'β'); print('err', file=sys.stderr)",
        "from IPython.display import display; "
        "display({'text/plain':'plain','text/html':'<b>rich</b>'}, raw=True)",
        "import os; print(sys.executable); os.getpid()",
        "--restart", TRANSPORT "'x' in globals()", "import os; os.getpid()"),
        ARGS("ok", "ok", "ok", "ok", "ok", "ok", "ok", "ok"), (Options){});
    g_autofree char *expected = g_strconcat(selected_transport(), "\n", NULL);
    check(g_str_equal(stdout_text(c[0]), expected) && g_str_equal(stdout_text(c[6]), expected));
    check(g_str_equal(plain(c[0]), "2") && g_str_equal(plain(c[2]), "42") &&
          g_str_equal(plain(c[6]), "False"));
    execution_count(c[2], 3);
    execution_count(c[6], 1);
    const char bytes[] = "out\nα\0β\n";
    check(c[3]->out->len == sizeof(bytes) - 1 && !memcmp(c[3]->out->str, bytes, sizeof(bytes) - 1));
    check(c[3]->err->len == 4 && g_str_equal(c[3]->err->str, "err\n"));
    JsonObject *rich = object_field(one(c[4], "display_data"), "data");
    check(json_object_get_size(rich) == 2 && g_str_equal(field(rich, "text/plain"), "plain") &&
          g_str_equal(field(rich, "text/html"), "<b>rich</b>"));
    for (guint i = 0; i < 8; i++)
        check(g_str_equal(c[i]->session, c[i < 6 ? 5 : 7]->session));
    check(!g_str_equal(c[5]->session, c[7]->session));
    check(exited_pid(plain(c[5])) != exited_pid(plain(c[7])));
    char *interpreter = g_strstrip(stdout_text(c[5]));
    check(*interpreter);
    return g_strdup(interpreter);
}

static void python_plain(void)
{
    g_autofree char *output = capture(ARGS(cli, "run", "python3", "--plain", "6 * 7",
        "import sys; print('out', end=''); print('err', file=sys.stderr)",
        "print('α' + chr(0) + 'β', r'\\u0000')",
        "from IPython.display import display; "
        "display({'text/plain':'plain', 'text/html':'<b>rich</b>'}, raw=True); "
        "display({'text/html':'<i>only</i>'}, raw=True)",
        "1 / 0", "plain = 7", "--code", "--plain", "--restart", "'plain' in globals()"),
        (Options){ .transport = transport, .status = 1,
                   .stderr_lines = ARGS("err", "ZeroDivisionError: division by zero") });
    check(g_str_equal(output, "42\noutα␀β \\u0000\nplain\n7\nFalse\n"));
    g_autofree char *recovered = capture(ARGS(cli, "run", "--plain", "python3", "--interrupt-after-ms",
        "400", "import time; time.sleep(60)", "6 * 7"), (Options){ .transport = transport,
        .status = 1, .timeout = 30, .stderr_lines = ARGS("KeyboardInterrupt") });
    check(g_str_equal(recovered, "42\n"));
}

static void python_recovery(const char *kernel, const char *data)
{
    g_auto(Cells) c = run(kernel, ARGS("1 / 0", "import os, time; print(os.getpid()); x = 41; x + 1",
        "--interrupt-after-ms", "400", "time.sleep(15); x = 0",
        "time.sleep(0.6); print(os.getpid()); x + 1"), ARGS("error", "ok", "error", "ok"),
        (Options){ .timeout = 30, .jupyter_path = data });
    JsonObject *failure = one(c[0], "error");
    check(g_str_equal(field(failure, "ename"), "ZeroDivisionError"));
    JsonNode *trace = json_object_get_member(failure, "traceback");
    check(trace && JSON_NODE_HOLDS_ARRAY(trace) && json_array_get_length(json_node_get_array(trace)));
    interrupted(c[2], "KeyboardInterrupt");
    check(g_str_equal(plain(c[1]), "42") && g_str_equal(plain(c[3]), "42"));
    check(g_string_equal(c[1]->out, c[3]->out));
    exited_pid(g_strstrip(stdout_text(c[1])));
}

static void python_sigint(void)
{
    Client *client = start_client(ARGS(cli, "run", "python3",
        "import os, time; print(os.getpid(), flush=True); time.sleep(60)", "1 + 1"),
        (Options){ .transport = transport, .status = 130, .timeout = 30 });
    g_autoptr(Cell) running = NULL;
    gboolean sent = FALSE;
    char *line;
    while ((line = next_line(client))) {
        g_autoptr(JsonObject) event = parse_object(line);
        if (!running)
            running = cell_new(event);
        /* A different session/request here would mean SIGINT ran the next cell. */
        cell_add(running, event);
        if (!sent && strchr(running->out->str, '\n')) {
            signal_client(client, SIGINT);
            sent = TRUE;
        }
    }
    finish_client(client);
    check(sent);
    exited_pid(g_strstrip(stdout_text(running)));
}

static void python_burst(void)
{
    g_auto(Cells) c = run("python3", ARGS(
        "for i in range(128): print(f'{i:03d}' + 'x' * 16380, flush=True)", "6 * 7"),
        ARGS("ok", "ok"), (Options){ .timeout = 30 });
    check(c[0]->out->len == 2 * 1024 * 1024);
    for (int i = 0; i < 128; i++) {
        char expected[16384];
        g_snprintf(expected, sizeof(expected), "%03d", i);
        memset(expected + 3, 'x', 16380);
        expected[16383] = '\n';
        check(!memcmp(c[0]->out->str + i * sizeof(expected), expected, sizeof(expected)));
    }
    check(!count(c[1], "stream") && g_str_equal(plain(c[1]), "42"));
}

static void python(const char *api)
{
    kernel_info("python3", 0);
    editor_checks("python3", 0);
    g_autofree char *interpreter = python_outputs();
    python_plain();
    python_recovery("python3", NULL);
    python_sigint();
    python_burst();
    blocked_shutdown(start_client(ARGS(cli, "run", "python3",
        "import time; print('x' * 1000000, flush=True); time.sleep(60)"),
        (Options){ .transport = transport, .status = 143, .timeout = 30 }));
    const char *data = temporary(NULL);
    const char *isolated = g_getenv("CYLLENE_TEST_PYTHON");
    if (isolated)
        check(g_str_equal(interpreter, isolated));
    python_spec(data, "python-message", "message", interpreter, isolated != NULL);
    python_recovery("python-message", data);
    remove_temporary(data);
    if (api) {
        g_free(capture(ARGS(api, selected_transport()), (Options){ .transport = transport }));
        g_print("C API: concurrency, timeout, crash, async interruption, recovery and cancellation passed\n");
    }
}

static char *kernel_for(const char *language)
{
    if (g_str_equal(language, "python"))
        return g_strdup("python3");
    g_autofree char *listing = capture(ARGS(cli, "list"), (Options){ .timeout = 10, .transport = transport });
    g_auto(GStrv) lines = g_strsplit(listing, "\n", -1);
    for (guint i = 0; lines[i]; i++) {
        if (!*lines[i] && !lines[i + 1])
            break;
        g_auto(GStrv) fields = g_strsplit(lines[i], "\t", -1);
        if (g_strv_length(fields) != 3 || !*fields[0])
            fail("Malformed kernel listing from %s", cli);
        if (!g_ascii_strcasecmp(fields[2], language))
            return g_strdup(fields[0]);
    }
    fail("No kernel listed for %s", language);
}

static gboolean digits(const char *text)
{
    return *text && strspn(text, "0123456789") == strlen(text);
}

static void wolfram(void)
{
    if (g_str_equal(selected_transport(), "ipc"))
        fail("The Lysithea suite requires TCP");
    g_autoptr(GDir) proc = g_dir_open("/proc", 0, NULL);
    check(proc != NULL);
    const char *name;
    while ((name = g_dir_read_name(proc))) {
        if (!digits(name))
            continue;
        g_autofree char *path = g_build_filename("/proc", name, "comm", NULL);
        g_autofree char *comm = NULL;
        if (g_file_get_contents(path, &comm, NULL, NULL) &&
            (g_str_equal(g_strstrip(comm), "WolframKernel") || g_str_equal(comm, "MathKernel")))
            fail("Another Wolfram kernel is active; skipping the licensed test");
    }
    /* The launcher can exit just before the Engine finishes closing its link. */
    editor_checks("lysithea", 2);
    kernel_info("lysithea", 2);
    g_auto(Cells) c = run("lysithea", ARGS("cylleneTest = 41; $ProcessID", "--interrupt-after-ms", "400",
        "Pause[15]; cylleneTest = 0;", "cylleneTest + 1", "--interrupt-after-ms", "400",
        "TimeConstrained[While[True, Null], 15]\ncylleneTest = 0;", "$ProcessID", "Print[123]", "1/0;",
        "cylleneTest + 1", "TeXForm[x^2]", "Image[{{0., 1.}, {1., 0.}}]", "--restart", "ValueQ[cylleneTest]"),
        ARGS("ok", "error", "ok", "error", "ok", "ok", "ok", "ok", "ok", "ok", "ok"),
        (Options){ .timeout = 150, .grace = 2 });
    for (guint i = 1; i < 10; i++)
        check(g_str_equal(c[i]->session, c[0]->session));
    interrupted(c[1], "KeyboardInterrupt");
    interrupted(c[3], "KeyboardInterrupt");
    check(digits(plain(c[0])) && g_str_equal(plain(c[0]), plain(c[4])));
    check(g_str_equal(plain(c[2]), "42") && g_str_equal(plain(c[7]), "42"));
    check(g_str_equal(g_strstrip(stdout_text(c[5])), "123"));
    check(strstr(c[6]->err->str, "Power::infy") && !count(c[6], "error"));
    check(strstr(field(object_field(one(c[8], "execute_result"), "data"), "text/latex"), "x"));
    check(g_str_has_prefix(field(object_field(one(c[9], "execute_result"), "data"), "image/png"), "iVBORw0KGgo"));
    check(!g_str_equal(c[10]->session, c[0]->session) && g_str_equal(plain(c[10]), "False"));
}

static char *last_word(Cell *cell, const char *kind)
{
    g_autofree char *text = g_strdup(field(object_field(one(cell, kind), "data"), "text/plain"));
    g_strchomp(text);
    char *p = text + strlen(text);
    while (p > text && !g_ascii_isspace(p[-1]))
        p--;
    return g_strdup(p);
}

static void smoke(const char *kernel, gboolean julia)
{
    kernel_info(kernel, 0);
    g_autofree char *output = capture(ARGS(cli, "run", kernel, "--plain", "6 * 7"),
                                     (Options){ .transport = transport });
    check(g_str_has_suffix(g_strstrip(output), "42"));
    /* IRkernel aborts without an IOPub error on interruption. */
    g_auto(Cells) c = run(kernel, ARGS("1 + 1", julia ? "println(\"hello\")" : "cat(\"hello\")",
        julia ? "error(\"deliberate\")" : "stop(\"deliberate\")",
        julia ? "x = 41; sleep(0.01); getpid()" : "x <- 41; Sys.getpid()", "--interrupt-after-ms", "600",
        julia ? "sleep(15); x = 0" : "Sys.sleep(15); x <- 0", "x + 1", julia ? "getpid()" : "Sys.getpid()"),
        ARGS("ok", "ok", "error", "ok", julia ? "error" : "abort", "ok", "ok"), (Options){});
    check(count(c[2], "error"));
    interrupted(c[4], julia ? "InterruptException" : NULL);
    const char *kind = julia ? "execute_result" : "display_data";
    g_autofree char *before = last_word(c[3], kind), *after = last_word(c[6], kind);
    check(digits(before) && g_str_equal(before, after));
    match_output(c[0], "2", TRUE);
    match_output(c[1], "hello", TRUE);
    match_output(c[5], "42", TRUE);
}

int main(int argc, char **argv)
{
    driver_init();
    g_autofree char *api = NULL, *comm = NULL, *editor_path = NULL, *choice = NULL;
    const GOptionEntry entries[] = {
        { "transport", 0, 0, G_OPTION_ARG_STRING, &choice, "Select transport", "tcp|ipc" },
        { "api", 0, 0, G_OPTION_ARG_FILENAME, &api, "Python C API test", "PATH" },
        { "comm", 0, 0, G_OPTION_ARG_FILENAME, &comm, "Run only the comm API test", "PATH" },
        { "editor", 0, 0, G_OPTION_ARG_FILENAME, &editor_path, "Python or Wolfram editor test", "PATH" },
        { 0 }
    };
    parse_options(&argc, &argv, "CLI python|julia|r|all|wolfram", entries);
    if (argc != 3 || (choice && !valid_transport(choice)) ||
        !g_strv_contains(ARGS("python", "julia", "r", "all", "wolfram"), argv[2])) {
        g_printerr("Usage: live CLI python|julia|r|all|wolfram [--transport tcp|ipc] [--api PATH] [--editor PATH] [--comm PATH]\n");
        return 2;
    }
    cli = argv[1];
    const char *suite = argv[2];
    transport = choice;
    editor = editor_path;
    if (g_str_equal(suite, "wolfram")) {
        if (comm) {
            g_printerr("No comm fixture for this suite\n");
            return 2;
        }
        wolfram();
    }
    const char *languages[] = { "python", "julia", "r" };
    for (guint i = 0; i < G_N_ELEMENTS(languages); i++) {
        const char *lang = languages[i];
        if (!g_str_equal(suite, "all") && !g_str_equal(suite, lang))
            continue;
        g_autofree char *kernel = kernel_for(lang);
        if (comm) {
            g_autofree char *output = capture(ARGS(comm, selected_transport(), kernel, lang),
                                              (Options){ .transport = transport, .timeout = 150 });
            g_print("%s", output);
        } else if (g_str_equal(lang, "python")) {
            python(api);
        } else {
            smoke(kernel, g_str_equal(lang, "julia"));
        }
    }
    if (!comm)
        g_print("%s: passed\n", suite);
    return 0;
}
