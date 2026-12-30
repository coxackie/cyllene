#include "editor.h"

#include <string.h>

CyQuery *cy_query_create(CyQueryKind kind, guint timeout_ms)
{
    CyQuery *query = g_new0(CyQuery, 1);
    query->kind = kind;
    query->deadline = g_get_monotonic_time() + (gint64)(timeout_ms ? timeout_ms : 10000) * 1000;
    query->id = g_uuid_string_random();
    return query;
}

CyQuery *cy_query_new(CyQueryKind kind, const CylleneEditorRequest *request, guint detail)
{
    CyQuery *query = cy_query_create(kind, request ? request->timeout_ms : 0);
    query->detail = detail;
    if (request) {
        query->snapshot = *request;
        query->snapshot.code = g_strdup(request->code);
        query->snapshot.cell_id = g_strdup(request->cell_id);
    }

    return query;
}

static void clear_snapshot(CylleneEditorRequest *snapshot)
{
    g_free((gpointer)snapshot->code);
    g_free((gpointer)snapshot->cell_id);
}

void cy_query_free(CyQuery *query)
{
    if (query->kind == CY_HISTORY)
        g_free((gpointer)query->history.pattern);
    else
        clear_snapshot(&query->snapshot);
    g_clear_object(&query->dismiss);
    g_free(query->id);
    g_free(query);
}

static void clear_reply(CylleneEditorReply *reply)
{
    clear_snapshot(&reply->snapshot);
    g_free((gpointer)reply->session);
    g_free((gpointer)reply->request);
    g_free((gpointer)reply->content_json);
    json_object_unref(reply->message_metadata);
    json_object_unref(reply->content);
}

void cyllene_completion_free(CylleneCompletion *result)
{
    if (!result)
        return;
    g_free((gpointer)result->matches);
    clear_reply(&result->reply);
    g_free(result);
}

void cyllene_inspection_free(CylleneInspection *result)
{
    if (!result)
        return;
    clear_reply(&result->reply);
    g_free(result);
}

void cyllene_completeness_free(CylleneCompleteness *result)
{
    if (!result)
        return;
    clear_reply(&result->reply);
    g_free(result);
}

static const struct {
    const char *request, *reply;
    GDestroyNotify destroy;
} operations[] = {
    [CY_COMPLETE] = { "complete_request", "complete_reply", (GDestroyNotify)cyllene_completion_free },
    [CY_INSPECT] = { "inspect_request", "inspect_reply", (GDestroyNotify)cyllene_inspection_free },
    [CY_IS_COMPLETE] = { "is_complete_request", "is_complete_reply", (GDestroyNotify)cyllene_completeness_free },
};

GDestroyNotify cy_query_destroy_notify(CyQueryKind kind)
{
    return operations[kind].destroy;
}

static JsonObject *object_field(JsonObject *content, const char *key)
{
    JsonNode *node = json_object_get_member(content, key);
    return node && JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
}

static gint64 offset(JsonObject *content, const char *key)
{
    JsonNode *node = json_object_get_member(content, key);
    return node && json_node_get_value_type(node) == G_TYPE_INT64 ? json_node_get_int(node) : -1;
}

static CylleneCompletion *completion(JsonObject *content, glong length)
{
    gint64 start = offset(content, "cursor_start"), end = offset(content, "cursor_end");
    JsonNode *node = json_object_get_member(content, "matches");
    JsonObject *metadata = object_field(content, "metadata");
    if (start < 0 || end < start || end > length || !node || !JSON_NODE_HOLDS_ARRAY(node) || !metadata)
        return NULL;
    JsonArray *array = json_node_get_array(node);
    gsize n = json_array_get_length(array);
    g_autofree const char **matches = g_new0(const char *, n + 1);
    for (gsize i = 0; i < n; i++) {
        JsonNode *item = json_array_get_element(array, i);
        if (json_node_get_value_type(item) != G_TYPE_STRING)
            return NULL;
        matches[i] = json_node_get_string(item);
        if (!g_utf8_validate(matches[i], -1, NULL))
            return NULL;
    }
    CylleneCompletion *result = g_new0(CylleneCompletion, 1);
    result->cursor_start = start;
    result->cursor_end = end;
    result->matches = g_steal_pointer(&matches);
    result->metadata = metadata;
    return result;
}

static CylleneInspection *inspection(JsonObject *content)
{
    JsonNode *found = json_object_get_member(content, "found");
    JsonObject *data = object_field(content, "data");
    JsonObject *metadata = object_field(content, "metadata");
    if (!found || json_node_get_value_type(found) != G_TYPE_BOOLEAN || !data || !metadata)
        return NULL;
    CylleneInspection *result = g_new0(CylleneInspection, 1);
    result->found = json_node_get_boolean(found);
    result->data = data;
    result->metadata = metadata;
    return result;
}

static CylleneCompleteness *completeness(JsonObject *content, const char *status)
{
    static const char *const names[] = { "complete", "incomplete", "invalid", "unknown" };
    for (guint i = 0; i < G_N_ELEMENTS(names); i++) {
        if (g_strcmp0(status, names[i]) != 0)
            continue;
        CylleneCompleteness *result = g_new0(CylleneCompleteness, 1);
        result->status = i;
        const char *indent = cy_string(content, "indent");
        if (i == CYLLENE_INCOMPLETE && indent && !indent[strspn(indent, " \t")])
            result->indent = indent;
        return result;
    }
    return NULL;
}

gpointer cy_query_run(CylleneKernel *kernel, CyQuery *query, GCancellable *cancel, GError **error)
{
    const CylleneEditorRequest *s = &query->snapshot;
    glong length = s->code && g_utf8_validate(s->code, -1, NULL) ? g_utf8_strlen(s->code, -1) : -1;
    if (length < 0 || MAX(s->cursor_pos, s->anchor) > (gsize)length || query->detail > 1) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "Invalid editor UTF-8, character offset or detail level");
        return NULL;
    }
    CyQueryKind kind = query->kind;
    g_autoptr(JsonObject) content = json_object_new();
    json_object_set_string_member(content, "code", s->code);
    if (kind != CY_IS_COMPLETE)
        json_object_set_int_member(content, "cursor_pos", s->cursor_pos);
    if (kind == CY_INSPECT)
        json_object_set_int_member(content, "detail_level", query->detail);
    g_autofree char *body = cy_object_json(content);
    g_auto(CyMessage) message = {0};
    if (!cy_kernel_query(kernel, query, operations[kind].request, operations[kind].reply,
                         body, &message, cancel, error))
        return NULL;

    const char *status = cy_string(message.content, "status");
    if (g_strcmp0(status, "error") == 0 || g_strcmp0(status, "abort") == 0 ||
        g_strcmp0(status, "aborted") == 0) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "Kernel rejected %s", operations[kind].request);
        return NULL;
    }
    /* Each typed result starts with the common reply. Nested strings and
     * objects borrow from its sealed content, never from the worker or kernel. */
    gpointer result = NULL;
    if (message.metadata && status) {
        if (kind == CY_IS_COMPLETE)
            result = completeness(message.content, status);
        else if (g_str_equal(status, "ok")) {
            if (kind == CY_COMPLETE)
                result = completion(message.content, length);
            else
                result = inspection(message.content);
        }
    }
    if (!result) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Malformed %s", operations[kind].reply);
        return NULL;
    }
    json_object_seal(message.content);
    json_object_seal(message.metadata);
    CylleneEditorReply *reply = result;
    *reply = (CylleneEditorReply){
        .snapshot = query->snapshot,
        .session = g_strdup(cy_string(message.parent, "session")),
        .request = g_steal_pointer(&query->id),
        .message_metadata = g_steal_pointer(&message.metadata),
        .content = g_steal_pointer(&message.content),
        .content_json = g_steal_pointer(&message.content_json),
    };
    query->snapshot = (CylleneEditorRequest){0};
    return result;
}

CylleneCompletion *cyllene_kernel_complete(CylleneKernel *kernel, const CylleneEditorRequest *request,
                                           GCancellable *cancellable, GError **error)
{
    g_autoptr(CyQuery) query = cy_query_new(CY_COMPLETE, request, 0);
    return cy_query_run(kernel, query, cancellable, error);
}

CylleneInspection *cyllene_kernel_inspect(CylleneKernel *kernel, const CylleneEditorRequest *request,
                                         guint detail_level, GCancellable *cancellable, GError **error)
{
    g_autoptr(CyQuery) query = cy_query_new(CY_INSPECT, request, detail_level);
    return cy_query_run(kernel, query, cancellable, error);
}

CylleneCompleteness *cyllene_kernel_is_complete(CylleneKernel *kernel, const CylleneEditorRequest *request,
                                                GCancellable *cancellable, GError **error)
{
    g_autoptr(CyQuery) query = cy_query_new(CY_IS_COMPLETE, request, 0);
    return cy_query_run(kernel, query, cancellable, error);
}
