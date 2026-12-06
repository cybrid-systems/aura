#!/usr/bin/env python3
"""The GC write-barrier registry cannot silently lose a write path (#5736).

Every write primitive that stores a heap reference must call one barrier
variant. This check pins the registered sites and fails when the barrier call
disappears from the registration block, or when the process-wide barrier flag
word loses a bit / gains a second definition.
"""

from __future__ import annotations

import argparse
import re
import sys
import tempfile
from pathlib import Path

_HERE = Path(__file__).resolve()
ROOT = _HERE.parents[3] if (_HERE.parents[3] / "src").is_dir() else _HERE.parents[2]

# (file, marker that identifies the write path, required barrier token, window)
SITES: list[tuple[str, str, str, int]] = [
    ("src/compiler/evaluator_primitives_pair.cpp", '"set-car!"', "gc_satb_write_slow", 260),
    ("src/compiler/evaluator_primitives_pair.cpp", '"set-cdr!"', "gc_satb_write_slow", 260),
    ("src/compiler/evaluator_primitives_vector.cpp", '"vector-set!"', "gc_satb_write_slow", 300),
    ("src/compiler/evaluator_primitives_vector.cpp", '"vector-fill!"', "gc_satb_write_slow", 300),
    ("src/compiler/evaluator_primitives_vector.cpp", '"hash-set!"', "gc_satb_write_slow", 300),
    ("src/compiler/evaluator_primitives_vector.cpp", '"hash-remove!"', "gc_satb_write_slow", 300),
    ("src/compiler/evaluator.ixx", "store_cell_value", "gc_satb_write_slow", 120),
    ("src/compiler/evaluator_eval_flat.cpp", '"env-set"', "arena_promote_value", 200),
    (
        "src/compiler/evaluator_security.cpp",
        "seal_workspace_values(std::span<const types::EvalValue> roots)",
        "arena_promote_value",
        80,
    ),
    (
        "src/compiler/evaluator_primitives_messaging.cpp",
        '"channel-send"',
        "arena_promote_value",
        300,
    ),
    (
        "src/compiler/evaluator_primitives_messaging.cpp",
        '"fiber-spawn"',
        "arena_promote_value",
        300,
    ),
    (
        "src/compiler/aura_jit_runtime.cpp",
        "aura_cell_set_checked",
        "aura_gc_satb_record_slow",
        200,
    ),
    (
        "src/compiler/aura_jit_runtime.cpp",
        "aura_hash_set_checked",
        "aura_gc_satb_record_slow",
        200,
    ),
    ("src/compiler/aura_jit_runtime.cpp", "aura_hash_remove", "aura_gc_satb_record_slow", 600),
]

BITS = ("kAuraGcBarrierSatb", "kAuraGcBarrierArena", "kAuraGcBarrierCard", "kAuraGcBarrierVerify")


def _find_marker(lines: list[str], marker: str) -> int:
    for i, line in enumerate(lines):
        if marker in line:
            return i
    return -1


def _check_site(root: Path, site: tuple[str, str, str, int]) -> str | None:
    rel, marker, barrier, window = site
    path = root / rel
    if not path.is_file():
        return f"{rel}: missing file"
    lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
    idx = _find_marker(lines, marker)
    if idx < 0:
        return f"{rel}: write path {marker} not found (registry drifted?)"
    block = "\n".join(lines[idx : idx + window])
    if barrier not in block:
        return f"{rel}: {marker} at line {idx + 1} has no {barrier} within {window} lines"
    return None


def _check_flag_word(root: Path) -> list[str]:
    problems: list[str] = []
    header = (root / "src/compiler/runtime_shared.h").read_text(encoding="utf-8")
    ssot = (root / "src/compiler/runtime_ssot.cpp").read_text(encoding="utf-8")
    for bit in BITS:
        if bit not in header:
            problems.append(f"runtime_shared.h: barrier bit {bit} missing")
    if "extern std::atomic<std::uint32_t> g_aura_gc_barrier_flags;" not in header:
        problems.append("runtime_shared.h: g_aura_gc_barrier_flags declaration missing")
    if "aura_gc_barrier_load()" not in header:
        problems.append("runtime_shared.h: aura_gc_barrier_load() single-load helper missing")
    definitions = re.findall(r"^std::atomic<std::uint32_t> g_aura_gc_barrier_flags", ssot, flags=re.MULTILINE)
    if len(definitions) != 1:
        problems.append(
            f"runtime_ssot.cpp: expected exactly one g_aura_gc_barrier_flags definition, got {len(definitions)}"
        )
    return problems


def run(root: Path) -> list[str]:
    problems = [p for s in SITES if (p := _check_site(root, s))]
    problems.extend(_check_flag_word(root))
    return problems


def self_test() -> int:
    with tempfile.TemporaryDirectory() as tmp:
        clone = Path(tmp) / "repo"
        for rel in {s[0] for s in SITES} | {
            "src/compiler/runtime_shared.h",
            "src/compiler/runtime_ssot.cpp",
        }:
            src = ROOT / rel
            dst = clone / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_text(src.read_text(encoding="utf-8"), encoding="utf-8")
        # Break one registered write path by removing its barrier call.
        target = clone / "src/compiler/evaluator_primitives_pair.cpp"
        text = target.read_text(encoding="utf-8").replace("gc_satb_write_slow", "/* removed */")
        target.write_text(text, encoding="utf-8")
        if not run(clone):
            print("self-test FAILED: a removed barrier was not detected", file=sys.stderr)
            return 1
    print("self-test OK")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    problems = run(ROOT)
    if problems:
        for problem in problems:
            print(f"FAIL: {problem}", file=sys.stderr)
        print(
            "Issue #5736: a reference-storing write path must call a barrier variant; "
            "update the registry + barrier together.",
            file=sys.stderr,
        )
        return 1
    print(f"OK: {len(SITES)} registered GC write paths carry a write barrier (#5736)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
