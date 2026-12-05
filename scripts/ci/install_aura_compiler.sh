#!/usr/bin/env bash
# Install the aura-compiler artifact over build/aura, both shared libraries,
# and ext/libaura_git.so (aura-git looks beside the binary). upload-artifact@v7
# stores paths relative to their least common ancestor (build/), so the archive
# root holds aura, the two .so files, and ext/libaura_git.so. Accept either
# layout. Always overwrite: the process and the libraries must be the pair
# aura-bin uploaded. Issue-farm keeps its own install-if-missing copy because
# a shard links against the .so it just built.
set -euo pipefail
src=.aura-compiler
if [ ! -f "$src/aura" ] && [ -f "$src/build/aura" ]; then
  src=$src/build
fi
test -f "$src/aura"
mkdir -p build
install -m 0755 "$src/aura" build/aura
for so in libaura-reflect.so libaura_tl_arena.so; do
  test -f "$src/$so"
  install -m 0755 "$src/$so" "build/$so"
done
test -f "$src/ext/libaura_git.so"
mkdir -p build/ext
install -m 0755 "$src/ext/libaura_git.so" build/ext/libaura_git.so
test -x build/aura
ldd build/aura
if ldd build/aura | grep -q 'not found'; then
  echo "::error::aura binary has unresolved shared libraries"
  exit 1
fi
