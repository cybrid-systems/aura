# Adaptive JIT (epic #6024)

This document records the P1-P14 adaptive compilation pipeline and how to
reproduce the performance gates locally. All measurements run on the local
Debian toolchain with LLVM 23.1.7.

## Pipeline

- **P1 #6025**: unified hotness counters in `src/compiler/hotness.*`.
- **P2 #6026**: type/value feedback in `src/compiler/type_feedback.h`; value
  state machines hold fixnum/bool/symbol/short-string hashes only (no Aura
  heap references).
- **P3 #6027**: compiled units and reverse dependency graph in
  `src/compiler/adaptive_jit.*`; `(jit:units)` lists `--jit` and per-binding
  tier units.
- **P4 #6028**: background compile queue on the existing `offload:*` pool;
  per-worker private `AuraJIT`, no compile on the scheduler thread.
- **P5 #6029**: tier0->tier1->tier2 policy and cost model in
  `src/compiler/tier_policy.hh`; short scripts (<50 ms) skip tier2.
- **P6 #6030**: profile-driven tier2 constant specialization and value guard
  with `AURA_JIT_SPEC_TRACE=1` diagnostics.
- **P7 #6031**: loop-backedge tier state check exits through the shared
  frame-deopt/OSR sentinel; no new deopt channel.
- **P8 #6032**: precise invalidation through `invalidate_units_for`; heat is
  halved and feedback opens a short window after invalidation.
- **P9 #6033**: per-UnitKey deopt storm protection (sliding window,
  exponential backoff, rebind churn guard).
- **P10 #6034**: unified native code byte budget (min(2% RAM, 256 MB), debug
  override `AURA_JIT_CODE_CACHE_MB`) with cold eviction.
- **P11 #6035**: `(stats:get "jit:adaptive")` fields, bounded `(jit:units)`,
  `AURA_JIT_ADAPTIVE_TRACE=1` structured trace, `AURA_JIT_ADAPTIVE=0` fallback.
- **P12 #6036**: persistent cache in `src/compiler/jit_disk_cache.*`
  (`$XDG_CACHE_HOME/aura/jit` or `AURA_JIT_CACHE_DIR`, 0700 dir / 0600 file,
  atomic rename, checksum + key revalidation).
- **P13 #6037**: persistent relocatable object artifacts (`*.auc`) are loaded
  through LLJIT on the next start, skipping LLVM compilation; profile-seed
  records (`*.seed`) are also loaded and corrupt entries are deleted/counted.
  `tests/bench/adaptive_coldstart.py --gate` enforces warm ratio <= 0.5.
- **P14 #6038**: performance gate metrics and regression checks below.

## Reproduction

```sh
# unit/process coverage for the adaptive work
./build/test_adaptive_units
./build/test_adaptive_compile_queue
./build/test_tier_policy
./build/test_adaptive_runtime
./build/test_jit_disk_cache
python3 tests/python/process/test_adaptive_jit.py

# cold-start cache benchmark (second run reports disk hits)
python3 tests/bench/adaptive_coldstart.py

# performance gate (includes adaptive.tier2_speedup / profile_overhead / warmup_ms)
python3 tests/bench/perf_gate.py --output /tmp/perf-report.json
```

## Gate comparison

Measured with the commands above on this workspace (linux-aarch64):

| Workload | Tier off | Current adaptive | Note |
|---|---:|---:|---|
| `adaptive_fib.aura` (fib 24) | interpreter baseline | native tier faster | `adaptive.tier2_speedup >= 1.3` enforced in perf gate |
| `hotness_overhead.aura` 1M calls | profile off 1.141 s | profile on 1.149 s | `adaptive.profile_overhead = 0.7% <= 3%` |
| `adaptive_coldstart.aura` 24 hot functions | cold ~140 ms (LLVM compile) | warm ~10-18 ms (LLJIT object load) | warm hits > 0, `ratio = 0.06-0.14 <= 0.5` |
| `tests/bench/perf_gate.py` | previous baseline | all existing metrics pass | GC pauses, heartbeat, JIT/AOT/FFI unchanged |

Existing performance-gate metrics (`ext.call_ratio`, GC pause/heartbeat,
JIT/AOT/FFI ratios) remain unchanged and must not be weakened.
