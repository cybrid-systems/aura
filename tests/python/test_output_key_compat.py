#!/usr/bin/env python3
"""Self-test for the v0.3.14 output-key dual-write transition (#6150)."""

from __future__ import annotations

import json
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
MAPPING = ROOT / "scripts" / "coverage" / "compat_output_keys.json"
DOC = ROOT / "docs" / "output-key-migration.md"
DECODE = ROOT / "src" / "compiler" / "query_result_decode.hh"


class TestOutputKeyDualWrite(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.mapping: dict[str, str] = json.loads(MAPPING.read_text(encoding="utf-8"))

    def test_mapping_is_complete_unique_and_semantic(self) -> None:
        self.assertGreaterEqual(len(self.mapping), 1500)
        self.assertEqual(len(set(self.mapping.values())), len(self.mapping))
        for old, new in self.mapping.items():
            self.assertRegex(old, r"^(?:schema|issue)-\d{3,4}$")
            self.assertNotRegex(new, r"(?<![A-Za-z0-9])[0-9]{3,4}(?![A-Za-z0-9])")
            self.assertRegex(new, r"^(?:schema|signature)-[a-z0-9-]+$")

    def test_sources_emit_old_and_new_keys(self) -> None:
        corpus = "\n".join(
            p.read_text(encoding="utf-8", errors="ignore")
            for p in (ROOT / "src" / "compiler").glob("evaluator_primitives_*.cpp")
        )
        for old in ("schema-2011", "issue-2935", "schema-3243", "issue-3243"):
            new = self.mapping[old]
            self.assertIn(f'"{old}"', corpus, old)
            self.assertIn(f'"{new}"', corpus, new)

    def test_consumer_accepts_new_key_then_old(self) -> None:
        text = DECODE.read_text(encoding="utf-8")
        old = "schema-2933"
        new = self.mapping[old]
        self.assertIn(f'"{new}"', text)
        self.assertIn(f'"{old}"', text)
        self.assertLess(text.find(new), text.find(old))

    def test_deprecation_doc_and_schedule(self) -> None:
        text = DOC.read_text(encoding="utf-8")
        self.assertIn("v0.3.16", text)
        self.assertIn("dual-write", text)
        self.assertIn("query_result_decode.hh", text)
        sample = next(iter(self.mapping))
        self.assertIn(f"| `{sample}` | `{self.mapping[sample]}` |", text)


if __name__ == "__main__":
    unittest.main()
