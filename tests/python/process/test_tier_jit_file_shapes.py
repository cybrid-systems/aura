#!/usr/bin/env python3
"""Issue #5969: file-mode tier reaches real hot functions.

The TW tier used to refuse a body that read any top-level binding
("unresolved free name"), refuse every named-let loop ("more than one
body"), and stand down whenever a sibling fiber body was evaluating
(#4758), which under serve meant it never armed. It also ran only on the
service's constructing thread, so a fiber worker body never tiered.

These probes drive the real binary and check:
  * a top-level value cell is a valid free read (TopCellLoad) and a later
    rebind does not leave the native body with the old value;
  * a named-let loop is compiled as one native function and runs native;
  * two concurrently evaluating fibers still tier their own bodies.
"""

from __future__ import annotations

import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
AURA_BIN = ROOT / "build" / "aura"

PROCESS_THEME = "jit"
PROCESS_TIMEOUT = 120
PROCESS_TIER = "fast"
CASES = (
    (5969, "top-level value global", "TierJitFileShapes.test_top_level_value_global"),
    (5969, "named let native loop", "TierJitFileShapes.test_named_let_loop"),
    (5969, "sibling fibers still tier", "TierJitFileShapes.test_sibling_fibers_tier"),
    (5969, "rebind retires native body", "TierJitFileShapes.test_rebind_retires"),
    (5988, "ineligible reason named", "TierJitFileShapes.test_ineligible_reasons_named"),
    (
        6181,
        "nonlocal set!/ordinary calls/JSON/atomic primitives tier natively",
        "TierJitFileShapes.test_service_tier_eligibility",
    ),
    (
        6181,
        "module handler closure through table call tiers natively",
        "TierJitFileShapes.test_module_handler_closure_tiers",
    ),
    (
        6215,
        "reclaim capture frames created by tier native calls",
        "TierJitFileShapes.test_tier_native_call_reclaims_env_frames",
    ),
    (
        6272,
        "mutually recursive named let tiers linearly",
        "TierJitFileShapes.test_mutual_named_let_tier_is_linear",
    ),
)

GLOBAL_PROBE = """\
(define N 60000)
(define (f-global)
  (let loop ((i 0) (s 0))
    (if (< i N) (loop (+ i 1) (+ s 2)) s)))
(define (run k) (if (> k 0) (begin (f-global) (run (- k 1))) #t))
(run 4)
(display (f-global)) (newline)
"""

NAMED_LET_PROBE = """\
(define (f-param n)
  (let loop ((i 0) (s 0))
    (if (< i n) (loop (+ i 1) (+ s 1)) s)))
(define (run k) (if (> k 0) (begin (f-param 60000) (run (- k 1))) #t))
(run 4)
(display (f-param 60000)) (newline)
"""

MUTUAL_NAMED_LET_PROBE = """\
(define (ws? c) (or (= c 32) (= c 10) (= c 13) (= c 9)))
(define (atom-char? c)
  (or (and (>= c 65) (<= c 90))
      (and (>= c 97) (<= c 122))
      (= c 45)))
(define (skip-ws s i)
  (if (and (< i (string-length s)) (ws? (string-ref s i)))
      (skip-ws s (+ i 1))
      i))
(define (tokenize s) (tokenize-from s 0 (list)))
(define (tokenize-from s i acc)
  (let loop ((i i) (acc acc))
    (let ((i (skip-ws s i)))
      (if (>= i (string-length s))
          (reverse acc)
          (let ((c (string-ref s i)))
            (cond
              ((= c 40) (loop (+ i 1) (cons "open" acc)))
              ((= c 41) (loop (+ i 1) (cons "close" acc)))
              ((atom-char? c) (tokenize-atom s i acc))
              (else (error "bad"))))))))
(define (tokenize-atom s i acc)
  (let loop ((j i))
    (if (and (< j (string-length s)) (atom-char? (string-ref s j)))
        (loop (+ j 1))
        (tokenize-from s j (cons (substring s i j) acc)))))
(define small "hello world foo")
(define big "abcdefghij klmnopqrst uvwxyzabcd efghijklmn opqrstuvwx yzabcdefgh ijklmnopqr stuvwxyzab cdefghijkl mnopqrstuv wxyzabcdef ghijklmnop qrstuvwxyz abcdefghij klmnopqrst uvwxyzabcd efghijklmn opqrstuvwx yzabcdefgh ijklmnopqr stuvwxyzab cdefghijkl mnopqrstuv")
(define (repeat n)
  (if (= n 0) 0
      (+ (length (tokenize small)) (repeat (- n 1)))))
(display (repeat 30)) (display " ") (display (length (tokenize big))) (newline)
"""

SIBLING_PROBE = """\
(define (add1 x) (+ x 1))
(define (run k acc) (if (> k 0) (run (- k 1) (add1 acc)) acc))
(define f1 (fiber:spawn (lambda () (run 2000 0))))
(define f2 (fiber:spawn (lambda () (run 2000 0))))
(display (fiber:join f1)) (display " ") (display (fiber:join f2)) (newline)
"""

REBIND_PROBE = """\
(define N 40)
(define (f) (+ N 2))
(define (run k) (if (> k 0) (begin (f) (run (- k 1))) #t))
(run 4)
(define N 100)
(display (f)) (newline)
"""


SERVICE_TIER_PROBE = """\
(define n 0)
(define s "")
(define (bump!) (set! n (+ n 1)) (set! s (string-append s "x")) n)
(define (helper x) (+ x 1))
(define (caller x) (helper x))
(define (jenc x) (json-encode x))
(define c (atomic:counter 0))
(define (abump) (atomic:add! c 1) (atomic:counter-value c))
(let loop ((i 0) (acc 0))
  (when (< i 200)
    (bump!)
    (set! acc (caller acc))
    (jenc (hash "i" i))
    (abump)
    (loop (+ i 1) acc)))
(display n) (display " ") (display (string-length s))
(display " ") (display (caller 40)) (display " ") (display (abump))
(display " ") (display (jenc (hash "a" 1))) (newline)
"""

MODULE_HANDLER_PROBE = """\
(require "mod2" all:)
(define handlers (hash "call" h-call "inc" h-inc))
(define c (atomic:counter 0))
(define (abump) (atomic:add! c 1) (atomic:counter-value c))
(let loop ((i 0))
  (when (< i 200)
    ((hash-ref handlers "call") i)
    ((hash-ref handlers "inc") i)
    (abump)
    (loop (+ i 1))))
(display ((hash-ref handlers "call") 1)) (display " ")
(display ((hash-ref handlers "inc") 1)) (display " ") (display (abump)) (newline)
"""

MODULE_HANDLER_SOURCE = """\
(export h-call h-inc)
(define (helper2 x) (+ x 5))
(define (h-call x) (helper2 x))
(define (h-inc x) (+ x 7))
"""

TIER_ENV_FRAME_PROBE = """\
(define N 20000)
(define (mk i) (lambda () i))
(define (loop n acc)
  (if (= n 0) acc
      (let ((f (mk n)))
        (loop (- n 1) (+ acc (f))))))
(define total (loop N 0))
(define c (hash-ref (engine:metrics) "compiler"))
(display total) (display " ")
(display (hash-ref c "env_frames_size_total" -1)) (display " ")
(display (hash-ref c "env_frames_live_total" -1)) (display " ")
(display (hash-ref c "env_frames_reclaimed_total" -1)) (newline)
"""


def run_probe(
    probe: str,
    extra_env: dict[str, str] | None = None,
    extra_files: dict[str, str] | None = None,
    timeout: float = PROCESS_TIMEOUT,
) -> tuple[int, str, str]:
    with tempfile.TemporaryDirectory() as workdir:
        path = Path(workdir) / "probe.aura"
        path.write_text(probe, encoding="utf-8")
        for fname, text in (extra_files or {}).items():
            (Path(workdir) / fname).write_text(text, encoding="utf-8")
        env = dict(os.environ)
        env["AURA_SANDBOX"] = "off"
        env["AURA_TIER_JIT"] = "1"
        env["AURA_TIER_JIT_HOT"] = "2"
        env["AURA_TIER_JIT_SYNC"] = "1"
        env["AURA_TIER_JIT_TRACE"] = "1"
        env["AURA_PERF_MAP"] = "1"
        env.pop("AURA_PIPELINE_STRICT", None)
        if extra_env:
            env.update(extra_env)
        proc = subprocess.Popen(
            [str(AURA_BIN), "--quiet", "--preset", "dev", str(path)],
            cwd=workdir,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            env=env,
        )
        stdout, stderr = proc.communicate(timeout=timeout)
        perf = Path("/tmp") / f"perf-{proc.pid}.map"
        perf_text = perf.read_text() if perf.exists() else ""
        perf.unlink(missing_ok=True)
        return proc.returncode, stdout or "", (stderr or "") + perf_text


INELIGIBLE_PROBE = """\
(define n 0)
(define (bump!) (set! n (+ n 1)))
(define (mkp x) (cons x x))
(define (callee x) (+ x 1))
(define (caller x) (callee x))
(define (mkvec x) (vector x))
(let loop ((i 0))
  (if (< i 200)
      (begin (bump!) (mkp i) (caller i) (mkvec i) (loop (+ i 1)))
      #f))
(display n) (newline)
"""


class TierJitFileShapes(unittest.TestCase):
    def test_top_level_value_global(self) -> None:
        rc, out, err = run_probe(GLOBAL_PROBE)
        text = out + err
        self.assertEqual(rc, 0, text[-1600:])
        self.assertIn("120000", out, text[-1600:])
        self.assertNotIn("unresolved free name: N", text, text[-1600:])
        self.assertRegex(text, r"\[tier4682\] loop \S+ prepared", text[-1600:])
        self.assertRegex(text, r"queued as \S*__tier5969__loop", text[-1600:])

    def test_named_let_loop(self) -> None:
        rc, out, err = run_probe(NAMED_LET_PROBE)
        text = out + err
        self.assertEqual(rc, 0, text[-1600:])
        self.assertIn("60000", out, text[-1600:])
        self.assertRegex(
            text,
            r"\[tier4682\] loop loop queued as \S*__tier5969__loop",
            text[-1600:],
        )
        self.assertIn("__tier5969__loop native call ok", err, text[-1600:])

    def test_mutual_named_let_tier_is_linear(self) -> None:
        # Sync tier-up compiles tokenize-atom.loop on the first call; the
        # mutual tokenize-from -> tokenize-atom reentry must not reset the
        # outer self cell or re-run through the interpreter exponentially.
        rc, out, err = run_probe(MUTUAL_NAMED_LET_PROBE, timeout=15)
        text = out + err
        self.assertEqual(rc, 0, text[-2000:])
        self.assertEqual(out.strip(), "90 23", text[-2000:])
        self.assertIn("tokenize-atom.loop prepared", err)
        self.assertIn("compiled", err)
        # Default async tier-up: after loop_hot=4 and publication, repeated
        # calls must still finish linearly with the same token counts.
        rc2, out2, err2 = run_probe(
            MUTUAL_NAMED_LET_PROBE,
            extra_env={"AURA_TIER_JIT_SYNC": "0"},
            timeout=15,
        )
        text2 = out2 + err2
        self.assertEqual(rc2, 0, text2[-2000:])
        self.assertEqual(out2.strip(), "90 23", text2[-2000:])
        self.assertIn("tokenize-atom.loop prepared", err2)
        self.assertIn("compiled", err2)

    def test_sibling_fibers_tier(self) -> None:
        for backend in ("thread", "scheduler"):
            rc, out, err = run_probe(SIBLING_PROBE, {"AURA_FIBER_BACKEND": backend})
            text = out + err
            self.assertEqual(rc, 0, f"{backend}: {text[-1600:]}")
            self.assertIn("2000 2000", out, f"{backend}: {text[-1600:]}")
            self.assertRegex(
                text,
                r"\[tier4682\] tw add1 (queued|ineligible)|__tier4682__add1",
                f"{backend}: {text[-1600:]}",
            )

    def test_rebind_retires(self) -> None:
        rc, out, err = run_probe(REBIND_PROBE)
        text = out + err
        self.assertEqual(rc, 0, text[-1600:])
        self.assertIn("102", out, text[-1600:])
        self.assertNotIn("42", out, text[-1600:])

    def test_ineligible_reasons_named(self) -> None:
        rc, out, err = run_probe(INELIGIBLE_PROBE, {"AURA_TIER_JIT_HOT": "1"})
        text = out + err
        self.assertEqual(rc, 0, text[-1600:])
        self.assertIn("200", out, text[-1600:])
        self.assertIn("zero-self body allocates heap ref (makes_ref)", text)
        self.assertIn("PrimCall outside the pure subset", text)
        self.assertIn("bump! native call ok", text)
        self.assertIn("caller native call ok", text)
        self.assertNotIn("sets a nonlocal", text)
        self.assertNotIn("Call is not a guarded self-call", text)
        rc_off, out_off, err_off = run_probe(INELIGIBLE_PROBE, {"AURA_TIER_JIT_HOT": "1", "AURA_TIER_JIT": "0"})
        self.assertEqual(rc_off, 0, (err_off or "")[-1200:])
        self.assertEqual(out_off, out)
        # The lowered-then-shape-refused path no longer emits a bare line
        # without a colon-qualified reason.
        self.assertNotRegex(
            text,
            r"\[tier4682\] (?:tw )?\S+ ineligible\n",
        )
        doc = (ROOT / "docs" / "tier-ineligible-5988.md").read_text(encoding="utf-8")
        for needle in ("pump!", "one-step!", "state-msg", "live-kernel-step", "send-new-chunks"):
            self.assertIn(needle, doc)

    def test_service_tier_eligibility(self) -> None:
        rc, out, err = run_probe(SERVICE_TIER_PROBE)
        text = out + err
        self.assertEqual(rc, 0, text[-2000:])
        self.assertEqual(out.strip(), '200 200 41 201 {"a":1}', text[-2000:])
        for fn in ("bump!", "caller", "jenc", "abump"):
            self.assertIn(f"[tier4682] {fn} native call ok", err, text[-2000:])
        rc_off, out_off, _err_off = run_probe(SERVICE_TIER_PROBE, {"AURA_TIER_JIT": "0"})
        self.assertEqual(rc_off, 0, (out_off or "")[-1200:])
        self.assertEqual(out_off, out)

    def test_module_handler_closure_tiers(self) -> None:
        rc, out, err = run_probe(
            MODULE_HANDLER_PROBE,
            extra_files={"mod2.aura": MODULE_HANDLER_SOURCE},
        )
        text = out + err
        self.assertEqual(rc, 0, text[-2000:])
        self.assertEqual(out.strip(), "6 8 201", text[-2000:])
        self.assertIn("h-call native call ok", err, text[-2000:])
        self.assertIn("h-inc native call ok", err, text[-2000:])
        self.assertIn("abump native call ok", err, text[-2000:])

    def test_tier_native_call_reclaims_env_frames(self) -> None:
        rc, out, err = run_probe(TIER_ENV_FRAME_PROBE, {"AURA_TIER_JIT_HOT": "1"})
        text = out + err
        self.assertEqual(rc, 0, text[-2000:])
        self.assertIn("loop native call ok", err, text[-2000:])
        parts = out.split()
        self.assertEqual(len(parts), 4, text[-2000:])
        self.assertEqual(parts[0], str(20000 * 20001 // 2), text[-2000:])
        slots, live, reclaimed = (int(x) for x in parts[1:])
        # The native loop calls a tree-walker closure that mints one capture
        # frame per iteration. Those frames are dead after the call returns;
        # the arena must reuse slots instead of retaining every allocation.
        self.assertLess(slots, 5000, text[-2000:])
        self.assertLess(live, 5000, text[-2000:])
        self.assertGreaterEqual(reclaimed, 15000, text[-2000:])


if __name__ == "__main__":
    unittest.main()
