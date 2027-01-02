#!/usr/bin/env python3
"""Arm64 validation on the angel host via a synced patch (#6377).

Usage:
  python3 scripts/ci/verify_arm64_angel.py [--host angel] [--remote-repo ~/code/aura]
  python3 scripts/ci/verify_arm64_angel.py --local --remote-repo /path/to/aura

Builds a patch from the local worktree against --base (default origin/main),
copies it to the remote host, and runs `python3 build.py verify-arm64` there
with a GCC RelWithDebInfo build (build-ci-smoke) and memory/load adaptive
jobs.  A dirty remote working tree gets a detached temporary worktree; a
clean tree applies the patch in place and reverses it on exit.  Never stashes
or resets.

Single-machine rule: run this only while neither the VM nor angel is busy
with perf/gate work; do not drive both machines at once.
"""

from __future__ import annotations

import argparse
import os
import shlex
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]

_REMOTE_SCRIPT = r"""set -euo pipefail
PATCH="$1"
REPO="$2"
if [[ "$REPO" == "~" ]]; then
  REPO="$HOME"
elif [[ "$REPO" == "~/"* ]]; then
  REPO="$HOME/${REPO#\~/}"
fi
if ! git -C "$REPO" rev-parse --git-dir >/dev/null 2>&1; then
  echo "verify-arm64: $REPO is not a git repository" >&2
  exit 2
fi
git -C "$REPO" fetch -q origin main >/dev/null 2>&1 || true
BASE_REF="origin/main"
if ! git -C "$REPO" rev-parse --verify -q "$BASE_REF" >/dev/null; then
  BASE_REF="HEAD"
fi

adaptive_jobs() {
  local avail_kb avail_gb cores load_centi load rem jobs
  avail_kb=$(awk '/MemAvailable/{print $2}' /proc/meminfo 2>/dev/null || echo 0)
  avail_gb=$((avail_kb / 1048576))
  cores=$(nproc)
  load_centi=$(cut -d' ' -f1 /proc/loadavg | awk '{printf "%d", $1 * 100}')
  load=$(((load_centi + 50) / 100))
  if [ "$avail_gb" -gt 0 ]; then
    jobs=$((avail_gb / 3))
  else
    jobs=$cores
  fi
  rem=$((cores - load))
  if [ "$rem" -lt 1 ]; then rem=1; fi
  if [ "$jobs" -gt "$rem" ]; then jobs=$rem; fi
  if [ "$jobs" -gt "$cores" ]; then jobs=$cores; fi
  if [ "$jobs" -lt 1 ]; then jobs=1; fi
  echo "$jobs"
}

run_verify() {
  local tree="$1"
  local jobs avail load
  jobs=$(adaptive_jobs)
  avail=$(awk '/MemAvailable/{print int($2 / 1048576)}' /proc/meminfo 2>/dev/null || echo "?")
  load=$(cut -d' ' -f1 /proc/loadavg 2>/dev/null || echo "?")
  echo "verify-arm64: tree=$tree jobs=$jobs mem_avail=${avail}G load=$load"
  ( cd "$tree" && AURA_BUILD_JOBS="$jobs" AURA_USE_MOLD="${AURA_USE_MOLD:-1}" python3 build.py verify-arm64 )
}

PATCH_APPLIED=0
WORKTREE=""
cleanup() {
  local rc=$?
  if [ -n "$WORKTREE" ] && [ -d "$WORKTREE" ]; then
    git -C "$REPO" worktree remove --force "$WORKTREE" >/dev/null 2>&1 || rm -rf "$WORKTREE"
    git -C "$REPO" worktree prune >/dev/null 2>&1 || true
  elif [ "$PATCH_APPLIED" = 1 ]; then
    git -C "$REPO" apply --reverse --binary "$PATCH" >/dev/null 2>&1 || \
      echo "verify-arm64: warning: could not reverse patch in $REPO" >&2
  fi
  rm -f "$PATCH"
  exit "$rc"
}
trap cleanup EXIT

DIRTY="$(git -C "$REPO" status --porcelain)"
if [ -n "$DIRTY" ]; then
  WT_DIR="$(cd "$REPO/.." && pwd)/aura-verify-$$"
  echo "verify-arm64: $REPO is dirty; using temporary worktree $WT_DIR (no stash/reset)"
  git -C "$REPO" worktree add --detach "$WT_DIR" "$BASE_REF" >/dev/null
  WORKTREE="$WT_DIR"
  git -C "$WORKTREE" apply --binary "$PATCH"
  run_verify "$WORKTREE"
else
  echo "verify-arm64: $REPO is clean; applying patch in place (reversed on exit)"
  git -C "$REPO" apply --check --binary "$PATCH"
  git -C "$REPO" apply --binary "$PATCH"
  PATCH_APPLIED=1
  run_verify "$REPO"
fi
"""


def _run(cmd: list[str], *, input_bytes: bytes | None = None, capture: bool = False) -> subprocess.CompletedProcess:
    return subprocess.run(
        cmd,
        input=input_bytes,
        capture_output=capture,
        text=False,
        check=False,
        cwd=str(ROOT),
    )


def _make_patch(base: str) -> bytes:
    check = _run(["git", "rev-parse", "--verify", base], capture=True)
    if check.returncode != 0:
        raise SystemExit(f"verify-arm64: base ref {base!r} not found: {check.stderr.decode(errors='replace').strip()}")
    diff = _run(["git", "diff", "--binary", base], capture=True)
    if diff.returncode != 0:
        raise SystemExit(f"verify-arm64: git diff failed: {diff.stderr.decode(errors='replace').strip()}")
    if not diff.stdout:
        raise SystemExit(f"verify-arm64: no local changes vs {base}")
    return diff.stdout


def _drive(host: str, patch: bytes, remote_repo: str, local: bool) -> int:
    if local:
        fd, patch_path = tempfile.mkstemp(prefix="aura-verify-", suffix=".patch")
        try:
            with os.fdopen(fd, "wb") as fh:
                fh.write(patch)
            cmd = ["bash", "-s", "--", patch_path, remote_repo]
            result = _run(cmd, input_bytes=_REMOTE_SCRIPT.encode())
            return result.returncode
        finally:
            Path(patch_path).unlink(missing_ok=True)

    ssh_base = ["ssh", "-o", "BatchMode=yes", host]
    mktemp = _run([*ssh_base, "mktemp /tmp/aura-verify.XXXXXX.patch"], capture=True)
    if mktemp.returncode != 0:
        sys.stderr.write(mktemp.stderr.decode(errors="replace"))
        raise SystemExit(f"verify-arm64: ssh {host} failed (rc={mktemp.returncode})")
    patch_path = mktemp.stdout.decode().strip()
    if not patch_path:
        raise SystemExit("verify-arm64: remote mktemp returned no path")
    copy = _run([*ssh_base, f"cat > {shlex.quote(patch_path)}"], input_bytes=patch)
    if copy.returncode != 0:
        raise SystemExit(f"verify-arm64: failed to copy patch to {host}")
    cmd = [*ssh_base, "bash", "-s", "--", patch_path, remote_repo]
    result = _run(cmd, input_bytes=_REMOTE_SCRIPT.encode())
    return result.returncode


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--host", default=os.environ.get("AURA_ARM64_HOST", "angel"))
    parser.add_argument("--remote-repo", default="~/code/aura")
    parser.add_argument("--base", default="origin/main")
    parser.add_argument("--local", action="store_true", help="run the remote script on this host")
    args = parser.parse_args()
    patch = _make_patch(args.base)
    print(
        f"verify-arm64: syncing {len(patch)} bytes vs {args.base} to "
        f"{'local' if args.local else args.host}:{args.remote_repo}",
        flush=True,
    )
    return _drive(args.host, patch, args.remote_repo, args.local)


if __name__ == "__main__":
    raise SystemExit(main())
