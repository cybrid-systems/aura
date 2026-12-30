# tests/bench

## C++ hot-path benches

Two in-process C++ benches source from `tests/bench/`:

| Target | Source | What it measures |
|--------|--------|------------------|
| `ast_hotpath_bench` | `tests/bench/ast_hotpath_bench.cpp` | Consolidated FlatAST hot paths (#393/#398/#399): `stable-ref` (1k + 10k), `children-stable`, `mark-dirty`; plus counter-shard (#4719 P6: sharded hot-path counter bump cost, 1 vs 8 parallel fibers, AC <= 5%) |
| `pcv_bench` | `tests/bench/pcv_bench.cpp` | PersistentChildVector ops / COW (#221 slice 5/5, AC < 2µs/op) |

Other issue-keyed C++ benches live next to their feature tests, not in `tests/bench/`:

| Target | Source | What it measures |
|--------|--------|------------------|
| `bench_refactor_surfaces` | `tests/compiler/bench_refactor_surfaces.cpp` | Escape-analysis / IR pipeline |
| `bench_ir_relower` | `tests/compiler/bench_ir_relower.cpp` | Incremental typecheck at EDA scale |
| `bench_dead_coercion_elim` | `tests/compiler/bench_dead_coercion_elim.cpp` | DeadCoercionElimination CastOp reduction |
| `cycle14_reflect_bench` | `tests/reflect/bench_reflect.cpp` | P2996 reflect serialize throughput (`-freflection`) |

Usage:
```bash
./build/ast_hotpath_bench                  # all scenarios
./build/ast_hotpath_bench stable-ref 10k
./build/ast_hotpath_bench children-stable
./build/ast_hotpath_bench mark-dirty
./build/ast_hotpath_bench counter-shard   # Issue #4719: 1 fiber vs 8 parallel fibers
./build/pcv_bench
```

## Language / pipeline benches (Python harness)

- `benchmark.py` + `benchmark_cases.py` + fixtures under `tests/fixtures/benchmark/`
- [Performance gate design and local commands](../../docs/performance-gates.md) (#5721).
- `alloc_bench.py` — Issue #5637: S2 RSS/minflt, S1 define slope, S3 binarytrees wall ratio, S4 fiber speedup (`python3 tests/bench/alloc_bench.py --check`; nightly, not the PR gate).
- `aot_c_faces.py` — Issues #5563/#5572: interpreter, `--ir`, `--jit`, generic and specialized AOT-C `-O2` images (gcc/clang, GNU extensions on/off), and hand-written C17 references compiled with gcc/clang `-O2`. Rounds rotate face order and the report is a median plus a bootstrap interval. `emit-c` and `cc` are timed outside the rounds. `python3 tests/bench/aot_c_faces.py`; the CI smoke theme runs one short kernel.
- Shootout-style `.aura` ports: `binarytrees_{cons,while,array}.aura`, `fasta.aura`, `fannkuchredux.aura`, `nbody.aura`, `pidigits.aura`, `regexredux.aura`, `revcomp.aura`
  - Three `binarytrees` variants are intentional (cons vs while vs array memory/stack ceilings), not duplicates.
- `embodied_tick.aura` — Issue #6224: embodied common-sense stdlib tick with 200 base facts, 30 rules, a 20-node behavior tree and tf-tree/spatial check; reports p50/p90/p99 over 5×200 single-tick samples with FFI `CLOCK_THREAD_CPUTIME_ID`; wired as `embodied.tick_p99_ms` in `perf_gate.py` with a hard < 1 ms p99 gate.

## Optimisation benches (Aura, opt-in)

- `zdt1_surrogate.aura` — Issue #4943 expensive benchmark: ZDT1 with a
  100 ms artificial evaluation delay, plain 1,000 evaluations vs a 300-
  evaluation surrogate-guided arm (space-filling design + GP infill). Not in
  the CI suite; wall time ~3-4 minutes. See the header for the command and
  the methods; the recorded run is under `tests/bench/results/`.

## Unrelated

- `run_bench_all.py` — multi-model LLM EDSL comparison (paths still point at a personal layout; not the C++ suite).

## Multi-objective search perf gate (#4940)

`tests/fixtures/bench/moead_perf.aura` is the strict perf item for
`std/moead`: ZDT1 at 30 dim / 20 000 evaluations must finish within 30 s on
the reference `dev:v1.1.1` x86_64 walker.

```bash
./build/aura tests/fixtures/bench/moead_perf.aura                 # measure + print
AURA_PERF_GATE=1 ./build/aura tests/fixtures/bench/moead_perf.aura  # enforce 30 s
```

Without `AURA_PERF_GATE` the run always exits 0 (a slow arm64 dev box or a
loaded CI walker is not an x86 regression); the HV ratio and nfe it prints
are deterministic and match the 20k ZDT1 line of
`tests/fixtures/bench/pareto_calibration.aura`.

## 1C2G heap budget container (#5742)

`gc_1c2g.py` runs the runtime bundle in a container limited to
`--memory=2g --cpus=1` and measures cold start, idle RSS, the S2 request
workload, a retained spike under the derived budget, the 60 s post-load RSS
fallback, and the catchable over-budget diagnostic. It writes/checks the
platform block under `gc_1c2g` in `benchmark_baseline.json`:

```bash
python3 tests/bench/gc_1c2g.py --build --write-baseline
python3 tests/bench/gc_1c2g.py --check
```

The image is built from `scripts/tools/bundle.sh` and
`tests/fixtures/gc_1c2g/Containerfile`; set `AURA_CONTAINER_RUNTIME` when the
runtime is not plain `docker`/`podman`.

## Aura vs JVM GC benchmark (#5743)

`tests/bench/vs-jvm/run.sh` runs the same five workloads on Aura and on a JDK
(generational ZGC and G1): metered latency at open-loop arrivals, Aura LBO,
peak RSS and cold start. Latest report: `tests/bench/vs-jvm/REPORT.md`.
