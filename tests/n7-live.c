#include "driver.h"

#include <errno.h>
#include <glib/gstdio.h>
#include <stdlib.h>
#include <sys/stat.h>

static void private_parent(const char *path)
{
    if (g_mkdir(path, 0700) && errno != EEXIST)
        fail("Cannot create %s: %s", path, g_strerror(errno));
    g_autofree char *resolved = realpath(path, NULL);
    if (g_strcmp0(path, resolved) || !g_file_test(path, G_FILE_TEST_IS_DIR))
        fail("Refusing redirected work directory: %s", path);
}

static char **environment(const char *root, const char *python)
{
    const char *paths[][2] = {
        { "HOME", NULL }, { "TMPDIR", NULL }, { "JUPYTER_PATH", NULL }, { "XDG_RUNTIME_DIR", NULL },
        { "IPYTHONDIR", "ipython" }, { "JUPYTER_CONFIG_DIR", "config" }, { "JUPYTER_DATA_DIR", "data" },
        { "JUPYTER_RUNTIME_DIR", "runtime" }, { "XDG_CONFIG_HOME", "config" },
        { "XDG_CACHE_HOME", "cache" }, { "XDG_DATA_HOME", "data" }
    };
    char **env = g_strdupv((char *[]) { "PATH=/bin:/usr/bin", "USER=n7", "LC_ALL=C.UTF-8", NULL });
    for (guint i = 0; i < G_N_ELEMENTS(paths); i++) {
        g_autofree char *value = g_build_filename(root, paths[i][1], NULL);
        env = g_environ_setenv(env, paths[i][0], value, TRUE);
    }
    /* The regression driver must isolate its second, message-mode spec too. */
    return g_environ_setenv(env, "CYLLENE_TEST_PYTHON", python, TRUE);
}

static char *executable(const char *path)
{
    char *resolved = realpath(path, NULL);
    if (!resolved || !g_file_test(resolved, G_FILE_TEST_IS_REGULAR) ||
        !g_file_test(resolved, G_FILE_TEST_IS_EXECUTABLE))
        fail("Not an executable: %s", path);
    return resolved;
}

static void regression(const char *work, const char *python, const char *transport, char **paths)
{
    g_autofree char *self = g_file_read_link("/proc/self/exe", NULL);
    check(self);
    g_autofree char *dir = g_path_get_dirname(self);
    g_autofree char *path = g_build_filename(dir, "live", NULL);
    g_autofree char *live = executable(path);
    g_autofree char *cli = executable(paths[0]), *api = executable(paths[1]);
    g_autofree char *editor = executable(paths[2]), *comm = executable(paths[3]);
    const char *root = temporary(work);
    python_spec(root, "python3", "signal", python, TRUE);
    g_auto(GStrv) env = environment(root, python);
    run_private(ARGS(live, cli, "python", "--transport", transport, "--api", api, "--editor", editor),
                env, root, 300);
    run_private(ARGS(live, cli, "python", "--transport", transport, "--comm", comm), env, root, 180);
    check_private_tree(root);
    remove_temporary(root);
}

static void trial(const char *work, const char *python, const char *binary, const char *mode)
{
    const char *root = temporary(work);
    g_autofree char *uuid = g_uuid_string_random();
    g_autofree char *name = g_strconcat("cy-n7-", uuid, NULL);
    python_spec(root, name, mode, python, TRUE);
    g_auto(GStrv) env = environment(root, python);
    run_private(ARGS(binary, name, mode), env, root, 45);
    check_private_tree(root);
    remove_temporary(root);
}

int main(int argc, char **argv)
{
    driver_init();
    umask(0077);
    gboolean n7 = argc == 3 && g_str_equal(argv[1], "--live-python3");
    if (!n7 && !(argc == 7 && g_str_equal(argv[1], "--regression") && valid_transport(argv[2]))) {
        g_printerr("Use make live-n7 or make live-python-isolated [TRANSPORT=tcp|ipc]\n");
        return 2;
    }
    g_autofree char *python = g_find_program_in_path("python3");
    if (!python || !g_path_is_absolute(python))
        fail("A trusted python3 with ipykernel is required");
    g_autofree char *build = g_canonicalize_filename("build", NULL);
    g_autofree char *work = g_build_filename(build, "n7", NULL);
    private_parent(build);
    private_parent(work);
    if (n7) {
        g_autofree char *binary = executable(argv[2]);
        trial(work, python, binary, "signal");
        trial(work, python, binary, "message");
    } else {
        regression(work, python, argv[2], argv + 3);
    }
    return 0;
}
