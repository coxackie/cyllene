#include "spec.h"

#include <string.h>

struct _CylleneSpec {
    char *id;
    char *resource_dir;
    JsonObject *definition;
};

static void spec_clear(gpointer data)
{
    CylleneSpec *spec = data;
    g_free(spec->id);
    g_free(spec->resource_dir);
    json_object_unref(spec->definition);
}

CylleneSpec *cy_spec_ref(const CylleneSpec *spec)
{
    return g_atomic_rc_box_acquire((CylleneSpec *)spec);
}

void cy_spec_unref(gpointer spec)
{
    g_atomic_rc_box_release_full(spec, spec_clear);
}

static JsonNode *member(JsonObject *object, const char *name)
{
    JsonNode *node = json_object_get_member(object, name);
    return node && !JSON_NODE_HOLDS_NULL(node) ? node : NULL;
}

static const char *string_value(JsonNode *node)
{
    return node && json_node_get_value_type(node) == G_TYPE_STRING
        ? json_node_get_string(node) : NULL;
}

const char *cyllene_spec_id(const CylleneSpec *spec)
{
    return spec->id;
}

const char *cyllene_spec_display_name(const CylleneSpec *spec)
{
    return string_value(member(spec->definition, "display_name"));
}

const char *cyllene_spec_language(const CylleneSpec *spec)
{
    return string_value(member(spec->definition, "language"));
}

static gboolean valid_definition(JsonObject *object)
{
    JsonNode *args = member(object, "argv");
    JsonNode *mode = member(object, "interrupt_mode");
    if (!string_value(member(object, "display_name")) ||
        !string_value(member(object, "language")) ||
        !args || !JSON_NODE_HOLDS_ARRAY(args) || (mode && !string_value(mode)))
        return FALSE;

    JsonArray *argv = json_node_get_array(args);
    if (json_array_get_length(argv) == 0)
        return FALSE;
    for (guint i = 0; i < json_array_get_length(argv); i++) {
        const char *arg = string_value(json_array_get_element(argv, i));
        if (!arg || (i == 0 && !*arg))
            return FALSE;
    }

    JsonNode *env = member(object, "env");
    if (!env)
        return TRUE;
    if (!JSON_NODE_HOLDS_OBJECT(env))
        return FALSE;

    JsonObjectIter iter;
    const char *name;
    JsonNode *value;
    json_object_iter_init(&iter, json_node_get_object(env));
    while (json_object_iter_next(&iter, &name, &value)) {
        if (!*name || strchr(name, '=') || !string_value(value))
            return FALSE;
    }
    return TRUE;
}

static CylleneSpec *read_spec(const char *kernels_dir, const char *id)
{
    g_autofree char *dir = g_build_filename(kernels_dir, id, NULL);
    g_autofree char *path = g_build_filename(dir, "kernel.json", NULL);
    g_autoptr(JsonParser) parser = json_parser_new();
    if (!g_file_test(path, G_FILE_TEST_IS_REGULAR) ||
        !json_parser_load_from_file(parser, path, NULL))
        return NULL;

    JsonNode *root = json_parser_get_root(parser);
    if (!root || !JSON_NODE_HOLDS_OBJECT(root) || !valid_definition(json_node_get_object(root)))
        return NULL;

    CylleneSpec *spec = g_atomic_rc_box_new(CylleneSpec);
    spec->id = g_strdup(id);
    spec->resource_dir = g_canonicalize_filename(dir, NULL);
    spec->definition = json_node_dup_object(root);
    json_object_seal(spec->definition);
    return spec;
}

static void discover_in(GPtrArray *specs, GHashTable *seen, const char *data_dir)
{
    g_autofree char *kernels = g_build_filename(data_dir, "kernels", NULL);
    g_autoptr(GDir) dir = g_dir_open(kernels, 0, NULL);
    if (!dir)
        return;

    const char *id;
    while ((id = g_dir_read_name(dir))) {
        if (g_hash_table_contains(seen, id))
            continue;
        CylleneSpec *spec = read_spec(kernels, id);
        if (spec) {
            g_hash_table_add(seen, spec->id);
            g_ptr_array_add(specs, spec);
        }
    }
}

static gint compare_specs(gconstpointer a, gconstpointer b)
{
    const CylleneSpec *left = a;
    const CylleneSpec *right = b;
    return strcmp(left->id, right->id);
}

GPtrArray *cyllene_discover(void)
{
    GPtrArray *specs = g_ptr_array_new_with_free_func(cy_spec_unref);
    g_autoptr(GHashTable) seen = g_hash_table_new(g_str_hash, g_str_equal);
    const char *path = g_getenv("JUPYTER_PATH");
    if (path) {
        g_auto(GStrv) dirs = g_strsplit(path, G_SEARCHPATH_SEPARATOR_S, -1);
        for (guint i = 0; dirs[i]; i++) {
            if (*dirs[i])
                discover_in(specs, seen, dirs[i]);
        }
    }

    const char *user_dir = g_getenv("JUPYTER_DATA_DIR");
    g_autofree char *fallback = NULL;
    if (!user_dir || !*user_dir) {
        fallback = g_build_filename(g_get_user_data_dir(), "jupyter", NULL);
        user_dir = fallback;
    }
    discover_in(specs, seen, user_dir);
    discover_in(specs, seen, "/usr/local/share/jupyter");
    discover_in(specs, seen, "/usr/share/jupyter");
    g_ptr_array_sort_values(specs, compare_specs);
    return specs;
}

static char *expand_arg(const char *arg, const char *resource_dir,
                        const char *connection_file, gboolean *found)
{
    GString *result = g_string_new(NULL);
    while (*arg) {
        if (connection_file && g_str_has_prefix(arg, "{connection_file}")) {
            g_string_append(result, connection_file);
            arg += strlen("{connection_file}");
            *found = TRUE;
        } else if (g_str_has_prefix(arg, "{resource_dir}")) {
            g_string_append(result, resource_dir);
            arg += strlen("{resource_dir}");
        } else {
            g_string_append_c(result, *arg++);
        }
    }
    return g_string_free(result, FALSE);
}

static char *expand_env(const char *value)
{
    GString *result = g_string_new(NULL);
    const char *start;
    while ((start = strstr(value, "${"))) {
        const char *end = strchr(start + 2, '}');
        if (!end)
            break;
        g_string_append_len(result, value, start - value);
        g_autofree char *name = g_strndup(start + 2, end - (start + 2));
        // Read the parent environment so overrides never depend on JSON member order.
        const char *replacement = g_getenv(name);
        if (replacement)
            g_string_append(result, replacement);
        else
            g_string_append_len(result, start, end - start + 1);
        value = end + 1;
    }
    g_string_append(result, value);
    return g_string_free(result, FALSE);
}

gboolean cy_spec_command(const CylleneSpec *spec, const char *connection_file,
                         char ***argv, char ***envp, gboolean *by_message,
                         GError **error)
{
    *argv = NULL;
    *envp = NULL;
    *by_message = FALSE;
    const char *mode = string_value(member(spec->definition, "interrupt_mode"));
    if (mode && !g_str_equal(mode, "signal") && !g_str_equal(mode, "message")) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                            "Unsupported kernelspec interrupt mode");
        return FALSE;
    }

    JsonArray *args = json_object_get_array_member(spec->definition, "argv");
    guint count = json_array_get_length(args);
    g_auto(GStrv) command = g_new0(char *, count + 1);
    gboolean found = FALSE;
    for (guint i = 0; i < count; i++) {
        const char *arg = json_array_get_string_element(args, i);
        command[i] = expand_arg(arg, spec->resource_dir, i ? connection_file : NULL, &found);
    }
    if (!found) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                            "Kernelspec is missing {connection_file}");
        return FALSE;
    }

    char **environment = g_get_environ();
    JsonNode *env = member(spec->definition, "env");
    if (env) {
        JsonObjectIter iter;
        const char *name;
        JsonNode *value;
        json_object_iter_init(&iter, json_node_get_object(env));
        while (json_object_iter_next(&iter, &name, &value)) {
            g_autofree char *expanded = expand_env(json_node_get_string(value));
            environment = g_environ_setenv(environment, name, expanded, TRUE);
        }
    }

    *argv = g_steal_pointer(&command);
    *envp = environment;
    *by_message = g_strcmp0(mode, "message") == 0;
    return TRUE;
}
