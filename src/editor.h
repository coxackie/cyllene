#pragma once

#include "wire.h"

typedef enum { CY_COMPLETE, CY_INSPECT, CY_IS_COMPLETE, CY_HISTORY } CyQueryKind;

typedef struct {
    CyQueryKind kind;
    char *id;
    gint64 deadline;
    GCancellable *dismiss;  /* Owned for session queries, NULL for blocking calls. */
    /* One passive IOPub message withdrawn when this query's wait ended. */
    CyMessage comm;
    gint comm_generation;
    union {
        struct { CylleneEditorRequest snapshot; guint detail; };
        CylleneHistoryRequest history;
    };
} CyQuery;

CyQuery *cy_query_create(CyQueryKind kind, guint timeout_ms);
CyQuery *cy_history_query_new(const CylleneHistoryRequest *request, GError **error);
CylleneHistory *cy_history_run(CylleneKernel *kernel, CyQuery *query, GCancellable *cancel, GError **error);
CyQuery *cy_query_new(CyQueryKind kind, const CylleneEditorRequest *request, guint detail);
void cy_query_free(CyQuery *query);
G_DEFINE_AUTOPTR_CLEANUP_FUNC(CyQuery, cy_query_free)

gpointer cy_query_run(CylleneKernel *kernel, CyQuery *query, GCancellable *cancel, GError **error);
GDestroyNotify cy_query_destroy_notify(CyQueryKind kind);

gboolean cy_kernel_query(CylleneKernel *kernel, CyQuery *query, const char *request_type,
                          const char *reply_type, const char *content, CyMessage *reply,
                          GCancellable *cancel, GError **error);
