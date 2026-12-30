#pragma once

#include <gio/gio.h>
#include <json-glib/json-glib.h>
#include <signal.h>
#include <string.h>

/* Unlike an aborting assertion, failure must still reap the current client and
 * remove its private directories. The drivers run one command at a time. */
[[noreturn]] void fail(const char *format, ...) G_GNUC_PRINTF(1, 2);
#define check(expr) do { if (!(expr)) fail("%s:%d: expected %s", __FILE__, __LINE__, #expr); } while (0)
#define ARGS(...) ((const char *const[]){ __VA_ARGS__, NULL })

void driver_init(void);
void parse_options(int *argc, char ***argv, const char *usage, const GOptionEntry *entries);
gboolean valid_transport(const char *name);
const char *temporary(const char *parent);
void remove_temporary(const char *path);
void check_private_tree(const char *path);
void python_spec(const char *root, const char *name, const char *mode,
                 const char *interpreter, gboolean isolated);

typedef struct {
    const char *transport, *jupyter_path, *ipython_dir;
    const char *const *stderr_lines;
    int status, timeout, grace;
} Options;

typedef struct Client Client;
Client *start_client(const char *const argv[], Options options);
GPid client_pid(Client *client);
/* Borrowed until the next read or finish. */
char *next_line(Client *client);
void signal_client(Client *client, int signum);
void blocked_shutdown(Client *client);
void finish_client(Client *client);
char *capture(const char *const argv[], Options options);
void run_private(const char *const argv[], char **env, const char *cwd, int timeout);

typedef struct { double rss, pss, uss; } Memory;
Memory memory(GPid pid);
double median(const double *values, guint count);
