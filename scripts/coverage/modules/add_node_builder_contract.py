#!/usr/bin/env python3
# module: scripts/coverage/modules/add_node_builder_contract.py
"""Issue #2445: add_node + add_* builder single-threaded mutation contract.

Contract:
  AC1 FlatAST documents builder mutation contract (Issue #2445)
  AC2 add_node still holds flatast_mutex_ (#2413 / parallel-ready size path)
  AC3 test covers single-thread builders + concurrent add_node + gate wiring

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

    ast = _read("src/core/ast.ixx")
    test = _read("tests/core/test_add_node_builder_contract.cpp")
    cmake = _read("CMakeLists.txt")

    must("Issue #2445", "AC1", ast)
    must("add_* builder", "AC1", ast)
    must("single-threaded mutation", "AC1", ast)
    must("workspace_mtx", "AC1", ast)
    must("add_literal", "AC1", ast)
    must("2445 AC1", "AC1", test)

    must("flatast_mutex_", "AC2", ast)
    # #2488: exclusive unique_lock on OwnedSharedMutex (was recursive_mutex).
    if "unique_lock" not in ast or "flatast_mutex_" not in ast:
        fails.append("AC2: add_node must exclusive-lock flatast_mutex_")
    else:
        # Accept exclusive SoA write under flatast_mutex_ (#2413 / #2488).
        must("flatast_mutex_.mutable_get()", "AC2", ast)
    must("2445 AC2", "AC2", test)
    must("concurrent add_node", "AC2", test)

    must("2445 AC3", "AC3", test)
    must("check_domain_misc", "gate", wired_text)
    must("check_domain_misc.py", "gate", wired_text)
    must("test_add_node_builder_contract", "gate", cmake)

    if fails:
        for f in fails:
            print(f"FAIL: {f}", file=sys.stderr)
        print(f"\n{len(fails)} contract row(s) failed", file=sys.stderr)
        return 1
    print("OK: add_node builder contract #2445 coverage contract clean")
    return 0


if __name__ == "__main__":
    sys.exit(main())
