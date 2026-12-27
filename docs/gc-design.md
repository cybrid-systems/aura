# Aura GC Design — Lifetime-Tiered Heap Model (#5734)

Status: living design document for the v0.3.10 GC program (epic #5692).

This document is the umbrella every GC issue aligns with. It describes the
lifetime-tiered heap model, the three shared mechanisms (escape/sharing marks,
the unified write barrier, and safepoint-as-scheduling-point), and what each
mechanism buys on the two workload classes Aura targets.

Sub-issue tracking lives in the issue tracker; this file records the model and
the invariants, not per-issue plans.

## 1. Scope

Two workload classes have to be served by **one** collector, not two:

| Class | Shape | Where Aura can win | Where Aura must not lose |
|---|---|---|---|
| Request-scoped / short-lived | many small allocations, one request = one fiber, mostly immutable data | p99 latency, RSS, cold start on 1C2G | nothing: this is the structural advantage |
| Large shared long-lived heap | multi-million object graphs, shared state, high allocation rate, many threads | pause predictability (bounded slices) | throughput and total GC CPU vs JVM ZGC/G1: aim to match, do not claim to beat |

Non-goals, restated so they are not reintroduced by accident:

- **No moving collection.** Object identity is an index into a flat,
  non-moving SoA/slot table. Indices are held by JIT/AOT-C frames, workspace
  snapshots and `evo:trial` rollback tables; relocating them is out of scope
  (decision recorded in `gc-long-lived-heap-eval.md`, #5715).
- **No read barrier / colored pointers.** Concurrent compaction is only
  re-evaluated if non-moving + size classes prove insufficient (#5736 R2).
- **No third-party GC or memory library.** Pure C++26 standard library.

## 2. Layered Heap Model

| Layer | Contents | Reclamation | Implementation today |
|---|---|---|---|
| **L0 — stack / scalars** | allocations proven non-escaping at compile time | frame exit, no heap object | `core/escape_analysis.hh` tier `NoEscape`; IR/JIT stack slots and scalar replacement (#5735) |
| **L1 — fiber-private heap** | objects referenced by exactly one fiber; a request == a fiber, so the request arena is the L1 special case | bulk release when the fiber/request ends; while running, only that fiber's slab is scanned | `core/request_arena.hh` (bump chunks, fiber-safe stack migration, poisoning), escape tier `FiberLocal` (#5714, #5761) |
| **L2 — shared heap** | objects reachable from more than one fiber or from global state | incremental tri-color mark + SATB + sliced sweep, non-moving (#5715); scheduler-cooperative slicing and mark assist (#5739) | `Evaluator` SoA heaps + `evaluator_gc.cpp` |
| **L3 — large object zone** | vectors/strings/bytes/hash tables above the size-class ceiling | region-level release; never compacted, never scanned as small objects | `core/region_heap.hh` `Tier::L3Large`, size classes 32 B … 16 KiB, 2 MiB superblocks (#5738) |

All four layers address objects through the **same id space** (index into the
existing tables). Introducing private slabs and regions does not change what an
`EvalValue` contains; it changes who owns the slot and how it is freed.

### 2.1 Ownership tags

Every slot table carries a parallel owner array, one word per slot:
`0` = shared, otherwise the owning fiber/request frame id
(`pair_arena_owner_`, `vector_arena_owner_`, `cell_arena_owner_`,
`string_arena_owner_`, `hash_arena_owner_`). The invariant is:

> A slot is owned by at most one live frame. Ownership is cleared either when
> the frame graduates the object (promotion into L2) or when the frame is
> destroyed (bulk release).

The marker treats an owned slot as live while its owner is live, and never
sweeps it from the shared pass.

### 2.2 Object state machine

    (compile time)                (runtime)
    AllocSite ---- NoEscape ----> L0 stack slot / registers
        |
        +------- FiberLocal ----> L1 owned slot ----+
        |                                          | escape write into
        +------- Escape -------> L2 shared slot     | a shared/foreign slot
                                                   v
                                            promoted: owner tag = 0
                                            (promotion is recursive over
                                             the private subgraph)

Transitions are one-way:

- **L0 → L1/L2** only if the compiler's proof is violated (defensive: the
  interpreter's escaped-value path materialises the object on the heap).
- **L1 → L2** at a barrier: writing a privately owned value into a shared
  object, a global binding, a channel, a `fiber:spawn` argument, a return
  value escaping the request, or `mutate` publishes it. The write barrier
  calls `arena_promote_value`, which walks the reachable private subgraph once
  and clears owner tags.
- **L2 → L3** at allocation: size above the largest size class, or a growth
  event that crosses it.
- **Nothing moves between L2 and L0/L1**, and **no transition ever relocates a
  live object**.

### 2.3 Per-layer collection

- **L0** is reclaimed by the frame; the GC never sees it.
- **L1** is reclaimed by ownership: when a frame finishes, every slot whose
  owner tag is that frame is released in one pass. Long-lived fibers graduate
  their private objects at a safepoint after `kFiberPrivateGraduateObjs`
  (16 Ki) allocations (#5761), so a private slab cannot grow without bound.
- **L2** is reclaimed by the incremental cycle described in §4.
- **L3** is reclaimed when its region's live set drops to zero (or by the
  bounded sparse-region evacuation in #5738); pages return to the OS with
  `MADV_NOHUGEPAGE` + `MADV_DONTNEED`, never by moving objects.

## 3. Mechanism 1 — Escape / Sharing Marks (#5735)

The compiler assigns every allocation site one of three tiers
(`EscapeTier` in `core/escape_analysis.hh`):

| Tier | Byte | Meaning | Runtime placement |
|---|---|---|---|
| `NoEscape` | 0 | never leaves the defining function | L0: stack slot / scalar replacement |
| `FiberLocal` | 2 | leaves the defining op but not the fiber/request | L1: private arena |
| `Escape` | 1 | can reach global state, a channel, another fiber, `mutate`, `eval`, or a return | L2: shared heap |

Encoding `0/1` is kept compatible with the legacy binary `escape_map`
consumers; `2` is the new middle tier. Runtime feedback from allocation sites
(observed escapes at barriers) refines sites the static pass could not prove.

The same information serves the barrier: a write of a `FiberLocal` value into
an `Escape` slot is exactly the promotion case.

## 4. L2 — Incremental Non-Moving Collection

### 4.1 Cycle

`Idle → Marking → Sweeping → Idle`, driven by
`maybe_reclaim_tw_unreachable()` and `reclaim_tw_incremental_step()`. Every
slice runs inside a short stop-the-world epoch (safepoint acquisition measured
at 1–2 µs on the reference box) bounded by `AURA_GC_SLICE_US` (default
1500 µs, clamp 200 … 10000).

1. **Root snapshot (first Marking slice).** Capture table high-water bounds
   and free-slot bitmaps into persistent buffers (no per-cycle `mmap`), seed
   the LIFO gray stack from thread/fiber root sets, `top_env`, module tables,
   in-flight IR roots, fiber results/overlays, codec roots, intern caches and
   switch snapshots. Arm the SATB bit in the barrier word.
2. **Marking (bounded slices).** Mutators run between slices. Overwrites of a
   reference log the old value (SATB). Slots minted above the snapshot bound
   are implicitly black; reused freelist slots are marked black under the
   heap lock. `NoPointers` objects (type-precise layout, #5737) are never
   pushed on the gray stack.
3. **Final remark.** Drain the SATB buffers to fixpoint, re-scan live roots,
   disarm the SATB bit, switch to Sweeping.
4. **Sweeping (bounded slices).** Seven heap families are swept in chunks
   (pairs, strings, vectors, cells, hash tables, floats, plus closures /
   env frames / JIT mirrors / finalizers). Ownership tags, free-at-mark bits
   and freelist membership are all respected so `inc_gc_abort()` can reset in
   O(1).

### 4.2 Pacer and scheduling (#5739)

Safepoint == scheduling point: a fiber is already consistent at yield, IO
wait, and request boundary, so GC work is attached there instead of asking
for a synchronous global pause. The pacer targets a GC CPU duty cycle
(`AURA_GC_PACE`, default `cpu=5,pause=1500`) and falls back to a leaky-bucket
guard: if the target cannot be met, give up the pause goal, count the miss,
and keep the service alive. Mark assist runs on the thread that is allocating
fastest.

### 4.3 Generational extension (proposed, #5744)

Non-moving generational via sticky mark bits: a full cycle leaves live mark
bits set; a minor cycle traces only objects allocated since (plus old→new
writes recorded by the remembered set). Only prototyped/measured; enabled only
if the data justifies it, behind `AURA_GC_STICKY`. If rejected, the remembered
set work (#5741) is dropped too.

## 5. Mechanism 2 — Unified Write Barrier (#5736)

One process-wide atomic **flag word**, one load on the hot path, slow-path
dispatch:

    bit 0  kAuraGcBarrierSatb   old-value logging during Marking
    bit 1  kAuraGcBarrierArena  at least one live L1 frame: promote on escape writes
    bit 2  kAuraGcBarrierCard   reserved for the remembered set (#5741/#5744)
    bit 3  kAuraGcBarrierVerify AURA_GC_VERIFY=1 missed-promotion checker

Hot path:

    word = g_aura_gc_barrier_flags.load(acquire);  // aura_gc_barrier_load()
    if (word == 0) return;                         // not taken, no TLS, no branch tree
    slow_path(word, old_value, new_value, site);

Slow path dispatches on the bits; a site never performs two independent
checks for the same purpose. `DIRTY_CARD` and the remembered-set fast path are
compiled in but only set once the generational prototype is accepted.

### 5.1 Barrier-free cases

These are the structural advantage over read-barrier collectors; the compiler
and the runtime must keep them free:

- **Immutable objects** (immutable pairs, strings, frozen vectors/hashes):
  never written after construction, so no barrier.
- **Construction-time writes**: the object is freshly allocated and has not
  been published, so a store into it cannot create a cross-layer edge.
- **Non-reference values**: fixnums, booleans, symbols, keywords, void,
  primitives cannot point at a heap slot.
- **Private-to-private writes**: both object and value belong to the same L1
  frame; only a fiber-local check is needed (usually elided).

### 5.2 Barrier matrix

| Execution mode | Write path | Barrier today |
|---|---|---|
| Interpreter | `set-car!`/`set-cdr!`, `vector-set!`, `hash-set!`/`hash-remove!`, `store_cell_value`, env `set!`/rebind, `mutate`, `channel:send`, `fiber:spawn` | `Evaluator::gc_satb_write` + `arena_promote_value`, behind the flag word |
| IR executor | same primitives, `global-set`, `return` promotion | same helpers through the `Evaluator` |
| JIT | `aura_cell_set_checked`, `aura_hash_set_checked`, `aura_hash_remove`, JIT pair slots, `aura_jit_ev_req_arena_promote_*` | inline `aura_gc_satb_write_barrier` (flag-word test) + promote hooks |
| AOT-C | emitted `aura_c_*` helpers writing the AOT runtime's object tables | **optional host barrier (#6140)**: standalone images leave the hook null (STW mark-compact at safepoints); embedded/cross-mode hosts install `aura_rt_set_write_barrier` so cell/vector/closure writes feed the incremental SATB/card barrier |
| `aura_ext` | primitive callbacks that store through the public API | must go through the runtime helpers, and must declare `writes_ref` when they store references |

The write-primitive registry is enforced by a coverage check: a primitive that
stores a reference must call a barrier variant, and the check fails the build
when a new write path is added without one.

## 6. Mechanism 3 — Safepoint = Scheduling Point (#5739)

- Fibers reach a safepoint at yield, IO wait, request boundary, and every N
  allocations; the check is one atomic load plus a predicted-not-taken branch.
- A slice is a short STW epoch that runs *bounded work*, not a full phase:
  root chunks, mark batches of 1024 gray entries, sweep chunks of 8192 slots.
  An empty pair freelist skips the pacer snooze but still takes one bounded
  slice: no safepoint runs an open cycle to completion (#5917).
- Root scan has a watermark per fiber: a fiber that has not run since the last
  slice does not need rescanning; parked fibers are roots by construction.
- Final remark and root snapshot also draw from the slice budget.
- Work packets (mark, assist, region return, arena release) share one
  scheduler interface, so there is exactly one place where incremental work is
  handed out.

## 7. Memory Accounting and Budget (#5742)

The budget is over **all runtime memory**, not just object bytes: L2/L3
regions, SoA metadata, fragmentation, and committed-but-not-returned pages.
The limit comes from the cgroup (v2 `memory.max`, v1 `memory.limit_in_bytes`)
or physical memory, overridable with `AURA_HEAP_MAX` / `--heap-max`; the
default is a fraction of the limit. Approaching the budget raises the pacer's
collection intensity; exceeding it latches once and the eval loop returns a catchable OutOfMemory
diagnostic (bind it with try/catch) carrying RSS and budget in MiB, instead of an OOM kill. It also prints AURA_HEAP_BUDGET: exceeded to stderr. Idle paths reclaim first, then return pages, so RSS follows load.

### Measured on 1C2G (#5742)

`tests/bench/gc_1c2g.py` builds the runtime bundle into a container and runs
it with `--memory=2g --cpus=1`; the workloads live in
`tests/fixtures/gc_1c2g/`. Measured on linux-aarch64, 2026-12-06
(`345bf9822` plus the idle-reclaim change):

| Measurement | Result |
|---|---|
| cgroup limit / budget | 2048 MiB / 1228.8 MiB (60%) |
| cold start, process spawn -> READY | 15.9 ms median |
| cold start, process spawn -> first request | 15.9 ms median |
| container start -> READY (podman/runc, informational) | 191 ms |
| idle RSS after READY | 40.6 MiB (42.5 MB) |
| S2 (100k live, 200 requests) peak RSS | 24.8 MiB, exit 0 |
| pressure spike peak RSS | 728.9 MiB (cgroup peak 750.9 MiB; budget 1228.8 MiB) |
| RSS 60 s after the load stops | 43.2 MiB (99.8% of the spike returned) |
| over-budget allocation | caught by `try`/`catch`, exit 0, `gc-heap-budget-exceeded-total=1` |

The idle path is explicit above half the budget: the visit-back-edge sampler
arms a full reclaim at most every 5 s. A cycle that returns at least 10% of
RSS publishes the post-reclaim watermark, so a genuinely large live set is
not collected every 5 s; a no-return cycle backs the next check off to 10 s,
and a cycle that ran while the load was still live does not suppress the
post-load one. `query:gc-pause-stats` exposes
`gc-budget-idle-triggers`, `gc-budget-idle-reclaims` and
`gc-budget-idle-standdowns`. The JVM 60% steady-state comparison remains a
#5743 report-only item; this fixture measures the Aura side only.

    python3 tests/bench/gc_1c2g.py --build --write-baseline
    python3 tests/bench/gc_1c2g.py --check

## 8. Measurement and Gates

Pause p99 is **a decomposition metric, not the headline**. Conclusions use:

- **Metered latency** at a fixed open-loop arrival rate (100 ms smoothing) for
  request-level workloads; closed-loop drivers hide queueing caused by pauses.
- **LBO** (lower-bound cost): total CPU/wall time relative to an
  "allocate only, never collect" run, which exposes barrier and cache costs.
- **RSS** (peak and steady), **cold start**, **GC CPU share**.
- Pause p50/p99/max, per phase (safepoint / mark / sweep), from the JSONL
  trace (`AURA_GC_TRACE`), HDR histograms and `/metrics`.
- Cross-language comparison against a fixed JDK LTS with generational ZGC and
  G1, workload-for-workload, same box and container limits (#5743); Aura-side
  numbers feed the nightly gate (#5721), JVM numbers are report-only.

Reference targets (corrected by the #5713 baseline, not promises):

| Workload | Target |
|---|---|
| S1, 2 M live objects | STW p99 < 5 ms (regression ceiling: 1.53 ms achieved by #5715), throughput drop < 10% |
| S2 request-level | p99 latency and peak RSS not worse than same-box JVM ZGC; metered latency reported |
| #5732 reproduction | reclaim < 10% of CPU, pause p50 flat over time |
| Barrier overhead | idle < 1%, Marking < 3%; immutable-heavy S2 < 3% throughput; write-heavy microbench < 15% |
| Cold start (empty service) | first request < 100 ms; idle RSS recorded in the baseline |

## 9. Expected Gains by Mechanism

| Mechanism | Short-lived / request workloads | Large shared heaps |
|---|---|---|
| Escape marks | most objects never enter L2; request end frees them | fewer promotions, less old-layer pressure, less mark work |
| Fiber-private heap (L1) | no global pause for request data | global mark only sees L2; live set excludes per-fiber temporaries |
| Unified barrier | immutable data pays nothing; hot path is one load | one barrier serves SATB, promotion, and (future) card marking |
| Safepoint-as-scheduling-point | collection happens in idle time | large-heap marking spread over yields; pauses predictable |
| Type-precise layout | pointer-free objects are never scanned | less mark scanning, better cache behaviour |
| Size classes + regions | bump allocation inside a request | fragmentation control and page return without moving objects |

## 10. Rollout Switches

Every layer is independently switchable so a regression can be bisected to one
mechanism:

| Switch | Default | Effect |
|---|---|---|
| `AURA_GC_INCREMENTAL` | `1` | `0` restores monolithic STW (A/B only) |
| `AURA_GC_SLICE_US` | `1500` | per-slice mutator pause budget |
| `AURA_GC_PACE` | `cpu=5,pause=1500` | pacer duty cycle / pause goal |
| `AURA_GC_REGION_KB` | `256` | region size (64 … 1024, power of two) |
| `AURA_GC_PAGE_RETURN` | `1` | `MADV_NOHUGEPAGE` + `MADV_DONTNEED` page return |
| `AURA_GC_HEAP_RESERVE_MB` | `2` | warm free-region reserve before scavenging |
| `AURA_GC_RECLAIM_OFF` | unset | disable arena reclamation (diagnostic) |
| `AURA_GC_TRACE` | unset | JSONL pause trace to stderr or a path |
| `AURA_GC_VERIFY` | `0` | missed-promotion / write-path verification |
| `AURA_GC_STICKY` | `0` | non-moving generational prototype (#5744) |

## 11. Risks and Open Items

- **Scope creep into a rewrite.** Mitigation: the layer order above, one
  switch per mechanism, every step revertible.
- **Id space partitioning.** L1 slabs and L3 regions must fit the existing
  `2^26` id ceiling (#5518); the partition scheme is defined before L1 slabs
  become independent id ranges.
- **A missed write path is a dangling reference.** Mitigation: registry +
  pressure mode (collect after every allocation with random promotion) +
  `AURA_GC_VERIFY`.
- **Concurrency.** Parallel/concurrent marking (#5740) moves work off mutator
  threads; every step is gated by TSan plus the pressure corpus, and degrades
  to the short-STW incremental cycle, never silently.
- **Budget calibration.** Too tight a budget over-collects; too loose lets
  #5733-style growth through. Calibrated on the #5743 workloads.

Open GC work is tracked in the issue tracker: #5736 (unified barrier),
#5740 (TLAB / parallel + concurrent marking), #5741 (card remembered set +
structural sharing + RC evaluation), #5742 (budget / cold start), #5743
(vs-JVM bench), #5744 (sticky-mark-bit prototype), #5721 (perf gates), under
the #5692 epic.


## 12. Extreme-performance synthesis (2025–2026) — epic #6288

Building on the non-moving incremental + sticky layers above, Aura absorbs selected ideas from recent GC work without rewriting the collector:

| Source | Absorbed as | Switch / artifact |
|---|---|---|
| PEP 848 young/old alternation | Sticky **duty-cycle** (#6289) instead of hard streak=8 | `AURA_GC_DUTY_CYCLE` (default on) |
| Go Green Tea page queues | `Kernel::MarkBlock` + block encode/fold (#6290) | `gc_work_packet.hh` |
| OOPSLA'25 Work Packets | `RootChunk` / `SweepChunk` tags (#6293) | same header |
| ISMM'26 feedback-control keynote | SLO pacer **locality axis** (#6291): card dirty / promote ratio | `gc_slo_pacer.hh` |
| PLDI'25 Iso | Zero-promote arena isolation metric + predicate (#6292) | `request_arena.hh` |
| Bosque bounded pause goal | Contracts + constant buffer caps (#6294) | design + overflow paths |
| PLDI'26 partial tracing | Evaluation only (#6295) | `docs/gc-partial-tracing-eval.md` |

Non-goals remain: copying young generation, object moving (id stability), and true mutator-concurrent marking (`AURA_GC_CONCURRENT` stays parallel-mark naming).

## 13. 有界性与常数开销 (#6294)

- Slice budget: `AURA_GC_SLICE_US` is clamped to [200, 10000] us
  (`aura::gc_bounded::clamp_slice_us`). A slice whose collector CPU time
  exceeds budget * 3/2 is counted in `aura::gc_bounded::slice_grace_anomalies()`;
  the mutator is never aborted on the hot path.
- SATB buffer: `AURA_GC_SATB_MAX` (default 262144 entries). Overflow degrades
  to a short STW remark that re-scans all roots and is counted in
  `gc_satb_overflow_fallbacks_total`.
- Card remembered set: `StickyCardTable::kMaxBlocks = 256` blocks. Overflow
  marks the table overflowed, which forces the next sticky decision to a
  major cycle (conservative full scan).
- No virtual dispatch is added on allocation or barrier hot paths.
