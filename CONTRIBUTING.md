# Contributing to Cyllene

Start with the [build requirements](docs/GUIDE.md#build-and-check),
[CLI examples](docs/GUIDE.md#run-a-local-kernel) and [C API](docs/API.md).
The public header `include/cyllene/cyllene.h` documents ownership and callback
lifetimes. The CLI in `src/cli.c` is a library consumer, not a second implementation.

## Development

From the source root on Linux:

```sh
make -j4
make check
build/test-engine -p /protocol     # rerun just the protocol cases
```

No installation, display or registered kernel is needed. Use a fresh `BUILD=`
directory when changing compiler flags. `make sanitize` runs the offline tests
in a separate AddressSanitizer and UndefinedBehaviorSanitizer build.

For a regression, add a focused case to `tests/test-engine.c`.
Use the synthetic kernel in `tests/synthetic-kernel.c` to control message order,
cancellation and process exit. Check both TCP and IPC where relevant. For
session changes, check which context delivers the callback and what happens
to pending requests and the child process on shutdown.

Keep tests, fixtures and launchers in C23. Use language-specific code only
for kernel configuration and cells. `make drivers` builds the optional live
drivers without starting kernels; only the load driver needs SQLite 3.

See [Testing](docs/TESTING.md) for test groups and optional live suites, or
[Checking another kernel](docs/TESTING.md#checking-another-kernel) for a small probe.
Live tests run real code as your user. Choose trusted kernels explicitly;
ordinary `make live` and `make live-comm` use your normal environment.

## Bug reports

[Open an issue](https://github.com/coxackie/cyllene/issues) and include:

- `cyllene --version`, your Linux distribution, architecture and installation method. For library issues include `pkg-config --modversion cyllene` and `pkg-config --variable=public_api cyllene`.
- The CLI or API affected, kernel ID and version, transport and where the failure occurred. For hangs, note the last event and whether interruption or shutdown returned.
- Steps to reproduce, expected and actual results, exit status and redacted diagnostics. Include a failing `make check` test name if available.

Use synthetic input. Never attach connection files, keys, prompts or answers,
passwords, license details, private notebooks, code, history or unredacted
kernel output. Check stderr and tracebacks for sensitive data too.

## Collaboration

Discuss changes to the public API, ABI, dependencies or protocol behaviour in
[an issue](https://github.com/coxackie/cyllene/issues) before a large patch.
Keep the library and CLI headless. Keep kernel-specific examples in tests,
not in dispatch code; discovery alone does not establish [compatibility](docs/API.md#protocol-and-limits).

Send a focused pull request to [Cyllene](https://github.com/coxackie/cyllene).
Describe the problem, what callers will observe, and the commands you ran,
including failures, skipped suites and untested configurations. Update the
header, examples and [changelog](CHANGELOG.md) when behaviour changes.
Contribute only material you can share under the [project license](LICENSE)
(`LGPL-3.0-or-later`).

## Release checklist

1. Check `VERSION`, the dated changelog, README examples, project URLs and
   Arch metadata together. For this beta use `0.1.1`, annotated tag `v0.1.1` and
   package `cyllene` with `PKGREL=1`. Review the SONAME, exported symbols and
   [pkg-config API marker](docs/API.md#linking) separately from the release number.
2. Review the source manifest `packaging/files` and run `make distcheck`.
   Verify the checksum, archive contents and documentation links in a fresh
   extraction. Rebuild and test **that source**, not just the checkout.
3. Follow the [source and staging checks](packaging/README.md#source-and-tests).
   Check the CLI version, library, header, license and pkg-config metadata,
   build a consumer and verify staged uninstall. Record dependencies, live
   kernel coverage, failures and skips.
4. Rehearse the [independent Arch package](packaging/README.md#independent-arch-package)
   with `make aur-local`. Inspect the package and rebuild dependent clients.
   Repeat the affected checks if any input changes.
5. Only after approval, manually tag the reviewed revision and attach the
   exact tested source archive and checksum. Verify the public asset before
   [preparing the separate AUR submission](packaging/README.md#manual-aur-submission).
   Never replace a published tag or asset.
