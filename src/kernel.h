#pragma once

#include "comm.h"
#include "input.h"

/* Internal session delivery only. No message outlives the batch callback. */
typedef struct {
    CylleneEvent events[8];
    CyCommDelivery comms[8];
    guint count;
    gint64 deadline;
    GCancellable *cancel;
} CyEventBatch;

typedef gboolean (*CyBatchFunc)(const CyEventBatch *batch, gpointer data, GError **error);

/* Also read on the owner context, before exit notification can dispatch. */
gboolean cy_kernel_disconnected(const CylleneKernel *kernel);

/* Worker only. */
void cy_kernel_disconnect(CylleneKernel *kernel);
void cy_kernel_observe(CylleneKernel *kernel, CylleneObservation observation);
void cy_kernel_attach(CylleneKernel *kernel, CyComms *comms);
gboolean cy_kernel_interrupt(CylleneKernel *kernel, gint64 deadline, GCancellable *cancel,
                             GError **error);
/* FALSE means the idle kernel has exited or monitoring failed. */
gboolean cy_kernel_wait_for_command(CylleneKernel *kernel, int wake_fd, GError **error);

CylleneResult cy_kernel_execute(CylleneKernel *kernel, const char *code,
                                const CylleneExecution *options, CyBatchFunc batch, CyInputRun *run,
                                GCancellable *cancellable, GError **error);
