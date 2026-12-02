"""Issue #5636: alloc-stats capacity tracks RSS, and each subsystem moves."""

from __future__ import annotations

import json
import math
import os
import socket
import subprocess
import sys
import tempfile
import time
import unittest
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tests" / "python"))

from _aura_harness import AURA_BIN  # noqa: E402


def _run(source: str, *, timeout: float = 120) -> subprocess.CompletedProcess[str]:
    with tempfile.NamedTemporaryFile("w", suffix=".aura", delete=False) as f:
        f.write(source)
        path = f.name
    env = dict(os.environ)
    env["AURA_SANDBOX"] = "off"
    env["AURA_PIPELINE_STRICT"] = "0"
    env["AURA_PATH"] = str(ROOT / "lib")
    env.pop("AURA_ALLOC_TRACE", None)
    try:
        return subprocess.run(
            [str(AURA_BIN), path],
            capture_output=True,
            text=True,
            env=env,
            timeout=timeout,
        )
    finally:
        os.unlink(path)


def _json_lines(stdout: str) -> list[dict]:
    found = []
    for line in stdout.splitlines():
        line = line.strip()
        if line.startswith("{") and line.endswith("}"):
            found.append(json.loads(line))
    return found


def _sub(doc: dict, name: str, field: str) -> int:
    return int(doc["subsystems"][name][field])


_MOVE = r"""
(begin
  (display (stats:get "engine:alloc-stats"))
  (newline)
  (define i 0)
  (define xs '())
  (while (< i 8000)
    (begin
      (set! xs (cons i xs))
      (set! i (+ i 1))))
  (define j 0)
  (while (< j 2000)
    (begin
      (string-append "uniq-" (number->string j) "-pad-value")
      (set! j (+ j 1))))
  (define k 0)
  (while (< k 200)
    (begin
      (eval (string-append "(define cellv" (number->string k) " " (number->string k) ")"))
      (set! k (+ k 1))))
  (fiber:join (fiber:spawn (lambda () (string-append "nursery-bytes" "xx"))))
  (display (stats:get "engine:alloc-stats"))
  (newline))
"""


class AllocStats(unittest.TestCase):
    before: dict
    after: dict

    @classmethod
    def setUpClass(cls) -> None:
        if not AURA_BIN.exists():
            raise unittest.SkipTest(f"{AURA_BIN} not built")
        proc = _run(_MOVE, timeout=180)
        if proc.returncode != 0:
            raise AssertionError(proc.stderr[-2000:] + proc.stdout[-500:])
        docs = _json_lines(proc.stdout)
        if len(docs) < 2:
            raise AssertionError(proc.stdout[-2000:])
        cls.before = docs[0]
        cls.after = docs[-1]

    def test_default_cli_reads_stats(self) -> None:
        proc = _run(
            "(begin"
            ' (display (stats:get "arena:stats-json")) (newline)'
            ' (display (engine:metrics "arena:stats-json")) (newline)'
            ' (display (stats:get "engine:alloc-stats")) (newline)'
            ' (display (engine:metrics "engine:alloc-stats")) (newline))'
        )
        self.assertEqual(proc.returncode, 0, proc.stderr[-1500:])
        docs = _json_lines(proc.stdout)
        self.assertGreaterEqual(len(docs), 2, proc.stdout[-1500:])
        self.assertIn("arenas", proc.stdout)
        rss_docs = [d for d in docs if "rss_bytes" in d]
        self.assertGreaterEqual(len(rss_docs), 2, proc.stdout[-1500:])
        for doc in rss_docs:
            self.assertIn("capacity_bytes", doc)
            self.assertIn("minor_faults", doc)
            self.assertIn("ast_arena", doc["subsystems"])

    def test_capacity_tracks_rss_after_std_load(self) -> None:
        lines = []
        for path in sorted((ROOT / "lib" / "std").rglob("*.aura")):
            if path.name == "bus_agent_cli.aura":
                continue
            rel = path.relative_to(ROOT / "lib").with_suffix("")
            lines.append(f'(require "{rel.as_posix()}" all:)')
        lines.append('(display (stats:get "engine:alloc-stats"))')
        lines.append("(newline)")
        proc = _run("\n".join(lines) + "\n", timeout=180)
        self.assertEqual(proc.returncode, 0, proc.stderr[-2000:])
        docs = _json_lines(proc.stdout)
        self.assertGreaterEqual(len(docs), 1, proc.stdout[-1500:])
        doc = docs[-1]
        rss = int(doc["rss_bytes"])
        cap = int(doc["capacity_bytes"])
        self.assertGreater(rss, 50 * 1024 * 1024, doc)
        self.assertLessEqual(abs(cap - rss) / rss, 0.10, doc)
        sub = doc["subsystems"]
        rolled = (
            int(sub["process_image"]["capacity"])
            + int(sub["ast_arena"]["capacity"])
            + int(sub["runtime_heap"]["capacity"])
        )
        self.assertEqual(rolled, cap)
        self.assertGreater(int(sub["ast_arena"]["capacity"]), 1024, sub["ast_arena"])
        self.assertGreater(int(sub["process_image"]["capacity"]), 1024 * 1024)

    def test_ast_arena_grows(self) -> None:
        # Defines live in FlatAST. Loading a module builds more arenas and
        # touches their slabs, which is what resident_bytes reports.
        tiny = _run('(display (stats:get "engine:alloc-stats"))\n(newline)\n')
        self.assertEqual(tiny.returncode, 0, tiny.stderr[-800:])
        big = _run(
            '(require "std/list" all:)\n(display (stats:get "engine:alloc-stats"))\n(newline)\n',
            timeout=60,
        )
        self.assertEqual(big.returncode, 0, big.stderr[-800:])
        a = _sub(_json_lines(tiny.stdout)[-1], "ast_arena", "capacity")
        b = _sub(_json_lines(big.stdout)[-1], "ast_arena", "capacity")
        self.assertGreater(b, a)

    def test_flat_ast_grows(self) -> None:
        self.assertGreater(
            _sub(self.after, "flat_ast_columns", "used"),
            _sub(self.before, "flat_ast_columns", "used"),
        )

    def test_pcv_grows(self) -> None:
        self.assertGreater(
            _sub(self.after, "pcv_heap", "used"),
            _sub(self.before, "pcv_heap", "used"),
        )

    def test_ir_grows(self) -> None:
        # The tree walker does not lower. (eval-current :jit) does.
        before = _run('(display (stats:get "engine:alloc-stats"))\n(newline)\n')
        self.assertEqual(before.returncode, 0, before.stderr[-800:])
        after = _run(
            '(begin (define (f x) (+ x 1)) (eval-current :jit) (display (stats:get "engine:alloc-stats")) (newline))\n',
            timeout=60,
        )
        self.assertEqual(after.returncode, 0, after.stderr[-800:])
        self.assertGreater(
            _sub(_json_lines(after.stdout)[-1], "ir_soa_slab", "used"),
            _sub(_json_lines(before.stdout)[-1], "ir_soa_slab", "used"),
        )

    def test_pairs_grow(self) -> None:
        self.assertGreater(
            _sub(self.after, "runtime_pairs", "used"),
            _sub(self.before, "runtime_pairs", "used"),
        )

    def test_cells_grow(self) -> None:
        self.assertGreater(
            _sub(self.after, "runtime_cells", "used"),
            _sub(self.before, "runtime_cells", "used"),
        )

    def test_strings_grow(self) -> None:
        self.assertGreater(
            _sub(self.after, "string_heap", "used"),
            _sub(self.before, "string_heap", "used"),
        )

    def test_fiber_grows(self) -> None:
        self.assertGreater(
            _sub(self.after, "fiber_nursery", "used"),
            _sub(self.before, "fiber_nursery", "used"),
        )

    def test_name_res_grows(self) -> None:
        self.assertGreater(
            _sub(self.after, "name_res_by_node", "used"),
            _sub(self.before, "name_res_by_node", "used"),
        )

    def test_gc_pause_trace_jsonl_and_metrics(self) -> None:
        """Issue #5713: AURA_GC_TRACE=1 emits JSONL STW events and engine:metrics reports pause stats."""
        prog = (
            '(define (build n acc) (if (= n 0) acc (build (- n 1) (cons (string-append "s" "x") acc))))\n'
            "(define keep (build 20000 '()))\n"
            "(build 2000 '())\n"
            '(let ((m (engine:metrics "query:gc-pause-stats")))\n'
            '  (display "SCHEMA=") (display (hash-ref m "schema" 0)) (newline)\n'
            '  (display "ENABLED=") (display (hash-ref m "trace-enabled" 0)) (newline)\n'
            '  (display "COUNT=") (display (hash-ref m "gc-pause-count" 0)) (newline)\n'
            '  (display "TOTAL=") (display (hash-ref m "gc-pause-total-us" 0)) (newline)\n'
            '  (display "MAX=") (display (hash-ref m "gc-pause-max-us" 0)) (newline))\n'
        )
        with tempfile.NamedTemporaryFile("w", suffix=".aura", delete=False) as f:
            f.write(prog)
            path = f.name
        env = dict(os.environ)
        env["AURA_SANDBOX"] = "off"
        env["AURA_PIPELINE_STRICT"] = "0"
        env["AURA_PATH"] = str(ROOT / "lib")
        env["AURA_GC_TRACE"] = "1"
        try:
            r = subprocess.run([str(AURA_BIN), path], capture_output=True, text=True, env=env, timeout=60)
        finally:
            os.unlink(path)
        self.assertEqual(r.returncode, 0, r.stderr[-800:])
        events = _json_lines(r.stderr)
        self.assertGreater(len(events), 0, r.stderr[-800:])
        phases = {e.get("phase") for e in events if e.get("event") == "gc_stw"}
        self.assertTrue({"mark", "sweep", "total"}.issubset(phases), phases)
        for ev in events:
            self.assertIn("start_us", ev)
            self.assertIn("end_us", ev)
            self.assertIn("dur_us", ev)
            self.assertGreaterEqual(int(ev["end_us"]), int(ev["start_us"]))
        kv = dict(line.split("=", 1) for line in r.stdout.splitlines() if "=" in line)
        self.assertEqual(int(kv["SCHEMA"]), 5713)
        self.assertEqual(int(kv["ENABLED"]), 1)
        self.assertGreater(int(kv["COUNT"]), 0)
        self.assertGreaterEqual(int(kv["TOTAL"]), int(kv["MAX"]))

    def test_gc_pause_trace_off_and_baseline_schema(self) -> None:
        """Issue #5713: unset AURA_GC_TRACE emits no JSONL and baseline schema keeps unmeasured platforms empty."""
        r = _run(
            '(let ((m (engine:metrics "query:gc-pause-stats")))\n'
            '  (display (hash-ref m "trace-enabled" -1)) (newline))\n'
        )
        self.assertEqual(r.returncode, 0, r.stderr[-800:])
        self.assertEqual(r.stdout.strip(), "0")
        self.assertEqual(_json_lines(r.stderr), [])
        baseline = json.loads((ROOT / "tests" / "bench" / "benchmark_baseline.json").read_text())
        self.assertIn("pause", baseline)
        self.assertEqual(baseline["pause"]["issue"], 5713)
        self.assertIn("linux-x86_64", baseline["pause"]["platforms"])
        self.assertIn("linux-aarch64", baseline["pause"]["platforms"])

    def test_perf_metrics_hdr_pause_matches_external_trace(self) -> None:
        """Issue #5720: S2 HDR pause histogram p99 agrees with external AURA_GC_TRACE within 10%."""
        s2_src = (ROOT / "tests" / "bench" / "pause_s2_serve.aura").read_text() + (
            '\n(let* ((perf (engine:metrics (quote perf)))\n'
            '       (pause (hash-ref perf "pause"))\n'
            '       (tot (hash-ref pause "total")))\n'
            '  (display "PERF_SCHEMA=") (display (hash-ref perf "schema" 0)) (newline)\n'
            '  (display "HDR_COUNT=") (display (hash-ref tot "count" 0)) (newline)\n'
            '  (display "HDR_P50=") (display (hash-ref tot "p50-us" 0)) (newline)\n'
            '  (display "HDR_P99=") (display (hash-ref tot "p99-us" 0)) (newline)\n'
            '  (display "HDR_MAX=") (display (hash-ref tot "max-us" 0)) (newline))\n'
        )
        with tempfile.NamedTemporaryFile("w", suffix=".aura", delete=False) as sf:
            sf.write(s2_src)
            src_path = sf.name
        with tempfile.NamedTemporaryFile("w", suffix=".jsonl", delete=False) as tf:
            trace_path = tf.name
        env = dict(os.environ)
        env["AURA_SANDBOX"] = "off"
        env["AURA_PIPELINE_STRICT"] = "0"
        env["AURA_PATH"] = str(ROOT / "lib")
        env["AURA_GC_TRACE"] = trace_path
        env["AURA_S2_LIVE"] = "50000"
        env["AURA_S2_FIBERS"] = "2"
        env["AURA_S2_REQS"] = "40"
        try:
            r = subprocess.run([str(AURA_BIN), src_path], capture_output=True, text=True, env=env, timeout=120)
            trace_text = Path(trace_path).read_text()
        finally:
            os.unlink(src_path)
            os.unlink(trace_path)
        self.assertEqual(r.returncode, 0, r.stderr[-800:])
        kv = dict(line.split("=", 1) for line in r.stdout.splitlines() if "=" in line)
        self.assertEqual(int(kv["PERF_SCHEMA"]), 5720)
        totals = sorted(
            int(ev["dur_us"])
            for ev in _json_lines(trace_text)
            if ev.get("event") == "gc_stw" and ev.get("phase") == "total"
        )
        self.assertGreater(len(totals), 0)
        self.assertEqual(int(kv["HDR_COUNT"]), len(totals))
        ext_p99 = totals[min(len(totals) - 1, max(0, math.ceil(0.99 * len(totals)) - 1))]
        hdr_p99 = int(kv["HDR_P99"])
        if ext_p99 > 0:
            rel_err = abs(hdr_p99 - ext_p99) / float(ext_p99)
            self.assertLess(rel_err, 0.10, f"hdr_p99={hdr_p99} ext_p99={ext_p99} rel_err={rel_err:.4f}")

    def test_perf_metrics_alloc_by_type_and_callsite_sampling(self) -> None:
        """Issue #5720: (engine:metrics 'perf) reports per-type counts/bytes and sampled call sites."""
        prog = (
            '(require "std/ffi")\n'
            "(define (hot-alloc-pairs n)\n"
            "  (let ((i 0) (acc (quote ())))\n"
            "    (while (< i n)\n"
            "      (set! acc (cons i acc))\n"
            "      (set! i (+ i 1)))\n"
            "    (length acc)))\n"
            "(hot-alloc-pairs 4000)\n"
            '(define s (string-append "hello-" "world"))\n'
            "(define v (make-vector 16 1))\n"
            "(define fn (lambda (x) (+ x 1)))\n"
            "(define buf (c-alloc 256))\n"
            "(c-free buf)\n"
            '(let* ((perf (engine:metrics (quote perf)))\n'
            '       (alloc (hash-ref perf "alloc"))\n'
            '       (bt (hash-ref alloc "by-type"))\n'
            '       (cs (hash-ref alloc "by-callsite")))\n'
            '  (display "PAIR_CNT=") (display (hash-ref (hash-ref bt "pair") "count" 0)) (newline)\n'
            '  (display "STR_CNT=") (display (hash-ref (hash-ref bt "string") "count" 0)) (newline)\n'
            '  (display "VEC_CNT=") (display (hash-ref (hash-ref bt "vector") "count" 0)) (newline)\n'
            '  (display "CLO_CNT=") (display (hash-ref (hash-ref bt "closure") "count" 0)) (newline)\n'
            '  (display "BYTES_CNT=") (display (hash-ref (hash-ref bt "bytes") "count" 0)) (newline)\n'
            '  (display "BYTES_SZ=") (display (hash-ref (hash-ref bt "bytes") "bytes" 0)) (newline)\n'
            '  (display "RATE=") (display (hash-ref alloc "sample-rate" 0)) (newline)\n'
            '  (display "SAMPLES=") (display (hash-ref alloc "samples-total" 0)) (newline)\n'
            '  (display "TOP_SITE=") (display (if (pair? cs) (hash-ref (car cs) "site" "") "")) (newline))\n'
        )
        with tempfile.NamedTemporaryFile("w", suffix=".aura", delete=False) as sf:
            sf.write(prog)
            src_path = sf.name
        env = dict(os.environ)
        env["AURA_SANDBOX"] = "off"
        env["AURA_PIPELINE_STRICT"] = "0"
        env["AURA_PATH"] = str(ROOT / "lib")
        env["AURA_ALLOC_SAMPLE_RATE"] = "32"
        try:
            r = subprocess.run(
                [str(AURA_BIN), "--grant", "ffi", src_path],
                capture_output=True,
                text=True,
                env=env,
                timeout=60,
            )
        finally:
            os.unlink(src_path)
        self.assertEqual(r.returncode, 0, r.stderr[-800:])
        kv = dict(line.split("=", 1) for line in r.stdout.splitlines() if "=" in line)
        self.assertGreaterEqual(int(kv["PAIR_CNT"]), 4000)
        self.assertGreater(int(kv["STR_CNT"]), 0)
        self.assertGreater(int(kv["VEC_CNT"]), 0)
        self.assertGreater(int(kv["CLO_CNT"]), 0)
        self.assertGreaterEqual(int(kv["BYTES_CNT"]), 1)
        self.assertGreaterEqual(int(kv["BYTES_SZ"]), 256)
        self.assertEqual(int(kv["RATE"]), 32)
        self.assertGreater(int(kv["SAMPLES"]), 50)
        self.assertIn("hot-alloc-pairs", kv["TOP_SITE"])

    def test_perf_metrics_fiber_blocking_and_prometheus_endpoint(self) -> None:
        """Issue #5720: blocking sleep in fiber pinpoints prim + fiber-id and exposes Prometheus /metrics."""
        sock = socket.socket()
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
        sock.close()
        prog = (
            "(define fid (fiber:spawn (lambda () (fiber:sleep 35))))\n"
            "(fiber:join fid)\n"
            '(let* ((fb (hash-ref (engine:metrics (quote perf)) "fiber-block"))\n'
            '       (entries (hash-ref fb "entries")))\n'
            '  (display "SPAWNED_FID=") (display fid) (newline)\n'
            "  (let loop ((xs entries))\n"
            "    (if (pair? xs)\n"
            "        (let ((e (car xs)))\n"
            '          (if (and (= (hash-ref e "fiber-id" 0) fid)\n'
            '                   (equal? (hash-ref e "prim" "") "fiber:sleep"))\n'
            "              (begin\n"
            '                (display "FOUND_PRIM=") (display (hash-ref e "prim")) (newline)\n'
            '                (display "FOUND_CAT=") (display (hash-ref e "category")) (newline)\n'
            '                (display "FOUND_US=") (display (hash-ref e "total-us")) (newline))\n'
            "              (loop (cdr xs))))\n"
            "        0)))\n"
            "(fiber:sleep 1500)\n"
        )
        with tempfile.NamedTemporaryFile("w", suffix=".aura", delete=False) as sf:
            sf.write(prog)
            src_path = sf.name
        env = dict(os.environ)
        env["AURA_SANDBOX"] = "off"
        env["AURA_PIPELINE_STRICT"] = "0"
        env["AURA_PATH"] = str(ROOT / "lib")
        prom_body = ""
        try:
            proc = subprocess.Popen(
                [str(AURA_BIN), "--health-port", str(port), src_path],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                env=env,
            )
            for _ in range(40):
                time.sleep(0.05)
                try:
                    with urllib.request.urlopen(f"http://127.0.0.1:{port}/metrics", timeout=1.0) as resp:
                        body = resp.read().decode("utf-8", errors="replace")
                        if 'prim="fiber:sleep"' in body:
                            prom_body = body
                            break
                except Exception:
                    pass
            out, err = proc.communicate(timeout=30)
        finally:
            os.unlink(src_path)
        self.assertEqual(proc.returncode, 0, err[-800:])
        kv = dict(line.split("=", 1) for line in out.splitlines() if "=" in line)
        self.assertEqual(kv.get("FOUND_PRIM"), "fiber:sleep", out)
        self.assertEqual(kv.get("FOUND_CAT"), "blocking", out)
        self.assertGreaterEqual(int(kv.get("FOUND_US", "0")), 30000)
        self.assertIn("# TYPE aura_gc_pause_us histogram", prom_body)
        self.assertIn("aura_gc_pause_quantile_us{phase=\"total\",quantile=\"0.99\"}", prom_body)
        self.assertIn("aura_alloc_objects_total{type=\"pair\"}", prom_body)
        self.assertIn("aura_alloc_bytes_total{type=\"string\"}", prom_body)
        self.assertIn('aura_fiber_block_duration_us_total{category="blocking",prim="fiber:sleep"', prom_body)
