#!/usr/bin/env python3
# module: scripts/coverage/modules/cross_flat_provenance_homology.py
"""Issue #3340 linter — cross-FlatAST provenance table-index homology.

Residual of #3278: `clone_macro_body_at_depth` stamps origin via
`source.provenance(body_id)` else weak-link `body_id` (raw uint32).
Provenance is a per-FlatAST MarkerProvenanceTable index (0 = none).
Cross-pool that leftover is orphan/wrong in the TARGET table —
densify/steal can recycle slots. #3278 already zeros non-homologous
schema_cache ids under production / force-hygienic; provenance was
left as a residual.

Fix (minimal, no second hygiene model): same post-clone hook
(`ensure_cross_flat_expand_consistency`), same production / cross_flat
gate (#3980: flat OR pool), same walk: if `target.provenance(cur) != 0`
then `target.set_provenance(cur, 0)`. Prefer zero (force re-stamp / no
provenance) over inventing a table transplant. Soft/Off: no walk,
provenance copy preserved (zero-cost). No new metric, no new query key.

Gate rows:
  G1  src/compiler/macro_expansion.cpp cites Issue #3340 in
      ensure_cross_flat_expand_consistency (the cross-flat hook).
  G2  same cross_flat gate as #3278 (flat OR pool; #3980).
  G3  production / force-hygienic gate (production_defaults_active or
      g_macro_expand_sandbox_strict) — Soft/Off zero-cost.
  G4  zeros leftover provenance: set_provenance(cur, 0).
  G5  reuses existing g_hygiene_violation_in_macro_expand_total
      (no new metric / no g_3340_*).
  G6  clone_macro_body_at_depth origin stamp still present
      (source-cite for the path that feeds the homology check).
  G7  test ACs in tests/compiler/test_macro_cross_flat_hygiene.cpp
      (the #2235 suite home — issue AC5: extend existing suite).
  G8  run_checks.py gates this linter AFTER #3278.
  G9  no docs/design/3340-* (per #1655), no tests/issue*/test_issue_3340.cpp
      (per #81967 — src-aligned suites only).
"""

import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parents[3]
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent / "checks"))  # noqa: E402  (_wiring sibling)
from _wiring import WIRED_TEXT as wired_text  # noqa: E402  (sibling helper)

failures: list[str] = []


def must(ok: bool, label: str) -> None:
    if ok:
        print(f"  OK: {label}")
    else:
        failures.append(label)
        print(f"  FAIL: {label}")


def read(rel: str) -> str:
    p = ROOT / rel
    try:
        return p.read_text()
    except FileNotFoundError:
        return ""


def main() -> int:
    print("=== #3340 cross-flat provenance homology linter ===")
    macro = read("src/compiler/macro_expansion.cpp")
    test = read("tests/compiler/test_macro_cross_flat_hygiene.cpp")

    must("#3340" in macro, "G1: macro_expansion.cpp cites Issue #3340")
    must(
        "cross_flat && schema_homology_prod" in macro,
        "G2: homology walk is cross_flat (flat or pool; #3980)",
    )
    must(
        "production_defaults_active()" in macro and "g_macro_expand_sandbox_strict" in macro,
        "G3: production / force-hygienic gate (Soft/Off zero-cost)",
    )
    must(
        "target.set_provenance(cur, 0)" in macro,
        "G4: zeros leftover provenance (prefer 0 over table transplant)",
    )
    must(
        "g_hygiene_violation_in_macro_expand_total" in macro and "g_3340_" not in macro,
        "G5: reuses existing violation counter (no new metric)",
    )
    must(
        "if (target.provenance(cur) == 0)" in macro and "target.set_provenance(cur, origin)" in macro,
        "G6: clone origin stamp intact (feeds homology check)",
    )
    must("target.provenance(cloned) == 0u" in test, "G7a: AC8 provenance-zero assertion")
    must("same-pool production zeros provenance" in test, "G7b: AC9 same-pool production zeros")
    must("Soft keeps provenance copy" in test, "G7c: AC9 Soft provenance keep")
    must("leftover provenance zeroed" in test, "G7d: AC10 leftover provenance zeroed")
    must("Issue #3340" in test, "G7e: test cites #3340")
    must(
        "check_domain_misc.py" in wired_text,
        "G8: run_checks.py gates linter",
    )
    # AFTER #3278: 3340 block appears after the 3278 script name in build.py.
    # Ordering was a property of the deleted cmd_lint chain (#5246); both
    # checks are gated by run_checks.py discovery now.
    must("check_domain_observability.py" in wired_text, "G8b: #3278 still gated")
    must("check_domain_misc.py" in wired_text, "G8b: #3340 still gated")
    must(
        not any(p.name.startswith("3340-") for p in (ROOT / "docs/design").glob("3340-*"))
        if (ROOT / "docs/design").exists()
        else True,
        "G9a: no docs/design/3340-* per #1655",
    )
    must(
        not (ROOT / "tests/issues" / "test_issue_3340.cpp").exists(),
        "G9b: no tests/issue*/test_issue_3340.cpp per #81967",
    )

    if failures:
        print(f"\n#3340 linter FAILED: {len(failures)} gate(s)")
        return 1
    print("\nOK #3340 cross_flat_provenance_homology: all rows satisfied")
    return 0


if __name__ == "__main__":
    sys.exit(main())
