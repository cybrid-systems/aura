# #5749 first slice: native list/pair loops and frame roots

Status: the per-binding tier now accepts list/pair bodies (`MakePair`,
`Car`, `Cdr`, `ConstVoid`, and `PrimCall` only for `pair?`/`null?`),
passes pair and empty-list arguments/results, and runs them natively.
The existing JIT root mode (#5518 phase 2) supplies the frame root
information: every tagged local slot is mirrored into one contiguous
shadow array registered for the native frame. The collector's
`aura_pair_roots_scan_all` walks those arrays; the allocation seam
`aura_maybe_collect_pairs` can run a collection while the frame is live.

This is the list/pair slice of #5749, not the whole issue: general
mutable-cell writes and the remaining write-barrier/pacer work are still
open (see the end).

## Why a shadow array, not a return-address stack map

The JIT already keeps each function's tagged locals in one flat buffer
and already mirrors every tagged store. A per-frame shadow array costs
one extra store per slot write and is independent of the generated code
shape, so the same interface works for the per-binding tier and the
whole-module backend. A return-address stack map would have to describe
every generated safepoint and would be a second format for B to learn.
The stable interface is `aura_pair_roots_push/pop/scan_all`; the tier
only relies on the JIT emitting them.

## Safe points

- A self-tail-call jumps to the loop header (#5174), so the frame count
  and root array stay at one for the whole loop.
- Loop back-edges poll `aura_jit_poll_hold_budget_safepoint`.
- Heap allocation seams call `aura_maybe_collect_pairs` every 2^18 pair
  allocations. The birth pair is claimed after the seam, so it cannot be
  swept by the collection it triggers.
- No mid-function deopt is introduced; the entry guard still falls back
  to the interpreter before the body starts.

## Probe and measurement

```lisp
(set-code "(define (build-list n) (let loop ((i 0) (acc '()))
             (if (>= i n) acc (loop (+ i 1) (cons i acc)))))
           (define (sum-list xs acc)
             (if (null? xs) acc (sum-list (cdr xs) (+ acc (car xs)))))")
(eval-current)
(display (sum-list (build-list 1000000) 0))
```

Fresh process, `AURA_TIER_JIT_SYNC=1`, min of two runs, OrbStack Linux
aarch64:

| probe | tier off | tier on | speedup |
|---|---:|---:|---:|
| 1,000,000 pair build + traverse | 1.481 s | 0.235 s | 6.3x |

For the GC proof, 300,000 pairs crosses the allocation seam. With
`AURA_PAIR_GC_TRACE=1` the native run prints:

```
[5518] collect seam frames=1 roots=1
[5518] collect seam frames=1 roots=1
```

and the interpreted caller still traverses the chain to 44,999,850,000.
Tier-off prints the same sum and no native seam. A missing root would
collect the chain or make the traversal diverge.

## Tests

- `tests/python/test_regression.py::test_tier_jit_list_self_call_5749`
  asserts both functions queue/compile, the output matches tier-off, and
  the native GC seam reports `frames=1 roots=1`.
- `tests/suite/pair_scope_recycle.aura` adds the 300k build-and-traverse
  case under #5749 (runs with the tier on and off).
- The named-let self-cell read (the #5491 cell shape) is already covered
  by `issue_5116_named_let_reentrant.aura`.

## Remaining for #5749

- `NewCell`/`CellSet` for a general mutable cell. A local cell is safe
  to allocate and mutate (the cell dies with the frame), but a cell
  captured by an outer frame is observable across the tier's
  whole-function fallback; accepting that write needs either a no-fallback
  proof for the body or a different failure contract. The named-let self
  cell remains read-only and uses the existing private-cell rewrite.
- More list/pair primitives (`list-ref`, `length`, `reverse`, pair
  mutation) once each has a purity/rooting story. Today `PrimCall` is
  limited to the two pure predicates.
- `#5736` unified write barrier and `#5739` pacer/root-scan work remain
  the owning interfaces for cell writes and safepoint density; this slice
  uses the existing SATB hook and pair-root scanner rather than adding a
  second mechanism.
