#pragma once

#include "pending.h"
#include "wire.h"

typedef struct CyInputRun CyInputRun;

/* One slot per session. The worker publishes a run only while its prompt is
 * actionable. No reference from a retained handle back to a task/session. */
typedef struct {
    GMutex lock;
    int fd;
    CyInputRun *active;
    gboolean claimed;
    char *value;
    gsize length;
} CyMailbox;

/* Embedded in the execution task, never borrowed from a worker stack. */
struct CyInputRun {
    CylleneRunPolicy policy;
    gpointer data;
    CyMailbox *box;
    GTask *task;
    GSourceFunc dispatch;
    CylleneInput *shown;  /* Owner context only. */
    /* Worker only, read under box->lock by the owner while active. */
    CylleneInput *input;
    gint64 deadline;
    GCancellable *cancel, *interrupt;
    GSource *source;
    char *header;
    char *seen[65];
    guint count;
};

gboolean cy_input_claim(CyMailbox *box, CylleneInput *input, gboolean dismiss,
                        char *value, gsize length, GError **error);
void cy_input_dispatch(CyInputRun *run);
gboolean cy_input_route(CyInputRun *run, CylleneKernel *kernel, const CyPending *pending,
                        const CyMessage *message, gint64 deadline, GError **error);
void cy_input_update(CyInputRun *run, const CyPending *pending);
void cy_input_revoke(CyInputRun *run);
void cy_input_end(CyInputRun *run);
gboolean cy_input_respond(CyInputRun *run, CyWire *wire, CyProcess *process, gboolean *interrupt, GError **error);
