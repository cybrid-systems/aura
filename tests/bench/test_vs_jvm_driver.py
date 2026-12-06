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


if __name__ == "__main__":
    unittest.main()
