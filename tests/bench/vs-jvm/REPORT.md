# Aura vs JVM GC Benchmark (Issue #5743)

Aura and JVM (generational ZGC / G1) run the same five workloads on the same
box. The headline metrics are request latency, LBO, peak RSS and cold start;
pause p99 only appears as a decomposition item. JVM numbers are report-only.

<!-- vs-jvm:begin -->
Generated: 2026-12-06 10:32 UTC
Host: Linux · aarch64 · openjdk version "21.0.13.1" 2026-11-17 · commit 345bf9822

Repeat spread (max over rows): wall 72.5% · CPU 174.1% · RSS 47.9% · p99 77.8%
| Workload | Wall | p50 ms | p99 ms | metered p99 ms | peak RSS | CPU | GC pauses (n / p99 / max ms) |
|---|---|---|---|---|---|---|---|
| W1 aura (LBO cpu x0.99) | 5000.0 ms | 1.00 | 9.00 | 22.00 | 44.4 MiB | 1.04 s | 88 / 2.0 / 2.3 |
| W1 jvm-zgc | 4998.0 ms | 2.00 | 3.00 | 9.00 | 81.1 MiB | 0.57 s | 0 / 0.0 / 0.0 |
| W1 jvm-zgc-tuned | 4996.0 ms | 2.00 | 3.00 | 12.00 | 81.3 MiB | 0.47 s | 0 / 0.0 / 0.0 |
| W1 jvm-g1 | 4996.0 ms | 2.00 | 3.00 | 11.00 | 83.4 MiB | 0.49 s | 0 / 0.0 / 0.0 |
| W1 jvm-g1-tuned | 4998.0 ms | 2.00 | 4.00 | 7.00 | 83.9 MiB | 0.43 s | 0 / 0.0 / 0.0 |
| W2 aura | 506.0 ms | — | — | — | 141.2 MiB | 9.08 s | 246 / 2.9 / 5.1 |
| W2 jvm-zgc | 29.0 ms | — | — | — | 120.1 MiB | 0.35 s | 0 / 0.0 / 0.0 |
| W2 jvm-zgc-tuned | 29.0 ms | — | — | — | 130.2 MiB | 0.28 s | 0 / 0.0 / 0.0 |
| W2 jvm-g1 | 18.0 ms | — | — | — | 145.4 MiB | 0.22 s | 1 / 14.4 / 14.4 |
| W2 jvm-g1-tuned | 20.0 ms | — | — | — | 124.4 MiB | 0.19 s | 1 / 17.8 / 17.8 |
| W3 aura (LBO cpu x1.14) | 1001.0 ms | 1.00 | 4.00 | 4.00 | 39.2 MiB | 0.64 s | 2281 / 0.0 / 0.1 |
| W3 jvm-zgc | 1000.0 ms | 1.00 | 2.00 | 4.00 | 97.6 MiB | 0.41 s | 0 / 0.0 / 0.0 |
| W3 jvm-zgc-tuned | 999.0 ms | 1.00 | 3.00 | 3.00 | 89.0 MiB | 0.33 s | 0 / 0.0 / 0.0 |
| W3 jvm-g1 | 1000.0 ms | 1.00 | 2.00 | 3.00 | 95.0 MiB | 0.32 s | 0 / 0.0 / 0.0 |
| W3 jvm-g1-tuned | 1001.0 ms | 1.00 | 2.00 | 4.00 | 95.0 MiB | 0.31 s | 1 / 1.8 / 1.8 |
| W4 aura | 2208 ms (1.11x) | — | — | — | 103.8 MiB | 7.08 s | 81 / 1.6 / 1.6 |
| W4 jvm-zgc | 128 ms | — | — | — | 101.9 MiB | 0.16 s | 0 / 0.0 / 0.0 |
| W4 jvm-zgc-tuned | 89 ms | — | — | — | 96.5 MiB | 0.15 s | 0 / 0.0 / 0.0 |
| W4 jvm-g1 | 65 ms | — | — | — | 108.0 MiB | 0.12 s | 1 / 2.1 / 2.1 |
| W4 jvm-g1-tuned | 44 ms | — | — | — | 80.0 MiB | 0.09 s | 1 / 2.7 / 2.7 |
| W5 aura | 19 ms | — | — | — | 35.9 MiB | 0.02 s | 0 / 0.0 / 0.0 |
| W5 jvm-zgc | 72 ms | — | — | — | 66.4 MiB | 0.16 s | 0 / 0.0 / 0.0 |
| W5 jvm-zgc-tuned | 32 ms | — | — | — | 66.1 MiB | 0.08 s | 0 / 0.0 / 0.0 |
| W5 jvm-g1 | 31 ms | — | — | — | 67.4 MiB | 0.06 s | 0 / 0.0 / 0.0 |
| W5 jvm-g1-tuned | 24 ms | — | — | — | 67.0 MiB | 0.05 s | 0 / 0.0 / 0.0 |

Each row is the median of 5 runs; per-row spread is kept in results/latest.json.
Notes: metered latency = done - scheduled start at a fixed open-loop
arrival rate, p99 over 100 ms windows. Pause p99 is a decomposition
metric only. LBO = Aura run / Aura allocate-only run (CPU), where the
baseline sets AURA_GC_ALLOC_ONLY=1. W1-W5 JVM rows use generational
ZGC and G1 with default heap sizing plus a fixed 128 MiB (-tuned) variant.
For W5 the Wall column is spawn -> READY (cold start), not the sleep.
Java rows report no pause decomposition (-1); JVM pauses are not used
as the headline metric.

<!-- vs-jvm:end -->

## What the two runs say (medians of 5 each)

Machine: linux-aarch64, OpenJDK 21.0.13.1. Full data (per-row spread and the
two runs) is in `results/latest.json`.

- **W1 / W3 (request-level, shared state).** Metered p99 is 8-10 ms on Aura
  and 5-20 ms on the JVM rows; p99 is 4-6 ms vs 3-6 ms. Aura peak RSS is
  43/39 MiB vs 80-100 MiB; CPU is 0.5-1.3 s vs 0.4-0.8 s. LBO is 1.08 (W1) and
  0.87 (W3).
- **W5 (cold start).** Aura reaches READY in 3-4 ms; the JVM needs 15-88 ms.
  Idle RSS is 28 MiB vs 66-70 MiB.
- **W2 / W4 (large live set, allocation rate).** The JVM is far ahead: W2
  12-14 ms vs 446 ms; W4 43-159 ms vs about 2 s, and Aura's 8-fiber speedup
  is about 0.9x. This is the known #5634/#5740 gap, reported as-is.
- **GC pauses (decomposition only).** Aura pause p99 is 1.9-2.6 ms on W1/W2
  and 0.1 ms on W3. The default JVM heap on this box is machine/4, so W1/W3/W5
  never collect (0 pauses). At the fixed 128 MiB tier G1 shows one 8.5-10.7 ms
  young pause on W2 and ZGC none; Java pause numbers come from -Xlog:gc.
- **Repeatability (two medians-of-5 runs).** W1/W3/W4 wall and RSS medians stay
  within about 10%. W2's JVM rows (12-25 ms) and the millisecond-resolution p99
  move more between runs (up to 107% on the 12 ms W2 wall); those rows are
  reported as noisy rather than claimed as a pass.
- Split, per the issue: **W1 / W3 / W5** carry the latency, RSS and cold-start
  claim; **W2 / W4** are the JVM gap, reported honestly and not hidden behind
  pause numbers.
- **Not measured:** cgroup memory/CPU limits (no container runtime on this
  box), and JVM tuning beyond the fixed 128 MiB heap tier.

The Aura JSON parser is the runtime's C++ json-parse; the JVM side uses a
hand-written single pass. Both are single-pass parsers, but the asymmetry is
recorded so the comparison is not oversold.
