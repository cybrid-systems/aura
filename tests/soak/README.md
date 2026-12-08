# Mixed long-run soak (#5722)

`mixed_soak.py` starts one Aura process running `mixed_soak.aura` and
checks the issue's acceptance rule:

- RSS slope after warmup < **1 MiB/hour** (OLS over `/proc/<pid>/status`
  `VmRSS`, first 30 minutes or 25% of a shorter run discarded);
- no live heap field from `engine:alloc-stats` only grows after warmup.
  The `alloc_account.hh` byte counters (`fiber_nursery`, `ir_soa_slab`,
  `pcv_heap`, `flat_ast_columns`, `runtime_heap`, tag/arity capacity) are
  monotonic by design and are reported separately, never gated.

The workload mixes, in one process:

- a TCP serve loop and a paced client (`std/socket`),
- `mutate :rebind` + `eval-current` every minute,
- an isolated `evo:trial` (child workspace, rebind, eval, delete) every
  5 minutes,
- `hot-strategy:swap!` followed by `hot-strategy:heal!` every 10 minutes,
- temporary JSON/string/pair churn on every tick.

Intervals are configurable for a smoke run.

## Run

```sh
# weekly acceptance form
python3 tests/soak/mixed_soak.py --hours 72

# nightly form
python3 tests/soak/mixed_soak.py --hours 2 --output /tmp/soak-nightly

# local smoke (record-only; not a gate)
python3 tests/soak/mixed_soak.py --hours 0.01 --sample-seconds 1 \
    --rebind-seconds 1 --trial-seconds 2 --heal-seconds 4
```

The default output is `tests/soak/out/mixed/`: `report.json`,
`report.md`, `samples.jsonl`, `latest.json` (the workload's current
sample) and `workload.log`.

A run shorter than 2 hours is **record-only**: it verifies the workload,
sampler and report, but does not claim a pass. Only the 2-hour nightly and
72-hour weekly forms produce a gated verdict.

## Current result

The first 72-hour attempt (2026-12-07) failed on a binary built at
`8004cc70` (2026-11-27), ten days before the run: the EnvFrame arena
reached `kMaxSlots`. A 20,000-tick replay on the current build keeps
`env_frames_size_total` at ~1.6k while reclaiming ~613k frames, so that
failure was stale-binary evidence, not a regression. The 72-hour form
still has to be run on the current build for the issue's report.
