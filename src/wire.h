#pragma once

#include "process.h"

typedef struct {
    void *context;
    void *sockets[CY_N_CHANNELS];
    char *session;
    const char *key;
} CyWire;

#define CY_MAX_HISTORY_BYTES (1024u * 1024)
#define CY_MAX_INPUT_MESSAGE (128u * 1024)
#define CY_MAX_BUFFERS 64
#define CY_MAX_BYTES (64u * 1024 * 1024)

typedef struct {
    JsonObject *header;
    JsonObject *parent;
    JsonObject *metadata;
    JsonObject *content;
    char *header_json, *parent_json, *metadata_json, *content_json;
    GBytes **buffers;
    gsize n_buffers, size;
    gboolean reserved;  /* Stdin/history and misplaced replies bypass IOPub consumers. */
    const char *loss;  /* Static reason for a discarded multipart message. */
} CyMessage;

void cy_message_clear(CyMessage *message);
G_DEFINE_AUTO_CLEANUP_CLEAR_FUNC(CyMessage, cy_message_clear)

JsonObject *cy_parse_object(const char *data);
const char *cy_string(JsonObject *obj, const char *name);
char *cy_object_json(JsonObject *obj);
gboolean cy_wire_open(CyWire *wire, const CyProcess *process, GError **error);
void cy_wire_close(CyWire *wire);
gboolean cy_wire_send(CyWire *wire, CyChannel channel, const char *id,
                      const char *type, const char *content, GError **error);
gboolean cy_wire_send_full(CyWire *wire, CyChannel channel, const char *id, const char *type,
                           const char *parent, const char *content, const char *metadata, GBytes *const *buffers,
                           gsize n_buffers, GError **error);
/* Discarded messages (e.g. invalid signatures) have a NULL header. */
gboolean cy_wire_receive(CyWire *wire, CyChannel channel, CyMessage *message, GError **error);
