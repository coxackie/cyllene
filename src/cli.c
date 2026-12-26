#include <cyllene/cyllene.h>

#include <gio/gunixoutputstream.h>
#include <glib-unix.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static const char usage[] =
    "Usage: cyllene --help | --version\n"
    "       cyllene list\n"
    "       cyllene info KERNEL [--tcp | --ipc] [--plain]\n"
    "       cyllene run KERNEL [--tcp | --ipc] [--plain] [--interrupt-after-ms N] CODE ...\n\n"
    "info starts a kernel without running cells. Output is JSON or a --plain summary.\n"
    "Use loopback TCP (default) or local IPC sockets for the entire run.\n"
    "Each CODE is one request. Use --code CODE for a literal option.\n"
    "--restart starts a fresh kernel. --interrupt-after-ms N applies to the next request.\n"
    "run outputs JSON Lines by default. Use --plain for text results and streams.\n"
    "Ctrl+C shuts down the owned kernel and exits.";

typedef struct {
    const char *code;
    gint64 delay_ms;
    gboolean restart;
} Cell;

typedef struct {
    const char *id;
    CylleneTransport transport;
    gboolean plain;
    gboolean info;
} RunOptions;

typedef struct {
    const CylleneSpec *spec;
    GArray *cells;
    RunOptions options;
    GMainLoop *loop;
    GCancellable *cancel;
    int status;
} Run;

typedef struct {
    GOutputStream *out;
    GOutputStream *err;
    GCancellable *cancel;
    GCancellable *interrupt;
    gint64 delay_ms;
    GSource *timer;
    gboolean reported_error;
} Sink;

static GArray *parse_cells(char **args)
{
    g_autoptr(GArray) cells = g_array_new(FALSE, FALSE, sizeof(Cell));
    gboolean restart = FALSE;
    for (guint i = 0; args[i]; i++) {
        Cell cell = { .delay_ms = -1, .restart = restart };
        if (g_str_equal(args[i], "--restart")) {
            if (!cells->len || restart)
                return NULL;
            restart = TRUE;
            continue;
        }
        if (g_str_equal(args[i], "--interrupt-after-ms")) {
            guint64 ms;
            if (!args[++i] || !g_ascii_string_to_unsigned(args[i], 10, 0, G_MAXUINT, &ms, NULL) ||
                !args[++i])
                return NULL;
            cell.delay_ms = ms;
        } else if (g_str_equal(args[i], "--code")) {
            if (!args[++i])
                return NULL;
        } else if (g_str_has_prefix(args[i], "--")) {
            return NULL;
        }
        cell.code = args[i];
        g_array_append_val(cells, cell);
        restart = FALSE;
    }
    return cells->len && !restart ? g_steal_pointer(&cells) : NULL;
}

static gboolean parse_run(char **args, RunOptions *options, GArray **cells)
{
    gboolean transport_set = FALSE;
    for (; *args; args++) {
        if (g_str_equal(*args, "--plain")) {
            if (options->plain)
                return FALSE;
            options->plain = TRUE;
        } else if (g_str_equal(*args, "--tcp") || g_str_equal(*args, "--ipc")) {
            if (transport_set)
                return FALSE;
            transport_set = TRUE;
            options->transport = g_str_equal(*args, "--ipc")
                ? CYLLENE_TRANSPORT_IPC : CYLLENE_TRANSPORT_TCP;
        } else if (!options->id && !g_str_has_prefix(*args, "--")) {
            options->id = *args;
        } else {
            break;
        }
    }
    if (!options->id)
        return FALSE;
    if (options->info)
        return *args == NULL;
    *cells = parse_cells(args);
    return *cells != NULL;
}

static gboolean interrupt_cell(gpointer data)
{
    g_cancellable_cancel(data);
    return G_SOURCE_REMOVE;
}

static gboolean write_text(const Sink *sink, GOutputStream *stream, const char *text,
                           gboolean add_newline, GError **error)
{
    /* A large blocking write can hang after the fd becomes writable. Keep
     * pipe writes atomic so GIO can poll cancellation between chunks. */
    gsize length = strlen(text);
    for (gsize pos = 0; pos < length; pos += PIPE_BUF) {
        gsize size = MIN(length - pos, PIPE_BUF);
        if (!g_output_stream_write_all(stream, text + pos, size, NULL, sink->cancel, error))
            return FALSE;
    }
    if (add_newline && (!length || text[length - 1] != '\n'))
        return g_output_stream_write_all(stream, "\n", 1, NULL, sink->cancel, error);
    return TRUE;
}

static void print_info(const CylleneKernelInfo *info, const Sink *sink, GError **error)
{
    if (!sink->err) {
        write_text(sink, sink->out, info->content_json, TRUE, error);
        return;
    }
    const char *missing = "not reported";
    g_autoptr(GString) text = g_string_new(NULL);
    g_string_append_printf(text, "Protocol: %s\nImplementation: %s",
                           info->protocol_version ? info->protocol_version : missing,
                           info->implementation ? info->implementation : missing);
    if (info->implementation_version)
        g_string_append_printf(text, " %s", info->implementation_version);
    g_string_append_printf(text, "\nLanguage: %s", info->language_name ? info->language_name : missing);
    if (info->language_version)
        g_string_append_printf(text, " %s", info->language_version);
    g_string_append_printf(text, "\nMIME type: %s\nFile extension: %s\nFeatures: ",
                           info->mimetype ? info->mimetype : missing,
                           info->file_extension ? info->file_extension : missing);
    const char *const *features = info->supported_features;
    if (!features || !*features)
        g_string_append(text, features ? "none advertised" : missing);
    else
        for (guint i = 0; features[i]; i++) {
            if (i)
                g_string_append(text, ", ");
            g_string_append(text, features[i]);
        }
    write_text(sink, sink->out, text->str, TRUE, error);
}

/* JSON-GLib strings end at a decoded NUL. For terminal display only,
 * substitute U+2400 in the original frame, skipping escaped backslashes. */
static JsonNode *visible_nuls(const char *json)
{
    if (!strstr(json, "\\u0000"))
        return NULL;
    g_autofree char *copy = g_strdup(json);
    for (char *p = strchr(copy, '\\'); p; p = strchr(p + 2, '\\')) {
        if (g_str_has_prefix(p, "\\u0000"))
            memcpy(p + 2, "2400", 4);
    }
    return json_from_string(copy, NULL);
}

static gboolean print_plain(const CylleneEvent *event, Sink *sink, GError **error)
{
    g_autoptr(JsonNode) visible = visible_nuls(event->content_json);
    JsonObject *content = visible ? json_node_get_object(visible) : event->content;
    if (g_str_equal(event->type, "stream")) {
        const char *name = json_object_get_string_member_with_default(content, "name", "stdout");
        const char *text = json_object_get_string_member_with_default(content, "text", "");
        GOutputStream *stream = g_str_equal(name, "stderr") ? sink->err : sink->out;
        return write_text(sink, stream, text, FALSE, error);
    }
    if (g_str_equal(event->type, "execute_result") || g_str_equal(event->type, "display_data") ||
        g_str_equal(event->type, "update_display_data")) {
        JsonNode *data = json_object_get_member(content, "data");
        if (!data || !JSON_NODE_HOLDS_OBJECT(data))
            return TRUE;
        const char *text = json_object_get_string_member_with_default(json_node_get_object(data),
                                                                      "text/plain", NULL);
        return !text || write_text(sink, sink->out, text, TRUE, error);
    }
    /* Both IOPub error and shell execute_reply can report the same failure. */
    gboolean failed_reply = g_str_equal(event->type, "execute_reply") &&
        g_strcmp0(json_object_get_string_member_with_default(content, "status", NULL), "ok") != 0;
    if (!sink->reported_error && (g_str_equal(event->type, "error") || failed_reply)) {
        const char *name = json_object_get_string_member_with_default(content, "ename", "Execution failed");
        const char *value = json_object_get_string_member_with_default(content, "evalue", "");
        g_autofree char *message = g_strconcat(name, *value ? ": " : "", value, NULL);
        sink->reported_error = TRUE;
        return write_text(sink, sink->err, message, TRUE, error);
    }
    return TRUE;
}

static gboolean print_event(const CylleneEvent *event, gpointer data, GError **error)
{
    Sink *sink = data;
    if (sink->interrupt && !sink->timer && g_str_equal(event->type, "status") &&
        g_strcmp0(json_object_get_string_member_with_default(event->content, "execution_state", NULL),
                  "busy") == 0) {
        sink->timer = g_timeout_source_new(sink->delay_ms);
        g_source_set_callback(sink->timer, interrupt_cell, g_object_ref(sink->interrupt), g_object_unref);
        g_source_attach(sink->timer, NULL);
    }

    if (sink->err)
        return print_plain(event, sink, error);

    g_autoptr(JsonNode) root = json_node_new(JSON_NODE_OBJECT);
    JsonObject *obj = json_object_new();
    json_node_take_object(root, obj);
    json_object_set_string_member(obj, "session", event->session);
    json_object_set_string_member(obj, "request", event->request);
    json_object_set_string_member(obj, "type", event->type);
    g_autofree char *json = json_to_string(root, FALSE);
    /* Append the validated frame without decoding and re-encoding MIME data.
     * Unescaped line breaks in valid JSON can only be whitespace. */
    g_autoptr(GString) line = g_string_new_len(json, strlen(json) - 1);
    g_string_append(line, ",\"content\":");
    g_string_append(line, event->content_json);
    g_strdelimit(line->str, "\r\n", ' ');
    g_string_append(line, "}\n");
    return write_text(sink, sink->out, line->str, FALSE, error);
}

static CylleneResult run_cell(CylleneKernel *kernel, const Cell *cell, Sink sink, GError **error)
{
    g_autoptr(GCancellable) interrupt = cell->delay_ms >= 0 ? g_cancellable_new() : NULL;
    sink.interrupt = interrupt;
    sink.delay_ms = cell->delay_ms;
    CylleneExecution options = { .timeout_ms = 120000, .interrupt = interrupt,
                                 .on_event = print_event, .user_data = &sink };
    CylleneResult result = cyllene_kernel_execute(kernel, cell->code, &options, sink.cancel, error);
    if (sink.timer) {
        g_source_destroy(sink.timer);
        g_source_unref(sink.timer);
    }
    return result;
}

static CylleneKernel *start_kernel(Run *run, GError **error)
{
    return cyllene_kernel_start_with_transport(run->spec, NULL, run->options.transport,
                                               0, run->cancel, error);
}

static void run_worker(GTask *task, gpointer source, gpointer data, GCancellable *cancel)
{
    (void)source;
    Run *run = data;
    g_autoptr(GOutputStream) out = g_unix_output_stream_new(STDOUT_FILENO, FALSE);
    g_autoptr(GOutputStream) err = run->options.plain ? g_unix_output_stream_new(STDERR_FILENO, FALSE) : NULL;
    const Sink sink = { .out = out, .err = err, .cancel = cancel };
    g_autoptr(GError) error = NULL;
    g_autoptr(CylleneKernel) kernel = start_kernel(run, &error);
    int status = 0;
    for (guint i = 0; kernel && run->cells && i < run->cells->len; i++) {
        const Cell *cell = &g_array_index(run->cells, Cell, i);
        if (cell->restart) {
            if (!cyllene_kernel_shutdown(kernel, &error))
                break;
            g_clear_pointer(&kernel, cyllene_kernel_free);
            kernel = start_kernel(run, &error);
            if (!kernel)
                break;
        }
        CylleneResult result = run_cell(kernel, cell, sink, &error);
        if (result == CYLLENE_FAILED)
            break;
        if (result == CYLLENE_CELL_ERROR)
            status = 1;
    }
    g_autoptr(GError) cleanup = NULL;
    if (kernel && !cyllene_kernel_shutdown(kernel, &cleanup)) {
        if (error)
            g_printerr("Kernel cleanup: %s\n", cleanup->message);
        else
            error = g_steal_pointer(&cleanup);
    }
    if (!error && run->options.info)
        print_info(cyllene_kernel_info(kernel), &sink, &error);
    if (error)
        g_task_return_error(task, g_steal_pointer(&error));
    else
        g_task_return_int(task, status);
}

static void finished(GObject *source, GAsyncResult *result, gpointer data)
{
    (void)source;
    Run *run = data;
    g_autoptr(GError) error = NULL;
    int status = g_task_propagate_int(G_TASK(result), &error);
    if (error && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
        g_printerr("cyllene: %s\n", error->message);
        run->status = 1;
    } else if (!run->status) {
        run->status = status;
    }
    g_main_loop_quit(run->loop);
}

typedef struct {
    Run *run;
    int signum;
} Stop;

static gboolean stop_run(gpointer data)
{
    Stop *stop = data;
    stop->run->status = 128 + stop->signum;
    g_cancellable_cancel(stop->run->cancel);
    return G_SOURCE_CONTINUE;
}

static int run_cells(const CylleneSpec *spec, GArray *cells, RunOptions options)
{
    g_autoptr(GMainLoop) loop = g_main_loop_new(NULL, FALSE);
    g_autoptr(GCancellable) cancel = g_cancellable_new();
    Run run = { .spec = spec, .cells = cells, .options = options, .loop = loop, .cancel = cancel };
    Stop interrupt = { &run, SIGINT }, terminate = { &run, SIGTERM };
    guint sigint = g_unix_signal_add(SIGINT, stop_run, &interrupt);
    guint sigterm = g_unix_signal_add(SIGTERM, stop_run, &terminate);
    g_autoptr(GTask) task = g_task_new(NULL, cancel, finished, &run);
    g_task_set_check_cancellable(task, FALSE);
    g_task_set_task_data(task, &run, NULL);
    g_task_run_in_thread(task, run_worker);
    g_main_loop_run(loop);
    g_source_remove(sigint);
    g_source_remove(sigterm);

    return run.status;
}

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);
    if (argc == 1 || (argc == 2 && (g_str_equal(argv[1], "--help") || g_str_equal(argv[1], "-h")))) {
        puts(usage);
        return 0;
    }
    if (argc == 2 && g_str_equal(argv[1], "--version")) {
        puts("cyllene " CYLLENE_VERSION);
        return 0;
    }
    gboolean list = argc == 2 && g_str_equal(argv[1], "list");
    g_autoptr(GArray) cells = NULL;
    RunOptions options = { .transport = CYLLENE_TRANSPORT_TCP, .info = g_str_equal(argv[1], "info") };
    if (!list && ((!options.info && !g_str_equal(argv[1], "run")) ||
                  !parse_run(argv + 2, &options, &cells))) {
        g_printerr("%s\n", usage);
        return 1;
    }
    g_autoptr(GPtrArray) specs = cyllene_discover();
    for (guint i = 0; i < specs->len; i++) {
        const CylleneSpec *spec = specs->pdata[i];
        if (list)
            g_print("%s\t%s\t%s\n", cyllene_spec_id(spec), cyllene_spec_display_name(spec),
                    cyllene_spec_language(spec));
        else if (g_str_equal(cyllene_spec_id(spec), options.id))
            return run_cells(spec, cells, options);
    }
    if (list)
        return 0;
    g_printerr("cyllene: kernel '%s' not found; try 'cyllene list'\n", options.id);
    return 1;
}
