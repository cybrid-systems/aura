# Aura vs JVM GC Benchmark (Issue #5743)

Aura and JVM (generational ZGC / G1) run the same five workloads on the same
box. The headline metrics are request latency, LBO, peak RSS and cold start;
pause p99 only appears as a decomposition item. JVM numbers are report-only.

<!-- vs-jvm:begin -->
Generated: 2026-12-06 09:18 UTC
Host: Linux · aarch64 · openjdk version "21.0.13.1" 2026-11-17 · commit a0f7cc324

| Workload | Wall | p50 ms | p99 ms | metered p99 ms | peak RSS | CPU |
|---|---|---|---|---|---|---|
| W1 aura (LBO cpu x1.13) | 9999 ms | 1.00 | 3.00 | 5.00 | 45.5 MiB | 1.77 s |
| W1 jvm-zgc | 9997 ms | 2.00 | 3.00 | 5.00 | 83.9 MiB | 0.60 s |
| W1 jvm-zgc-tuned | 9995 ms | 2.00 | 3.00 | 4.00 | 84.2 MiB | 0.76 s |
| W1 jvm-g1 | 9996 ms | 2.00 | 3.00 | 5.00 | 84.6 MiB | 0.56 s |
| W1 jvm-g1-tuned | 9996 ms | 2.00 | 3.00 | 7.00 | 91.7 MiB | 0.57 s |
| W2 aura | 322 ms | — | — | — | 98.5 MiB | 4.86 s |
| W2 jvm-zgc | 13 ms | — | — | — | 122.8 MiB | 0.15 s |
| W2 jvm-zgc-tuned | 13 ms | — | — | — | 122.3 MiB | 0.20 s |
| W2 jvm-g1 | 17 ms | — | — | — | 147.6 MiB | 0.14 s |
| W2 jvm-g1-tuned | 11 ms | — | — | — | 117.9 MiB | 0.08 s |
| W3 aura (LBO cpu x1.00) | 2001 ms | 1.00 | 4.00 | 4.00 | 42.1 MiB | 1.07 s |
| W3 jvm-zgc | 2001 ms | 1.00 | 8.00 | 24.00 | 123.1 MiB | 0.53 s |
| W3 jvm-zgc-tuned | 2000 ms | 1.00 | 3.00 | 15.00 | 122.4 MiB | 0.46 s |
| W3 jvm-g1 | 2001 ms | 1.00 | 2.00 | 4.00 | 102.9 MiB | 0.42 s |
| W3 jvm-g1-tuned | 2001 ms | 1.00 | 2.00 | 4.00 | 116.2 MiB | 0.42 s |
| W4 aura | 1788 ms (1.10x) | — | — | — | 103.0 MiB | 5.40 s |
| W4 jvm-zgc | 126 ms | — | — | — | 104.7 MiB | 0.17 s |
| W4 jvm-zgc-tuned | 197 ms | — | — | — | 77.7 MiB | 0.23 s |
| W4 jvm-g1 | 62 ms | — | — | — | 123.3 MiB | 0.11 s |
| W4 jvm-g1-tuned | 66 ms | — | — | — | 105.2 MiB | 0.12 s |
| W5 aura | 5 ms | — | — | — | 28.7 MiB | 0.01 s |
| W5 jvm-zgc | 106 ms | — | — | — | 66.6 MiB | 0.19 s |
| W5 jvm-zgc-tuned | 89 ms | — | — | — | 66.3 MiB | 0.18 s |
| W5 jvm-g1 | 15 ms | — | — | — | 66.8 MiB | 0.06 s |
| W5 jvm-g1-tuned | 37 ms | — | — | — | 69.7 MiB | 0.05 s |

Notes: metered latency = done - scheduled start at a fixed open-loop
arrival rate, p99 over 100 ms windows. Pause p99 is a decomposition
metric only. LBO = Aura run / Aura allocate-only run (CPU), where the
baseline sets AURA_GC_ALLOC_ONLY=1. W1-W5 JVM rows use generational
ZGC and G1 with default heap sizing plus a fixed 1 GiB (-tuned) variant.
For W5 the Wall column is spawn -> READY (cold start), not the sleep.
Java rows report no pause decomposition (-1); JVM pauses are not used
as the headline metric.

<!-- vs-jvm:end -->

## Conclusions (updated with each run)

- **W1 / W3 / W5 (request-level, shared state, cold start)** carry the
  structural claim: Aura should win or match on metered latency, RSS and cold
  start. Any loss here is a real regression, not a JVM advantage.
- **W2 / W4 (large live set, allocation rate)** expose the JVM's twenty-year
  advantage. Report the gap honestly; do not use pause p99 as the headline.
- Aura LBO (normal run / allocate-only run) is the lower bound on collector +
  barrier cost; it is reported per workload rather than aggregated.
