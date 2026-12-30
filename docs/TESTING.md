# Testing Cyllene

[Cyllene](../README.md) · [Build requirements](GUIDE.md#build-and-check) · [C API](API.md) · [Contributing](../CONTRIBUTING.md)

Start with [offline checks](#verify). To try one trusted kernelspec without
running a full language suite, see [Checking another kernel](#checking-another-kernel).

## Verify

```sh
make check                    # GLib tests, no installed kernels needed
make sanitize                 # separate ASan/UBSan build and offline tests
```

The **optional live tests** run real code in the selected kernels. All test drivers are C23 programs using GLib/GIO and JSON-GLib. Python is needed only for a Python kernel or a kernel that uses it. No live suite runs as part of `make check` or packaging.

`make drivers` builds all four drivers and their client executables without launching kernels. Only `build/load` needs SQLite 3 development files (`sqlite3` in pkg-config). Individual targets below build just what they need. Use `build/live --help`, `build/load --help` or `build/probe --help` for direct invocation; replace `build` with your `BUILD` directory if different.

Before running `make live` or `make live-comm`, inspect `build/cyllene list` and check that you trust the selected registrations. Python uses the `python3` ID. The Julia and R suites each use the **first listed kernel whose language matches**, including in `SUITE=all`. To test a specific ID instead, see [Checking another kernel](#checking-another-kernel).

```sh
make live-n7                  # opt-in isolated ipykernel, private in-memory history only
make live-python-isolated TRANSPORT=tcp  # standard Python suite plus comms
make live-python-isolated TRANSPORT=ipc
make live                     # registered python3 / ipykernel, normal environment
make live SUITE=julia         # Julia, selected by language
make live SUITE=r             # R, selected by language
make live SUITE=all           # Python, Julia and R, default transport
make live SUITE=all TRANSPORT=ipc
make live SUITE=all TRANSPORT=tcp
make live-comm SUITE=all      # opt-in generic callbacks, Python, Julia and R
make live-comm SUITE=all TRANSPORT=ipc

make live BUILD=build/sanitize SANITIZE=address,undefined SUITE=all TRANSPORT=ipc
```

`make check` builds `tests/synthetic-kernel.c` as a test-only local ZeroMQ peer. Its temporary kernelspec is visible only to the test process. No language runtime or kernel registration is needed. The peer reads the normal connection file, signs replies, and treats cell text as scenario names, never as code. Run just these cases with `build/test-engine -p /protocol` after building the tests.

The protocol tests exercise both transports, a missing initial IOPub idle and fresh handshake, a short delay after busy without a redundant handshake, delayed output after the shell reply, idle before an aborted reply, message-mode interruption and recovery, unrelated and unparented events, unknown message types and MIME data, and execution deadlines when either completion event never arrives. The peer implements only the shell, stdin, control and IOPub interactions needed here; it is not an independent certification of the entire Jupyter specification.

Additional paired cases (append `/tcp` or `/ipc` to select one):

- `/protocol/overlapping-probes` withholds one idle until two retries, or drops it entirely. The snapshot must match the completing probe.
- `/protocol/unique-reply` checks conflicting replies in both orders, wrong-channel replies, late output and an unknown extension. `/protocol/truncated-status`, `/comm/truncated-status`, `/editor/truncated-match` and `/editor/truncated-offsets` distinguish typed NUL truncation (including cursor keys) from literal escapes and arbitrary JSON content.
- `/process/crash-helpers` and `/process/idle-helpers` temporarily adopt the synthetic peer’s orphans and check the leader’s exit status. Only unexpected exit should kill the same-group helper, including an idle exit with status zero observed before Stop. A detached helper must survive until test cleanup.
- `/protocol/drain-exit`, `/session/drain-exit`, `/input/drain-exit` and `/comm/drain-exit` check the abnormal exit reported by Stop, connection cleanup and repeated shutdown, including Stop with an open prompt and queued Run.

`build/test-engine -p /input` exercises both transports, exact signed parents, early and repeated prompts, one-shot actions, starvation, limits, races, recoverable interrupts, failure and cleanup. `-p /history` checks typed modes, bounds, malformed and late replies, supersession and recovery. `make live-n7` uses the public shared-library API, a trusted local `python3 -I -B` with `ipykernel`, two temporary unregistered specs (signal and message mode), private IPC, replaced environment, isolated profile and `HistoryManager.hist_file=:memory:` verified before querying. No terminal reads, saved answers or installed kernelspec launches. This test requires `ipykernel` but does not use the user's Python profile.

`make live-python-isolated` runs the standard Python CLI, C API, editor and comm regressions through `build/live` in subprocesses with a replaced environment. It defaults to TCP; use `TRANSPORT=ipc` for IPC. Like `live-n7`, it requires an already available, trusted `python3 -I -B` and `ipykernel`. Temporary kernelspecs select that interpreter, including the message-mode interrupt trial. HOME, profile, runtime, working directory and temporary files are private under `build/n7/`; history is configured in memory. The wrapper checks for leftover connections and history databases before removing the tree. Ordinary `make live` and `make live-comm` do **not** provide this isolation.

`build/test-engine -p /comm` checks ordered capture and late output, absent and old parents, editor interleaving, a client-side unknown-target close, malformed messages, byte and attachment limits, binary and empty frames, no echo, missing statuses, callback interruption, Run priority, Stop, failed Run behind a callback, idle death and restart. The TCP and IPC handoff tests pause delivery until the peer confirms the next Run, then reject the previous interrupt ID in signal and message mode. Missing interrupt replies and missing idle after interruption must not expose the next cell to a late interrupt. Exit tests check that pending, busy and timed-out gates are retired inside `kernel-exited` and that closed sessions still reject sends. `make live-comm` uses a real `m7.probe` target in the selected `SUITE` (`python` by default, `julia`, `r` or `all`). It sends 7, checks the kernel callback returned 49 before another execution, sends close and verifies a follow-up 42 and the execution count. These are generic comm tests, not widget compatibility checks. They require the selected registered kernels and their comm support, not `ipywidgets`. Neither the offline suite nor packaging starts these live tests.

`build/test-engine -p /info` checks that only the completed handshake supplies the snapshot, that metadata survives shutdown, and that `info` handles omitted, empty and unfamiliar features and preserves extension data. Each live suite checks `info` and cleanup on the selected transport before running cells.

The drivers do not install or register kernels. Compare `build/cyllene list` with `jupyter kernelspec list --json` if the Jupyter CLI is available.

Each language suite interrupts a running cell, checks the kernel PID and saved state, and requires a successful follow-up request. IRkernel reports a shell `abort` without an IOPub error; IJulia can wrap `InterruptException` in `LoadError`. Python tests both signal and control-message interrupts, byte-for-byte delivery of a 2 MiB output burst, and shutdown with a blocked output pipe.

`make live` with `SUITE=python` (the default) or `SUITE=all` also builds `tests/test-live.c` against the public library. It runs two Python kernels concurrently on separate threads. One reaches its execution deadline and shuts down; the other must answer both during and after that failure, then exit abruptly with a known code. The test checks error codes, idempotent shutdown and cleanup of processes and connection files. It also runs an asynchronous GLib session through discovery, startup, interruption, a state-preserving follow-up cell, active cancellation and shutdown. No live tests run in `make check`.

`build/test-engine -p /session` exercises the asynchronous API with a private main context and synthetic peer, including callback affinity, FIFO ordering, burst delivery and cancellation, redraw priority, deadlines when idle work is starved, recovery, callback errors, busy shutdown, startup cancellation and idle-session release.

`build/test-engine -p /session/idle-exit` checks TCP and IPC cleanup while the main context is paused, notification affinity, invalidation of suggestions and races with Run and shutdown. `/session/active-exit` checks that execution failure is not reported twice.

`build/test-engine -p /editor` selects the signed synthetic editor tests: Unicode spans, MIME data, both reply orders, malformed and late replies, timeouts, cancellation, stale results, Run priority, child exit and restart. The Python and Wolfram suites also run `tests/test-editor-live.c`, a public blocking API consumer. Each test mixes all three queries with actual execution on one kernel and verifies state and execution counts. The async cases use the offline peer.

**Optional Wolfram suite:** `make live SUITE=wolfram` uses TCP and requires [Lysithea](https://github.com/coxackie/lysithea) and an activated Wolfram Engine. It selects only the `lysithea` kernelspec (display name **Wolfram Language (Lysithea)**), never the first kernel matching a language. It is excluded from `all` and refuses to start if it detects an active Wolfram kernel. Run it separately from other licensed tests. It exercises editor queries, interruption of `Pause` and a CPU loop, warning recovery, LaTeX, PNG, restart and shutdown.

### Optional async load tests

```sh
make load                                 # four Python kernels, default TCP
make load TRANSPORT=ipc
build/load build/test-load --transport ipc --work-us 0  # lightweight callbacks
build/load build/test-load --transport ipc --soak       # one kernel, 5,000 cells
```

The load test runs 400 cells per kernel, verifies all 50 MiB of tagged stdout and times two 16 ms GLib timers at normal and simulated redraw priority. By default it adds 200 µs of work per event. The timings are observations, not pass thresholds or actual GTK frame times. The soak test samples client and kernel USS separately. Both modes use the trusted `python3` registration and temporary per-kernel IPython history databases to avoid SQLite contention. Use `build/load` rather than invoking `test-load` directly: it checks the SQLite `history` row count in every database (four × 400 or one × 5,000), then removes the temporary profile. This is not the isolated Python suite.

## Checking another kernel

Discovery is not a compatibility test. Select a trusted ID from `cyllene list` and provide one safe, repeatable cell and its expected text. No language-specific code is required in the engine. The default probe runs the cell once per listed client. It does **not** run every installed kernel.

```sh
make probe                    # build only, no kernel launch
build/probe python3 'print(42)' 42 build/cyllene
build/probe ir '6 * 7' '[1] 42' build/cyllene
build/probe rust '6 * 7' 42 build/cyllene
build/probe --benchmark python3 '6 * 7' 42 build/cyllene
```

The probe checks the CLI's JSON Lines for a consistent session, distinct requests, busy then idle, one successful shell reply (either arrival order relative to idle), no IOPub error and the expected text. It accepts `execute_result`, `display_data` or joined stdout and checks process and file cleanup. It uses default TCP, not IPC. A pass covers this workload only; a kernel without plain output needs a different workload or MIME check. State, error recovery, interrupts, restart and optional features need separate tests. Keep kernel-specific examples in tests, not client dispatch.

`--benchmark` rotates the client order over four fresh sessions per client. It reports medians for time to first result, mean request time over 100 cells after five warmups, and client RSS/PSS/USS sampled after the first request. Supply one or more compatible CLI paths after the expected text. The probe uses normal kernel registrations and environment.

### Checking interruption and shutdown

To compare settings, copy a trusted registration (including its resources) to `kernels/<same-id>/` under a temporary data directory. Edit only the copy and set `JUPYTER_PATH` to that data directory for the test command. The [first valid registration wins](GUIDE.md#run-a-local-kernel). Check the next cell's result and session, not just an interrupt acknowledgement. Check the client's exit status too: correct output can precede a shutdown failure.

- **Deno 2.9.10:** use TCP. The generated registration defaults to signals, which terminated this kernel in testing. With `"interrupt_mode": "message"` at the top level of `kernel.json`, interrupting a CPU loop preserved state. Interrupting a suspended `await` can still [leave execution pending](https://github.com/denoland/deno/issues/37285). Stop the run and start a fresh session if necessary; this loses live variables.
- **bash_kernel 0.10.0 with ipykernel 7.4.0:** a Python stream flush during shutdown can exceed the [five-second grace period](API.md#protocol-and-limits). In the Bash copy only, inserting `"--IPKernelApp.outstream_class=None"` before `"-f"` in `argv` avoided the delay. Bash sends its own output messages; this disables forwarding of the wrapper's Python streams. Do not apply it to ordinary Python kernels.
- **Evcxr 0.23.0 (Rust, Linux x86-64 release binary):** use TCP; this build rejected IPC. Keep the generated `"interrupt_mode": "message"`. Interrupting a running cell stopped the evaluation subprocess, not the Jupyter kernel. The next request could call an earlier function, but a `let` binding was gone. Restart cleared both. The first execution count was 2, including after restart; check the kernel's count rather than assuming 1.
