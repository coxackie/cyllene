#include "process.h"
#include "spec.h"
#include "wire.h"

#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <string.h>
#include <sys/pidfd.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

static gboolean system_error(GError **error, const char *operation)
{
    int code = errno;
    g_set_error(error, G_IO_ERROR, g_io_error_from_errno(code), "%s: %s",
                operation, g_strerror(code));
    return FALSE;
}

static gboolean reserve_port(int *fd, guint16 *port, GError **error)
{
    struct sockaddr_in addr = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t size = sizeof(addr);
    *fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (*fd < 0 || bind(*fd, (struct sockaddr *)&addr, size) < 0 ||
        getsockname(*fd, (struct sockaddr *)&addr, &size) < 0)
        return system_error(error, "Reserving a loopback port");
    *port = ntohs(addr.sin_port);
    return TRUE;
}

static const char *const port_names[] = {
    [CY_SHELL] = "shell_port", [CY_IOPUB] = "iopub_port", [CY_CONTROL] = "control_port",
    [CY_STDIN] = "stdin_port", "hb_port"
};

static gboolean prepare_ipc(CyProcess *p, GError **error)
{
    g_autofree char *dir = g_dir_make_tmp("cyllene-XXXXXX", error);
    if (!dir)
        return FALSE;
    p->ipc_prefix = g_build_filename(dir, "k", NULL);
    /* The kernel may run in a different working directory. The path is
     * also serialized as a JSON string, so it must be valid UTF-8. */
    if (!g_path_is_absolute(dir) || !g_utf8_validate(dir, -1, NULL)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "IPC requires an absolute UTF-8 TMPDIR");
        return FALSE;
    }
    g_autofree char *longest = g_strdup_printf("%s-%zu", p->ipc_prefix, G_N_ELEMENTS(port_names));
    if (strlen(longest) >= sizeof(((struct sockaddr_un *)0)->sun_path)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FILENAME_TOO_LONG,
                            "IPC socket path too long; use a shorter TMPDIR or select TCP");
        return FALSE;
    }
    return TRUE;
}

static int open_connection(CyProcess *p, GError **error)
{
    if (!p->ipc_prefix)
        return g_file_open_tmp("cyllene-XXXXXX.json", &p->path, error);

    g_autofree char *path = g_strconcat(p->ipc_prefix, ".json", NULL);
    int fd = g_open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0)
        system_error(error, "Creating IPC connection file");
    else
        p->path = g_steal_pointer(&path);
    return fd;
}

static gboolean write_connection(CyProcess *p, const char *name, int *fds, GError **error)
{
    unsigned char secret[32];
    if (getentropy(secret, sizeof(secret)) != 0)
        return system_error(error, "Generating connection key");
    for (gsize i = 0; i < sizeof(secret); i++)
        g_snprintf(p->key + 2 * i, 3, "%02x", secret[i]);

    g_autoptr(JsonObject) info = json_object_new();
    json_object_set_string_member(info, "ip", p->ipc_prefix ? p->ipc_prefix : "127.0.0.1");
    json_object_set_string_member(info, "transport", p->ipc_prefix ? "ipc" : "tcp");
    json_object_set_string_member(info, "kernel_name", name);
    json_object_set_string_member(info, "signature_scheme", "hmac-sha256");
    json_object_set_string_member(info, "key", p->key);
    for (guint i = 0; i < G_N_ELEMENTS(port_names); i++) {
        /* IPC ports are filename suffixes inside this kernel's private directory. */
        guint16 port = i + 1;
        if (!p->ipc_prefix && !reserve_port(&fds[i], &port, error))
            return FALSE;
        if (i < CY_N_CHANNELS)
            p->ports[i] = port;
        json_object_set_int_member(info, port_names[i], port);
    }

    g_autofree char *json = cy_object_json(info);
    int fd = open_connection(p, error);
    if (fd < 0)
        return FALSE;
    /* Keep the original private descriptor; never reopen or replace the path. */
    for (gsize pos = 0, len = strlen(json); pos < len;) {
        ssize_t n = write(fd, json + pos, len - pos);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            system_error(error, "Writing connection file");
            close(fd);
            return FALSE;
        }
        pos += n;
    }
    return g_close(fd, error);
}

static void child_setup(gpointer unused)
{
    (void)unused;
    /* Only async-signal-safe operations between fork and exec. */
    if (setpgid(0, 0) != 0)
        _exit(126);
    signal(SIGPIPE, SIG_DFL);
    prctl(PR_SET_PDEATHSIG, SIGKILL);
}

gboolean cy_process_start(CyProcess *p, const CylleneSpec *spec, const char *cwd,
                          CylleneTransport transport, GError **error)
{
    p->pidfd = -1;
    if (transport == CYLLENE_TRANSPORT_IPC) {
        if (!prepare_ipc(p, error))
            return FALSE;
    } else if (transport != CYLLENE_TRANSPORT_TCP) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "Unsupported kernel transport");
        return FALSE;
    }
    int fds[G_N_ELEMENTS(port_names)];
    for (guint i = 0; i < G_N_ELEMENTS(fds); i++)
        fds[i] = -1;
    g_auto(GStrv) argv = NULL;
    g_auto(GStrv) envp = NULL;
    gboolean ready = write_connection(p, cyllene_spec_id(spec), fds, error) &&
                     cy_spec_command(spec, p->path, &argv, &envp, &p->by_message, error);
    /* Hold all TCP reservations together, then release for the kernel to bind. */
    for (guint i = 0; i < G_N_ELEMENTS(fds); i++)
        if (fds[i] >= 0)
            close(fds[i]);
    if (!ready)
        return FALSE;

    /* Managed kernels use IOPub for cell output. Discard native stdout
     * banners, but inherit stderr for warnings and startup failures. */
    g_autofree char *parent = g_strdup_printf("%d", getpid());
    envp = g_environ_setenv(envp, "JPY_PARENT_PID", parent, TRUE);
    GSpawnFlags flags = G_SPAWN_SEARCH_PATH_FROM_ENVP | G_SPAWN_DO_NOT_REAP_CHILD |
                        G_SPAWN_STDOUT_TO_DEV_NULL;
    if (!g_spawn_async(cwd, argv, envp, flags, child_setup, NULL, &p->pid, error))
        return FALSE;
    p->pidfd = pidfd_open(p->pid, 0);
    if (p->pidfd < 0)
        return system_error(error, "Opening kernel process descriptor");
    return TRUE;
}

/* A pidfd alone doesn't reserve a numeric PGID after waitpid. Check that
 * this is still our child and group leader, and leave it waitable until
 * after signalling. Cyllene is the sole reaper of the spawned child. */
static gboolean owns_group(const CyProcess *p, siginfo_t *info)
{
    if (p->pid <= 1)
        return FALSE;
    gboolean by_fd = p->pidfd >= 0;
    for (;;) {
        if (waitid(by_fd ? P_PIDFD : P_PID, by_fd ? p->pidfd : p->pid, info,
                   WEXITED | WNOHANG | WNOWAIT) == 0)
            return (!info->si_pid || info->si_pid == p->pid) && getpgid(p->pid) == p->pid;
        if (by_fd && errno == EINVAL)  /* Linux 5.3 has pidfd_open but not P_PIDFD. */
            by_fd = FALSE;
        else if (errno != EINTR)
            return FALSE;
    }
}

gboolean cy_process_interrupt(const CyProcess *p, GError **error)
{
    siginfo_t info = {0};
    if (!owns_group(p, &info)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CLOSED, "Kernel process group unavailable");
        return FALSE;
    }
    return kill(-p->pid, SIGINT) == 0 || system_error(error, "Interrupting kernel");
}

static gboolean reap(CyProcess *p, GError **error)
{
    int status;
    pid_t result;
    do {
        result = waitpid(p->pid, &status, 0);
    } while (result < 0 && errno == EINTR);
    p->pid = 0;
    if (result < 0)
        return system_error(error, "Waiting for kernel");
    return g_spawn_check_wait_status(status, error);
}

static gboolean reap_exited(CyProcess *p, gboolean unexpected, GError **error)
{
    siginfo_t info = {0};
    if (owns_group(p, &info) && info.si_pid &&
        (unexpected || info.si_code != CLD_EXITED || info.si_status != 0))
        kill(-p->pid, SIGKILL);
    return reap(p, error);
}

void cy_process_unexpected_exit(CyProcess *p, GError **error)
{
    if (reap_exited(p, TRUE, error))
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CLOSED, "Kernel exited unexpectedly");
}

gboolean cy_process_wait_for_exit(const CyProcess *p, gint64 deadline)
{
    if (p->pidfd < 0)
        return FALSE;
    struct pollfd fd = { .fd = p->pidfd, .events = POLLIN };
    int rc;
    do {
        rc = poll(&fd, 1, cy_remaining_ms(deadline));
    } while (rc < 0 && errno == EINTR);
    return rc > 0 && (fd.revents & POLLIN);
}

static gpointer reap_later(gpointer data)
{
    CyProcess child = { .pid = GPOINTER_TO_INT(data) };
    reap(&child, NULL);
    return NULL;
}

static gboolean stop_child(CyProcess *p, gint64 deadline, GError **error)
{
    if (cy_process_wait_for_exit(p, deadline))
        return reap_exited(p, FALSE, error);

    siginfo_t info = {0};
    if ((!owns_group(p, &info) || kill(-p->pid, SIGKILL) < 0) && p->pidfd >= 0)
        pidfd_send_signal(p->pidfd, SIGKILL, NULL, 0);
    if (cy_process_wait_for_exit(p, g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND)) {
        reap(p, NULL);
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
                            "Kernel shutdown timed out; forced termination");
    } else {
        /* Even SIGKILL may be delayed by uninterruptible kernel I/O. */
        g_thread_unref(g_thread_new("cyllene-reap", reap_later, GINT_TO_POINTER(p->pid)));
        p->pid = 0;
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
                            "Kernel did not exit after SIGKILL; reaping in background");
    }
    return FALSE;
}

gboolean cy_process_close(CyProcess *p, gint64 deadline, GError **error)
{
    gboolean ok = !p->pid || stop_child(p, deadline, error);
    if (p->pidfd >= 0) {
        close(p->pidfd);
        p->pidfd = -1;
    }
    if (p->path && g_unlink(p->path) != 0 && errno != ENOENT && ok)
        ok = system_error(error, "Removing connection file");
    g_clear_pointer(&p->path, g_free);
    if (p->ipc_prefix) {
        /* Kernels may leave sockets behind even after a graceful shutdown.
         * Only remove the five expected names, never recurse into the directory. */
        for (guint i = 1; i <= G_N_ELEMENTS(port_names); i++) {
            g_autofree char *path = g_strdup_printf("%s-%u", p->ipc_prefix, i);
            if (g_unlink(path) != 0 && errno != ENOENT && ok)
                ok = system_error(error, "Removing IPC socket");
        }
        g_autofree char *dir = g_path_get_dirname(p->ipc_prefix);
        if (g_rmdir(dir) != 0 && errno != ENOENT && ok)
            ok = system_error(error, "Removing IPC directory");
        g_clear_pointer(&p->ipc_prefix, g_free);
    }
    return ok;
}
