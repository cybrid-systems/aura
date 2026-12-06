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
