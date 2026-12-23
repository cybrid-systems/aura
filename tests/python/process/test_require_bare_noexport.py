"""Process checks: bare (require "lib/x") of modules without an export list.

The case table is the runner contract. Issue numbers stay in the rows,
so this banner names no issue.
"""

from __future__ import annotations

import os
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

import wait_utils

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tests" / "python"))

from _aura_harness import AURA_BIN  # noqa: E402

PROCESS_THEME = "module loading"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 180
CASES = (
    (
        5822,
        "a bare require of an export-less module DAG binds about as many names as all:",
        "BareRequireNoExport.test_bind_count_stays_linear",
    ),
    (
        5822,
        "a bare require of an export-less module DAG loads about as fast as all:",
        "BareRequireNoExport.test_load_time_matches_all",
    ),
    (
        5822,
        "re-exported names are not re-prefixed; own names still are",
        "BareRequireNoExport.test_reexports_keep_their_names",
    ),
)

# The ten-module DAG from the report: name -> (define count, requires).
MODS = {
    "a": (18, []),
    "b": (5, []),
    "c": (31, ["std/list", "a"]),
    "d": (11, ["c"]),
    "e": (28, ["std/list", "std/string", "c", "a"]),
    "f": (24, ["std/list", "std/string", "a", "b", "c", "d", "e"]),
    "g": (12, ["std/list", "a", "c", "d", "e", "f"]),
    "h": (21, ["std/list", "a", "c", "d", "e", "f", "g"]),
    "i": (9, ["std/list", "a", "c", "d", "e", "f", "h"]),
    "j": (6, []),
}


def write_variant(root: Path, use_all: bool, use_export: bool) -> Path:
    (root / "lib").mkdir(parents=True, exist_ok=True)
    for name, (count, reqs) in MODS.items():
        lines = []
        for req in reqs:
            path = req if req.startswith("std/") else f"lib/{req}"
            lines.append(f'(require "{path}" all:)' if use_all else f'(require "{path}")')
        names = [f"{name}-f{i}" for i in range(count)]
        lines += [f"(define ({fn} x) (+ x {i}))" for i, fn in enumerate(names)]
        if use_export:
            lines.append("(export " + " ".join(names) + ")")
        (root / "lib" / f"{name}.aura").write_text("\n".join(lines) + "\n", encoding="utf-8")
    req = '(require "lib/h" all:)' if use_all else '(require "lib/h")'
    (root / "main.aura").write_text(req + "\n(display (h-f0 1))\n(newline)\n", encoding="utf-8")
    return root


def run(root: Path, source: str | None = None, timing: bool = False) -> subprocess.CompletedProcess[str]:
    env = dict(os.environ, AURA_SANDBOX="off")
    env.pop("AURA_MOD_TIMING", None)
    if timing:
        env["AURA_MOD_TIMING"] = "1"
    target = root / "main.aura"
    if source is not None:
        target = root / "probe.aura"
        target.write_text(source, encoding="utf-8")
    return subprocess.run(
        [str(AURA_BIN), "--quiet", str(target)],
        cwd=root,
        capture_output=True,
        text=True,
        env=env,
        timeout=wait_utils.scaled_timeout(120),
    )


def total_binds(proc: subprocess.CompletedProcess[str]) -> int:
    total = 0
    for line in proc.stderr.splitlines():
        if line.startswith("[inj-timing]") and " binds=" in line:
            total += int(line.split(" binds=")[1].split()[0])
    return total


class BareRequireNoExport(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.bare = write_variant(self.root / "bare", use_all=False, use_export=False)
        self.all = write_variant(self.root / "all", use_all=True, use_export=False)

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def test_bind_count_stays_linear(self) -> None:
        bare = run(self.bare, timing=True)
        every = run(self.all, timing=True)
        self.assertEqual(bare.returncode, 0, bare.stderr[-2000:])
        self.assertEqual(every.returncode, 0, every.stderr[-2000:])
        self.assertEqual(bare.stdout, "1\n")
        self.assertEqual(every.stdout, "1\n")
        b, a = total_binds(bare), total_binds(every)
        self.assertGreater(a, 0, every.stderr[-2000:])
        # Prefixing a module's own names at most doubles them; before the
        # fix the re-prefixed imports grew ~2x per DAG level (>40x here).
        self.assertLessEqual(b, 3 * a, f"bare binds={b} all binds={a}")

    def test_load_time_matches_all(self) -> None:
        def best(root: Path) -> float:
            times = []
            for _ in range(3):
                start = time.monotonic()
                done = run(root)
                times.append(time.monotonic() - start)
                self.assertEqual(done.returncode, 0, done.stderr[-2000:])
            return min(times)

        bare, every = best(self.bare), best(self.all)
        # Generous: the report measured 14.6 s against 0.31 s.
        self.assertLess(bare, 5 * every + 0.5, f"bare={bare:.3f}s all={every:.3f}s")

    def test_reexports_keep_their_names(self) -> None:
        probe = """(require "lib/d")
(display (d:d-f1 1)) (newline)
(display (c:c-f1 1)) (newline)
(display (a:a-f1 1)) (newline)
(display (guard (e (#t 'unbound)) (d:c:c-f1 1))) (newline)
(display (guard (e (#t 'unbound)) (d:c:a:a-f1 1))) (newline)
"""
        done = run(self.bare, probe)
        self.assertEqual(done.returncode, 0, done.stderr[-2000:])
        self.assertEqual(done.stdout, "2\n2\n2\nunbound\nunbound\n")


if __name__ == "__main__":
    unittest.main()
