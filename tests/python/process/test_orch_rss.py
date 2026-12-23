#!/usr/bin/env python3
"""Regression test for issue #4854: long-running orch RSS growth.

Before the fix every one of these loops grew VmRSS linearly for the life of
the process (measured at the bug report on dc49853ab):

  * orch:spawn-agent + orch:agent-join   ~13-16 KB per pair
  * orch:scope-spawn + orch:scope-join-all ~11-16 KB per child
  * (eval <datum>)                         ~8.7 KB per call
  * channel:create + send + recv         ~0.8-1 KB per channel

Post-fix the growth is bounded (allocator high-water only):

  * agent   1200 pairs   -> ~0.1 MB total
  * scope   1200 children-> 2-4 MB (two glibc arena steps, then flat)
  * eval    3000 calls   -> ~0.1 MB total
  * channel 15000 cycles -> ~0.1 MB total

The retainers were:
  * Scheduler::owned_fibers_ kept every Done Fiber object (plus its heap
    bookkeeping) until ~Scheduler (#3905). The orch settle paths now release
    them through Scheduler::retire_done_fiber once the AgentHandle is
    Done-path-cleaned and its mailbox is detached (#4854).
  * AgentNameTable kept a Done-path-cleaned slot until the next resolve /
    put; the join settle point now retires it (retire_settled).
  * g_retained_eval only shrank at ~Evaluator (#4359). (eval datum) now
    retains the parsed flat/pool only when the program can build a closure
    (contains a Lambda node); a datum/arithmetic eval drops them on return.
  * channels_ was append-only. channel:close releases the slot and
    channel:create recycles it. An unclosed but unreachable channel (no
    live Aura value holds its tagged id) is now settled by (gc-heap): the
    mark records every tagged channel id it reaches and the channel sweep
    drops the rest. A channel still bound in a live env frame / pair /
    vector / closure survives; a channel reachable only through another
    channel's backlog survives too.

These thresholds are ~2-4x the post-fix high-water and well below the old
linear rate (agent/scope 1200 iterations alone were ~20 MB before the fix).
"""

from __future__ import annotations

import os
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import wait_utils

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tests" / "python"))

from _aura_harness import AURA_BIN  # noqa: E402

BATCHES = 6
WARMUP = 50

_RSS = r"""

(define (rss-kb)
  (let ((s (read-file "/proc/self/status")))
    (let ((n (string-length s)) (i 0) (found -1))
      (while (lambda () (and (= found -1) (< i (- n 6))))
        (lambda ()
          (if (equal? (substring s i (+ i 6)) "VmRSS:") (set! found i) 0)
          (set! i (+ i 1))))
      (if (= found -1) 0
          (let ((k (+ found 6)) (v 0) (done #f))
            (while (lambda () (and (< k n) (or (= (string-ref s k) 32) (= (string-ref s k) 9))))
              (lambda () (set! k (+ k 1))))
            (while (lambda () (and (not done) (< k n)))
              (lambda ()
                (let ((c (string-ref s k)))
                  (if (and (>= c 48) (<= c 57))
                      (begin (set! v (+ (* v 10) (- c 48))) (set! k (+ k 1)))
                      (set! done #t)))))
            v)))))

(define *n* 0)
(define (work-batch k)
  (let ((i 0))
    (while (lambda () (< i k))
      (lambda ()
        __BODY__
        (set! i (+ i 1))))))

(work-batch __WARMUP__)
(gc-heap)
(define *base* (rss-kb))
(display "START ") (display *base*) (newline)
(define *b* 0)
(define *prev* *base*)
(while (lambda () (< *b* __BATCHES__))
  (lambda ()
    (work-batch __SIZE__)
    (set! *b* (+ *b* 1))
    (gc-heap)
    (let ((now (rss-kb)))
      (display "BATCH ") (display *b*) (display " ") (display now)
      (display " DELTA ") (display (- now *prev*)) (newline)
      (set! *prev* now))))
"""

_PROBES = {
    "agent": (
        # unique names: the pre-fix name table kept one Done husk per name
        """(let ((name (string-append "w" (number->string *n*))))
          (set! *n* (+ *n* 1))
          (orch:spawn-agent name (lambda () 1))
          (orch:agent-join name :timeout-ms 3000))""",
        200,
        8 * 1024,
    ),
    "scope": (
        """(let ((name (string-append "s" (number->string *n*))))
          (set! *n* (+ *n* 1))
          (orch:scope-spawn name (lambda () 1))
          (orch:scope-join-all))""",
        200,
        8 * 1024,
    ),
    "eval": (
        """(set! *n* (+ *n* 1))
        (eval (list '+ *n* 1 2 3 4 5 6 7 8 9 10))""",
        500,
        8 * 1024,
    ),
    "channel": (
        # No channel:close here: this is the issue's original probe. The
        # unclosed channel becomes unreachable when the let frame dies and
        # (gc-heap) settles it.
        """(let ((c (channel:create 4)))
          (channel:send c "abcdefghij")
          (channel:recv c))""",
        2500,
        6 * 1024,
    ),
}


def _render(body: str, size: int) -> str:
    return (
        _RSS.replace("__BODY__", body)
        .replace("__SIZE__", str(size))
        .replace("__WARMUP__", str(WARMUP))
        .replace("__BATCHES__", str(BATCHES))
    )


def _run_probe(source: str, timeout: float = 240.0) -> subprocess.CompletedProcess[str]:
    with tempfile.NamedTemporaryFile("w", suffix=".aura", delete=False) as f:
        f.write(source)
        path = f.name
    env = dict(os.environ)
    env["AURA_SANDBOX"] = "off"
    try:
        return subprocess.run(
            [str(AURA_BIN), "--load", path],
            capture_output=True,
            text=True,
            env=env,
            timeout=timeout,
            stdin=subprocess.DEVNULL,
        )
    finally:
        os.unlink(path)


class TestIssue4854OrchRss(unittest.TestCase):
    def _growth(self, source: str) -> tuple[int, list[int]]:
        proc = _run_probe(source)
        self.assertEqual(proc.returncode, 0, proc.stderr[-2000:])
        start = None
        samples: list[int] = []
        for line in proc.stdout.splitlines():
            m = re.match(r"START (\d+)$", line)
            if m:
                start = int(m.group(1))
                continue
            m = re.match(r"BATCH \d+ (\d+) DELTA (-?\d+)$", line)
            if m:
                samples.append(int(m.group(2)))
        self.assertIsNotNone(start, f"no START line in probe output:\n{proc.stdout[-2000:]}")
        self.assertEqual(len(samples), BATCHES, f"expected {BATCHES} samples:\n{proc.stdout[-2000:]}")
        assert start is not None
        return start, samples

    def test_growth_is_bounded(self) -> None:
        for name, (body, size, limit_kb) in _PROBES.items():
            with self.subTest(source=name):
                start, deltas = self._growth(_render(body, size))
                # Per-batch growth after the (already warmed) first batch.
                growth = sum(deltas[1:])
                self.assertLess(
                    growth,
                    limit_kb,
                    f"#4854 {name}: RSS grew {growth} KB over "
                    f"{(BATCHES - 1) * size} iterations (limit {limit_kb} KB, "
                    f"start {start} KB, deltas {deltas}). Linear retention is back.",
                )
                # A linear retainer shows a positive delta every batch; the
                # fixed shape is 0 for at least half of the post-warmup
                # batches (allocator high-water steps are isolated).
                flat = sum(1 for d in deltas[1:] if d == 0)
                self.assertGreaterEqual(
                    flat,
                    (BATCHES - 1) // 2,
                    f"#4854 {name}: only {flat}/{BATCHES - 1} post-warmup batches "
                    f"were flat (deltas {deltas}) — growth looks linear",
                )

    def test_live_channel_survives_gc(self) -> None:
        """A tagged id held by a live env/vector is not settled."""
        proc = _run_probe(
            """
(define (roundtrip)
  (let ((c (channel:create 2)))
    (channel:send c 41)
    (gc-heap)
    (channel:send c 1)
    (list (channel:recv c) (channel:recv c))))
(display "env ") (display (roundtrip)) (newline)
(define v (vector (channel:create 2)))
(gc-heap)
(channel:send (vector-ref v 0) "ok")
(display "vec ") (display (channel:recv (vector-ref v 0))) (newline)
""".strip(),
            timeout=wait_utils.scaled_timeout(60.0),
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("env (41 1)", proc.stdout)
        self.assertIn("vec ok", proc.stdout)

    def test_channel_close_recycles_slot(self) -> None:
        proc = _run_probe(
            """
(define a (channel:create 2))
(channel:send a "x")
(channel:recv a)
(channel:close a)
(display "closed-send ") (display (channel:send a "y")) (newline)
(define b (channel:create 2))
(display "reused ") (display (= a b)) (newline)
(channel:send b "z")
(display "new-recv ") (display (channel:recv b)) (newline)
""".strip(),
            timeout=wait_utils.scaled_timeout(30.0),
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("closed-send #f", proc.stdout)
        # The closed slot is released and the id is recycled LIFO.
        self.assertIn("reused #t", proc.stdout)
        self.assertIn("new-recv z", proc.stdout)


class TestIssue4854OrchResultHashSlots(unittest.TestCase):
    """#4854: the orch result hashes must not leak their hash tables.

    Every orch primitive that returns a hash (orch:agent-join,
    orch:scope-join-all, ...) published its FlatHashTable straight into the
    process-global registry, so no sweep could ever release it: the slot had
    no owner, and the (gc-heap) collection only frees the tables this
    evaluator minted. One agent/scope round mints ~23 result hashes, so a
    long-running orch host grew ~0.8 KB of heap per agent / scope task for
    the life of the process - the residual the reporter measured after the
    fiber / mailbox / eval retainers were released.

    The proof is structural: the registry slot count must stay flat across
    thousands of joins (pre-fix it grew by ~23 per round), and the RSS must
    not follow it up.
    """

    ROUNDS = 2000

    def _probe(self) -> tuple[int, int, int]:
        source = """
(define (rss-kb)
  (let* ((s (read-file "/proc/self/status")) (i (string-index s "VmRSS:")))
    (let loop ((j (+ i 6)) (acc 0) (seen #f))
      (let ((c (string-ref s j)))
        (cond ((and (>= c 48) (<= c 57)) (loop (+ j 1) (+ (* acc 10) (- c 48)) #t))
              (seen acc)
              (else (loop (+ j 1) acc seen)))))))
(define anames (list "a0" "a1" "a2" "a3"))
(define snames (list "s0" "s1" "s2"))
(define (round)
  (for-each (lambda (n) (orch:spawn-agent n (lambda () 1))) anames)
  (for-each (lambda (n) (orch:agent-join n :timeout-ms 5000)) anames)
  (for-each (lambda (n) (orch:scope-spawn n (lambda () 1))) snames)
  (orch:scope-join-all :timeout-ms 5000))
(define (hash-slots)
  (let ((s (stats:get "gc-stats")))
    (let loop ((i 0))
      (if (>= i (- (string-length s) 5))
          -1
          (if (equal? (substring s i (+ i 5)) "hash:")
              (let loop2 ((j (+ i 5)) (v 0))
                (if (>= j (string-length s))
                    v
                    (let ((c (string-ref s j)))
                      (if (and (>= c 48) (<= c 57))
                          (loop2 (+ j 1) (+ (* v 10) (- c 48)))
                          v))))
              (loop (+ i 1)))))))
(round) (gc-heap)
(display (format "START rss=~a slots=~a" (rss-kb) (hash-slots))) (newline)
(let loop ((i 0))
  (when (< i __ROUNDS__)
    (round)
    (when (= 0 (modulo i 5)) (gc-heap))
    (loop (+ i 1))))
(display (format "END rss=~a slots=~a" (rss-kb) (hash-slots))) (newline)
""".replace("__ROUNDS__", str(self.ROUNDS))
        proc = _run_probe(source, timeout=wait_utils.scaled_timeout(900.0))
        self.assertEqual(proc.returncode, 0, proc.stderr[-2000:])
        start = end = None
        for line in proc.stdout.splitlines():
            m = re.match(r"START rss=(\d+) slots=(\d+)$", line)
            if m:
                start = (int(m.group(1)), int(m.group(2)))
                continue
            m = re.match(r"END rss=(\d+) slots=(\d+)$", line)
            if m:
                end = (int(m.group(1)), int(m.group(2)))
        self.assertIsNotNone(start, f"no START line:\n{proc.stdout[-2000:]}")
        self.assertIsNotNone(end, f"no END line:\n{proc.stdout[-2000:]}")
        assert start is not None and end is not None
        return start[0], end[0], end[1] - start[1]

    def test_orch_result_hash_slots_stay_flat(self) -> None:
        rss0, rss1, slot_growth = self._probe()
        self.assertLess(
            slot_growth,
            512,
            f"#4854: the hash-table registry grew {slot_growth} slots across "
            f"{self.ROUNDS} agent/scope rounds - the orch result hashes are "
            "published without an owner again, so no sweep can free them.",
        )
        self.assertLess(
            rss1 - rss0,
            6 * 1024,
            f"#4854: RSS grew {rss1 - rss0} KB across {self.ROUNDS} rounds "
            "(pre-fix the leaked result hash tables grew it by ~25 MB).",
        )


class TestIssue4854ServeFiberRetireGuard(unittest.TestCase):
    """#4854 safety: serve-scheduler fibers are never early-retired.

    The RSS fix drops settled Done fibers from Scheduler::owned_fibers_.
    That is safe for --load/orch hosts, but the long-lived --serve-async
    scheduler can still name a Done fiber from its session/handoff
    machinery, and the #4706 program (two fibers yielding while
    allocating) started dying with SIGSEGV si_addr=0x10 under CI load.
    Serve now turns retirement off for its own scheduler
    (set_retire_done_fibers_disabled); this keeps the repro green.
    """

    def test_serve_async_yield_reclaim_no_crash(self) -> None:
        import json
        import select
        import time

        env = os.environ.copy()
        env["AURA_TIER_JIT"] = "0"
        env["AURA_PIPELINE_STRICT"] = "0"
        env["AURA_SANDBOX"] = "off"
        env.pop("AURA_SOFT", None)
        define = (
            "(define (wf k) (let l ((t 0)) (if (< t k) "
            '(begin (string-split "a b c" " ") (fiber:yield) (l (+ t 1))) t)))'
        )
        let_form = (
            "(list (fiber:join (fiber:spawn (lambda () (wf 50)))) (fiber:join (fiber:spawn (lambda () (wf 50)))))"
        )
        proc = subprocess.Popen(
            [str(AURA_BIN), "--serve-async", "--worker-threads=2"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            env=env,
        )
        try:
            assert proc.stdin and proc.stdout

            def read_line(deadline):
                while time.monotonic() < deadline:
                    ready, _, _ = select.select([proc.stdout], [], [], 1.0)
                    if ready:
                        return proc.stdout.readline()
                return ""

            proc.stdin.write(json.dumps({"cmd": "exec", "code": define}) + "\n")
            proc.stdin.flush()
            first = read_line(time.monotonic() + 90.0)
            # Wait for the join response before closing stdin: closing right
            # after the write lets the session exit before the worker runs it.
            proc.stdin.write(json.dumps({"cmd": "exec", "code": let_form}) + "\n")
            proc.stdin.flush()
            second = read_line(time.monotonic() + 90.0)
            proc.stdin.close()
            proc.stdin = None
            rest, err = proc.communicate(timeout=wait_utils.scaled_timeout(120))
            out = first + (second or "") + (rest or "")
            rc = proc.returncode
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait(timeout=wait_utils.scaled_timeout(10))
        self.assertEqual(rc, 0, err[-800:])
        self.assertIn('"value":"(50 50)"', out, out[-400:])
        for banner in ("AURA CRASH", "si_addr", "SIGSEGV", "Segmentation fault"):
            self.assertNotIn(banner, err, err[-800:])


PROCESS_THEME = "orch-rss"
PROCESS_TIER = "l2"
PROCESS_TIMEOUT = 1500
PARTS = ()
CASES = (
    (
        4854,
        "test_growth_is_bounded",
        "TestIssue4854OrchRss.test_growth_is_bounded",
    ),
    (
        4854,
        "test_live_channel_survives_gc",
        "TestIssue4854OrchRss.test_live_channel_survives_gc",
    ),
    (
        4854,
        "test_channel_close_recycles_slot",
        "TestIssue4854OrchRss.test_channel_close_recycles_slot",
    ),
    (
        4854,
        "test_orch_result_hash_slots_stay_flat",
        "TestIssue4854OrchResultHashSlots.test_orch_result_hash_slots_stay_flat",
    ),
    (
        4854,
        "test_serve_async_yield_reclaim_no_crash",
        "TestIssue4854ServeFiberRetireGuard.test_serve_async_yield_reclaim_no_crash",
    ),
    (
        4854,
        "test_joined_cache_is_bounded",
        "TestIssue4854FiberJoinedCache.test_joined_cache_is_bounded",
    ),
)


def load_tests(loader, tests, pattern):
    import importlib
    import sys

    suite = unittest.TestSuite()
    for _issue, _title, spec in CASES:
        bits = spec.split(".")
        if len(bits) == 3:
            mod = importlib.import_module(bits[0])
            suite.addTest(getattr(mod, bits[1])(bits[2]))
        else:
            suite.addTest(getattr(sys.modules[__name__], bits[0])(bits[1]))
    return suite


if __name__ == "__main__":
    unittest.main()


class TestIssue4854FiberJoinedCache(unittest.TestCase):
    """Issue #4854 residual: the #4839 repeated-join cache was unbounded.

    Every joined fiber's value stayed in s_fiber_joined for the process
    lifetime and (gc-heap) walked the whole map as roots: ~88 B/fiber and a
    linearly slowing sweep. The cache is now a 1024-entry FIFO.
    """

    _SRC = r"""
(define (rss-kb)
  (let* ((s (read-file "/proc/self/status")) (i (string-index s "VmRSS:")))
    (let loop ((j (+ i 6)) (acc 0) (seen #f))
      (let ((c (string-ref s j)))
        (cond ((and (>= c 48) (<= c 57)) (loop (+ j 1) (+ (* acc 10) (- c 48)) #t))
              (seen acc)
              (else (loop (+ j 1) acc seen)))))))
(define (rnd)
  (let loop ((i 0) (fs (list)))
    (if (< i 100)
        (loop (+ i 1) (cons (fiber:spawn (lambda () i)) fs))
        (for-each (lambda (f) (try (fiber:join f) (catch (e) 0))) fs))))
(let loop ((r 1) (tp (monotonic-ms)))
  (when (<= r 1200)
    (rnd)
    (when (= 0 (modulo r 5)) (gc-heap))
    (if (= 0 (modulo r 200))
        (let ((t (monotonic-ms)))
          (display (format "rounds=~a rss_kb=~a ms=~a\n" r (rss-kb) (/ (- t tp) 200.0)))
          (loop (+ r 1) t))
        (loop (+ r 1) tp))))
"""

    def test_joined_cache_is_bounded(self) -> None:
        p = _run_probe(self._SRC, timeout=wait_utils.scaled_timeout(180))
        self.assertEqual(p.returncode, 0, p.stderr[-2000:])
        rss: list[int] = []
        ms: list[float] = []
        for line in p.stdout.splitlines():
            m = re.match(r"rounds=\d+ rss_kb=(\d+) ms=([\d.]+)$", line)
            if m:
                rss.append(int(m.group(1)))
                ms.append(float(m.group(2)))
        self.assertEqual(len(rss), 6, p.stdout[-2000:])
        growth_kb = rss[-1] - rss[0]
        # 120k fibers. Pre-fix this was ~10 MB; the 8-byte scheduler slot
        # floor is ~1 MB.
        self.assertLess(growth_kb, 5 * 1024, f"RSS grew {growth_kb} kB: {rss}")
        self.assertLess(ms[-1], ms[0] * 1.5, f"per-round time grew: {ms}")
