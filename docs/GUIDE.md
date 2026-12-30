# Cyllene command-line guide

[Cyllene](../README.md) · [Build](#build-and-check) · [Run code](#run-a-local-kernel) · [Install](#install-and-uninstall) · [C API](API.md) · [Testing](TESTING.md)

Run these examples from the source directory. After installation, use `cyllene` in place of `build/cyllene`.

## Build and check

Use a C23 compiler, GNU Make, pkg-config, GLib/GIO (including `gio-unix-2.0`, GLib 2.76+), JSON-GLib 1.10+ and system libzmq 4.3. On Arch, the ZeroMQ package is `zeromq`. Process monitoring uses Linux `pidfd_open` (Linux 5.3+, glibc 2.36+).

```sh
make -j4
make check                 # offline; no installed kernels needed
build/cyllene --version    # cyllene 0.1.1
build/cyllene --help
build/cyllene list
```

`make` builds the CLI and shared library in `build/` and generates `compile_flags.txt` for clangd. No installation is required. The offline tests start a synthetic peer over loopback TCP and local IPC, not a language runtime.

## Run a local kernel

`list` reads kernelspecs without starting them. It prints tab-separated ID, display name and language. Choose a **trusted ID from the first column**. `info` and `run` launch the kernelspec command as your user, without a sandbox. They require a separately installed runtime and kernel, such as `python3` from ipykernel (`python-ipykernel` on Arch).

If the list is empty, check the Jupyter data directories. Discovery looks in `kernels/` under each non-empty entry in `JUPYTER_PATH`, then `JUPYTER_DATA_DIR` (default: the user's GLib data directory plus `/jupyter`), `/usr/local/share/jupyter` and `/usr/share/jupyter`. The first valid spec per ID wins. For a virtual environment, activate it and add its **data directory** (e.g. `$VIRTUAL_ENV/share/jupyter`) to `JUPYTER_PATH`, not the `kernels/` subdirectory. Cyllene does not invoke `jupyter` for discovery.

```sh
build/cyllene run python3 --plain 'x = 41' 'x + 1'  # prints 42
build/cyllene info python3 --ipc --plain         # human-readable kernel metadata
build/cyllene info python3 --ipc                 # full kernel_info_reply content as JSON
build/cyllene run python3 --ipc --plain '6 * 7'  # prints 42

build/cyllene run python3 '1 + 1' 'x = 41' 'x + 1' --restart "'x' in globals()"
build/cyllene run python3 '1 / 0' '6 * 7'
build/cyllene run python3 --interrupt-after-ms 400 'import time; time.sleep(60)' '6 * 7'
```

### Inspect a kernel

`info KERNEL` starts one trusted kernel, captures the successful startup reply, and shuts down without sending an `execute_request`. This still runs the kernelspec's startup command and can consume a license. The default output is one JSON object: the original `kernel_info_reply` content, including any extra fields. `--plain` summarizes protocol, implementation, language, MIME type, file extension and advertised features. Both `info` and `run` accept `--tcp` or `--ipc` and `--plain` before or after the kernel ID.

`Features: not reported` means there was no `supported_features` array. `Features: none advertised` means there were no feature names in the array. Neither proves a feature is unsupported. The protocol version is the one reported for this exchange, not necessarily the kernel's highest supported version. Cyllene does not infer features from a kernel's language or enable them automatically.

### Execute a sequence

`run` executes one request per code argument in order. `--code CODE` quotes a literal option. `--restart` shuts down and reaps the old kernel before a fresh session. `--interrupt-after-ms N` applies only to the next request and starts on matching IOPub `busy`. Interruption uses the spec's `signal` (default) or `message` mode.

Choose `--tcp` (the default, IPv4 loopback) or `--ipc` (local Unix-domain sockets). Put the transport and `--plain` flags before or after the kernel ID, before the first cell. The selection applies to the entire run, including `--restart`. Cyllene does not guess based on language or silently retry a failed launch with another transport. IPC requires kernel support. Both transports authenticate messages but do not encrypt traffic. See [protocol and limits](API.md#protocol-and-limits) for details.

### Output and exit status

By default `run` writes JSON Lines: `session`, `request`, `type`, `content`. Stream chunks may split even a final newline. MIME bundles are data, never rendered or executed.

Use `--plain` for terminal output. Cell streams go to the corresponding stdout or stderr without added line breaks. Embedded NULs appear as `␀` in plain mode only. Results, displays and display updates print their `text/plain` representation, if present. Status, code echoes and reply envelopes are omitted. Cell errors print a short diagnostic on stderr; use JSON Lines for full tracebacks and rich output.

Cyllene sets `JPY_PARENT_PID` and discards native kernel stdout banners. Kernel stderr remains visible in both modes, including transport warnings.

A recoverable cell error sets the exit status to 1 but lets later cells run. The last two examples intentionally exit 1. An execution failure, such as a broken connection or exceeding the CLI’s **120-second limit per request**, stops the sequence. Ctrl+C and SIGTERM stop the run, clean up and exit 130 and 143 respectively.

## Install and uninstall

`make install` defaults to `PREFIX=/usr/local` and `LIBDIR=$(PREFIX)/lib`. It installs the CLI in `bin/`, the public header in `include/cyllene/`, the guides in `share/doc/cyllene/` and the license in `share/licenses/cyllene/`. The library `libcyllene.so.0`, its `libcyllene.so` link and `pkgconfig/cyllene.pc` go under `LIBDIR`. It doesn't install kernels or change loader configuration.

### Install for your user

With the [build dependencies](#build-and-check) in place, run this in the source directory without `sudo`:

```sh
make PREFIX="$HOME/.local" install
export PATH="$HOME/.local/bin:$PATH"
export LD_LIBRARY_PATH="$HOME/.local/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
cyllene --version
cyllene list
```

The exports apply to this shell and its children. Repeat them in a new shell. `PATH` selects the CLI and `LD_LIBRARY_PATH` selects the matching library. Only the build-tree CLI searches beside itself for the library. `cyllene list` also finds kernels installed under `~/.local/share/jupyter/kernels/` with the [default discovery settings](#run-a-local-kernel).

To build a client such as Iocaste, also set the **build-time** search path in that shell:

```sh
export PKG_CONFIG_PATH="$HOME/.local/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
pkg-config --variable=public_api cyllene   # must print 0.1
```

To remove this installation, run `make PREFIX="$HOME/.local" uninstall` from the source directory. Remove or switch any clients that depend on this copy first.

### Other installation layouts

For system installs, use a directory known to the dynamic loader and refresh its cache if required by your distribution. Use the same `PREFIX` and `LIBDIR` for installation and removal. Use the system package manager instead for a packaged install. To stage files without writing to the final prefix, set `DESTDIR` to a staging root and `LIBDIR` to the full final library directory:

```sh
make install   PREFIX=/usr LIBDIR=/usr/lib64 DESTDIR="$PWD/stage"
make uninstall PREFIX=/usr LIBDIR=/usr/lib64 DESTDIR="$PWD/stage"
```

`DESTDIR` is not recorded in `cyllene.pc`. Uninstall removes the installed files, not shared directories or user kernels.

### Arch Linux

The [cyllene AUR package](https://aur.archlinux.org/packages/cyllene) includes the CLI, library, header and pkg-config file. Don’t mix a manual installation and a package in the same prefix.

Install `base-devel` and `git`, then clone the recipe:

```sh
git clone https://aur.archlinux.org/cyllene.git
cd cyllene
```

Review the `PKGBUILD` and accompanying files. If you trust them, run `makepkg -si` as a regular user. `makepkg` can install dependencies from the official repositories, but it doesn’t fetch AUR packages.

**Replacing a private build:** Older packages can have **the same filename** or a higher version. Use a fresh package directory and replace them explicitly. If an old [Iocaste](https://github.com/coxackie/iocaste) requires `cyllene>=0.7.0`, replace both packages together or remove that Iocaste before switching.
