#!/usr/bin/env python3
"""Positive/negative tests for the changed-lines issue-identifier gate (#6143)."""

from __future__ import annotations

import importlib.util
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "scripts" / "tools" / "check_issue_numbered_identifiers.py"


def _load():
    spec = importlib.util.spec_from_file_location("check_issue_numbered_identifiers", SCRIPT)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class TestIdentifierScan(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.m = _load()

    def test_cpp_numbered_identifier_is_flagged(self) -> None:
        text = (
            "// is_reachable_from_root_6122 in a comment is fine\n"
            "bool is_reachable_from_root_6122() { return true; }\n"
            'const char* s = "foo_6122";\n'
            "int g_2310_force_deopt_fallback_total = 0;\n"
        )
        found = self.m.scan_text("src/compiler/demo.cpp", text)
        names = {name for _, name in found}
        self.assertIn("is_reachable_from_root_6122", names)
        self.assertIn("g_2310_force_deopt_fallback_total", names)
        self.assertNotIn("foo_6122", names)

    def test_cpp_whitelist_is_allowed(self) -> None:
        text = "int fe_reduce_256(int x) { return x; }\nint steal_score_bucket_100_149 = 0;\n"
        found = self.m.scan_text("src/core/demo.cc", text)
        self.assertEqual(found, [])

    def test_only_changed_lines_are_checked(self) -> None:
        text = "int old_name_6122 = 0;\nint clean_name = 1;\n"
        self.assertEqual(self.m.scan_text("src/core/demo.cpp", text, {2}), [])
        found = self.m.scan_text("src/core/demo.cpp", text, {1})
        self.assertEqual(found, [(1, "old_name_6122")])

    def test_ctest_and_cmake_function_names(self) -> None:
        text = (
            "add_test(NAME test_bus_peer_burst_env_5469 COMMAND aura)\n"
            "function(aura_issue_3095_run)\n"
            "add_test(NAME clean_domain_test COMMAND aura)\n"
        )
        found = self.m.scan_text("tests/CMakeLists.txt", text)
        names = {name for _, name in found}
        self.assertIn("test_bus_peer_burst_env_5469", names)
        self.assertIn("aura_issue_3095_run", names)
        self.assertNotIn("clean_domain_test", names)

    def test_python_def_and_identifiers(self) -> None:
        text = (
            "# test_4855_in_comment is fine\n"
            "def test_5933_typed_boundaries():\n"
            "    s = 'test_4855_inside_string'\n"
            "    return s\n"
        )
        found = self.m.scan_text("tests/python/demo.py", text)
        self.assertEqual(found, [(2, "test_5933_typed_boundaries")])

    def test_aura_define_and_test_file(self) -> None:
        text = (
            '(test-file "clean_suite.aura")\n'
            '(hash "issue" 6122)\n'
            "(define (wh-sort-routes-6022 x) x)\n"
            '(test-file "old_5724_name.aura")\n'
        )
        found = self.m.scan_text("tests/suite/demo.aura", text)
        names = {name for _, name in found}
        self.assertIn("wh-sort-routes-6022", names)
        self.assertTrue(any("old_5724_name.aura" in n for n in names))
        self.assertFalse(any("hash" in n for n in names))

    def test_untracked_worktree_file_is_scanned(self) -> None:
        rel = "tests/compiler/clean_identifier_probe.cpp"
        path = ROOT / rel
        self.assertFalse(path.exists())
        try:
            path.write_text("int probe_6122 = 0;\n", encoding="utf-8")
            paths = self.m.collect_changed_lines("gate")
            self.assertIn(rel, paths)
            findings = self.m.scan_worktree({rel: None})
            self.assertIn((rel, 1, "probe_6122"), findings)
        finally:
            path.unlink(missing_ok=True)

    def test_camelcase_and_letter_attached_issue_numbers_blocked(self) -> None:
        text = (
            "struct TwMetaSlot5066 {};\n"
            "struct FbHotState5838 {};\n"
            "int c4089 = 0;\n"
            "int ac4388_sentinel_a_ = 0;\n"
            "int kUsage5400 = 0;\n"
        )
        found = self.m.scan_text("src/compiler/demo.cpp", text)
        names = {name for _, name in found}
        for bad in ("TwMetaSlot5066", "FbHotState5838", "c4089", "ac4388_sentinel_a_", "kUsage5400"):
            self.assertIn(bad, names)

    def test_hex_literals_and_non_issue_numbers_allowed(self) -> None:
        text = (
            "constexpr unsigned kMask = 0x5066u;\n"
            "constexpr unsigned long long kHash = 0x106aa070ULL;\n"
            "int buf4096 = 0;\n"
            "int pow2523 = 0;\n"
            "int register_eval_p104 = 0;\n"
            "int iso8601_fmt = 0;\n"
        )
        found = self.m.scan_text("src/compiler/demo.cpp", text)
        self.assertEqual(found, [])


if __name__ == "__main__":
    unittest.main()
