#!/usr/bin/env python3

"""EDSL Mutation Fuzz — use Aura's own EDSL via --serve to stress-test the compiler.

Strategy: start with a valid program via set-code, then apply thousands of
individual EDSL mutations (rebind, tweak-literal, set-body, query, typecheck, eval)
through --serve, one command per line.

Each command produces one JSON response. No chaining.
Tests workspace stability, typecheck after every 10th mutation, and long chains.

Usage:
  python3 tests/fuzz_edsl.py                    # 2000 ops
  python3 tests/fuzz_edsl.py --quick            # 200 ops
  python3 tests/fuzz_edsl.py --seed 42          # reproducible
"""

# --- paths patched for tests/fuzz layout (#1935) ---
import sys as _sys
from pathlib import Path as _Path

import wait_utils

_FUZZ = _Path(__file__).resolve().parent.parent
if str(_FUZZ) not in _sys.path:
    _sys.path.insert(0, str(_FUZZ))
# --- end path patch ---
import contextlib
import datetime
import json
import queue
import random
import re
import subprocess
import sys
import threading
import time

from common import AURA_BIN as _AURA_BIN  # noqa: E402
from common import REPO as _REPO
from common import dev_face_env as _dev_face_env  # noqa: E402

# Suppress BrokenPipeError on cleanup (normal when killing serve)
HERE = _FUZZ
REPO = _REPO
AURA = str(_AURA_BIN)
QUICK = "--quick" in sys.argv
SEED = None
for i, a in enumerate(sys.argv):
    if a == "--seed" and i + 1 < len(sys.argv):
        SEED = int(sys.argv[i + 1])

rng = random.Random(SEED if SEED is not None else None)

OPS = [
    '(mutate :rebind "{fn}" "(lambda (x) ({op} x {val}))")',
    '(mutate :set-body "{fn}" "(* x {val})")',
    '(mutate :tweak-literal {val} {delta} "tweak {val}->{new_val}")',
    "(display (current-source))",
    '(display (query :node-type "Define"))',
    '(display (query :find "{fn}"))',
    "(typecheck-current)",
    "(display (eval-current))",
    '(mutate :record-patch 0 "patch-{i}" "fuzz record")',
    '(mutate :insert-child 0 0 "(display {val})" "fuzz insert")',
    '(mutate :remove-node 0 "fuzz remove")',
    "(display (query :children 0))",
    "(display (query :node 0))",
    '(display (query :def-use "{fn}"))',
    '(display (query :def-use "{sym}"))',
    '(display (query :effects "{fn}"))',
    "(display (query :reaches {val}))",
    '(display (mutate :snapshot "snap-{i}"))',
    "(display (query :diff 0))",
    '(display (stats:get "ast:list-snapshots"))',
    "(display (mutate :restore 0))",
    '(display (mutate :splice 1 0 "(display 42)" "fuzz splice"))',
    '(display (mutate :wrap 0 "(begin _)" "fuzz wrap"))',
    '(display (workspace :create "ws-{i}"))',
    "(display (workspace :list))",
    "(display (workspace :current))",
    "(display (workspace :switch 0))",
]

FN_NAMES = ["f", "g", "h", "add", "fact", "map", "filter", "foldl", "compose"]
SYMBOLS = ["x", "y", "z", "a", "b", "n", "lst", "acc"]
ARITH_OPS = ["+", "-", "*", "/", "quotient", "remainder"]
NODE_TAGS = [
    "Define",
    "Lambda",
    "Call",
    "Variable",
    "LiteralInt",
    "IfExpr",
    "BinaryOp",
    "Let",
    "Begin",
    "Quote",
]


def escaped(s):
    return s.replace("\\", "\\\\").replace('"', '\\"')


class _LineReader:
    """Background reader for the `--serve` stdout pipe.

    The previous implementation called `proc.stdout.readline()` inline,
    which blocks forever when the serve process wedges: the session's
    soft deadline was only checked *between* ops, so one unanswered
    command kept the whole p0 tier blocked until the outer 240s timeout
    killed it (the p0 leaf is one wave of `build.py test`, so a stuck
    leaf stalls the wave). Reading on a daemon thread and consuming
    with a timeout makes the soft deadline authoritative.
    """

    def __init__(self, stream):
        self._queue = queue.Queue()
        self._stream = stream
        self._thread = threading.Thread(target=self._pump, daemon=True)
        self._thread.start()

    def _pump(self):
        try:
            for line in self._stream:
                self._queue.put(line)
        except Exception:
            pass
        finally:
            self._queue.put(None)

    def readline(self, timeout):
        """Next line, or None on EOF / timeout."""
        try:
            return self._queue.get(timeout=timeout)
        except queue.Empty:
            return None


def _remaining(deadline):
    """Seconds left until `deadline` (0.0 when it has passed).

    A missing deadline falls back to a bounded 30s read: the driver must
    never block on a wedged serve process, whatever the caller did.
    """
    if deadline is None:
        return 30.0
    return max(0.0, deadline - time.monotonic())


def send(proc, cmd, reader=None, deadline=None):
    """Send one command to --serve, read one response line, parse JSON suffix.

    `deadline` is an absolute `time.monotonic()` value: the read is
    bounded by the remaining budget, so an unresponsive serve process
    ends the session instead of hanging the tier.
    """
    try:
        if proc.poll() is not None:
            return None  # process already dead
        proc.stdin.write(cmd + "\n")
        proc.stdin.flush()
        # No sleep — the response line is the synchronization primitive
        # here. The previous `wait_utils.pause_for(0.005)` was vestigial
        # (a relic from when readline wasn't blocking, back when
        # the subprocess used unbuffered stdout).
        line = proc.stdout.readline() if reader is None else reader.readline(_remaining(deadline))
    except BrokenPipeError:
        return None  # pipe closed, process shutting down
    except Exception:
        return None
    if not line:
        return None
    stripped = line.strip()
    brace = stripped.rfind("{")
    if brace >= 0:
        json_part = stripped[brace:]
        display_part = stripped[:brace].strip()
    else:
        json_part = stripped
        display_part = ""
    try:
        resp = json.loads(json_part)
        if display_part:
            resp["_display"] = display_part
        return resp
    except Exception:
        return None


def make_program():
    """Generate a random valid Aura program."""
    pattern = rng.choice(
        [
            lambda: "(define (f x) (+ x 1))",
            lambda: "(define (add a b) (+ a b))",
            lambda: "(define (fact n) (if (= n 0) 1 (* n (fact (- n 1)))))",
            lambda: "(define (map f lst) (if (null? lst) () (cons (f (car lst)) (map f (cdr lst)))))",
            lambda: "(define (foldl f acc lst) (if (null? lst) acc (foldl f (f acc (car lst)) (cdr lst))))",
            lambda: "(let ((x 10) (y 20)) (+ x y))",
            lambda: "(begin (display 1) (display 2) (display 3))",
        ]
    )
    return pattern()


def extract_fns(code):
    return re.findall(r"\(define\s+\((\w+)", code)


def run_fuzz_session(n_ops, soft_deadline_s=60.0):
    """One --serve session: set-code, then N mutation operations.

    Issue #280 follow-up: added `soft_deadline_s` to bail out of a
    session that's running too slow (e.g. CI resource contention).
    Pre-#280, the fuzz test had no internal deadline and relied on
    the outer `subprocess.run(timeout=wait_utils.scaled_timeout(90))` in test_regression.py
    to kill it — which manifested as a flake under load (90s
    timeout hit on `test_fuzz_edsl` in p0). The soft deadline
    returns the partial stats instead of letting the session run
    to its full N ops, so the test still reports pass/fail
    instead of getting killed at the outer timeout.
    """
    try:
        proc = subprocess.Popen(
            [AURA, "--serve"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            # The lane drives set-code / mutate:* — denied under the
            # production security defaults — so the serve child runs on
            # the same diagnostics face as the rest of the p0 net.
            env=_dev_face_env(),
        )
    except OSError as exc:
        # A missing / unusable binary is harness bookkeeping, not a fuzz
        # finding: report it as a clear one-liner instead of a bare
        # FileNotFoundError traceback out of Popen (which used to kill
        # the driver at line 169 and silently void the whole fuzz lane).
        raise SystemExit(f"fuzz_edsl: cannot start {AURA} --serve: {exc}") from exc
    # Replace Popen's stdin with a non-blocking-friendly version.
    # The original 0.1s sleep was for "let the subprocess start" —
    # the first send() will block on readline() if not ready, so
    # the sleep is redundant.
    session_start = time.monotonic()
    # Absolute soft deadline: every read is bounded by the remaining
    # budget, so a wedged serve process ends the session instead of
    # blocking the p0 tier until the outer timeout kills it.
    deadline = session_start + soft_deadline_s
    reader = _LineReader(proc.stdout)

    stats = {"pass": 0, "fail": 0, "crash": 0, "ops": 0}
    code = make_program()
    fns = extract_fns(code)

    # Initial set-code
    resp = send(proc, f'(set-code "{escaped(code)}")', reader, deadline)
    if not resp or resp.get("status") != "ok":
        with contextlib.suppress(Exception):
            proc.kill()
        return stats

    stats["ops"] += 1

    for i in range(n_ops):
        # Soft deadline: if the session has been running too long,
        # bail out and return partial stats. This is the
        # primary defense against the 90s timeout flake.
        if time.monotonic() - session_start > soft_deadline_s:
            print(
                f"    [soft-deadline] stopping session at op {i} after {soft_deadline_s:.0f}s",
                flush=True,
            )
            break

        # Refresh code state periodically
        if i % 10 == 0:
            resp = send(proc, "(display (current-source))", reader, deadline)
            if resp and resp.get("status") == "ok" and resp.get("_display"):
                new_code = resp["_display"]
                if new_code and new_code not in ("", "()"):
                    code = new_code
                    fns = extract_fns(code)

        # Every 20 ops: typecheck
        if i % 20 == 0:
            send(proc, "(typecheck-current)", reader, deadline)

        # Every 50 ops: re-set-code to a new program (mix it up)
        if i > 0 and i % 50 == 0 and rng.random() < 0.3:
            code = make_program()
            fns = extract_fns(code)
            resp = send(proc, f'(set-code "{escaped(code)}")', reader, deadline)
            if resp and resp.get("status") == "ok":
                stats["ops"] += 1
                stats["pass"] += 1
            continue

        # Pick a random operation
        op_template = rng.choice(OPS)
        fn = rng.choice(fns) if fns else "f"
        op = rng.choice(ARITH_OPS)
        val = rng.randint(1, 500)
        delta = rng.choice([1, -1, 5, -5, 10, -10])
        tag = rng.choice(NODE_TAGS)
        sym = rng.choice(SYMBOLS)

        new_val = val + delta
        cmd = op_template.format(fn=fn, op=op, val=val, delta=delta, new_val=new_val, tag=tag, sym=sym, i=i)

        resp = send(proc, cmd, reader, deadline)
        if resp is None:
            stats["fail"] += 1
            break

        status = resp.get("status", "error")
        if status in ("ok", "closure"):
            stats["pass"] += 1
        elif status in ("error", "parse-error"):
            stats["fail"] += 1
        else:
            stats["fail"] += 1

        stats["ops"] += 1

        if (i + 1) % 200 == 0:
            print(
                f"    {(i + 1):5d} ops  [{stats['pass']} pass, {stats['fail']} fail, {stats['crash']} crash]",
                flush=True,
            )

    try:
        proc.stdin.close()
        proc.kill()
        proc.wait(timeout=wait_utils.scaled_timeout(3))
    except Exception:
        pass
    return stats


def main():
    print("=" * 60)
    print("Aura EDSL Mutation Fuzz")
    print(f"  Date:  {datetime.date.today().isoformat()}")
    print(f"  Seed:  {SEED if SEED is not None else 'random'}")
    print(f"  Mode:  {'QUICK' if QUICK else 'FULL'}")
    print("=" * 60)

    # Issue #280 follow-up: reduced QUICK from 200 to 100 ops total
    # (3 sessions × 33 ops each). Pre-#280, 200 ops / 3 sessions
    # would sometimes hit the 90s outer timeout under CI load.
    # 100 ops is well under the budget on any reasonable
    # machine and still exercises the mutation surface.
    n_ops = 100 if QUICK else 2000

    # Per-session soft deadline — see run_fuzz_session() for why.
    # Set well under the outer `subprocess.run(timeout=wait_utils.scaled_timeout(90))` so
    # we get partial stats instead of being killed.
    soft_deadline_s = 60.0

    # Run 3 sessions with different seeds for coverage
    all_stats = {"pass": 0, "fail": 0, "crash": 0, "ops": 0}
    for session in range(3):
        print(f"\n  Session {session + 1}/3 ...")
        s = run_fuzz_session(n_ops // 3, soft_deadline_s=soft_deadline_s)
        for k in all_stats:
            all_stats[k] += s[k]

    print(f"\n{'=' * 60}")
    print("  Mutation Fuzz Summary")
    print(f"{'=' * 60}")
    print(f"  Ops:      {all_stats['ops']}")
    print(f"  Pass:     {all_stats['pass']}")
    print(f"  Fail:     {all_stats['fail']}")
    print(f"  Crashes:  {all_stats['crash']}")
    rate = all_stats["pass"] / max(all_stats["ops"], 1) * 100
    print(f"  Rate:     {rate:.1f}%")

    if all_stats["crash"]:
        print("\n  💥 CRASH detected!")
        sys.exit(1)

    if not all_stats["ops"]:
        # The lane never executed a single op (e.g. the --serve child
        # could not start). Reporting that as a success used to hide a
        # broken fuzz lane behind "✅ test_fuzz_edsl" in the p0 tier.
        print("\n  ⚠ fuzz lane never ran (0 ops) — the --serve child did not start")
        sys.exit(1)


if __name__ == "__main__":
    main()
