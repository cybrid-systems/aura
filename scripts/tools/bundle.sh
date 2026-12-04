#!/usr/bin/env bash
# Issue #4907: a portable aura bundle for this machine's architecture.
#
#   scripts/tools/bundle.sh [build-dir] [version]
#     -> dist/aura-<version>-linux-<arch>.tar.gz and .tar.gz.sha256
#
# The bundle carries its own loader, glibc and libstdc++ (rt/), so it runs on
# Linux hosts of the same architecture with an older glibc (CI verifies Ubuntu
# 24.04, glibc 2.39; the toolchain image is Ubuntu 26.10, glibc 2.44). bin/aura is a small launcher.
set -euo pipefail
ROOT=${AURA_ROOT:-$(cd "$(dirname "$0")/../.." && pwd)}
BUILD=$(cd "${1:-$ROOT/build}" && pwd)
VERSION=${2:-$(git -C "$ROOT" rev-parse --short=9 HEAD)}
case "$(uname -m)" in
  x86_64 | amd64) ARCH=x86_64 ;;
  aarch64 | arm64) ARCH=arm64 ;;
  *) echo "bundle: unsupported architecture $(uname -m)" >&2; exit 1 ;;
esac
NAME="aura-$VERSION-linux-$ARCH"
DIST=${DIST:-$ROOT/dist}
STAGE="$DIST/$NAME"
rm -rf "$STAGE" && mkdir -p "$STAGE/bin" "$STAGE/libexec" "$STAGE/rt"
cp "$BUILD/aura" "$STAGE/libexec/aura"
strip --strip-debug "$STAGE/libexec/aura" 2>/dev/null || true
cp -r "$ROOT/lib" "$STAGE/lib"
# Issue #5669: --emit-c needs the AOT-C coverage inventory. A source
# checkout finds docs/generated/aot-c-coverage.json; the bundle has no
# docs/, so ship the same table under lib/ (coverage_table_path checks
# there first). Missing it makes AOT-C unavailable to every installed
# nightly, which the source-tree CI cannot see.
COVERAGE="$ROOT/docs/generated/aot-c-coverage.json"
if [ ! -f "$COVERAGE" ]; then
  echo "bundle: missing $COVERAGE (AOT-C would be unusable)" >&2
  exit 1
fi
cp "$COVERAGE" "$STAGE/lib/aot-c-coverage.json"
# Issue #5768: the no-runtime C subset's MISRA gate (docs/subset-c.md#misra)
# runs from an installed bundle too: the script finds the deviation record
# beside itself when there is no docs/ tree.
mkdir -p "$STAGE/share/subset-c"
cp "$ROOT/scripts/subset_c_misra.py" "$STAGE/share/subset-c/subset_c_misra.py"
cp "$ROOT/docs/subset-c-misra-deviations.json" "$STAGE/share/subset-c/subset-c-misra-deviations.json"
# Every shared library the binary resolves, then the loader itself.
ldd "$BUILD/aura" | awk '$2 == "=>" && $3 ~ /^\// { print $3 }' | while read -r so; do
  cp -L "$so" "$STAGE/rt/"
done
# Issue #5000: the arm64 CI image ships no patchelf. The interpreter path is
# already in the ELF program header, so read it with readelf (binutils, part of
# the toolchain) and keep patchelf only as a fallback.
INTERP=$(readelf -l "$BUILD/aura" 2>/dev/null \
  | sed -n 's/.*Requesting program interpreter: \(.*\)]/\1/p' | head -1)
if [ -z "$INTERP" ] && command -v patchelf >/dev/null 2>&1; then
  INTERP=$(patchelf --print-interpreter "$BUILD/aura")
fi
if [ -z "$INTERP" ]; then
  echo "bundle: cannot determine the ELF interpreter of $BUILD/aura (need readelf or patchelf)" >&2
  exit 1
fi
cp -L "$INTERP" "$STAGE/rt/ld.so"
cat > "$STAGE/bin/aura" <<'EOF'
#!/bin/sh
# aura launcher (#4907): runs libexec/aura on the bundled loader and libraries
# in rt/, so the host glibc does not matter.
d=$(cd "$(dirname "$(readlink -f "$0")")/.." && pwd)
AURA_SELF=$d/bin/aura
AURA_BIN=${AURA_BIN:-$AURA_SELF}
AURA_PATH=${AURA_PATH:+$AURA_PATH:}$d/lib
AURA_RUNTIME_DIR=${AURA_RUNTIME_DIR:-$d}
AURA_STDLIB_DIR=${AURA_STDLIB_DIR:-$d/lib/std}
export AURA_SELF AURA_BIN AURA_PATH AURA_RUNTIME_DIR AURA_STDLIB_DIR
exec "$d/rt/ld.so" --library-path "$d/rt" "$d/libexec/aura" "$@"
EOF
chmod 755 "$STAGE/bin/aura"
# #5067: see scripts/tools/resolve_git_sha.sh. A release must not ship
# "commit unknown" when git is silent (dubious ownership, no .git).
COMMIT=$(AURA_ROOT="$ROOT" "$ROOT/scripts/tools/resolve_git_sha.sh" "$ROOT")
{
  echo "aura $VERSION linux-$ARCH"
  echo "commit $COMMIT"
  # Issue #5491: say whether this artifact can run native code. A nightly
  # without LLVM answers "JIT not available — rebuild with LLVM" and the
  # bundle had no way to tell the two apart.
  if [ -f "$BUILD/aura-jit-info.txt" ]; then
    cat "$BUILD/aura-jit-info.txt"
  fi
  echo "bundled glibc $(ldd --version | head -1 | awk '{print $NF}') (host glibc does not matter)"
  echo "host requirement: Linux kernel >= 3.2, $ARCH"
} > "$STAGE/BUILD-INFO"
tar -C "$DIST" -czf "$DIST/$NAME.tar.gz" "$NAME"
(cd "$DIST" && sha256sum "$NAME.tar.gz" > "$NAME.tar.gz.sha256")
rm -rf "$STAGE"
echo "bundle: $DIST/$NAME.tar.gz ($(du -h "$DIST/$NAME.tar.gz" | cut -f1))"
