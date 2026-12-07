# Sticky Mark Bits: Evaluation Before Prototype (Issue #5744)

#5715 selected a non-moving incremental tri-color collector and rejected a
copying nursery. The remaining cost is that every cycle marks the whole live
set. #5744 asks whether a non-moving generational collector (sticky mark bits,
Immix-style) would pay off, and says plainly: **measure first, implement only
if the data justifies it**.

This note records that measurement. It is not a design for the minor
collector; it is the decision input.

## What a minor GC would skip

With sticky bits, a full cycle leaves its mark bits set, so the next cycle can
treat those objects as old and trace only:

- objects allocated since the previous full cycle, and
- old containers that were written since (the remembered set / dirty set).

So the value of the scheme is bounded by **the share of live marks at a cycle
that are old**. If almost every live object is old, a minor cycle skips almost
all marking; if the heap is mostly fresh objects, there is nothing to skip.

## Method

`AURA_GC_STICKY=1` enables two counters on the pair family (the dominant
family in both S1 and the #5732 reproduction):

- at each cycle's root snapshot, record the previous pair high-water mark and
  zero the split;
- during the pair sweep, classify each live pair as **new** if its slot id is
  above that high-water mark **or** it was reused from the freelist during this
  cycle (reuse is tracked by `inc_gc_note_pair_reuse`), otherwise **old**;
- publish `gc-sticky-new-live-pairs`, `gc-sticky-old-live-pairs` and
  `gc-sticky-old-fraction-pct` in `query:gc-pause-stats`.

`tests/bench/sticky_eval.aura` builds a retained list, then allocates short-lived
cons pairs in rounds and prints the counters from the last completed cycle. The
churn uses a recursive builder because a repeated `while`-loop churn over a
retained list hits an unrelated evaluator stall (observed while writing this
note; not part of #5744).

## Results (linux-aarch64, this box, one run each)

| Live pairs | Churn pairs | Cycles | New live pairs | Old live pairs | Old fraction |
|---:|---:|---:|---:|---:|---:|
| 200,000 | 80,000 | 85 | 4 | 201,033 | **99%** |
| 2,000,000 | 100,000 | 103 | 154,130 | 1,771,697 | **91%** |
| 20,000 | 400,000 | 240 | 14 | 23,241 | **99%** |

Without the reuse correction the 200k row read 91% old; freelist reuse is what
moved it to 99%, so the reuse-aware classification matters.

## Reading the numbers

- On S1-shaped workloads (large retained live set, short-lived churn), roughly
  **9 of every 10 live pair marks are old**. A sticky minor cycle would trace
  the new objects and skip the rest, so the pair-mark work per cycle could drop
  by an order of magnitude.
- The churn-heavy row is not a contradiction: the short-lived pairs die before
  the sampled cycle, so what remains live is the retained set. That is exactly
  the case sticky bits target.
- The 2M row's new fraction (8%) comes from the build phase itself: the
  previous cycle ran while the live list was still being built, so the rest of
  the build is classified new in that cycle. Later cycles converge to the
  churn-only shape.

## What this does not measure

- Only the pair family; strings, vectors, cells and hash tables are not split.
- No remembered set exists yet, so the cost of recording and scanning old→new
  writes is not included. #5732's state-hash mutation (a mutable global
  replaced every tick, with interior mutation) is the worst case for this, and
  is not in this workload.
- Dirty-card scan cost, mark-bit rotation cost, and the interaction with the
  pacer (#5739 needs to distinguish minor and full cycles) are all unmeasured.

## Decision

Proceed to the prototype, with the remembered-set cost measured before the
prototype is accepted. The mark-side saving is large enough (91-99% of live
pair marks classified old on both S1 and #5732-shaped churn) that a minor
cycle is worth building; the open question is whether the dirty set stays
small on write-heavy shared state, which #5741's card table will answer.

If #5741's card experiment shows the old→new write rate makes the dirty scan
comparable to a full mark, the fallback is the current full incremental cycle;
no sticky state is needed.

## Prototype & Empirical Results (Issue #5744)

Following the decision above, the non-moving sticky-mark-bit generational
prototype is implemented behind `AURA_GC_STICKY=1` (zero cost when off):

- **Sticky mark bits (`0/1/2`)**: Full cycles leave surviving objects marked `1`
  (old) in the existing `#5715` bitmaps. Minor cycles keep old marks intact,
  mark newly reached young objects with `2`, skip tracing whenever `seen != 0`,
  and promote `2 -> 1` during Minor Sweep without dirtying old cache lines.
- **Unified write barrier (`#5736`)**: Old→new mutations reuse the existing
  single `aura_gc_barrier_load()` load via `kAuraGcBarrierCard = 4u` in
  `g_aura_gc_barrier_flags`. Immediate non-pointer stores skip card dirtying in
  one bitwise check; immutable values and construction-time writes remain
  barrier-free.
- **Lock-free 2-level summary card table (`src/compiler/gc_card_table.hh`)**:
  `StickyCardTable<6>` (64 objects/card for pairs, vectors, cells) and
  `StickyCardTable<4>` (16 tables/card for hashes) use check-before-`fetch_or`
  so repeated writes to the same old container perform zero atomic RMWs.
  Collector scanning skips clean 4096-object chunks in O(1) via summary bitmasks.
- **O(young) Minor Sweep & Pacer split**: `StickyCardTable<12>` tracks
  4096-pair blocks with allocations since the last cycle, letting Minor Sweep
  skip pure-old blocks entirely; untouched families (strings, vectors, cells,
  hashes, floats) skip sweep in O(1). Periodic Full GC runs every 8 minor
  cycles (or earlier on high closure churn or >25% dirty-card saturation) to
  reclaim dead old objects. The `#5739` pacer tracks minor EWMA separately
  (`gc-sticky-minor-ewma-us`).

### Benchmarks (linux-x86_64, 8-core `RelWithDebInfo`)

#### 1. Official S1 (2,000,000 live cons, `tests/bench/pause_bench.py --workloads s1`)

| Metric | `AURA_GC_STICKY=0` (Full inc) | `AURA_GC_STICKY=1` (Sticky Minor) | Change |
|---|---:|---:|---:|
| `pause_total_us` | 511,257 µs | **172,201 µs** | **-66.3% (3.0× lower)** |
| `pause_fraction` / `pause_ratio` | 2.87% / 3.15% | **0.97% / 1.05%** | **3.0× lower (<1%)** |
| `pause_p50_us` | 900 µs | **324 µs** | **-64.0% (2.78× lower)** |
| `pause_p99_us` / `pause_max_us` | 2,135 / 2,325 µs | **2,006 / 2,155 µs** | -6.0% / -7.3% |
| `batch_max_ms` | 71.0 ms | **37.0 ms** | **-47.9%** |
| `pause_count` | 470 | **312** | **-33.6%** |
| `peak_rss_bytes` | 62.56 MB | 62.64 MB | +0.13% (+80 KB) |

#### 2. `sticky_eval.aura` & `#5732` Write-Heavy Shared-State Worst Case

| Workload | Mode | Minor / Full cycles | Avg marked / cycle (Minor vs Full) | EWMA cycle µs (Minor vs Full) | Cards scanned / scan µs |
|---|---|---:|---:|---:|---:|
| `sticky_eval` 200k live, 200×5k churn | `STICKY=1` | 144 / 18 | **5,109** vs 142,501 (**28×**) | **346 µs** vs 4,823 µs (**14×**) | 57 cards / **58 µs** total |
| `sticky_eval` 1M live, 100×5k churn | `STICKY=1` | 87 / 11 | **11,669** vs 223,818 (**19×**) | **1,168 µs** vs 15,909 µs (**13.6×**) | 79 cards / **91 µs** total |
| `#5732` write-heavy (200k old + 60-key hash + 40 vec + 40 pair mutated/tick, 200 ticks) | `STICKY=1` | 104 / 14 | **3,700** vs 120,979 (**32.7×**) | **916 µs** vs 4,604 µs (**5.0×**) | 351 cards (**3.4/cycle**) / **281 µs** (**2.7 µs/cycle**) |

#### 3. Unified Write-Barrier Overhead (`tests/bench/barrier_write.py`)

- `idle = 8831.50 ns`, `flag-set = 8815.50 ns`, `dispatch = -16.00 ns (-0.2% of a write)` — **`GATE OK`**.

### Prototype Verdict

**Accepted.** Even under `#5732`'s write-heavy shared-state worst case, dirty
card scanning takes `2.7 µs/minor cycle` (`0.06%` of a full mark), cutting
per-cycle GC time `5.0×` and mark work `32.7×`. On official S1 (2M live cons),
sticky minor GC cuts total GC pause time `3.0×` (`511 ms → 172 ms`, pause
fraction `< 1%`) with `+0.13%` RSS overhead and zero measurable write-barrier
regression. Keep behind `AURA_GC_STICKY=1` while soaking before considering
default-on.
