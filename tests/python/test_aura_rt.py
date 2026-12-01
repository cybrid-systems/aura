#!/usr/bin/env python3
"""#5553: libaura_rt builds as C17 under gcc and clang, including ASan/UBSan."""

from __future__ import annotations

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
RT = ROOT / "lib" / "rt"
HARNESS = ROOT / "tests" / "rt" / "test_aura_rt.c"


def _sources() -> list[str]:
    return sorted(str(path) for path in RT.glob("*.c")) + [str(HARNESS)]


class AuraRt(unittest.TestCase):
    def test_sources_do_not_mention_jit_or_weak(self) -> None:
        for path in list(RT.glob("*.c")) + list(RT.glob("*.h")):
            text = path.read_text(encoding="utf-8")
            self.assertNotIn("aura_jit_", text, path.name)
            self.assertNotIn("__attribute__((weak))", text, path.name)

    def test_compiles_and_runs(self) -> None:
        compilers = [shutil.which("gcc"), shutil.which("clang")]
        self.assertTrue(all(compilers))
        variants = [
            [],
            ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"],
        ]
        for compiler in compilers:
            assert compiler is not None
            for extra in variants:
                with tempfile.TemporaryDirectory(prefix="aura-rt-") as td:
                    binary = str(Path(td) / "aura_rt_test")
                    cmd = [
                        compiler,
                        "-std=c17",
                        "-pedantic",
                        "-Wall",
                        "-Werror",
                        "-I",
                        str(RT),
                        *extra,
                        *_sources(),
                        "-lm",
                        "-o",
                        binary,
                    ]
                    built = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
                    self.assertEqual(built.returncode, 0, f"{compiler} {extra}: {built.stderr[-800:]}")
                    ran = subprocess.run([binary], capture_output=True, text=True, timeout=30)
                    self.assertEqual(ran.returncode, 0, f"{compiler} {extra}: {ran.stderr[-800:]}")
                    self.assertIn("ok", ran.stdout)


if __name__ == "__main__":
    unittest.main()
