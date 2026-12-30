# Cyllene

**Run local Jupyter kernels from C or the command line on Linux.** Send a
few lines of code to one kernel, keep variables between calls and collect
the results as plain text or JSON Lines.

Cyllene is a C23 library and a command-line tool. Neither needs a display,
a Jupyter server or Python. You supply the kernel for your language.

**[Build from source](#build-from-source)** · [Install for your user](docs/GUIDE.md#install-for-your-user) · [Command-line guide](docs/GUIDE.md) · [C API](docs/API.md)

## Build from source

Install the [build dependencies](docs/GUIDE.md#build-and-check), then run
these commands in the source directory. They build Cyllene and list the
kernels on your machine without starting one.

```sh
make
./build/cyllene list
```

## Run code

If `python3` appears in the first column and you trust that kernel, try:

```sh
./build/cyllene run python3 --ipc --plain 'x = 41' 'x + 1'
```

The first cell sets `x`. The second prints `42`, then Cyllene shuts down the
kernel. Omit `--plain` to see the Jupyter messages as JSON Lines. For a
kernel without IPC support, omit `--ipc` to use local TCP.

**Kernels run with your permissions.** Only run trusted code and kernels.
See the [command-line guide](docs/GUIDE.md#run-a-local-kernel) for discovery,
transport choices, interruption and restart.

## Use the library

Choose the [blocking API](docs/API.md#blocking-api) for a worker thread or
[asynchronous sessions](docs/API.md#asynchronous-api) for a GLib application.
The CLI uses the same library as [Iocaste](https://github.com/coxackie/iocaste),
a native Jupyter notebook editor.

**0.1.1 beta.** The API and ABI may change during the beta.
[Install and uninstall](docs/GUIDE.md#install-and-uninstall) · [Arch Linux](docs/GUIDE.md#arch-linux)

---

[Release notes](CHANGELOG.md) · [Protocol and limits](docs/API.md#protocol-and-limits) · [Testing](docs/TESTING.md) · [Report an issue](CONTRIBUTING.md#bug-reports) · [Contributing](CONTRIBUTING.md)

**Use of AI:** Cyllene’s design, planning and implementation decisions are
human-led. AI tools are used extensively to write the code.

Copyright © 2026 Cyllene contributors. [GNU Lesser General Public License](LICENSE),
version 3 or later. The LGPL incorporates the [GPLv3 terms](docs/GPL-3.0.txt).
Third-party kernels and runtimes have their own terms.
