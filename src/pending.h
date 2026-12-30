#pragma once

#include "process.h"

typedef struct {
    const char *session;
    const char *request;
    const char *reply_type;
    gboolean busy;
    gboolean idle;
    gboolean replied;
    gboolean ok;
    gboolean interrupted;
    gboolean invalid;
} CyPending;

gboolean cy_pending_accept(CyPending *pending, CyChannel channel, const CylleneEvent *event);

static inline gboolean cy_pending_done(const CyPending *pending)
{
    return pending->idle && pending->replied;
}
