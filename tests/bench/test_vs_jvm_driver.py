"""Issue #5743: pure-function tests for the vs-JVM driver.

These do not spawn Aura or a JVM; they pin the latency math and the report
rows so a report change cannot silently mislabel a metric.
"""

import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent / "vs-jvm"))

import driver  # noqa: E402


class VsJvmDriverTests(unittest.TestCase):
    def test_percentile(self):
        self.assertEqual(driver._percentile([], 0.99), 0.0)
        values = [0.0, 1.0, 2.0, 3.0, 4.0]
        self.assertEqual(driver._percentile(values, 0.50), 2.0)
        self.assertEqual(driver._percentile(values, 0.99), 4.0)

    def test_metered_latency_uses_due_time_windows(self):
        samples = [(0, 5), (10, 10), (100, 120), (150, 150)]
        stats = driver._latency_stats(samples)
        self.assertEqual(stats["samples"], 4)
        self.assertEqual(stats["p99_ms"], 20.0)
        self.assertEqual(stats["metered_p99_ms"], 20.0)
        self.assertEqual(stats["windows"], 2)
        self.assertEqual(stats["max_ms"], 20.0)

    def test_failed_row_is_marked(self):
        row = driver._row("W1 aura", {"returncode": 2})
        self.assertIn("failed", row)
        self.assertIn("rc=2", row)

    def test_w5_uses_cold_start_as_wall(self):
        row = driver._row(
            "W5 aura",
            {
                "returncode": 0,
                "wall_ms": 520.0,
                "cpu_s": 0.01,
                "peak_rss_bytes": 28 * 1024 * 1024,
                "ready_ms": 4.0,
                "summary": {"workload": "W5"},
            },
        )
        self.assertIn("| W5 aura | 4 ms", row)

    def test_w4_speedup_needs_a_measurable_single_worker_wall(self):
        tiny = driver._row(
            "W4 aura",
            {
                "returncode": 0,
                "wall_ms": 1.0,
                "cpu_s": 0.0,
                "peak_rss_bytes": 1,
                "summary": {"wall1_ms": 0, "wallN_ms": 2, "fibers": 8},
            },
        )
        self.assertNotIn("x)", tiny)
        measured = driver._row(
            "W4 aura",
            {
                "returncode": 0,
                "wall_ms": 10.0,
                "cpu_s": 0.0,
                "peak_rss_bytes": 1,
                "summary": {"wall1_ms": 10, "wallN_ms": 20, "fibers": 8},
            },
        )
        self.assertIn("4.00x", measured)

    def test_aggregate_takes_medians_and_spread(self):
        def run(wall, cpu, rss, p99):
            return {
                "returncode": 0,
                "wall_ms": wall,
                "cpu_s": cpu,
                "peak_rss_bytes": rss,
                "ready_ms": None,
                "latency": {
                    "p50_ms": 1.0,
                    "p99_ms": p99,
                    "p999_ms": p99,
                    "max_ms": p99,
                    "metered_p99_ms": p99,
                },
                "summary": {
                    "wall_ms": wall,
                    "build_ms": wall * 10,
                    "gc-cycles-minor": wall,
                    "jit_compiles": wall // 10,
                },
            }

        agg = driver._aggregate([run(10, 1.0, 100, 1), run(20, 2.0, 200, 5), run(30, 3.0, 300, 9)])
        self.assertEqual(agg["wall_ms"], 20)
        self.assertEqual(agg["cpu_s"], 2.0)
        self.assertEqual(agg["latency"]["p99_ms"], 5.0)
        self.assertEqual(agg["repeats"], 3)
        self.assertAlmostEqual(agg["spread"]["wall_pct"], 100.0)
        self.assertEqual(agg["summary"]["build_ms"], 200)
        self.assertEqual(agg["summary"]["gc-cycles-minor"], 20)
        self.assertEqual(agg["summary"]["jit_compiles"], 2)

    def test_attribution_w2_splits_build_and_trickle_gc(self):
        row = driver._attribution_row(
            "W2 aura",
            {
                "tool": "aura",
                "wall_ms": 6800.0,
                "cpu_s": 5.8,
                "summary": {
                    "build_ms": 5900,
                    "wall_ms": 450,
                    "gc-cycles-minor": 37,
                    "gc-cycles-full": 5,
                    "gc-pause-count": 79,
                    "gc-pause-total-us": 88200,
                    "build-gc-cycles-minor": 37,
                    "build-gc-cycles-full": 5,
                    "build-gc-pause-count": 70,
                    "build-gc-pause-total-us": 87000,
                    "jit_compiles": 3,
                },
            },
        )
        self.assertIn("build 5900 + trickle 450 ms", row)
        self.assertIn("6800 ms", row)
        self.assertIn("37 (build 37 / trickle 0)", row)
        self.assertIn("79 (build 70 / trickle 9)", row)
        self.assertIn("88.20 ms (build 87.00 ms / trickle 1.20 ms)", row)
        self.assertIn("| 3 |", row)

    def test_attribution_w4_splits_wall1_walln_and_process_wall(self):
        row = driver._attribution_row(
            "W4 aura",
            {
                "tool": "aura",
                "wall_ms": 520.0,
                "cpu_s": 0.4,
                "summary": {
                    "wall1_ms": 160,
                    "wallN_ms": 310,
                    "gc-cycles-minor": 4,
                    "gc-cycles-full": 1,
                    "pause_count": 12,
                    "gc-pause-total-us": 2500,
                    "jit_compiles": 0,
                },
            },
        )
        self.assertIn("wall1 160 + wallN 310 ms", row)
        self.assertIn("520 ms", row)
        self.assertIn("| 4 | 1 | 12 | 2.50 ms | 0 |", row)

    def test_gc_pause_log_parsing(self):
        log = (
            "[0.1s][info][gc] GC(0) Pause Young (Normal) 20M->3M(64M) 4.500ms\n"
            "[0.2s][info][gc] GC(1) Pause Young 2.000ms\n"
        )
        stats = driver._gc_pause_stats(log)
        self.assertEqual(stats["count"], 2)
        self.assertEqual(stats["max_ms"], 4.5)

    def test_gc_of_reads_aura_summary(self):
        stats = driver._gc_of({"summary": {"pause_count": 3, "pause_p99_us": 1500, "pause_max_us": 2000}})
        self.assertEqual(stats, {"count": 3, "p99_ms": 1.5, "max_ms": 2.0})

    def test_jvm_heaps_cover_default_tight_and_large(self):
        heaps = dict(driver.JVM_HEAPS)
        self.assertEqual(heaps["default"], [])
        self.assertIn("-Xmx128m", heaps["128m"])
        self.assertIn("-Xmx1g", heaps["1g"])

    def test_cgroup_desc_reports_limits(self):
        self.assertEqual(driver._cgroup_desc({}), "cgroup: none (whole box)")
        text = driver._cgroup_desc({"memory_max_bytes": 2 << 30, "cpu_quota_us": 100000, "cpu_period_us": 100000})
        self.assertIn("2048 MiB", text)
        self.assertIn("100000/100000", text)


if __name__ == "__main__":
    unittest.main()
