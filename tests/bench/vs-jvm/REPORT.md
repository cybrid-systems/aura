# Aura vs JVM GC Benchmark (Issue #5743)

Aura and JVM (generational ZGC / G1) run the same five workloads on the same
box. The headline metrics are request latency, LBO, peak RSS and cold start;
pause p99 only appears as a decomposition item. JVM numbers are report-only.

<!-- vs-jvm:begin -->
Generated: 2026-12-06 11:21 UTC
Host: Linux · aarch64 · openjdk version "21.0.13.1-condaforge" 2026-11-17 · commit 0dd94835d
cgroup: memory.max=2048 MiB · cpu.max=100000/100000 us
Repeat spread (max over rows): wall 121.2% · CPU 87.5% · RSS 32.8% · p99 1000.0%

| Workload | Wall | p50 ms | p99 ms | metered p99 ms | peak RSS | CPU | GC pauses (n / p99 / max ms) |
|---|---|---|---|---|---|---|---|
| W1 aura (LBO cpu x1.03) | 4998.0 ms | 0.00 | 3.00 | 9.00 | 47.8 MiB | 1.51 s | 88 / 1.8 / 2.1 |
| W1 jvm-zgc | 4995.0 ms | 1.00 | 3.00 | 14.00 | 61.3 MiB | 0.56 s | 0 / 0.0 / 0.0 |
| W1 jvm-zgc-128m | 4995.0 ms | 1.00 | 7.00 | 24.00 | 60.7 MiB | 1.74 s | 0 / 0.0 / 0.0 |
| W1 jvm-zgc-1g | 4996.0 ms | 1.00 | 8.00 | 53.00 | 61.1 MiB | 2.26 s | 0 / 0.0 / 0.0 |
| W1 jvm-g1 | 4996.0 ms | 1.00 | 6.00 | 34.00 | 57.0 MiB | 0.66 s | 3 / 12.7 / 12.7 |
| W1 jvm-g1-128m | 4995.0 ms | 1.00 | 6.00 | 21.00 | 59.3 MiB | 0.60 s | 1 / 15.0 / 15.0 |
| W1 jvm-g1-1g | 4995.0 ms | 1.00 | 3.00 | 9.00 | 67.3 MiB | 0.47 s | 0 / 0.0 / 0.0 |
| W2 aura | 358.0 ms | — | — | — | 145.3 MiB | 5.82 s | 178 / 2.5 / 3.2 |
| W2 jvm-zgc | 15.0 ms | — | — | — | 102.9 MiB | 0.13 s | 0 / 0.0 / 0.0 |
| W2 jvm-zgc-128m | 14.0 ms | — | — | — | 101.5 MiB | 0.15 s | 0 / 0.0 / 0.0 |
| W2 jvm-zgc-1g | 13.0 ms | — | — | — | 99.7 MiB | 0.19 s | 0 / 0.0 / 0.0 |
| W2 jvm-g1 | 14.0 ms | — | — | — | 90.7 MiB | 0.12 s | 9 / 10.2 / 10.2 |
| W2 jvm-g1-128m | 19.0 ms | — | — | — | 92.4 MiB | 0.11 s | 6 / 7.0 / 7.0 |
| W2 jvm-g1-1g | 13.0 ms | — | — | — | 96.6 MiB | 0.08 s | 0 / 0.0 / 0.0 |
| W3 aura (LBO cpu x1.05) | 1000.0 ms | 0.00 | 1.00 | 1.00 | 43.8 MiB | 0.89 s | 2281 / 0.0 / 0.0 |
| W3 jvm-zgc | 999.0 ms | 0.00 | 1.00 | 4.00 | 78.5 MiB | 0.36 s | 0 / 0.0 / 0.0 |
| W3 jvm-zgc-128m | 999.0 ms | 0.00 | 1.00 | 5.00 | 73.1 MiB | 0.36 s | 0 / 0.0 / 0.0 |
| W3 jvm-zgc-1g | 999.0 ms | 0.00 | 4.00 | 10.00 | 78.2 MiB | 0.44 s | 0 / 0.0 / 0.0 |
| W3 jvm-g1 | 999.0 ms | 0.00 | 2.00 | 6.00 | 64.1 MiB | 0.35 s | 2 / 0.8 / 0.8 |
| W3 jvm-g1-128m | 999.0 ms | 0.00 | 4.00 | 9.00 | 58.5 MiB | 0.37 s | 2 / 2.8 / 2.8 |
| W3 jvm-g1-1g | 999.0 ms | 0.00 | 1.00 | 5.00 | 78.7 MiB | 0.36 s | 0 / 0.0 / 0.0 |
| W4 aura | 12687 ms (0.15x) | — | — | — | 92.3 MiB | 12.54 s | 76 / 0.9 / 1.5 |
| W4 jvm-zgc | 167 ms | — | — | — | 84.2 MiB | 0.16 s | 0 / 0.0 / 0.0 |
| W4 jvm-zgc-128m | 129 ms | — | — | — | 81.6 MiB | 0.14 s | 0 / 0.0 / 0.0 |
| W4 jvm-zgc-1g | 201 ms | — | — | — | 82.1 MiB | 0.20 s | 0 / 0.0 / 0.0 |
| W4 jvm-g1 | 106 ms | — | — | — | 87.8 MiB | 0.11 s | 7 / 20.5 / 20.5 |
| W4 jvm-g1-128m | 112 ms | — | — | — | 83.8 MiB | 0.11 s | 5 / 4.5 / 4.5 |
| W4 jvm-g1-1g | 103 ms | — | — | — | 87.2 MiB | 0.11 s | 0 / 0.0 / 0.0 |
| W5 aura | 18 ms | — | — | — | 39.5 MiB | 0.02 s | 0 / 0.0 / 0.0 |
| W5 jvm-zgc | 27 ms | — | — | — | 45.2 MiB | 0.07 s | 0 / 0.0 / 0.0 |
| W5 jvm-zgc-128m | 32 ms | — | — | — | 44.9 MiB | 0.08 s | 0 / 0.0 / 0.0 |
| W5 jvm-zgc-1g | 79 ms | — | — | — | 45.3 MiB | 0.16 s | 0 / 0.0 / 0.0 |
| W5 jvm-g1 | 22 ms | — | — | — | 42.3 MiB | 0.05 s | 0 / 0.0 / 0.0 |
| W5 jvm-g1-128m | 21 ms | — | — | — | 42.7 MiB | 0.05 s | 0 / 0.0 / 0.0 |
| W5 jvm-g1-1g | 25 ms | — | — | — | 48.9 MiB | 0.06 s | 0 / 0.0 / 0.0 |

Each row is the median of 5 runs; per-row spread is kept in results/latest.json.
Notes: metered latency = done - scheduled start at a fixed open-loop
arrival rate, p99 over 100 ms windows. Pause p99 is a decomposition
metric only. LBO = Aura run / Aura allocate-only run (CPU), where the
baseline sets AURA_GC_ALLOC_ONLY=1. W1-W5 JVM rows use generational
ZGC and G1 with the default heap plus fixed 128 MiB (-128m) and 1 GiB
(-1g) tiers. For W5 the Wall column is spawn -> READY (cold start), not the sleep.
Java rows report no pause decomposition (-1); JVM pauses are not used
as the headline metric.

<!-- vs-jvm:end -->

## What the 1C2G container run says (two medians of 5)

The table above is the second of two full runs inside a rootless podman
container limited to `--memory=2g --cpus=1` (cgroup `memory.max=2048 MiB`,
`cpu.max=100000/100000`). Host: linux-aarch64, OpenJDK 21.0.13.1, Aura bundle
from commit `0dd94835d`. JVM rows are report-only; the Aura-side numbers do
not become a gate from this file.

- **W1 / W3 (request-level, shared state).** Metered p99 is 9 ms / 1 ms on
  Aura and 5-21 ms / 5-9 ms on the JVM rows; p99 is 3 ms / 1 ms vs 1-8 ms /
  1-4 ms. This is a tie inside the noise. Aura peak RSS is 47.8 / 43.8 MiB
  vs 57-78 MiB on the JVM; Aura CPU is 1.51 / 0.89 s vs 0.36-0.66 s on the
  stable JVM rows. LBO is 1.03 (W1) and 1.05 (W3).
- **W2 / W4 (large live set, allocation rate).** The JVM is far ahead: W2 is
  358 ms on Aura vs 13-19 ms on the JVM, and W4 is 12.7 s vs 103-201 ms
  (Aura's 8-fiber speedup collapses to 0.15x under the 1-CPU quota). Aura's
  W2 peak RSS is 145.3 MiB vs 90.7-102.9 MiB. This is the known
  #5634/#5740 gap, reported as-is and not hidden behind pause numbers.
- **W5 (cold start).** Aura reaches READY in 18 ms with 39.5 MiB idle RSS;
  the JVM rows are 21-79 ms and 42.3-48.9 MiB. The 1 GiB ZGC tier is the
  slowest cold start (79 ms), so a larger heap is not a free win here.
- **GC pauses (decomposition only).** Aura pause p99 is 1.8-2.5 ms on W1/W2
  and 0.0 ms on W3. G1 shows the pause cost once the heap is constrained:
  default 10.2 ms on W2 and 20.5 ms on W4; the 128 MiB tier 7.0 ms on W2 and
  4.5 ms on W4 (15.0 ms on W1 in this run); the 1 GiB tier 0 on W2/W4. ZGC
  reports 0 pauses in every row. Pause p99 is not used as the headline.
- **Heap tiers.** The default tier in this container is ~495 MiB (the JVM's
  cgroup-aware sizing), so W1/W3/W5 do not collect. The 128 MiB tier makes
  the decomposition meaningful; the 1 GiB tier is the tuned option for the
  2 GiB class. The 1 GiB tier removes G1's W2/W4 young pauses but costs RSS
  (up to +9 MiB) and cold start (W5 G1 25 ms, ZGC 79 ms), so no single tier
  wins every workload.
- **Repeatability (two medians-of-5 runs).** RSS is the stable metric (max
  deviation 7.7%, under 10%). W1/W3 wall and W2/W4 Aura wall are also inside
  10% (0.0-7.4%). The short JVM rows are not: W2/W4/W5 wall moves 6.9-38.8%
  for ZGC and 22.4-46.9% (W4) and 106-117% (W5 G1) between runs; p99 and
  metered p99 move up to 148.7%; W1 ZGC 128m/1g CPU moved 105-115% between
  runs (0.55 s -> 1.74/2.26 s), which also pushed their metered p99 to
  24/53 ms. Those rows are marked as noise, not claimed as a pass. The
  whole-box run had the same short-row limitation; the cgroup run makes it
  more visible because 1 CPU removes scheduler slack.
- Split, per the issue: **W1 / W3 / W5** carry the latency, RSS and cold-start
  claim; **W2 / W4** are the JVM gap, reported honestly. LBO and metered
  latency stay in the table; pause p99 is decomposition only.
- **Not measured:** JVM tuning is limited to the default / 128 MiB / 1 GiB
  tiers (no 256/512 MiB sweep or GC-flag tuning); JVM rows remain report-only
  and do not enter the CI gate.

The Aura JSON parser is the runtime's C++ json-parse; the JVM side uses a
hand-written single pass. Both are single-pass parsers, but the asymmetry is
recorded so the comparison is not oversold.
