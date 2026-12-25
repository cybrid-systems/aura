#!/usr/bin/env python3
# module: scripts/coverage/modules/hot_contract_placement.py
"""Issue #2435: hot vs cold contract placement (production hot OFF).

Contract:
  AC1 production default hot OFF under NDEBUG
  AC2 cold edges keep language pre / pass entry
  AC3 absolute-hot loops use AURA_HOT_* (elided under OFF)
  AC4 cold/debug catch policy + AURA_COLD_CONTRACT
  AC5 schema-hot-contract-placement-compat + test/gate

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

    hh = _read("src/core/cpp26_contract_stats.h")
    soa = _read("src/compiler/ir_soa.ixx")
    q = _read("src/compiler/evaluator_primitives_obs_eval.cpp")
    test = _read("tests/compiler/test_hot_contract_placement.cpp")
    cmake = _read("CMakeLists.txt")

    # AC1
    must("Issue #2435", "AC1", hh)
    must("AURA_HOT_MODE_OFF", "AC1", hh)
    must("production", "AC1", hh.lower())
    must("kHotContractsMode", "AC1", hh)
    must("2435 AC1", "AC1", test)

    # AC2
    must("pre(func_idx < functions.size())", "AC2", soa)
    must("AURA_COLD_CONTRACT", "AC2", hh)
    must("2435 AC2", "AC2", test)

    # AC3
    must("AURA_HOT_CHECK_CONSTEXPR", "AC3", hh)
    must("AURA_HOT_CHECK_CONSTEXPR", "AC3", soa)
    must("AURA_HOT_RECORD()", "AC3", hh)
    must("2435 AC3", "AC3", test)

    # AC4
    must("AURA_COLD_CONTRACT", "AC4", hh)
    must("2435 AC4", "AC4", test)

    # AC5
    must("schema-hot-contract-placement-compat", "AC5", q)
    must("hot-contracts-mode", "AC5", q)
    must("hotpath_contracts_active_c", "AC5", hh)
    must("2435 AC5", "AC5", test)
    must("check_domain_misc", "gate", wired_text)
    must("check_domain_misc.py", "gate", wired_text)
    must("test_hot_contract_placement", "gate", cmake)
    # Issue #3043 lineage: Soft-observe sits on this placement policy.
    must("3043", "lineage", _read("scripts/coverage/modules/hot_contract_soft_observe.py"))

    if fails:
        for f in fails:
            print(f"FAIL: {f}", file=sys.stderr)
        print(f"\n{len(fails)} contract row(s) failed", file=sys.stderr)
        return 1
    print("OK: hot contract placement #2435 coverage contract clean")
    return 0


if __name__ == "__main__":
    sys.exit(main())
