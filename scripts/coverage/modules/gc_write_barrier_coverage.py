#!/usr/bin/env python3
# module: scripts/coverage/modules/gc_write_barrier_coverage.py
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
    ("src/compiler/evaluator.ixx", "commit_cell_store_barriers", "gc_satb_write_slow", 120),
    ("src/compiler/evaluator.ixx", "store_cell_value", "commit_cell_store_barriers", 120),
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
    (
        "lib/rt/obj.c",
        "void aura_rt_cell_set(int64_t cell, int64_t val)",
        "aura_rt_write_barrier",
        180,
    ),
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


# Issue #5736: a new reference-storing path must not appear silently.
#
# Two closed-world invariants:
#
# 1. The aura_ext host API mints values, it does not store them. If a
#    store-shaped helper (set_/store_/write_) appears in aura_host_api, the
#    extension ABI has gained a write path: it must be gated by
#    AURA_EXT_WRITES_REF and registered here. Until then the checker fails, so
#    an extension write path cannot slip past the barrier matrix.
#
# 2. The JIT write helpers load the process-wide flag word exactly once per
#    write (a second load would mean two independent barrier checks, the
#    pattern Issue #5736 exists to prevent).
EXT_API = "include/aura_ext.h"
JIT_SINGLE_LOAD = (
    ("src/compiler/aura_jit_runtime.cpp", "aura_cell_set_checked", 1),
    ("src/compiler/aura_jit_runtime.cpp", "aura_hash_set_checked", 1),
)


def _check_ext_api(root: Path) -> list[str]:
    problems: list[str] = []
    path = root / EXT_API
    if not path.is_file():
        return [f"{EXT_API}: missing"]
    text = path.read_text(encoding="utf-8", errors="replace")
    if "AURA_EXT_WRITES_REF" not in text:
        problems.append(f"{EXT_API}: AURA_EXT_WRITES_REF flag missing")
    api = re.search(r"typedef struct aura_host_api \{(.*?)\} aura_host_api;", text, re.S)
    if api is None:
        problems.append(f"{EXT_API}: aura_host_api not found")
        return problems
    body = api.group(1)
    stores = re.findall(r"\(\*([a-z0-9_]*(?:set|store|write)[a-z0-9_]*)\)", body)
    if stores:
        problems.append(
            f"{EXT_API}: host API gained a reference-storing helper ({', '.join(sorted(set(stores)))}); "
            "gate it with AURA_EXT_WRITES_REF and register the write path in gc_write_barrier_coverage.py"
        )
    return problems


def _function_block(lines: list[str], idx: int, cap: int = 400) -> str:
    """Lines from idx to the first line that closes the function (bare '}')."""
    end = min(len(lines), idx + cap)
    for j in range(idx, end):
        if lines[j].rstrip() == "}":
            end = j + 1
            break
    return "\n".join(lines[idx:end])


def _check_jit_single_load(root: Path) -> list[str]:
    problems: list[str] = []
    for rel, helper, expected in JIT_SINGLE_LOAD:
        path = root / rel
        if not path.is_file():
            problems.append(f"{rel}: missing")
            continue
        lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
        idx = _find_marker(lines, helper + "(")
        if idx < 0:
            problems.append(f"{rel}: {helper} not found")
            continue
        block = _function_block(lines, idx)
        loads = block.count("aura_gc_barrier_load(")
        if loads != expected:
            problems.append(
                f"{rel}: {helper} performs {loads} barrier flag load(s), expected {expected} "
                "(one check per write; a second load is a second barrier)"
            )
    return problems


def run(root: Path) -> list[str]:
    problems = [p for s in SITES if (p := _check_site(root, s))]
    problems.extend(_check_flag_word(root))
    problems.extend(_check_ext_api(root))
    problems.extend(_check_jit_single_load(root))
    return problems


def self_test() -> int:
    with tempfile.TemporaryDirectory() as tmp:
        clone = Path(tmp) / "repo"
        originals: dict[str, str] = {}
        for rel in {s[0] for s in SITES} | {
            "src/compiler/runtime_shared.h",
            "src/compiler/runtime_ssot.cpp",
        }:
            src = ROOT / rel
            dst = clone / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            text = src.read_text(encoding="utf-8")
            originals[rel] = text
            dst.write_text(text, encoding="utf-8")
        # Every registered barrier and delegation must be load-bearing: removing
        # any one of them must fail the check, not just the pair write path.
        mutations = (
            (
                "src/compiler/evaluator_primitives_pair.cpp",
                "gc_satb_write_slow",
                "/* removed */",
                "a removed pair barrier",
            ),
            (
                "src/compiler/evaluator.ixx",
                "gc_satb_write_slow",
                "/* removed */",
                "a removed cell SATB barrier",
            ),
            (
                "src/compiler/evaluator.ixx",
                "commit_cell_store_barriers(ci, v)",
                "false /* removed delegation */",
                "store_cell_value no longer calling commit_cell_store_barriers",
            ),
        )
        for rel, old, new, label in mutations:
            for orig_rel, text in originals.items():
                (clone / orig_rel).write_text(text, encoding="utf-8")
            target = clone / rel
            text = originals[rel]
            if old not in text:
                print(f"self-test setup FAILED: {rel} lacks {old!r}", file=sys.stderr)
                return 1
            target.write_text(text.replace(old, new), encoding="utf-8")
            if not run(clone):
                print(f"self-test FAILED: {label} was not detected", file=sys.stderr)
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
