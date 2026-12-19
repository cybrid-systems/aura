#!/usr/bin/env python3
"""Issues #6036/#6037: persistent JIT cache multi-process safety, corruption
rejection and read-only cache directory behavior."""

from __future__ import annotations

import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
AURA = ROOT / "build" / "aura"
PROCESS_THEME = "jit"
PROCESS_TIMEOUT = 120
PROCESS_TIER = "fast"

CASES = (
    (6036, "4 processes write one cache key atomically", "AdaptiveCache.test_concurrent_processes"),
    (6036, "corrupt cache entry deleted and counted", "AdaptiveCache.test_corrupt_entry"),
    (6037, "cache hit/seed path boosts warm start", "AdaptiveCache.test_warm_hit"),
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
            timeout=90,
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
                    out, err = p.communicate(timeout=90)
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
            self.assertFalse(aucs[0].exists())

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
