# Cyllene changelog

## Unreleased

- On unexpected kernel exit, terminate helpers still in its owned process group before reaping the leader. This includes a kernel found to have exited cleanly before the shutdown request. Detached helpers are outside that group.
- Report abnormal kernel exit during shutdown, including while interrupting a comm or draining an abandoned or interactive execution.
- Accept a delayed startup idle across retries without combining different probes’ replies and statuses.
- Deliver only the first matching shell reply. Reject embedded NULs that would truncate protocol statuses, editor insertions or completion range keys, without discarding ordinary output or extension data.

## 0.1.0 — First public beta (2026-12-26)

Public versioning starts at 0.1.0. Earlier local packages were private development snapshots. They may have the same filename or a higher version number.

- Discover local Jupyter kernels on Linux, launch them over loopback TCP or local IPC, and manage interruption, restart and shutdown.
- Use `cyllene list`, `info` and `run` from the terminal. Execution produces JSON Lines by default or text with `--plain`. `cyllene --version` reports the release without starting a kernel.
- Use the blocking C API or asynchronous GLib sessions for execution, kernel information, editor queries and history. Sessions also support opt-in interactive input and comms with binary attachments. A queued execution waits until the previous callback can no longer be interrupted by its request ID.
- Build and check offline with `make` and `make check`. Install or uninstall with `PREFIX`, `LIBDIR` and an optional staging `DESTDIR`. The installed CLI has no embedded library search path.
- The shared library keeps SONAME `libcyllene.so.0`. Check `pkg-config --variable=public_api cyllene` for `0.1` to distinguish this baseline from earlier snapshots. API and ABI compatibility are not guaranteed during the beta.

The library and CLI are licensed under [LGPL-3.0-or-later](LICENSE). See the [README](README.md) for setup, examples, limitations and issue reporting.
