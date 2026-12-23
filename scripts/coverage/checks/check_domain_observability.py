#!/usr/bin/env python3
"""Coverage check aggregate for domain: observability.

Runs the domain's static coverage modules from scripts/coverage/modules (or
scripts/coverage_*.py for legacy root modules). Preserves every module's
arguments and exit status; a failing module fails the domain aggregate.
Registry: scripts/coverage/module_registry.json.
"""

from __future__ import annotations

import json
import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
REGISTRY = ROOT / "scripts" / "coverage" / "module_registry.json"
DOMAIN = "observability"


def main() -> int:
    data = json.loads(REGISTRY.read_text(encoding="utf-8"))
    items = data["domains"].get(DOMAIN, [])
    env = os.environ.copy()
    env.setdefault("AURA_COVERAGE_NO_CASCADE", "1")
    checks = ROOT / "scripts" / "coverage" / "checks"
    compat_site = ROOT / "scripts" / "coverage" / "compat_site"
    cov_dir = ROOT / "scripts" / "coverage"
    env["PYTHONPATH"] = (
        str(compat_site) + os.pathsep + str(cov_dir) + os.pathsep + str(checks) + os.pathsep + env.get("PYTHONPATH", "")
    )
    failed = []
    for item in items:
        cmd = [sys.executable, str(ROOT / item["module"]), *item.get("args", [])]
        r = subprocess.run(cmd, cwd=ROOT, env=env, capture_output=True, text=True)
        if r.returncode != 0:
            tail = (r.stderr or r.stdout or "").strip()[-600:]
            failed.append((item["module"], r.returncode, tail))
    if failed:
        print(f"FAIL: domain {DOMAIN} — {len(failed)}/{len(items)} module check(s) failed", file=sys.stderr)
        for mod, rc, tail in failed:
            print(f"  FAIL {mod} (rc={rc})", file=sys.stderr)
            if tail:
                print(tail, file=sys.stderr)
        return 1
    print(f"OK: domain {DOMAIN} — {len(items)}/{len(items)} module check(s) passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
