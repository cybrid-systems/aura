# Aura vs JVM GC benchmark (Issue #5743)

One business workload, two implementations, same box and container limits.
The point is to compare request latency, LBO, RSS and cold start — **pause
p99 is only a decomposition metric**, as the issue states.

## Run

    tests/bench/vs-jvm/run.sh            # full sizes, whole box
    tests/bench/vs-jvm/run.sh --quick    # 10x smaller, for a smoke run
    tests/bench/vs-jvm/run.sh --no-jvm   # Aura side only
    tests/bench/vs-jvm/run.sh --repeats 3  # runs per row (default 5)
    tests/bench/vs-jvm/run.sh --cgroup   # 2 GiB / 1 CPU systemd user scope
    tests/bench/vs-jvm/run.sh --container  # docker/podman --memory=2g --cpus=1

The Aura side always runs. When `java` / `javac` are missing the JVM side is
skipped with a notice (per the issue); the Aura numbers still land in
`REPORT.md` and `results/latest.json`.

Each report row is the **median of 5 runs**; the per-row min/max spread is
written to `results/latest.json` and the max spread is printed above the
table, so a noisy row cannot hide behind a median.

The main table's columns are unchanged from earlier reports. A second
**Phase attribution** table below it splits the wall/GC metrics for Aura rows:

- **W2 `build_ms`**: time to construct the 2M-cell retained live set, before
  the timed trickle. W2 `wall_ms` (main table `Wall`) is the trickle loop only.
- **W2 `wall_ms`** (attribution `trickle`): the timed trickle loop only, from
  `t0` after the heap build to the end of the loop.
- **W4 `wall1_ms`**: single-worker allocation churn (`churn(per)`).
- **W4 `wallN_ms`**: N-fiber concurrent churn, spawn through channel collect.
- **Process wall**: child spawn to exit (driver-measured), including startup,
  W2 heap build, W4 wall1 and wallN sections.
- **CPU**: child user+system CPU delta for the whole process.
- **Minor/Full cycles**: `gc-cycles-minor` / `gc-cycles-full` across the
  process; for W2 the attribution shows `total (build / trickle)` using the
  heap-build-end snapshot (`build-gc-*`).
- **STW slices**: `gc-pause-count` counts STW slices (not GC cycles); W2
  again splits build/trickle. `STW total` is `gc-pause-total-us` in ms.
- **JIT compiles**: Aura `query:jit-stats-hash` `compiles` (0 when the JIT
  did not compile in that process).

Requires a built `build/aura` (override with `AURA_BIN`). JDK 21+ is the
reference (generational ZGC needs 21); the driver records the JDK version in
`results/latest.json`.

## Workloads

| Workload | Shape | What it exposes |
|---|---|---|
| W1 request | 100k live cons, 2000 open-loop requests (5 ms arrivals), each parses JSON + builds ~50 KB strings + a small hash | request latency and LBO on the short-lived class |
| W2 large live | 2M retained cells + steady small allocation trickle | large-heap wall time, peak RSS |
| W3 state hash | 60-key JSON state re-parsed and its hash rebuilt every tick (1 ms arrivals) | #5732's shared-state update shape |
| W4 alloc rate | per-worker allocation throughput at 1 vs N fibers/threads | multi-thread allocation scaling |
| W5 cold start | empty handler, spawn -> READY, idle RSS | cold start, RSS baseline |

Both languages implement the same logic with their standard library only; the
JSON parser is hand-written on both sides to avoid third-party library
differences.

## Metrics

- **Metered latency**: `done - scheduled_start` on a fixed open-loop arrival
  schedule; p99 is computed over 100 ms windows. Emitted per request as
  `SAMPLE <due_ms> <done_ms>`.
- **LBO**: Aura normal run / Aura allocate-only run (total child CPU), where
  the baseline sets `AURA_GC_ALLOC_ONLY=1`. That switch never collects; it is
  benchmark-only and must not be armed in production.
- **Peak RSS**: `VmHWM` sampled while the child runs.
- **Cold start**: spawn to the `READY` line (W5).
- **CPU**: `RUSAGE_CHILDREN` delta per run.
- **GC pauses**: Aura from `query:gc-pause-stats`; JVM from the `-Xlog:gc`
  file (count / p99 / max). Decomposition only, never the headline. The main
  table's GC pause count is STW slices; GC cycles and their W2 build/trickle
  split live in the Phase attribution table.
- **Cgroup**: `memory.max` / `cpu.max` visible to the driver are recorded in
  the report header and `results/latest.json`; the container runner applies
  `--memory=2g --cpus=1`.

Clock resolution is 1 ms on both sides (`monotonic-ms` / `nanoTime()/1e6`);
the 100 ms metered windows make that quantization negligible for the
windowed p99.

## Fairness notes

- JVM rows are report-only (environment differences); only Aura rows feed
  `benchmark_baseline.json` through #5721.
- W1/W3 JVM rows use generational ZGC and G1 at three heap tiers: the JVM's
  container-aware default, a fixed 128 MiB tight tier (`-128m`), and a fixed
  1 GiB tuned tier (`-1g`). The report lists which JDK and flags ran. The
  128 MiB tier makes pause decomposition meaningful on these small workloads;
  the 1 GiB tier is the tuned option for the 2 GiB cgroup class.
- The Aura JSON parser is the runtime's C++ `json-parse`; the JVM parser is a
  hand-written single pass. Both are single-pass parsers, but this is a known
  asymmetry, recorded so the comparison is not oversold.

## Container / cgroup limits

`--container` builds `tests/bench/vs-jvm/Containerfile` from the runtime
bundle (`scripts/tools/bundle.sh build`) and runs the driver with
`--memory=2g --cpus=1`; `--cgroup` runs the same driver in a
`MemoryMax=2G CPUQuota=100%` systemd user scope. The driver reads the limits
from its cgroup and writes them to the report header, so a run cannot be
mistaken for an unlimited whole-box comparison. Set `AURA_CONTAINER_RUNTIME`
when the runtime is a wrapper, and `AURA_BUNDLE` to reuse an existing bundle.
