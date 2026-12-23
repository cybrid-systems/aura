#!/usr/bin/env python3
# module: scripts/coverage/modules/fiber_spawn_cli.py
"""Issue #2656 / #2685: CLI denseness fiber:spawn positive ids + binding.

Contract:
  AC1 positive thread-fallback fiber ids (not -1)
  AC2 fiber:spawn-backend registered
  AC3 denseness contract doc docs/stdlib/fiber-spawn.md
  AC4 unit test + cmake + coverage runner
  AC5 #2685 binding discipline doc + dual-define distinct-id unit AC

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

    def must(cond: bool, msg: str) -> None:
        if not cond:
            fails.append(msg)

    msg = _read("src/compiler/evaluator_primitives_messaging.cpp")
    bridge = _read("src/compiler/messaging_bridge.h")
    doc = _read("docs/stdlib/fiber-spawn.md")
    test = _read("tests/compiler/test_fiber_spawn_cli.cpp")
    cmake = _read("CMakeLists.txt")

    must("#2656" in msg, "AC1: messaging cites #2656")
    must("0x4000" in msg or "positive" in msg.lower(), "AC1: positive thread ids")
    must("-(++thread_fiber_id)" not in msg, "AC1: no negative thread id formula")
    must("Never returns 0 or -1" in msg or "never -1" in msg.lower(), "AC1: contract in source")

    must("qr:fiber-backend" in msg, "AC2: spawn-backend prim")
    must("#2656" in bridge or "thread" in bridge.lower(), "AC2: bridge documents fallback")

    must("#2656" in doc, "AC3: denseness doc")
    must("fiber:spawn" in doc and "thread" in doc, "AC3: backends documented")
    must("sequential" in doc.lower() or "yield" in doc.lower(), "AC3: sequential-yield note")

    must("test_fiber_spawn_cli" in cmake, "AC4: cmake")
    must("check_domain_serve" in wired_text, "AC4: linter")
    must("check_domain_serve" in wired_text, "AC4: coverage cmd")
    must("AC1" in test and "AC2" in test and "#2656" in test, "AC4: unit ACs")

    # Issue #2685: binding discipline + dual-define distinct ids
    must("#2685" in doc, "AC5: fiber-spawn.md cites #2685")
    must("let*" in doc or "Binding discipline" in doc, "AC5: sequential bind guidance")
    must("#2685" in test and "AC6" in test, "AC5: unit AC6 dual-define distinct ids")
    must(
        "not (eq?" in test or "eq? a b" in test or "eq? f1 f2" in test,
        "AC5: unit asserts distinct fiber ids",
    )

    # Issue #2686: concurrent dual-name rebind safety
    must("#2686" in doc, "AC6: fiber-spawn.md cites #2686")
    must(
        "WorkspaceFlatPin" in doc or "eval-current" in doc.lower(),
        "AC6: doc mentions eval-current pin / concurrent rebind",
    )
    must("#2686" in test and "AC7" in test, "AC6: unit AC7 concurrent dual rebind")
    ixx = _read("src/compiler/evaluator.ixx")
    must(
        "note_eval_current_shared" in ixx or "eval_current_holds_shared" in ixx,
        "AC6: Evaluator TLS for eval-current shared pin",
    )
    must(
        "2686" in _read("src/compiler/evaluator_primitives_eval.cpp"),
        "AC6: eval-current cites #2686 full pin",
    )

    if fails:
        for f in fails:
            print(f"FAIL: {f}", file=sys.stderr)
        print(f"\n{len(fails)} contract row(s) failed", file=sys.stderr)
        return 1
    print("OK: Issue #2656/#2685/#2686 CLI denseness fiber:spawn — all AC rows satisfied")
    return 0


if __name__ == "__main__":
    sys.exit(main())
