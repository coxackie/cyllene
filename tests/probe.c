#include "cell.h"

enum { WARMUP = 5, REQUESTS = 100, ROUNDS = 4 };

typedef struct {
    double first, warm;
    Memory memory;
} Sample;

static gboolean listed(const char *binary, const char *kernel)
{
    g_autofree char *listing = capture(ARGS(binary, "list"), (Options){ .timeout = 10 });
    g_auto(GStrv) lines = g_strsplit(listing, "\n", -1);
    for (guint i = 0; lines[i]; i++) {
        char *tab = strchr(lines[i], '\t');
        if (tab)
            *tab = 0;
        if (*lines[i] && g_str_equal(lines[i], kernel))
            return TRUE;
    }
    return FALSE;
}

static Sample trial(const char *binary, const char *kernel, const char *code,
                    const char *expected, gboolean benchmark)
{
    guint total = benchmark ? WARMUP + REQUESTS : 1;
    const char *args[4 + 2 * (WARMUP + REQUESTS)] = { binary, "run", kernel };
    for (guint i = 0; i < total; i++) {
        args[3 + 2 * i] = "--code";
        args[4 + 2 * i] = code;
    }
    g_autoptr(GHashTable) completed = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    g_autofree char *session = NULL;
    g_autoptr(Cell) cell = NULL;
    const char *output = NULL;
    Sample sample = {};
    gint64 start = g_get_monotonic_time(), warm = 0;
    Client *client = start_client(args, (Options){ .grace = 2 });
    char *line;
    while ((line = next_line(client))) {
        g_autoptr(JsonObject) event = parse_object(line);
        const char *request = field(event, "request");
        if (!session)
            session = g_strdup(field(event, "session"));
        if (!*session || !g_str_equal(session, field(event, "session")) ||
            !*request || g_hash_table_contains(completed, request))
            fail("Missing, stale or reused session/request ID");
        if (!cell)
            cell = cell_new(event);
        if (!g_str_equal(cell->request, request))
            fail("New request before both idle and reply");
        cell_add(cell, event);
        if (!cell->idle || !count(cell, "execute_reply"))
            continue;
        gint64 end = g_get_monotonic_time();
        validate(cell, "ok");
        check(!count(cell, "error"));
        output = match_output(cell, expected, FALSE);
        g_hash_table_add(completed, g_strdup(request));
        g_clear_pointer(&cell, cell_free);
        guint n = g_hash_table_size(completed);
        if (n == 1) {
            sample.first = (end - start) / 1000.;
            if (benchmark)
                sample.memory = memory(client_pid(client));
        }
        if (n == WARMUP)
            warm = end;
        if (benchmark && n == total)
            sample.warm = (end - warm) / (1000. * REQUESTS);
    }
    finish_client(client);
    if (cell || g_hash_table_size(completed) != total)
        fail("Expected %u complete requests, got %u", total, g_hash_table_size(completed));
    if (!benchmark)
        g_print("%s: %s passed (%s)\n", binary, kernel, output);
    return sample;
}

static void report(const char *binary, GArray *samples)
{
    guint n = samples->len;
    g_autofree double *values = g_new(double, 5 * n);
    for (guint i = 0; i < n; i++) {
        Sample s = g_array_index(samples, Sample, i);
        values[i] = s.first;
        values[n + i] = s.warm;
        values[2 * n + i] = s.memory.rss;
        values[3 * n + i] = s.memory.pss;
        values[4 * n + i] = s.memory.uss;
    }
    g_print("%s: first %.1f ms, warm %.3f ms, RSS %.2f MiB, PSS %.2f MiB, USS %.2f MiB\n",
            binary, median(values, n), median(values + n, n), median(values + 2 * n, n),
            median(values + 3 * n, n), median(values + 4 * n, n));
}

int main(int argc, char **argv)
{
    driver_init();
    gboolean benchmark = FALSE;
    const GOptionEntry entries[] = {
        { "benchmark", 0, 0, G_OPTION_ARG_NONE, &benchmark, "Run four fresh sessions of 105 cells per client", NULL },
        { 0 }
    };
    parse_options(&argc, &argv, "KERNEL CODE EXPECT CLIENT...", entries);
    if (argc < 5) {
        g_printerr("Usage: probe [--benchmark] KERNEL CODE EXPECT CLIENT...\n");
        return 2;
    }
    const char *kernel = argv[1];
    char **clients = argv + 4;
    guint n = argc - 4;
    g_autoptr(GHashTable) samples = g_hash_table_new_full(g_str_hash, g_str_equal, NULL,
                                                         (GDestroyNotify)g_array_unref);
    for (guint i = 0; i < n; i++) {
        if (!listed(clients[i], kernel)) {
            g_printerr("%s: no such kernel: %s\n", clients[i], kernel);
            return 2;
        }
        g_hash_table_insert(samples, clients[i], g_array_new(FALSE, FALSE, sizeof(Sample)));
    }
    for (guint round = 0; round < (benchmark ? ROUNDS : 1); round++) {
        for (guint i = 0; i < n; i++) {
            const char *binary = clients[(round + i) % n];
            Sample s = trial(binary, kernel, argv[2], argv[3], benchmark);
            GArray *rows = g_hash_table_lookup(samples, binary);
            g_array_append_val(rows, s);
        }
    }
    if (benchmark) {
        g_print("%s: medians, %u sessions/client, %u warm requests/session\n", kernel, ROUNDS, REQUESTS);
        for (guint i = 0; i < n; i++) {
            GArray *rows = g_hash_table_lookup(samples, clients[i]);
            if (rows) {
                report(clients[i], rows);
                g_hash_table_remove(samples, clients[i]);
            }
        }
    }
    return 0;
}
