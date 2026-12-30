/* Test-only Jupyter peer. Cell text selects a scenario; nothing is evaluated. */
#include "wire.h"

#include <signal.h>
#include <string.h>
#include <unistd.h>
#include <zmq.h>

typedef struct {
    CyWire wire;
    guint serial;
    char *prompt_header, *last_reply;
    gboolean corrupt;
    /* Route the first prompt with the shell identity, before any stdin read. */
    struct { unsigned char bytes[255]; int size; } route[CY_N_CHANNELS];
} Peer;

static void bind_socket(Peer *p, JsonObject *info, CyChannel channel, const char *name)
{
    const char *transport = cy_string(info, "transport");
    const char *ip = cy_string(info, "ip");
    gboolean tcp = g_str_equal(transport, "tcp");
    g_autofree char *url = g_strdup_printf("%s://%s%c%d", transport, ip, tcp ? ':' : '-',
                                          (int)json_object_get_int_member(info, name));
    int type = channel == CY_IOPUB ? ZMQ_XPUB : ZMQ_ROUTER;
    void *socket = p->wire.sockets[channel] = zmq_socket(p->wire.context, type);
    g_assert_nonnull(socket);
    int timeout = 8000, linger = 250;
    g_assert_cmpint(zmq_setsockopt(socket, ZMQ_RCVTIMEO, &timeout, sizeof timeout), ==, 0);
    g_assert_cmpint(zmq_setsockopt(socket, ZMQ_SNDTIMEO, &timeout, sizeof timeout), ==, 0);
    g_assert_cmpint(zmq_setsockopt(socket, ZMQ_LINGER, &linger, sizeof linger), ==, 0);
    g_assert_cmpint(zmq_bind(socket, url), ==, 0);
}

static void receive(Peer *p, CyChannel channel, CyMessage *message)
{
    void *socket = p->wire.sockets[channel];
    int size = zmq_recv(socket, p->route[channel].bytes, sizeof p->route[channel].bytes, 0);
    g_assert_cmpint(size, >, 0);
    g_assert_cmpuint(size, <=, sizeof p->route[channel].bytes);
    p->route[channel].size = size;
    g_autoptr(GError) error = NULL;
    g_assert_true(cy_wire_receive(&p->wire, channel, message, &error));
    g_assert_no_error(error);
    g_assert_nonnull(message->header);
}

static void send_parts(Peer *p, CyChannel channel, const char *parent, const char *type,
                       const char *metadata, const char *content, guint buffers)
{
    void *socket = p->wire.sockets[channel];
    if (channel != CY_IOPUB) {
        CyChannel route = channel == CY_STDIN ? CY_SHELL : channel;
        int n = p->route[route].size;
        g_assert_cmpint(zmq_send(socket, p->route[route].bytes, n, ZMQ_SNDMORE), ==, n);
    }
    g_autofree char *header = g_strdup_printf(
        "{\"msg_type\":\"%s\",\"msg_id\":\"peer-%u\",\"session\":\"peer\",\"username\":\"test\","
        "\"date\":\"2026-01-01T00:00:00Z\",\"version\":\"5.3\"}", type, ++p->serial);
    if (channel == CY_STDIN) {
        g_free(p->prompt_header);
        p->prompt_header = g_strconcat("  ", header, " ", NULL);
        g_free(header);
        header = g_strdup(p->prompt_header);
    }
    g_autofree char *body = g_strconcat(header, parent, metadata, content, NULL);
    const char *key = p->wire.key;
    g_autofree char *signature = g_compute_hmac_for_string(G_CHECKSUM_SHA256,
        (const guchar *)key, strlen(key), body, -1);
    if (p->corrupt)
        signature[0] = 'x';
    const char *frames[] = { "<IDS|MSG>", signature, header, parent, metadata, content };
    for (guint i = 0; i < G_N_ELEMENTS(frames); i++) {
        int flags = i + 1 == G_N_ELEMENTS(frames) && !buffers ? 0 : ZMQ_SNDMORE;
        int n = strlen(frames[i]);
        g_assert_cmpint(zmq_send(socket, frames[i], n, flags), ==, n);
    }
    for (guint i = 0; i < buffers; i++) {
        int n = i == 1 ? 0 : 3;
        int flags = i + 1 == buffers ? 0 : ZMQ_SNDMORE;
        g_assert_cmpint(zmq_send(socket, i ? "abc" : "a\0\xff", n, flags), ==, n);
    }
}

static void send_message(Peer *p, CyChannel channel, const char *parent,
                         const char *type, const char *metadata, const char *content)
{
    send_parts(p, channel, parent, type, metadata, content, 0);
}

static void send_event(Peer *p, CyChannel channel, const char *parent,
                       const char *type, const char *content)
{
    send_message(p, channel, parent, type, "{}", content);
}

static void state(Peer *p, const char *parent, const char *value)
{
    g_autofree char *content = g_strdup_printf("{\"execution_state\":\"%s\"}", value);
    send_event(p, CY_IOPUB, parent, "status", content);
}

static void expect_answer(Peer *p, const char *answer)
{
    g_auto(CyMessage) m = {0};
    receive(p, CY_STDIN, &m);
    g_assert_cmpmem(p->route[CY_STDIN].bytes, p->route[CY_STDIN].size,
                    p->route[CY_SHELL].bytes, p->route[CY_SHELL].size);
    g_assert_cmpstr(cy_string(m.header, "msg_type"), ==, "input_reply");
    const char *session = cy_string(m.header, "session");
    g_assert_cmpmem(session, strlen(session), p->route[CY_SHELL].bytes, p->route[CY_SHELL].size);
    const char *id = cy_string(m.header, "msg_id");
    g_assert_true(g_uuid_string_is_valid(id));
    g_assert_cmpstr(id, !=, p->last_reply);
    g_free(p->last_reply);
    p->last_reply = g_strdup(id);
    g_assert_cmpstr(m.parent_json, ==, p->prompt_header);
    g_assert_cmpstr(m.metadata_json, ==, "{}");
    g_assert_cmpuint(m.n_buffers, ==, 0);
    g_assert_cmpuint(json_object_get_size(m.content), ==, 1);
    g_assert_true(g_strcmp0(cy_string(m.content, "value"), answer) == 0);
}

static void interactive(Peer *p, const char *parent, const char *code)
{
    const char *plain = "{\"prompt\":\"π?\",\"password\":false,\"extension\":1}";
    const char *masked = "{\"prompt\":\"secret\",\"password\":true}";
    const char *ok = "{\"status\":\"ok\"}";
    if (g_str_equal(code, "stdin-round")) {
        send_event(p, CY_STDIN, "{}", "input_request", "{");
        g_autoptr(JsonObject) foreign = cy_parse_object(parent);
        json_object_set_string_member(foreign, "session", "other");
        g_autofree char *wrong = cy_object_json(foreign);
        send_event(p, CY_STDIN, wrong, "input_request", masked);
        p->corrupt = TRUE;
        send_event(p, CY_STDIN, parent, "input_request", masked);
        p->corrupt = FALSE;
        send_event(p, CY_STDIN, parent, "input_request", plain);
        p->serial--;
        send_event(p, CY_STDIN, parent, "input_request", plain);
        g_usleep(30000);
        state(p, parent, "busy");
        expect_answer(p, "α\"\\\t");
        p->serial -= 2;  /* Replay the answered ID, followed by a fresh ID. */
        send_event(p, CY_STDIN, parent, "input_request", plain);
        p->serial++;
        send_event(p, CY_STDIN, parent, "input_request", plain);
        expect_answer(p, "");
        send_event(p, CY_STDIN, parent, "input_request", masked);
        for (int i = 0; i < 24; i++) {
            send_event(p, CY_IOPUB, parent, "stream", "{\"text\":\"safe\"}");
            if (i == 3) {
                send_event(p, CY_IOPUB, parent, "input_request", masked);
                send_event(p, CY_IOPUB, parent, "input_reply", "{\"value\":\"n7-canary\"}");
                send_event(p, CY_IOPUB, parent, "history_reply", "{\"history\":[]}");
                send_event(p, CY_SHELL, parent, "input_request", masked);
                send_event(p, CY_IOPUB, parent, "comm_msg", "{\"comm_id\":\"live\"}");
            }
        }
        expect_answer(p, "n7-canary");
        state(p, parent, "idle");
        send_event(p, CY_SHELL, parent, "execute_reply", ok);
        send_event(p, CY_STDIN, parent, "input_request", masked);
        return;
    }
    if (g_str_equal(code, "stdin-no-busy")) {
        send_event(p, CY_STDIN, parent, "input_request", plain);
        state(p, "{}", "busy");
        return;
    }
    state(p, parent, "busy");
    if (g_str_equal(code, "stdin-limit")) {
        for (guint i = 0; i < 65; i++) {
            send_event(p, CY_STDIN, parent, "input_request", plain);
            if (i < 64)
                expect_answer(p, "");
        }
    } else if (g_str_has_prefix(code, "stdin-bad")) {
        const char *body = "{\"prompt\":\"?\",\"password\":1}";
        g_autofree char *large = NULL;
        if (g_str_equal(code, "stdin-bad-duplicate"))
            body = "{\"prompt\":\"?\",\"password\":true,\"password\":false}";
        if (g_str_equal(code, "stdin-bad-utf8"))
            body = "{\"prompt\":\"\xff\",\"password\":true}";
        if (g_str_equal(code, "stdin-bad-json"))
            body = "{";
        if (g_str_equal(code, "stdin-bad-nul"))
            body = "{\"prompt\":\"x\\u0000y\",\"password\":false}";
        if (g_str_equal(code, "stdin-bad-large")) {
            large = g_strdup_printf("{\"prompt\":\"%17000s\",\"password\":true}", "");
            body = large;
        }
        if (g_str_equal(code, "stdin-bad-conflict")) {
            send_event(p, CY_STDIN, parent, "input_request", plain);
            body = masked;
        }
        if (g_str_equal(code, "stdin-bad-buffer"))
            send_parts(p, CY_STDIN, parent, "input_request", "{}", plain, 1);
        else
            send_event(p, CY_STDIN, parent, "input_request", body);
    } else {
        send_event(p, CY_STDIN, parent, "input_request", masked);
    }
    if (g_str_equal(code, "stdin-race")) {
        g_usleep(50000);
        send_event(p, CY_IOPUB, parent, "stream", "{\"text\":\"claim\"}");
    }
    if (g_str_has_prefix(code, "stdin-exit")) {
        if (g_str_has_suffix(code, "-stream")) {
            g_usleep(50000);
            send_event(p, CY_IOPUB, parent, "stream", "{\"text\":\"stall\"}");
        }
        g_usleep(100000);
        _exit(g_str_equal(code, "stdin-exit-error-stream") ? 42 : 0);
    }
    if (g_str_has_prefix(code, "stdin-terminal")) {
        gboolean idle = g_str_has_suffix(code, "idle");
        g_usleep(100000);
        if (idle)
            state(p, parent, "idle");
        else
            send_event(p, CY_SHELL, parent, "execute_reply", ok);
        g_usleep(100000);
        send_event(p, CY_STDIN, parent, "input_request", masked);
        if (idle)
            send_event(p, CY_SHELL, parent, "execute_reply", ok);
        else
            state(p, parent, "idle");
        return;
    }
    g_auto(CyMessage) control = {0};
    receive(p, CY_CONTROL, &control);
    g_assert_cmpstr(cy_string(control.header, "msg_type"), ==, "interrupt_request");
    if (g_str_equal(code, "stdin-drain-exit"))
        _exit(42);
    zmq_pollitem_t stdin_item = { p->wire.sockets[CY_STDIN], 0, ZMQ_POLLIN, 0 };
    g_assert_cmpint(zmq_poll(&stdin_item, 1, 10), ==, 0);
    state(p, control.header_json, "idle");
    send_event(p, CY_CONTROL, parent, "interrupt_reply", "{\"status\":\"error\"}");
    if (g_str_equal(code, "stdin-reject")) {
        send_event(p, CY_CONTROL, control.header_json, "interrupt_reply", "{\"status\":\"error\"}");
        state(p, parent, "idle");
        send_event(p, CY_SHELL, parent, "execute_reply", ok);
        return;
    }
    gboolean caught = g_str_equal(code, "stdin-caught");
    if (caught)
        state(p, parent, "idle");
    send_event(p, CY_CONTROL, control.header_json, "interrupt_reply", ok);
    send_event(p, CY_SHELL, parent, "execute_reply", caught ? ok : "{\"status\":\"error\"}");
    if (!caught)
        state(p, parent, "idle");
}

static void execute(Peer *p, const char *parent, const char *code, const char *previous)
{
    const char *ok = "{\"status\":\"ok\",\"execution_count\":1}";
    state(p, parent, "busy");
    if (g_str_equal(code, "handoff")) {
        g_assert_true(g_file_set_contents("next-cell-busy", "", 0, NULL));
        send_event(p, CY_SHELL, parent, "execute_reply", ok);
        state(p, parent, "idle");
        return;
    }
    if (g_str_equal(code, "exit"))
        _exit(0);
    if (g_str_equal(code, "crash"))
        _exit(37);
    if (g_str_equal(code, "duplicate") || g_str_equal(code, "ok-first") || g_str_equal(code, "wrong-channel")) {
        gboolean first_ok = g_str_equal(code, "ok-first");
        CyChannel channel = g_str_equal(code, "wrong-channel") ? CY_IOPUB : CY_SHELL;
        const char *failure = "{\"status\":\"error\"}";
        send_event(p, channel, parent, "execute_reply", first_ok ? ok : failure);
        send_event(p, CY_SHELL, parent, "execute_reply", first_ok ? failure : ok);
        g_usleep(30000);  /* Both replies precede the real idle. */
        send_event(p, CY_IOPUB, parent, "stream", "{\"text\":\"late\"}");
        state(p, parent, "idle");
        return;
    }
    if (g_str_equal(code, "nul-status") || g_str_equal(code, "nul-idle")) {
        gboolean idle = g_str_equal(code, "nul-idle");
        if (idle)
            send_event(p, CY_IOPUB, parent, "stream", "{\"text\":\"late\"}");
        send_event(p, CY_SHELL, parent, "execute_reply", idle ? ok : "{\"sta\\u0074us\":\"ok\\u0000suffix\"}");
        state(p, parent, idle ? "idle\\u0000suffix" : "idle");
        return;
    }
    if (g_str_equal(code, "extensions")) {
        state(p, "{}", "idle\\u0000suffix");
        send_event(p, CY_IOPUB, parent, "complete_reply", "{\"matches\":[\"a\\u0000b\"]}");
        send_event(p, CY_IOPUB, parent, "vendor_reply", "{\"status\":\"a\\u0000b\"}");
        send_event(p, CY_SHELL, parent, "execute_reply",
                   "{\"status\":\"ok\",\"vendor\":{\"status\":\"a\\u0000b\"}}");
        send_event(p, CY_IOPUB, parent, "stream", "{\"text\":\"late\"}");
        send_event(p, CY_IOPUB, parent, "status", "{\"execution_state\":\"idle\",\"x\":\"a\\u0000b\"}");
        return;
    }
    if (g_str_equal(code, "comms")) {
        send_parts(p, CY_IOPUB, "{}", "comm_open", "{ \"version\":\"2.1.0\" }",
                   "{\"comm_id\":\"id\",\"target_name\":\"probe\",\"data\":{\"raw\":\"a\\u0000b\"}}", 3);
        for (guint i = 0; i < 16; i++) {
            send_event(p, CY_IOPUB, parent, "stream", "{\"text\":\"x\"}");
            if (i == 3)
                send_event(p, CY_IOPUB, "{}", "comm_msg", "{\"comm_id\":\"id\",\"data\":{}}");
        }
        send_event(p, CY_IOPUB, parent, "comm_msg", "{\"comm_id\":\"id\",\"data\":{\"capture\":true}}");
        send_event(p, CY_IOPUB, parent, "clear_output", "{\"wait\":true}");
        send_event(p, CY_IOPUB, parent, "display_data", "{}");
        send_event(p, CY_IOPUB, "{}", "stream", "{\"text\":\"orphan\"}");
        send_event(p, CY_IOPUB, parent, "comm_msg", "{\"comm_id\":\"id\",\"data\":{\"capture\":false}}");
        send_event(p, CY_IOPUB, parent, "execute_result", "{}");
        state(p, parent, "idle");
        send_event(p, CY_SHELL, parent, "execute_reply", ok);
        g_usleep(30000);
        send_event(p, CY_IOPUB, parent, "comm_msg", "{\"comm_id\":\"id\",\"data\":{\"late\":true}}");
        send_event(p, CY_IOPUB, "{}", "comm_open", "{\"target_name\":\"unknown\",\"comm_id\":\"u\"}");
        return;
    }
    if (g_str_equal(code, "loss")) {
        send_parts(p, CY_IOPUB, parent, "comm_msg", "{}", "{", 3);
        send_parts(p, CY_IOPUB, parent, "comm_msg", "[]", "{}", 1);
        send_parts(p, CY_IOPUB, parent, "comm_msg", "{}", "{}", CY_MAX_BUFFERS + 1);
        send_event(p, CY_IOPUB, "{}", "comm_close", "{\"comm_id\":\"intact\"}");
        state(p, parent, "idle");
        send_event(p, CY_SHELL, parent, "execute_reply", ok);
        return;
    }
    if (g_str_equal(code, "burst") || g_str_equal(code, "burst-interrupt")) {
        for (guint i = 0; i < 96; i++) {
            if (i == 27)
                send_event(p, CY_IOPUB, "{}", "stream", "{\"text\":\"orphan\"}");
            g_autofree char *chunk = g_strdup_printf(
                "{\"name\":\"%s\",\"text\":\"%u\\u0000end\"}", i % 2 ? "stderr" : "stdout", i);
            send_event(p, CY_IOPUB, parent, "stream", chunk);
        }
        if (g_str_equal(code, "burst")) {
            state(p, parent, "idle");
            send_event(p, CY_SHELL, parent, "execute_reply", ok);
            return;
        }
    }
    if (g_str_equal(code, "reply-first")) {
        send_event(p, CY_SHELL, parent, "execute_reply", ok);
        g_usleep(30000);  /* Deliberately late output, not a readiness wait. */
        send_event(p, CY_IOPUB, parent, "stream", "{\"name\":\"stdout\",\"text\":\"late\"}");
        send_event(p, CY_IOPUB, parent, "future_extension", "{\"custom\":42}");
        state(p, parent, "idle");
    } else if (g_str_equal(code, "idle-first")) {
        state(p, parent, "idle");
        g_usleep(30000);
        send_event(p, CY_SHELL, parent, "execute_reply", "{\"status\":\"abort\"}");
    } else if (g_str_equal(code, "interrupt") || g_str_equal(code, "burst-interrupt") ||
               g_str_equal(code, "interrupt-exit")) {
        g_auto(CyMessage) control = {0};
        receive(p, CY_CONTROL, &control);
        g_assert_cmpstr(cy_string(control.header, "msg_type"), ==, "interrupt_request");
        if (g_str_equal(code, "interrupt-exit"))
            _exit(42);
        g_autofree char *id = cy_object_json(control.header);
        send_event(p, CY_CONTROL, parent, "interrupt_reply", "{\"status\":\"error\"}");
        send_event(p, CY_CONTROL, id, "interrupt_reply", "{\"status\":\"ok\"}");
        send_event(p, CY_IOPUB, parent, "error", "{\"ename\":\"Stopped\",\"evalue\":\"\",\"traceback\":[]}");
        send_event(p, CY_SHELL, parent, "execute_reply", "{\"status\":\"error\"}");
        state(p, parent, "idle");
    } else if (g_str_equal(code, "routing")) {
        g_assert_nonnull(previous);
        send_event(p, CY_IOPUB, previous, "stream", "{\"text\":\"stale\"}");
        send_event(p, CY_IOPUB, "{}", "stream", "{\"text\":\"orphan\"}");
        send_event(p, CY_SHELL, previous, "execute_reply", "{\"status\":\"error\"}");
        send_event(p, CY_IOPUB, parent, "display_data",
                   "{\"data\":{\"text/plain\":\"42\",\"application/x-test\":{\"x\":1}},\"metadata\":{}}");
        state(p, parent, "idle");
        send_event(p, CY_SHELL, parent, "execute_reply", ok);
    } else if (g_str_equal(code, "no-idle")) {
        send_event(p, CY_SHELL, parent, "execute_reply", ok);
    } else if (g_str_equal(code, "no-reply")) {
        state(p, parent, "idle");
    } else {
        g_error("Unknown synthetic kernel scenario");
    }
}

static gint64 integer(JsonObject *content, const char *key)
{
    JsonNode *node = json_object_get_member(content, key);
    g_assert_nonnull(node);
    g_assert_true(json_node_get_value_type(node) == G_TYPE_INT64);
    return json_node_get_int(node);
}

static void history(Peer *p, CyMessage *request, const char *parent, char **late)
{
    JsonObject *c = request->content;
    const char *mode = cy_string(c, "hist_access_type");
    const char *reply = "{\"status\":\"ok\",\"history\":[],\"extra\":1}";
    const char *pattern = "";
    g_autofree char *large = NULL;
    state(p, parent, "busy");
    if (g_str_equal(mode, "tail")) {
        g_assert_cmpuint(json_object_get_size(c), ==, 4);
        g_assert_true(json_object_get_boolean_member(c, "raw"));
        g_assert_false(json_object_get_boolean_member(c, "output"));
        g_assert_cmpint(integer(c, "n"), ==, 10);
        reply = "{\"status\":\"ok\",\"history\":[[-2,4294967297,\"aπ\"],[0,2,\"aπ\"]]}";
    } else if (g_str_equal(mode, "range")) {
        g_assert_cmpuint(json_object_get_size(c), ==, 6);
        g_assert_cmpint(integer(c, "session"), ==, -1);
        g_assert_cmpint(integer(c, "start"), ==, 1);
        g_assert_cmpint(integer(c, "stop"), ==, 3);
        g_assert_true(json_object_get_boolean_member(c, "output"));
        g_assert_false(json_object_get_boolean_member(c, "raw"));
        reply = "{\"status\":\"ok\",\"history\":[[0,1,[\"in\",null]],[0,2,[\"next\",\"<out>\"]]]}";
        state(p, parent, "idle");
        g_usleep(20000);
        send_event(p, CY_SHELL, parent, "history_reply", reply);
        return;
    } else {
        g_assert_cmpstr(mode, ==, "search");
        g_assert_cmpuint(json_object_get_size(c), ==, 6);
        g_assert_true(json_object_get_boolean_member(c, "unique"));
        g_assert_cmpint(integer(c, "n"), ==, 1);
        pattern = cy_string(c, "pattern");
        if (g_str_equal(pattern, "comm-wait")) {
            send_event(p, CY_IOPUB, "{}", "comm_msg", "{\"comm_id\":\"during-history\"}");
            return; /* Only cancellation or the query deadline can release the worker. */
        }
        if (g_str_equal(pattern, "wait")) {
            *late = g_strdup(parent);
            g_assert_true(g_file_set_contents("history-waiting", "", 0, NULL));
            return;
        }
        if (g_str_equal(pattern, "no-reply")) {
            send_event(p, CY_IOPUB, parent, "history_reply", reply);
            send_event(p, CY_SHELL, "{}", "history_reply", reply);
            state(p, parent, "idle");
            *late = g_strdup(parent);
            return;
        }
        if (g_str_equal(pattern, "exit"))
            _exit(0);
        if (g_str_equal(pattern, "bad-json"))
            reply = "{";
        else if (g_str_equal(pattern, "bad-type"))
            reply = "{\"status\":\"ok\",\"history\":[[0,1.5,\"oops\"]]}";
        else if (g_str_equal(pattern, "bad-overflow"))
            reply = "{\"status\":\"ok\",\"history\":[[0,9223372036854775808,\"oops\"]]}";
        else if (g_str_equal(pattern, "bad-row"))
            reply = "{\"status\":\"ok\",\"history\":[[1,2]]}";
        else if (g_str_equal(pattern, "bad-nul"))
            reply = "{\"status\":\"ok\",\"history\":[[0,1,\"x\\u0000y\"]]}";
        else if (g_str_equal(pattern, "bad-output"))
            reply = "{\"status\":\"ok\",\"history\":[[0,1,[\"in\",true]]]}";
        else if (g_str_equal(pattern, "too-many"))
            reply = "{\"status\":\"ok\",\"history\":[[0,1,\"a\"],[0,2,\"b\"]]}";
        else if (g_str_equal(pattern, "too-large")) {
            large = g_strdup_printf("{\"status\":\"ok\",\"history\":[[0,1,\"%*s\"]]}", CY_MAX_HISTORY_BYTES, "");
            reply = large;
        } else if (g_str_equal(pattern, "reject"))
            reply = "{\"status\":\"error\"}";
        else if (g_str_equal(pattern, "abort"))
            reply = "{\"status\":\"aborted\"}";
        else if (!g_str_equal(pattern, "no-idle"))
            g_assert_cmpstr(pattern, ==, "π*?");
    }
    send_event(p, CY_SHELL, parent, "history_reply", reply);
    if (g_str_equal(pattern, "no-idle")) {
        state(p, "{}", "idle");
        return;
    }
    state(p, parent, "idle");
}

static char *completion_reply(const char *code, gint64 cursor)
{
    static const struct { const char *code; int cursor; const char *start, *end, *matches; } cases[] = {
        { "(* 😀 *)\nπ + Integrate[x, x]", 19, "12", "21", "[\"Integrate\",\"Integral\",\"α\"]" },
        { "", 0, "0", "0", "[]" },
        { "reversed", 0, "1", "0", "[]" },
        { "negative", 0, "-1", "0", "[]" },
        { "😀", 0, "0", "2", "[]" },  /* In bounds in bytes and UTF-16, not code points. */
        { "fraction", 0, "0", "0.5", "[]" },
        { "not-array", 0, "0", "0", "\"word\"" },
        { "not-string", 0, "0", "0", "[\"word\",42]" },
        { "no-idle", 0, "0", "0", "[]" }, { "no-reply", 0, "0", "0", "[]" },
    };
    if (g_str_equal(code, "reject"))
        return g_strdup("{\"status\":\"error\",\"ename\":\"Unsupported\",\"evalue\":\"\",\"traceback\":[]}");
    if (g_str_equal(code, "nul-start"))
        return g_strdup("{\"status\":\"ok\",\"cursor_st\\u0061rt\\u0000suffix\":0,\"cursor_end\":1,"
                        "\"matches\":[\"word\"],\"metadata\":{}}");
    if (g_str_equal(code, "nul-end"))
        return g_strdup("{\"status\":\"ok\",\"cursor_start\":0,\"cursor_end\\u0000suffix\":1,"
                        "\"matches\":[\"word\"],\"metadata\":{}}");
    if (g_str_equal(code, "nul-shadow"))
        return g_strdup("{\"status\":\"ok\",\"cursor_start\":0,\"cursor_end\":1.0,\"cursor_end\\u0000x\":1,"
                        "\"matches\":[\"word\"],\"metadata\":{}}");
    if (g_str_equal(code, "nul-match"))
        return g_strdup("{\"status\":\"ok\",\"cursor_start\":0,\"cursor_end\":0,"
                        "\"matc\\u0068es\":[\"first\",\"abc\\u0000suffix\"],\"metadata\":{}}");
    if (g_str_equal(code, "literal-match"))
        return g_strdup("{\"status\":\"ok\",\"cursor_st\\u0061rt\":0,\"cursor_end\":0,"
                        "\"matches\":[\"abc\\\\u0000suffix\",\"␀\"],\"metadata\":{\"matches\":\"a\\u0000b\","
                        "\"cursor_end\\u0000suffix\":1}}");
    if (g_str_equal(code, "no-status"))
        return g_strdup("{\"cursor_start\":0,\"cursor_end\":0,\"matches\":[],\"metadata\":{}}");
    if (g_str_equal(code, "bad-json"))
        return g_strdup("{");
    for (guint i = 0; i < G_N_ELEMENTS(cases); i++) {
        if (!g_str_equal(code, cases[i].code))
            continue;
        g_assert_cmpint(cursor, ==, cases[i].cursor);
        return g_strdup_printf("{\"status\":\"ok\",\"cursor_start\":%s,\"cursor_end\":%s,\"matches\":%s,"
                               "\"metadata\":{\"vendor\":{\"rank\":7}}}",
                               cases[i].start, cases[i].end, cases[i].matches);
    }
    g_error("Unexpected completion request: %s", code);
}

/* Supply only impostors for the missing half, so accepting any one defeats the timeout. */
static void impostors(Peer *p, CyMessage *request, const char *parent, gboolean idle, const char *reply)
{
    const char *session = cy_string(request->header, "session");
    const char *id = cy_string(request->header, "msg_id");
    g_autofree char *other = g_uuid_string_random();
    CyChannel channel = idle ? CY_IOPUB : CY_SHELL;
    const char *type = idle ? "status" : "complete_reply";
    const char *body = idle ? "{\"execution_state\":\"idle\"}" : reply;
    for (int i = 0; i < 2; i++) {
        g_autofree char *wrong = g_strdup_printf("{\"session\":\"%s\",\"msg_id\":\"%s\",\"msg_type\":\"complete_request\"}",
                                                i ? session : other, i ? other : id);
        send_event(p, channel, wrong, type, body);
    }
    send_event(p, channel, parent, idle ? "stream" : "inspect_reply", body);
    send_event(p, idle ? CY_SHELL : CY_IOPUB, parent, type, body);
}

static void editor(Peer *p, CyMessage *request, const char *parent, char **late)
{
    const char *type = cy_string(request->header, "msg_type");
    JsonObject *content = request->content;
    const char *code = cy_string(content, "code");
    g_assert_nonnull(code);
    state(p, parent, "busy");
    if (g_str_equal(code, "comm-editor"))
        send_event(p, CY_IOPUB, "{}", "comm_msg", "{\"comm_id\":\"editor\"}");
    g_autofree char *metadata = g_strdup_printf("{\"query\":%s}", parent);
    if (g_str_equal(type, "complete_request")) {
        g_assert_cmpuint(json_object_get_size(content), ==, 2);
        gint64 cursor = integer(content, "cursor_pos");
        if (g_str_equal(code, "exit"))
            _exit(0);
        if (g_str_equal(code, "wait")) {
            *late = g_strdup(parent);
            g_assert_true(g_file_set_contents("editor-waiting", "", 0, NULL));
            return;
        }
        g_autofree char *reply = completion_reply(code, cursor);
        if (g_str_equal(code, "no-idle") || g_str_equal(code, "no-reply")) {
            gboolean missing_idle = g_str_equal(code, "no-idle");
            impostors(p, request, parent, missing_idle, reply);
            if (missing_idle) {
                send_event(p, CY_SHELL, parent, "complete_reply", reply);
            } else {
                state(p, parent, "idle");
                *late = g_strdup(parent);
            }
            return;
        }
        send_message(p, CY_SHELL, parent, "complete_reply", metadata, reply);
        if (cursor)
            g_usleep(30000);  /* Reply first for the mid-token request. */
    } else if (g_str_equal(type, "inspect_request")) {
        g_assert_cmpuint(json_object_get_size(content), ==, 3);
        g_assert_cmpint(integer(content, "cursor_pos"), ==, g_utf8_strlen(code, -1));
        const char *reply;
        if (g_str_equal(code, "Plot[")) {
            g_assert_cmpint(integer(content, "detail_level"), ==, 1);
            reply = "{\"status\":\"ok\",\"found\":true,\"data\":{\"text/plain\":\"<Plot> & π\","
                    "\"application/json\":{\"points\":[2,3]}},\"metadata\":{\"application/json\":{\"width\":42}},"
                    "\"vendor\": \"a\\u0000b\"}";
        } else if (g_str_equal(code, "bad")) {
            reply = "{\"status\":\"ok\",\"found\":\"false\",\"data\":{},\"metadata\":{}}";
        } else {
            g_assert_cmpstr(code, ==, "absent");
            g_assert_cmpint(integer(content, "detail_level"), ==, 0);
            reply = "{\"status\":\"ok\",\"found\":false,\"data\":{},\"metadata\":{}}";
        }
        state(p, parent, "idle");
        g_usleep(30000);
        send_message(p, CY_SHELL, parent, "inspect_reply", metadata, reply);
        return;
    } else {
        g_assert_cmpstr(type, ==, "is_complete_request");
        g_assert_cmpuint(json_object_get_size(content), ==, 1);
        const char *reply;
        if (g_str_equal(code, "1 + 1"))
            reply = "{\"status\":\"complete\"}";
        else if (g_str_equal(code, "Plot["))
            reply = "{\"status\":\"incomplete\",\"indent\":\" \\t  \"}";
        else if (g_str_equal(code, "nul-indent"))
            reply = "{\"status\":\"incomplete\",\"indent\":\"  \\u0000suffix\"}";
        else if (g_str_equal(code, "bad-indent"))
            reply = "{\"status\":\"incomplete\",\"indent\":\"  x\"}";
        else if (g_str_equal(code, "1 + ]"))
            reply = "{\"status\":\"invalid\"}";
        else if (g_str_equal(code, "?") || g_str_equal(code, "comm-editor"))
            reply = "{\"status\":\"unknown\"}";
        else {
            g_assert_cmpstr(code, ==, "bad-status");
            reply = "{\"status\":\"ok\"}";
        }
        send_message(p, CY_SHELL, parent, "is_complete_reply", metadata, reply);
    }
    state(p, parent, "idle");
}

static void comm(Peer *p, const CyMessage *m, const char *parent, const char *previous)
{
    const char *type = cy_string(m->header, "msg_type");
    const char *id = cy_string(m->content, "comm_id");
    if (g_str_equal(id, "silent"))
        return;
    state(p, parent, "busy");
    if (g_str_equal(id, "nul-idle")) {
        state(p, parent, "idle\\u0000suffix");
        send_event(p, CY_IOPUB, parent, "stream", "{\"text\":\"callback\"}");
    } else if (g_str_equal(id, "handoff")) {
        /* Hold the final output and idle until a Run has reached the shell. */
        zmq_pollitem_t shell = { p->wire.sockets[CY_SHELL], 0, ZMQ_POLLIN, 0 };
        g_assert_cmpint(zmq_poll(&shell, 1, 2500), ==, 1);
        send_event(p, CY_IOPUB, parent, "stream", "{\"text\":\"callback\"}");
    } else if (g_str_equal(id, "hang") || g_str_equal(id, "no-ack") || g_str_equal(id, "no-idle") ||
               g_str_equal(id, "interrupt-exit")) {
        g_auto(CyMessage) control = {0};
        receive(p, CY_CONTROL, &control);
        g_assert_cmpstr(cy_string(control.header, "msg_type"), ==, "interrupt_request");
        if (g_str_equal(id, "interrupt-exit"))
            _exit(42);
        g_autofree char *header = cy_object_json(control.header);
        if (!g_str_equal(id, "no-ack"))
            send_event(p, CY_CONTROL, header, "interrupt_reply", "{\"status\":\"ok\"}");
        send_event(p, CY_IOPUB, parent, "error", "{\"ename\":\"Stopped\"}");
        if (g_str_equal(id, "no-idle"))
            return;
    } else if (g_str_equal(type, "comm_close")) {
        g_assert_cmpstr(id, ==, "u");
        send_event(p, CY_IOPUB, "{}", "comm_close", m->content_json);
    } else if (g_str_equal(type, "comm_open")) {
        g_assert_cmpstr(cy_string(m->content, "target_name"), ==, "probe");
        g_assert_cmpstr(m->metadata_json, ==, "{ \"test\":1 }");
        g_assert_cmpuint(m->n_buffers, ==, 3);
        g_assert_cmpmem(g_bytes_get_data(m->buffers[0], NULL), g_bytes_get_size(m->buffers[0]), "a\0\xff", 3);
        g_assert_cmpuint(g_bytes_get_size(m->buffers[1]), ==, 0);
        g_assert_cmpmem(g_bytes_get_data(m->buffers[2], NULL), g_bytes_get_size(m->buffers[2]), "abc", 3);
    } else {
        g_assert_cmpstr(type, ==, "comm_msg");
        g_assert_nonnull(previous);
        send_event(p, CY_IOPUB, previous, "comm_msg", "{\"comm_id\":\"id\",\"data\":{\"old\":true}}");
        send_event(p, CY_IOPUB, previous, "stream", "{\"text\":\"stale\"}");
        send_event(p, CY_IOPUB, parent, "stream", "{\"text\":\"callback\"}");
        send_event(p, CY_IOPUB, parent, "clear_output", "{}");
        send_event(p, CY_IOPUB, parent, "display_data", "{}");
        send_event(p, CY_IOPUB, parent, "execute_result", "{}");
    }
    state(p, parent, "idle");
    if (g_str_equal(id, "late")) {
        g_usleep(30000);
        send_event(p, CY_IOPUB, parent, "update_display_data", "{}");
    }
}

/* Only async-signal-safe operations in the child; acknowledge setsid before
 * exposing the PID. Bound helper lifetime even if the test driver aborts. */
static pid_t helper(gboolean detach)
{
    int ready[2];
    g_assert_cmpint(pipe(ready), ==, 0);
    pid_t pid = fork();
    g_assert_cmpint(pid, >=, 0);
    if (!pid) {
        close(ready[0]);
        alarm(10);
        if ((detach && setsid() < 0) || write(ready[1], "!", 1) != 1)
            _exit(1);
        close(ready[1]);
        pause();
        _exit(2);
    }
    close(ready[1]);
    char byte;
    g_assert_cmpint(read(ready[0], &byte, 1), ==, 1);
    close(ready[0]);
    return pid;
}

static void exit_clean(int sig)
{
    (void)sig;
    _exit(0);
}

static void serve(Peer *p, const char *handshake, const char *connection)
{
    /* XPUB acknowledges the subscription explicitly, even on a slow machine. */
    unsigned char subscription;
    g_assert_cmpint(zmq_recv(p->wire.sockets[CY_IOPUB], &subscription, 1, 0), ==, 1);
    g_assert_cmpint(subscription, ==, 1);
    g_autofree char *first_probe = NULL;
    guint probes = 0;
    g_autofree char *previous = NULL;
    g_autofree char *late = NULL;
    gboolean ready = FALSE;
    for (;;) {
        zmq_pollitem_t items[] = {
            { p->wire.sockets[CY_SHELL], 0, ZMQ_POLLIN, 0 },
            { p->wire.sockets[CY_CONTROL], 0, ZMQ_POLLIN, 0 },
        };
        g_assert_cmpint(zmq_poll(items, 2, 8000), >, 0);
        CyChannel channel = items[1].revents ? CY_CONTROL : CY_SHELL;
        g_auto(CyMessage) message = {0};
        receive(p, channel, &message);
        g_autofree char *parent = cy_object_json(message.header);
        const char *type = cy_string(message.header, "msg_type");
        if (channel == CY_CONTROL) {
            g_assert_cmpstr(type, ==, "shutdown_request");
            send_event(p, channel, parent, "shutdown_reply", "{\"status\":\"ok\",\"restart\":false}");
            return;
        }
        if (g_str_equal(type, "kernel_info_request")) {
            g_assert_false(ready);
            if (g_str_equal(handshake, "delayed-idle")) {
                send_event(p, channel, parent, "kernel_info_reply",
                           "{\"status\":\"ok\",\"protocol_version\":\"5.3\",\"implementation\":\"synthetic\"}");
                /* A matching busy rules out a lost subscription, even after the reply. */
                state(p, parent, "busy");
                g_usleep(120000);
            } else if (g_str_equal(handshake, "overlap") || g_str_equal(handshake, "lost-busy-idle")) {
                /* Only one overlapping probe receives idle. Keep the first
                 * waiting through two retries, or drop its idle entirely. */
                probes++;
                state(p, parent, "busy");
                if (!first_probe) {
                    first_probe = g_strdup(parent);
                    send_event(p, channel, parent, "kernel_info_reply",
                               "{\"status\":\"ok\",\"implementation\":\"first\"}");
                    continue;
                }
                send_event(p, channel, parent, "kernel_info_reply",
                           "{\"status\":\"ok\",\"implementation\":\"second\"}");
                if (g_str_equal(handshake, "overlap") && probes < 3)
                    continue;
                state(p, g_str_equal(handshake, "overlap") ? first_probe : parent, "idle");
                ready = TRUE;
                continue;
            } else if (g_str_equal(handshake, "idle-exit") || g_str_equal(handshake, "helpers")) {
                g_autoptr(JsonObject) info = json_object_new();
                if (g_str_equal(handshake, "helpers")) {
                    json_object_set_int_member(info, "member", helper(FALSE));
                    json_object_set_int_member(info, "detached", helper(TRUE));
                    g_assert_true(signal(SIGUSR1, exit_clean) != SIG_ERR);
                }
                json_object_set_string_member(info, "status", "ok");
                json_object_set_int_member(info, "test_pid", getpid());
                json_object_set_string_member(info, "test_path", connection);
                g_autofree char *content = cy_object_json(info);
                send_event(p, channel, parent, "kernel_info_reply", content);
            } else if (g_str_equal(handshake, "empty-features")) {
                g_autofree char *content = g_strdup_printf(
                    "{\"status\":\"ok\",\"language_info\":false,\"implementation_version\":3,"
                    "\"supported_features\":[],\"test_pid\":%d}", getpid());
                send_event(p, channel, parent, "kernel_info_reply", content);
            } else {
                g_assert_cmpstr(handshake, ==, "missed-idle");
                const char *id = cy_string(message.header, "msg_id");
                if (!first_probe) {
                    first_probe = g_strdup(id);
                    send_event(p, channel, parent, "kernel_info_reply",
                               "{\"status\":\"ok\",\"implementation\":\"discarded\",\"supported_features\":[\"stale\"]}");
                    state(p, "{}", "idle");
                    continue;
                }
                g_assert_cmpstr(id, !=, first_probe);
                send_event(p, channel, parent, "kernel_info_reply",
                           "{\"status\":\"ok\",\"protocol_version\":\"5.5\",\"implementation\":\"synthetic\","
                           "\"implementation_version\":\"1.2\",\"language_info\":{\"name\":\"example\","
                           "\"version\":\"3.4\",\"mimetype\":\"text/x-example\",\"file_extension\":\".ex\"},"
                           "\"supported_features\":[\"debugger\",null,\"future feature\"],"
                           "\"vendor\":{\"value\":\"a\\u0000b\"}}");
            }
            state(p, parent, "idle");
            ready = TRUE;
            continue;
        }
        g_assert_true(ready);
        g_assert_cmpstr(handshake, !=, "empty-features");
        if (late) {
            /* Release stale traffic only once the next request is on the wire. */
            send_event(p, CY_SHELL, late, "history_reply", "{");
            send_event(p, CY_SHELL, late, "complete_reply", "{");
            send_event(p, CY_SHELL, late, "complete_reply",
                       "{\"status\":\"ok\",\"matches\":[\"stale\"],\"cursor_start\":0,\"cursor_end\":0,\"metadata\":{}}");
            send_event(p, CY_IOPUB, late, "stream", "{\"name\":\"stdout\",\"text\":\"stale\"}");
            state(p, late, "idle");
            g_clear_pointer(&late, g_free);
        }
        if (g_str_has_prefix(type, "comm_")) {
            comm(p, &message, parent, previous);
            continue;
        }
        if (g_str_equal(type, "history_request")) {
            history(p, &message, parent, &late);
            continue;
        }
        if (!g_str_equal(type, "execute_request")) {
            editor(p, &message, parent, &late);
            continue;
        }
        const char *code = cy_string(message.content, "code");
        if (g_str_has_prefix(code, "stdin-")) {
            g_assert_true(json_object_get_boolean_member(message.content, "allow_stdin"));
            g_assert_false(json_object_get_boolean_member(message.content, "store_history"));
            interactive(p, parent, code);
        } else {
            g_assert_false(json_object_get_boolean_member(message.content, "allow_stdin"));
            g_assert_true(json_object_get_boolean_member(message.content, "store_history"));
            execute(p, parent, code, previous);
        }
        g_free(previous);
        previous = g_steal_pointer(&parent);
    }
}

int main(int argc, char **argv)
{
    g_assert_cmpint(argc, ==, 3);
    g_autoptr(JsonParser) parser = json_parser_new();
    g_assert_true(json_parser_load_from_file(parser, argv[1], NULL));
    JsonObject *info = json_node_get_object(json_parser_get_root(parser));
    Peer peer = { .wire = { .context = zmq_ctx_new(), .key = cy_string(info, "key") } };
    bind_socket(&peer, info, CY_STDIN, "stdin_port");
    bind_socket(&peer, info, CY_SHELL, "shell_port");
    bind_socket(&peer, info, CY_CONTROL, "control_port");
    bind_socket(&peer, info, CY_IOPUB, "iopub_port");
    serve(&peer, argv[2], argv[1]);
    g_free(peer.prompt_header);
    g_free(peer.last_reply);
    cy_wire_close(&peer.wire);
    return 0;
}
