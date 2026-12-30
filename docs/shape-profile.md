# #5745: shape profile of the #5491 workload

This note records the measurements used to rank the #5491 A-route
specializations (#5745). The workload is aura-runner's own physics kernel:
the same seed it uses for its server tick, run through
`set-code` + `eval-current`, plus the per-function regions its
`perf/mine-tick.aura` harness already defines.

Source: aura `337518bf1` (binary reports `aura dev (1decf7c1d)`; the
commit stamp in the local CMake cache predates the last merge). Host:
OrbStack Linux aarch64, default scheduler, no CPU pinning. Numbers are
wall-clock region timers at millisecond resolution from
`perf:collect`'s region-timer path. Each `mine-tick` run is already
the harness's own three repeats; two independent runs are shown.

## Reproduce

```sh
cd ~/code/grok-dev/aura-runner
export AURA_PATH=$PWD:$HOME/code/aura-perf:$HOME/code/aura/lib
export AURA_SANDBOX=off

# Region timers: physics step and the functions it calls.
~/code/aura/build/aura --preset dev perf/mine-tick.aura

# Same kernel as a wall-time process, 4 courses, tier on vs off.
for t in 1 0; do
  AURA_TIER_JIT=$t PHYS_COURSES=4 +    ~/code/aura/build/aura --preset dev perf/run-physics.aura
done

# Why a hot define is refused by the tier (shape/opcode reasons).
AURA_TIER_JIT_TRACE=1 AURA_TIER_JIT_SYNC=1 PHYS_COURSES=1 +  ~/code/aura/build/aura --preset dev perf/run-physics.aura 2>&1 |
  grep ineligible
```

## Region timings

`self-ms` is the region's measured wall time (the harness's own label;
the region includes its callees). Two independent runs:

| region | run A (ms) | run B (ms) | calls | printed share |
|---|---:|---:|---:|---:|
| `bench-kernel` | 1491 | 1470 | 1 | 30-31% |
| `step` | 2055 | 1899 | 1200 | 41-42% |
| `collide` (child of step) | 874 | 827 | 1200 | 17-18% |
| `step-poppers` | 64 | 60 | 1200 | 1% |
| `nudge-flyers` | 65 | 62 | 1200 | 1% |
| `over-gap?` | 134 | 136 | 1200 | 2% |
| `pset` | 74 | 69 | 15600 | 1% |
| `pxs` | 107 | 101 | 36000 | 2% |

The child regions sum to 1318 ms (run A) and 1255 ms (run B) of
`step`. The remainder is `step`'s own float arithmetic, hash reads and
call glue:

| shape bucket | run A | run B |
|---|---:|---:|
| list / pair / vector traversal and rebuild (children) | 1318 ms (64.1%) | 1255 ms (66.1%) |
| float arithmetic + host glue (step remainder) | 737 ms (35.9%) | 644 ms (33.9%) |

`collide` is a list scan with a named-let self cell; `pset` is
`list->vector` + `vector-set!` + `vector->list`; `pxs` is
`list-ref`; `over-gap?` / `nudge-flyers` walk the piece list with
float comparisons. `bench-kernel` is the outer course/list/string
driver and is not part of `step`.

## Tier eligibility trace

With `PHYS_COURSES=1` and the trace on, the refused hot functions fall
into these groups (counts are refusals, not time; one function can appear
in more than one module):

| refusal | count | shape |
|---|---:|---|
| more than one body (nested lambdas) | 12 | multi-function / nested lambda |
| `NewCell` opcode 25 | 10 | cell |
| `CellGet` outside named-let self env | 1 | cell |
| self env cell not found | 1 | cell |
| `Car` opcode 35 | 2+1 | list / pair |
| `Cdr` opcode 36 | 6+1 | list / pair |
| `ConstF64` opcode 2 | 2 | float |
| `PrimCall` opcode 30 | 9+1+1 | generic primitive (not shape-specific) |
| named-let shape | 11 | cell/env + named-let lowering |

## Native tier today

`run-physics.aura` with `PHYS_COURSES=4`, min of three fresh processes:

| tier | wall time |
|---|---:|
| `AURA_TIER_JIT=1` | 3.01 s |
| `AURA_TIER_JIT=0` | 2.87 s |

The current per-binding tier is about 5% slower on this kernel; it is not
removing a shape that matters here. That is consistent with the #5491
comment: the ABI must widen before the tier can cover this workload.

## Recommendation

1. **#5746 first**, as planned: the current int64-only `ScalarFn` cannot
   carry float or heap pointers, so any further wiring is neutral or
   slower.
2. **#5747 (float) is the first implementable specialization** once the
   ABI exists: it is self-contained (no heap/GC work), and float is
   about one third of `step`'s time. It is the safe first payoff.
3. **#5749 should prioritize list/pair**, which is the larger measured
   bucket (about two thirds of `step`), and treat cell as the required
   lifecycle/GC integration rather than a standalone first target. Cell
   refusals are common in small helpers, but the timed workload has no
   cell-only hotspot; the named-let self cell sits inside `collide`.
4. **Multi-function is already a main structural gap**, not a tail case:
   12 nested-lambda refusals and the 31% outer driver. A's single-function
   tier cannot remove it; keep it in #5750 (B route) instead of growing
   per-binding deopt.

## Caveats

- Region timers are inclusive, not a sampled call graph; the split of
  `step` into children + remainder is exact only because the harness
  defines those children explicitly.
- `PrimCall` refusals mix float/list/string prims; they are reported
  separately, not assigned to a shape.
- The wall-time comparison is a same-host, same-process-shape probe, not
  the eight-hour live-tick soak; use it to rank specializations, then
  rerun the live tick after #5746/#5747 land.
