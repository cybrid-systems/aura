"""Boundary and failure cases for #5721's CI decision, independent of machine speed."""

import json
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import perf_gate as gate
from pause_bench import window_metrics


class PerfGateTests(unittest.TestCase):
    def test_window_intersection_and_nested_phases(self):
        def event(kind, phase, start, end):
            return {"event": kind, "phase": phase, "start_us": start, "end_us": end}

        events = [
            event("gc_stw", "total", 0, 9000),  # setup
            event("gc_stw", "total", 11000, 12500),
            event("gc_stw", "mark", 11000, 12000),
            event("grow", "pair", 12000, 13000),  # overlapping pause
            event("grow", "pair", 19000, 23000),  # crosses end
        ]
        summary = {"start_ms": 10, "wall_ms": 10, "ref_ms": 20, "gc_pauses": 2, "req_gc_pauses": 1}
        values = window_metrics(events, summary, [(12, 2)] * 100)
        self.assertEqual(values["p99_to_ref"], 1.5 / 20)
        self.assertEqual(values["p999_ms"], 1.5)
        self.assertEqual(values["max_to_ref"], 1.5 / 20)
        self.assertEqual(values["pause_fraction"], 3 / 10)
        self.assertEqual(values["request_p99_pause_to_ref"], 1 / 20)
        self.assertEqual(values["collections_per_request"], 0.01)
        with self.assertRaisesRegex(ValueError, "incomplete GC trace"):
            window_metrics([], summary, [])

    def test_lower_and_upper_bounds_and_unmeasured_platform(self):
        values = {"jit.ffi_speedup": 1, "ffi.call_ratio": 3}
        self.assertEqual([r["status"] for r in gate.compare(values, {})], ["record-only"] * 2)
        limits = {"jit.ffi_speedup": {"min": 2}, "ffi.call_ratio": {"max": 2}}
        self.assertEqual([r["status"] for r in gate.compare(values, limits)], ["regression"] * 2)
        self.assertEqual([r["status"] for r in gate.compare(dict.fromkeys(values, 2), limits)], ["pass"] * 2)
        with self.assertRaises(ValueError):
            gate.compare({"jit.ffi_speedup": float("nan")}, {})

    def test_transient_spike_and_confirmed_regression(self):
        limits = {"ffi.call_ratio": {"max": 2}}
        for repeat, status in [(1, "pass"), (3, "regression")]:
            values = iter([{"ffi.call_ratio": 4}, {"ffi.call_ratio": repeat}])
            (row,) = gate.check_workload(values.__next__, limits, True)
            self.assertEqual((row["first_value"], row["value"], row["status"]), (4, repeat, status))

    def test_calibration_keeps_platforms_and_profiles_separate(self):
        fast_keys = [f"s1.{k}" for k in gate.PAUSE_KEYS] + [f"s2.{k}" for k in gate.PAUSE_KEYS + gate.REQUEST_KEYS]
        fast_keys += [
            "arena.collections_per_request",
            "jit.primitive_speedup",
            "jit.ffi_speedup",
            "aot.speedup_over_jit",
            "ffi.call_ratio",
            "ext.call_ratio",
            "embodied.tick_p99_ms",
            *gate.METERED_KEYS,
        ]
        fast = {
            "profile": "pr",
            "platform": "linux-x86_64",
            "git_sha": "a",
            "aura_version": "aura a",
            "schema": 1,
            "results": [{"metric": k, "value": 1} for k in fast_keys],
        }
        with self.assertRaises(ValueError):
            gate.calibrated_platform([fast] * 19)
        with self.assertRaises(ValueError):
            gate.calibrated_platform([fast] * 19 + [{**fast, "platform": "linux-aarch64"}])
        limits = gate.calibrated_platform([fast] * 20)["pr"]["limits"]
        self.assertLess(limits["jit.primitive_speedup"]["min"], 1)
        self.assertGreater(limits["ffi.call_ratio"]["max"], 1)

        extra = (
            [f"s1_full.{k}" for k in gate.PAUSE_KEYS]
            + [f"s2.{k}" for k in gate.NIGHTLY_S2_EXTRA_KEYS]
            + ["io.jitter_fraction", "alloc.speedup_8", "s3.rss_mib_per_hour"]
        )
        nightly = {
            **fast,
            "profile": "nightly",
            "results": fast["results"] + [{"metric": k, "value": -1 if k.startswith("s3.") else 1} for k in extra],
        }
        limits = gate.calibrated_platform([nightly])["nightly"]["limits"]
        self.assertEqual(set(limits), set(extra))
        self.assertGreater(limits["s3.rss_mib_per_hour"]["max"], -1)
        with self.assertRaises(ValueError):
            gate.calibrated_platform([{**nightly, "results": nightly["results"][:-1]}])

    def test_cli_exit_and_partial_report(self):
        with tempfile.TemporaryDirectory() as tmp:
            baseline = Path(tmp) / "baseline.json"
            out = Path(tmp) / "result.json"
            limits = {"s1.max_to_ref": {"max": 0.5, "median": 0.4}}
            baseline.write_text(
                json.dumps({"performance": {"platforms": {"test": {"pr": {"git_sha": "old", "limits": limits}}}}})
            )

            def run(profile, error):
                args = ["perf_gate", "--profile", profile, "--output", str(out)]

                def pauses(name, *args, **kwargs):
                    if name == "s2" and error:
                        raise RuntimeError("incomplete S2")
                    return {f"{name}.max_to_ref": 1.0}

                with (
                    patch("sys.argv", args),
                    patch.object(gate.pause, "BASELINE_FILE", baseline),
                    patch.object(gate.pause, "platform_tag", return_value="test"),
                    patch.object(gate.pause, "git_sha", return_value="test-sha"),
                    patch.object(gate.subprocess, "check_output", return_value="aura test"),
                    patch.object(gate, "measure_pauses", side_effect=pauses),
                    patch.object(gate, "measure_metered", return_value={}),
                    patch.object(gate, "measure_lbo", return_value={}),
                    patch.object(gate, "measure_arena", return_value={}),
                    patch.object(gate, "measure_micro", return_value={}),
                    patch.object(gate, "measure_scaling", return_value={}),
                    patch.object(
                        gate,
                        "measure_adaptive",
                        return_value={
                            "adaptive.tier2_speedup": 2.0,
                            "adaptive.profile_overhead": 0.0,
                            "adaptive.warmup_ms": 1.0,
                        },
                    ),
                    patch.object(gate, "measure_embodied", return_value={"embodied.tick_p99_ms": 0.5}),
                    patch.object(gate, "measure_heartbeat", return_value=1),
                    patch.object(gate, "measure_soak", return_value=-2),
                    patch("builtins.print"),
                ):
                    return gate.main(), json.loads(out.read_text())

            self.assertEqual(run("pr", False)[0], 1)
            self.assertEqual(run("nightly", False)[0], 0)
            code, report = run("nightly", True)
            self.assertEqual(code, 1)
            self.assertIn("S2", report["errors"])
            self.assertEqual(report["results"][-1]["metric"], "s3.rss_mib_per_hour")

    def test_truncated_metered_run_is_rejected_in_both_modes(self):
        partial = {"returncode": 0, "stdout": "SAMPLE 1 2\n" * 499 + 'S2M {"reqs": 500}\n'}
        with patch.object(gate.pause, "run_aura_measured", return_value=partial):
            for alloc_only in (False, True):
                with self.assertRaisesRegex(ValueError, "incomplete metered S2"):
                    gate.checked_metered_run(None, alloc_only=alloc_only)

    def test_metered_stats_uses_due_windows(self):
        samples = [(0, 5), (10, 10), (100, 120), (150, 150)]
        stats = gate.metered_stats(samples)
        self.assertEqual(stats["p99_ms"], 20.0)
        self.assertEqual(stats["metered_p99_ms"], 20.0)

    def test_s2_reference_floor_stabilizes_ratio(self):
        events = [{"event": "gc_stw", "phase": "total", "start_us": 11000, "end_us": 12500}]
        summary = {"start_ms": 10, "wall_ms": 10, "ref_ms": 12, "gc_pauses": 1, "req_gc_pauses": 0}
        fast = window_metrics(events, summary, [], min_ref_ms=gate.S2_REF_FLOOR_MS)
        slow = window_metrics(events, {**summary, "ref_ms": 30}, [], min_ref_ms=gate.S2_REF_FLOOR_MS)
        self.assertAlmostEqual(fast["p99_to_ref"], 1.5 / 25.0)
        self.assertAlmostEqual(slow["p99_to_ref"], 1.5 / 30.0)
        self.assertLessEqual(fast["p99_to_ref"], slow["p99_to_ref"] * 1.2)

    def test_parse_metered_summary_and_samples(self):
        samples, summary = gate._parse_metered('SAMPLE 0 5\nSAMPLE 100 130\nS2M {"gc_overrun_windows": 2}\n')
        self.assertEqual(samples, [(0, 5), (100, 130)])
        self.assertEqual(summary["gc_overrun_windows"], 2)


if __name__ == "__main__":
    unittest.main()
