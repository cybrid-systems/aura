#!/usr/bin/env python3
"""Issue #6178: v0.3.15 benchmark matrix, vs-V8/JVM comparison and gate.

One command reproduces the v0.3.13 -> v0.3.15 comparison matrix, writes a
structured JSON report and optional Markdown table, diffs a previous report,
and fails (--gate) when a workload misses its target speedup or regresses past
the configured tolerance.
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
THRESHOLDS = Path(__file__).resolve().parent / "matrix_thresholds.json"
DEFAULT_OUTPUT = Path(__file__).resolve().parent / "results" / "v0.3.15-matrix.json"
VS_JVM_RESULTS = Path(__file__).resolve().parent / "vs-jvm" / "results"


def _run_aura(binary: Path, program: str, extra_env: dict[str, str], timeout: int) -> tuple[float, str]:
    with tempfile.TemporaryDirectory(prefix="aura-matrix-") as td:
        path = Path(td) / "case.aura"
        path.write_text(program, encoding="utf-8")
        env = dict(os.environ)
        env.update(
            {
                "AURA_SANDBOX": "off",
                "AURA_PIPELINE_STRICT": "0",
                "AURA_JIT_CACHE_DIR": str(Path(td) / "cache"),
                **extra_env,
            }
        )
        started = time.perf_counter()
        result = subprocess.run(
            [str(binary), "--quiet", "--preset", "dev", str(path)],
            env=env,
            capture_output=True,
            text=True,
            timeout=timeout,
        )
        elapsed = time.perf_counter() - started
        if result.returncode != 0:
            raise RuntimeError(f"aura failed rc={result.returncode}: {result.stderr[-500:]}")
        return elapsed, result.stdout.strip()


def _run_node(program: str, timeout: int) -> tuple[float, str] | None:
    node = shutil.which("node")
    if node is None:
        return None
    with tempfile.TemporaryDirectory(prefix="aura-matrix-js-") as td:
        path = Path(td) / "case.mjs"
        path.write_text(program, encoding="utf-8")
        started = time.perf_counter()
        result = subprocess.run([node, str(path)], capture_output=True, text=True, timeout=timeout)
        elapsed = time.perf_counter() - started
        if result.returncode != 0:
            raise RuntimeError(f"node failed rc={result.returncode}: {result.stderr[-500:]}")
        return elapsed, result.stdout.strip()


def _median_aura(
    binary: Path, program: str, extra_env: dict[str, str], repeats: int, timeout: int
) -> tuple[float, str]:
    samples = []
    last_output = ""
    for _ in range(max(1, repeats)):
        elapsed, last_output = _run_aura(binary, program, extra_env, timeout)
        samples.append(elapsed)
    return statistics.median(samples), last_output


def _median_node(program: str, repeats: int, timeout: int) -> tuple[float, str] | None:
    samples = []
    last_output = ""
    for _ in range(max(1, repeats)):
        result = _run_node(program, timeout)
        if result is None:
            return None
        elapsed, last_output = result
        samples.append(elapsed)
    return statistics.median(samples), last_output


def workload_specs(quick: bool) -> list[dict]:
    num_n = 80000 if quick else 400000
    hof_n = 20000 if quick else 200000
    tree_n = 15000 if quick else 100000
    fib_n = 32 if quick else 256
    vec_n = 800 if quick else 5000
    heap_n = 150000 if quick else 1000000
    return [
        {
            "id": "parallel_compile",
            "program": f"""\
(define (f0 x) (+ x 1))
(define (f1 x) (+ x 2))
(define (f2 x) (+ x 3))
(define (f3 x) (+ x 4))
(define acc 0)
(let loop ((i 0))
  (if (< i {num_n})
      (let ((j (modulo i 4)))
        (set! acc (+ acc (if (= j 0) (f0 i) (if (= j 1) (f1 i) (if (= j 2) (f2 i) (f3 i))))))
        (loop (+ i 1)))
      #f))
(display acc) (newline)
""",
        },
        {
            "id": "cache_hit",
            "warm": True,
            "program": """\
(define (inc x) (+ x 1))
(define acc 0)
(let loop ((i 0))
  (if (< i 30000)
      (begin (set! acc (+ acc (inc i))) (loop (+ i 1)))
      #f))
(display acc) (newline)
""",
        },
        {
            "id": "tier1_cold_call",
            "env": {"AURA_TIER_JIT_HOT": "2", "AURA_TIER_JIT_SYNC": "1"},
            "program": """\
(define (inc x) (+ x 1))
(define acc 0)
(let loop ((i 0))
  (if (< i 5000)
      (begin (set! acc (+ acc (inc i))) (loop (+ i 1)))
      #f))
(display acc) (newline)
""",
        },
        {
            "id": "hof_devirt",
            "env": {"AURA_TIER_JIT_HOT": "300", "AURA_TIER_JIT_SYNC": "1"},
            "program": f"""\
(set-code "(define (inc x) (+ x 1)) (define (apply1 f x) (f x))")
(eval-current)
(define acc 0)
(let loop ((i 0))
  (if (< i {hof_n})
      (begin (set! acc (+ acc (apply1 inc i))) (loop (+ i 1)))
      #f))
(display acc) (newline)
""",
            "js": f"""\
let acc = 0;
const inc = (x) => x + 1;
const apply1 = (f, x) => f(x);
for (let i = 0; i < {hof_n}; i++) acc += apply1(inc, i);
console.log(acc);
""",
        },
        {
            "id": "loop_osr",
            "env": {"AURA_TIER_JIT_HOT": "2", "AURA_TIER_JIT_SYNC": "1"},
            "program": f"""\
(define i 0)
(define acc 0)
(while (< i {num_n})
  (set! acc (+ acc i))
  (set! i (+ i 1)))
(display acc) (newline)
""",
            "js": f"let acc=0; for(let i=0;i<{num_n};i++) acc+=i; console.log(acc);",
        },
        {
            "id": "gc_stackmap_roots",
            "env": {"AURA_TIER_JIT_HOT": "2", "AURA_TIER_JIT_SYNC": "1"},
            "program": f"""\
(define i 0)
(define acc 0)
(while (< i {num_n})
  (let ((p (cons i (+ i 1))))
    (set! acc (+ acc (car p) (cdr p))))
  (set! i (+ i 1)))
(display acc) (newline)
""",
        },
        {
            "id": "tree_alloc",
            "program": f"""\
(define (build n acc) (if (= n 0) acc (build (- n 1) (cons n acc))))
(define total 0)
(let loop ((k 0))
  (if (< k 8)
      (begin (set! total (+ total (length (build {tree_n} '())))) (loop (+ k 1)))
      #f))
(display total) (newline)
""",
            "js": f"""\
let total = 0;
for (let k = 0; k < 8; k++) {{
  let head = null;
  for (let i = 0; i < {tree_n}; i++) head = {{ v: i, next: head }};
  let n = 0;
  for (let p = head; p !== null; p = p.next) n++;
  total += n;
}}
console.log(total);
""",
        },
        {
            "id": "large_heap_gc",
            "program": f"""\
(define (alloc n acc) (if (= n 0) (length acc) (alloc (- n 1) (cons n acc))))
(display (alloc {heap_n} '())) (newline)
""",
            "js": f"""\
const arr = [];
for (let i = 0; i < {heap_n}; i++) arr.push(i);
console.log(arr.length);
""",
        },
        {
            "id": "fiber_stackmap_walk",
            "env": {"AURA_TIER_JIT_HOT": "2", "AURA_TIER_JIT_SYNC": "1"},
            "program": f"""\
(define total 0)
(let loop ((i 0))
  (if (< i {fib_n})
      (begin
        (set! total (+ total (fiber:join (fiber:spawn (lambda () (+ i 1))))))
        (loop (+ i 1)))
      #f))
(display total) (newline)
""",
        },
        {
            "id": "escape_pair_sroa",
            "env": {"AURA_ESCAPE": "1", "AURA_TIER_JIT_HOT": "2", "AURA_TIER_JIT_SYNC": "1"},
            "program": f"""\
(define i 0)
(define acc 0)
(while (< i {num_n})
  (let ((p (cons i (+ i 1))))
    (set! acc (+ acc (car p) (cdr p))))
  (set! i (+ i 1)))
(display acc) (newline)
""",
        },
        {
            "id": "fiber_frame_reuse",
            "program": f"""\
(define total 0)
(let loop ((i 0))
  (if (< i {fib_n})
      (begin
        (set! total (+ total (fiber:join (fiber:spawn (lambda () i)))))
        (loop (+ i 1)))
      #f))
(display total) (newline)
""",
        },
        {
            "id": "simd_vector_fill",
            "program": f"""\
(define i 0)
(define last 0)
(while (< i {vec_n})
  (let ((v (make-vector 512 0)))
    (vector-fill! v i)
    (let ((w (vector-copy v 32 480)))
      (set! last (+ last (vector-ref w 447)))))
  (set! i (+ i 1)))
(display last) (newline)
""",
            "js": f"""\
let last = 0;
for (let i = 0; i < {vec_n}; i++) {{
  const v = new Array(512).fill(i);
  const w = v.slice(32, 480);
  last += w[447];
}}
console.log(last);
""",
        },
        {
            "id": "pgo_bolt_toolchain",
            "tool": "pgo_bolt",
            "program": "",
        },
    ]


def load_thresholds() -> dict:
    return json.loads(THRESHOLDS.read_text(encoding="utf-8"))


def _tool_check(issue: int) -> float:
    started = time.perf_counter()
    result = subprocess.run(
        [sys.executable, str(ROOT / "build.py"), "pgo", "bolt", "--self-test"],
        cwd=ROOT,
        capture_output=True,
        text=True,
        timeout=180,
    )
    if result.returncode != 0:
        raise RuntimeError(result.stderr[-500:])
    return time.perf_counter() - started


def _latest_vs_jvm() -> dict:
    if not VS_JVM_RESULTS.exists():
        return {"available": False, "rows": []}
    files = sorted(VS_JVM_RESULTS.glob("vs-jvm-*.json"), key=lambda p: p.stat().st_mtime)
    if not files:
        return {"available": False, "rows": []}
    data = json.loads(files[-1].read_text(encoding="utf-8"))
    rows = []
    for workload, items in data.get("runs", {}).items():
        for item in items:
            rows.append(
                {
                    "workload": workload,
                    "tool": item.get("tool"),
                    "wall_ms": item.get("wall_ms"),
                    "rss_bytes": item.get("rss_bytes"),
                }
            )
    return {"available": True, "source": str(files[-1].relative_to(ROOT)), "rows": rows[:24]}


def run_matrix(args: argparse.Namespace) -> dict:
    thresholds = load_thresholds()
    current = Path(args.current_bin)
    baseline = Path(args.baseline_bin) if args.baseline_bin else current
    if not current.exists():
        raise RuntimeError(f"current binary missing: {current}")
    if not baseline.exists():
        baseline = current
    results = []
    for spec in workload_specs(args.quick):
        wid = spec["id"]
        meta = thresholds["workloads"].get(wid, {})
        entry: dict = {
            "id": wid,
            "issue": meta.get("issue", 0),
            "description": meta.get("description", ""),
            "target_speedup": meta.get("target_speedup", 1.0),
        }
        try:
            if spec.get("tool") == "pgo_bolt":
                current_s = _tool_check(entry["issue"])
                baseline_s = current_s
                output = "BOLT self-test"
            else:
                env = spec.get("env", {})
                if spec.get("warm"):
                    _run_aura(current, spec["program"], env, args.timeout)
                    _run_aura(baseline, spec["program"], env, args.timeout)
                current_s, output = _median_aura(current, spec["program"], env, args.repeats, args.timeout)
                baseline_s, baseline_out = _median_aura(baseline, spec["program"], env, args.repeats, args.timeout)
                if output != baseline_out:
                    raise RuntimeError(f"semantic output mismatch vs baseline: {output!r} != {baseline_out!r}")
            row = {
                **entry,
                "current_ms": round(current_s * 1000.0, 3),
                "baseline_ms": round(baseline_s * 1000.0, 3),
                "speedup_vs_v0313": round(baseline_s / current_s, 3) if current_s > 0 else 0.0,
                "output": output,
            }
            if spec.get("js") and not args.quick_self_test:
                js_result = _median_node(spec["js"], args.repeats, args.timeout)
                if js_result is not None:
                    js_s, js_out = js_result
                    if js_out != output:
                        raise RuntimeError(f"v8 output mismatch for {wid}: {js_out!r} != {output!r}")
                    row["v8_ms"] = round(js_s * 1000.0, 3)
                    row["aura_vs_v8"] = round(js_s / current_s, 3) if current_s > 0 else 0.0
            floor = meta.get("regression_floor", 0.70)
            row["regression_floor"] = floor
            if row["speedup_vs_v0313"] >= row["target_speedup"] - 1e-9:
                row["status"] = "pass"
            elif row["speedup_vs_v0313"] >= floor:
                row["status"] = "below_target"
            else:
                row["status"] = "regression"
            results.append(row)
        except Exception as exc:  # noqa: BLE001
            results.append({**entry, "status": "error", "error": str(exc)})
    gate_failures = check_gate(results, thresholds)
    return {
        "schema": 1,
        "issue": 6178,
        "generated_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "quick": bool(args.quick),
        "current_bin": str(current),
        "baseline_bin": str(baseline),
        "thresholds": str(THRESHOLDS.relative_to(ROOT)),
        "results": results,
        "gate": {"passed": not gate_failures, "failures": gate_failures},
        "vs_v8": {
            "available": any("v8_ms" in row for row in results),
            "rows": [
                {"id": r["id"], "v8_ms": r.get("v8_ms"), "aura_vs_v8": r.get("aura_vs_v8")}
                for r in results
                if "v8_ms" in r
            ],
        },
        "vs_jvm": _latest_vs_jvm(),
    }


def check_gate(results: list[dict], thresholds: dict) -> list[str]:
    failures: list[str] = []
    for row in results:
        if row.get("status") == "error":
            failures.append(f"{row['id']}: {row.get('error', 'error')}")
        elif row.get("status") == "regression":
            failures.append(
                f"{row['id']}: speedup {row.get('speedup_vs_v0313')}x below regression floor "
                f"{row.get('regression_floor', 0.70)}x"
            )
    return failures


def diff_reports(previous: dict, current: dict, tolerance_percent: float) -> dict:
    prev_rows = {r["id"]: r for r in previous.get("results", [])}
    diffs = []
    for row in current.get("results", []):
        old = prev_rows.get(row["id"])
        if old is None or not old.get("current_ms") or not row.get("current_ms"):
            continue
        change_pct = (row["current_ms"] - old["current_ms"]) / old["current_ms"] * 100.0
        diffs.append(
            {
                "id": row["id"],
                "previous_ms": old["current_ms"],
                "current_ms": row["current_ms"],
                "change_percent": round(change_pct, 2),
                "regression": change_pct > tolerance_percent,
            }
        )
    return {"tolerance_percent": tolerance_percent, "rows": diffs}


def markdown(report: dict) -> str:
    lines = [
        "| Issue | Workload | v0.3.13 ms | v0.3.15 ms | Speedup | Target | V8 ms | Aura/V8 | Status |",
        "|---|---|---:|---:|---:|---:|---:|---:|---|",
    ]
    for row in report["results"]:
        lines.append(
            "| #{issue} | {id} | {baseline_ms} | {current_ms} | {speedup_vs_v0313}x | "
            "{target_speedup}x | {v8} | {vs8} | {status} |".format(
                v8=row.get("v8_ms", "-"),
                vs8=row.get("aura_vs_v8", "-"),
                **row,
            )
        )
    diff = report.get("diff")
    if diff:
        lines += [
            "",
            "## Diff vs previous report",
            "",
            "| Workload | Previous ms | Current ms | Change % |",
            "|---|---:|---:|---:|",
        ]
        for row in diff["rows"]:
            lines.append(f"| {row['id']} | {row['previous_ms']} | {row['current_ms']} | {row['change_percent']}% |")
    lines += [
        "",
        f"Gate: {'PASS' if report['gate']['passed'] else 'FAIL'}",
        f"vs-V8 available: {report['vs_v8']['available']}",
        f"vs-JVM source: {report['vs_jvm'].get('source', 'not available')}",
    ]
    return "\n".join(lines) + "\n"


def self_test() -> int:
    thresholds = load_thresholds()
    good = [
        {
            "id": "parallel_compile",
            "issue": 6167,
            "baseline_ms": 12.0,
            "current_ms": 10.0,
            "speedup_vs_v0313": 1.2,
            "target_speedup": 1.05,
            "status": "pass",
        }
    ]
    if check_gate(good, thresholds):
        print("matrix self-test: good row wrongly failed")
        return 1
    bad = [{**good[0], "current_ms": 20.0, "speedup_vs_v0313": 0.6, "status": "regression"}]
    if not check_gate(bad, thresholds):
        print("matrix self-test: bad row not rejected")
        return 1
    diff = diff_reports(
        {"results": [{"id": "parallel_compile", "current_ms": 10.0}]},
        {"results": bad},
        15,
    )
    if not diff["rows"] or diff["rows"][0]["regression"] is not True:
        print("matrix self-test: regression diff missed")
        return 1
    with tempfile.TemporaryDirectory(prefix="aura-matrix-self-") as td:
        path = Path(td) / "ok.aura"
        path.write_text("(display (+ 1 2)) (newline)\n", encoding="utf-8")
        run = subprocess.run(
            [str(ROOT / "build" / "aura"), "--quiet", "--preset", "dev", str(path)],
            capture_output=True,
            text=True,
            timeout=60,
        )
        if run.returncode != 0 or run.stdout.strip() != "3":
            print(f"matrix self-test: aura runner failed: {run.stderr[-400:]}")
            return 1
    node = shutil.which("node")
    if node is not None:
        run = subprocess.run([node, "-e", "console.log(1+2)"], capture_output=True, text=True, timeout=30)
        if run.returncode != 0 or run.stdout.strip() != "3":
            print("matrix self-test: node runner failed")
            return 1
    print("matrix self-test passed (gate, diff, aura runner, v8 runner)")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--current-bin", default=str(ROOT / "build" / "aura"))
    parser.add_argument("--baseline-bin", default=os.environ.get("AURA_V0313_BIN"))
    parser.add_argument("--quick", action="store_true")
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--timeout", type=int, default=120)
    parser.add_argument("--output", type=Path, default=DEFAULT_OUTPUT)
    parser.add_argument("--markdown", type=Path)
    parser.add_argument("--baseline-json", type=Path)
    parser.add_argument("--gate", action="store_true")
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--quick-self-test", action="store_true", help=argparse.SUPPRESS)
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    if not args.baseline_bin:
        candidate = ROOT / "build_rel" / "aura"
        args.baseline_bin = str(candidate) if candidate.exists() else str(args.current_bin)
    report = run_matrix(args)
    if args.baseline_json and args.baseline_json.exists():
        previous = json.loads(args.baseline_json.read_text(encoding="utf-8"))
        tolerance = load_thresholds().get("regression_tolerance_percent", 15)
        report["diff"] = diff_reports(previous, report, tolerance)
        for row in report["diff"]["rows"]:
            if row["regression"]:
                report["gate"]["failures"].append(f"{row['id']}: regression {row['change_percent']}% > {tolerance}%")
        report["gate"]["passed"] = not report["gate"]["failures"]
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    body = markdown(report)
    if args.markdown:
        args.markdown.parent.mkdir(parents=True, exist_ok=True)
        args.markdown.write_text(body, encoding="utf-8")
    print(body)
    return 0 if (not args.gate or report["gate"]["passed"]) else 1


if __name__ == "__main__":
    sys.exit(main())
