#!/usr/bin/env python3
"""Process smoke for the Issue #5572 benchmark faces.

The full comparison lives in tests/bench/aot_c_faces.py. This theme runs
one short kernel to prove the CI command, the generic/specialized AOT-C
translation units, and both hand-written C references are wired.
"""

from __future__ import annotations

import contextlib
import io
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tests" / "bench"))

import aot_c_faces  # noqa: E402

PROCESS_THEME = "spec-compare"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 600
PARTS = ()
CASES = (
    (
        5572,
        "test_short_benchmark_covers_all_faces",
        "SpecCompareSmoke.test_short_benchmark_covers_all_faces",
    ),
)


class SpecCompareSmoke(unittest.TestCase):
    def test_short_benchmark_covers_all_faces(self) -> None:
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            rc = aot_c_faces.main(
                [
                    "--only",
                    "fixnum-loop",
                    "--rounds",
                    "1",
                    "--draws",
                    "100",
                    "--skip-catalog",
                ]
            )
        out = buf.getvalue()
        self.assertEqual(rc, 0, out[-3000:])
        for face in ("aot-generic", "aot-gcc-ext", "c-gcc", "c-clang"):
            self.assertIn(face, out)
        self.assertNotIn("failed workloads", out)


if __name__ == "__main__":
    unittest.main()
