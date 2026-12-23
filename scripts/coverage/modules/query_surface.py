#!/usr/bin/env python3
# module: scripts/coverage/modules/query_surface.py
"""Issue #3175: prune diagnostic / low-frequency query: primitives.

Public query: add() stays under 34. Issue #5144 moved the 35 query:
aliases to dispatch-only bodies (add_hidden), so (query :op) still works
but none of them is a public add() any more. Hygiene/pin-count/skeleton/templates/
occurrence-stale/schema-of-marker/primitives-meta/build-index
stay as sink_query_prim bodies (C++ + existing engine:metrics) but are
not registered. Agents use calls/defines/dirty/provenance/by-marker
plus query:result-fresh? / query:result-matches (#3766 occupancy poll).

  AC1 Distinct public query: add() count < 35; core keep list present as
      dispatch-only add_hidden bodies (#5144) and never as public add();
      same-name re-registration (dispatch override) is not surface
      growth (#4088 re-registers query:dirty-subtree from the workspace
      registration so production dispatches the resolve_query_node_arg
      gate — Primitives::add replaces the table entry by name)
  AC2 sink_query_prim holds the 15 sunk names; no add("query:hygiene-…
  AC3 Pin/hygiene counters remain on engine:metrics (register_stats_impl)
  AC4 No new public query key; SlimSurface shrinks
  AC5 Extend query-namespace-audit + pattern-hygiene suites
  AC6 This linter + build.py; no test_issue_3175.cpp; no docs/design/

Exit 0 = all rows satisfied.
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from query_prims_sources import read_query_prims

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "checks"))  # noqa: E402  (_wiring sibling)
from _wiring import WIRED_TEXT as wired_text  # noqa: E402  (sibling helper)

ADD_RE = re.compile(r'add\(\s*"([^"]+)"')
DISPATCH_HIDDEN_RE = re.compile(r'add_hidden\(\s*"([^"]+)"')
SUNK = (
    "query:hygiene-diagnostic",
    "query:hygiene-skip-count",
    "query:safe-span-pin-count",
    "query:generate-primitive-skeleton",
    "query:macro-introduced",
    "query:mark-occurrence-stale",
    "query:occurrence-stale?",
    "query:schema-of-marker",
    "query:templates",
    "query:ffi-pin-count",
    "query:primitives-meta",
    "query:build-index",
    "query:macro-provenance-chain",
    "query:primitives-by-category",
    "query:schema-of-primitive",
    "query:sv-interface",
    "query:sv-property",
)
KEEP = (
    "query:calls",
    "query:defines",
    "query:by-marker",
    "query:filter",
    "query:where",
    "query:pattern",
    "query:root",
    "query:dirty-nodes",
    "query:dirty-subtree",
    "query:dirty-impact",
    "query:mutation-impact",
    "query:mutations-since",
    "query:provenance-of",
    "query:stable-ref",
    "query:as-stable-ref",
    "query:ref-valid?",
    "query:node-type",
    "query:result-fresh?",
    "query:result-matches",
)
SCAN_GLOBS = (
    "src/compiler/evaluator_primitives*.cpp",
    "src/compiler/ffi_primitives_impl.cpp",
)


def _read(rel: str) -> str:
    p = ROOT / rel
    return p.read_text(encoding="utf-8", errors="replace") if p.is_file() else ""


def _scan_sources() -> str:
    chunks: list[str] = []
    for glob in SCAN_GLOBS:
        for p in sorted(ROOT.glob(glob)):
            chunks.append(p.read_text(encoding="utf-8", errors="replace"))
    return "\n".join(chunks)


def main() -> int:
    fails: list[str] = []

    def must(n: str, label: str, hay: str) -> None:
        if n not in hay:
            fails.append(f"{label}: missing {n!r}")

    src = _scan_sources()
    obs_mid = _read("src/compiler/evaluator_primitives_query_obs_mid.cpp")
    audit = _read("tests/compiler/test_query_namespace_audit.cpp")
    hyg = _read("tests/compiler/test_query_pattern_default_hygiene.cpp")
    q = read_query_prims()

    # #4088: count DISTINCT names — the ceiling guards the public query
    # surface, and a same-name re-registration overrides the dispatch
    # table entry (Primitives::add) without growing that surface.
    # #4345: raised 32 -> 34 — query:code + query:node-types joined the
    # public surface (editor goto-def/view API, landed c69e64453).
    # #4568: raised 34 -> 35 — query:type-feedback is the written AC
    # (per-arg lattice, call targets, warmup budgets). One key.
    public = sorted({n for n in ADD_RE.findall(src) if n.startswith("query:")})
    if len(public) >= 35:
        fails.append(f"AC1: distinct public query: add() count {len(public)} >= 35: {public}")
    # #5144: the KEEP names are dispatch-only aliases: (query :op) reaches the
    # body through the primitive table, but the name must not reappear as a
    # public add() registration (no slot, no PrimMeta, no tier row).
    dispatch_only = set(DISPATCH_HIDDEN_RE.findall(src))
    for k in KEEP:
        if k not in dispatch_only:
            fails.append(f"AC1: missing dispatch-only body {k}")
        if k in public:
            fails.append(f"AC1: {k} is a public add() again (#5144 forbids it)")
    extra_sunk = sorted(set(public) & set(SUNK))
    if extra_sunk:
        fails.append(f"AC1: sunk names still public add(): {extra_sunk}")

    must("sink_query_prim", "AC2 helper", src)
    must("Issue #3175", "AC2 cite", src)
    for name in SUNK:
        if not re.search(rf'sink_query_prim\(\s*"{re.escape(name)}"', src):
            fails.append(f"AC2: sunk body missing {name}")
        if re.search(rf'add\(\s*"{re.escape(name)}"', src):
            fails.append(f"AC2: public add() still registers {name}")

    must('register_stats_impl(\n        "query:hygiene-skip-count"', "AC3 skip metrics", obs_mid)
    must('register_stats_impl(\n        "query:safe-span-pin-count"', "AC3 pin metrics", obs_mid)

    if "query:query-diagnostic" in q or "query:query-surface" in q:
        fails.append("AC4: new top-level query key (forbidden)")
    must("3175: query:templates sunk", "AC5 audit", audit)
    must('(query :by-marker \\"MacroIntroduced\\")', "AC5 hygiene", hyg)
    must("check_domain_observability", "AC6 build", wired_text)
    must("check_domain_observability.py", "AC6 cmd", wired_text)
    if (ROOT / "tests" / "compiler" / "test_issue_3175.cpp").is_file():
        fails.append("AC6: test_issue_3175.cpp present (forbidden #81967)")
    docs = ROOT / "docs" / "design"
    if docs.is_dir():
        for f in sorted(docs.glob("3175-*")):
            fails.append(f"AC6: docs/design/{f.name} present (forbidden #1655)")

    if fails:
        for f in fails:
            print(f"FAIL: {f}", file=sys.stderr)
        print(f"\n{len(fails)} contract row(s) failed", file=sys.stderr)
        return 1
    print(f"OK: Issue #3175 query: surface reduction — distinct public={len(public)} sunk={len(SUNK)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
