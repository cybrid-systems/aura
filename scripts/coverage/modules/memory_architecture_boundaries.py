#!/usr/bin/env python3
# module: scripts/coverage/modules/memory_architecture_boundaries.py
"""Issue #6114: memory architecture boundaries and hot-path PMR guard.

Verifies the contract recorded in docs/memory-architecture.md:
  * retained std::pmr control-plane scratch is documented, while runtime
    value heaps / immutable module epochs / startup arena headers do not
    reintroduce pmr virtual allocation or monotonic/new_delete resources;
  * FlatAST dense columns use the RegionHeap recyclable resource;
  * IR SoA columns use ModuleEpochArena sealed spans, not the retired
    global slab side map;
  * startup phase, persistent slab flags, module epoch promotion and
    gc_module retirement stay wired together;
  * the memory e2e benchmark driver exists.

Exit 0 = all rows satisfied.
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]


def _read(rel: str) -> str:
    path = ROOT / rel
    return path.read_text(encoding="utf-8", errors="replace") if path.is_file() else ""


def _strip_comments(src: str) -> str:
    src = re.sub(r"/\*.*?\*/", "", src, flags=re.S)
    src = re.sub(r"//[^\n]*", "", src)
    return src


def _must_absent(fails: list[str], label: str, needles: list[str], hay: str) -> None:
    for needle in needles:
        if needle in hay:
            fails.append(f"{label}: forbidden {needle!r}")


def _must_present(fails: list[str], label: str, needles: list[str], hay: str) -> None:
    for needle in needles:
        if needle not in hay:
            fails.append(f"{label}: missing {needle!r}")


def main() -> int:
    fails: list[str] = []

    docs = _read("docs/memory-architecture.md")
    if not docs:
        fails.append("docs/memory-architecture.md: missing")
    else:
        _must_present(
            fails,
            "docs boundaries",
            [
                "RegionHeap",
                "PairHeap",
                "CellHeap",
                "StringSlotStore",
                "WorkerTlabContext",
                "ModuleEpochArena",
                "StartupBumpArena",
                "kEpochPersistent",
                "RegionMemoryResource",
                "monotonic_buffer_resource",
                "new_delete_resource",
                "src/compiler/service_dirty.cpp",
                "src/compiler/service_eval_ir.cpp",
                "src/compiler/evaluator_primitives_eval.cpp",
                "gc_module",
                "Dynamic `require`",
            ],
            docs,
        )

    # 1. Hot-path headers: no PMR allocation / monotonic / new_delete.
    pmr_ban_files = [
        "src/core/epoch_arena.hh",
        "src/core/startup_arena.hh",
        "src/compiler/pair_heap.hh",
        "src/compiler/cell_heap.hh",
        "src/compiler/worker_tlab_context.hh",
    ]
    for rel in pmr_ban_files:
        code = _strip_comments(_read(rel))
        _must_absent(
            fails,
            rel,
            [
                "std::pmr",
                "memory_resource",
                "monotonic_buffer_resource",
                "new_delete_resource",
            ],
            code,
        )

    region_heap = _strip_comments(_read("src/core/region_heap.hh"))
    if not region_heap:
        fails.append("src/core/region_heap.hh: missing")
    else:
        region_core, _, region_adapter = region_heap.partition("class RegionMemoryResource")
        if not region_adapter:
            fails.append("region_heap.hh: RegionMemoryResource adapter missing")
        _must_absent(
            fails,
            "region_heap core",
            [
                "std::pmr",
                "monotonic_buffer_resource",
                "new_delete_resource",
            ],
            region_core,
        )
        _must_present(
            fails,
            "region_heap adapter",
            ["RegionMemoryResource", "std::pmr::memory_resource"],
            region_adapter,
        )

    # 2. StringSlotStore storage bodies bypass PMR and use RegionHeap L3 direct.
    string_heap = _strip_comments(_read("src/compiler/locked_string_heap.hh"))
    _must_absent(
        fails,
        "locked_string_heap",
        ["res_->", "monotonic_buffer_resource", "new_delete_resource"],
        string_heap,
    )
    if string_heap.count("alloc_large_direct") < 2:
        fails.append("locked_string_heap: StringSlotStore page/block RegionHeap path missing")

    # 3. FlatAST dense columns recyclable RegionHeap resource.
    ast = _strip_comments(_read("src/core/ast.ixx"))
    _must_present(
        fails,
        "FlatAST dense columns",
        [
            "struct DenseChildSnapshot",
            "std::shared_ptr<DenseChildSnapshot> dense_snapshot_",
        ],
        ast,
    )
    _must_absent(
        fails,
        "FlatAST dense columns",
        [
            "std::pmr::monotonic_buffer_resource runtime_resource_",
            "aura::region_heap::RegionMemoryResource runtime_resource_",
        ],
        ast,
    )

    # 4. IR SoA columns: ModuleEpochArena sealed spans; old side map retired.
    soa = _strip_comments(_read("src/compiler/ir_soa.ixx"))
    _must_present(
        fails,
        "IR SoA epoch columns",
        ["ModuleEpochArena", "bind_epoch_arena", "sealed_span", "kIrSoaColumnEpochArenaIssue = 6113"],
        soa,
    )
    _must_absent(
        fails,
        "IR SoA epoch columns",
        [
            "column_slab_shards()",
            "column_slab_for(",
            "rekey_column_slab",
            "IrSoaColumnSlab",
            "IrSoaSlabUpstream",
        ],
        soa,
    )
    match = re.search(r"struct IrSoaArenaColumn\s*\{(?P<body>.*?)\n\};", soa, flags=re.S)
    if not match:
        fails.append("ir_soa.ixx: IrSoaArenaColumn definition missing")
    else:
        _must_absent(
            fails,
            "IrSoaArenaColumn",
            ["std::pmr", "memory_resource", "monotonic_buffer_resource"],
            match.group("body"),
        )

    # 5. Startup persistent arena / slab / module epoch unification.
    startup = _strip_comments(_read("src/core/startup_arena.hh"))
    _must_present(
        fails,
        "startup arena",
        ["class StartupBumpArena", "seal_and_promote", "startup_phase_active", "begin_startup_phase"],
        startup,
    )
    slab = _strip_comments(_read("src/compiler/gc_slab_header.hh"))
    _must_present(
        fails,
        "gc slab persistent flag",
        ["kEpochPersistent", "mark_epoch_persistent", "epoch_persistent"],
        slab,
    )
    pair = _strip_comments(_read("src/compiler/pair_heap.hh"))
    cell = _strip_comments(_read("src/compiler/cell_heap.hh"))
    _must_present(fails, "pair heap persistent slabs", ["mark_persistent_slabs_below"], pair)
    _must_present(fails, "cell heap persistent slabs", ["mark_persistent_slabs_below"], cell)
    arena = _strip_comments(_read("src/core/arena.ixx"))
    _must_present(
        fails,
        "arena startup epoch promotion",
        ["promote_startup_epochs", "module_epoch_is_persistent", "startup_phase_active"],
        arena,
    )
    epoch = _strip_comments(_read("src/core/epoch_arena.hh"))
    _must_present(
        fails,
        "module epoch persistence",
        ["mark_startup_origin", "promote_persistent", "startup_origin"],
        epoch,
    )
    main = _strip_comments(_read("src/main.cpp"))
    serve = _strip_comments(_read("src/serve/serve_async.cpp"))
    eval_gc = _strip_comments(_read("src/compiler/evaluator_gc.cpp"))
    loader = _strip_comments(_read("src/compiler/evaluator_module_loader.cpp"))
    _must_present(fails, "main startup phase", ["begin_startup_phase", "end_startup_phase"], main)
    _must_present(fails, "serve startup phase", ["end_startup_phase"], serve)
    _must_present(
        fails,
        "evaluator startup GC coordination",
        [
            "promote_startup_phase_",
            "startup_phase_touched_",
            "seal_and_promote",
            "promote_startup_epochs",
            "retire_startup_module",
        ],
        eval_gc,
    )
    _must_present(
        fails,
        "module loader startup records",
        ["note_startup_module_loaded", "retire_startup_module", "note_module_epoch_source"],
        loader,
    )

    # 6. Benchmark suite present.
    bench = _read("tests/bench/memory_architecture_e2e.py")
    if not bench:
        fails.append("tests/bench/memory_architecture_e2e.py: missing")
    else:
        _must_present(
            fails,
            "memory e2e benchmark",
            ["64", "median", "gc-pause-count", "test_pmr_alloc_fiber_safe", "test_region_heap_alloc"],
            bench,
        )

    if fails:
        for item in fails:
            print(f"FAIL: {item}")
        return 1
    print("OK: memory architecture boundaries (#6114) satisfied")
    return 0


if __name__ == "__main__":
    sys.exit(main())
