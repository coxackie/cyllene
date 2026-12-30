#include "cell.h"

/* JSON-GLib strings end at NUL. Quote U+0000 and U+0001 with a U+0001
 * prefix, skipping literal backslashes. Unquote before comparing output. */
static char *quote_controls(const char *json)
{
    if (!strstr(json, "\\u0000") && !strstr(json, "\\u0001"))
        return NULL;
    GString *copy = g_string_new(NULL);
    const char *p;
    while ((p = strchr(json, '\\')) && p[1]) {
        g_string_append_len(copy, json, p - json);
        if (g_str_has_prefix(p, "\\u0000") || g_str_has_prefix(p, "\\u0001")) {
            g_string_append(copy, p[5] == '0' ? "\\u0001\\u0002" : "\\u0001\\u0001");
            json = p + 6;
        } else {
            g_string_append_len(copy, p, 2);
            json = p + 2;
        }
    }
    g_string_append(copy, json);
    return g_string_free(copy, FALSE);
}

JsonObject *parse_object(const char *json)
{
    g_autofree char *quoted = quote_controls(json);
    g_autoptr(JsonParser) parser = json_parser_new();
    json_parser_set_strict(parser, TRUE);
    g_autoptr(GError) error = NULL;
    if (!json_parser_load_from_data(parser, quoted ? quoted : json, -1, &error))
        fail("Invalid JSON: %s", error->message);
    JsonNode *root = json_parser_get_root(parser);
    check(root && JSON_NODE_HOLDS_OBJECT(root));
    return json_node_dup_object(root);
}

const char *field(JsonObject *object, const char *name)
{
    JsonNode *node = json_object_get_member(object, name);
    if (!node || json_node_get_value_type(node) != G_TYPE_STRING)
        fail("Missing or invalid string: %s", name);
    return json_node_get_string(node);
}

JsonObject *object_field(JsonObject *object, const char *name)
{
    JsonNode *node = json_object_get_member(object, name);
    if (!node || !JSON_NODE_HOLDS_OBJECT(node))
        fail("Missing or invalid object: %s", name);
    return json_node_get_object(node);
}

Cell *cell_new(JsonObject *event)
{
    Cell *c = g_new0(Cell, 1);
    c->session = g_strdup(field(event, "session"));
    c->request = g_strdup(field(event, "request"));
    check(*c->session && *c->request);
    c->events = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_ptr_array_unref);
    c->out = g_string_new(NULL);
    c->err = g_string_new(NULL);
    return c;
}

void cell_free(gpointer data)
{
    Cell *c = data;
    g_free(c->session);
    g_free(c->request);
    g_hash_table_unref(c->events);
    g_string_free(c->out, TRUE);
    g_string_free(c->err, TRUE);
    g_free(c);
}

static void append_text(GString *stream, const char *text)
{
    const char *p;
    while ((p = strchr(text, '\1'))) {
        g_string_append_len(stream, text, p - text);
        check(p[1] == '\1' || p[1] == '\2');
        g_string_append_c(stream, p[1] == '\1' ? '\1' : '\0');
        text = p + 2;
    }
    g_string_append(stream, text);
}

void cell_add(Cell *c, JsonObject *event)
{
    check(g_str_equal(c->session, field(event, "session")) &&
          g_str_equal(c->request, field(event, "request")));
    const char *kind = field(event, "type");
    JsonObject *content = object_field(event, "content");
    GPtrArray *events = g_hash_table_lookup(c->events, kind);
    if (!events) {
        events = g_ptr_array_new_with_free_func((GDestroyNotify)json_object_unref);
        g_hash_table_insert(c->events, g_strdup(kind), events);
    }
    g_ptr_array_add(events, json_object_ref(content));
    if (g_str_equal(kind, "status")) {
        const char *state = field(content, "execution_state");
        if (!c->busy) {
            check(g_str_equal(state, "busy"));
            c->busy = g_get_monotonic_time();
        } else {
            check(!c->idle && g_str_equal(state, "idle"));
            c->idle = g_get_monotonic_time();
        }
    } else if (g_str_equal(kind, "stream")) {
        const char *name = field(content, "name");
        if (g_str_equal(name, "stdout"))
            append_text(c->out, field(content, "text"));
        if (g_str_equal(name, "stderr"))
            append_text(c->err, field(content, "text"));
    }
}

guint count(Cell *c, const char *kind)
{
    GPtrArray *events = g_hash_table_lookup(c->events, kind);
    return events ? events->len : 0;
}

JsonObject *one(Cell *c, const char *kind)
{
    GPtrArray *events = g_hash_table_lookup(c->events, kind);
    if (!events || events->len != 1)
        fail("Expected one %s, got %u", kind, count(c, kind));
    return events->pdata[0];
}

const char *plain(Cell *c)
{
    return field(object_field(one(c, "execute_result"), "data"), "text/plain");
}

void validate(Cell *c, const char *status)
{
    check(c->busy && c->idle);
    const char *actual = field(one(c, "execute_reply"), "status");
    if (!g_str_equal(actual, status))
        fail("Expected execute_reply %s, got %s", status, actual);
}

static gboolean matches(const GString *value, const char *expected, gboolean suffix)
{
    const char *text = value->str, *end = text + value->len;
    while (text < end && g_unichar_isspace(g_utf8_get_char(text)))
        text = g_utf8_next_char(text);
    while (end > text) {
        const char *last = g_utf8_prev_char(end);
        if (!g_unichar_isspace(g_utf8_get_char(last)))
            break;
        end = last;
    }
    gsize len = end - text, n = strlen(expected);
    return (suffix ? len >= n : len == n) && !memcmp(end - n, expected, n);
}

const char *match_output(Cell *c, const char *expected, gboolean suffix)
{
    const char *kinds[] = { "execute_result", "display_data" };
    for (guint i = 0; i < G_N_ELEMENTS(kinds); i++) {
        GPtrArray *events = g_hash_table_lookup(c->events, kinds[i]);
        for (guint j = 0; events && j < events->len; j++) {
            JsonObject *data = object_field(events->pdata[j], "data");
            JsonNode *node = json_object_get_member(data, "text/plain");
            if (!node || json_node_get_value_type(node) != G_TYPE_STRING)
                continue;
            g_autoptr(GString) text = g_string_new(NULL);
            append_text(text, json_node_get_string(node));
            if (matches(text, expected, suffix))
                return kinds[i];
        }
    }
    if (count(c, "stream") && matches(c->out, expected, suffix))
        return "stream";
    fail("Expected '%s' in text/plain or stdout", expected);
}
