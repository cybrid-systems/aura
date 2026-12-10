#!/usr/bin/env python3
"""#5552: the AOT-C coverage table matches the primitive inventory.

A name with no rule is unclassified, which is what makes a new primitive
fail the generator instead of landing as a silent default.
"""

from __future__ import annotations

import importlib.util
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "scripts" / "coverage" / "checks" / "gen_aot_c_coverage.py"


def _load():
    spec = importlib.util.spec_from_file_location("gen_aot_c_coverage", SCRIPT)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class AotCCoverage(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.mod = _load()
        cls.inventory = cls.mod.load_inventory()
        cls.document, cls.missing = cls.mod.build(cls.inventory)

    def test_every_inventory_name_is_classified(self):
        self.assertEqual(self.missing, [])
        # Review 2026-12-10: the total is the inventory's, not a literal — a
        # retired primitive (orch:reset-metrics) legitimately changes it.
        self.assertEqual(self.document["count"], len(self.inventory["names"]))
        self.assertEqual(self.document["count"], self.inventory["count"])

    def test_categories_match_the_inventory_header(self):
        # Same rule for the buckets: compare against the inventory header so a
        # retirement does not need a second edit in the test.
        self.assertEqual(
            self.document["inventory_categories"],
            self.inventory["categories"],
        )
        self.assertEqual(
            self.document["classified_categories"],
            self.document["inventory_categories"],
        )
        self.assertEqual(self.mod.alignment_problems(self.inventory, self.document), [])

    def test_native_rows_name_a_diff_program(self):
        self.assertEqual(self.mod.diff_problems(self.document), [])
        native = [row for row in self.document["entries"] if row["class"] == "native"]
        self.assertGreater(len(native), 0)

    def test_new_primitive_has_no_class(self):
        self.assertIsNone(self.mod.classify("brand-new-prim"))

    def test_progress_covers_batches_and_categories(self):
        progress = self.document["progress"]
        self.assertEqual(sum(progress["by_class"].values()), self.document["count"])
        self.assertEqual(
            set(progress["by_nontarget"]),
            set(self.mod.NON_TARGET_CATEGORIES),
        )
        for batch in ("B1", "B2", "B3", "B4", "B5", "B6"):
            self.assertIn(batch, progress["by_batch"])

    def test_prefix_rules_keep_classify_order(self):
        rules = self.document["prefix_rules"]
        llm = next(rule for rule in rules if rule["prefix"] == "llm:")
        self.assertEqual(llm["class"], "reject-nontarget")
        self.assertEqual(llm["category"], "llm")
        pool_at = next(index for index, rule in enumerate(rules) if rule["prefix"] == "string-pool:")
        string_at = next(index for index, rule in enumerate(rules) if rule["prefix"] == "string")
        self.assertLess(pool_at, string_at)
        self.assertEqual(rules[pool_at]["batch"], "host")


if __name__ == "__main__":
    unittest.main()
