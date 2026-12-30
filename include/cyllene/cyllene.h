#pragma once

#include <gio/gio.h>
#include <json-glib/json-glib.h>

G_BEGIN_DECLS

typedef struct _CylleneSpec CylleneSpec;
typedef struct _CylleneKernel CylleneKernel;

/* Unref the returned array to release its specs and their borrowed strings. */
GPtrArray *cyllene_discover(void);
const char *cyllene_spec_id(const CylleneSpec *spec);
const char *cyllene_spec_display_name(const CylleneSpec *spec);
const char *cyllene_spec_language(const CylleneSpec *spec);

typedef struct {
    const char *session;
    const char *request;
    const char *type;
    JsonObject *content;
    /* Original JSON frame. Use this for lossless forwarding: JSON-GLib's
     * C strings cannot represent a decoded NUL inside a JSON string. */
    const char *content_json;
} CylleneEvent;

/* Runs inline for blocking execution, or on the submitting main context for
 * sessions. Only the first matching shell execute_reply is delivered; IOPub
 * output can follow until idle. All fields are borrowed for the callback only.
 * Return FALSE with an error to abort the session (e.g. a failed output sink). */
typedef gboolean (*CylleneEventFunc)(const CylleneEvent *event, gpointer data, GError **error);

typedef enum {
    CYLLENE_OK,
    CYLLENE_CELL_ERROR,  /* The kernel replied with a failure. It can still run code. */
    CYLLENE_FAILED       /* Transport, timeout or cancellation. Shut the kernel down. */
} CylleneResult;

typedef struct {
    guint timeout_ms;          /* Zero means no execution deadline. */
    GCancellable *interrupt;   /* Optional, one per request. Interrupts after busy. */
    CylleneEventFunc on_event;
    gpointer user_data;
} CylleneExecution;

typedef enum {
    CYLLENE_TRANSPORT_TCP,  /* IPv4 loopback (default) */
    CYLLENE_TRANSPORT_IPC   /* Local Unix-domain sockets */
} CylleneTransport;

/* Blocking API: keep each kernel on one worker thread, including destruction.
 * cwd may be NULL. A zero startup timeout selects the 60-second default.
 * The spec is only needed until start returns. This entry point uses TCP. */
CylleneKernel *cyllene_kernel_start(const CylleneSpec *spec, const char *cwd,
                                    guint timeout_ms, GCancellable *cancellable, GError **error);

/* Both transports use signed messages. A failed start is never retried
 * with a different transport. IPC requires a kernel that supports it. */
CylleneKernel *cyllene_kernel_start_with_transport(const CylleneSpec *spec, const char *cwd,
                                                   CylleneTransport transport, guint timeout_ms,
                                                   GCancellable *cancellable, GError **error);

/* Read-only snapshot of the successful startup probe. Optional strings are
 * NULL if missing or of the wrong type. The full reply content is available
 * as a sealed object and as the original JSON frame (including extensions). */
typedef struct {
    const char *protocol_version;
    const char *implementation;
    const char *implementation_version;
    const char *language_name;
    const char *language_version;
    const char *mimetype;
    const char *file_extension;
    /* NULL if unreported; otherwise a NULL-terminated list of advertised names. */
    const char *const *supported_features;
    JsonObject *content;
    const char *content_json;
} CylleneKernelInfo;

/* No I/O. The snapshot and its fields are borrowed until cyllene_kernel_free(),
 * including after shutdown. Use g_strv_contains() on a non-NULL feature list. */
const CylleneKernelInfo *cyllene_kernel_info(const CylleneKernel *kernel);

/* options may be NULL. Unlike options->interrupt, cancelling the operation
 * abandons the request and requires shutdown. Both tokens may be signalled
 * from another thread. Do not re-enter the kernel from the event callback. */
CylleneResult cyllene_kernel_execute(CylleneKernel *kernel, const char *code,
                                     const CylleneExecution *options,
                                     GCancellable *cancellable, GError **error);

/* Editor queries never execute code. Supply the whole UTF-8 cell. Both offsets
 * count Unicode code points from its start; use anchor = cursor_pos without a
 * selection. cell_id (optional), revision and token are opaque caller identity,
 * not sent to the kernel. Zero timeout selects a bounded 10-second default. */
typedef struct {
    const char *code;
    const char *cell_id;
    guint64 revision, token;
    gsize cursor_pos, anchor;
    guint timeout_ms;
} CylleneEditorRequest;

typedef struct {
    CylleneEditorRequest snapshot;
    const char *session, *request;  /* Wire session and request UUIDs. */
    JsonObject *message_metadata;
    JsonObject *content;
    const char *content_json;       /* Original signed content, including extensions. */
} CylleneEditorReply;

typedef struct {
    CylleneEditorReply reply;
    gsize cursor_start, cursor_end;  /* Half-open code-point range; may extend past the caret. */
    const char *const *matches;      /* NULL-terminated, in kernel order. */
    JsonObject *metadata;
} CylleneCompletion;

typedef struct {
    CylleneEditorReply reply;
    gboolean found;
    JsonObject *data, *metadata;     /* Uninterpreted MIME bundle and content metadata. */
} CylleneInspection;

typedef enum {
    CYLLENE_COMPLETE, CYLLENE_INCOMPLETE, CYLLENE_INVALID, CYLLENE_UNKNOWN
} CylleneCompletenessStatus;

typedef struct {
    CylleneEditorReply reply;
    CylleneCompletenessStatus status;
    const char *indent;             /* Exact spaces/tabs, NULL if absent or unusable. */
} CylleneCompleteness;

/* Blocking and finish functions return owned results, or NULL with GError.
 * All fields (including the copied snapshot, strings, arrays and sealed JSON
 * objects) are borrowed until the corresponding result is freed. */
void cyllene_completion_free(CylleneCompletion *result);
void cyllene_inspection_free(CylleneInspection *result);
void cyllene_completeness_free(CylleneCompleteness *result);
G_DEFINE_AUTOPTR_CLEANUP_FUNC(CylleneCompletion, cyllene_completion_free)
G_DEFINE_AUTOPTR_CLEANUP_FUNC(CylleneInspection, cyllene_inspection_free)
G_DEFINE_AUTOPTR_CLEANUP_FUNC(CylleneCompleteness, cyllene_completeness_free)

CylleneCompletion *cyllene_kernel_complete(CylleneKernel *kernel, const CylleneEditorRequest *request,
                                           GCancellable *cancellable, GError **error);
CylleneInspection *cyllene_kernel_inspect(CylleneKernel *kernel, const CylleneEditorRequest *request,
                                         guint detail_level, GCancellable *cancellable, GError **error);
CylleneCompleteness *cyllene_kernel_is_complete(CylleneKernel *kernel, const CylleneEditorRequest *request,
                                                GCancellable *cancellable, GError **error);

/* Explicit, idle-only kernel history. May include other notebooks and sessions.
 * n or [start,stop) width: 1..100. Zero timeout selects 10 s from submission.
 * Only SEARCH uses pattern (UTF-8 glob, at most 4096 bytes) and unique. */
typedef enum {
    CYLLENE_HISTORY_TAIL, CYLLENE_HISTORY_RANGE, CYLLENE_HISTORY_SEARCH
} CylleneHistoryAccess;

typedef struct {
    gsize struct_size;
    CylleneHistoryAccess access;
    gboolean raw, output, unique;
    gint64 session, start, stop;
    guint n, timeout_ms;
    const char *pattern;
    guint64 token;  /* Local view generation; never sent. */
} CylleneHistoryRequest;

#define CYLLENE_HISTORY_REQUEST_INIT { .struct_size = sizeof(CylleneHistoryRequest), \
                                       .access = CYLLENE_HISTORY_TAIL, .raw = TRUE, .n = 10 }

typedef struct _CylleneHistory CylleneHistory;
typedef struct {
    gint64 session, line;
    const char *input;
    JsonNode *output;  /* NULL if not requested; otherwise sealed JSON null or text. */
} CylleneHistoryRow;

CylleneHistory *cyllene_kernel_history(CylleneKernel *kernel, const CylleneHistoryRequest *request,
                                       GCancellable *cancellable, GError **error);
void cyllene_history_free(CylleneHistory *history);
G_DEFINE_AUTOPTR_CLEANUP_FUNC(CylleneHistory, cyllene_history_free)
/* IDs, rows and their fields are borrowed from the result. Rows are zero-based
 * in kernel order; out-of-range returns NULL. Treat all text as untrusted. */
const char *cyllene_history_session(const CylleneHistory *history);
const char *cyllene_history_request(const CylleneHistory *history);
guint64 cyllene_history_token(const CylleneHistory *history);
guint cyllene_history_count(const CylleneHistory *history);
const CylleneHistoryRow *cyllene_history_row(const CylleneHistory *history, guint index);

typedef enum { CYLLENE_INTERRUPT_SIGNAL, CYLLENE_INTERRUPT_MESSAGE } CylleneInterruptMode;
/* Observed in this kernel generation, not advertised support. Unset = unknown. */
typedef enum {
    CYLLENE_OBSERVED_INPUT = 1 << 0,
    CYLLENE_OBSERVED_PASSWORD = 1 << 1,
    CYLLENE_OBSERVED_HISTORY_TAIL = 1 << 2,
    CYLLENE_OBSERVED_HISTORY_RANGE = 1 << 3,
    CYLLENE_OBSERVED_HISTORY_SEARCH = 1 << 4
} CylleneObservation;
CylleneInterruptMode cyllene_kernel_interrupt_mode(const CylleneKernel *kernel);
guint cyllene_kernel_observations(const CylleneKernel *kernel);

/* Shutdown is idempotent. Check for abnormal exit during shutdown, including
 * while draining a request. Free also shuts down, but discards cleanup errors. */
gboolean cyllene_kernel_shutdown(CylleneKernel *kernel, GError **error);
void cyllene_kernel_free(CylleneKernel *kernel);
G_DEFINE_AUTOPTR_CLEANUP_FUNC(CylleneKernel, cyllene_kernel_free)

/* Nonblocking API. Iterate the submitting thread's default GMainContext through
 * completion. Use one context per session; cancellation tokens are thread-safe.
 * Discovery and startup callbacks have a NULL source; their finish functions
 * return owned results. Other callbacks receive the session as their source. */
void cyllene_discover_async(GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data);
GPtrArray *cyllene_discover_finish(GAsyncResult *result, GError **error);

#define CYLLENE_TYPE_SESSION (cyllene_session_get_type())
G_DECLARE_FINAL_TYPE(CylleneSession, cyllene_session, CYLLENE, SESSION, GObject)

/* Connect to "kernel-exited" after start_finish():
 * void callback(CylleneSession *, const GError *reason, gpointer user_data).
 * Unexpected idle exit is reported once on the startup context after worker
 * cleanup. The reason is borrowed. Start a fresh session to recover. Explicit
 * shutdown suppresses pending notices; execution failures use execute_finish().
 * The spec and cwd need only remain valid until start_async returns. */
void cyllene_session_start_async(const CylleneSpec *spec, const char *cwd,
                                 CylleneTransport transport, guint timeout_ms,
                                 GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data);
CylleneSession *cyllene_session_start_finish(GAsyncResult *result, GError **error);
/* Borrowed until the session is unreffed, including after shutdown. */
const CylleneKernelInfo *cyllene_session_info(CylleneSession *session);

CylleneInterruptMode cyllene_session_interrupt_mode(CylleneSession *session);
guint cyllene_session_observations(CylleneSession *session);
/* Local transport preparedness only; no probe or guarantee of kernel support. */
gboolean cyllene_session_stdin_ready(CylleneSession *session);

/* Opt-in IOPub delivery on the startup context. All fields are borrowed for
 * this call only. session/request are parent IDs, either may be NULL. Binary
 * frames are ordered, may be empty and are NOT covered by Jupyter's HMAC. */
typedef struct {
    const char *type, *session, *request;
    const char *header_json, *parent_json, *metadata_json, *content_json;
    GBytes *const *buffers;
    gsize n_buffers;
} CylleneCommEvent;

/* All comm_open/msg/close, regardless of parent. Status and output only for
 * this session's current execution or recent comm sends. TRUE consumes the
 * message before on_event, except status (always delivered and processed). */
typedef gboolean (*CylleneCommFunc)(const CylleneCommEvent *event, gpointer data);
/* Call on the startup context. NULL func detaches. Replacing the handler or
 * shutting down releases its data after the last in-progress callback. */
void cyllene_session_set_comm_handler(CylleneSession *session, CylleneCommFunc func,
                                      gpointer data, GDestroyNotify destroy);

typedef enum {
    CYLLENE_COMM_READY, CYLLENE_COMM_PENDING, CYLLENE_COMM_BUSY, CYLLENE_COMM_TIMED_OUT
} CylleneCommState;

/* One outstanding send per subscribed session. Returns a newly allocated
 * msg_id or NULL on immediate rejection; always finish the async result.
 * JSON strings are copied, immutable buffers retained. NULL metadata = {}.
 * Zero timeout selects 10 seconds to matching idle. Success means sent, not
 * acknowledged. PENDING/BUSY/TIMED_OUT block new sends but allow queuing Run.
 * Run waits for idle or timeout recovery within its own execution budget.
 * Listen for "comm-error" (session, nullable request ID, borrowed GError,
 * data): NULL ID indicates lost IOPub data; invalidate dependent state. */
char *cyllene_session_send_comm_async(CylleneSession *session, const char *type,
                                      const char *content_json, const char *metadata_json,
                                      GBytes *const *buffers, gsize n_buffers, guint timeout_ms,
                                      GAsyncReadyCallback callback, gpointer data);
gboolean cyllene_session_send_comm_finish(CylleneSession *session, GAsyncResult *result,
                                          GError **error);
/* Send gate only, not liveness. Disconnect and shutdown retire outstanding
 * comms before kernel-exited or shutdown completion. READY on a closed
 * session does not acknowledge delivery or permit sends (G_IO_ERROR_CLOSED). */
CylleneCommState cyllene_session_comm_state(CylleneSession *session);
/* Request a recoverable interrupt of this send only, once busy. FALSE if
 * stale or already requested. The ID retires before the next Run is sent.
 * Interrupt failures use "comm-error" and require a new session. */
gboolean cyllene_session_interrupt_comm(CylleneSession *session, const char *request);

/* FIFO. Code and options are copied and tokens retained. The caller keeps both
 * user data pointers valid through completion. Events run at default idle
 * priority, in order, one callback per message before completion. A single
 * dispatch may deliver several events. Return promptly and never wait for the
 * worker in a callback.
 * Cancelling a queued request skips it. Once active, cancel abandons the session;
 * use options->interrupt for recoverable interruption instead. */
void cyllene_session_execute_async(CylleneSession *session, const char *code,
                                   const CylleneExecution *options, GCancellable *cancellable,
                                   GAsyncReadyCallback callback, gpointer data);
CylleneResult cyllene_session_execute_finish(CylleneSession *session, GAsyncResult *result,
                                             GError **error);

/* Optional session input. Borrowed handle on the submission context; retain
 * for a later action. CLOSED revokes a displayed OPEN before execute_finish;
 * it is not a receipt. A retained handle does not retain its session. */
typedef struct _CylleneInput CylleneInput;
typedef enum { CYLLENE_INPUT_OPEN, CYLLENE_INPUT_CLOSED } CylleneInputEvent;
typedef void (*CylleneInputFunc)(CylleneSession *, CylleneInput *, CylleneInputEvent, gpointer);
typedef struct {
    gsize struct_size;
    CylleneInputFunc on_input;  /* NULL disables stdin. Uses execution.user_data. */
    guint input_timeout_ms;     /* Zero selects 120 s, never past the execution deadline. */
    gboolean no_history;        /* Request store_history:false, independent of stdin. */
} CylleneRunPolicy;
#define CYLLENE_RUN_POLICY_INIT { .struct_size = sizeof(CylleneRunPolicy) }

CylleneInput *cyllene_input_ref(CylleneInput *input);
void cyllene_input_unref(CylleneInput *input);
G_DEFINE_AUTOPTR_CLEANUP_FUNC(CylleneInput, cyllene_input_unref)
const char *cyllene_input_session(const CylleneInput *input);
const char *cyllene_input_execution(const CylleneInput *input);
const char *cyllene_input_id(const CylleneInput *input);
const char *cyllene_input_prompt(const CylleneInput *input);
gboolean cyllene_input_password(const CylleneInput *input);

/* Same finish as execute_async. NULL policy = defaults. A responder requires
 * a finite execution timeout. Never echo a password; cancel if unable to mask.
 * Return promptly; do not run a nested loop or wait for a person in callbacks. */
void cyllene_session_execute_full_async(CylleneSession *session, const char *code,
                                        const CylleneExecution *options, const CylleneRunPolicy *policy,
                                        GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data);
/* Nonblocking one-shot actions on the owner context. TRUE = claimed locally.
 * _take consumes a writable g_malloc buffer even on error (length bytes, no
 * terminator required, single-line UTF-8, 0..16384 bytes). Cancellation requests
 * a recoverable execution interrupt, never an empty or synthetic answer. */
gboolean cyllene_session_reply_input_take(CylleneSession *session, CylleneInput *input,
                                          char *value, gsize length, GError **error);
gboolean cyllene_session_cancel_input(CylleneSession *session, CylleneInput *input, GError **error);

/* History shares the latest-only idle lane with editor queries. An accepted
 * comm, Run, newer query or shutdown supersedes either kind of work. */
void cyllene_session_history_async(CylleneSession *session, const CylleneHistoryRequest *request,
                                   GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data);
CylleneHistory *cyllene_session_history_finish(CylleneSession *session, GAsyncResult *result,
                                               GError **error);
gboolean cyllene_session_history_is_current(CylleneSession *session, const CylleneHistory *history,
                                            guint64 token);

/* Idle only: G_IO_ERROR_PENDING during execution. A newer query, Run or
 * shutdown supersedes outstanding editor work, without interrupting the kernel.
 * Inputs are copied before return. Inspection detail_level must be 0 or 1.
 * Use a fresh cancellable per query; cancellation also invalidates a delivered
 * reply for editor_is_current(). The session retains it until superseded. */
void cyllene_session_complete_async(CylleneSession *session, const CylleneEditorRequest *request,
                                    GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data);
CylleneCompletion *cyllene_session_complete_finish(CylleneSession *session, GAsyncResult *result,
                                                   GError **error);
void cyllene_session_inspect_async(CylleneSession *session, const CylleneEditorRequest *request,
                                   guint detail_level, GCancellable *cancellable,
                                   GAsyncReadyCallback callback, gpointer data);
CylleneInspection *cyllene_session_inspect_finish(CylleneSession *session, GAsyncResult *result,
                                                 GError **error);
void cyllene_session_is_complete_async(CylleneSession *session, const CylleneEditorRequest *request,
                                       GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data);
CylleneCompleteness *cyllene_session_is_complete_finish(CylleneSession *session, GAsyncResult *result,
                                                        GError **error);
/* Recheck just before use with the live cell snapshot, not its position. */
gboolean cyllene_session_editor_is_current(CylleneSession *session, const CylleneEditorReply *reply,
                                           const CylleneEditorRequest *current);

/* Stop accepting work, cancel unfinished requests and clean up on the worker.
 * Shutdown is idempotent and cannot itself be cancelled. Check shutdown_finish
 * for abnormal exit during cleanup, even after cancellation. Pending operations hold
 * references: explicitly shut down before releasing a busy session. */
void cyllene_session_shutdown_async(CylleneSession *session, GAsyncReadyCallback callback,
                                    gpointer data);
gboolean cyllene_session_shutdown_finish(CylleneSession *session, GAsyncResult *result,
                                         GError **error);

G_END_DECLS
