#include "wire.h"

#include <errno.h>
#include <string.h>
#include <zmq.h>

#define DELIMITER "<IDS|MSG>"

const char *cy_string(JsonObject *obj, const char *name)
{
    JsonNode *node = obj ? json_object_get_member(obj, name) : NULL;
    return node && json_node_get_value_type(node) == G_TYPE_STRING
        ? json_node_get_string(node) : NULL;
}

char *cy_object_json(JsonObject *obj)
{
    g_autoptr(JsonNode) node = json_node_new(JSON_NODE_OBJECT);
    json_node_set_object(node, obj);
    return json_to_string(node, FALSE);
}

static gboolean wire_error(GError **error, const char *operation)
{
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s: %s", operation,
                zmq_strerror(zmq_errno()));
    return FALSE;
}

gboolean cy_wire_open(CyWire *wire, const CyProcess *process, GError **error)
{
    wire->session = g_uuid_string_random();
    wire->key = process->key;
    wire->context = zmq_ctx_new();
    if (!wire->context)
        return wire_error(error, "Creating ZeroMQ context");

    for (guint i = 0; i < CY_N_CHANNELS; i++) {
        void *socket = zmq_socket(wire->context, i == CY_IOPUB ? ZMQ_SUB : ZMQ_DEALER);
        wire->sockets[i] = socket;
        const int linger = 0;
        /* We connect before the local kernel binds. Retry the subscription
         * more often: the shell can queue a request, but IOPub can't replay idle. */
        const int reconnect_ms = i == CY_IOPUB ? 10 : 25;
        const gint64 limit = CY_MAX_BYTES;
        if (!socket || zmq_setsockopt(socket, ZMQ_LINGER, &linger, sizeof(linger)) < 0 ||
            zmq_setsockopt(socket, ZMQ_RECONNECT_IVL, &reconnect_ms, sizeof(reconnect_ms)) < 0 ||
            zmq_setsockopt(socket, ZMQ_MAXMSGSIZE, &limit, sizeof(limit)) < 0)
            return wire_error(error, "Creating kernel socket");
        if (i == CY_IOPUB) {
            if (zmq_setsockopt(socket, ZMQ_SUBSCRIBE, "", 0) < 0)
                return wire_error(error, "Subscribing to IOPub");
        } else if (zmq_setsockopt(socket, ZMQ_ROUTING_ID, wire->session, strlen(wire->session)) < 0) {
            return wire_error(error, "Setting kernel socket identity");
        }
        if (i == CY_STDIN) {
            /* Never queue a sensitive reply for a future connection. */
            const int immediate = 1, incoming = 16, outgoing = 1;
            if (zmq_setsockopt(socket, ZMQ_IMMEDIATE, &immediate, sizeof immediate) < 0 ||
                zmq_setsockopt(socket, ZMQ_RCVHWM, &incoming, sizeof incoming) < 0 ||
                zmq_setsockopt(socket, ZMQ_SNDHWM, &outgoing, sizeof outgoing) < 0)
                return wire_error(error, "Preparing kernel stdin");
        }
        g_autofree char *endpoint = process->ipc_prefix
            ? g_strdup_printf("ipc://%s-%u", process->ipc_prefix, process->ports[i])
            : g_strdup_printf("tcp://127.0.0.1:%u", process->ports[i]);
        if (zmq_connect(socket, endpoint) < 0)
            return wire_error(error, "Connecting kernel socket");
    }
    return TRUE;
}

void cy_wire_close(CyWire *wire)
{
    for (guint i = 0; i < CY_N_CHANNELS; i++)
        if (wire->sockets[i])
            zmq_close(wire->sockets[i]);
    if (wire->context)
        while (zmq_ctx_term(wire->context) < 0 && zmq_errno() == EINTR) {}
    g_free(wire->session);
    *wire = (CyWire){0};
}

static char *make_header(const char *session, const char *id, const char *type)
{
    g_autoptr(GDateTime) now = g_date_time_new_now_utc();
    g_autofree char *date = g_date_time_format_iso8601(now);
    g_autoptr(JsonObject) obj = json_object_new();
    json_object_set_string_member(obj, "msg_id", id);
    json_object_set_string_member(obj, "session", session);
    json_object_set_string_member(obj, "username", "cyllene");
    json_object_set_string_member(obj, "date", date);
    json_object_set_string_member(obj, "msg_type", type);
    json_object_set_string_member(obj, "version", "5.3");
    return cy_object_json(obj);
}

gboolean cy_wire_send(CyWire *wire, CyChannel channel, const char *id,
                      const char *type, const char *content, GError **error)
{
    return cy_wire_send_full(wire, channel, id, type, "{}", content, "{}", NULL, 0, error);
}

gboolean cy_wire_send_full(CyWire *wire, CyChannel channel, const char *id, const char *type,
                           const char *parent, const char *content, const char *metadata, GBytes *const *buffers,
                           gsize n_buffers, GError **error)
{
    g_autofree char *header = make_header(wire->session, id, type);
    const char *frames[] = { DELIMITER, NULL, header, parent, metadata, content };
    g_autoptr(GHmac) mac = g_hmac_new(G_CHECKSUM_SHA256, (const guchar *)wire->key,
                                      strlen(wire->key));
    for (guint i = 2; i < G_N_ELEMENTS(frames); i++)
        g_hmac_update(mac, (const guchar *)frames[i], strlen(frames[i]));
    frames[1] = g_hmac_get_string(mac);

    gsize count = G_N_ELEMENTS(frames) + n_buffers;
    for (gsize i = 0; i < count; i++) {
        int flags = ZMQ_DONTWAIT | (i + 1 < count ? ZMQ_SNDMORE : 0);
        gsize size;
        const void *bytes;
        if (i < G_N_ELEMENTS(frames)) {
            bytes = frames[i];
            size = strlen(frames[i]);
        } else {
            bytes = g_bytes_get_data(buffers[i - G_N_ELEMENTS(frames)], &size);
        }
        int rc;
        do {
            rc = zmq_send(wire->sockets[channel], bytes, size, flags);
        } while (rc < 0 && zmq_errno() == EINTR);
        if (rc < 0)
            return wire_error(error, "Sending kernel request");
    }
    return TRUE;
}

/* JSON-GLib normally keeps only the last instance of a key. In particular,
 * never display a prompt with two contradictory password instructions. */
static void count_member(JsonParser *parser, JsonObject *object, const char *name, gpointer data)
{
    (void)parser;
    (void)name;
    GHashTable *counts = data;
    guint count = GPOINTER_TO_UINT(g_hash_table_lookup(counts, object));
    g_hash_table_insert(counts, object, GUINT_TO_POINTER(count + 1));
}

static JsonObject *parse_object(const char *data, gboolean unique)
{
    g_autoptr(JsonParser) parser = json_parser_new();
    g_autoptr(GHashTable) counts = NULL;
    if (unique) {
        counts = g_hash_table_new(g_direct_hash, g_direct_equal);
        g_signal_connect(parser, "object-member", G_CALLBACK(count_member), counts);
    }
    json_parser_set_strict(parser, TRUE);
    if (!json_parser_load_from_data(parser, data, -1, NULL))
        return NULL;
    JsonNode *node = json_parser_get_root(parser);
    if (!node || !JSON_NODE_HOLDS_OBJECT(node))
        return NULL;
    JsonObject *object = json_node_get_object(node);
    if (unique && GPOINTER_TO_UINT(g_hash_table_lookup(counts, object)) != json_object_get_size(object))
        return NULL;
    return json_object_ref(object);
}

JsonObject *cy_parse_object(const char *data)
{
    return parse_object(data, FALSE);
}

void cy_message_clear(CyMessage *message)
{
    g_clear_pointer(&message->header, json_object_unref);
    g_clear_pointer(&message->parent, json_object_unref);
    g_clear_pointer(&message->metadata, json_object_unref);
    g_clear_pointer(&message->content, json_object_unref);
    g_clear_pointer(&message->header_json, g_free);
    g_clear_pointer(&message->parent_json, g_free);
    g_clear_pointer(&message->metadata_json, g_free);
    g_clear_pointer(&message->content_json, g_free);
    for (gsize i = 0; i < message->n_buffers; i++)
        g_bytes_unref(message->buffers[i]);
    g_clear_pointer(&message->buffers, g_free);
    message->n_buffers = 0;
}

static gboolean signature_matches(const char *actual, const char *expected)
{
    if (strlen(actual) != 64)
        return FALSE;
    volatile unsigned diff = 0;
    for (guint i = 0; i < 64; i++)
        diff |= actual[i] ^ expected[i];
    return diff == 0;
}

/* JSON-GLib strings can silently end at U+0000, and out-of-range integer
 * literals may saturate. Check the original spelling before using typed data.
 * Skip escaped backslashes (a literal \\u0000 is ordinary text). */
static gboolean lossless_json(const char *text, gboolean integers)
{
    gboolean quoted = FALSE;
    for (const char *p = text; *p; p++) {
        if (*p == '"') {
            quoted = !quoted;
        } else if (quoted && *p == '\\') {
            if (!p[1] || !strchr("\"\\/bfnrtu", p[1]) || g_str_has_prefix(p + 1, "u0000"))
                return FALSE;
            p++;
        } else if (!quoted && integers && (*p == '-' || g_ascii_isdigit(*p))) {
            char *end;
            errno = 0;
            g_ascii_strtoll(p, &end, 10);
            if (end == p || (errno == ERANGE && !(*end && strchr(".eE", *end))))
                return FALSE;
            p += strspn(p, "-+0123456789.eE") - 1;
        }
    }
    return g_utf8_validate(text, -1, NULL);
}

/* Only decision fields and editor insertions must survive conversion to C
 * strings. On the rare escaped-NUL path compare those fields with a second
 * parse where each real NUL is visible. This also handles escaped field names
 * without treating NULs in nested MIME, metadata or extensions as errors. */
static gboolean intact_fields(const CyMessage *m, const char *type)
{
    if (!strstr(m->content_json, "\\u0000"))
        return TRUE;
    g_autofree char *copy = g_strdup(m->content_json);
    for (char *p = strchr(copy, '\\'); p; p = strchr(p + 2, '\\'))
        if (g_str_has_prefix(p, "\\u0000"))
            memcpy(p + 2, "2400", 4);
    g_autoptr(JsonObject) visible = cy_parse_object(copy);
    const char *key = g_str_equal(type, "status") ? "execution_state" : "status";
    if (!visible || g_strcmp0(cy_string(visible, key), cy_string(m->content, key)))
        return FALSE;
    if (g_str_equal(type, "is_complete_reply"))
        return !g_strcmp0(cy_string(visible, "indent"), cy_string(m->content, "indent"));
    if (g_str_equal(type, "complete_reply")) {
        const char *fields[] = { "matches", "cursor_start", "cursor_end" };
        for (guint i = 0; i < G_N_ELEMENTS(fields); i++) {
            JsonNode *a = json_object_get_member(m->content, fields[i]);
            JsonNode *b = json_object_get_member(visible, fields[i]);
            /* A truncated key can shadow a different or non-integer offset. */
            if (a != b && (!a || !b || json_node_get_value_type(a) != json_node_get_value_type(b) ||
                           !json_node_equal(a, b)))
                return FALSE;
        }
    }
    return TRUE;
}

gboolean cy_wire_receive(CyWire *wire, CyChannel channel, CyMessage *message, GError **error)
{
    /* Routing identities precede the delimiter. Only the four original JSON
     * frames are signed, not their parsed values or any trailing buffers. */
    g_auto(GStrv) frames = g_new0(char *, 6);
    gsize sizes[5] = {0};
    int index = -1;
    gboolean more;
    guint parts = 0;
    g_autoptr(GPtrArray) buffers = NULL;
    do {
        zmq_msg_t part;
        zmq_msg_init(&part);
        int n;
        do {
            n = zmq_msg_recv(&part, wire->sockets[channel], ZMQ_DONTWAIT);
        } while (n < 0 && zmq_errno() == EINTR);
        if (n < 0) {
            wire_error(error, "Reading kernel message");
            zmq_msg_close(&part);
            return FALSE;
        }
        const char *data = zmq_msg_data(&part);
        /* Stop allocating on rejection but always consume the whole multipart. */
        if (!message->loss) {
            message->size += (gsize)n;
            if (++parts > CY_MAX_BUFFERS + 16 || message->size > CY_MAX_BYTES) {
                message->loss = "Kernel message exceeds frame or byte limit";
            } else if (index < 0) {
                if (n == sizeof(DELIMITER) - 1 && memcmp(data, DELIMITER, n) == 0)
                    index = 0;
            } else if (index < 5) {
                sizes[index] = n;
                frames[index] = g_malloc((gsize)n + 1);
                if (n)
                    memcpy(frames[index], data, n);
                frames[index++][n] = 0;
            } else {
                if (!buffers)
                    buffers = g_ptr_array_new_with_free_func((GDestroyNotify)g_bytes_unref);
                if (buffers->len == CY_MAX_BUFFERS)
                    message->loss = "Too many kernel buffers";
                else
                    g_ptr_array_add(buffers, g_bytes_new(data, n));
            }
        }
        more = zmq_msg_more(&part);
        zmq_msg_close(&part);
    } while (more);

    if (index != 5 && !message->loss)
        message->loss = "Incomplete kernel message";
    if (message->loss)
        return TRUE;
    g_autoptr(GHmac) mac = g_hmac_new(G_CHECKSUM_SHA256, (const guchar *)wire->key,
                                      strlen(wire->key));
    for (int i = 1; i < 5; i++)
        g_hmac_update(mac, (const guchar *)frames[i], sizes[i]);
    if (sizes[0] != 64 || !signature_matches(frames[0], g_hmac_get_string(mac))) {
        message->loss = "Invalid kernel message signature";
        return TRUE;
    }

    message->header_json = g_steal_pointer(&frames[1]);
    message->parent_json = g_steal_pointer(&frames[2]);
    message->metadata_json = g_steal_pointer(&frames[3]);
    message->content_json = g_steal_pointer(&frames[4]);
    gboolean stdin_channel = channel == CY_STDIN;
    if ((!stdin_channel || sizes[1] <= CY_MAX_INPUT_MESSAGE) &&
        sizes[1] == strlen(message->header_json) && lossless_json(message->header_json, FALSE))
        message->header = parse_object(message->header_json, stdin_channel);
    if ((!stdin_channel || sizes[2] <= CY_MAX_INPUT_MESSAGE) &&
        sizes[2] == strlen(message->parent_json) && lossless_json(message->parent_json, FALSE))
        message->parent = parse_object(message->parent_json, stdin_channel);
    const char *type = cy_string(message->header, "msg_type");
    gboolean history = g_strcmp0(type, "history_reply") == 0;
    message->reserved = history || g_strcmp0(type, "history_request") == 0 ||
                        g_strcmp0(type, "input_request") == 0 || g_strcmp0(type, "input_reply") == 0;
    gboolean editor = type && (g_str_equal(type, "complete_reply") || g_str_equal(type, "inspect_reply") ||
                               g_str_equal(type, "is_complete_reply"));
    gboolean reply = editor || (type && (g_str_equal(type, "execute_reply") ||
                                        g_str_equal(type, "kernel_info_reply") ||
                                        g_str_equal(type, "interrupt_reply")));
    /* Only known non-IOPub types are reserved, not arbitrary *_reply extensions. */
    if (channel == CY_IOPUB && (message->reserved || reply || g_strcmp0(type, "shutdown_reply") == 0)) {
        message->reserved = TRUE;
        g_clear_pointer(&message->header, json_object_unref);
        return TRUE;
    }
    /* Authenticate first, then defer optional validation to the matching
     * operation. Never build a large JSON tree for an oversized prompt/result. */
    gboolean typed = history || stdin_channel;
    if ((!history || message->size <= CY_MAX_HISTORY_BYTES) &&
        (channel != CY_STDIN || message->size <= CY_MAX_INPUT_MESSAGE)) {
        if (sizes[3] == strlen(message->metadata_json) &&
            (!typed || lossless_json(message->metadata_json, FALSE)))
            message->metadata = cy_parse_object(message->metadata_json);
        if (sizes[4] == strlen(message->content_json) &&
            (!typed || lossless_json(message->content_json, history)))
            message->content = parse_object(message->content_json, typed);
    }
    if (buffers)
        message->buffers = (GBytes **)g_ptr_array_steal(buffers, &message->n_buffers);
    /* Optional editor content is validated after parent matching. A malformed
     * late reply must not fail an unrelated execution. */
    if (channel == CY_STDIN || message->reserved)
        return TRUE;
    if (message->parent && message->content && (reply || g_strcmp0(type, "status") == 0) &&
        !intact_fields(message, type)) {
        /* Keep routing intact: a stale reply cannot fail the current request. */
        g_clear_pointer(&message->content, json_object_unref);
        return TRUE;
    }
    if (channel == CY_SHELL && message->parent && editor)
        return TRUE;
    if (!message->header || !message->parent || !message->content) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                            "Invalid JSON in signed kernel message");
        return FALSE;
    }
    return TRUE;
}
