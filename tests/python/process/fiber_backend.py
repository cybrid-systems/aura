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

import wait_utils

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

SLEEP_POLL_SRC = """
(fiber:spawn (lambda () (let loop () (fiber:sleep 1) (loop))))
(fiber:sleep 3800)
(display "DONE") (newline)
"""

PREEMPT_SRC = """
(define stop #f)
(define spin (fiber:spawn (lambda () (let loop () (if stop 0 (loop))))))
(fiber:sleep 10)
(define t0 (monotonic-ms))
(define v (fiber:join (fiber:spawn (lambda () 42))))
(set! stop #t)
(display v) (display " ") (display (- (monotonic-ms) t0)) (newline)
"""

PRESET_PROD_QUERY_SRC = """
(display (query :fiber-backend))
(newline)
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


class FiberBackendTests(unittest.TestCase):
    def _run_file(self, src: str, flags: list[str]) -> subprocess.CompletedProcess[str]:
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "svc.aura"
            path.write_text(src)
            return subprocess.run(
                [str(AURA_BIN), *flags, str(path)],
                capture_output=True,
                text=True,
                timeout=wait_utils.scaled_timeout(120),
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
                    wait_utils.pause_for(0.02)
            finally:
                try:
                    out, err = proc.communicate(timeout=wait_utils.scaled_timeout(120))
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

    def test_cpu_bound_fiber_preempted_for_short_fiber(self) -> None:
        # Issue #6019: a CPU-bound scheduler fiber must yield so an offload/
        # short completion fiber on the same worker is not starved.
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "preempt.aura"
            path.write_text(PREEMPT_SRC)
            try:
                r = subprocess.run(
                    [str(AURA_BIN), "--fiber-backend=scheduler", "--worker-threads=1", str(path)],
                    capture_output=True,
                    text=True,
                    timeout=wait_utils.scaled_timeout(10),
                    env=_env(),
                )
            except subprocess.TimeoutExpired as exc:
                self.fail(f"CPU-bound fiber starved short fiber: {exc}")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        lines = [ln for ln in r.stdout.splitlines() if ln.strip()]
        self.assertTrue(lines and lines[-1].startswith("42 "), r.stdout[-400:])
        waited_ms = int(lines[-1].split()[1])
        self.assertLess(waited_ms, 2000, f"short fiber waited {waited_ms}ms behind spin")

    def test_preset_prod_auto_selects_scheduler_backend(self) -> None:
        # Issue #6017: service preset uses the bounded M:N scheduler by
        # default; an explicit thread flag still wins.
        r = self._run_file(PRESET_PROD_QUERY_SRC, ["--preset", "prod"])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual(r.stdout.splitlines()[-1], "1")
        rt = self._run_file(PRESET_PROD_QUERY_SRC, ["--preset", "prod", "--fiber-backend=thread"])
        self.assertEqual(rt.returncode, 0, rt.stdout + rt.stderr)
        self.assertEqual(rt.stdout.splitlines()[-1], "2")

    def test_thread_backend_sleep_poll_idle_cpu_bounded(self) -> None:
        # Issue #6016: a thread-backend fiber polling (fiber:sleep 1) must
        # sleep on the OS thread instead of spinning in Fiber::yield or
        # sleep_for(0). Old busy-spin burned ~44-100% of a core here.
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "poll.aura"
            path.write_text(SLEEP_POLL_SRC)
            proc = subprocess.Popen(
                [str(AURA_BIN), "--fiber-backend=thread", str(path)],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                env=_env(),
            )
            try:
                wait_utils.pause_for(0.4)

                def _cpu_ticks() -> int:
                    fields = Path(f"/proc/{proc.pid}/stat").read_text().split()
                    return int(fields[13]) + int(fields[14])

                c1 = _cpu_ticks()
                t1 = time.monotonic()
                wait_utils.pause_for(3.0)
                c2 = _cpu_ticks()
                t2 = time.monotonic()
            finally:
                try:
                    out, err = proc.communicate(timeout=wait_utils.scaled_timeout(30))
                except subprocess.TimeoutExpired:
                    proc.kill()
                    out, err = proc.communicate()
            self.assertEqual(proc.returncode, 0, out + err)
            self.assertIn("DONE", out)
            hz = os.sysconf("SC_CLK_TCK")
            cpu_pct = ((c2 - c1) / hz) / max(t2 - t1, 1e-9) * 100.0
            # /proc/<pid>/stat is HZ-quantized: over the 3 s window one tick
            # is 0.33% of a core at HZ=100. Arm64 CI runners consistently
            # measure 8 ticks (2.67%), while the busy-spin regression this
            # guards against is ~44-100%. Keep ample headroom for one-tick
            # jitter without masking a spin (issue #6189).
            self.assertLess(
                cpu_pct,
                10.0,
                f"idle sleep-1 poll used {cpu_pct:.2f}% of a core (busy-spin regression is ~100%)",
            )


if __name__ == "__main__":
    unittest.main()
