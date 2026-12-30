# Cyllene · manual source and Arch packaging

**0.1.1 beta · publication requires approval.** Follow the
[release checklist](../CONTRIBUTING.md#release-checklist). The
[Cyllene repository](https://github.com/coxackie/cyllene) and Arch package
are both named `cyllene`. The planned tag is `v0.1.1`. Preparing a source
archive or recipe does not tag, publish or install anything on the host.

Keep maintenance records and the independent AUR checkout under the ignored
`.private/` directory. Back it up separately. Before tagging, compare
`git ls-files` with `packaging/files`
plus `.gitignore`. The archive uses the manifest, not Git's ignore rules.
Inspect it for private reports, builds, connection files and user kernelspecs.

## Source and tests

From a clean source root, `make distcheck` creates
`build/dist/cyllene-0.1.1.tar.gz` and its `.sha256` file, extracts the archive,
rebuilds the archive and compares bytes. It uses GNU Make, GNU tar, coreutils
and gzip, not Git history. Keep `packaging/files` sorted and complete when
adding or deleting files. Check links in the extracted [README](../README.md),
[contributor guide](../CONTRIBUTING.md) and [changelog](../CHANGELOG.md).

In an empty directory with just the archive and checksum, run
`sha256sum -c cyllene-0.1.1.tar.gz.sha256`. Extract the verified archive and
run these commands from its root:

```sh
make -j4
make check
make PREFIX=/usr DESTDIR="$PWD/stage" install
cmp LICENSE stage/usr/share/licenses/cyllene/LICENSE
cmp docs/GPL-3.0.txt stage/usr/share/licenses/cyllene/GPL-3.0.txt
cmp docs/GPL-3.0.txt stage/usr/share/doc/cyllene/docs/GPL-3.0.txt
LD_LIBRARY_PATH="$PWD/stage/usr/lib" stage/usr/bin/cyllene --version  # cyllene 0.1.1
PKG_CONFIG_PATH="$PWD/stage/usr/lib/pkgconfig" pkg-config --modversion cyllene          # 0.1.1
PKG_CONFIG_PATH="$PWD/stage/usr/lib/pkgconfig" pkg-config --variable=public_api cyllene # 0.1
readelf -d stage/usr/bin/cyllene
readelf -d stage/usr/lib/libcyllene.so.0
make PREFIX=/usr DESTDIR="$PWD/stage" uninstall
test ! -e stage/usr/share/licenses/cyllene/LICENSE
test ! -e stage/usr/share/licenses/cyllene/GPL-3.0.txt
test ! -L stage/usr/share/doc/cyllene/docs/GPL-3.0.txt
```

Check the SONAME (`libcyllene.so.0`), exported symbols against the previous
ABI, absence of installed RUNPATH and the [pkg-config API marker](../docs/API.md#linking).
Compile a consumer against a fresh prefix and run discovery with and without
installed kernels. Check that the source and package include both the
[LGPLv3](../LICENSE) and the [GPLv3 terms it incorporates](../docs/GPL-3.0.txt).
The Arch recipe `packaging/PKGBUILD.in` declares `LGPL-3.0-or-later`.

Run `make live SUITE=all` and `make live-comm SUITE=all` where trusted Python,
Julia and R kernels are available. Check IPC separately. The Wolfram suite
is optional. See [Testing](../docs/TESTING.md) for isolation, transport and
licensed test requirements. Report
skipped configurations and distinguish version guards from tests on actual
minimum dependencies.

## Independent Arch package

`make aur-local` prepares `build/aur-local` from the verified local archive.
Start with a fresh build directory. Run `makepkg` as a regular user, with
new work and output directories so an older package with the same filename
cannot be overwritten or mistaken for this build:

```sh
make aur-local
(
    work=$(mktemp -d) || exit 1
    export BUILDDIR="$work" PKGDEST="$work" SRCDEST="$work"
    printf 'Package directory: %s\n' "$PKGDEST"
    makepkg -D build/aur-local --verifysource &&
        makepkg -D build/aur-local
)
```

The `cyllene` **0.1.1-1** package provides `cyllene-public-api=0.1`, matching the
`public_api=0.1` marker in `cyllene.pc`. Keep these exact markers in sync,
independent of the release version. This lets pacman distinguish the public
library from incompatible private builds with the same version and SONAME.

No recipe runs the test suite. Inspect package contents, dependencies and
versions, then repeat on a clean Arch system before submission. Never force
overwrite: private packages can have identical names or higher versions.
Rebuild [Iocaste](https://github.com/coxackie/iocaste) against this Cyllene.


## Manual AUR submission

Only after release approval, create the annotated tag `v0.1.1` and attach the
**exact tested** `cyllene-0.1.1.tar.gz` and its `.sha256` file. Do not use a
GitHub-generated archive of the tag or replace an existing tag or asset.

From that same reviewed tree, run `make aur`. The default `REPO` is
`https://github.com/coxackie/cyllene`.
The `packaging/PKGBUILD.in` template uses `@REPO@` for the project URL and `@BASE@`
for the source location. Check `build/aur/PKGBUILD` and `build/aur/.SRCINFO`
against the attached asset, including the `v` in the tag and the SHA-256
digest. Run `makepkg -D build/aur --verifysource` with a fresh `SRCDEST`
so it verifies the public download, not a cached archive. Stop on any mismatch.

Compare `build/aur/` with the independent AUR checkout in
`.private/aur/cyllene/`. Copy only the generated `PKGBUILD`, `.SRCINFO`
and `LICENSE` after review. The AUR `LICENSE` combines both texts; do not
substitute the source tree's LGPL file alone. `make aur` never edits that checkout or publishes anything.
Submit manually, without `aur-local`, tarballs or binaries. Increment `PKGREL`
for packaging-only revisions and reset it to `1` for a new upstream version.
