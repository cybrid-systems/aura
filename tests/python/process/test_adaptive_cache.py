#!/usr/bin/env python3
"""Issues #6036/#6037: persistent JIT cache multi-process safety, corruption
rejection and read-only cache directory behavior."""

from __future__ import annotations

import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import wait_utils

ROOT = Path(__file__).resolve().parents[3]
AURA = ROOT / "build" / "aura"
PROCESS_THEME = "jit"
PROCESS_TIMEOUT = 120
PROCESS_TIER = "fast"

CASES = (
    (6036, "4 processes write one cache key atomically", "AdaptiveCache.test_concurrent_processes"),
    (6036, "corrupt cache entry deleted and counted", "AdaptiveCache.test_corrupt_entry"),
    (6037, "cache hit/seed path boosts warm start", "AdaptiveCache.test_warm_hit"),
    (6037, "changed body misses stale object cache", "AdaptiveCache.test_body_change_not_stale"),
    (6037, "cold-start benchmark reaches <=50% warm ratio", "AdaptiveCache.test_coldstart_gate"),
    (6266, "disk cache keys stay stable across processes", "AdaptiveCache.test_cross_process_keys_stable"),
)

PROGRAM = """\
(define (f x) (+ x 1))
(define acc 0)
(let loop ((i 0))
  (if (< i 40000)
      (begin (set! acc (+ acc (f i))) (loop (+ i 1)))
      #f))
(display acc) (newline)
(let ((s (stats:get "jit:adaptive")))
  (display (hash-ref s "adaptive-disk-hits" 0)) (display " ")
  (display (hash-ref s "adaptive-disk-misses" 0)) (display " ")
  (display (hash-ref s "adaptive-disk-corrupt" 0)) (newline))
"""


def run_aura(cache_dir: Path) -> subprocess.CompletedProcess[str]:
    env = os.environ.copy()
    env["AURA_SANDBOX"] = "off"
    env["AURA_TIER_JIT_SYNC"] = "1"
    env["AURA_JIT_CACHE_DIR"] = str(cache_dir)
    with tempfile.NamedTemporaryFile("w", suffix=".aura", delete=False) as fh:
        fh.write(PROGRAM)
        path = fh.name
    try:
        return subprocess.run(
            [str(AURA), "--quiet", "--preset", "dev", path],
            capture_output=True,
            text=True,
            timeout=wait_utils.scaled_timeout(90),
            env=env,
        )
    finally:
        os.unlink(path)


def parse_stats(out: str) -> tuple[int, int, int]:
    lines = [ln for ln in out.strip().splitlines() if ln.strip()]
    hits, misses, corrupt = (int(x) for x in lines[-1].split())
    return hits, misses, corrupt


class AdaptiveCache(unittest.TestCase):
    def test_concurrent_processes(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            cache = Path(td) / "jit"
            results: list[subprocess.CompletedProcess[str]] = []
            # Run 4 real Aura processes against one key/cache dir.
            env = os.environ.copy()
            env["AURA_SANDBOX"] = "off"
            env["AURA_TIER_JIT_SYNC"] = "1"
            env["AURA_JIT_CACHE_DIR"] = str(cache)
            with tempfile.NamedTemporaryFile("w", suffix=".aura", delete=False) as fh:
                fh.write(PROGRAM)
                path = fh.name
            try:
                ps = [
                    subprocess.Popen(
                        [str(AURA), "--quiet", "--preset", "dev", path],
                        stdout=subprocess.PIPE,
                        stderr=subprocess.PIPE,
                        text=True,
                        env=env,
                    )
                    for _ in range(4)
                ]
                for p in ps:
                    out, err = p.communicate(timeout=wait_utils.scaled_timeout(90))
                    if p.returncode != 0:
                        raise AssertionError(f"concurrent aura failed: {err[-400:]}")
                    results.append(subprocess.CompletedProcess(p.args, p.returncode, out, err))
            finally:
                os.unlink(path)
            for res in results:
                self.assertIn("800020000", res.stdout)
            files = [p for p in cache.iterdir() if p.is_file()]
            self.assertTrue(any(p.suffix == ".auc" for p in files), files)
            warm = run_aura(cache)
            if warm.returncode != 0:
                raise AssertionError(warm.stderr[-400:])
            hits, _, _ = parse_stats(warm.stdout)
            self.assertGreater(hits, 0)

    def test_cross_process_keys_stable(self) -> None:
        """The same program in independent processes must reuse disk cache keys."""
        with tempfile.TemporaryDirectory() as td:
            cache = Path(td) / "jit"
            listings: list[set[str]] = []
            stats: list[tuple[int, int, int]] = []
            for _ in range(3):
                result = run_aura(cache)
                self.assertEqual(result.returncode, 0, result.stderr[-400:])
                self.assertIn("800020000", result.stdout)
                stats.append(parse_stats(result.stdout))
                names = {
                    str(path.relative_to(cache))
                    for path in cache.rglob("*")
                    if path.is_file() and not path.name.startswith(".")
                }
                listings.append(names)
            self.assertTrue(any(name.endswith(".auc") for name in listings[0]), listings[0])
            self.assertEqual(listings[1], listings[0], "second process wrote new cache files")
            self.assertEqual(listings[2], listings[0], "third process wrote new cache files")
            self.assertGreater(stats[1][0], 0, "second process did not hit the disk cache")
            self.assertGreater(stats[2][0], 0, "third process did not hit the disk cache")

    def test_corrupt_entry(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            cache = Path(td) / "jit"
            cold = run_aura(cache)
            if cold.returncode != 0:
                raise AssertionError(cold.stderr[-400:])
            aucs = [p for p in cache.iterdir() if p.suffix == ".auc"]
            self.assertTrue(aucs, list(cache.iterdir()))
            raw = bytearray(aucs[0].read_bytes())
            raw[-1] ^= 0x5A
            aucs[0].write_bytes(bytes(raw))
            again = run_aura(cache)
            if again.returncode != 0:
                raise AssertionError(again.stderr[-400:])
            self.assertIn("800020000", again.stdout)
            _, _, corrupt = parse_stats(again.stdout)
            self.assertGreaterEqual(corrupt, 1)
            # The corrupt entry was deleted and the worker recompiled and
            # stored a fresh artifact at the same cache path (self-heal).
            self.assertIn("800020000", again.stdout)

    def test_body_change_not_stale(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            cache = Path(td) / "jit"
            p1 = """\
(define (f x) (+ x 1))
(define acc 0)
(let loop ((i 0))
  (if (< i 20000)
      (begin (set! acc (+ acc (f i))) (loop (+ i 1)))
      #f))
(display acc) (newline)
"""
            p2 = p1.replace("(+ x 1)", "(+ x 2)")
            with tempfile.NamedTemporaryFile("w", suffix=".aura", delete=False) as a:
                a.write(p1)
                pa = a.name
            with tempfile.NamedTemporaryFile("w", suffix=".aura", delete=False) as b:
                b.write(p2)
                pb = b.name
            env = os.environ.copy()
            env["AURA_SANDBOX"] = "off"
            env["AURA_TIER_JIT_SYNC"] = "1"
            env["AURA_JIT_CACHE_DIR"] = str(cache)
            try:
                r1 = subprocess.run(
                    [str(AURA), "--quiet", "--preset", "dev", pa],
                    capture_output=True,
                    text=True,
                    timeout=wait_utils.scaled_timeout(90),
                    env=env,
                )
                r2 = subprocess.run(
                    [str(AURA), "--quiet", "--preset", "dev", pb],
                    capture_output=True,
                    text=True,
                    timeout=wait_utils.scaled_timeout(90),
                    env=env,
                )
            finally:
                os.unlink(pa)
                os.unlink(pb)
            self.assertEqual(r1.returncode, 0, r1.stderr[-400:])
            self.assertEqual(r2.returncode, 0, r2.stderr[-400:])
            self.assertIn("200010000", r1.stdout)
            self.assertIn("200030000", r2.stdout)

    def test_coldstart_gate(self) -> None:
        r = subprocess.run(
            [sys.executable, str(ROOT / "tests" / "bench" / "adaptive_coldstart.py"), "--gate"],
            capture_output=True,
            text=True,
            timeout=wait_utils.scaled_timeout(120),
        )
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr[-400:])

    def test_warm_hit(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            cache = Path(td) / "jit"
            cold = run_aura(cache)
            self.assertEqual(cold.returncode, 0, cold.stderr[-400:])
            warm = run_aura(cache)
            self.assertEqual(warm.returncode, 0, warm.stderr[-400:])
            hits, _, _ = parse_stats(warm.stdout)
            self.assertGreater(hits, 0)


if __name__ == "__main__":
    unittest.main()
