#!/usr/bin/env python3
# module: scripts/coverage/modules/defines_referencing_sym.py
"""Issue #2448: defines_referencing_sym skips only mutated Define by NodeId.

Contract:
  AC1 exclude_define parameter on defines_referencing_sym
  AC2 skip i == exclude_define (not v.sym_id == sym)
  AC3 service caller passes target; test + gate wiring

Exit 0 = all rows satisfied.
"""

from __future__ import annotations

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from service_source import service_source  # #5242: interface + implementation units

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

    def must_not(n: str, label: str, hay: str) -> None:
        if n in hay:
            fails.append(f"{label}: unexpected {n!r}")

    ast = _read("src/core/ast.ixx")
    svc = service_source()
    test = _read("tests/core/test_defines_referencing_sym.cpp")
    cmake = _read("CMakeLists.txt")

    # Locate defines_referencing_sym body
    idx = ast.find("defines_referencing_sym(SymId sym")
    if idx < 0:
        fails.append("AC1: defines_referencing_sym not found")
        body = ""
    else:
        body = ast[idx : idx + 1200]

    must("Issue #2448", "AC1", ast)
    must("exclude_define", "AC1", body)
    must("NULL_NODE", "AC1", body)
    must("2448 AC1", "AC1", test)

    must("i == exclude_define", "AC2", body)
    # Old name-based skip must not remain in the function body
    must_not("if (v.sym_id == sym)", "AC2", body)
    must("2448 AC2", "AC2", test)

    must("defines_referencing_sym", "AC3", svc)
    must("Issue #2448", "AC3", svc)
    must("2448 AC3", "AC3", test)
    must("check_domain_misc", "gate", wired_text)
    must("check_domain_misc.py", "gate", wired_text)
    must("test_defines_referencing_sym", "gate", cmake)

    if fails:
        for f in fails:
            print(f"FAIL: {f}", file=sys.stderr)
        print(f"\n{len(fails)} contract row(s) failed", file=sys.stderr)
        return 1
    print("OK: defines_referencing_sym #2448 coverage contract clean")
    return 0


if __name__ == "__main__":
    sys.exit(main())
