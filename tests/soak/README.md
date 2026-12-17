# Mixed long-run soak (#5722)

`mixed_soak.py` starts one Aura process running `mixed_soak.aura` and
checks the issue's acceptance rule:

- RSS slope after warmup < **1 MiB/hour** (OLS over `/proc/<pid>/status`
  `VmRSS`, first 30 minutes or 25% of a shorter run discarded);
- no live heap field from `engine:alloc-stats` only grows after warmup.
  Cells and env frames gate on their live counts (`runtime_cells.live_objects`,
  `env_frames_live`), not their append-only slot high-water.
- slot-pool high-water fields (`env_frames_high_water`,
  `runtime_cells.high_water_objects`, `runtime_cells.used`) are reported as
  context; a bounded GC-window step is not a leak, and they only gate when
  growth keeps ratcheting through the final tail of the post-warmup window.
  The `alloc_account.hh` byte counters (`fiber_nursery`, `ir_soa_slab`,
  `pcv_heap`, `flat_ast_columns`, `runtime_heap`, tag/arity capacity) are
  monotonic by design and are reported separately, never gated.
- request quality: `request_errors` (server recv/send failures and injected
  drops), `client_errors`, `reconnects`, and cumulative latency
  `latency_p50_ms` / `latency_p99_ms` / `latency_max_ms` from a fixed
  16-bucket millisecond histogram (`monotonic-ms`; percentiles are bucket
  upper bounds). Any non-zero request/client error fails a gated run;
  latency is recorded and reported as a trend (threshold TBD after baseline).

The workload mixes, in one process:

- a TCP serve loop and a paced client (`std/socket`),
- `mutate :rebind` + `eval-current` every minute,
- an isolated `evo:trial` (child workspace, rebind, eval, delete) every
  5 minutes, alternating feasible and infeasible candidates,
- `hot-strategy:swap!` followed by `hot-strategy:heal!` every 10 minutes,
- a libc FFI call checked at each sample,
- temporary JSON/string/pair churn on every tick,
- per-request PING→OK latency and error/reconnect accounting on the paced
  client and serve fibers.

 Intervals are configurable for a smoke run. Fault-injection hooks for the
 request-quality tests live in `mixed_soak.aura` as env knobs (both default
 0 = disabled): `SOAK_FAULT_DELAY_MS=N` sleeps N ms before each server `OK`
 reply, and `SOAK_FAULT_DROP_EVERY=N` drops every Nth server reply/connection.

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

## Scheduled runs

The Mixed runtime soak workflow runs the 2-hour workload daily and the
72-hour workload weekly. The weekly job requires a self-hosted Linux
runner labeled `soak-72h` with Docker. Both jobs upload the workload log,
samples and report even on failure. The report records the binary version.
A short run still fails on a workload error or missing final sample.

The previous long run stopped after about seven hours. Commit
`20493d423` guards CellHeap capacity and deferred reclaim debt. The
72-hour acceptance criterion requires a completed report from a build
containing that fix.
