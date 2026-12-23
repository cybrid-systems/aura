"""Issue #5662: a full evo:trial must not leave live C++ heap behind.

The trial path (child workspace + apply rebind + evaluate + delete) used
to grow the hash-table registry, the densify canaries, the escape gate,
the string content index and the type registry without bound. This test
warms past every bounded cache (evo ring and retired-closure history are
small in this run) and then compares two steady-state windows.

It is deliberately a Release-process test: the structural counters and
mallinfo2 are the contract, not sanitizer output.
"""

from __future__ import annotations

import json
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


def _source() -> str:
    return r"""
(require "std/evo-core" all:)
(set-code "(define (score x) (* x 2))")
(eval-current '(score 1))
(typecheck-current)
(define cand (evo:candidate "(lambda (x) (* x 9))" (hash "target" "score")))
(define fails 0)
(define first-fail #f)
; This run measures steady-state live heap, not latency, so the trial's
; wall-clock deadline is off. evo:trial's default is 5000 ms; under the
; gate's parallel load a trial that does workspace create/switch/rebind/
; delete can cross that on scheduling alone, and the timeout status would
; count as a failed trial even though the trial itself completed.
(define (one-trial)
  (evo:trial cand
    (hash "apply" (lambda (c) (eq? (mutate :rebind "score" (evo:candidate-genome c) "t") #t))
          "evaluate" (lambda (c) (hash "objectives" (hash "y" (score 5))
                                       "constraints" (hash "ok" 0.0)
                                       "behavior" (hash "len" 2)))
          "timeout-ms" 0)))
(define (one-trial-check)
  (let ((r (one-trial)))
    (if (string=? (hash-ref r "status" "") "ok")
        #t
        (begin
          (set! fails (+ fails 1))
          (if (not first-fail) (set! first-fail r))
          #f))))
(define (force-gc)
  (let loop ((n 0))
    (if (or (gc-heap) (>= n 16)) #t (loop (+ n 1)))))
(define (sample tag)
  (force-gc)
  (display tag) (display " ") (display (stats:get "engine:alloc-stats")) (newline))
(define i 0)
(while (< i 1500) (begin (one-trial-check) (set! i (+ i 1))))
(sample "S1500")
(while (< i 3000) (begin (one-trial-check) (set! i (+ i 1))))
(sample "S3000")
(while (< i 4500) (begin (one-trial-check) (set! i (+ i 1))))
(sample "S4500")
(while (< i 6000) (begin (one-trial-check) (set! i (+ i 1))))
(sample "S6000")
(display "TRIALS ") (display i) (newline)
(display "FAILS ") (display fails) (newline)
(if first-fail
    (begin
      (display "FIRST-FAIL status=")
      (display (hash-ref first-fail "status" "none"))
      (display " dur-ms=")
      (display (hash-ref first-fail "dur-ms" -1))
      (display " error=")
      (display (hash-ref first-fail "error" ""))
      (newline)))
"""


def _run() -> dict[str, dict]:
    env = dict(os.environ)
    env["AURA_SANDBOX"] = "off"
    env["AURA_PIPELINE_STRICT"] = "0"
    env["AURA_PATH"] = str(ROOT / "lib")
    env["AURA_EVO_RING"] = "64"
    env.pop("AURA_TYPE_SCRATCH", None)  # default-on is the contract
    # The native tier is default-on and compiles on a background worker
    # that never unmaps code (#4682). On a busy CI runner that compile
    # still allocates env frames and malloc arenas during the old
    # S4500–S6000 window (cross-mode #7962/#7963). SYNC finishes each
    # body on the call that queues it, so the warmup absorbs the cache
    # and the measured window is the trial path itself.
    env["AURA_TIER_JIT_SYNC"] = "1"
    # The sample must be a completed full mark/sweep, not one incremental
    # slice: (gc-heap) returns #t when the collection ran, but the slice may
    # stop before the sweep, so the window measured shared garbage (#5739).
    env["AURA_GC_INCREMENTAL"] = "0"
    with tempfile.NamedTemporaryFile("w", suffix=".aura", delete=False) as f:
        f.write(_source())
        path = f.name
    try:
        proc = subprocess.run(
            [str(AURA_BIN), "--preset", "dev", path],
            capture_output=True,
            text=True,
            env=env,
            timeout=wait_utils.scaled_timeout(900),
        )
    finally:
        os.unlink(path)
    if proc.returncode != 0:
        raise AssertionError(
            f"aura exited {proc.returncode}\nstdout:\n{proc.stdout[-2000:]}\nstderr:\n{proc.stderr[-2000:]}"
        )
    samples: dict[str, dict] = {}
    trials = fails = None
    first_fail = None
    for line in proc.stdout.splitlines():
        match = re.match(r"^(S\d+) (\{.*\})$", line.strip())
        if match:
            samples[match.group(1)] = json.loads(match.group(2))
        elif line.startswith("TRIALS "):
            trials = int(line.split()[1])
        elif line.startswith("FAILS "):
            fails = int(line.split()[1])
        elif line.startswith("FIRST-FAIL "):
            first_fail = line.strip()
    for key in ("S1500", "S3000", "S4500", "S6000"):
        if key not in samples:
            raise AssertionError(f"missing {key} sample in aura output")
    if trials != 6000 or fails != 0:
        raise AssertionError(
            f"trial loop incomplete or failed: trials={trials} fails={fails}\n{first_fail or 'no FIRST-FAIL line'}"
        )
    return samples


class RebindLiveHeap(unittest.TestCase):
    def test_repeated_soft_rebinds_release_temporary_types(self) -> None:
        env = {**os.environ, "AURA_SANDBOX": "off"}
        env.pop("AURA_TYPE_SCRATCH", None)
        source = r"""
(set-code "(define (score x) (+ x 1))")
(eval-current)
(define (type-count) (hash-ref (stats:get "type-registry-stats") "size"))
(define i 0)
(while (< i 160)
  (let* ((delta (+ 1 (modulo i 5)))
         (body (string-append "(lambda (x) (+ x " (number->string delta) "))")))
    (if (eq? #t (mutate :rebind "score" body "apply")) #t (error "rebind failed"))
    (eval-current)
    (if (eq? #t (mutate :rebind "score" body "repeat")) #t (error "repeat failed"))
    (eval-current)
    (if (= (score 10) (+ 10 delta)) #t (error "incorrect rebound score")))
  (if (= i 20) (begin (display "WARM ") (display (type-count)) (newline)) #f)
  (set! i (+ i 1)))
(display "END ") (display (type-count)) (newline)
"""
        with tempfile.TemporaryDirectory() as tmp:
            script = Path(tmp) / "rebind.aura"
            script.write_text(source)
            proc = subprocess.run(
                [str(AURA_BIN), "--preset", "dev", str(script)],
                env=env,
                capture_output=True,
                text=True,
                timeout=wait_utils.scaled_timeout(60),
            )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        samples = re.findall(r"^(?:WARM|END) (\d+)$", proc.stdout, re.MULTILINE)
        self.assertEqual(len(samples), 2, proc.stdout)
        self.assertEqual(samples[1], samples[0], proc.stdout)


class EvoTrialLiveHeap(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.samples = _run()

    def test_structural_counters_bounded(self) -> None:
        a = self.samples["S4500"]
        b = self.samples["S6000"]
        self.assertLessEqual(
            b["subsystems"]["type_registry"]["live_objects"] - a["subsystems"]["type_registry"]["live_objects"], 8
        )
        self.assertLessEqual((b["hash_tables"] - b["hash_free"]) - (a["hash_tables"] - a["hash_free"]), 8)
        self.assertLessEqual(b["escape_gate_entries"] - a["escape_gate_entries"], 8)
        self.assertLessEqual(b["switch_snaps"] - a["switch_snaps"], 8)
        self.assertLessEqual(b["env_frames"] - a["env_frames"], 8)
        # #5722 added the closures counter to the memory-evidence JSON; it is a
        # structural count, so a steady-state run may not grow it unboundedly.
        self.assertLessEqual(b["closures"] - a["closures"], 8)

    def test_steady_state_heap_growth_is_noise(self) -> None:
        a = self.samples["S4500"]
        b = self.samples["S6000"]
        per_trial = (b["malloc_total_live_bytes"] - a["malloc_total_live_bytes"]) / 1500.0
        self.assertLess(
            per_trial,
            64.0,
            f"steady-state live heap grew {per_trial:.1f} B/trial "
            f"({a['malloc_total_live_bytes']} -> {b['malloc_total_live_bytes']})",
        )


def _s3_source() -> str:
    return r"""
(require "std/evo-core" all:)
(set-code "(define (score x) (+ x 1))")
(eval-current)
(define (tick i)
  (mutate :rebind "score"
          (string-append "(lambda (x) (+ x "
                         (number->string (+ 1 (modulo i 17)))
                         "))")
          "s3-type-reg")
  (eval-current)
  (let* ((cand (hash "id" (string-append "s3-type-reg-" (number->string i))
                     "delta" (+ 2 (modulo i 19))))
         (trial (evo:trial
                  cand
                  (hash "apply" (lambda (ctx c)
                                  (mutate :rebind "score"
                                          (string-append "(lambda (x) (+ x "
                                                         (number->string (hash-ref c "delta" 2))
                                                         "))")
                                          "s3-type-reg-trial")
                                  (eval-current)
                                  #t)
                        "evaluate" (lambda (c)
                                     (hash "objectives" (hash "val" (score 10))
                                           "constraints" (hash)
                                           "behavior" (hash)))))))
    (if (evo:trial-ok? trial) #t #f)))
(define (force-gc)
  (let loop ((n 0))
    (if (or (gc-heap) (>= n 16)) #t (loop (+ n 1)))))
(define (sample tag)
  (force-gc)
  (display tag) (display " ") (display (stats:get "engine:alloc-stats")) (newline))
(let loop ((i 0))
  (if (< i 100) (begin (tick i) (loop (+ i 1))) #t))
(sample "A")
(let loop ((i 100))
  (if (< i 400) (begin (tick i) (loop (+ i 1))) #t))
(sample "B")
"""


def _run_s3() -> dict[str, dict]:
    env = dict(os.environ)
    env["AURA_SANDBOX"] = "off"
    env["AURA_PIPELINE_STRICT"] = "0"
    env["AURA_PATH"] = str(ROOT / "lib")
    env.pop("AURA_TYPE_SCRATCH", None)
    env["AURA_TIER_JIT_SYNC"] = "1"
    env["AURA_GC_INCREMENTAL"] = "0"
    env["AURA_EVO_RING"] = "64"
    with tempfile.NamedTemporaryFile("w", suffix=".aura", delete=False) as f:
        f.write(_s3_source())
        path = f.name
    try:
        proc = subprocess.run(
            [str(AURA_BIN), "--preset", "dev", path],
            capture_output=True,
            text=True,
            env=env,
            timeout=wait_utils.scaled_timeout(300),
        )
    finally:
        os.unlink(path)
    if proc.returncode != 0:
        raise AssertionError(
            f"aura exited {proc.returncode}\nstdout:\n{proc.stdout[-2000:]}\nstderr:\n{proc.stderr[-2000:]}"
        )
    samples: dict[str, dict] = {}
    for line in proc.stdout.splitlines():
        match = re.match(r"^(A|B) (\{.*\})$", line.strip())
        if match:
            samples[match.group(1)] = json.loads(match.group(2))
    if "A" not in samples or "B" not in samples:
        raise AssertionError(f"missing A/B sample in aura output:\n{proc.stdout[-2000:]}")
    return samples


class S3TypeRegistryGrowth(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.samples = _run_s3()

    def test_eval_current_rebinds_keep_type_registry_bounded(self) -> None:
        a = self.samples["A"]["subsystems"]["type_registry"]["live_objects"]
        b = self.samples["B"]["subsystems"]["type_registry"]["live_objects"]
        self.assertLessEqual(
            b - a,
            8,
            f"type registry grew {b - a} objects over 300 S3 evo:trial rebinds ({a} -> {b})",
        )


if __name__ == "__main__":
    unittest.main()
