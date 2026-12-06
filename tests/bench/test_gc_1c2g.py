"""Issue #5742: unit cases for the 1C2G fixture's parsing and baseline patch."""

import json
import tempfile
import unittest
from pathlib import Path

import gc_1c2g as gc


class GC1C2GTests(unittest.TestCase):
    def test_parse_kv_ignores_workload_prose(self):
        text = "\n".join(
            [
                "READY",
                "T0=123",
                "SAMPLE 5 7",
                'W1 {"workload":"W1"}',
                "CGROUP_PEAK=2147483648",
                "AURA_HEAP_BUDGET: exceeded",
                "RESULT=heap budget exceeded: 79 MiB resident of 76 MiB",
            ]
        )
        kv = gc.parse_kv(text)
        self.assertEqual(kv["T0"], "123")
        self.assertEqual(kv["CGROUP_PEAK"], "2147483648")
        self.assertIn("heap budget exceeded", kv["RESULT"])
        self.assertNotIn("SAMPLE", kv)

    def test_budget_matches_heap_budget_formula(self):
        self.assertEqual(gc.budget_for_limit(2 << 30), (2 << 30) - (2 << 30) * 2 // 5)
        self.assertEqual(gc.budget_for_limit(100 << 20), 64 << 20)

    def test_top_level_patch_keeps_other_sections(self):
        original = json.dumps({"schema": 2, "alloc": {"a": 1}, "gc_1c2g": {"old": 1}}, indent=2) + "\n"
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "baseline.json"
            path.write_text(original, encoding="utf-8")
            old_file = gc.BASELINE_FILE
            try:
                gc.BASELINE_FILE = path
                gc.patch_baseline({"schema": 5742, "platforms": {"linux-aarch64": {"x": 1}}})
            finally:
                gc.BASELINE_FILE = old_file
            doc = json.loads(path.read_text(encoding="utf-8"))
            self.assertEqual(doc["schema"], 2)
            self.assertEqual(doc["alloc"], {"a": 1})
            self.assertEqual(doc["gc_1c2g"]["platforms"]["linux-aarch64"], {"x": 1})

    def test_top_level_patch_inserts_when_missing(self):
        original = json.dumps({"schema": 2, "alloc": {"a": 1}}, indent=2) + "\n"
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "baseline.json"
            path.write_text(original, encoding="utf-8")
            old_file = gc.BASELINE_FILE
            try:
                gc.BASELINE_FILE = path
                gc.patch_baseline({"schema": 5742})
            finally:
                gc.BASELINE_FILE = old_file
            doc = json.loads(path.read_text(encoding="utf-8"))
            self.assertEqual(doc["gc_1c2g"], {"schema": 5742})
            self.assertEqual(doc["alloc"], {"a": 1})

    def test_check_flags_kernel_oom_and_budget_overrun(self):
        result = {
            "cold_start": {
                "process_ms_median": 3.0,
                "first_request_ms_median": 3.2,
                "idle_rss_bytes_median": 30 << 20,
            },
            "pressure": {
                "limit_bytes": 2 << 30,
                "budget_bytes": gc.budget_for_limit(2 << 30),
                "peak_rss_bytes": 3 << 30,
                "returned_fraction": 0.1,
            },
            "s2": {"returncode": -9},
            "oom": {"returncode": 0, "caught": True},
        }
        failures = gc.check(result, {})
        self.assertTrue(any("peak RSS" in f for f in failures), failures)
        self.assertTrue(any("60 s fallback" in f for f in failures), failures)
        self.assertTrue(any("S2 rc=-9" in f for f in failures), failures)

    def test_check_accepts_caught_budget(self):
        result = {
            "cold_start": {
                "process_ms_median": 3.0,
                "first_request_ms_median": 3.2,
                "idle_rss_bytes_median": 30 << 20,
            },
            "pressure": {
                "limit_bytes": 2 << 30,
                "budget_bytes": gc.budget_for_limit(2 << 30),
                "peak_rss_bytes": (800 << 20),
                "returned_fraction": 0.9,
            },
            "s2": {"returncode": 0},
            "oom": {"returncode": 0, "caught": True},
        }
        self.assertEqual(gc.check(result, {}), [])


if __name__ == "__main__":
    unittest.main()
