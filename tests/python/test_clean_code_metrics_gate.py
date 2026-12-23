#!/usr/bin/env python3
"""Tests for the W0 (#6144) clean-code metrics soft gate and baseline."""

from __future__ import annotations

import importlib.util
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "scripts" / "tools" / "check_clean_code_metrics.py"


def _load():
    spec = importlib.util.spec_from_file_location("check_clean_code_metrics", SCRIPT)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class TestMetricsGate(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.m = _load()

    def test_magic_numbers_and_whitelist(self) -> None:
        text = (
            "int a = 12345;\n"
            "int b = 0;\n"
            "int c = 1;\n"
            "int d = 2;\n"
            "int e = 7;\n"
            "int f = arr[4321];\n"
            "constexpr int g = 9999;\n"
            "unsigned h = 0x811c9dc5;\n"
            "unsigned i = 0xDEADBEEF;\n"
            "int j = 64; // width mask\n"
            "int k = 4096;\n"
        )
        findings = self.m.analyze_changed("src/core/demo.cpp", text, None)
        magic = [(f["line"], f["value"]) for f in findings if f["metric"] == "magic_numbers"]
        self.assertIn((1, "12345"), magic)
        self.assertIn((9, "0xDEADBEEF"), magic)
        self.assertIn((11, "4096"), magic)
        for line in (2, 3, 4, 5, 6, 7, 8, 10):
            self.assertFalse(any(n == line for n, _ in magic), (line, magic))

    def test_changed_lines_filter(self) -> None:
        text = "int a = 12345;\nint b = 54321;\n"
        findings = self.m.analyze_changed("src/core/demo.cpp", text, {2})
        values = [f["value"] for f in findings if f["metric"] == "magic_numbers"]
        self.assertEqual(values, ["54321"])

    def test_function_length_params_and_nesting(self) -> None:
        long_body = "".join("    x += 1;\n" for _ in range(305))
        text = (
            "int long_fn() {\n" + long_body + "}\n"
            "int many_params(int a, int b, int c, int d, int e, int f, int g, int h, int i) { return a; }\n"
            "int deep() {\n"
            "    if (x) {\n"
            "        if (x) {\n"
            "            if (x) {\n"
            "                if (x) {\n"
            "                    if (x) {\n"
            "                        if (x) { return 0; }\n"
            "                    }\n"
            "                }\n"
            "            }\n"
            "        }\n"
            "    }\n"
            "    return 0;\n"
            "}\n"
        )
        findings = self.m.analyze_changed("src/core/demo.cpp", text, None)
        metrics = {f["metric"] for f in findings}
        self.assertIn("long_functions", metrics)
        self.assertIn("many_params", metrics)
        self.assertIn("deep_nesting", metrics)
        long_f = [f for f in findings if f["metric"] == "long_functions"][0]
        self.assertGreater(long_f["value"], 300)
        params_f = [f for f in findings if f["metric"] == "many_params"][0]
        self.assertEqual(params_f["value"], 9)
        nest_f = [f for f in findings if f["metric"] == "deep_nesting"][0]
        self.assertGreater(nest_f["value"], 5)

    def test_file_length_metric(self) -> None:
        text = "".join("int x;\n" for _ in range(1505))
        findings = self.m.analyze_changed("src/core/demo.cpp", text, {1})
        self.assertTrue(any(f["metric"] == "large_files" and f["value"] == 1505 for f in findings))

    def test_baseline_is_monotonic(self) -> None:
        old = {"totals": {"magic_numbers": 10}, "directories": {}, "files": {}}
        raised = {"totals": {"magic_numbers": 11}, "directories": {}, "files": {}}
        lowered = {"totals": {"magic_numbers": 9}, "directories": {}, "files": {}}
        self.assertTrue(self.m.compare_baseline(old, raised))
        self.assertEqual(self.m.compare_baseline(old, lowered), [])

    def test_baseline_update_refuses_increase(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp) / "baseline.json"
            base.write_text(json.dumps({"totals": {}, "directories": {}, "files": {}}), encoding="utf-8")
            proc = subprocess.run(
                [sys.executable, str(SCRIPT), "--update-baseline", "--baseline", str(base)],
                cwd=ROOT,
                capture_output=True,
                text=True,
                check=False,
            )
        self.assertEqual(proc.returncode, 1, proc.stderr)
        self.assertIn("refusing to raise", proc.stderr)

    def test_scale_constants_and_strong_units_exist(self) -> None:
        header = (ROOT / "src" / "core" / "scale_constants.hh").read_text(encoding="utf-8")
        for needle in (
            "namespace aura::scale",
            "class ByteCount",
            "class PageCount",
            "kOneSecond",
            "kPollInterval",
            "checked_capacity",
            "template <std::integral T>",
        ):
            self.assertIn(needle, header)

    def test_soft_mode_does_not_block(self) -> None:
        proc = subprocess.run(
            [sys.executable, str(SCRIPT), "--soft"],
            cwd=ROOT,
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("clean-code", proc.stdout)


if __name__ == "__main__":
    unittest.main()
