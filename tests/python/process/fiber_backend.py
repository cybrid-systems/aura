"""Issue #5919: the file / `aura run` face can select scheduler fibers.

The thread backend creates one OS thread per fiber body; the scheduler
backend runs those bodies on a bounded worker pool. A server that accepts
one connection per fiber then keeps its thread count flat. The thread
backend can be bounded too: at `--fiber-threads` the spawn answers #f.
"""

from __future__ import annotations

import os
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tests" / "python"))

from _aura_harness import AURA_BIN  # noqa: E402

SERVICE_SRC = """
(define fs '())
(let loop ((i 0))
  (if (< i 64)
      (begin
        (set! fs (cons (fiber:spawn (lambda () (fiber:sleep 1500) i)) fs))
        (loop (+ i 1)))
      #f))
(fiber:sleep 1200)
(define sum 0)
(let loop ((xs fs))
  (if (null? xs) #f
      (begin (set! sum (+ sum (fiber:join (car xs)))) (loop (cdr xs)))))
(display sum) (newline)
"""

CAP_SRC = """
(define ok 0)
(let loop ((i 0))
  (if (< i 24)
      (begin
        (if (fiber:spawn (lambda () (fiber:sleep 800) 1))
            (set! ok (+ ok 1))
            #f)
        (loop (+ i 1)))
      #f))
(display ok) (newline)
(fiber:sleep 1000)
"""


def _env() -> dict[str, str]:
    env = os.environ.copy()
    env["AURA_SANDBOX"] = "off"
    env["AURA_PIPELINE_STRICT"] = "0"
    return env


def _threads(pid: int) -> int:
    try:
        for line in Path(f"/proc/{pid}/status").read_text().splitlines():
            if line.startswith("Threads:"):
                return int(line.split()[1])
    except OSError:
        return -1
    return -1


class FiberBackend5919(unittest.TestCase):
    def _run_file(self, src: str, flags: list[str]) -> subprocess.CompletedProcess[str]:
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "svc.aura"
            path.write_text(src)
            return subprocess.run(
                [str(AURA_BIN), *flags, str(path)],
                capture_output=True,
                text=True,
                timeout=120,
                env=_env(),
            )

    def _peak_threads(self, src: str, flags: list[str]) -> tuple[int, str]:
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "svc.aura"
            path.write_text(src)
            proc = subprocess.Popen(
                [str(AURA_BIN), *flags, str(path)],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                env=_env(),
            )
            peak = 0
            try:
                deadline = time.monotonic() + 10
                while time.monotonic() < deadline:
                    n = _threads(proc.pid)
                    if n > peak:
                        peak = n
                    if proc.poll() is not None:
                        break
                    time.sleep(0.02)
            finally:
                try:
                    out, err = proc.communicate(timeout=120)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    out, err = proc.communicate()
        return peak, out

    def test_scheduler_backend_keeps_threads_flat(self) -> None:
        peak, out = self._peak_threads(SERVICE_SRC, ["--fiber-backend=scheduler", "--worker-threads=2"])
        self.assertIn("2016", out)
        # main (IO loop) + 2 workers; the 64 bodies are fibers on those.
        self.assertGreaterEqual(peak, 3)
        self.assertLessEqual(peak, 10, f"64 fibers used {peak} threads")

    def test_thread_backend_uses_one_thread_per_fiber(self) -> None:
        peak, out = self._peak_threads(SERVICE_SRC, ["--fiber-backend=thread"])
        self.assertIn("2016", out)
        self.assertGreater(peak, 30, f"64 thread-fibers used only {peak} threads")

    def test_thread_cap_refuses_spawn_at_the_limit(self) -> None:
        r = self._run_file(CAP_SRC, ["--fiber-backend=thread", "--fiber-threads=6"])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual(r.stdout.splitlines()[0], "6")


if __name__ == "__main__":
    unittest.main()
