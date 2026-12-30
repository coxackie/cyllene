#pragma once

#include <cyllene/cyllene.h>

typedef enum { CY_SHELL, CY_IOPUB, CY_CONTROL, CY_STDIN, CY_N_CHANNELS } CyChannel;

typedef struct {
    GPid pid;
    int pidfd;
    char *path;
    char *ipc_prefix;
    char key[65];
    guint16 ports[CY_N_CHANNELS];
    gboolean by_message;
} CyProcess;

gboolean cy_process_start(CyProcess *process, const CylleneSpec *spec, const char *cwd,
                          CylleneTransport transport, GError **error);
gboolean cy_process_interrupt(const CyProcess *process, GError **error);
gboolean cy_process_wait_for_exit(const CyProcess *process, gint64 deadline);
void cy_process_unexpected_exit(CyProcess *process, GError **error);
gboolean cy_process_close(CyProcess *process, gint64 deadline, GError **error);

static inline int cy_remaining_ms(gint64 deadline)
{
    gint64 remaining = deadline - g_get_monotonic_time();
    return (int) CLAMP(remaining / 1000 + (remaining % 1000 > 0), 0, G_MAXINT);
}
