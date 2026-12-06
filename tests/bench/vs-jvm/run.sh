#!/usr/bin/env bash
# Issue #5743: one command for the Aura vs JVM benchmark suite.
# The JVM side is skipped automatically when no JDK is on PATH.
# --container: build the bundle image and run inside --memory=2g --cpus=1.
# --cgroup:    run on the host in a 2G / 1-CPU systemd user scope.
set -euo pipefail
cd "$(dirname "$0")"
container=0
cgroup=0
args=()
for arg in "$@"; do
  case "$arg" in
    --container) container=1 ;;
    --cgroup) cgroup=1 ;;
    *) args+=("$arg") ;;
  esac
done
if [ "$container" = 1 ]; then
  exec ./container_run.sh "${args[@]}"
fi
if [ "$cgroup" = 1 ]; then
  exec systemd-run --user --scope -p MemoryMax=2G -p CPUQuota=100% -- \
    python3 driver.py "${args[@]}"
fi
exec python3 driver.py "${args[@]}"
