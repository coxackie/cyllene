#include "editor.h"
#include "kernel.h"

#include <string.h>

#define MAX_ROWS 100
#define MAX_PATTERN 4096

struct _CylleneHistory {
    char *session, *request;
    guint64 token;
    guint count;
    CylleneHistoryRow rows[];
};

const char *cyllene_history_session(const CylleneHistory *history) { return history->session; }
const char *cyllene_history_request(const CylleneHistory *history) { return history->request; }
guint64 cyllene_history_token(const CylleneHistory *history) { return history->token; }
guint cyllene_history_count(const CylleneHistory *history) { return history->count; }

const CylleneHistoryRow *cyllene_history_row(const CylleneHistory *history, guint index)
{
    return index < history->count ? &history->rows[index] : NULL;
}

void cyllene_history_free(CylleneHistory *history)
{
    if (!history)
        return;
    for (guint i = 0; i < history->count; i++) {
        g_free((gpointer)history->rows[i].input);
        g_clear_pointer(&history->rows[i].output, json_node_unref);
    }
    g_free(history->session);
    g_free(history->request);
    g_free(history);
}

CyQuery *cy_history_query_new(const CylleneHistoryRequest *r, GError **error)
{
    if (!r || r->struct_size < sizeof *r)
        goto invalid;
    switch (r->access) {
    case CYLLENE_HISTORY_SEARCH:
        if (!r->pattern || strnlen(r->pattern, MAX_PATTERN + 1) > MAX_PATTERN ||
            !g_utf8_validate(r->pattern, -1, NULL))
            goto invalid;
        G_GNUC_FALLTHROUGH;
    case CYLLENE_HISTORY_TAIL:
        if (!r->n || r->n > MAX_ROWS)
            goto invalid;
        break;
    case CYLLENE_HISTORY_RANGE:
        if (r->start < 0 || r->stop <= r->start || r->stop - r->start > MAX_ROWS)
            goto invalid;
        break;
    default:
        goto invalid;
    }
    CyQuery *query = cy_query_create(CY_HISTORY, r->timeout_ms);
    query->history = *r;
    query->history.pattern = r->access == CYLLENE_HISTORY_SEARCH ? g_strdup(r->pattern) : NULL;
    return query;

invalid:
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Invalid history request");
    return NULL;
}

static char *history_content(const CylleneHistoryRequest *r)
{
    static const char *const modes[] = { "tail", "range", "search" };
    g_autoptr(JsonObject) content = json_object_new();
    json_object_set_string_member(content, "hist_access_type", modes[r->access]);
    json_object_set_boolean_member(content, "raw", r->raw);
    json_object_set_boolean_member(content, "output", r->output);
    if (r->access == CYLLENE_HISTORY_RANGE) {
        json_object_set_int_member(content, "session", r->session);
        json_object_set_int_member(content, "start", r->start);
        json_object_set_int_member(content, "stop", r->stop);
    } else {
        json_object_set_int_member(content, "n", r->n);
        if (r->access == CYLLENE_HISTORY_SEARCH) {
            json_object_set_string_member(content, "pattern", r->pattern);
            json_object_set_boolean_member(content, "unique", r->unique);
        }
    }
    return cy_object_json(content);
}

static gboolean parse_row(CylleneHistoryRow *row, JsonNode *node, gboolean output)
{
    if (!JSON_NODE_HOLDS_ARRAY(node))
        return FALSE;
    JsonArray *items = json_node_get_array(node);
    if (json_array_get_length(items) != 3)
        return FALSE;
    JsonNode *session = json_array_get_element(items, 0);
    JsonNode *line = json_array_get_element(items, 1);
    JsonNode *input = json_array_get_element(items, 2);
    if (json_node_get_value_type(session) != G_TYPE_INT64 || json_node_get_value_type(line) != G_TYPE_INT64)
        return FALSE;
    if (output) {
        if (!JSON_NODE_HOLDS_ARRAY(input))
            return FALSE;
        JsonArray *pair = json_node_get_array(input);
        if (json_array_get_length(pair) != 2)
            return FALSE;
        input = json_array_get_element(pair, 0);
        JsonNode *value = json_array_get_element(pair, 1);
        if (!JSON_NODE_HOLDS_NULL(value) && (json_node_get_value_type(value) != G_TYPE_STRING ||
                                            !g_utf8_validate(json_node_get_string(value), -1, NULL)))
            return FALSE;
        row->output = json_node_copy(value);
        json_node_seal(row->output);
    }
    if (json_node_get_value_type(input) != G_TYPE_STRING || !g_utf8_validate(json_node_get_string(input), -1, NULL))
        return FALSE;
    row->session = json_node_get_int(session);
    row->line = json_node_get_int(line);
    row->input = json_node_dup_string(input);
    return TRUE;
}

CylleneHistory *cy_history_run(CylleneKernel *kernel, CyQuery *query, GCancellable *cancel, GError **error)
{
    const CylleneHistoryRequest *r = &query->history;
    g_autofree char *body = history_content(r);
    g_auto(CyMessage) m = {0};
    g_autoptr(CylleneHistory) result = NULL;
    if (!cy_kernel_query(kernel, query, "history_request", "history_reply", body, &m, cancel, error))
        return NULL;
    const char *status = cy_string(m.content, "status");
    if (!m.metadata || !status || m.n_buffers || m.size > CY_MAX_HISTORY_BYTES)
        goto malformed;
    if (g_str_equal(status, "error") || g_str_equal(status, "abort") || g_str_equal(status, "aborted")) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, "Kernel rejected history request");
        return NULL;
    }
    JsonNode *node = json_object_get_member(m.content, "history");
    if (!g_str_equal(status, "ok") || !node || !JSON_NODE_HOLDS_ARRAY(node))
        goto malformed;
    JsonArray *rows = json_node_get_array(node);
    guint count = json_array_get_length(rows);
    if (count > MAX_ROWS || count > (r->access == CYLLENE_HISTORY_RANGE ? r->stop - r->start : r->n))
        goto malformed;
    result = g_malloc0(sizeof *result + count * sizeof *result->rows);
    result->count = count;
    for (guint i = 0; i < count; i++)
        if (!parse_row(&result->rows[i], json_array_get_element(rows, i), r->output))
            goto malformed;
    result->session = g_strdup(cy_string(m.parent, "session"));
    result->request = g_steal_pointer(&query->id);
    result->token = r->token;
    cy_kernel_observe(kernel, CYLLENE_OBSERVED_HISTORY_TAIL << r->access);
    return g_steal_pointer(&result);

malformed:
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Malformed history_reply");
    return NULL;
}

CylleneHistory *cyllene_kernel_history(CylleneKernel *kernel, const CylleneHistoryRequest *request,
                                       GCancellable *cancellable, GError **error)
{
    g_autoptr(CyQuery) query = cy_history_query_new(request, error);
    return query ? cy_history_run(kernel, query, cancellable, error) : NULL;
}
