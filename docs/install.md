# Installing aura

Prebuilt aura for Linux on x86_64 and arm64 (aarch64) is published from every
push to `main` (the rolling `nightly` release) and from every `v*` tag.

```sh
curl -fsSL https://raw.githubusercontent.com/cybrid-systems/aura/main/install.sh | sh
aura demo

The first command prints the signature record; each line is one rewrite of the
live definition:

    1 ROLLBACK  (define (guess) 10)   live (define (guess) 0)
    2 KEEP      (define (guess) 7)    live (define (guess) 7)
    3 ROLLBACK  (define (guess) 2)    live (define (guess) 7)
    4 KEEP      (define (guess) 42)   live (define (guess) 42)
    (guess) => 42
```

`install.sh` picks the tarball for `uname -m`, checks its sha256, unpacks it
under `~/.aura/<version>` and links `~/.local/bin/aura`. Settings:

| variable | default | meaning |
|---|---|---|
| `AURA_VERSION` | `nightly` | release tag to install (`nightly` or `vX.Y.Z`) |
| `AURA_PREFIX` | `~/.aura` | where the bundle is unpacked |
| `AURA_BIN_DIR` | `~/.local/bin` | where the `aura` link goes |
| `AURA_DOWNLOAD_BASE` | the GitHub release URL | a mirror, or a local directory holding the tarballs |

## Reproducible nightly builds

The `nightly` release is a rolling channel: `aura-nightly-linux-<arch>.tar.gz`
always names the newest build. Each build also keeps a build-unique asset,
`aura-<sha9>-r<run_id>-a<attempt>-linux-<arch>.tar.gz`, whose URL and digest do
not change when the channel moves. `aura-nightly-manifest.json` maps the current
build to both names. Pin the build-unique name (and its `.sha256`) when a
consumer needs a reproducible install; use the rolling name only for the newest
build.

## From the install line to a report

The v0.2 search demo is the end-to-end path: install, scaffold `evolve-moo`,
run 240 mock proposals (no LLM, no network) and write the report.

```sh
curl -fsSL https://raw.githubusercontent.com/cybrid-systems/aura/main/install.sh | sh
export PATH="$HOME/.local/bin:$PATH"
aura new evolve-moo demo && cd demo
aura run                      # evaluated 240  front 30  qd coverage ...
aura evo report --html out/report
```

Measured on 2026-11-09 with a fresh `$HOME` under `mktemp -d`, the public
install line and the `nightly` tarball (40 MB), twice:

| step | command | run 1 | run 2 |
|---|---|---|---|
| download + install | `curl … \| sh` | 53.9 s | 22.6 s |
| scaffold | `aura new evolve-moo demo` | 0.01 s | 0.01 s |
| search | `aura run` | 0.8 s | 0.8 s |
| report | `aura evo report --html out/report` | 0.02 s | 0.01 s |
| **install → report** | | **54.7 s** | **23.4 s** |

Host: Ubuntu 26.10, aarch64. The download dominates and the two runs differ
only there (cold vs warm network); the demo itself is under a second. The
budget is 10 minutes (#4948).

`aura run` printed `evaluated 240  front 30  qd coverage 0.953125`, and the
report wrote `index.html`, `pareto.svg`, `hv-curve.svg`, `qd-heatmap.svg`
and `lineage.svg`.

**Platform coverage.** Ubuntu 24.04 on x86_64 and on arm64 is checked by
`.github/workflows/dist.yml` (`verify` job) on every push: it installs the
bundle on both bare runners, then scaffolds `evolve-moo`, runs it, writes the
report and fails if install → report exceeds 600 s. That cell has not been
observed on this host (arm64, no container engine): the Ubuntu 24.04/x86_64
number comes from that CI job once it runs, not from a local measurement.

**Host packages.** None beyond a stock Ubuntu 24.04 image to run the bundle:
`install.sh` uses `sh`, `tar`, `gzip`, `sha256sum` and `curl` (or `wget`), plus
`ca-certificates` for the HTTPS download. The bundle carries its own glibc, so
running it needs no compiler, Python or C++ runtime. Compiling a `--emit-c`
image, and `aura --emit-binary`, need a host C compiler. That dependency is
the next section.

## C compiler

Running a published bundle does not need a host C compiler. `aura --emit-c`
still writes a C17 translation unit when no compiler is installed. Compiling
that image, and `aura --emit-binary`, do. `cc` is an official dependency of
those two steps.

Aura looks up `$CC`, then `cc`, then `gcc`, then `clang`. `$CC` may be an
argv prefix such as `ccache gcc`. A name that is not executable is skipped.
The chosen compiler is used alone: a later compile failure is not retried
with another compiler.

Supported compilers are GCC 11 or newer and Clang 14 or newer. Both implement
C17 and `__builtin_add_overflow`, `__builtin_sub_overflow`, and
`__builtin_mul_overflow`. This tree was probed with GCC 16.2.0
(`aarch64-linux-gnu`) and Clang 23.1.6 (`aarch64-unknown-linux-gnu`). GCC 11
and Clang 14 were not run here. `aura doctor` (and `aura --doctor`) prints the
resolved compiler, its version, the target triple, and whether C17, the
overflow builtins, and `musttail` compiled.

`std/cbuild` keeps its own toolchain id (`AURA_CC`, or the literal `cc` when
that variable is unset) so the content-addressed cache key stays stable. The
host driver's `$CC` / `cc` / `gcc` / `clang` search does not change that id.

Cross-compilation sets `CC` to the cross driver. The triple comes from that
driver's `-dumpmachine`:

```sh
CC=aarch64-linux-gnu-gcc aura --emit-binary prog.aura prog
```

That command is the interface. A cross link was not measured on this host.
`--emit-binary` writes one C17 translation unit and links it with `lib/rt`
(libaura_rt) using the same flags as the three-way harness: `-std=c17
-pedantic -Wall -Werror -fPIC` and `-lm`. It does not call LLVM and it does
not link `lib/runtime.c`. Generated code is built with `-fPIC` and linked as
a position-independent executable. Aura does not pass `-no-pie`.

## Editor

Doom Emacs is the supported editor. See [editor.md](editor.md).

## What runs where

Each tarball carries its own dynamic loader, glibc and libstdc++ (`rt/`), and
`bin/aura` is a small launcher that starts the real binary (`libexec/aura`) on
them, so it does not depend on the host glibc. On every `main` push and
release tag, the dist workflow runs each image below on the x86_64 runner and
again on the arm64 runner (the bare host is Ubuntu 24.04; these are clean
stock containers):

| distro | image |
|---|---|
| Ubuntu 24.04 | `ubuntu:24.04` |
| Ubuntu 26.10 | `ubuntu:26.10` |
| Debian 12 | `debian:12` |
| Rocky Linux 9 | `rockylinux/rockylinux:9` |
| openEuler 24.03 LTS (SP4) | `openeuler/openeuler:24.03-lts-sp4` |

Ubuntu 24.04 passing does not by itself mean Ubuntu 26.10 works. macOS,
Windows, and any distro not in the table are not supported.

`install.sh` needs only `sh`, `tar`/`gzip`, `sha256sum` and `curl` or `wget`. It needs Linux 3.2 or newer. macOS and Windows are not supported; use the image.

## Container image

```sh
docker run --rm -v "$PWD:/w" -w /w ghcr.io/cybrid-systems/aura:nightly main.aura
```

`ghcr.io/cybrid-systems/aura` is a multi-arch image (linux/amd64, linux/arm64)
holding only the bundle on `ubuntu:24.04`. Tags: `nightly` (newest `main`),
the 9-character commit id, and for each `vX.Y.Z` release `X.Y.Z`, `X.Y` and
`latest` (`latest` is only ever set by a release tag). Compiling aura from
source uses the toolchain image `ghcr.io/cybrid-systems/aura-ci:v0.1.1`.
Building from source requires CMake 4.5.0 or newer (the image pins 4.5.0);
older CMake, including 4.4.5, cannot configure this tree because `import std`
is a standard CMake 4.5 feature without the experimental UUID gate.

## Building a bundle yourself

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release && ninja -C build aura
scripts/tools/bundle.sh build            # → dist/aura-<commit>-linux-<arch>.tar.gz
```

The workflow is `.github/workflows/dist.yml`: build and test on native x86_64
and arm64 runners, install the bundle on the bare Ubuntu 24.04 runners and in
the clean containers listed above, then publish the release assets and the
image manifest.
