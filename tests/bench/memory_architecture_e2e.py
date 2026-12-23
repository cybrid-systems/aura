#!/usr/bin/env python3
"""Issue #6114: end-to-end memory architecture / concurrency / RSS benchmark.

Runs:
  1. 64-module default-JIT + sandbox hot start (3 rounds, median wall ms,
     median peak RSS, startup/steady GC pause count from engine:metrics).
  2. 1,000-round module revision + FlatAST dense-edit steady-state loop
     (build/test_pmr_alloc_fiber_safe; parses RSS delta / epoch release).
  3. 1,000-round hot mutate:rebind over a 500-caller fan-in (default JIT).
  4. 8-thread cross-thread alloc/free chaos (build/test_region_heap_alloc).

Usage:
  python3 tests/bench/memory_architecture_e2e.py
  python3 tests/bench/memory_architecture_e2e.py --json-out /tmp/memory-e2e.json
"""

from __future__ import annotations

import argparse
import json
import os
import re
import statistics
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

import wait_utils

ROOT = Path(__file__).resolve().parents[2]
AURA = Path(os.environ.get("AURA_BIN") or ROOT / "build" / "aura")
TEST_PMR = ROOT / "build" / "test_pmr_alloc_fiber_safe"
TEST_HEAP = ROOT / "build" / "test_region_heap_alloc"


def _run_child(
    cmd: list[str],
    *,
    cwd: Path | None = None,
    env: dict[str, str] | None = None,
    timeout: float = 300.0,
) -> tuple[int, str, str, float, int]:
    with (
        tempfile.TemporaryFile(mode="w+", encoding="utf-8", errors="replace") as out_f,
        tempfile.TemporaryFile(mode="w+", encoding="utf-8", errors="replace") as err_f,
    ):
        proc = subprocess.Popen(cmd, cwd=cwd, env=env, stdout=out_f, stderr=err_f, text=True)
        timer = threading.Timer(timeout, proc.kill)
        timer.start()
        t0 = time.perf_counter()
        try:
            pid, status, rusage = os.wait4(proc.pid, 0)
            wall = time.perf_counter() - t0
        finally:
            timer.cancel()
        proc.returncode = os.waitstatus_to_exitcode(status)
        out_f.seek(0)
        err_f.seek(0)
        return proc.returncode, out_f.read(), err_f.read(), wall, int(rusage.ru_maxrss)


def bench_module64() -> dict:
    if not AURA.is_file():
        return {"ok": False, "error": f"missing {AURA}"}
    with tempfile.TemporaryDirectory(prefix="aura-memory-e2e-") as td:
        work = Path(td)
        for i in range(64):
            (work / f"m{i}.aura").write_text(f"(export f{i})\n(define (f{i} x) (+ x {i}))\n", encoding="utf-8")
        requires = "\n".join(f'(require "{work}/m{i}.aura" all:)' for i in range(64))
        calls = " ".join(f"(f{i} {i})" for i in range(64))
        main = (
            requires
            + "\n(define __mem_gc (engine:metrics 'gc))\n"
            + f"(display (+ {calls})) (newline)\n"
            + '(display "gc-pause-count=") '
            + '(display (hash-ref __mem_gc "gc-pause-count" 0)) (newline)\n'
        )
        main_path = work / "main.aura"
        main_path.write_text(main, encoding="utf-8")
        # Warm the content-addressed module cache once before measurement so
        # the median reflects hot-start, not a cold disk fill.
        _run_child([str(AURA), str(main_path)], timeout=wait_utils.scaled_timeout(120))
        runs: list[dict] = []
        for _ in range(3):
            rc, out, err, wall, rss_kb = _run_child([str(AURA), str(main_path)], timeout=wait_utils.scaled_timeout(120))
            gc_match = re.search(r"gc-pause-count=(\d+)", out)
            gc_count = int(gc_match.group(1)) if gc_match else -1
            runs.append(
                {
                    "rc": rc,
                    "wall_ms": round(wall * 1000.0, 1),
                    "peak_rss_kb": rss_kb,
                    "gc_pause_count": gc_count,
                    "stdout": out.strip(),
                    "stderr_tail": err[-300:],
                }
            )
        walls = [r["wall_ms"] for r in runs]
        rss = [r["peak_rss_kb"] for r in runs]
        gcs = [r["gc_pause_count"] for r in runs]
        ok = all(r["rc"] == 0 for r in runs) and all("4032" in r["stdout"] for r in runs) and all(g == 0 for g in gcs)
        return {
            "ok": ok,
            "rounds": runs,
            "median_wall_ms": round(statistics.median(walls), 1),
            "median_peak_rss_kb": int(statistics.median(rss)),
            "gc_pause_count": gcs,
        }


def bench_steady_1000() -> dict:
    if not TEST_PMR.is_file():
        return {"ok": False, "error": f"missing {TEST_PMR} (build test_pmr_alloc_fiber_safe)"}
    rc, out, err, wall, rss_kb = _run_child([str(TEST_PMR)], timeout=wait_utils.scaled_timeout(300))
    delta_match = re.search(r"6113: FlatAST 1000-round dense-edit rss_delta_kb=(-?\d+)", out)
    epoch_match = re.search(r"6113: module epoch 1000 revisions created=(\d+) released=(\d+)", out)
    summary_match = re.search(r"=== #2651/#2997: (\d+) passed, (\d+) failed ===", out)
    passed = int(summary_match.group(1)) if summary_match else -1
    failed = int(summary_match.group(2)) if summary_match else -1
    ok = (
        rc == 0
        and failed == 0
        and delta_match is not None
        and int(delta_match.group(1)) <= 1024
        and epoch_match is not None
        and int(epoch_match.group(1)) >= 1000
        and int(epoch_match.group(2)) >= 1000
    )
    return {
        "ok": ok,
        "rc": rc,
        "wall_s": round(wall, 2),
        "peak_rss_kb": rss_kb,
        "flatast_1000_round_rss_delta_kb": int(delta_match.group(1)) if delta_match else None,
        "module_epoch_1000_created": int(epoch_match.group(1)) if epoch_match else None,
        "module_epoch_1000_released": int(epoch_match.group(2)) if epoch_match else None,
        "passed": passed,
        "failed": failed,
        "stderr_tail": err[-300:],
    }


def bench_rebind_1000() -> dict:
    if not AURA.is_file():
        return {"ok": False, "error": f"missing {AURA}"}
    script = r"""
(define (mk n)
  (let loop ((i 0) (acc "(define g (lambda (x) (+ x 1)))\n"))
    (if (= i n) acc
        (loop (+ i 1)
              (string-append acc "(define c" (number->string i)
                             " (lambda (x) (+ (g x) " (number->string i) ")))\n")))))
(set-code (mk 500))
(eval-current)
(typecheck-current)
(mutate :rebind "g" "(lambda (x) (+ x 2))" "warm")
(define t0 (monotonic-ms))
(let loop ((i 0))
  (if (< i 1000)
      (begin
        (mutate :rebind "g"
                (string-append "(lambda (x) (+ x " (number->string (+ i 2)) "))") "t")
        (loop (+ i 1)))))
(display "rebind-ms=") (display (- (monotonic-ms) t0)) (newline)
"""
    with tempfile.TemporaryDirectory(prefix="aura-memory-rebind-") as td:
        path = Path(td) / "rebind.aura"
        path.write_text(script, encoding="utf-8")
        rc, out, err, wall, rss_kb = _run_child(
            [str(AURA), "--preset", "dev", str(path)], timeout=wait_utils.scaled_timeout(180)
        )
        match = re.search(r"rebind-ms=(\d+)", out)
        ok = rc == 0 and match is not None
        return {
            "ok": ok,
            "rc": rc,
            "wall_ms": round(wall * 1000.0, 1),
            "peak_rss_kb": rss_kb,
            "rebind_ms": int(match.group(1)) if match else None,
            "stdout": out.strip(),
            "stderr_tail": err[-300:],
        }


def bench_chaos() -> dict:
    if not TEST_HEAP.is_file():
        return {"ok": False, "error": f"missing {TEST_HEAP} (build test_region_heap_alloc)"}
    rc, out, err, wall, rss_kb = _run_child([str(TEST_HEAP)], timeout=wait_utils.scaled_timeout(120))
    chaos_ok = "PASS: chaos" in out and "PASS: StartupBumpArena" in out
    return {
        "ok": rc == 0 and chaos_ok,
        "rc": rc,
        "wall_s": round(wall, 2),
        "peak_rss_kb": rss_kb,
        "stdout": out.strip().splitlines(),
        "stderr_tail": err[-300:],
    }


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--json-out", default="")
    args = ap.parse_args()
    result = {
        "module64": bench_module64(),
        "steady_1000": bench_steady_1000(),
        "rebind_1000": bench_rebind_1000(),
        "chaos": bench_chaos(),
    }
    print("| Scenario | Result | Median wall / wall | Peak RSS | Startup GC | Notes |")
    print("|---|---|---:|---:|---:|---|")
    m = result["module64"]
    print(
        f"| 64-module hot start (3 runs) | {'PASS' if m.get('ok') else 'FAIL'} | "
        f"{m.get('median_wall_ms', 'n/a')} ms | {m.get('median_peak_rss_kb', 'n/a')} KB | "
        f"{m.get('gc_pause_count', 'n/a')} | default JIT + sandbox |"
    )
    s = result["steady_1000"]
    print(
        f"| 1000-round module/FlatAST steady | {'PASS' if s.get('ok') else 'FAIL'} | "
        f"{s.get('wall_s', 'n/a')} s | {s.get('peak_rss_kb', 'n/a')} KB | n/a | "
        f"FlatAST delta={s.get('flatast_1000_round_rss_delta_kb', 'n/a')} KB, "
        f"epochs {s.get('module_epoch_1000_created', 'n/a')}/"
        f"{s.get('module_epoch_1000_released', 'n/a')} |"
    )
    r = result["rebind_1000"]
    print(
        f"| 1000-round mutate:rebind (500 callers) | {'PASS' if r.get('ok') else 'FAIL'} | "
        f"{r.get('wall_ms', 'n/a')} ms ({r.get('rebind_ms', 'n/a')} ms rebind) | "
        f"{r.get('peak_rss_kb', 'n/a')} KB | n/a | default JIT |"
    )
    c = result["chaos"]
    print(
        f"| 8-thread cross-thread steal/free chaos | {'PASS' if c.get('ok') else 'FAIL'} | "
        f"{c.get('wall_s', 'n/a')} s | {c.get('peak_rss_kb', 'n/a')} KB | n/a | "
        f"RegionHeap MPSC |"
    )
    if args.json_out:
        Path(args.json_out).write_text(json.dumps(result, indent=2), encoding="utf-8")
    return 0 if all(v.get("ok") for v in result.values()) else 1


if __name__ == "__main__":
    sys.exit(main())
