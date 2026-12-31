"""Regression for #5791: fiber bodies reclaim while the parent blocks in shell.

A blocking waitpid is not a safepoint. The parent never parked its plain
segment and never took the sweep fiber:join takes between 20 ms slices, so
four string-churn bodies stood down for the whole (shell "sleep 6") (3
collections, ~640 MB on this host). One body could not finish stop-the-world,
so its time stacked on the sleep (wall was sleep plus the body, not the max).

shell / command-output now park between slices and run a due sweep unparked.
Peak is VmHWM of the aura process. RUSAGE_CHILDREN does not reset and counts
the sleep child as well.

Rows:
  * shell and command-output still return the exit code and the captured bytes.
  * four bodies under shell sleep 6: several collections, VmHWM near the same
    run with no shell, and far below the no-collection footprint.
  * one body: wall stays near max(6 s, the body), not the sum.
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

PROCESS_THEME = "fiber-shell-reclaim"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 240
PROCESS_GATE = "memory"
CASES = (
    (
        5791,
        "test_shell_and_command_output_bytes",
        "TestFiberShellReclaim.test_shell_and_command_output_bytes",
    ),
    (
        5791,
        "test_bodies_reclaim_during_shell_wait",
        "TestFiberShellReclaim.test_bodies_reclaim_during_shell_wait",
    ),
)

# Same churn as tests/python/process/test_fiber_join_reclaim.py. shell sits
# between the spawns and the joins, which is the wait that used to stall.
_STEP = r"""(require "std/iter" all:)
(require "std/process" all:)
(define (step i) (let ((d #f) (s "")) (while (lambda () (not d)) (lambda () (set! s (string-append "x" (number->string i))) (set! d #t))) s))
(define (run n) (let loop ((i 0)) (if (< i n) (begin (step i) (loop (+ i 1))) i)))
"""

_FUNC = r"""(require "std/process" all:)
(display (shell "true")) (newline)
(display (shell "false")) (newline)
(display (command-output "printf hi")) (newline)
(display (command-output "printf 'a\nb\n'")) (newline)
"""


def _program(iterations: int, bodies: int, *, shell: bool) -> str:
    keys = " ".join(str(i) for i in range(1, bodies + 1))
    text = _STEP + f"(define fs (map (lambda (k) (fiber:spawn (lambda () (run {iterations})))) (list {keys})))\n"
    if shell:
        text += '(display (shell "sleep 6")) (newline)\n'
    text += "(display (map fiber:join fs)) (newline)\n"
    # Query the in-process pause counter instead of enabling AURA_GC_TRACE:
    # tracing every slice writes and flushes JSONL inside the STW window and
    # made the body wall time drift with runner filesystem latency.
    text += (
        '(display "GCCOUNT ") '
        '(display (hash-ref (engine:metrics "query:gc-pause-stats") "gc-pause-count" 0))\n'
        "(newline)\n"
    )
    return text


def _vm_hwm_kb(pid: int) -> int:
    try:
        text = Path(f"/proc/{pid}/status").read_text(encoding="utf-8")
    except OSError:
        return 0
    for line in text.splitlines():
        if line.startswith("VmHWM:"):
            return int(line.split()[1])
    return 0


def _run(src: str, timeout: float) -> dict[str, object]:
    with tempfile.TemporaryDirectory() as td:
        path = Path(td) / "prog.aura"
        path.write_text(src, encoding="utf-8")
        env = os.environ.copy()
        env["AURA_SANDBOX"] = "off"
        env["AURA_PIPELINE_STRICT"] = "0"
        env.pop("AURA_FIBER_PRIVATE_HEAP", None)
        # Keep both streams on files while the peak-RSS loop polls; a PIPE
        # with no concurrent reader can block a noisy child in write(2).
        out_path = Path(td) / "stdout.log"
        err_path = Path(td) / "stderr.log"
        started = time.perf_counter()
        with out_path.open("wb") as out_file, err_path.open("wb") as err_file:
            proc = subprocess.Popen(
                [str(AURA_BIN), "--grant", "exec", str(path)],
                env=env,
                stdout=out_file,
                stderr=err_file,
            )
            peak = 0
            try:
                while proc.poll() is None:
                    if time.perf_counter() - started > timeout:
                        proc.kill()
                        proc.wait(timeout=wait_utils.scaled_timeout(5))
                        raise AssertionError(f"timed out after {timeout:.0f}s")
                    peak = max(peak, _vm_hwm_kb(proc.pid))
                    wait_utils.pause_for(0.05)
                peak = max(peak, _vm_hwm_kb(proc.pid))
                proc.wait(timeout=wait_utils.scaled_timeout(10))
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.wait(timeout=wait_utils.scaled_timeout(5))
        wall = time.perf_counter() - started
        out = out_path.read_bytes()
        err = err_path.read_bytes()
    stdout = out.decode(errors="replace")
    stderr = err.decode(errors="replace")
    gc = 0
    for line in stdout.splitlines():
        if line.startswith("GCCOUNT "):
            gc = int(line.split()[1])
    return {
        "rc": proc.returncode,
        "wall": wall,
        "rss_kb": peak,
        "gc": gc,
        "out": stdout,
        "err": stderr,
    }


class TestFiberShellReclaim(unittest.TestCase):
    def test_shell_and_command_output_bytes(self) -> None:
        got = _run(_FUNC, timeout=wait_utils.scaled_timeout(30))
        self.assertEqual(got["rc"], 0, str(got["err"])[-800:])
        self.assertEqual(got["out"], "0\n1\nhi\na\nb\n")

    @staticmethod
    def _timing(join_run: dict[str, object], shell_run: dict[str, object]) -> tuple[bool, str]:
        body = float(join_run["wall"])
        limit = max(6.0, body) + 3.0
        ok = float(shell_run["wall"]) < limit and float(shell_run["wall"]) > 5.5
        return ok, (f"shell1 wall {shell_run['wall']:.3f}s vs max(6, body {body:.3f}s) + 3.0")

    def _assert_run(self, label: str, run: dict[str, object], expected: str) -> None:
        self.assertEqual(run["rc"], 0, f"{label} rc={run['rc']} {str(run['err'])[-400:]}")
        self.assertGreater(int(run["rss_kb"]), 0, label)
        self.assertIn(expected, str(run["out"]))

    def test_bodies_reclaim_during_shell_wait(self) -> None:
        join = _run(_program(50000, 4, shell=False), timeout=wait_utils.scaled_timeout(60))
        shell = _run(_program(50000, 4, shell=True), timeout=wait_utils.scaled_timeout(60))
        join1 = _run(_program(200000, 1, shell=False), timeout=wait_utils.scaled_timeout(60))
        shell1 = _run(_program(200000, 1, shell=True), timeout=wait_utils.scaled_timeout(60))
        print(
            "fiber-shell-reclaim "
            f"join wall={join['wall']:.3f}s rss_kb={join['rss_kb']} gc={join['gc']} "
            f"shell wall={shell['wall']:.3f}s rss_kb={shell['rss_kb']} gc={shell['gc']} "
            f"join1 wall={join1['wall']:.3f}s rss_kb={join1['rss_kb']} gc={join1['gc']} "
            f"shell1 wall={shell1['wall']:.3f}s rss_kb={shell1['rss_kb']} gc={shell1['gc']}",
            flush=True,
        )
        self._assert_run("join", join, "(50000 50000 50000 50000)")
        self._assert_run("shell", shell, "(50000 50000 50000 50000)")
        self._assert_run("join1", join1, "(200000)")
        self._assert_run("shell1", shell1, "(200000)")
        self.assertIn("\n0\n", f"\n{shell['out']}")
        # Before: 3 collections and ~640 MB for the whole sleep. After: the
        # join's collection count, and a peak near that same binary's join.
        self.assertGreaterEqual(
            int(shell["gc"]),
            8,
            f"only {shell['gc']} collections while the parent was in shell",
        )
        self.assertLess(
            int(shell["rss_kb"]),
            int(join["rss_kb"]) * 2,
            f"shell VmHWM {shell['rss_kb']} KB vs join {join['rss_kb']} KB",
        )
        self.assertLess(int(shell["rss_kb"]), 400 * 1024, f"shell VmHWM {shell['rss_kb']} KB")
        # Before: wall was the 6 s sleep plus the body. 200000 steps is
        # multiple seconds here, so the buggy sum still exceeds
        # max(6, body) + 3 even with loaded-runner wall jitter. Require two
        # consecutive misses: a loaded shared runner can slow one pass, but
        # the serialized regression fails both.
        ok, message = self._timing(join1, shell1)
        if not ok:
            print(f"fiber-shell-reclaim retry after {message}", flush=True)
            join1 = _run(_program(200000, 1, shell=False), timeout=wait_utils.scaled_timeout(60))
            shell1 = _run(_program(200000, 1, shell=True), timeout=wait_utils.scaled_timeout(60))
            self._assert_run("join1 retry", join1, "(200000)")
            self._assert_run("shell1 retry", shell1, "(200000)")
            ok, message = self._timing(join1, shell1)
        self.assertTrue(ok, message)


if __name__ == "__main__":
    unittest.main()
