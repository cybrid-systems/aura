#!/usr/bin/env python3
# module: scripts/coverage/modules/load_cap_io_read.py
"""Issue #2485: load requires kCapIoRead (capability bypass closed).

Contract:
  AC1 kCapIoRead gate + sandbox_mode in load body
  AC2 #2485 cite + denial message
  AC3 path deny via shared path_is_denied (/proc/self/mem family)
  AC4 test present
  AC5 gate wiring

Exit 0 = all rows satisfied.
"""

from __future__ import annotations

import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "checks"))  # noqa: E402  (_wiring sibling)
from _wiring import WIRED_TEXT as wired_text  # noqa: E402  (sibling helper)


def _read(rel: str) -> str:
    p = ROOT / rel
    if not p.is_file():
        return ""
    return p.read_text(encoding="utf-8", errors="replace")


def main() -> int:
    fails: list[str] = []

    def must(n: str, label: str, hay: str) -> None:
        if n not in hay:
            fails.append(f"{label}: missing {n!r}")

    src = _read("src/compiler/evaluator_primitives_eval.cpp")
    test = _read("tests/compiler/test_load_cap_io_read.cpp")
    cmake = _read("CMakeLists.txt")

    idx = src.find('add("load"')
    start = max(0, idx - 350) if idx >= 0 else 0
    body = src[start : idx + 2000] if idx >= 0 else ""

    must("Issue #2485", "AC1", src)
    must("kCapIoRead", "AC1", body)
    must("sandbox_mode", "AC1", body)
    must("io-read required for load", "AC1", body)

    must("Issue #2485", "AC2", body)
    must("2485 AC1", "AC2", test)
    must("capability denied", "AC2", test.lower())

    # Shared path_is_denied (#2487) covers /proc/self/mem; body must still
    # cite sensitive-path policy (comment or call).
    must("path_is_denied", "AC3", body)
    must("/proc/self/mem", "AC3", body + _read("src/compiler/security_capabilities.h"))

    must("test_load_cap_io_read", "AC4", test)
    must("kCapIoRead", "AC4", test)

    must("check_domain_misc", "gate", wired_text)
    must("check_domain_misc.py", "gate", wired_text)
    must("test_load_cap_io_read", "gate", cmake)
    must("2485 AC5", "gate", test)

    if fails:
        for f in fails:
            print(f"FAIL: {f}", file=sys.stderr)
        print(f"\n{len(fails)} contract row(s) failed", file=sys.stderr)
        return 1
    print("OK: load kCapIoRead #2485 coverage contract clean")
    return 0


if __name__ == "__main__":
    sys.exit(main())
