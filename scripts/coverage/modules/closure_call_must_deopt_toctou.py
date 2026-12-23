#!/usr/bin/env python3
# module: scripts/coverage/modules/closure_call_must_deopt_toctou.py
"""Issue #2472: aura_closure_call MustDeopt lock-downgrade TOCTOU closed.

Contract:
  AC1 free+realloc identity / stress test present
  AC2 exclusive re-verify freed + func_id + must_deopt
  AC3 baseline force-deopt retained
  AC4 source cites #2472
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

    rt = _read("src/compiler/aura_jit_runtime.cpp")
    test = _read("tests/compiler/test_closure_call_must_deopt_toctou.cpp")
    cmake = _read("CMakeLists.txt")

    # Locate MustDeopt section inside the blessed dispatch entry
    # (Issue #3635: aura_closure_call is a thin forward; the transaction
    # body moved to aura_closure_dispatch_native_checked).
    idx = rt.find("int64_t aura_closure_dispatch_native_checked(")
    # Window 20000 / 4200: grown as the prologue grew — the #3948 densify
    # refuse, then the #3972 this-window remap arm inserted ahead of the
    # #2128 consume block (refuses must precede consume), then the #4606
    # RefPrimitive-callee refuse arm inserted ahead of the legacy
    # callee_val echo (that arm pushes the MustDeopt block further down
    # the entry), then the #4636 native-dispatch cycle guard (the refuse
    # for a callee that re-enters the innermost native activation, also
    # ahead of the consume block), then the #5717 direct FFI fast path.
    # Grow the window with the function, assertions unchanged.
    body = rt[idx : idx + 20000] if idx >= 0 else ""
    md = body.find("MustDeoptBeforeNextCall")
    md_body = body[md : md + 4200] if md >= 0 else ""

    must("Issue #2472", "AC1", rt)
    must("2472 AC1", "AC1", test)
    must("free+realloc", "AC1", test.lower())

    must("orig_func_id", "AC2", md_body)
    must("g_closure_freed", "AC2", md_body)
    must("g_closure_must_deopt", "AC2", md_body)
    must("force_deopt_fail", "AC2", md_body)

    must("2472 AC3", "AC3", test)
    must("force-deopt", "AC3", test.lower())

    must("Issue #2472", "AC4", rt)
    must("2472 AC4", "AC4", test)
    must("lock-downgrade TOCTOU", "AC4", rt)

    must("check_domain_gc", "gate", wired_text)
    must("check_domain_gc.py", "gate", wired_text)
    must("test_closure_call_must_deopt_toctou", "gate", cmake)
    must("2472 AC5", "gate", test)

    if fails:
        for f in fails:
            print(f"FAIL: {f}", file=sys.stderr)
        print(f"\n{len(fails)} contract row(s) failed", file=sys.stderr)
        return 1
    print("OK: aura_closure_call MustDeopt TOCTOU #2472 coverage contract clean")
    return 0


if __name__ == "__main__":
    sys.exit(main())
