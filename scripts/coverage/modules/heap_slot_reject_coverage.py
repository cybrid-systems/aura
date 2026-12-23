#!/usr/bin/env python3
# module: scripts/coverage/modules/heap_slot_reject_coverage.py
"""Review 2026-12-10: heap slot reject accounting.

Contract:
  AC1: the fail-closed branches of every heap accessor bump the shared
       counters (a rejected write must not be a silent lost update).
  AC2: the counters are exported from the module.
  AC3: the agent query surface reports both totals.
  AC4: a unit test pins the behavior (refused write + counter move).

A new accessor that returns false / void without accounting fails AC1:
that is the regression this check exists for.
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[3]


def _read(rel: str) -> str:
    p = REPO / rel
    if not p.is_file():
        return ""
    return p.read_text(encoding="utf-8")


def _must(cond: bool, msg: str, fails: list) -> None:
    if not cond:
        fails.append(msg)


def check() -> list:
    fails = []
    slot = _read("src/compiler/slot_index.hh")
    pair = _read("src/compiler/pair_heap.hh")
    cell = _read("src/compiler/cell_heap.hh")
    ev = _read("src/compiler/evaluator.ixx")
    q = _read("src/compiler/evaluator_primitives_query_type_stats.cpp")
    test = _read("tests/compiler/test_heap_slot_reject.cpp")

    # AC1: the counters exist at the shared choke point.
    _must("namespace heap_slot_reject" in slot, "AC1: heap_slot_reject namespace missing", fails)
    _must("inline void note(bool is_store" in slot, "AC1: note() accounting helper missing", fails)
    _must("store_total()" in slot and "load_total()" in slot, "AC1: face counters missing", fails)

    # AC1: every fail-closed branch accounts. 12 sites in PairHeap (2 per each
    # of store_slot/store_car/store_cdr and load_slot/load_car_relaxed/
    # load_cdr_relaxed), 4 in CellHeap (get, write, store_slot x2).
    _must(pair.count("heap_slot_reject::note(") >= 12, "AC1: PairHeap reject sites under-counted", fails)
    _must(cell.count("heap_slot_reject::note(") >= 4, "AC1: CellHeap reject sites under-counted", fails)

    # AC1: no un-accounted fail branch left behind. The raw operator[]
    # accessors intentionally stay silent (they hand out a reference, they
    # cannot report failure), so only the bool/void paths are pinned here.
    bare_store = re.compile(r"\[\[unlikely\]\]\s*\n\s*return false;")
    bare_void = re.compile(r"\[\[unlikely\]\]\s*\n\s*return;")
    _must(not bare_store.search(pair), "AC1: PairHeap has a store reject without accounting", fails)
    _must(not bare_store.search(cell), "AC1: CellHeap has a store reject without accounting", fails)
    _must(not bare_void.search(cell), "AC1: CellHeap::write drops a write without accounting", fails)

    # AC2: exported read side.
    _must("heap_slot_store_rejected_total" in ev, "AC2: store total is not exported", fails)
    _must("heap_slot_load_rejected_total" in ev, "AC2: load total is not exported", fails)

    # AC3: query surface.
    _must('"heap-slot-store-rejected-total"' in q, "AC3: store total missing from the query store", fails)
    _must('"heap-slot-load-rejected-total"' in q, "AC3: load total missing from the query store", fails)
    _must('"heap-slot-reject-wired"' in q, "AC3: wired flag missing", fails)

    # AC4: behavioral pin.
    _must("heap_slot_store_rejected_total" in test, "AC4: unit test missing", fails)
    _must(
        "heap_slot_probe_pair_store" in test and "heap_slot_probe_cell_write" in test,
        "AC4: test does not probe both heap faces",
        fails,
    )
    _must(
        "heap_slot_probe_read" in test or "heap_slot_probe_pair_read" in test,
        "AC4: test does not probe the read side",
        fails,
    )

    return fails


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    fails = check()
    if args.self_test:
        print(f"self-test: {len(fails)} failures")
        return 0 if not fails else 1
    if fails:
        for f in fails:
            print(f"FAIL: {f}", file=sys.stderr)
        print(f"\n{len(fails)} contract row(s) failed", file=sys.stderr)
        return 1
    print("OK: heap slot reject accounting - all 4 AC contract rows satisfied")
    return 0


if __name__ == "__main__":
    sys.exit(main())
