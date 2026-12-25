#!/usr/bin/env python3
"""v0.3.16 output-key migration completion test (#6150 / #6208).

The historical schema-NNNN / issue-NNNN keys were removed from outputs after
external consumers migrated.  Sources emit semantic keys only; the decoder no
longer falls back to numeric keys; tests/scripts/docs/lib reference semantic
keys.
"""

from __future__ import annotations

import json
import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
MAPPING = ROOT / "scripts" / "coverage" / "compat_output_keys.json"
DOC = ROOT / "docs" / "output-key-migration.md"
DECODE = ROOT / "src" / "compiler" / "query_result_decode.hh"
OLD_LITERAL_RE = re.compile(r'"(?:schema|issue)-\d{3,4}"')
OLD_TOKEN_RE = re.compile(r"(?<![A-Za-z0-9_-])((?:schema|issue)-\d{3,4})(?![A-Za-z0-9_-])")


def source_corpus() -> str:
    out: list[str] = []
    exts = {".cpp", ".hh", ".hpp", ".h", ".ixx", ".inc"}
    for path in (ROOT / "src").rglob("*"):
        if path.suffix in exts and path.is_file():
            out.append(path.read_text(encoding="utf-8", errors="ignore"))
    return "\n".join(out)


class TestOutputKeyMigrationCompleted(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.mapping: dict[str, str] = json.loads(MAPPING.read_text(encoding="utf-8"))

    def test_mapping_is_complete_unique_and_semantic(self) -> None:
        self.assertGreaterEqual(len(self.mapping), 1651)
        self.assertEqual(len(set(self.mapping.values())), len(self.mapping))
        for old, new in self.mapping.items():
            self.assertRegex(old, r"^(?:schema|issue)-\d{3,4}$")
            self.assertNotRegex(new, r"(?<![A-Za-z0-9])[0-9]{3,4}(?![A-Za-z0-9])")
            self.assertRegex(new, r"^(?:schema|signature)-[a-z0-9-]+$")

    def test_sources_emit_semantic_keys_only(self) -> None:
        corpus = source_corpus()
        self.assertEqual(OLD_LITERAL_RE.findall(corpus), [])
        for old in ("schema-2011", "issue-2935", "schema-3243", "schema-6025", "issue-3243"):
            new = self.mapping[old]
            self.assertIn(f'"{new}"', corpus, new)
            self.assertNotIn(f'"{old}"', corpus, old)

    def test_decoder_accepts_semantic_only(self) -> None:
        text = DECODE.read_text(encoding="utf-8")
        self.assertEqual(OLD_LITERAL_RE.findall(text), [])
        for old in ("schema-2933", "schema-3137"):
            self.assertIn(f'"{self.mapping[old]}"', text, old)

    def test_consumers_reference_semantic_keys(self) -> None:
        exts = {".cpp", ".hh", ".hpp", ".h", ".py", ".json", ".aura", ".aura-type", ".inc", ".md", ".sh", ".txt"}
        skip = {
            "scripts/coverage/compat_output_keys.json",
            "scripts/coverage/consolidation_map.json",
            "docs/output-key-migration.md",
            "tests/python/test_output_key_compat.py",
        }
        leftovers: list[tuple[str, str]] = []
        for root in ("tests", "scripts", "docs", "lib"):
            for path in (ROOT / root).rglob("*"):
                if not path.is_file() or path.suffix not in exts or "__pycache__" in path.parts:
                    continue
                rel = path.relative_to(ROOT).as_posix()
                if rel in skip:
                    continue
                text = path.read_text(encoding="utf-8", errors="ignore")
                for match in OLD_TOKEN_RE.finditer(text):
                    if match.group(1) in self.mapping:
                        leftovers.append((rel, match.group(1)))
        self.assertEqual(leftovers[:20], [])

    def test_deprecation_doc_and_status(self) -> None:
        text = DOC.read_text(encoding="utf-8")
        self.assertIn("v0.3.16", text)
        self.assertIn("completed", text.lower())
        self.assertIn("query_result_decode.hh", text)
        self.assertIn("removed", text)
        self.assertNotIn("old deprecated, dual-write", text)
        sample = next(iter(self.mapping))
        self.assertIn(f"| `{sample}` | `{self.mapping[sample]}` |", text)


if __name__ == "__main__":
    unittest.main()
