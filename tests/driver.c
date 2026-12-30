#include "driver.h"

#include <errno.h>
#include <ftw.h>
#include <glib/gstdio.h>
#include <locale.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/pidfd.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

struct Client {
    Options options;
    const char *binary, *tmp;
    gint64 deadline;
    int out, err;
    char buffer[16384];
    gsize pos, end;
    GString *line;
};

static GSList *directories;
static GPid child;
static volatile sig_atomic_t interrupted;

void fail(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    g_autofree char *message = g_strdup_vprintf(format, args);
    va_end(args);
    g_printerr("%s\n", message);
    exit(EXIT_FAILURE);
}

static int remove_entry(const char *path, const struct stat *st, int type, struct FTW *info)
{
    (void)st;
    (void)type;
    (void)info;
    return remove(path);
}

static gint64 after(int seconds)
{
    return g_get_monotonic_time() + seconds * G_TIME_SPAN_SECOND;
}

static gboolean reap(int timeout)
{
    gint64 deadline = after(timeout);
    do {
        pid_t result = waitpid(child, NULL, WNOHANG);
        if (result == child || (result < 0 && errno == ECHILD))
            return TRUE;
        g_usleep(10000);
    } while (g_get_monotonic_time() < deadline);
    return FALSE;
}

static void cleanup(void)
{
    /* Only signal our own unreaped child, never a PID found by scanning /proc. */
    if (child > 0) {
        kill(child, SIGTERM);
        if (!reap(7)) {
            kill(child, SIGKILL);
            if (!reap(5))
                g_printerr("Could not reap client %d\n", child);
        }
    }
    for (GSList *d = directories; d; d = d->next)
        if (nftw(d->data, remove_entry, 16, FTW_DEPTH | FTW_PHYS) != 0)
            g_printerr("Cannot clean %s: %s\n", (char *)d->data, g_strerror(errno));
    g_slist_free_full(directories, g_free);
}

static void stop(int signum)
{
    interrupted = signum;
}

void driver_init(void)
{
    setlocale(LC_CTYPE, "");
    check(atexit(cleanup) == 0);
    /* Inherited SIG_IGN would auto-reap children and allow PID reuse before cleanup. */
    struct sigaction action = { .sa_handler = SIG_DFL };
    sigemptyset(&action.sa_mask);
    check(sigaction(SIGCHLD, &action, NULL) == 0);
    action.sa_handler = stop;
    check(sigaction(SIGINT, &action, NULL) == 0 && sigaction(SIGTERM, &action, NULL) == 0 &&
          sigaction(SIGPIPE, &action, NULL) == 0);
}

void parse_options(int *argc, char ***argv, const char *usage, const GOptionEntry *entries)
{
    /* GOption can retain the -- separator before literal dash-prefixed code,
     * and accepts --flag=value for a no-argument flag. Never shift a client
     * path or accidentally opt into a benchmark or soak. */
    char **literal = NULL;
    for (int i = 1; i < *argc; i++) {
        const char *arg = (*argv)[i];
        if (g_str_equal(arg, "--")) {
            literal = *argv + i + 1;
            (*argv)[i] = NULL;
            *argc = i;
            break;
        }
        if (!g_str_has_prefix(arg, "--"))
            continue;
        for (const GOptionEntry *e = entries; e->long_name; e++) {
            if (e->arg == G_OPTION_ARG_NONE && g_str_has_prefix(arg + 2, e->long_name) &&
                arg[2 + strlen(e->long_name)] == '=') {
                g_printerr("--%s takes no value\n", e->long_name);
                exit(2);
            }
        }
    }
    g_autoptr(GOptionContext) context = g_option_context_new(usage);
    g_option_context_add_main_entries(context, entries, NULL);
    g_autoptr(GError) error = NULL;
    if (!g_option_context_parse(context, argc, argv, &error)) {
        g_printerr("%s\n", error->message);
        exit(2);
    }
    if (literal) {
        guint n = g_strv_length(literal);
        memmove(*argv + *argc, literal, (n + 1) * sizeof(char *));
        *argc += n;
    }
}

gboolean valid_transport(const char *name)
{
    return g_str_equal(name, "tcp") || g_str_equal(name, "ipc");
}

const char *temporary(const char *parent)
{
    /* IPC sockets and kernel profiles need absolute paths even for a relative TMPDIR. */
    g_autofree char *base = g_canonicalize_filename(parent ? parent : g_get_tmp_dir(), NULL);
    char *path = g_build_filename(base, "trial-XXXXXX", NULL);
    if (!g_mkdtemp(path))
        fail("Cannot create %s: %s", path, g_strerror(errno));
    directories = g_slist_prepend(directories, path);
    return path;
}

void remove_temporary(const char *path)
{
    GSList *link = g_slist_find(directories, path);
    check(link != NULL);
    if (nftw(path, remove_entry, 16, FTW_DEPTH | FTW_PHYS) != 0)
        fail("Cannot clean %s: %s", path, g_strerror(errno));
    g_free(link->data);
    directories = g_slist_delete_link(directories, link);
}

static int check_entry(const char *path, const struct stat *st, int type, struct FTW *info)
{
    (void)st;
    const char *name = path + info->base;
    if (type == FTW_DNR || type == FTW_NS || g_str_has_prefix(name, "history.sqlite") ||
        g_str_has_prefix(name, "cyllene-"))
        fail("Unexpected or inaccessible file in private tree: %s", path);
    return 0;
}

void check_private_tree(const char *path)
{
    check(nftw(path, check_entry, 16, FTW_PHYS) == 0);
}

void python_spec(const char *root, const char *name, const char *mode,
                 const char *interpreter, gboolean isolated)
{
    g_autofree char *dir = g_build_filename(root, "kernels", name, NULL);
    g_autofree char *path = g_build_filename(dir, "kernel.json", NULL);
    check(!strchr(root, G_SEARCHPATH_SEPARATOR));
    check(g_mkdir_with_parents(dir, 0700) == 0);
    JsonArray *args = json_array_new();
    json_array_add_string_element(args, interpreter);
    if (isolated) {
        json_array_add_string_element(args, "-I");
        json_array_add_string_element(args, "-B");
    }
    json_array_add_string_element(args, "-m");
    json_array_add_string_element(args, "ipykernel_launcher");
    json_array_add_string_element(args, "-f");
    json_array_add_string_element(args, "{connection_file}");
    if (isolated)
        json_array_add_string_element(args, "--HistoryManager.hist_file=:memory:");
    g_autoptr(JsonNode) node = json_node_new(JSON_NODE_OBJECT);
    JsonObject *spec = json_object_new();
    json_node_take_object(node, spec);
    json_object_set_string_member(spec, "display_name", isolated ? "Private N7 test" : "Python (message)");
    json_object_set_string_member(spec, "language", "python");
    json_object_set_string_member(spec, "interrupt_mode", mode);
    json_object_set_array_member(spec, "argv", args);
    g_autofree char *json = json_to_string(node, FALSE);
    check(g_file_set_contents(path, json, -1, NULL));
}

static void new_session(gpointer parent)
{
    if (setsid() < 0 || prctl(PR_SET_PDEATHSIG, SIGKILL) < 0 || getppid() != GPOINTER_TO_INT(parent))
        _exit(126);
}

static void spawn(const char *const argv[], char **env, const char *cwd, int *out, int err)
{
    check(!child && !interrupted);
    g_autoptr(GError) error = NULL;
    GSpawnFlags flags = G_SPAWN_DO_NOT_REAP_CHILD | G_SPAWN_SEARCH_PATH_FROM_ENVP;
    if (!cwd)
        flags |= G_SPAWN_CHILD_INHERITS_STDIN;
    if (!g_spawn_async_with_pipes_and_fds(cwd, argv, (const char *const *)env, flags,
            new_session, GINT_TO_POINTER(getpid()), -1, -1, err, NULL, NULL, 0, &child, NULL, out, NULL, &error))
        fail("Launching %s: %s", argv[0], error->message);
}

Client *start_client(const char *const argv[], Options options)
{
    Client *c = g_new0(Client, 1);
    c->options = options;
    c->binary = argv[0];
    c->tmp = temporary(NULL);
    c->line = g_string_new(NULL);
    g_auto(GStrv) env = g_get_environ();
    env = g_environ_setenv(env, "TMPDIR", c->tmp, TRUE);
    if (options.jupyter_path)
        env = g_environ_setenv(env, "JUPYTER_PATH", options.jupyter_path, TRUE);
    if (options.ipython_dir)
        env = g_environ_setenv(env, "IPYTHONDIR", options.ipython_dir, TRUE);
    g_autoptr(GPtrArray) args = g_ptr_array_new();
    for (guint i = 0; argv[i]; i++) {
        g_ptr_array_add(args, (char *)argv[i]);
        if (i == 1 && options.transport && (g_str_equal(argv[i], "run") || g_str_equal(argv[i], "info")))
            g_ptr_array_add(args, g_str_equal(options.transport, "ipc") ? "--ipc" : "--tcp");
    }
    g_ptr_array_add(args, NULL);
    /* Keep diagnostics off the pipe even while deliberately blocking stdout. */
    g_autofree char *path = NULL;
    c->err = g_file_open_tmp("stderr-XXXXXX", &path, NULL);
    check(c->err >= 0 && g_unlink(path) == 0);
    spawn((const char *const *)args->pdata, env, NULL, &c->out, c->err);
    c->deadline = after(options.timeout ? options.timeout : 90);
    return c;
}

GPid client_pid(Client *client)
{
    check(client && child > 0);
    return child;
}

static void wait_readable(int fd, gint64 deadline, const char *binary)
{
    struct pollfd p = { .fd = fd, .events = POLLIN };
    for (;;) {
        gint64 left = deadline - g_get_monotonic_time();
        if (interrupted)
            fail("Interrupted while running %s", binary);
        if (left <= 0)
            fail("Timed out waiting for %s", binary);
        int rc = poll(&p, 1, MIN(250, (left + 999) / 1000));
        if (rc > 0)
            return;
        if (rc < 0 && errno != EINTR)
            fail("poll: %s", g_strerror(errno));
    }
}

static gsize read_chunk(Client *c, gsize limit)
{
    wait_readable(c->out, c->deadline, c->binary);
    ssize_t n = read(c->out, c->buffer, limit);
    if (n < 0)
        fail("Reading %s: %s", c->binary, g_strerror(errno));
    check(!memchr(c->buffer, 0, n));
    return n;
}

char *next_line(Client *c)
{
    g_string_truncate(c->line, 0);
    for (;;) {
        if (c->pos == c->end) {
            c->pos = 0;
            c->end = read_chunk(c, sizeof(c->buffer));
            if (!c->end) {
                if (!c->line->len)
                    return NULL;
                break;
            }
        }
        char *start = c->buffer + c->pos;
        char *end = memchr(start, '\n', c->end - c->pos);
        gsize n = end ? (gsize)(end - start) : c->end - c->pos;
        g_string_append_len(c->line, start, n);
        c->pos += n;
        if (end) {
            c->pos++;
            break;
        }
    }
    check(g_utf8_validate(c->line->str, c->line->len, NULL));
    return c->line->str;
}

void signal_client(Client *c, int signum)
{
    check(child > 0 && getsid(child) == child && child != getsid(0));
    check(kill(child, signum) == 0);
    c->deadline = MIN(c->deadline, after(10));
}

void blocked_shutdown(Client *c)
{
    /* Keep the pipe open without draining the rest of this event until exit. */
    for (gsize left = 16384; left;) {
        gsize n = read_chunk(c, left);
        check(n != 0);
        left -= n;
    }
    signal_client(c, SIGTERM);
    finish_client(c);
}

static int wait_client(const char *binary, gint64 deadline, int grace)
{
    int fd = pidfd_open(child, 0);
    check(fd >= 0);
    wait_readable(fd, deadline, binary);
    close(fd);
    GPid sid = child;
    int status;
    check(waitpid(child, &status, 0) == child);
    child = 0;
    deadline = after(grace);
    for (;;) {
        g_autoptr(GDir) proc = g_dir_open("/proc", 0, NULL);
        check(proc != NULL);
        const char *name;
        while ((name = g_dir_read_name(proc)))
            if (g_ascii_isdigit(*name) && getsid(atoi(name)) == sid)
                break;
        if (!name)
            break;
        if (g_get_monotonic_time() >= deadline)
            fail("%s left process %s in session %d", binary, name, sid);
        g_usleep(50000);
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status);
}

static void check_stderr(Client *c, int status, const char *text)
{
    Options o = c->options;
    if (status != o.status || strstr(text, "To connect another client to this kernel") ||
        strstr(text, "Starting kernel event loops.") ||
        (g_strcmp0(o.transport, "ipc") == 0 && strstr(text, "Kernel is running over TCP")) ||
        (!o.stderr_lines && strstr(text, "Error: ")) || (status == 130 && strstr(text, "Traceback")))
        fail("%s: status %d (expected %d), stderr:\n%s", c->binary, status, o.status, text);
    if (o.stderr_lines) {
        g_auto(GStrv) lines = g_strsplit_set(text, "\r\n", -1);
        for (guint i = 0; o.stderr_lines[i]; i++) {
            guint matches = 0;
            for (guint j = 0; lines[j]; j++)
                matches += g_str_equal(lines[j], o.stderr_lines[i]);
            if (matches != 1)
                fail("Expected one '%s' in stderr:\n%s", o.stderr_lines[i], text);
        }
    }
}

void finish_client(Client *c)
{
    int status = wait_client(c->binary, c->deadline, c->options.grace);
    close(c->out);
    check(lseek(c->err, 0, SEEK_SET) == 0);
    g_autoptr(GString) errors = g_string_new(NULL);
    ssize_t n;
    while ((n = read(c->err, c->buffer, sizeof(c->buffer))) > 0)
        g_string_append_len(errors, c->buffer, n);
    check(n == 0);
    close(c->err);
    g_autofree char *text = g_utf8_make_valid(errors->str, errors->len);
    check_stderr(c, status, text);
    check_private_tree(c->tmp);
    remove_temporary(c->tmp);
    g_string_free(c->line, TRUE);
    g_free(c);
}

char *capture(const char *const argv[], Options options)
{
    Client *c = start_client(argv, options);
    GString *output = g_string_new(NULL);
    gsize n;
    while ((n = read_chunk(c, sizeof(c->buffer))))
        g_string_append_len(output, c->buffer, n);
    finish_client(c);
    check(g_utf8_validate(output->str, output->len, NULL));
    return g_string_free(output, FALSE);
}

void run_private(const char *const argv[], char **env, const char *cwd, int timeout)
{
    spawn(argv, env, cwd, NULL, -1);
    int status = wait_client(argv[0], after(timeout), 0);
    if (status)
        fail("%s: status %d", argv[0], status);
}

Memory memory(GPid pid)
{
    g_autofree char *path = g_strdup_printf("/proc/%d/smaps_rollup", pid);
    g_autofree char *text = NULL;
    check(g_file_get_contents(path, &text, NULL, NULL));
    g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
    const char *fields[] = { "Rss:", "Pss:", "Private_Clean:", "Private_Dirty:" };
    double mib[G_N_ELEMENTS(fields)];
    for (guint i = 0; i < G_N_ELEMENTS(fields); i++) {
        guint j = 0;
        while (lines[j] && !g_str_has_prefix(lines[j], fields[i]))
            j++;
        check(lines[j] != NULL);
        char *end;
        mib[i] = g_ascii_strtoull(lines[j] + strlen(fields[i]), &end, 10) / 1024.;
        check(g_str_equal(end, " kB"));
    }
    return (Memory){ mib[0], mib[1], mib[2] + mib[3] };
}

static int compare(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

double median(const double *values, guint count)
{
    check(count > 0);
    g_autofree double *copy = g_memdup2(values, count * sizeof(double));
    qsort(copy, count, sizeof(double), compare);
    return (copy[(count - 1) / 2] + copy[count / 2]) / 2;
}
