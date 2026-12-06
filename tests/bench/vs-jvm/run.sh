#!/usr/bin/env bash
# Issue #5743: one command for the Aura vs JVM benchmark suite.
# The JVM side is skipped automatically when no JDK is on PATH.
set -euo pipefail
cd "$(dirname "$0")"
exec python3 driver.py "$@"
