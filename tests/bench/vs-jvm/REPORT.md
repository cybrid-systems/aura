# Aura vs JVM GC Benchmark (Issue #5743)

Aura and JVM (generational ZGC / G1) run the same five workloads on the same
box. The headline metrics are request latency, LBO, peak RSS and cold start;
pause p99 only appears as a decomposition item. JVM numbers are report-only.

<!-- vs-jvm:begin -->
Generated: 2026-12-06 09:29 UTC
Host: Linux · aarch64 · openjdk version "21.0.13.1" 2026-11-17 · commit 2bfe3c02c

Repeat spread (max over rows): wall 56.7% · CPU 132.6% · RSS 55.2% · p99 66.7%
| Workload | Wall | p50 ms | p99 ms | metered p99 ms | peak RSS | CPU |
|---|---|---|---|---|---|---|
| W1 aura (LBO cpu x1.21) | 4998.0 ms | 1.00 | 3.00 | 6.00 | 43.2 MiB | 0.96 s |
| W1 jvm-zgc | 4997.0 ms | 2.00 | 3.00 | 6.00 | 80.5 MiB | 0.26 s |
| W1 jvm-zgc-tuned | 4998.0 ms | 2.00 | 3.00 | 5.00 | 81.3 MiB | 0.30 s |
| W1 jvm-g1 | 4996.0 ms | 2.00 | 3.00 | 5.00 | 82.7 MiB | 0.30 s |
| W1 jvm-g1-tuned | 4996.0 ms | 2.00 | 3.00 | 6.00 | 86.8 MiB | 0.35 s |
| W2 aura | 342.0 ms | — | — | — | 98.7 MiB | 4.88 s |
| W2 jvm-zgc | 12.0 ms | — | — | — | 113.8 MiB | 0.16 s |
| W2 jvm-zgc-tuned | 12.0 ms | — | — | — | 118.2 MiB | 0.19 s |
| W2 jvm-g1 | 12.0 ms | — | — | — | 145.4 MiB | 0.13 s |
| W2 jvm-g1-tuned | 12.0 ms | — | — | — | 118.2 MiB | 0.07 s |
| W3 aura (LBO cpu x1.06) | 1001.0 ms | 1.00 | 4.00 | 4.00 | 39.3 MiB | 0.54 s |
| W3 jvm-zgc | 1000.0 ms | 1.00 | 3.00 | 4.00 | 99.4 MiB | 0.43 s |
| W3 jvm-zgc-tuned | 1000.0 ms | 1.00 | 3.00 | 4.00 | 97.3 MiB | 0.37 s |
| W3 jvm-g1 | 999.0 ms | 1.00 | 3.00 | 5.00 | 94.2 MiB | 0.18 s |
| W3 jvm-g1-tuned | 1001.0 ms | 1.00 | 3.00 | 6.00 | 97.8 MiB | 0.18 s |
| W4 aura | 1983 ms (0.92x) | — | — | — | 98.9 MiB | 5.99 s |
| W4 jvm-zgc | 134 ms | — | — | — | 102.2 MiB | 0.17 s |
| W4 jvm-zgc-tuned | 159 ms | — | — | — | 102.9 MiB | 0.21 s |
| W4 jvm-g1 | 43 ms | — | — | — | 75.7 MiB | 0.10 s |
| W4 jvm-g1-tuned | 43 ms | — | — | — | 77.2 MiB | 0.10 s |
| W5 aura | 3 ms | — | — | — | 28.4 MiB | 0.00 s |
| W5 jvm-zgc | 66 ms | — | — | — | 66.0 MiB | 0.11 s |
| W5 jvm-zgc-tuned | 88 ms | — | — | — | 66.3 MiB | 0.14 s |
| W5 jvm-g1 | 15 ms | — | — | — | 66.7 MiB | 0.02 s |
| W5 jvm-g1-tuned | 15 ms | — | — | — | 70.1 MiB | 0.03 s |

Each row is the median of 5 runs; per-row spread is kept in results/latest.json.
Notes: metered latency = done - scheduled start at a fixed open-loop
arrival rate, p99 over 100 ms windows. Pause p99 is a decomposition
metric only. LBO = Aura run / Aura allocate-only run (CPU), where the
baseline sets AURA_GC_ALLOC_ONLY=1. W1-W5 JVM rows use generational
ZGC and G1 with default heap sizing plus a fixed 1 GiB (-tuned) variant.
For W5 the Wall column is spawn -> READY (cold start), not the sleep.
Java rows report no pause decomposition (-1); JVM pauses are not used
as the headline metric.

<!-- vs-jvm:end -->

## What the first run says (medians of 5)

- Split, per the issue: **W1 / W3 / W5** carry the latency, RSS and cold-start claim; **W2 / W4** are the JVM gap, reported honestly and not hidden behind pause numbers.

Machine: linux-aarch64, OpenJDK 21.0.13.1, commit recorded in the generated
block above. Full data (including per-row spread) is in `results/latest.json`.

- **W1 / W3 (request-level, shared state).** Metered p99 is 6 ms on Aura and
  5-6 ms on both JVM collectors; p99 is 3-4 ms on both sides. Aura peak RSS is
  43 MiB / 39 MiB versus 80-100 MiB on the JVM, and its CPU is 0.96 s / 0.54 s
  versus 0.18-0.43 s. The structural wins (RSS) and losses (CPU, JIT) are both
  real; latency is a tie at this size.
- **W5 (cold start).** Aura reaches READY in 3 ms; generational ZGC 66-88 ms,
  G1 15 ms. Idle RSS is 28 MiB versus 66-70 MiB.
- **W2 / W4 (large live set, allocation rate).** The JVM is far ahead: W2
  12 ms versus 342 ms, W4 43-159 ms versus about 2 s, and Aura's 8-fiber
  speedup is 0.92x (the known #5634/#5740 gap). Do not hide this.
- **LBO.** Aura normal / allocate-only CPU is 0.96-1.21x on W1 and W3: at these
  sizes the collector itself is a small part of the cost, so LBO mainly shows
  the barrier + allocation path, not pause behavior.
- **Repeatability (5 runs per row).** W1/W3 wall and RSS medians repeat inside
  about 5%. The short JVM rows (W2/W4/W5, 10-150 ms) and the millisecond-p99
  do not meet the 10% bar, and dominate the reported max spread. The spread is
  printed above rather than claimed as a pass; a second medians-of-5 run with
  larger micro workloads is the remaining #5743 work.
- **Not measured yet.** JVM pause decomposition (Java rows report -1; JVM GC
  logs are not parsed), and the Aura rows are single-process (no cgroup
  limit) so the JVM gets the whole box.

The Aura JSON parser is the runtime's C++ `json-parse`; the JVM side uses a
hand-written single pass. Both are single-pass parsers, but the asymmetry is
recorded so the comparison is not oversold.
