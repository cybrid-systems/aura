"""Regression for #5761 (L1 step 1): fiber:spawn bodies run in a fiber-private
heap frame.

What a body allocates is tagged with its frame (the #5714 request-arena
machinery); whatever escapes through a write barrier (hash / vector / pair /
env / global set, channel send, nested spawn) or as the body's result is
promoted, the rest is handed back as one block when the body returns. A
long-lived body graduates its frame to the shared heap every
AURA_FIBER_PRIVATE_WINDOW objects, and its mints keep pacing the shared
collector so untagged garbage (env frames) is still reclaimed while it runs.

Rows:
  * escape fixtures survive the body exit under AURA_ARENA_POISON=1 and print
    the same thing with the private heap on and off;
  * the frame and graduation counters move (and stay at zero when off);
  * memory probe: a closure-heavy body with the private heap on keeps the
    shared collector's pace and peaks within a margin of the same body with
    it off (the first prototype starved the shared trigger: 10 collections
    instead of ~540, +8 MB).
  * duplicate string-append text is interned once (#5790). A private frame
    used to skip the content index, so each fiber minted its own copy.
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

PROCESS_THEME = "fiber-private-heap"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 300
PROCESS_GATE = "memory"
CASES = (
    (5761, "test_escape_fixtures_survive_body_exit", "TestFiberPrivateHeap.test_escape_fixtures_survive_body_exit"),
    (5761, "test_private_frame_counters", "TestFiberPrivateHeap.test_private_frame_counters"),
    (5761, "test_private_heap_keeps_shared_pacing", "TestFiberPrivateHeap.test_private_heap_keeps_shared_pacing"),
    (
        5790,
        "test_private_heap_shares_appended_strings",
        "TestFiberPrivateHeap.test_private_heap_shares_appended_strings",
    ),
)

ESCAPE_SRC = r"""(define shared (make-hash-table))
(define g1 #f) (define g2 #f) (define g3 #f) (define g4 #f)
(define g-vec (make-vector 4 0))
(define c1 #f) (define c2 #f) (define c3 #f) (define c4 #f)
(define ch (channel:create 8))
(define (mk i) (list (string-append "s" (number->string i)) (vector i (* i i)) (list i i)))
(define (body i)
  (lambda ()
    (let ((v (mk i)) (x (mk (+ i 600))))
      (hash-set! shared i (mk (+ i 100)))
      ;; distinct globals per body: a shared (set! g (cons .. g)) would race
      (cond ((= i 1) (set! g1 (mk 201))) ((= i 2) (set! g2 (mk 202))) ((= i 3) (set! g3 (mk 203))) (else (set! g4 (mk 204))))
      (vector-set! g-vec (modulo i 4) (mk (+ i 300)))
      (let ((c (lambda () (car (mk (+ i 400))))))
        (cond ((= i 1) (set! c1 c)) ((= i 2) (set! c2 c)) ((= i 3) (set! c3 c)) (else (set! c4 c))))
      (channel:send ch (mk (+ i 500)))
      (let loop ((k 0) (acc '())) (if (< k 3000) (loop (+ k 1) (cons (number->string k) acc)) (length acc)))
      (list v (fiber:join (fiber:spawn (lambda () (car x)))) (lambda () (cadr x))))))
(define fs (map (lambda (i) (fiber:spawn (body i))) (list 1 2 3 4)))
(define rs (map fiber:join fs))
(define junk (let loop ((k 0) (acc '())) (if (< k 50000) (loop (+ k 1) (cons (string-append "j" (number->string k)) acc)) acc)))
(gc-heap)
(display (map car rs)) (newline)
(display (map cadr rs)) (newline)
(display (map (lambda (r) ((caddr r))) rs)) (newline)
(display (map (lambda (i) (hash-ref shared i)) (list 1 2 3 4))) (newline)
(display (map car (list g1 g2 g3 g4))) (newline)
(display g-vec) (newline)
(display (map (lambda (f) (f)) (list c1 c2 c3 c4))) (newline)
(display (let loop ((n 4) (acc '())) (if (= n 0) (map car acc) (loop (- n 1) (cons (channel:recv ch) acc))))) (newline)
"""

COUNTERS_SRC = r"""(define (churn n)
  (let loop ((k 0) (acc 0))
    (if (< k n)
        (loop (+ k 1) (+ acc (length (list (string-append "y" (number->string k)) k k))))
        acc)))
(define f (fiber:spawn (lambda () (churn 20000))))
(display (fiber:join f)) (newline)
(let ((h (engine:metrics "query:request-arena-stats")))
  (for-each (lambda (k) (display k) (display "=") (display (hash-ref h k)) (newline))
            (list "fiber-private-enabled" "fiber-private-frames" "fiber-private-graduations")))
"""

# 8 fibers, 400 cons each. string-append is one shared interned slot
# and is not arena-tagged. Pairs and number->string stay on the frame.
# The check loop renders each number again, so the tagged count is
# 8 * 400 * (1 cons + 2 number->string) = 9600, plus a few cells.
# Tagging the appends as well adds another 8 * 400. The checksum
# is the sum of string lengths; a swept interned slot fails string=?
# and the fiber returns -1.
SHARE_SRC = r"""(define (work)
  (let loop ((k 0) (acc '()))
    (if (< k 400)
        (begin
          (if (= k 200) (gc-heap) #f)
          (loop (+ k 1) (cons (string-append "x" (number->string k)) acc)))
        (let sum ((p acc) (n 0) (k 399))
          (if (null? p)
              n
              (if (string=? (car p) (string-append "x" (number->string k)))
                  (sum (cdr p) (+ n (string-length (car p))) (- k 1))
                  -1))))))
(define fs (map (lambda (_) (fiber:spawn (lambda () (work)))) (list 1 2 3 4 5 6 7 8)))
(define (join-all xs s)
  (if (null? xs) s (join-all (cdr xs) (+ s (fiber:join (car xs))))))
(display (join-all fs 0))
(newline)
(let ((h (engine:metrics "query:request-arena-stats")))
  (display (hash-ref h "arena-allocs"))
  (newline))
"""

CLOSURE_SRC = r"""(require "std/iter" all:)
(define (step i) (let ((d #f) (s "")) (while (lambda () (not d)) (lambda () (set! s (string-append "x" (number->string i))) (set! d #t))) s))
(define (run n) (let loop ((i 0)) (if (< i n) (begin (step i) (loop (+ i 1))) i)))
(define f (fiber:spawn (lambda () (run 60000))))
(display (fiber:join f)) (newline)
"""

MAX_EXTRA_KB = 4_000


def run_peak(src: str, work: Path, name: str, extra: dict[str, str]) -> tuple[int, str, str, int]:
    path = work / name
    path.write_text(src)
    env = os.environ.copy()
    for key in (
        "AURA_PRESET",
        "AURA_KEEP_GOING",
        "AURA_GC_RECLAIM_OFF",
        "AURA_FIBER_PRIVATE_HEAP",
        "AURA_FIBER_PRIVATE_WINDOW",
        "AURA_ARENA_POISON",
    ):
        env.pop(key, None)
    env["AURA_RUNTIME_DIR"] = str(ROOT)
    env["AURA_SANDBOX"] = "off"
    env.update(extra)
    out_path = work / (name + ".out")
    err_path = work / (name + ".err")
    with out_path.open("w") as out_f, err_path.open("w") as err_f:
        proc = subprocess.Popen([str(AURA_BIN), name], cwd=work, env=env, stdout=out_f, stderr=err_f)
    deadline = time.monotonic() + 120
    status = 0
    usage = None
    while True:
        pid, status, usage = os.wait4(proc.pid, os.WNOHANG)
        if pid == proc.pid:
            break
        if time.monotonic() > deadline:
            proc.kill()
            _, status, usage = os.wait4(proc.pid, 0)
            break
        wait_utils.pause_for(0.05)
    return os.waitstatus_to_exitcode(status), out_path.read_text(), err_path.read_text(), usage.ru_maxrss


class TestFiberPrivateHeap(unittest.TestCase):
    def test_escape_fixtures_survive_body_exit(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            outs = []
            for on in ("0", "1"):
                rc, out, err, _ = run_peak(
                    ESCAPE_SRC, work, f"esc{on}.aura", {"AURA_FIBER_PRIVATE_HEAP": on, "AURA_ARENA_POISON": "1"}
                )
                self.assertEqual(rc, 0, err)
                outs.append(out)

            # Bodies run concurrently: the channel order follows completion
            # order, so compare that line as a set.
            def norm(out: str) -> list[str]:
                lines = out.splitlines()
                for i in (7,):
                    lines[i] = " ".join(sorted(lines[i].replace("(", " ").replace(")", " ").split()))
                return lines

            self.assertEqual(norm(outs[0]), norm(outs[1]))
            lines = norm(outs[1])
            self.assertEqual(lines[0], "((s1 #(1 1) (1 1)) (s2 #(2 4) (2 2)) (s3 #(3 9) (3 3)) (s4 #(4 16) (4 4)))")
            self.assertEqual(lines[1], "(s601 s602 s603 s604)")
            self.assertEqual(lines[2], "(#(601 361201) #(602 362404) #(603 363609) #(604 364816))")
            self.assertEqual(lines[4], "(s201 s202 s203 s204)")
            self.assertEqual(
                lines[5],
                "#((s304 #(304 92416) (304 304)) (s301 #(301 90601) (301 301)) "
                "(s302 #(302 91204) (302 302)) (s303 #(303 91809) (303 303)))",
            )
            self.assertEqual(lines[6], "(s401 s402 s403 s404)")
            self.assertEqual(lines[7], "s501 s502 s503 s504")

    def test_private_frame_counters(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            rc, out, err, _ = run_peak(
                COUNTERS_SRC,
                work,
                "on.aura",
                {"AURA_FIBER_PRIVATE_HEAP": "1", "AURA_FIBER_PRIVATE_WINDOW": "256"},
            )
            self.assertEqual(rc, 0, err)
            kv = dict(line.split("=", 1) for line in out.splitlines() if "=" in line)
            self.assertEqual(out.splitlines()[0], "60000")
            self.assertEqual(kv["fiber-private-enabled"], "1")
            self.assertGreaterEqual(int(kv["fiber-private-frames"]), 1)
            self.assertGreaterEqual(int(kv["fiber-private-graduations"]), 1)
            rc, out, err, _ = run_peak(COUNTERS_SRC, work, "off.aura", {"AURA_FIBER_PRIVATE_HEAP": "0"})
            self.assertEqual(rc, 0, err)
            kv = dict(line.split("=", 1) for line in out.splitlines() if "=" in line)
            self.assertEqual(kv["fiber-private-enabled"], "0")
            self.assertEqual(kv["fiber-private-frames"], "0")

    def test_private_heap_keeps_shared_pacing(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            peaks = {}
            cycles = {}
            for on in ("0", "1"):
                rc, out, err, peak = run_peak(
                    CLOSURE_SRC, work, f"clo{on}.aura", {"AURA_FIBER_PRIVATE_HEAP": on, "AURA_GC_TRACE": "1"}
                )
                self.assertEqual((rc, out), (0, "60000\n"), err[-2000:])
                peaks[on] = peak
                cycles[on] = sum(1 for line in err.splitlines() if '"phase":"total"' in line)
            # The starved prototype ran ~50x fewer collections; a loaded host
            # moves both runs, so the bound is relative.
            self.assertGreaterEqual(cycles["1"] * 8, cycles["0"], cycles)
            self.assertLess(peaks["1"], peaks["0"] * 13 // 10 + MAX_EXTRA_KB, peaks)

    def test_private_heap_shares_appended_strings(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            rc, out, err, _ = run_peak(
                SHARE_SRC, work, "share.aura", {"AURA_FIBER_PRIVATE_HEAP": "1", "AURA_ARENA_POISON": "1"}
            )
            self.assertEqual(rc, 0, err[-2000:])
            lines = [ln.strip() for ln in out.splitlines() if ln.strip()]
            self.assertEqual(lines[0], "11920", out)
            allocs = int(lines[1])
            # Pairs plus both number->string waves, not the appends.
            self.assertGreater(allocs, 9000, allocs)
            self.assertLess(allocs, 12000, allocs)


if __name__ == "__main__":
    unittest.main()
