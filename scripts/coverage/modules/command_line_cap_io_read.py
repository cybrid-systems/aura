#!/usr/bin/env python3
# module: scripts/coverage/modules/command_line_cap_io_read.py
"""Issue #2478: command-line requires kCapIoRead via deny_io.

Contract:
  AC1 deny_io(kCapIoRead) in command-line body
  AC2 #2478 cite + denial message
  AC3 sibling pattern (deny_io captured)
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

    src = _read("src/compiler/evaluator_primitives_file.cpp")
    test = _read("tests/compiler/test_command_line_cap_io_read.cpp")
    cmake = _read("CMakeLists.txt")

    # #3174: command-line is deferred until (require "std/process");
    # the kCapIoRead body still lives on the deferred registration.
    idx = src.find('defer_std_host_prim("command-line"')
    # Include preceding #2478 comment block (~200 chars before registration).
    start = max(0, idx - 250) if idx >= 0 else 0
    body = src[start : idx + 900] if idx >= 0 else ""

    must("Issue #2478", "AC1", src)
    must("deny_io", "AC1", body)
    must("kCapIoRead", "AC1", body)
    must("io-read required", "AC1", body)

    must("Issue #2478", "AC2", body)
    must("2478 AC1", "AC2", test)
    must("capability denied", "AC2", test.lower())

    must("deny_io", "AC3", body)
    # Issue #5033: the gate is a shared static helper (file_deny_io) called by
    # the deferred body instead of a lambda copied into its capture list.
    must("file_deny_io(ev,", "AC3", body)

    must("test_command_line_cap_io_read", "AC4", test)
    must("kCapIoRead", "AC4", test)

    must("check_domain_misc", "gate", wired_text)
    must("check_domain_misc.py", "gate", wired_text)
    must("test_command_line_cap_io_read", "gate", cmake)
    must("2478 AC5", "gate", test)

    if fails:
        for f in fails:
            print(f"FAIL: {f}", file=sys.stderr)
        print(f"\n{len(fails)} contract row(s) failed", file=sys.stderr)
        return 1
    print("OK: command-line kCapIoRead #2478 coverage contract clean")
    return 0


if __name__ == "__main__":
    sys.exit(main())
