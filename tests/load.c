#include "driver.h"

#include <sqlite3.h>
#include <stdio.h>

static void check_histories(const char *dir, gboolean soak)
{
    g_autoptr(GDir) files = g_dir_open(dir, 0, NULL);
    check(files);
    guint databases = 0;
    const char *name;
    while ((name = g_dir_read_name(files))) {
        if (!g_str_has_suffix(name, ".sqlite"))
            continue;
        g_autofree char *path = g_build_filename(dir, name, NULL);
        sqlite3 *db = NULL;
        sqlite3_stmt *query = NULL;
        if (sqlite3_open_v2(path, &db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK ||
            sqlite3_prepare_v2(db, "SELECT count(*) FROM history", -1, &query, NULL) != SQLITE_OK ||
            sqlite3_step(query) != SQLITE_ROW)
            fail("Reading %s: %s", name, sqlite3_errmsg(db));
        gint64 count = sqlite3_column_int64(query, 0);
        check(sqlite3_finalize(query) == SQLITE_OK && sqlite3_close(db) == SQLITE_OK);
        if (count != (soak ? 5000 : 400))
            fail("%s: unexpected history count: %" G_GINT64_FORMAT, name, count);
        databases++;
    }
    if (databases != (soak ? 1u : 4u))
        fail("Unexpected number of history databases: %u", databases);
}

static void sample(GArray *warm, GPid client, const char *line)
{
    guint cell;
    int kernel;
    char extra;
    check(sscanf(line, "sample %u %d %c", &cell, &kernel, &extra) == 2 && kernel > 0);
    double uss = memory(client).uss, kernel_uss = memory(kernel).uss;
    g_autofree char *path = g_strdup_printf("/proc/%d/fd", client);
    g_autoptr(GDir) dir = g_dir_open(path, 0, NULL);
    check(dir);
    guint fds = 0;
    while (g_dir_read_name(dir))
        fds++;
    if (cell >= 500)
        g_array_append_val(warm, uss);
    g_print("%4u client USS %.3f MiB; kernel USS %.2f MiB; client FDs %u\n", cell, uss, kernel_uss, fds);
}

static void report(GArray *warm)
{
    guint n = warm->len;
    check(n >= 5);
    const double *values = (const double *)warm->data;
    double low = values[0], high = values[0];
    for (guint i = 1; i < n; i++) {
        low = MIN(low, values[i]);
        high = MAX(high, values[i]);
    }
    g_print("Client USS from cell 500: %.3f..%.3f MiB, net %.0f KiB; first vs last five medians "
            "%.3f/%.3f MiB\n", low, high, (values[n - 1] - values[0]) * 1024,
            median(values, 5), median(values + n - 5, 5));
}

int main(int argc, char **argv)
{
    driver_init();
    gboolean soak = FALSE;
    g_autofree char *transport = NULL, *work = NULL;
    const GOptionEntry entries[] = {
        { "transport", 0, 0, G_OPTION_ARG_STRING, &transport, "Select transport (default tcp)", "tcp|ipc" },
        { "soak", 0, 0, G_OPTION_ARG_NONE, &soak, "Run 5000 requests in a single kernel", NULL },
        { "work-us", 0, 0, G_OPTION_ARG_STRING, &work, "Extra callback cost in microseconds (default 200)", "N" },
        { 0 }
    };
    parse_options(&argc, &argv, "TEST-LOAD", entries);
    if (!transport)
        transport = g_strdup("tcp");
    guint64 cost = soak ? 0 : 200;
    if (argc != 2 || !valid_transport(transport) ||
        (work && (soak || !g_ascii_string_to_unsigned(work, 10, 0, 1000, &cost, NULL)))) {
        g_printerr("Usage: load TEST-LOAD [--transport tcp|ipc] [--soak | --work-us 0..1000]\n");
        return 2;
    }
    const char *mode = soak ? "soak" : "gui";
    g_autofree char *us = g_strdup_printf("%u", (guint)cost);
    g_print("%s: %s, %s us of simulated work per event\n", mode, transport, us);
    fflush(stdout);
    /* IPython configuration only: concurrent writers must not share a DB. */
    const char *dir = temporary(NULL);
    g_autofree char *profile = g_build_filename(dir, "profile_default", NULL);
    g_autofree char *config = g_build_filename(profile, "ipython_kernel_config.py", NULL);
    check(g_mkdir_with_parents(profile, 0700) == 0);
    check(g_file_set_contents(config,
        "import os\nget_config().HistoryManager.hist_file = os.path.join("
        "os.environ['IPYTHONDIR'], str(os.getpid()) + '.sqlite')\n", -1, NULL));
    g_autoptr(GArray) warm = g_array_new(FALSE, FALSE, sizeof(double));
    Client *client = start_client(ARGS(argv[1], mode, us, transport),
        (Options){ .timeout = 160, .transport = transport, .ipython_dir = dir });
    char *line;
    while ((line = next_line(client))) {
        if (g_str_has_prefix(line, "sample "))
            sample(warm, client_pid(client), line);
        else
            g_print("%s\n", g_strchomp(line));
        fflush(stdout);
    }
    finish_client(client);
    check_histories(dir, soak);
    remove_temporary(dir);
    if (soak)
        report(warm);
    g_print("History, process and file cleanup checks passed\n");
    return 0;
}
