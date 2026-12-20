# Aura Memory Architecture — Retained and Retired `std::pmr` Boundaries

Status: v0.3.12 memory closeout (#6110–#6114). This document is the
source of truth for which allocators own which memory tier and where
`std::pmr` remains intentionally allowed. The static audit
`scripts/coverage/checks/check_memory_architecture_boundaries.py` enforces
the machine-checkable part of this contract in `python3 build.py gate`.

## 1. Layer map

| Layer | Owner | Contract | Runtime allocation path |
|---|---|---|---|
| Core region allocator | `RegionHeap` (`src/core/region_heap.hh`) | 2 MiB THP-safe superblocks, L1 private / L2 sharded size classes / L3 large direct mmap, lock-free TCache, THP-aware page return | Native `alloc_direct` / `free_sized_aligned` |
| Shared value heaps | `PairHeap`, `CellHeap`, `StringSlotStore` / `LockedStringHeap`, `WorkerTlabContext` | Embedded `GcSlabHeader`, per-worker TLABs, MPSC remote-free stacks, stable slots | Direct `RegionHeap` / slab bump; no per-object `pmr` virtual dispatch |
| Dense AST columns | `FlatAST::runtime_resource_` (`src/core/ast.ixx`) | Recyclable dense-child buffers whose old copies return to `RegionHeap` | `RegionMemoryResource` adapter over `RegionHeap` |
| Mutable AST slab | `ArenaSlabResource` in `ASTArena` (`src/core/arena.ixx`) | Intrusive segmented free bins in the slab + boundary tags; no per-allocation RB-tree nodes | `ArenaSlabResource::do_allocate` / `do_deallocate` |
| Request scratch | `RequestArena` (`src/core/request_arena.hh`) | Fiber/request-scoped bump frames with escape promotion; not replaced by startup arena | RegionHeap-backed request frames |
| Module immutable products | `ModuleEpochArena` (`src/core/epoch_arena.hh`) | Bump builder → `seal()` → `std::span<const T>` read-only views; atomic refcount releases old revisions O(1) | `RegionHeap::alloc_large_direct` blocks |
| Startup persistence | `StartupBumpArena` (`src/core/startup_arena.hh`) + `GcSlabHeader::kEpochPersistent` | Explicit startup flag, GC deferral, one zero-copy promotion to persistent epoch, per-module records retired on unload | RegionHeap large chunks + persistent slab flags |

## 2. Retained `std::pmr` control-plane areas

`std::pmr::monotonic_buffer_resource` remains acceptable only for bounded,
single-threaded, short-lived control/scratch data that never lives in a
runtime value or immutable module hot path. Current intentional sites:

- `src/compiler/service.ixx` — localized scratch buffers in service
  compile helpers (monotonic scratches near lines 8518/8656; the legacy
  `CountingMR` diagnostic wrapper at ~12823).
- `src/compiler/service_dirty.cpp` — per-operation dirty/relower scratch
  monotonic resources (near lines 1468/1714/1870).
- `src/compiler/service_eval_ir.cpp` — one bounded eval-IR scratch
  monotonic resource (near line 538).
- `src/compiler/evaluator_primitives_eval.cpp` — local eval scratch
  buffers (near lines 2642/2682).

These regions are stack-lifetime or confined to one service operation and
are never cached in evaluator/runtime values. The bridge for AST dense
columns is `RegionMemoryResource` in `src/core/region_heap.hh`; it is an
adapter to the RegionHeap, not a second allocator policy.

## 3. Hot-path red lines (forbidden)

The following paths must not introduce `std::pmr::memory_resource` virtual
allocation, `std::pmr::monotonic_buffer_resource`, or
`std::pmr::new_delete_resource`:

- `src/core/region_heap.hh` core allocator (the `RegionMemoryResource`
  adapter at the bottom is the only PMR bridge);
- `src/core/epoch_arena.hh` (`ModuleEpochArena`);
- `src/core/startup_arena.hh` (`StartupBumpArena`);
- `src/compiler/pair_heap.hh` and `src/compiler/cell_heap.hh`;
- `src/compiler/worker_tlab_context.hh`;
- `StringSlotStore` allocation bodies in `src/compiler/locked_string_heap.hh`
  (its compatibility `res_` pointer/accessor may remain for old surface
  callers, but allocation bodies use RegionHeap L3 direct slabs);
- `IrSoaArenaColumn` in `src/compiler/ir_soa.ixx` (its 24-byte layout holds
  data/size/capacity plus a `ModuleEpochArena*`, never a PMR allocator).

`FlatAST` dense columns must keep `aura::region_heap::RegionMemoryResource
runtime_resource_`. `IRModuleV2` columns must keep `ModuleEpochArena`
ownership and sealed-span exposure; the old global sharded
`column_slab_shards` / `column_slab_for` / `rekey_column_slab` side map is
retired.

## 4. Module epochs and startup persistence

1. **Explicit startup phase.** `begin_startup_phase()` is called at process
   entry and `end_startup_phase()` is called at the explicit boundary
   (oneshot prelude end, `--load` bootstrap, or before serve scheduler IO
   run). Startup phase is a flag, never a timer.
2. **GC deferral during startup.** While `Evaluator::in_startup_phase()` is
   true, TW/file/incremental/compact GC entry points stand down; the
   startup GC trigger count is zero.
3. **Zero-copy promotion.** At phase end, `StartupBumpArena::seal_and_promote()`
   seals its metadata and `PairHeap`/`CellHeap::mark_persistent_slabs_below`
   marks startup slabs with `GcSlabHeader::kEpochPersistent`.
   `ModuleEpochArena` records created during startup carry
   `startup_origin` and are promoted by `ArenaGroup::promote_startup_epochs()`.
4. **Module lifecycle.** `evaluator_module_loader.cpp` records per-module
   startup descriptors (arena/env/epoch + pair/cell/string/vector high
   watermarks). `gc_module` / `reset_module` retire the descriptor and drop
   the module epoch reference; outstanding snapshots keep the old epoch
   alive via atomic refcount. Dynamic `require` after startup creates
   ordinary non-persistent epochs.
5. **Write barrier unchanged.** Persistence does not add a read barrier or
   object movement. Writes to persistent/old objects continue through the
   existing card-table/SATB barrier rules in `docs/gc-design.md`.

## 5. Static audit and benchmark suite

- Static audit: `scripts/coverage/checks/check_memory_architecture_boundaries.py`
  is discovered by `scripts/coverage/run_checks.py` and runs in
  `python3 build.py gate`. It checks hot-header PMR bans, FlatAST/IR epoch
  boundaries, startup/unload integration, and this document's contract.
- A/B benchmark driver: `tests/bench/memory_architecture_e2e.py` runs the
  64-module default-JIT startup workload 3 times (median hot start, peak
  RSS, startup GC count), the 1000-round rebind/FlatAST RSS workload, and
  the multi-thread RegionHeap release chaos check. It emits a JSON report
  and a Markdown table for issue evidence.
- Focused correctness tests: `test_region_heap_alloc`,
  `test_pmr_alloc_fiber_safe`, `test_aot_jit_stamp_batch`,
  `test_pure_init_snapshot`, and the process memory probes
  (`test_fiber_server_latency`, `test_cell_pool_cooldown`,
  `test_fiber_shell_reclaim`) exercise startup promotion, module unload,
  dynamic require and steady-state GC resumption.

## 6. Non-goals / invariants

- No third-party allocator (no jemalloc/mimalloc/Folly); standard library
  and `offload:*` only.
- JIT stays enabled by default; sandbox/capability provenance and 56-bit
  tagged `EvalValue` representation are unchanged.
- Objects remain non-moving under the current GC contract; persistent
  promotion is flag-based.
- Cross-platform page return stays in `RegionHeap` (`MADV_NOHUGEPAGE +
  MADV_DONTNEED` on Linux, `MADV_FREE` on macOS ARM64).
