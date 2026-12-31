#!/usr/bin/env python3
"""Issue #5713: runtime GC/allocation pause measurement, attribution, and baselines.

Runs three standard workloads (S1/S2/S3) with optional CPU core pinning
(taskset), 5-run medians, AURA_GC_TRACE JSONL attribution for every >5 ms
spike, peak RSS & RSS slope tracking, in-process control-loop ratios (#5637),
and trace-off overhead verification.

Usage:
  python3 tests/bench/pause_bench.py
  python3 tests/bench/pause_bench.py --runs 5 --pin-core 0 --write-baseline
  python3 tests/bench/pause_bench.py --workloads s1 --s1-live 200000
"""

from __future__ import annotations

import argparse
import contextlib
import json
import os
import platform as _platform
import resource
import shutil
import statistics
import subprocess
import tempfile
import threading
import time
from pathlib import Path
from typing import Any

import wait_utils

ROOT = Path(__file__).resolve().parents[2]
BENCH = Path(__file__).resolve().parent
BASELINE_FILE = BENCH / "benchmark_baseline.json"
AURA = os.environ.get("AURA_BIN") or str(ROOT / "build" / "aura")


def platform_tag() -> str:
    return f"{_platform.system().lower()}-{_platform.machine()}"


def git_sha() -> str:
    proc = subprocess.run(
        ["git", "rev-parse", "HEAD"],
        cwd=ROOT,
        capture_output=True,
        text=True,
        check=False,
    )
    return proc.stdout.strip() or "unknown"


def percentile(values: list[float], p: float) -> float:
    if not values:
        return 0.0
    xs = sorted(values)
    idx = min(len(xs) - 1, int(p * (len(xs) - 1)))
    return xs[idx]


def linear_slope_per_sec(samples: list[tuple[float, float]]) -> float:
    """OLS slope (y units per second) for [(t_sec, y), ...], skipping initial 25% warmup."""
    if len(samples) >= 8:
        samples = samples[len(samples) // 4 :]
    if len(samples) < 2:
        return 0.0
    t0 = samples[0][0]
    xs = [t - t0 for t, _ in samples]
    ys = [y for _, y in samples]
    mx = sum(xs) / len(xs)
    my = sum(ys) / len(ys)
    num = sum((x - mx) * (y - my) for x, y in zip(xs, ys, strict=True))
    den = sum((x - mx) ** 2 for x in xs)
    return (num / den) if den > 1e-12 else 0.0


def read_proc_rss_bytes(pid: int) -> int | None:
    try:
        text = Path(f"/proc/{pid}/status").read_text()
    except OSError:
        return None
    for line in text.splitlines():
        if line.startswith("VmRSS:"):
            parts = line.split()
            if len(parts) >= 2 and parts[1].isdigit():
                return int(parts[1]) * 1024
    return None


def run_aura_measured(
    script: Path,
    *,
    extra_env: dict[str, str] | None = None,
    extra_args: list[str] | None = None,
    pin_core: int | None = 0,
    sample_rss: bool = False,
    timeout: int = 300,
    rss_interval: float = 0.05,
) -> dict[str, Any]:
    env = os.environ.copy()
    env["AURA_SANDBOX"] = "off"
    env["AURA_PIPELINE_STRICT"] = "0"
    env["AURA_PATH"] = str(ROOT / "lib")
    env.pop("AURA_GC_TRACE", None)
    if extra_env:
        env.update(extra_env)

    cmd = [AURA, "--quiet", *(extra_args or []), str(script)]
    if pin_core is not None and shutil.which("taskset"):
        cmd = ["taskset", "-c", str(pin_core), *cmd]

    t0 = time.monotonic()
    rusage_before = resource.getrusage(resource.RUSAGE_CHILDREN)
    proc = subprocess.Popen(
        cmd,
        cwd=ROOT,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        env=env,
    )
    rss_samples: list[tuple[float, float]] = []
    stop_flag = threading.Event()

    def _sampler() -> None:
        while not stop_flag.is_set():
            rss = read_proc_rss_bytes(proc.pid)
            if rss is not None:
                rss_samples.append((time.monotonic(), float(rss)))
            stop_flag.wait(rss_interval)

    sampler_thread: threading.Thread | None = None
    if sample_rss:
        sampler_thread = threading.Thread(target=_sampler, daemon=True)
        sampler_thread.start()

    try:
        stdout, stderr = proc.communicate(timeout=timeout)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.communicate()
        raise
    finally:
        stop_flag.set()
        if sampler_thread is not None:
            sampler_thread.join(timeout=wait_utils.scaled_timeout(1.0))
    wall_s = time.monotonic() - t0
    rusage = resource.getrusage(resource.RUSAGE_CHILDREN)
    cpu_s = (rusage.ru_utime + rusage.ru_stime) - (rusage_before.ru_utime + rusage_before.ru_stime)
    peak_rss_bytes = int(rusage.ru_maxrss) * 1024
    if rss_samples:
        peak_rss_bytes = max(peak_rss_bytes, int(max(y for _, y in rss_samples)))
    slope_b_per_s = linear_slope_per_sec(rss_samples)
    return {
        "returncode": proc.returncode,
        "wall_s": wall_s,
        "cpu_s": cpu_s,
        "stdout": stdout,
        "stderr": stderr,
        "peak_rss_bytes": peak_rss_bytes,
        "rss_slope_mb_per_min": (slope_b_per_s * 60.0) / (1024.0 * 1024.0),
        "rss_slope_mb_per_hour": (slope_b_per_s * 3600.0) / (1024.0 * 1024.0),
        "rss_sample_count": len(rss_samples),
        "rss_sample_span_s": rss_samples[-1][0] - rss_samples[0][0] if rss_samples else 0,
    }


def parse_trace_jsonl(path: Path) -> list[dict[str, Any]]:
    events: list[dict[str, Any]] = []
    if not path.exists():
        return events
    for line in path.read_text().splitlines():
        line = line.strip()
        if not line or not line.startswith("{"):
            continue
        try:
            events.append(json.loads(line))
        except json.JSONDecodeError:
            continue
    return events


def parse_summary_line(stdout: str) -> dict[str, int]:
    for line in reversed(stdout.splitlines()):
        if line.startswith("SUMMARY "):
            out: dict[str, int] = {}
            for tok in line.split()[1:]:
                if "=" in tok:
                    k, v = tok.split("=", 1)
                    with contextlib.suppress(ValueError):
                        out[k] = int(v)
            return out
    return {}


def attribute_window(
    w0_ms: int,
    w1_ms: int,
    events: list[dict[str, Any]],
) -> tuple[str, int]:
    """Attribute a [w0_ms, w1_ms] spike to overlapping runtime events."""
    gc_us = 0
    grow_us = 0
    top_phase = ""
    top_us = 0
    for ev in events:
        ev_w0 = int(ev.get("wall_start_ms", -1))
        ev_w1 = int(ev.get("wall_end_ms", -1))
        if ev_w1 < w0_ms - 1 or ev_w0 > w1_ms + 1:
            continue
        kind = str(ev.get("event", ""))
        phase = str(ev.get("phase", ""))
        dur = int(ev.get("dur_us", 0))
        if kind == "gc_stw" and phase == "total":
            gc_us += dur
            if dur >= top_us:
                top_us = dur
                top_phase = f"gc_stw:{ev.get('source', 'gc')}"
        elif kind == "grow":
            grow_us += dur
            if dur > top_us:
                top_us = dur
                top_phase = f"grow:{phase}"
    total_runtime_us = gc_us + grow_us
    if total_runtime_us > 0:
        return top_phase or "gc_stw", total_runtime_us
    return "external_noise", 0


def summarize_pause_events(events: list[dict[str, Any]], wall_ms: int) -> dict[str, Any]:
    totals = [float(e["dur_us"]) for e in events if e.get("event") == "gc_stw" and e.get("phase") == "total"]
    grows = [float(e["dur_us"]) for e in events if e.get("event") == "grow"]
    total_pause_us = sum(totals) + sum(grows)
    wall_us = max(1.0, float(wall_ms) * 1000.0)
    return {
        "pause_count": len(totals),
        "grow_events_over_1ms": len(grows),
        "pause_p50_us": round(percentile(totals, 0.50), 2),
        "pause_p99_us": round(percentile(totals, 0.99), 2),
        "pause_p999_us": round(percentile(totals, 0.999), 2),
        "pause_max_us": round(max(totals) if totals else 0.0, 2),
        "pause_total_us": round(total_pause_us, 2),
        "pause_ratio": round(total_pause_us / wall_us, 6),
    }


def window_metrics(
    events: list[dict], summary: dict, requests: list[tuple[int, int]], *, min_ref_ms: float = 0.0
) -> dict:
    """Measure the churn/serving window on the same steady clock as the trace.

    min_ref_ms floors the interpreted control-loop denominator for workload S2:
    its serving window usually holds one native GC pause whose duration does not
    scale with interpreter speed, so an uncapped denominator made the ratio drift
    with runner speed (#5721).
    """
    begin = summary["start_ms"] * 1000
    end = begin + summary["wall_ms"] * 1000
    if end <= begin or summary["ref_ms"] <= 0:
        raise ValueError("missing workload/control time")
    totals = [e for e in events if e["event"] == "gc_stw" and e["phase"] == "total"]
    # Setup also triggers collection. A missing/truncated trace must not look
    # like an arena that avoided all collections during the serving window.
    if not totals or len(totals) < summary["gc_pauses"]:
        raise ValueError("missing or incomplete GC trace")
    pauses = []
    intervals = []
    for event in events:
        gc = event["event"] == "gc_stw" and event["phase"] == "total"
        if not gc and event["event"] != "grow":
            continue
        left, right = max(begin, event["start_us"]), min(end, event["end_us"])
        if left < right:
            intervals.append((left, right))
            if gc:
                pauses.append(right - left)
    merged = []
    for left, right in sorted(intervals):
        if merged and left <= merged[-1][1]:
            merged[-1] = (merged[-1][0], max(right, merged[-1][1]))
        else:
            merged.append((left, right))
    ref_us = max(float(summary["ref_ms"]), float(min_ref_ms)) * 1000.0
    result = {
        "p99_to_ref": percentile(pauses, 0.99) / ref_us,
        "p999_ms": percentile(pauses, 0.999) / 1000,
        "max_to_ref": max(pauses, default=0) / ref_us,
        "pause_fraction": sum(right - left for left, right in merged) / (end - begin),
    }
    if requests:
        # Attribute the pause component to each individual request. Millisecond
        # boundaries reflect the resolution of Aura's monotonic clock.
        overlap = [
            sum(max(0, min((start + duration) * 1000, right) - max(start * 1000, left)) for left, right in merged)
            for start, duration in requests
        ]
        result["request_p99_pause_to_ref"] = percentile(overlap, 0.99) / ref_us
        result["collections_per_request"] = summary["req_gc_pauses"] / len(requests)
    return result


def run_s1_once(live: int, batches: int, pin_core: int | None, trace: bool) -> dict[str, Any]:
    with tempfile.TemporaryDirectory() as td:
        trace_file = Path(td) / "s1.jsonl"
        env = {"AURA_S1_LIVE": str(live), "AURA_S1_BATCHES": str(batches)}
        if trace:
            env["AURA_GC_TRACE"] = str(trace_file)
        res = run_aura_measured(BENCH / "pause_s1_cons.aura", extra_env=env, pin_core=pin_core)
        if res["returncode"] != 0:
            raise RuntimeError(f"S1 failed rc={res['returncode']}: {res['stderr'][-600:]}")
        summary = parse_summary_line(res["stdout"])
        events = parse_trace_jsonl(trace_file) if trace else []
        spikes = []
        attr_counts: dict[str, int] = {}
        for line in res["stdout"].splitlines():
            if line.startswith("SPIKE "):
                parts = line.split()
                if len(parts) >= 5:
                    w0, w1, d = int(parts[2]), int(parts[3]), int(parts[4])
                    cause, rt_us = attribute_window(w0, w1, events)
                    attr_counts[cause] = attr_counts.get(cause, 0) + 1
                    spikes.append({"batch": int(parts[1]), "dur_ms": d, "cause": cause, "runtime_us": rt_us})
        pause = summarize_pause_events(events, summary.get("wall_ms", int(res["wall_s"] * 1000)))
        ref_ms = max(1, summary.get("ref_ms", 1))
        wall_ms = summary.get("wall_ms", int(res["wall_s"] * 1000))
        return {
            "wall_ms": wall_ms,
            "ref_ms": ref_ms,
            "wall_to_ref_ratio": round(wall_ms / ref_ms, 4),
            **(window_metrics(events, summary, []) if trace else {}),
            "batch_max_ms": summary.get("max_ms", 0),
            "batch_over5": summary.get("over5", 0),
            "batch_over15": summary.get("over15", 0),
            "batch_over30": summary.get("over30", 0),
            "peak_rss_bytes": res["peak_rss_bytes"],
            "attribution_counts": attr_counts,
            "spike_sample": spikes[:10],
            **pause,
        }


def run_s2_once(
    live: int, fibers: int, reqs: int, pin_core: int | None, trace: bool, *, min_ref_ms: float = 0.0
) -> dict[str, Any]:
    with tempfile.TemporaryDirectory() as td:
        trace_file = Path(td) / "s2.jsonl"
        env = {
            "AURA_S2_LIVE": str(live),
            "AURA_S2_FIBERS": str(fibers),
            "AURA_S2_REQS": str(reqs),
        }
        if trace:
            env["AURA_GC_TRACE"] = str(trace_file)
        res = run_aura_measured(BENCH / "pause_s2_serve.aura", extra_env=env, pin_core=pin_core)
        if res["returncode"] != 0:
            raise RuntimeError(f"S2 failed rc={res['returncode']}: {res['stderr'][-600:]}")
        summary = parse_summary_line(res["stdout"])
        events = parse_trace_jsonl(trace_file) if trace else []
        requests = []
        req_durs: list[float] = []
        req_pause_durs: list[float] = []
        for line in res["stdout"].splitlines():
            if line.startswith("REQ "):
                parts = line.split()
                if len(parts) == 7:
                    w0, w1, d = int(parts[3]), int(parts[4]), float(parts[5])
                    _, rt_us = attribute_window(w0, w1, events)
                    requests.append((int(parts[6]), int(d)))
                    req_durs.append(d)
                    req_pause_durs.append(min(d, rt_us / 1000.0))
        pause = summarize_pause_events(events, summary.get("wall_ms", int(res["wall_s"] * 1000)))
        ref_ms = max(1, summary.get("ref_ms", 1))
        wall_ms = summary.get("wall_ms", int(res["wall_s"] * 1000))
        if len(requests) != fibers * reqs:
            raise ValueError("incomplete S2 request stream")
        return {
            "wall_ms": wall_ms,
            "ref_ms": ref_ms,
            "wall_to_ref_ratio": round(wall_ms / ref_ms, 4),
            **(window_metrics(events, summary, requests, min_ref_ms=min_ref_ms) if trace else {}),
            "req_latency_p50_ms": round(percentile(req_durs, 0.50), 2),
            "req_latency_p99_ms": round(percentile(req_durs, 0.99), 2),
            "req_latency_p99_pause_ms": round(percentile(req_pause_durs, 0.99), 2),
            "peak_rss_bytes": res["peak_rss_bytes"],
            "promotion_rate_pct": summary.get("promo_pct", 0),
            "region_fragmentation_pct": summary.get("region_frag_pct", 0),
            **pause,
        }


def run_s3_once(iters: int, pin_core: int | None, trace: bool) -> dict[str, Any]:
    with tempfile.TemporaryDirectory() as td:
        trace_file = Path(td) / "s3.jsonl"
        env = {"AURA_S3_ITERS": str(iters)}
        if trace:
            env["AURA_GC_TRACE"] = str(trace_file)
        res = run_aura_measured(
            BENCH / "pause_s3_rebind_evo.aura",
            extra_env=env,
            extra_args=["--grant", "mutate"],
            pin_core=pin_core,
            sample_rss=True,
        )
        if res["returncode"] != 0:
            raise RuntimeError(f"S3 failed rc={res['returncode']}: {res['stderr'][-600:]}")
        summary = parse_summary_line(res["stdout"])
        events = parse_trace_jsonl(trace_file) if trace else []
        pause = summarize_pause_events(events, summary.get("wall_ms", int(res["wall_s"] * 1000)))
        ref_ms = max(1, summary.get("ref_ms", 1))
        wall_ms = summary.get("wall_ms", int(res["wall_s"] * 1000))
        return {
            "wall_ms": wall_ms,
            "ref_ms": ref_ms,
            "wall_to_ref_ratio": round(wall_ms / ref_ms, 4),
            "peak_rss_bytes": res["peak_rss_bytes"],
            "rss_slope_mb_per_min": round(res["rss_slope_mb_per_min"], 4),
            "rss_slope_mb_per_hour": round(res["rss_slope_mb_per_hour"], 4),
            **pause,
        }


def median_report(runs: list[dict[str, Any]]) -> dict[str, Any]:
    numeric_keys = [k for k, v in runs[0].items() if isinstance(v, (int, float)) and not isinstance(v, bool)]
    out: dict[str, Any] = {"runs": len(runs)}
    for k in numeric_keys:
        out[k] = round(float(statistics.median([r[k] for r in runs])), 4)
    if "attribution_counts" in runs[0]:
        merged: dict[str, int] = {}
        for r in runs:
            for ck, cv in r.get("attribution_counts", {}).items():
                merged[ck] = merged.get(ck, 0) + int(cv)
        out["attribution_counts_total"] = merged
    return out


def write_baseline(report: dict[str, Any]) -> None:
    data = json.loads(BASELINE_FILE.read_text()) if BASELINE_FILE.exists() else {"schema": 2}
    pause_root = data.setdefault(
        "pause",
        {
            "schema": 1,
            "issue": 5713,
            "note": "Empty platform object means not measured. Do not fill estimates.",
            "platforms": {"linux-aarch64": {}, "linux-x86_64": {}},
        },
    )
    plats = pause_root.setdefault("platforms", {"linux-aarch64": {}, "linux-x86_64": {}})
    plats.setdefault("linux-aarch64", {})
    plats.setdefault("linux-x86_64", {})
    plat = platform_tag()
    plats[plat] = {
        "git_sha": git_sha(),
        "runs": report["runs"],
        "pin_core": report["pin_core"],
        **{k: v for k, v in report["workloads"].items()},
    }
    BASELINE_FILE.write_text(json.dumps(data, indent=2) + "\n")


def main() -> int:
    ap = argparse.ArgumentParser(description="Issue #5713 GC/allocation pause benchmark & attribution")
    ap.add_argument("--runs", type=int, default=5, help="Repeats per workload for median (default 5)")
    ap.add_argument("--pin-core", type=int, default=0, help="CPU core for taskset (-1 disables pinning)")
    ap.add_argument("--workloads", default="s1,s2,s3", help="Comma-separated workloads: s1,s2,s3")
    ap.add_argument("--s1-live", type=int, default=200000)
    ap.add_argument("--s1-batches", type=int, default=500)
    ap.add_argument("--s2-live", type=int, default=100000)
    ap.add_argument("--s2-fibers", type=int, default=4)
    ap.add_argument("--s2-reqs", type=int, default=40)
    ap.add_argument("--s3-iters", type=int, default=60)
    ap.add_argument("--write-baseline", action="store_true")
    args = ap.parse_args()

    pin = args.pin_core if args.pin_core >= 0 else None
    wanted = {w.strip().lower() for w in args.workloads.split(",") if w.strip()}
    workloads: dict[str, Any] = {}

    if "s1" in wanted:
        s1_runs = [run_s1_once(args.s1_live, args.s1_batches, pin, trace=True) for _ in range(args.runs)]
        workloads["s1"] = median_report(s1_runs)
    if "s2" in wanted:
        s2_runs = [run_s2_once(args.s2_live, args.s2_fibers, args.s2_reqs, pin, trace=True) for _ in range(args.runs)]
        workloads["s2"] = median_report(s2_runs)
    if "s3" in wanted:
        s3_runs = [run_s3_once(args.s3_iters, pin, trace=True) for _ in range(args.runs)]
        workloads["s3"] = median_report(s3_runs)

    report = {
        "schema": 1,
        "issue": 5713,
        "platform": platform_tag(),
        "git_sha": git_sha(),
        "runs": args.runs,
        "pin_core": pin,
        "workloads": workloads,
    }
    if args.write_baseline:
        write_baseline(report)
    print(json.dumps(report, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
