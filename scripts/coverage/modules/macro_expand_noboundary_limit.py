#!/usr/bin/env python3
# module: scripts/coverage/modules/macro_expand_noboundary_limit.py
"""Issue #3062: macro_expand_all pass/depth limit refuse-partial without boundary.

Production (Restricted/Strict) installs a lightweight expand checkpoint
(reuse panic-checkpoint save/restore/commit) so a limit hit never returns
a half-expanded tree. Soft/Off remains zero-cost. No new query keys.

  AC1  production no-boundary pass-limit → original_root + reason 3
  AC2  MutationBoundary still restore_macro_expand_checkpoint
  AC3  Soft/Off still half-expands (zero-cost)
  AC4  install_macro_expand_checkpoint + save/commit C ABI
  AC5  extend test_macro_hygiene_limits; no test_issue_3062.cpp; no docs/design/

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

    def must(n: str, label: str, hay: str) -> None:
        if n not in hay:
            fails.append(f"{label}: missing {n!r}")

    mx = _read("src/compiler/macro_expansion.cpp")
    fib = _read("src/compiler/evaluator_fiber_mutation.cpp")
    br = _read("src/compiler/aura_jit_bridge.h")
    lim_t = _read("tests/compiler/test_macro_hygiene_limits.cpp")

    bpos = mx.find("Issue #2023: body of macro_expand_all")
    if bpos < 0:
        bpos = mx.rfind("macro_expand_all_body")
    # Issue #4687: the body grew; a fixed 12000-character window dropped the
    # deny site. Brace-match the function body so the window follows the code.
    bwin = ""
    if bpos >= 0:
        brace = mx.find("{", bpos)
        if brace >= 0:
            depth = 0
            i = brace
            while i < len(mx):
                c = mx[i]
                if c == "{":
                    depth += 1
                elif c == "}":
                    depth -= 1
                    if depth == 0:
                        break
                i += 1
            bwin = mx[bpos:i]

    # Issue #5243: the restore call moved into the shared guard type.
    gpos = mx.find("struct ExpandCheckpointGuard {")
    gwin = ""
    if gpos >= 0:
        brace = mx.find("{", gpos)
        if brace >= 0:
            depth = 0
            i = brace
            while i < len(mx):
                c = mx[i]
                if c == "{":
                    depth += 1
                elif c == "}":
                    depth -= 1
                    if depth == 0:
                        break
                i += 1
            gwin = mx[gpos:i]

    # AC1 production refuse-partial
    must("Issue #3062", "AC1 cite", mx)
    must("production_surface", "AC1 gate", bwin)
    must("is_sandbox_active", "AC1 Restricted/Strict", mx)
    must("original_root", "AC1 return", bwin)
    # Issue #3651: the no-boundary guard consults the deny-code predicate
    # (depth/pass/steal/cap/gensym) instead of the raw reason==2 load; the
    # atomic itself lives in inner_expand_production_limit_deny().
    # Issue #4687: the pass loop consults the deny-ALL wrapper, which covers
    # every expand deny code (depth/pass/steal/gensym) and delegates to the
    # bare predicate. Keep the AC1 contract, follow the new call site.
    must("inner_expand_production_limit_deny_all()", "AC1 reason gate", bwin)
    must("if (inner_expand_production_limit_deny())", "AC1 deny-all delegates to the predicate", mx)
    must("3062 AC1", "AC1 test", lim_t)

    # AC2 boundary restore (clone frame calls it; the call lives in the
    # shared guard's try_restore after #5243).
    if (
        "aura_evaluator_try_restore_macro_expand_checkpoint" not in bwin
        and "aura_evaluator_try_restore_macro_expand_checkpoint" not in gwin
    ):
        fails.append("AC2 restore: missing 'aura_evaluator_try_restore_macro_expand_checkpoint'")
    must("install_macro_expand_checkpoint", "AC2 install", mx)
    must("3062 AC2", "AC2 test", lim_t)

    # AC3 Soft/Off
    must("Soft/Off", "AC3 cite", mx)
    must("3062 AC3 Soft/Off still half-expands", "AC3 test", lim_t)

    # AC4 ABI + helper
    must("aura_evaluator_try_save_macro_expand_checkpoint", "AC4 save", fib)
    must("aura_evaluator_commit_macro_expand_checkpoint", "AC4 commit", fib)
    must("save_panic_checkpoint", "AC4 reuse save", fib)
    must("commit_panic_checkpoint", "AC4 reuse commit", fib)
    must("aura_evaluator_try_save_macro_expand_checkpoint", "AC4 hdr save", br)
    must("NameMapCheckpoint", "AC4 steal/name map unchanged", mx)
    must("3062 AC4", "AC4 test", lim_t)

    # AC5 wiring
    must("check_domain_compiler", "AC5 build", wired_text)
    must("check_domain_compiler.py", "AC5 cmd", wired_text)
    must("3062 AC5", "AC5 test", lim_t)
    if (ROOT / "tests" / "compiler" / "test_issue_3062.cpp").is_file():
        fails.append("AC5: test_issue_3062.cpp present (forbidden per #81967)")
    if _read("docs/design/3062-macro-expand-noboundary-limit.md"):
        fails.append("AC5: docs/design/ exists — forbidden per #1655")
    if "query:macro-expand-checkpoint" in _read("src/compiler/evaluator_primitives_query_obs_mid.cpp"):
        fails.append("AC5: new top-level query key (forbidden)")

    if fails:
        print(f"Issue #3062 linter FAILED ({len(fails)} rows):")
        for f in fails:
            print(f"  - {f}")
        return 1
    print("OK: Issue #3062 no-boundary expand limit refuse-partial — all AC rows satisfied")
    return 0


if __name__ == "__main__":
    sys.exit(main())
