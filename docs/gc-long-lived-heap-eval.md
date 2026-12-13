# Long-Lived Large-Heap GC Pause Evaluation & Design (Issue #5715)

## 1. Background & Baseline Measurement

Request-level arenas (`#5714`, `(with-request-arena ...)`) eliminate short-lived per-request garbage from the global collector, but long-lived heaps—session state, caches, workspace ASTs, and evolution history—still live in Aura's global index-addressed heaps (`pairs_`, `string_heap_`, `vector_heap_`, `cells_`, `g_hash_tables`, `float_pool`, `closures_shards_`, `env_frames_`).

Prior to `#5715`, `Evaluator::reclaim_tw_unreachable` executed a **monolithic stop-the-world (STW) mark-and-sweep** inside a single `TwStwHandle` epoch. Measuring the `#5713` workloads on `linux-x86_64` (`taskset -c 0`) exposes how STW pauses scale linearly with live-set size:

### Baseline Phase Breakdown (S1, 2,000,000 live cons cells = 4,000,000 live heap objects)

| Phase | Count | p50 | p99 | max | Total | Share |
|---|---:|---:|---:|---:|---:|---:|
| `safepoint` | 115 | 1 µs | 1 µs | 2 µs | 86 µs | 0.01% |
| `mark` | 115 | 1,065 µs | **63,710 µs** | **68,336 µs** | 714.4 ms | **85.1%** |
| `sweep` | 115 | 153 µs | **10,502 µs** | **11,738 µs** | 107.5 ms | **12.8%** |
| `total` (STW) | 115 | 1,256 µs | **78,544 µs** | **80,160 µs** | 839.2 ms | 100% |

Two structural insights emerge immediately from the profile:
1. **Mark alone reaches 68.3 ms** (85% of STW) on 2M live pairs + 2M live strings, aggravated by a FIFO `work` vector that grew to 16 MB (`2,000,000` entries) for linked lists and per-cycle transient `seen_*` allocations triggering kernel page faults.
2. **Sweep alone reaches 11.7 ms** (13% of STW) on 2M pairs + 2M strings—meaning an incremental mark with a monolithic sweep would **still violate the p99 < 5 ms target**. Both mark **and** sweep must be incrementally sliced.
3. **Safepoint acquisition takes 1–2 µs**, making short bounded STW slices (~1.5 ms) extremely cheap while preserving complete data-race freedom across multi-fiber workers.

---

## 2. Evaluation of Candidate Designs

We evaluated the three candidates proposed in `#5715` against S1/S2/S3 workload characteristics, Aura's runtime architecture, and cross-subsystem compatibility:

| Dimension | Option A: Generational (Copying Nursery + Remembered Set) | Option B: Incremental Tri-Color Mark + SATB Write Barrier + Bounded-Slice Sweep | Option C: Worker-Local Heaps |
|---|---|---|---|
| **S1 (2M live cons churn) pause p99** | Minor GC < 2 ms, **but major GC on 2M old-gen still freezes 30–80 ms STW** (fails max < 20 ms whenever old gen fills or triggers) | **1.53 ms p99 / 1.57 ms max** (every slice bounded by `AURA_GC_SLICE_US`, independent of live-set size) | **Does not solve S1** — single long-lived 2M-object live set on one worker still hits full STW |
| **S2 (multi-fiber req + 100k–200k live)** | Minor GC duplicates what `#5714` request arena already reclaims at O(1) cost; cross-gen barriers on every store | **1.51 ms p99** with arena, **1.53 ms p99 / 1.68 ms max** without arena (3.7× lower max) | Already largely solved by `#5714` arena; cross-fiber promotion on `channel:send` / shared cache adds deep-copy latency |
| **S3 (`mutate:rebind` + `evo:trial`)** | Nursery relocation requires rewriting `EvalValue` indices inside AST/workspace snapshots, `switch_define_snaps_`, `MutationRecord`, and `evo:trial` rollback tables | **Zero object relocation** — integer slot indices remain stable across slices; small heaps complete in a single < 0.3 ms slice | Child workspaces (`evo:trial`) share global evaluator heaps; per-worker heaps complicate workspace rollback and snapshot diffs |
| **Write-barrier overhead** | Old→young card-table / remembered-set barrier required **always-on** on every pointer store (including JIT-emitted LLVM IR for `cons`/`set-car!`/`vector-set!`/`hash-set!`/`cell-set!`) | **Yuasa SATB barrier active ONLY during `Phase::Marking`**: 1 acquire load + predicted-not-taken branch (~0.3 ns) when idle or sweeping; skips immediate ints (`< 2^40`), bools, symbols, void | Promotion barrier on every cross-fiber publish (`channel:send`, `fiber:join`, global `set!`, shared hash/pair write) |
| **JIT (`--jit`) & AOT-C (`--emit-binary`) compatibility** | **High risk**: moving nursery objects requires exact LLVM stackmaps + relocating live `int64_t` tagged indices across native frames and C FFI handles (`#5518`/`#5561`) | **Full compatibility, zero LLVM IR changes**: non-moving indices stay valid; JIT runtime helpers (`aura_cell_set_checked`, `aura_hash_set_checked`, `aura_hash_remove`) call one inline `aura_gc_satb_write_barrier`; AOT-C runtime unaffected | Medium risk: JIT heaps (`g_pair_slots`, `g_hash_tables`, `g_cell_heap`) are process-global flat tables, not worker-sharded |
| **Implementation & maintenance cost** | Very high (30–40+ person-days; high regression surface across JIT, compaction remap, and workspace snapshots) | **Focused & maintainable** (~1,000 LOC localized to `evaluator_gc.cpp`, `evaluator_eval_flat.cpp`, `locked_string_heap.hh`, and centralized write sites) | High (requires sharding 7 global slot heaps and deep promotion across fibers) |

### Decision: Option B (Incremental Tri-Color Mark + SATB Write Barrier + Bounded-Slice Sweep)

Option B is selected because:
1. **Aura's heaps are non-moving, index-addressed SoA/slot tables** (`pairs_`, `string_heap_`, `vector_heap_`, `cells_`, `g_hash_tables`, `env_frames_`). Non-moving incremental tri-color GC preserves index stability across JIT frames, AOT-C, `mutate:rebind`, `evo:trial` workspaces, and FFI opaque handles without relocation tables or LLVM stackmaps.
2. **Complementary to `#5714` request arenas**: Request arenas already handle short-lived generational churn (S2) at O(1) bulk-free cost; Option B solves the remaining orthogonal problem—bounding STW pauses on **multi-million-object long-lived heaps** (S1) where Option A's major GC and Option C still pause tens of milliseconds.
3. **Near-zero steady-state overhead**: The SATB barrier is inactive outside `Phase::Marking`, LIFO gray worklists shrink transient mark memory from 16 MB to O(depth), and persistent mark buffers eliminate per-cycle `mmap`/page-fault stalls.

---

## 3. Architecture of Implemented Option B

### State Machine (`Evaluator::IncGcState`)
An incremental cycle progresses through three phases driven by `Evaluator::maybe_reclaim_tw_unreachable()` → `Evaluator::reclaim_tw_step_incremental()`, with each slice running inside a short `TwStwHandle` epoch (`~1–2 µs` safepoint) capped at `AURA_GC_SLICE_US` (default `1500 µs`):

1. **`Idle → Marking` (Root Snapshot STW)**:
   - Captures high-water bounds (`n_pairs`, `n_strings`, `n_vecs`, `n_cells`, `n_hashes`, `n_floats`, `n_frames`, `closure_hi_at_mark`, `hash_mint_limit`, `float_mint_limit`) and free-slot bitmaps (`pair_free_at_mark`, `free_at_mark`, `vec_free_at_mark`, `cell_free_at_mark`, `env_frame_free_at_mark`) into persistent buffers (zero per-cycle `mmap` page faults).
   - Seeds the LIFO gray stack (`work`) and `pending_closures` from all live roots (thread/fiber `TwRootSet`, `top_env`, modules, IR in-flight roots, fiber results/overlays, codec in-flight roots, intern caches, switch snapshots, host/JIT pair root mirrors).
   - Enables the SATB write barrier (`inc_gc_marking_ = true`, increments `g_aura_gc_satb_active`) and immediately uses remaining slice budget for initial marking (small heaps finish in one single slice with zero extra pauses).
2. **`Marking` (Bounded Mark Slices + SATB Write Barrier + Final Remark)**:
   - Between slices, mutators run freely. Any overwrite or deletion of a reference (`set-car!`, `set-cdr!`, `vector-set!`, `vector-fill!`, `hash-set!`, `hash-remove!`, `store_cell_value`, `Env::unbind_local*`, `Env::replace_string_bindings`, and JIT `aura_cell_set_checked` / `aura_hash_set_checked` / `aura_hash_remove`) logs the overwritten `old_val` to the SATB buffer (skipping immediates and non-channel ints `< 2^40`).
   - Any slot newly minted above snapshot bounds is implicitly black; any freelist slot reused mid-cycle (`mint_pair`, `mint_vector`, `mint_vector_fill`, `alloc_cell`, `alloc_env_frame`) is marked black (`seen_*[id] = 1` / `live_frame[id] = 1`) under the heap's existing lock. Request-arena string frees mid-cycle mark `free_at_mark[id] = 1` so re-minted slots cannot be swept.
   - Each mark slice drains SATB entries and pops `work` in 1,024-item batches until `deadline_us`.
   - Once `work` and `pending_closures` empty, a brief **Final Remark** (`< 0.5 ms`, since existing live objects are already marked) re-scans live roots + final SATB entries to fixpoint, disarms the SATB barrier, and transitions to `Sweeping`.
3. **`Sweeping` (Bounded-Slice Sweep across 7 Stages)**:
   - Sweeps `pairs_` (8,192/chunk), `string_heap_` (`LockedStringHeap::release_unmarked_range`, 8,192/chunk), `vector_heap_` (8,192/chunk), `cells_` (8,192/chunk), `g_hash_tables` (4,096/chunk), `float_pool` (`aura_float_pool_release_unmarked_range`, 8,192/chunk), and finalizes `closures_shards_`, `env_frames_`, JIT pairs, opaque finalizers, and channels.
   - Every heap appends only newly dead slots (`!seen && !free_at_mark && !on_freelist && !arena_owned`) so freelist invariants hold at every chunk boundary—allowing `inc_gc_abort()` to safely reset in O(1) on compaction, truncation, or explicit synchronous `(gc-heap)`.
   - On cycle completion, accumulated `cycle_gc_us` feeds the `#5732` pause-budget duty cycle and `#5733` `malloc_trim(0)`.

### Runtime Configuration & Observability
- `AURA_GC_INCREMENTAL` (default `"1"`): `"0"` / `"off"` restores monolithic STW for A/B comparison.
- `AURA_GC_SLICE_US` (default `1500`, clamped `[200, 10000]`): per-slice STW target in microseconds.
- `(engine:metrics "query:gc-pause-stats")` exports `gc-incremental-slices`, `gc-incremental-cycles`, and `gc-satb-writes`.

---

## 4. Verification & Measured Before / After Results

All measurements pinned to core 0 (`taskset -c 0`) on `linux-x86_64` via `tests/bench/pause_bench.py`:

### S1 — 2,000,000 Live Cons Cells (4,000,000 Live Heap Objects, 300 Batches, 3-Run Median)

| Metric | Pre-PR Monolithic STW | Same-Binary `AURA_GC_INCREMENTAL=0` | Incremental Option B (`AURA_GC_INCREMENTAL=1`) | Target | Status |
|---|---:|---:|---:|---|---|
| **STW Pause p99** | 38.21 ms | 28.69 ms | **1.53 ms** (1,526 µs) | `< 5 ms` | **PASS (25× vs pre-PR)** |
| **STW Pause p999** | 39.93 ms | 28.84 ms | **1.56 ms** (1,555 µs) | — | **PASS** |
| **STW Pause max** | 41.68 ms | 29.35 ms | **1.57 ms** (1,572 µs) | `< 20 ms` | **PASS (26.5× vs pre-PR)** |
| **Total GC Pause Time** | 779.9 ms (13.19%) | 606.5 ms (10.81%) | **403.8 ms** (7.31%) | — | **-48% GC time** |
| **Wall Time (Throughput)** | 5,915 ms | 5,578 ms | **5,522 ms** (+1.0% faster) | `< 10% drop` | **PASS (0% drop)** |
| **Batch Max Latency** | 60 ms (`over30=6`) | 48 ms (`over30=6`) | **34 ms** (`over30=1`) | — | **Improved** |

### Standard S1 (200k), S2, and S3 Workloads

| Workload | Metric | Baseline (Monolithic STW) | Incremental Option B | Delta |
|---|---|---:|---:|---|
| **S1 (200k live, 500 batches)** | STW p99 / max | 10.03 ms / 10.97 ms | **1.58 ms / 1.59 ms** | **-84% p99, -86% max** |
| **S1 (200k live, 500 batches)** | `batch_over30` / wall | 162 / 12,964 ms | **0 / 9,131 ms** | **Zero >30 ms spikes, -30% wall** |
| **S2 (100k live, 4 fibers, arena=1)** | STW p99 / max / wall | 2.18 ms / 2.41 ms / 160 ms | **1.51 ms / 2.11 ms / 153 ms** | **-31% p99, faster wall** |
| **S2 (200k live, 4 fibers, arena=0)** | STW p99 / max / wall | 5.06 ms / 6.14 ms / 175 ms | **1.53 ms / 1.68 ms / 172 ms** | **-70% p99, -73% max** |
| **S3 (`mutate:rebind` + `evo:trial`)** | STW p99 / max | 0.246 ms / 0.257 ms | **0.240 ms / 0.256 ms** | **No regression (1-slice completion)** |

### Large live set at a blocked wait (Issue #5920)

The S1/S2 rows above allocate on a walking tree-walker thread. A long-lived
server is different: its accept / `fiber:sleep` / `fiber:join` loop reaches
`reclaim_tw_at_blocked_wait()` between wait slices. That path used to run a
**full** tree-walker cycle when the window was due, so a 1.2 GB live set paid
a 20-70 ms STW every few slices (the #5920 profile: 26 ms p50 / 76 ms max).
The full cycle bypassed `AURA_GC_SLICE_US` by design.

It now advances **one incremental slice** per blocked wait (and the
blocked-wait collector may mark the bodies parked for it). At 800k live
pairs with a churning fiber and a 300-slice `fiber:sleep` loop the trace has
no `tw_reclaim` full cycle: `tw_inc_gc total` p99 1.98 ms, max 3.1 ms at the
default 1500 µs slice. A blocked wait that resumes every 20 ms therefore
drains the cycle at roughly the slice budget instead of one long pause.

`AURA_GC_INCREMENTAL=0` restores the old full-cycle behavior; it is an A/B
switch, not a large-heap configuration.

### Recommended high-allocation service configuration

- `AURA_GC_INCREMENTAL=1` (default) and `AURA_GC_SLICE_US=1500` (or `1000`
  for a tighter p99). Do not raise the slice to make the cycle finish
  sooner; more slices is the point.
- `AURA_GC_PACE=cpu=5,pause=1500` (default) keeps GC work at a duty cycle.
  A lower `cpu` target trades reclaim throughput for mutator time.
- `AURA_HEAP_MAX` sets the RSS ceiling that arms the budget-pressure/idle
  reclaim path. Leave room for the collector's own mark bitmaps and
  deferred sweeps; a value at the machine's physical limit turns pressure
  reclaim into an OOM.
- `AURA_GC_HEAP_RESERVE_MB` (default 2) keeps warm free regions for
  scavenging. Raising it holds more RSS between cycles; the region size
  (`AURA_GC_REGION_KB`, default 256) trades page-return granularity for
  allocator bookkeeping.
- `AURA_GC_STICKY=1` is the non-moving generational prototype (#5744), not
  a production default; it changes old-object marking and should be
  evaluated on the workload before it is enabled.
- `AURA_GC_TRACE=/path.jsonl` is the measurement: look for `phase=total`
  p99/max, and for `source=tw_reclaim` full cycles at a blocked wait.
