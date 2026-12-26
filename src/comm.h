#pragma once

#include "wire.h"

typedef struct CyHandler CyHandler;

/* Lives on the worker until the session's last unref sends release. Only the
 * owner context touches handler. The worker never pins an idle session. */
typedef struct {
    GWeakRef session;
    GMainContext *owner;
    GCancellable *stop;
    int wake_fd, ack_fd;
    CyProcess *process;
    CyWire *wire;
    CyHandler *handler;
    gint generation;  /* Atomic; odd while subscribed. */
    GMutex lock;
    CylleneCommState state;
    char *request;
    gboolean interrupt, closed;
    /* Worker only. */
    gboolean busy, interrupted;
    gint64 deadline;
    char *recent[64 + 1];  /* NULL-terminated ring of successful sends. */
    guint next;
} CyComms;

typedef struct {
    const CyMessage *message;
    gint generation;
    const char *request;
    const GError *error;
} CyCommDelivery;

void cy_comms_clear(CyComms *c);
void cy_comms_set_handler(CyComms *c, CylleneCommFunc func, gpointer data, GDestroyNotify destroy);
gboolean cy_comms_deliver(CyComms *c, const CyCommDelivery *delivery);
void cy_comms_forward(CyComms *c, const CyCommDelivery *delivery);
gboolean cy_comms_forward_until(CyComms *c, const CyCommDelivery *delivery, gint64 deadline,
                                GCancellable *cancel, GError **error);
/* The worker has exactly one borrowed delivery (passive or execution) in flight. */
void cy_delivery_ack(CyComms *c);
gboolean cy_delivery_wait(CyComms *c, GSource *source, gint64 deadline, GCancellable *cancel, GError **error);
void cy_comms_route(CyComms *c, const CyMessage *message, const char *session,
                    const char *execution, CyCommDelivery *delivery);
void cy_comms_reset(CyComms *c);
void cy_comms_close(CyComms *c);
gboolean cy_comms_expire(CyComms *c);
gboolean cy_comms_tick(CyComms *c, CylleneKernel *kernel, gint64 deadline, GCancellable *cancel,
                       GError **error);
char *cy_comms_prepare(CyComms *c, GTask *task, const char *type, const char *content,
                       const char *metadata, GBytes *const *buffers, gsize n_buffers,
                       guint timeout_ms, GError **error);
gboolean cy_comms_send(CyComms *c, GTask *task, const gint *executions, GError **error);

static inline gboolean cy_comms_subscribed(CyComms *c)
{
    return c && (g_atomic_int_get(&c->generation) & 1);
}
