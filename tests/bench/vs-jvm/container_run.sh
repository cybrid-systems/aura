#!/usr/bin/env bash
# Issue #5743: run the whole driver inside a --memory=2g --cpus=1 container.
# The image is built from the runtime bundle and the Containerfile beside it.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../../.." && pwd)
RUNTIME=${AURA_CONTAINER_RUNTIME:-$(command -v docker || command -v podman || true)}
if [ -z "$RUNTIME" ]; then
  echo "container_run: docker/podman not found" >&2
  exit 2
fi
IMAGE=${AURA_VS_JVM_IMAGE:-aura-vs-jvm:local}
BUNDLE=${AURA_BUNDLE:-}
if [ -z "$BUNDLE" ] || [ ! -f "$BUNDLE" ]; then
  "$ROOT/scripts/tools/bundle.sh" "$ROOT/build" >/dev/null
  BUNDLE=$(ls -t "$ROOT"/dist/aura-*-linux-*.tar.gz | head -1)
fi
if [ "${AURA_VS_JVM_SKIP_BUILD:-0}" != "1" ]; then
  # The build context is the bundle directory; keep the Containerfile in it
  # so the ADD source stays relative and no repo-wide context is sent.
  ctx=$(dirname "$BUNDLE")
  df="$ctx/Containerfile.$$"
  cp "$HERE/Containerfile" "$df"
  trap 'rm -f "$df"' EXIT
  "$RUNTIME" build \
    -f "$df" \
    -t "$IMAGE" \
    --build-arg "BUNDLE=$(basename "$BUNDLE")" \
    "$ctx"
  rm -f "$df"
  trap - EXIT
fi
exec "$RUNTIME" run --rm --memory=2g --cpus=1 \
  -v "$ROOT:/w" -w /w \
  -e AURA_BIN=/usr/local/bin/aura \
  "$IMAGE" "$@"
