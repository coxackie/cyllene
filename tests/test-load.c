/* Run via the load driver for isolated per-kernel histories and cleanup checks. */
#include <cyllene/cyllene.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { WORKERS = 4, PIECES = 8, CHUNK = 4096 };
enum { BUSY = 1, IDLE = 2, INPUT = 4, REPLY = 8, RESULT = 16 };
typedef struct {
    CylleneSession *session;
    char *session_id, *request_id, *code;
    guint id, seq, flags, pid, last_source;
    char expected[PIECES * CHUNK];
    gsize bytes;
    gboolean mismatch;
} Lane;
typedef struct {
    const char *name;
    gint64 last, gaps[10000];
    guint n;
} Clock;
static Lane lanes[WORKERS];
static Clock normal = { .name = "normal" }, redraw = { .name = "redraw" };
static GMainLoop *loop;
static GThread *owner;
static guint count, target, work_us, ready, finished, stopped, events, streams, total, active, peak, ticks_done;
static gint64 started_at;
static guint mismatches, sources;
static gboolean measuring, done;
static void submit(Lane *lane);
static void close_all(void);

static void check_thread(void)
{
    g_assert_true(owner == g_thread_self() && g_main_context_is_owner(g_main_loop_get_context(loop)));
}

static int compare(const void *a, const void *b)
{
    gint64 x = *(const gint64 *)a, y = *(const gint64 *)b;
    return (x > y) - (x < y);
}

static void report(Clock *clock)
{
    guint n = clock->n, missed = 0;
    g_assert_cmpuint(n, >, 0);
    qsort(clock->gaps, n, sizeof(gint64), compare);
    for (guint i = 0; i < n; i++) missed += clock->gaps[i] >= 32000;
    printf("%s %s 16ms timer: n=%u gaps_ms median=%.3f p95=%.3f p99=%.3f max=%.3f >=32ms=%u\n",
           measuring ? "loaded" : "idle", clock->name, n, clock->gaps[(n-1)/2]/1000.,
           clock->gaps[(95*n + 99)/100-1]/1000., clock->gaps[(99*n + 99)/100-1]/1000.,
           clock->gaps[n-1]/1000., missed);
    clock->n = 0;
}

static gboolean tick(gpointer data)
{
    Clock *clock = data;
    gint64 now = g_get_monotonic_time();
    g_assert_cmpuint(clock->n, <, G_N_ELEMENTS(clock->gaps));
    clock->gaps[clock->n++] = now - clock->last;
    clock->last = now;
    if (!done) return G_SOURCE_CONTINUE;
    /* Include the last gap even if the timer was starved through the workload. */
    report(clock);
    if (++ticks_done == 2) close_all();
    return G_SOURCE_REMOVE;
}

static void shutdown_done(GObject *source, GAsyncResult *result, gpointer data)
{
    check_thread();
    Lane *l = data;
    g_autoptr(GError) error = NULL;
    gboolean ok = cyllene_session_shutdown_finish(CYLLENE_SESSION(source), result, &error);
    g_assert_no_error(error);
    g_assert_true(ok);
    g_clear_object(&l->session);
    g_free(l->session_id);
    g_free(l->code);
    if (++stopped == count) g_main_loop_quit(loop);
}

static void close_all(void)
{
    for (guint i = 0; i < count; i++)
        cyllene_session_shutdown_async(lanes[i].session, shutdown_done, &lanes[i]);
}

static void once(Lane *l, guint bit)
{
    g_assert_false(l->flags & bit);
    l->flags |= bit;
}

static gboolean event(const CylleneEvent *e, gpointer data, GError **error)
{
    (void)error;
    check_thread();
    Lane *l = data;
    if (!l->session_id) l->session_id = g_strdup(e->session);
    if (!l->request_id) l->request_id = g_strdup(e->request);
    g_assert_cmpstr(l->session_id, ==, e->session);
    g_assert_cmpstr(l->request_id, ==, e->request);
    events++;
    guint id = g_source_get_id(g_main_current_source());
    if (l->last_source != id) sources++;
    l->last_source = id;
    JsonObject *o = e->content;
    if (g_str_equal(e->type, "status")) {
        const char *state = json_object_get_string_member(o, "execution_state");
        if (g_str_equal(state, "busy")) {
            once(l, BUSY);
            active++;
            peak = MAX(peak, active);
        } else {
            g_assert_cmpstr(state, ==, "idle");
            g_assert_true(l->flags & BUSY);
            once(l, IDLE);
            active--;
        }
    } else if (g_str_equal(e->type, "execute_input")) {
        once(l, INPUT);
        g_assert_cmpint(json_object_get_int_member(o, "execution_count"), ==, l->seq);
    } else if (g_str_equal(e->type, "execute_reply")) {
        once(l, REPLY);
        g_assert_cmpstr(json_object_get_string_member(o, "status"), ==, "ok");
        g_assert_cmpint(json_object_get_int_member(o, "execution_count"), ==, l->seq);
    } else if (g_str_equal(e->type, "execute_result")) {
        once(l, RESULT);
        const char *s = json_object_get_string_member(json_object_get_object_member(o, "data"), "text/plain");
        guint64 value = g_ascii_strtoull(s, NULL, 10);
        if (!l->pid) l->pid = value / 100000;
        g_assert_cmpuint(l->pid, >, 0);
        g_assert_cmpuint(value, ==, (guint64)l->pid * 100000 + l->seq);
        g_assert_cmpint(json_object_get_int_member(o, "execution_count"), ==, l->seq);
    } else if (g_str_equal(e->type, "stream")) {
        streams++;
        if (g_str_equal(json_object_get_string_member(o, "name"), "stderr")) {
            printf("stderr cell %u: %s\n", l->seq, e->content_json);
            return TRUE;
        }
        g_assert_cmpstr(json_object_get_string_member(o, "name"), ==, "stdout");
        const char *s = json_object_get_string_member(o, "text");
        gsize n = strlen(s);
        gsize limit = count > 1 ? sizeof(l->expected) : 0;
        if (!l->mismatch && (l->bytes + n > limit || memcmp(l->expected + l->bytes, s, n))) {
            gsize pos = 0;
            while (pos < n && l->bytes + pos < limit && l->expected[l->bytes + pos] == s[pos])
                pos++;
            g_autofree char *diff = g_strndup(s + pos, MIN(n - pos, 300));
            g_autofree char *escaped = g_strescape(diff, NULL);
            printf("Unexpected stdout: lane %u cell %u offset %zu frame %zu got=%s\n",
                   l->id, l->seq, l->bytes + pos, n, escaped);
            fflush(stdout);
            l->mismatch = TRUE;
        }
        l->bytes += n;
    } else {
        g_error("Unexpected %s: %.200s", e->type, e->content_json);
    }
    if (work_us) {
        gint64 until = g_get_monotonic_time() + work_us;
        while (g_get_monotonic_time() < until) {} /* bounded stand-in for UI processing */
    }
    return TRUE;
}

static void close_after_sample(gpointer unused)
{
    (void)unused;
    close_all();
}

static void cell_done(GObject *source, GAsyncResult *result, gpointer data)
{
    check_thread();
    Lane *l = data;
    g_autoptr(GError) error = NULL;
    g_assert_true(source == G_OBJECT(l->session));
    CylleneResult status = cyllene_session_execute_finish(l->session, result, &error);
    g_assert_no_error(error);
    g_assert_cmpint(status, ==, CYLLENE_OK);
    g_assert_cmpuint(l->flags, ==, BUSY | IDLE | INPUT | REPLY | RESULT);
    if (l->mismatch || l->bytes != (count == 1 ? 0 : sizeof(l->expected))) {
        printf("INVALID lane %u cell %u stdout size=%zu\n", l->id, l->seq, l->bytes);
        mismatches++;
    }
    l->mismatch = FALSE;
    g_clear_pointer(&l->request_id, g_free);
    total++;
    if (count == 1 && (total == 1 || total == 100 || total % 250 == 0)) {
        printf("sample %u %u\n", total, l->pid);
        fflush(stdout);
    }
    if (l->seq < target) {
        submit(l);
        return;
    }
    if (++finished != count)
        return;
    g_assert_cmpuint(active, ==, 0);
    for (guint i = 0; i < count; i++) {
        for (guint j = 0; j < i; j++) {
            g_assert_cmpuint(lanes[i].pid, !=, lanes[j].pid);
            g_assert_cmpstr(lanes[i].session_id, !=, lanes[j].session_id);
        }
    }
    printf("complete: %u cells, %u events, %u streams, %u MiB expected, %u mismatches, max busy=%u, elapsed=%.3fs\n",
           total, events, streams, count == 1 ? 0 : total / 32, mismatches, peak, (g_get_monotonic_time()-started_at)/1e6);
    printf("event sources: %u for %u callbacks\n", sources, events);
    done = TRUE;
    /* Leave time for the parent to read the last pair of /proc snapshots. */
    if (count == 1)
        g_timeout_add_once(250, close_after_sample, NULL);
}

static void submit(Lane *l)
{
    l->seq++;
    l->flags = 0;
    l->bytes = 0;
    for (guint i = 0; count > 1 && i < PIECES; i++) {
        char *part = l->expected + i * CHUNK;
        int n = g_snprintf(part, CHUNK, "%u:%05u:%u:", l->id, l->seq, i);
        g_assert_cmpint(n, ==, 10);
        memset(part + n, 'x', CHUNK - n - 1);
        part[CHUNK - 1] = '\n';
    }
    CylleneExecution options = { .timeout_ms = 15000, .on_event = event, .user_data = l };
    cyllene_session_execute_async(l->session, l->code, &options, NULL, cell_done, l);
}

static gboolean begin(gpointer data)
{
    (void)data;
    if (count > 1) { report(&normal); report(&redraw); }
    measuring = TRUE;
    started_at = g_get_monotonic_time();
    for (guint i = 0; i < count; i++) submit(&lanes[i]);
    return G_SOURCE_REMOVE;
}

static void started(GObject *source, GAsyncResult *result, gpointer data)
{
    check_thread();
    g_assert_null(source);
    Lane *l = data;
    g_autoptr(GError) error = NULL;
    l->session = cyllene_session_start_finish(result, &error);
    g_assert_no_error(error);
    if (++ready != count) return;
    if (count == 1) { begin(NULL); return; }
    normal.last = redraw.last = g_get_monotonic_time();
    g_timeout_add_full(G_PRIORITY_DEFAULT, 16, tick, &normal, NULL);
    g_timeout_add_full(G_PRIORITY_HIGH_IDLE + 20, 16, tick, &redraw, NULL);
    g_timeout_add(2000, begin, NULL);
}

int main(int argc, char **argv)
{
    g_assert_cmpint(argc, ==, 4);
    g_assert_true(g_str_equal(argv[1], "soak") || g_str_equal(argv[1], "gui"));
    g_assert_true(g_str_equal(argv[3], "ipc") || g_str_equal(argv[3], "tcp"));
    count = g_str_equal(argv[1], "soak") ? 1 : WORKERS;
    target = count == 1 ? 5000 : 400;
    guint64 cost;
    g_assert_true(g_ascii_string_to_unsigned(argv[2], 10, 0, 1000, &cost, NULL));
    work_us = cost;
    CylleneTransport transport = g_str_equal(argv[3], "ipc") ? CYLLENE_TRANSPORT_IPC : CYLLENE_TRANSPORT_TCP;
    owner = g_thread_self();
    loop = g_main_loop_new(NULL, FALSE);
    g_autoptr(GPtrArray) specs = cyllene_discover();
    const CylleneSpec *spec = NULL;
    for (guint i = 0; i < specs->len; i++)
        if (g_str_equal(cyllene_spec_id(specs->pdata[i]), "python3")) spec = specs->pdata[i];
    g_assert_nonnull(spec);
    for (guint i = 0; i < count; i++) {
        Lane *l = &lanes[i];
        l->id = i;
        g_autofree char *body = g_strdup_printf(
            "for part in range(%d):\n    print(f'%u:{seq:05d}:{part}:' + 'x' * %d, flush=True)\n",
            PIECES, i, CHUNK - 11);
        l->code = g_strconcat("import os\nseq = globals().get('seq', 0) + 1\n", count > 1 ? body : "",
                              "os.getpid() * 100000 + seq", NULL);
        cyllene_session_start_async(spec, NULL, transport, 30000, NULL, started, l);
    }
    g_main_loop_run(loop);
    g_main_loop_unref(loop);
    g_assert_cmpuint(total, ==, target * count);
    g_assert_cmpuint(stopped, ==, count);
    return mismatches ? 1 : 0;
}
