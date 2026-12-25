#!/usr/bin/env python3
# module: scripts/coverage/modules/evolution_audit_decision_forensic_source.py
"""Issue #3371: [obs/agent][audit] evolution-audit-decision forensic-source
bumped to 3 (WAL) even when SE-ring already had the mid (forensic-source=2),
breaking #3152's "ring first, WAL only on real miss" contract.

Contract (one row per AC):
  AC1  Soft zero-cost: no new WAL scan; `:durable` off → `durable-hit == 0`.
       The fix is a pure conditional fallback — no I/O added.
  AC2  SE ring preferred over WAL flag: typed miss + same mid in SE ring +
       WAL enabled → `forensic-source == 2` (NOT 3). `last-se-reason` /
       `last-se-denied` still come from the SE-ring match; `se-mid-miss == 0`.
  AC3  Real wrap / ring miss: typed miss + SE ring no mid + WAL on →
       `forensic-source == 3`. Default path `durable-hit == 0`; only the
       explicit `:durable` keyword does a point query.
  AC4  Old sentinels: `schema-marker-compat-r` / `forensic-source-trail|se|wal` values
       unchanged (1/2/3). `schema-evolution-audit-decision` / observe-only / overflow cap
       unchanged. No new query:* keys, no new metrics bus.
  AC5  Verify: tests/compiler/test_engine_metrics_facade.cpp evolution-
       audit-decision green. Do not touch #3338 segment window.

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
    return p.read_text(encoding="utf-8", errors="replace") if p.is_file() else ""


def main() -> int:
    fails: list[str] = []

    def _norm(text: str) -> str:
        # Anchors must survive clang-format re-indentation of the source.
        return " ".join(text.split())

    def must(n: str, label: str, hay: str) -> None:
        if _norm(n) not in _norm(hay):
            fails.append(f"{label}: missing {n!r}")

    eps = _read("src/compiler/evaluator_primitives_security.cpp")
    test = _read("tests/compiler/test_engine_metrics_facade.cpp")

    # ── AC1 + AC2 + AC3: default-path priority order (typed > ring > WAL) ─
    # The new ordering must be present in the default path (the `want_durable`
    # path stays on its existing `< 3 → 3` bump — that path is *explicit*
    # durable forensic per Issue #3205).
    must(
        "if (typed_hit) {",
        "AC2/AC3 default-path branch on typed_hit first",
        eps,
    )
    must(
        "forensic_source = 1;",
        "AC2 default-path typed-hit → 1",
        eps,
    )
    must(
        "} else if (se_ring_has_mid) {",
        "AC2 default-path else-if on se_ring_has_mid",
        eps,
    )
    must(
        "forensic_source = 2;",
        "AC2 default-path ring-hit → 2",
        eps,
    )
    must(
        "} else if (wal_enabled) {",
        "AC3 default-path else-if on wal_enabled",
        eps,
    )
    must(
        "forensic_source = 3;",
        "AC3 default-path ring-miss + WAL on → 3",
        eps,
    )
    must(
        "// Issue #3371: priority order — typed > ring > WAL > 0.",
        "AC1/AC2/AC3 #3371 fix comment block present in source",
        eps,
    )

    # ── AC2: the old unconditional < 3 → 3 bump must be gone from ──────
    # the default path. It still exists inside the durable block (Issue
    # #3205 explicit force; #3674 widened the gate to admit the
    # production/Full auto_durable arm beside it) — that's correct (same
    # block, same WAL find_recent path). Verify the durable block itself
    # is present. We do NOT require absence (durable path keeps it) — we
    # require the default path to use the new priority order (covered
    # above).
    must(
        "if ((want_durable || auto_durable) && join_mid != 0 &&",
        "AC1/AC2 want_durable keyword path preserved (#3205)",
        eps,
    )
    # The old < 3 → 3 unconditional bump pattern must be inside the
    # want_durable block only. Probe a stable fragment that only exists
    # there (after want_durable's WAL find_recent path).
    must(
        "if (forensic_source < 3)\n                            forensic_source = 3;",
        "AC2 < 3 → 3 bump scoped to want_durable keyword path",
        eps,
    )

    # ── AC4: old sentinels + schema values unchanged ─ ──
    must(
        "forensic-source-trail",
        "AC4 schema-marker-compat-r forensic-source-trail sentinel unchanged",
        eps,
    )
    must(
        "forensic-source-se",
        "AC4 schema-marker-compat-r forensic-source-se sentinel unchanged",
        eps,
    )
    must(
        "forensic-source-wal",
        "AC4 schema-marker-compat-r forensic-source-wal sentinel unchanged",
        eps,
    )
    must(
        "schema-marker-compat-r",
        "AC4 schema-marker-compat-r still present (no enum redefinition)",
        eps,
    )
    must(
        "schema-evolution-audit-decision",
        "AC4 schema-evolution-audit-decision observe-only unchanged",
        eps,
    )
    must(
        "overflow",
        "AC4 overflow cap unchanged (no new cap)",
        eps,
    )
    must(
        "query:evolution-audit-decision",
        "AC4 query:evolution-audit-decision unchanged (no new query:* keys)",
        eps,
    )

    # ── AC5: existing test extended with #3371 AC markers ──
    must(
        "3371 AC",
        "AC5 tests/compiler/test_engine_metrics_facade.cpp cites #3371",
        test,
    )
    # Verify no new test_issue_3371.cpp was invented.
    if (ROOT / "tests" / "compiler" / "test_issue_3371.cpp").is_file():
        fails.append("AC5: tests/compiler/test_issue_3371.cpp present (forbidden #81967)")
    # No docs/design/3371-* — preserve per #1655.
    docs = ROOT / "docs" / "design"
    if docs.is_dir():
        for f in sorted(docs.glob("3371-*")):
            fails.append(f"AC5: docs/design/{f.name} present (forbidden #1655)")

    # ── Linter gated by run_checks.py ─ ──
    must(
        "evolution_audit_decision_forensic_source",
        "AC5 run_checks.py gates 3371 linter",
        wired_text,
    )
    must(
        "evolution_audit_decision_forensic_source",
        "AC5 linter error message in build.py",
        wired_text,
    )

    if fails:
        for f in fails:
            print(f"FAIL: {f}", file=sys.stderr)
        print(f"\n{len(fails)} contract row(s) failed", file=sys.stderr)
        return 1
    print("OK: Issue #3371 evolution-audit-decision forensic-source priority — all AC rows satisfied")
    return 0


if __name__ == "__main__":
    sys.exit(main())
