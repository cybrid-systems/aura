"""Process checks for the aura_ext thread contract.

BLOCKING primitives run on the offload pool, FIBER_AWARE ones park
through wait_fd, and cancel settles who owns arguments and results.
The case table is the runner contract. Issue numbers stay in the rows,
so this banner names no issue.
"""

from __future__ import annotations

import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tests" / "python"))

from _aura_harness import AURA_BIN  # noqa: E402

PROCESS_THEME = "aura ext"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 240
CASES = (
    (
        5702,
        "8 fibers x sleep_ms(200) finish in about 200 ms; heartbeat keeps ticking",
        "ExtOffload.test_blocking_runs_in_parallel",
    ),
    (
        5702,
        "string, float and handle results cross back from the pool",
        "ExtOffload.test_blocking_results",
    ),
    (
        5702,
        "cancel returns 'cancelled at once and finalizes the late handle",
        "ExtOffload.test_cancel_blocking",
    ),
    (
        5702,
        "wait_fd wakes on a pipe, times out, and is cancellable",
        "ExtOffload.test_wait_fd",
    ),
    (
        5702,
        "host offload() and script mode run inline correctly",
        "ExtOffload.test_script_mode_inline",
    ),
    (
        5950,
        "blocking handles resolved concurrently stay rooted under GC churn",
        "ExtOffload.test_blocking_handle_roots",
    ),
)

_PRELUDE = """
(require "std/ffi" all:)
(define img (ext:load "{so}" "demo"))
(define sleep-ms (ext:func img "sleep_ms"))
(define slow-echo (ext:func img "slow_echo"))
(define slow-float (ext:func img "slow_float"))
(define slow-handle (ext:func img "slow_handle"))
(define finalized (ext:func img "finalized"))
(define pipe-open (ext:func img "pipe_open"))
(define pipe-poke (ext:func img "pipe_poke"))
(define wait-read (ext:func img "wait_read"))
(define offload-sum (ext:func img "offload_sum"))
(define (check label got expected)
  (if (equal? got expected)
      (display (string-append "PASS " label "\\n"))
      (begin
        (display (string-append "FAIL " label ": got=" (format "~a" got)
                                " expected=" (format "~a" expected) "\\n"))
        (error (string-append "check failed: " label)))))
"""


def _build_demo(dest: Path) -> None:
    cmd = ["gcc", "-shared", "-fPIC", "-O2", "-I", str(ROOT / "include")]
    cmd += [str(ROOT / "examples" / "aura-ext" / "demo.c"), "-o", str(dest)]
    built = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
    if built.returncode != 0:
        raise AssertionError(built.stderr)


def _run(work: Path, body: str, bench: bool = True, workers: int = 1) -> subprocess.CompletedProcess[str]:
    so = work / "demo.so"
    if not so.exists():
        _build_demo(so)
    path = work / "case.aura"
    path.write_text(_PRELUDE.replace("{so}", str(so)) + body)
    env = dict(os.environ)
    env.pop("AURA_PKG_INDEX", None)
    env["AURA_SANDBOX"] = "off"
    env["AURA_PIPELINE_STRICT"] = "0"
    env["AURA_OFFLOAD_THREADS"] = "8"
    if bench:
        args = ["--serve-async-bench", str(path), f"--worker-threads={workers}"]
    else:
        args = ["--quiet", "--preset", "dev", "--grant", "ffi", str(path)]
    return subprocess.run([str(AURA_BIN), *args], cwd=work, env=env, capture_output=True, text=True, timeout=120)


def _values(stdout: str) -> dict[str, str]:
    out: dict[str, str] = {}
    for line in stdout.splitlines():
        if line.startswith("VAL "):
            key, _, value = line[4:].partition("=")
            out[key] = value
    return out


class ExtOffload(unittest.TestCase):
    def _ok(self, proc: subprocess.CompletedProcess[str]) -> None:
        self.assertEqual(proc.returncode, 0, f"stdout:\n{proc.stdout}\nstderr:\n{proc.stderr[-1500:]}")
        self.assertNotIn("FAIL ", proc.stdout)
        self.assertIn("DONE", proc.stdout)

    def test_blocking_runs_in_parallel(self) -> None:
        body = """
(define ticks 0)
(define stop #f)
(define hb (fiber:spawn (lambda ()
  (while (not stop) (fiber:sleep 10) (set! ticks (+ ticks 1))) ticks)))
(fiber:sleep 30)
(define t0 (monotonic-ms))
(define ticks0 ticks)
(define fs (map (lambda (i) (fiber:spawn (lambda () (sleep-ms 200)))) (list 1 2 3 4 5 6 7 8)))
(for-each (lambda (f) (check "sleep-result" (fiber:join f) 0)) fs)
(define elapsed (- (monotonic-ms) t0))
(display (string-append "VAL elapsed=" (number->string elapsed) "\\n"))
(display (string-append "VAL ticks=" (number->string (- ticks ticks0)) "\\n"))
(set! stop #t)
(fiber:join hb)
(display "DONE\\n")
"""
        with tempfile.TemporaryDirectory() as td:
            proc = _run(Path(td), body)
            self._ok(proc)
            vals = _values(proc.stdout)
            elapsed = int(vals["elapsed"])
            ticks = int(vals["ticks"])
            print(f"elapsed_ms={elapsed} heartbeat_ticks={ticks}")
            # Serial would be 1600 ms. Parallel is about 200 ms; allow CI noise.
            self.assertLess(elapsed, 700, proc.stdout)
            self.assertGreaterEqual(elapsed, 190, proc.stdout)
            # 10 ms heartbeat over ~200 ms: it must keep running.
            self.assertGreaterEqual(ticks, 8, proc.stdout)

    def test_blocking_results(self) -> None:
        body = """
(define f1 (fiber:spawn (lambda () (slow-echo "hi" 20))))
(define f2 (fiber:spawn (lambda () (slow-float 20))))
(define f3 (fiber:spawn (lambda () (slow-handle 20))))
(check "echo" (fiber:join f1) "hi!")
(check "float" (fiber:join f2) 1.5)
(check "handle-not-error" (error? (fiber:join f3)) #f)
(check "echo-direct" (fiber:join (fiber:spawn (lambda () (slow-echo "abc" 0)))) "abc!")
(check "bad-args" (error? (fiber:join (fiber:spawn (lambda () (slow-echo 5 0))))) #t)
(display "DONE\\n")
"""
        with tempfile.TemporaryDirectory() as td:
            self._ok(_run(Path(td), body))

    def test_cancel_blocking(self) -> None:
        body = """
(define ch (channel:create 2))
(define f (fiber:spawn (lambda () (channel:send ch (slow-handle 300)))))
(fiber:sleep 50)
(define t0 (monotonic-ms))
(check "cancel-ok" (fiber:cancel f) #t)
(define got (channel:recv ch))
(define waited (- (monotonic-ms) t0))
(display (string-append "VAL waited=" (number->string waited) "\\n"))
(check "cancel-sym" got 'cancelled)
(fiber:join f)
(fiber:sleep 450)
(check "late-handle-finalized" (finalized) 1)
(display "DONE\\n")
"""
        with tempfile.TemporaryDirectory() as td:
            proc = _run(Path(td), body)
            self._ok(proc)
            self.assertLess(int(_values(proc.stdout)["waited"]), 150, proc.stdout)

    def test_wait_fd(self) -> None:
        body = """
(define rfd (pipe-open))
(define ch (channel:create 4))
(define waiter (fiber:spawn (lambda () (channel:send ch (wait-read rfd 2000)))))
(fiber:sleep 50)
(pipe-poke)
(define woke-us (channel:recv ch))
(fiber:join waiter)
(display (string-append "VAL woke_us=" (number->string woke-us) "\\n"))
(check "woke" (>= woke-us 0) #t)
(check "timeout" (fiber:join (fiber:spawn (lambda () (wait-read rfd 40)))) -2)
(define c (fiber:spawn (lambda () (channel:send ch (wait-read rfd 5000)))))
(fiber:sleep 30)
(define t0 (monotonic-ms))
(check "cancel-ok" (fiber:cancel c) #t)
(check "cancelled" (channel:recv ch) -3)
(define waited (- (monotonic-ms) t0))
(display (string-append "VAL cancel_ms=" (number->string waited) "\\n"))
(fiber:join c)
(display "DONE\\n")
"""
        with tempfile.TemporaryDirectory() as td:
            proc = _run(Path(td), body)
            self._ok(proc)
            vals = _values(proc.stdout)
            woke = int(vals["woke_us"])
            print(f"wait_fd_wake_us={woke} cancel_ms={vals['cancel_ms']}")
            # Target is < 1 ms; leave headroom for loaded CI hosts.
            self.assertLess(woke, 5000, proc.stdout)
            self.assertLess(int(vals["cancel_ms"]), 150, proc.stdout)

    def test_script_mode_inline(self) -> None:
        body = """
(check "sleep" (sleep-ms 5) 0)
(check "echo" (slow-echo "x" 1) "x!")
(check "float" (slow-float 1) 1.5)
(check "sum" (offload-sum 1000) 500500)
(define rfd (pipe-open))
(check "timeout" (wait-read rfd 20) -2)
(pipe-poke)
(check "ready" (>= (wait-read rfd 1000) 0) #t)
(display "DONE\\n")
"""
        bench_body = """
(check "sum-fiber" (fiber:join (fiber:spawn (lambda () (offload-sum 1000)))) 500500)
(check "sum-top" (offload-sum 10) 55)
(display "DONE\\n")
"""
        with tempfile.TemporaryDirectory() as td:
            self._ok(_run(Path(td), body, bench=False))
        with tempfile.TemporaryDirectory() as td:
            self._ok(_run(Path(td), bench_body))

    def test_blocking_handle_roots(self) -> None:
        # Scheduler workers resolve pending BLOCKING handles while sibling
        # fibers allocate and reclaim; a resolved handle must be rooted before
        # the caller stores it, or GC finalizes the native object under it.
        body = """
(define hs-fibers
  (map (lambda (i) (fiber:spawn (lambda () (slow-handle (+ 10 (modulo i 20))))))
       (iota 32)))
(define (churn-worker id)
  (let loop ((i 0) (acc (list)))
    (if (< i 40000)
        (begin
          (string-append "pad-" (number->string id) "-" (number->string i))
          (vector id i (list id (number->string i)))
          (loop (+ i 1) (if (= (modulo i 64) 0) (list) (cons i acc))))
        #t)))
(define cs (map (lambda (i) (fiber:spawn (lambda () (churn-worker i)))) (iota 4)))
(define hs (map fiber:join hs-fibers))
(for-each fiber:join cs)
(check "handle-count" (length hs) 32)
(check "handles-still-live" (finalized) 0)
(display "DONE\\n")
"""
        with tempfile.TemporaryDirectory() as td:
            proc = _run(Path(td), body, workers=4)
            self._ok(proc)


if __name__ == "__main__":
    unittest.main()
