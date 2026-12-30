# Cyllene C API

[Cyllene](../README.md) · [Build and install](GUIDE.md) · [Testing](TESTING.md)

Use the [blocking API](#blocking-api) on a dedicated thread or the
[asynchronous API](#asynchronous-api) with a GLib main loop. Both can start
local kernels, run code and report output without GTK. Only start trusted
kernels: their code runs with your permissions.

- [Linking](#linking) · [Kernel information](#kernel-information) · [Protocol and limits](#protocol-and-limits)
- [Input](#interactive-session-input) · [History](#kernel-history) · [Comms](#session-comms) · [Editor queries](#editor-queries)

## Linking

Include `<cyllene/cyllene.h>`. The installed `cyllene.pc` reports the release version and a separate `public_api=0.1` marker for this beta. Match the marker exactly; it is not a minimum version. Earlier private builds can have the same or higher version and the same SONAME (`libcyllene.so.0`). **Check the marker as well as the version** and keep the headers, library and CLI from the same installation.

```sh
pkg-config --modversion cyllene             # 0.1.1
pkg-config --variable=public_api cyllene    # 0.1
pkg-config --atleast-version=0.1.0 cyllene &&
    test "$(pkg-config --variable=public_api cyllene)" = 0.1 &&
    cc -std=c23 client.c -o client $(pkg-config --cflags --libs cyllene)
```

In the source tree, see `include/cyllene/cyllene.h` for ownership and `src/cli.c` for a complete consumer. To link without installing, use `-Iinclude`, `-Lbuild -lcyllene` and the pkg-config flags for `gio-2.0 json-glib-1.0`. Make `build/` visible to the dynamic loader at runtime.

## Blocking API

1. `cyllene_discover()` returns a `GPtrArray` owning its `CylleneSpec` entries. `cyllene_kernel_start()` retains its original TCP behavior. To select a transport per kernel, use `cyllene_kernel_start_with_transport(spec, cwd, CYLLENE_TRANSPORT_IPC, 0, cancellable, &error)` or specify `CYLLENE_TRANSPORT_TCP`. The array may be unreffed once startup returns.
2. Keep all operations for a kernel on one worker thread. Call `cyllene_kernel_execute()` serially. The synchronous event callback borrows its fields; copy any data needed later. `content_json` is the original authenticated content frame, including values not representable as JSON-GLib C strings. Do not block a UI thread or re-enter the kernel in callbacks.
3. From another thread, cancel the request's `CylleneExecution.interrupt` token to interrupt after `busy` and keep collecting its reply and idle status. Use a fresh token for each request. Cancelling the separate operation token abandons the run instead. `CYLLENE_CELL_ERROR` is recoverable; `CYLLENE_FAILED` requires shutdown.
4. Call `cyllene_kernel_shutdown()` to check cleanup errors and `cyllene_kernel_free()` to release the handle. `g_autoptr(CylleneKernel)` also shuts down on scope exit. To restart, shut down and start again. Do not independently reap children owned by Cyllene.

## Asynchronous API

`CylleneSession` is a `GObject` for applications with a GLib main loop. Each session owns one worker thread for the kernel process and ZeroMQ sockets. There is no GTK dependency. Use one thread-default `GMainContext` per session (multiple sessions can share the same context). Keep it running through shutdown. See the `async_trial()` callbacks in `tests/test-live.c` for a complete example.

1. Call `cyllene_discover_async()` and select a trusted spec from the owned array returned by `cyllene_discover_finish()`. Discovery checks for cancellation around the directory scan, not inside each filesystem call.
2. Call `cyllene_session_start_async(spec, cwd, transport, timeout_ms, cancel, callback, data)`. The call retains the spec and copies `cwd`, so the discovery array can be released immediately. `cyllene_session_start_finish()` returns an owned session. `cyllene_session_info()` borrows its startup snapshot until the last unref.
3. Call `cyllene_session_execute_async(session, code, &options, cancel, callback, data)` for each cell. Requests execute in submission order. The timeout starts when the worker begins the request, not while queued. Code and `CylleneExecution` are copied; tokens are retained. Keep callback data alive until completion. Each event is borrowed for its callback only. Events run at `G_PRIORITY_DEFAULT_IDLE` so input and redraw work can run first; completion callbacks retain normal priority. Return promptly; never wait for a worker or another callback on this context.
4. Call `cyllene_session_execute_finish()` in the completion callback, after the request's events. `CYLLENE_CELL_ERROR` allows the next cell to run. Cancel `options.interrupt` to interrupt without abandoning the kernel. Cancelling a queued operation skips it when dequeued. Active operation cancellation, timeout or an event callback failure requires shutdown; subsequent requests fail with `G_IO_ERROR_CLOSED`.
5. `cyllene_session_shutdown_async(session, callback, data)` stops new submissions, cancels unfinished work and performs cleanup on the worker. Check `cyllene_session_shutdown_finish()` before leaving the main loop. Shutdown is idempotent and not cancellable. Release the session with `g_object_unref()` (or `g_autoptr`). Outstanding tasks retain it, so explicitly request shutdown for a busy session. Dropping the last reference to an idle session schedules cleanup without blocking, but cannot report cleanup errors. Start a new session to restart.

Each async callback receives a `GAsyncResult` for the corresponding `_finish()` function. Discovery and startup have a `NULL` source object; execution and shutdown pass the session. Use the callback data for a stable notebook/cell identifier, not a mutable cell index.

Connect `g_signal_connect(session, "kernel-exited", G_CALLBACK(on_kernel_exited), data)` immediately after `cyllene_session_start_finish()` succeeds. The callback signature is `void on_kernel_exited(CylleneSession *session, const GError *reason, gpointer data)`. The error is borrowed for the call. Use `g_signal_connect_object()` for a GObject owner or disconnect before freeing `data`.

The signal is delivered once on the startup context after unexpected exit between executions, including when an editor or history query loses its kernel. The worker monitors the child even while this context is busy. If it detects idle exit before a Run is submitted, it posts the exit notice before completing that Run with `G_IO_ERROR_CLOSED`. Explicit shutdown suppresses a pending notification, not the rejected Run's result. Death during execution is reported by `execute_finish()` instead. If the worker has reaped the child, it cleans up the connection before returning the failed Run. Always finish outstanding requests. Discard stale suggestions, release the dead session and start a new one to recover. The startup snapshot remains valid until the last unref. Another shutdown is safe but not required after this signal.

Only one batch per session can await delivery. After a stream message, the worker can collect already available IOPub messages without waiting for more. It stops at eight events, after 64 KiB of wire data (the last message is never split), when shell input is pending or after a non-stream message. Each message retains its own callback and original JSON. The main loop yields between callbacks after about 200 µs of work per session. This cannot preempt a slow callback. Cancellation and deadlines can withdraw undelivered events even if the main loop never reaches idle priority. The blocking API still delivers one message at a time.

## Interactive session input

Opt in **for one Run**. Use a fresh `GCancellable` for `interrupt`, a finite execution deadline, and a responder that can handle both normal and masked input. The policy and execution are copied. `NULL` policy is equivalent to `cyllene_session_execute_async()`; `NULL` responder keeps stdin disabled. Finish with the existing `cyllene_session_execute_finish()`.

```c
CylleneExecution execution = { .timeout_ms = 180000, .interrupt = interrupt,
                               .on_event = on_event, .user_data = cell };
CylleneRunPolicy policy = CYLLENE_RUN_POLICY_INIT;
policy.on_input = on_input;
policy.no_history = TRUE;
cyllene_session_execute_full_async(session, code, &execution, &policy, cancel, done, cell);
```

`on_input(CylleneSession *, CylleneInput *, CylleneInputEvent, gpointer)` uses `execution.user_data`. Keep it alive through completion. Callbacks run on the submission context. **Return immediately**: don't wait for a user or spin a nested loop. Keep the context running through shutdown.

- `CYLLENE_INPUT_OPEN` borrows an immutable handle. Use `cyllene_input_ref()` / `cyllene_input_unref()` (or `g_autoptr`) to retain it for a later action. `cyllene_input_session()`, `_execution()` and `_id()` identify the client session, execution and prompt. Bind it to the original view and Run generation, not current focus. The handle doesn't keep the session alive.
- Show `cyllene_input_prompt()` literally as **untrusted** text with trusted kernel identification. Check `cyllene_input_password()` before presentation. Use a transient, non-echoing entry without reveal, clipboard export, undo, suggestions, history or plaintext accessibility for passwords. If unavailable, cancel. Never route an answer through the editor, comms, notebook, logs or saved state.
- On the owner context, `cyllene_session_reply_input_take(session, handle, value, byte_length, &error)` consumes a writable `g_malloc` allocation on **all** paths. Supply exactly the bytes to send, without Enter: valid single-line UTF-8, no NUL, at most 16 KiB. `g_strdup("")` with length zero is a real answer. Clear the entry immediately. `cyllene_session_cancel_input(session, handle, &error)` instead requests the execution's recoverable interrupt; it never sends a sentinel or cancels a caller token.
- Both calls are nonblocking, one-shot local admissions, **not** delivery receipts. Invalid input returns `G_IO_ERROR_INVALID_ARGUMENT`; already claimed returns `PENDING`; stale, revoked or foreign returns `CLOSED`. Never retry an ambiguous send. `CYLLENE_INPUT_CLOSED` pairs with a delivered OPEN before completion, even on failure. Destroy the presentation and release the handle. A withdrawn, undispatched OPEN has no CLOSED.

The single worker connects stdin with the shell routing identity and checks local socket writability before an interactive execution (up to 5 s within its budget). A signed prompt may arrive before matching busy but is not presented until busy. The worker accepts one prompt at a time, up to 64 distinct IDs per execution, with a 16 KiB prompt, 16 KiB original header, 1 KiB ID and 128 KiB total message limit. The response slot is separate from queued commands and output acknowledgements. A fresh signed `input_reply` uses the exact prompt header as parent. Neither prompts nor replies become execution or comm events.

`input_timeout_ms` starts at receipt, defaults to 120 s and cannot extend the execution deadline. The first execution reply **or** idle revokes the handle; both are needed for completion. Dismissal or `interrupt` revokes unsent input and uses the selected interrupt mode once, after busy, with up to 5 s for recovery within the Run budget. The actual shell outcome wins, even if the kernel catches the interrupt. An already committed answer cannot be recalled. Active cancellation, timeout, malformed/conflicting prompts, child death or transport failure invalidate the session; the worker attempts bounded cleanup. Finish outstanding operations and shut down as usual, then start fresh. Bad policy or missing interactive deadline is rejected before submission.

`cyllene_session_stdin_ready()` reports local preparedness only. `cyllene_session_interrupt_mode()` / `cyllene_kernel_interrupt_mode()` return the selected signal or message mode. `cyllene_session_observations()` / `cyllene_kernel_observations()` return a mask of observed `CYLLENE_OBSERVED_INPUT`, `PASSWORD` and successful `HISTORY_TAIL`, `HISTORY_RANGE`, `HISTORY_SEARCH` operations. Unset means **unknown**. This is per kernel generation, independent of `supported_features`; there are no automatic probes.

All answers are sensitive. Cyllene wipes the transferred buffer and its own serialized value on release; this is not guaranteed erasure in the UI, allocator, ZeroMQ or kernel. HMAC does **not** encrypt. A trusted kernel can still echo, log or persist answers, mislabel a prompt or ignore `no_history`. This flag requests `store_history:false` independently of stdin and does not suppress output, erase earlier history or guarantee privacy.

## Kernel history

Kernel history can span documents, sessions and users of a profile. Request it **only** with explicit user permission and action. Do not log, persist, cache or auto-execute rows. Render previews literally and insert only on explicit selection. Never include stdin in document navigation.

```c
CylleneHistoryRequest request = CYLLENE_HISTORY_REQUEST_INIT;  /* raw tail, 10 rows, no output */
request.token = view_generation;
cyllene_session_history_async(session, &request, cancel, history_ready, view);
```

- `CYLLENE_HISTORY_TAIL` takes `n` (1–100); `CYLLENE_HISTORY_SEARCH` takes `n`, UTF-8 glob `pattern` (up to 4096 bytes) and `unique`. `CYLLENE_HISTORY_RANGE` takes numeric history `session` (not the wire UUID) and nonnegative `[start,stop)` of width 1–100. Current-session `0` and negative relative sessions depend on the kernel. `raw` requests original versus transformed input; `output` requests output pairs. Only mode-relevant fields go on the wire.
- Use `cyllene_session_history_finish()` or blocking `cyllene_kernel_history()`. Both return an owned `CylleneHistory` (`g_autoptr` or `cyllene_history_free()`). `cyllene_history_session()`, `_request()` and `_token()` give the wire IDs and local token. Iterate `cyllene_history_count()` ordered rows with `cyllene_history_row(history, index)`. Each borrowed `CylleneHistoryRow` has signed 64-bit `session` and `line`, `input` and `output` (absent pointer, sealed JSON null, or sealed string). Empty success is valid. The reply limit is 100 rows and 1 MiB including envelope.
- Sessions copy requests on submission. History and editor queries share one latest-only lane. A newer query, accepted comm, Run, cancellation or shutdown dismisses pending work; this never interrupts the kernel or retracts an already sent message. Check `cyllene_session_history_is_current(session, history, view_generation)` again before use. Use a fresh cancellable per query. Runs and pending/busy/timed-out comms reject new queries with `G_IO_ERROR_PENDING`.
- The default 10 s deadline starts at submission and covers both matching shell reply and IOPub idle, in either order. Invalid request (`INVALID_ARGUMENT`), rejection/abort (`FAILED`), malformed reply (`INVALID_DATA`), timeout (`TIMED_OUT`) and dismissal (`CANCELLED`) need not kill a healthy session. A missing reply does not prove lack of support. Exit or connection loss requires replacement. No execution fallback.

## Session comms

Subscribe **after `start_finish()` and before the first Run**, using the same thread-default context for all session calls. Keep this context running. `cyllene_session_set_comm_handler(session, func, data, destroy)` replaces the single subscription. Passing `NULL, NULL, NULL` detaches it. The destroy notifier runs when replaced, on shutdown or final release, after any call in progress. Do not retain the session in handler data without breaking the cycle. Disconnect signal handlers separately. See `tests/test-comm-live.c` for a complete client.

```c
static void sent(GObject *source, GAsyncResult *result, gpointer data)
{
    (void)data;
    g_autoptr(GError) error = NULL;
    if (!cyllene_session_send_comm_finish(CYLLENE_SESSION(source), result, &error))
        g_warning("Comm not sent: %s", error->message);
}

/* In the session owner, with a subscribed handler and a known open ID: */
g_autofree char *request = cyllene_session_send_comm_async(
    session, "comm_msg", "{\"comm_id\":\"probe-id\",\"data\":{\"value\":7}}",
    NULL, NULL, 0, 0, sent, NULL);
```

`send_comm_async(session, type, content_json, metadata_json, buffers, n_buffers, timeout_ms, callback, data)` returns a **newly allocated request UUID** on admission, not a receipt. Keep it for correlation and interruption; free with `g_free`. `NULL` means immediate rejection. Either way, finish the async result once. `TRUE` from `send_comm_finish()` means ZeroMQ accepted the multipart, **not** that the callback ran or that a model changed. No `execute_request`, history, shell reply, echo or `comm_info_request` is involved.

- Send `comm_open`, `comm_msg` or `comm_close`. Supply complete UTF-8 JSON object frames, including `comm_id`, `data` and, for an open, `target_name`. `NULL` metadata means `{}`. The strings are copied verbatim; JSON validation runs on the worker. An optional `GBytes *parts[]` array is copied by retaining its elements, so the caller may release them immediately. An empty frame is a zero-size `GBytes`, not a NULL pointer.
- `gboolean func(const CylleneCommEvent *e, gpointer data)` borrows `type`, `session` and `request` (the **parent** session and message IDs, independently nullable), `header_json`, `parent_json`, `metadata_json`, `content_json`, `buffers[0..n_buffers)` and `n_buffers`. Copy strings or `g_bytes_ref()` attachments before returning if needed. All four signed frames preserve original bytes, including JSON escapes and whitespace. Binary frames are **not signed** by Jupyter. Validate buffer paths, sizes and contents before use.
- Receive **all** `comm_open`, `comm_msg` and `comm_close` on IOPub regardless of parent. Identify the target on open. The participating client, not Cyllene, owns a directory keyed by session generation and `comm_id`. Ignore duplicate opens, stale IDs and traffic after close. For an unknown target, arrange **one** `comm_close` for that ID when sending is possible. An unsupported model on a known target is not an unknown target. Detach and discard the directory, captures and unsent work on failure, replacement or restart.
- Also receive `status`, `stream`, `error`, `display_data`, `execute_result`, `update_display_data` and `clear_output` matching **both** parent IDs of the current execution or any of the last 64 successful comm sends, including after comm idle. No arbitrary orphan output goes to the cell. A comm with an old parent can update a model but does not establish a capture for that parent. Only explicitly capture output matching a live request. The subscription runs **before** `CylleneExecution.on_event`, in IOPub order, even during stream read-ahead and editor waits. Return `TRUE` for handled comms and captured output to prevent duplicate normal delivery. `status` always participates in completion and reaches the execution callback for its execution, regardless of the return value. Return `FALSE` for ordinary cell output. There is no second capture hook needed in the execution callback. Shell replies and `execute_input` stay on the normal path.

### Scheduling, errors and recovery

`cyllene_session_comm_state(session)` reports the **send gate, not session liveness**. `CYLLENE_COMM_READY` means no comm is outstanding. Disconnect and shutdown retire the gate, including a timed-out request, before `kernel-exited` or shutdown completion. This is not a matching idle or proof of delivery. A closed session rejects sends with `G_IO_ERROR_CLOSED` and interrupts return `FALSE`. Discard outstanding edits on exit; a fresh session never replays them.

Send only on a live, subscribed session when `CYLLENE_COMM_READY` **and** there is no Run queued or active. One send reserves `CYLLENE_COMM_PENDING` until a matching `busy` (`CYLLENE_COMM_BUSY`) or `idle` (`READY`). No second send or editor query is queued behind it (`G_IO_ERROR_PENDING`). Sends dismiss editor work. An explicit Run supersedes unsent comm work (`G_IO_ERROR_CANCELLED`). For a sent callback, the worker keeps Run off the shell until it retires the callback’s interrupt ID, normally on matching idle. This wait counts against the execution timeout. Stop cancels pending work. Defer required closes until `execute_finish()` or comm idle. For sliders coalesce **unsent** values in the client and retry the final one when ready; never automatically retry an ambiguous send or duplicate a button action.

Connect `"comm-error"` with `void callback(CylleneSession *session, const char *request, const GError *error, gpointer data)`. All arguments are borrowed. A **NULL request** means a whole IOPub message was discarded (bad framing, signature, signed JSON or limit); invalidate affected state rather than applying further deltas to a possibly incomplete model. A non-NULL request identifies a callback deadline or interrupt error, not a cell failure. Kernel `error` output is a normal subscribed event. Keep listening for `kernel-exited` and always check `execute_finish()`.

`timeout_ms` counts from wire send to matching idle; zero selects 10 s. Missing busy is tolerated. Missing idle reports `G_IO_ERROR_TIMED_OUT` once and blocks automatic sends (`CYLLENE_COMM_TIMED_OUT`), **not** a successful computation or a session cancellation. A late idle restores admission. For a timed-out callback, an explicit Run retires the ID immediately if no busy was seen, or allows one more second for interruption if busy. This does not prove the callback finished. Late output still follows its original parent.

`cyllene_session_interrupt_comm(session, request)` requests a recoverable signal or control-channel interrupt once busy, even after timeout or while Run is waiting. It returns `FALSE` for stale or repeated requests. A kernel that never reports busy cannot safely be signalled. After issuing an interrupt, Cyllene requires a successful signal or control reply and matching callback idle before sending Run. A failed interrupt closes the session; a waiting Run allows up to five seconds for idle after interruption, subject to its own deadline. If recovery fails, shut down and restart. Never run code as an automatic probe. For a cell already executing use its own `CylleneExecution.interrupt` token instead.

The worker polls IOPub with the command eventfd and child pidfd while subscribed; only an outstanding send adds a deadline, not a periodic timer. Delivery is acknowledged before the next batch, even outside execution. Cyllene holds at most one inbound batch (64 KiB read-ahead plus one intact message) and one outbound comm. Multipart input is limited to 80 frames including routing, 64 binary attachments and 64 MiB total. The same attachment limit and a 64 MiB budget minus 1 KiB for framing apply to the outgoing JSON plus buffers. Rejected multiparts are drained. These are client wire-byte limits, not limits on JSON expansion, client-retained data, or ZeroMQ's queues. PUB/SUB cannot detect messages dropped upstream or a connection discarded by ZeroMQ's own per-frame limit. Keep callbacks short and do not block the owner context.

## Editor queries

Use an **already running, idle** kernel. Pass the entire unchanged UTF-8 cell, including text after the caret. Both `cursor_pos` and the selection `anchor` count Unicode code points from the start of the cell, not bytes, UTF-16 units or columns. Use the same position twice without a selection. The cell ID, revision, token and anchor stay local.

```c
CylleneEditorRequest request = {
    .code = "(* 😀 *)\nπ + Integra", .cell_id = "cell-7", .revision = 3, .token = 9,
    .cursor_pos = 19, .anchor = 19, .timeout_ms = 20000
};
g_autoptr(GError) error = NULL;
g_autoptr(CylleneCompletion) result = cyllene_kernel_complete(kernel, &request, NULL, &error);
if (result && result->matches[0]) {
    const char *code = result->reply.snapshot.code;
    const char *start = g_utf8_offset_to_pointer(code, result->cursor_start);
    const char *end = g_utf8_offset_to_pointer(code, result->cursor_end);
    g_autofree char *prefix = g_strndup(code, start - code);
    g_autofree char *preview = g_strconcat(prefix, result->matches[0], end, NULL);
    g_print("%s\n", preview);
}
```

| Blocking call | Async pair (`cyllene_session_` prefix) | Owned result |
| --- | --- | --- |
| `cyllene_kernel_complete` | `complete_async` / `complete_finish` | `CylleneCompletion`: ordered, NULL-terminated matches, metadata and a checked half-open range `[cursor_start, cursor_end)`. Empty matches are normal; the end can extend past the caret. |
| `cyllene_kernel_inspect` | `inspect_async` / `inspect_finish` | `CylleneInspection`: `found`, MIME bundle `data` and metadata. Pass detail 0 or 1 after the request. Clear old help if not found; display `text/plain` literally, never as markup. |
| `cyllene_kernel_is_complete` | `is_complete_async` / `is_complete_finish` | `CylleneCompleteness`: complete, incomplete, invalid or unknown. `indent` preserves exact spaces/tabs for incomplete input, or is NULL. This is advice, never a decision to run. |

Blocking and finish calls return NULL with `GError` on failure. Use `g_autoptr` or `cyllene_completion_free`, `cyllene_inspection_free` or `cyllene_completeness_free`. Each result owns all its fields, including the copied snapshot, strings, arrays, sealed JSON objects, envelope `message_metadata`, content and original signed `content_json`. Do not free nested values separately.

For example, submit `cyllene_session_complete_async(session, &request, cancel, callback, data)`. The request is copied before return. On the submitting thread-default context, call `cyllene_session_complete_finish(session, result, &error)`. Before displaying **and** accepting a reply, call `cyllene_session_editor_is_current(session, &completion->reply, &current)` with the live snapshot and current session. Use a stable cell ID, advance the revision on edits and change the token for each request. Cancel on dismissal, deletion, cell conversion or document replacement. Use a fresh `GCancellable` per query; the session retains the latest one so cancellation can invalidate even a delivered result. A newer query, Run or shutdown supersedes editor work without interrupting the kernel. An active or queued execution returns `G_IO_ERROR_PENDING` for new queries.

Zero `timeout_ms` selects 10 seconds; allow more for cold analysis. The deadline starts at submission and covers both the matching shell reply and IOPub idle in either order. Invalid input (`G_IO_ERROR_INVALID_ARGUMENT`), malformed editor replies (`INVALID_DATA`), rejection (`NOT_SUPPORTED`), timeout (`TIMED_OUT`) and dismissal (`CANCELLED`) do not require restarting a healthy session. Fall back to normal editing. A lost connection or child exit requires shutdown and a fresh session. Dismissing a query stops the client's wait; it cannot retract work already sent to the kernel.

## Kernel information

`cyllene_kernel_info()` reads the startup snapshot without sending another request. The returned `CylleneKernelInfo` and all its fields are borrowed until `cyllene_kernel_free()`, even after shutdown. Copy fields that need to outlive the kernel. Missing or incorrectly typed optional strings are `NULL`. The feature list contains only string entries, including unknown names.

```c
const CylleneKernelInfo *info = cyllene_kernel_info(kernel);
if (info->supported_features && g_strv_contains(info->supported_features, "debugger"))
    g_print("The kernel advertises a debugger.\n");
```

`info->content` is the complete sealed `JsonObject` for nested fields such as `language_info.codemirror_mode` and `help_links`. Use `info->content_json` for the original authenticated content frame, including escaped NULs. Advertised features describe the kernel, not functionality implemented by this client.

## Protocol and limits

- Cyllene starts and owns local kernels. It does not connect to remote servers or attach to existing kernels. Discovery does not establish compatibility. Interrupts, history, editor queries, comms and IPC depend on the kernel implementation.
- The CLI is noninteractive: it does not answer stdin prompts or render rich output. Code arguments may appear in shell history or process listings. Do not pass secrets on the command line.
- Only use trusted kernelspecs and code. Kernels run as your user, not in a sandbox. Both transports use private connection files (0600) and HMAC-SHA256, which authenticates messages but **does not encrypt** traffic. TCP endpoints are restricted to `127.0.0.1`. Recent ipykernel versions warn about TCP.
- IPC uses a unique private directory (0700) for the connection file and five `ipc://<prefix>-<number>` sockets. Cyllene removes the expected entries on shutdown and failed startup. The socket path must fit Linux's 107-byte limit. If necessary, set `TMPDIR` to a shorter absolute UTF-8 path.
- Startup requires a successful `kernel_info_reply` and IOPub idle for the **same** probe, in either order. Cyllene retries partial handshakes within the startup deadline. It tracks the current probe and one earlier candidate, preferring a probe with both busy and a reply. A delayed idle can still complete that probe; only its reply supplies the snapshot.
- Execution requires both `execute_reply` and IOPub idle, in either order. The first matching **shell** reply sets the result. Duplicate replies and known shell or control replies on IOPub do not become cell events. Output may still arrive after the reply. Normal events must match both parent session and request IDs. Unparented events never enter the cell. See the separate opt-in [session comms](#session-comms) path for late traffic.
- Embedded NULs cannot stand in for the end of a protocol status, completion match or indentation string. Completion ranges require integer `cursor_start` and `cursor_end` fields; a NUL-truncated key cannot supply or change either offset. Truncated execution status fails the Run with `G_IO_ERROR_INVALID_DATA`; malformed editor advice fails only that query. A truncated IOPub status never retires a comm and is reported as lost data to a matching subscription. Use `content_json` for lossless output, MIME and extension strings, including escaped NULs.
- Startup defaults to 60 seconds. The CLI limits each request to 120 seconds; the library's default is no execution deadline. Execution deadlines include delivery through the final callback. Pending deliveries can be withdrawn on timeout, cancellation or child exit, but callbacks already running must return before borrowed data can be released. A deadline is not a hard bound on callback or cleanup time.
- Shutdown allows up to five seconds for interruption, draining and a control-channel shutdown. Both shutdown APIs report abnormal child exit first observed during cleanup, even if the Run was cancelled. If the worker already cleaned up an interactive Run, the first explicit shutdown reports that cleanup exit. An exit already reported by the Run is not reported again. Forced termination is an error. An unresponsive child is given up to five additional seconds to exit after SIGKILL, then reaped in the background.
- Cyllene owns the kernel’s process group. On unexpected or abnormal exit it attempts to kill remaining group members **before** reaping the leader, preserving the leader’s exit status. A kernel found to have already exited with status zero before the shutdown request is unexpected (`G_IO_ERROR_CLOSED`), unlike a successful cooperative shutdown. Helpers that leave the group are not targeted. Do not reap Cyllene’s children independently or arrange automatic child reaping.
- The client uses shell, IOPub, control and stdin sockets. Interactive stdin is disabled by default. The blocking API checks for child exit during operations. Async sessions also monitor the Linux pidfd between operations, waiting on it and a command eventfd without a timer or second socket reader. This detects exit, not a hung but still-running process. The ZeroMQ receive limit is 64 MiB per frame. Only the comm callback exposes attachments. Widgets, notebook files and rendering belong to consumers.
