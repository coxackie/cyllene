# Cyllene changelog

## 0.1.1 — Beta (2026-12-30)

When [upgrading from 0.1.0](docs/GUIDE.md#install-and-uninstall), update the CLI and library together. The pkg-config marker remains `public_api=0.1` and the SONAME remains `libcyllene.so.0`. Check the shutdown result even after cancelling a request.

### Kernel lifecycle and protocol fixes

- On unexpected kernel exit, terminate helpers still in its owned process group before reaping the leader. This includes a kernel found to have exited cleanly before the shutdown request. Detached helpers are outside that group.
- Report abnormal kernel exit during shutdown, including while interrupting a comm or draining an abandoned or interactive execution.
- Accept a delayed startup `idle` across retries only when it matches the same probe’s reply.
- Deliver only the first matching shell `execute_reply`. Continue to accept output until `idle`.
- Reject embedded NULs that would truncate protocol statuses, editor insertions or completion range keys, without discarding ordinary output or extension data.

### Testing

- Build the [live test drivers](docs/TESTING.md) in C23. Only the optional load test adds a SQLite development dependency; Python is no longer needed to drive other kernels.

## 0.1.0 — First public beta (2026-12-26)

Public versioning starts at 0.1.0. Earlier local packages were private development snapshots. They may have the same filename or a higher version number.

- Discover local Jupyter kernels on Linux, launch them over loopback TCP or local IPC, and manage interruption, restart and shutdown.
- Use `cyllene list`, `info` and `run` from the terminal. Execution produces JSON Lines by default or text with `--plain`. `cyllene --version` reports the release without starting a kernel.
- Use the blocking C API or asynchronous GLib sessions for execution, kernel information, editor queries and history. Sessions also support opt-in interactive input and comms with binary attachments. A queued execution waits until the previous callback can no longer be interrupted by its request ID.
- Build and check offline with `make` and `make check`. Install or uninstall with `PREFIX`, `LIBDIR` and an optional staging `DESTDIR`. The installed CLI has no embedded library search path.
- The shared library keeps SONAME `libcyllene.so.0`. Check `pkg-config --variable=public_api cyllene` for `0.1` to distinguish this baseline from earlier snapshots. API and ABI compatibility are not guaranteed during the beta.

The library and CLI are licensed under [LGPL-3.0-or-later](LICENSE). See the [README](README.md) for setup, examples, limitations and issue reporting.
