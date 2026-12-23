#!/usr/bin/env python3
"""Issue #5743 — Aura vs JVM (generational ZGC / G1) benchmark driver.

One command: ./run.sh (or python3 driver.py). The Aura side always runs; the
JVM side is skipped with a notice when no JDK is present, as the issue
requires. Metrics: metered latency (done - scheduled start, open-loop
arrivals), peak RSS, wall/CPU, LBO (Aura allocate-only baseline), and cold
start. Pause p99 is reported as a decomposition metric only.
"""

from __future__ import annotations

import argparse
import contextlib
import json
import os
import platform
import re
import resource
import shutil
import statistics
import subprocess
import sys
import tempfile
import threading
import time
from datetime import datetime, timezone
from pathlib import Path

import wait_utils

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
AURA = Path(os.environ.get("AURA_BIN", ROOT / "build" / "aura"))
JAVA_SRC = HERE / "java"
JAVA_OUT = HERE / "out" / "java"
RESULTS = HERE / "results"
REPORT = HERE / "REPORT.md"

WORKLOADS = {
    "W1": {
        "aura": HERE / "aura" / "w1_request.aura",
        "java": "W1Request",
        "env": {"W1_LIVE": 100000, "W1_REQS": 1000, "W1_INTERVAL_MS": 5},
        "latency": True,
        "lbo": True,
    },
    "W2": {
        "aura": HERE / "aura" / "w2_large_live.aura",
        "java": "W2LargeLive",
        "env": {"W2_LIVE": 2000000, "W2_ITERS": 2000},
        "latency": False,
        "lbo": False,
    },
    "W3": {
        "aura": HERE / "aura" / "w3_state_hash.aura",
        "java": "W3StateHash",
        "env": {"W3_KEYS": 60, "W3_TICKS": 1000, "W3_INTERVAL_MS": 1},
        "latency": True,
        "lbo": True,
    },
    "W4": {
        "aura": HERE / "aura" / "w4_alloc_rate.aura",
        "java": "W4AllocRate",
        "env": {"W4_PER": 100000, "W4_FIBERS": 8},
        "latency": False,
        "lbo": False,
    },
    "W5": {
        "aura": HERE / "aura" / "w5_startup.aura",
        "java": "W5Startup",
        "env": {},
        "latency": False,
        "lbo": False,
    },
}

JVM_CONFIGS = [
    ("zgc", ["-XX:+UseZGC", "-XX:+ZGenerational"]),
    ("g1", ["-XX:+UseG1GC"]),
]

# Heap tiers: the JVM default (container-aware), the tight 128 MiB tier that
# makes pause decomposition meaningful on these small workloads, and a tuned
# 1 GiB tier for the 2 GiB cgroup class. The label is part of the row name.
JVM_HEAPS = [
    ("default", []),
    ("128m", ["-Xms128m", "-Xmx128m"]),
    ("1g", ["-Xms1g", "-Xmx1g"]),
]

REPEATS = 5

_GC_PAUSE_RE = re.compile(r"Pause[^\n]*?([0-9]+(?:\.[0-9]+)?)ms\s*$", re.M)


def _read_text(path: str) -> str | None:
    try:
        return Path(path).read_text(encoding="ascii", errors="replace").strip()
    except OSError:
        return None


def cgroup_limits() -> dict[str, int]:
    """Read the v2 limits visible to this process (container or scope).

    In a container the cgroup namespace makes /sys/fs/cgroup the container
    root, so the direct files are the limits. In a systemd scope the direct
    file is absent; resolve the path from /proc/self/cgroup. An unlimited
    ("max") value is omitted rather than reported as zero.
    """
    mem = _read_text("/sys/fs/cgroup/memory.max")
    cpu = _read_text("/sys/fs/cgroup/cpu.max")
    if mem is None or mem == "max" or cpu is None:
        cg_path = ""
        proc_cgroup = _read_text("/proc/self/cgroup") or ""
        for line in proc_cgroup.splitlines():
            if line.startswith("0::"):
                cg_path = line[3:]
                break
        if cg_path:
            base = "/sys/fs/cgroup" + cg_path.rstrip("/")
            mem = _read_text(f"{base}/memory.max") or mem
            cpu = _read_text(f"{base}/cpu.max") or cpu
    limits: dict[str, int] = {}
    if mem and mem != "max":
        with contextlib.suppress(ValueError):
            limits["memory_max_bytes"] = int(mem)
    if cpu:
        parts = cpu.split()
        if len(parts) == 2 and parts[0] != "max":
            with contextlib.suppress(ValueError):
                limits["cpu_quota_us"] = int(parts[0])
                limits["cpu_period_us"] = int(parts[1])
    return limits


def _cgroup_desc(limits: dict[str, int]) -> str:
    if not limits:
        return "cgroup: none (whole box)"
    mem = limits.get("memory_max_bytes")
    quota = limits.get("cpu_quota_us")
    period = limits.get("cpu_period_us")
    mem_txt = f"{mem / (1 << 20):.0f} MiB" if mem else "max"
    cpu_txt = f"{quota}/{period} us" if quota and period else "max"
    return f"cgroup: memory.max={mem_txt} · cpu.max={cpu_txt}"


def _gc_pause_stats(text: str) -> dict:
    """Parse -Xlog:gc pause lines; decomposition metric only."""
    durations = [float(m.group(1)) for m in _GC_PAUSE_RE.finditer(text)]
    if not durations:
        return {"count": 0, "p99_ms": 0.0, "max_ms": 0.0}
    return {
        "count": len(durations),
        "p99_ms": _percentile(durations, 0.99),
        "max_ms": max(durations),
    }


def _gc_of(run: dict) -> dict:
    if run.get("gc"):
        return run["gc"]
    summary = run.get("summary") or {}
    if "pause_count" in summary:
        return {
            "count": int(summary.get("pause_count", 0)),
            "p99_ms": float(summary.get("pause_p99_us", 0)) / 1000.0,
            "max_ms": float(summary.get("pause_max_us", 0)) / 1000.0,
        }
    return {"count": None, "p99_ms": None, "max_ms": None}


def _median(values: list[float]) -> float:
    clean = [v for v in values if v is not None]
    return float(statistics.median(clean)) if clean else 0.0


def _spread_pct(values: list[float]) -> float:
    clean = [v for v in values if v is not None]
    if len(clean) < 2:
        return 0.0
    med = statistics.median(clean)
    if med <= 0:
        return 0.0
    return (max(clean) - min(clean)) / med * 100.0


def _aggregate(runs: list[dict]) -> dict:
    """Median over repeated runs; the report row uses these medians."""
    base = dict(runs[0])
    base["repeats"] = len(runs)
    base["wall_ms"] = _median([r["wall_ms"] for r in runs])
    base["cpu_s"] = _median([r["cpu_s"] for r in runs])
    base["peak_rss_bytes"] = _median([float(r["peak_rss_bytes"]) for r in runs])
    ready = [r["ready_ms"] for r in runs if r.get("ready_ms") is not None]
    base["ready_ms"] = _median(ready) if ready else None
    base["summary"] = base.get("summary") or {}
    # Median every numeric summary field (trickle wall, build_ms, wall1/wallN,
    # GC cycle/slice counts, JIT compiles) so the attribution table uses the
    # same median-of-repeats contract as the main table.
    summary = dict(base["summary"])
    numeric_keys: set[str] = set()
    for r in runs:
        for key, value in (r.get("summary") or {}).items():
            if isinstance(value, (int, float)) and not isinstance(value, bool):
                numeric_keys.add(key)
    for key in numeric_keys:
        values = []
        all_int = True
        for r in runs:
            value = (r.get("summary") or {}).get(key)
            if not isinstance(value, (int, float)) or isinstance(value, bool):
                continue
            values.append(value)
            all_int = all_int and isinstance(value, int)
        if values:
            med = _median([float(v) for v in values])
            summary[key] = int(round(med)) if all_int else med
    base["summary"] = summary
    if runs[0].get("latency"):
        base["latency"] = {
            key: _median([(r.get("latency") or {}).get(key, 0.0) for r in runs])
            for key in ("p50_ms", "p99_ms", "p999_ms", "max_ms", "metered_p99_ms")
        }
    base["spread"] = {
        "wall_pct": _spread_pct([r["wall_ms"] for r in runs]),
        "cpu_pct": _spread_pct([r["cpu_s"] for r in runs]),
        "rss_pct": _spread_pct([float(r["peak_rss_bytes"]) for r in runs]),
        "p99_pct": _spread_pct([float((r.get("latency") or {}).get("p99_ms", 0.0)) for r in runs]),
    }
    gcs = [_gc_of(r) for r in runs]
    counts = [g["count"] for g in gcs if g["count"] is not None]
    p99s = [g["p99_ms"] for g in gcs if g["p99_ms"] is not None]
    maxes = [g["max_ms"] for g in gcs if g["max_ms"] is not None]
    base["gc"] = {
        "count": int(_median(counts)) if counts else None,
        "p99_ms": _median(p99s) if p99s else None,
        "max_ms": _median(maxes) if maxes else None,
    }
    return base


def _percentile(values: list[float], q: float) -> float:
    if not values:
        return 0.0
    ordered = sorted(values)
    idx = min(len(ordered) - 1, max(0, int(round((len(ordered) - 1) * q))))
    return ordered[idx]


def _latency_stats(samples: list[tuple[int, int]]) -> dict[str, float]:
    lats = [max(0.0, float(done - due)) for due, done in samples]
    if not lats:
        return {}
    buckets: dict[int, float] = {}
    for (due, _done), lat in zip(samples, lats, strict=True):
        window = due // 100
        buckets[window] = max(buckets.get(window, 0.0), lat)
    windowed = list(buckets.values())
    return {
        "samples": len(lats),
        "p50_ms": _percentile(lats, 0.50),
        "p99_ms": _percentile(lats, 0.99),
        "p999_ms": _percentile(lats, 0.999),
        "max_ms": max(lats),
        "metered_p99_ms": _percentile(windowed, 0.99),
        "windows": len(windowed),
    }


def _run_measured(cmd: list[str], env: dict[str, str], timeout: float, cwd: Path | None = None) -> dict:
    before = resource.getrusage(resource.RUSAGE_CHILDREN)
    started = time.perf_counter()
    proc = subprocess.Popen(
        cmd,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        cwd=str(cwd) if cwd else None,
        env=env,
    )
    lines: list[str] = []
    err_lines: list[str] = []
    ready_ms: list[float | None] = [None]

    def reader() -> None:
        assert proc.stdout is not None
        for line in proc.stdout:
            lines.append(line.rstrip("\n"))
            if ready_ms[0] is None and line.strip() == "READY":
                ready_ms[0] = (time.perf_counter() - started) * 1000.0

    thread = threading.Thread(target=reader, daemon=True)
    thread.start()

    def err_reader() -> None:
        assert proc.stderr is not None
        for line in proc.stderr:
            err_lines.append(line.rstrip("\n"))

    err_thread = threading.Thread(target=err_reader, daemon=True)
    err_thread.start()

    peak = 0
    while proc.poll() is None:
        try:
            with open(f"/proc/{proc.pid}/status", encoding="ascii") as f:
                for row in f:
                    if row.startswith("VmHWM:"):
                        peak = max(peak, int(row.split()[1]) * 1024)
                        break
        except (FileNotFoundError, ProcessLookupError):
            pass
        if time.perf_counter() - started > timeout:
            proc.kill()
            break
        wait_utils.pause_for(0.02)
    thread.join()
    err_thread.join()
    wall_ms = (time.perf_counter() - started) * 1000.0
    after = resource.getrusage(resource.RUSAGE_CHILDREN)
    cpu_s = (after.ru_utime + after.ru_stime) - (before.ru_utime + before.ru_stime)
    stderr = "\n".join(err_lines)
    summary = None
    samples: list[tuple[int, int]] = []
    for line in lines:
        if line.startswith("SAMPLE "):
            parts = line.split()
            if len(parts) == 3:
                samples.append((int(parts[1]), int(parts[2])))
        elif re.match(r"^W\d ", line):
            try:
                summary = json.loads(line.split(" ", 1)[1])
            except json.JSONDecodeError:
                summary = {"unparsed": line}
    return {
        "returncode": proc.returncode,
        "wall_ms": wall_ms,
        "cpu_s": cpu_s,
        "peak_rss_bytes": peak,
        "ready_ms": ready_ms[0],
        "samples": samples,
        "summary": summary,
        "stderr": stderr[-600:],
    }


def aura_env(extra: dict[str, int | str]) -> dict[str, str]:
    env = dict(os.environ)
    env["AURA_SANDBOX"] = "off"
    env["AURA_PIPELINE_STRICT"] = "0"
    env["AURA_PATH"] = str(ROOT / "lib")
    for key, value in extra.items():
        env[key] = str(value)
    return env


def run_aura(workload: str, extra_env: dict | None = None, timeout: float = 300) -> dict:
    spec = WORKLOADS[workload]
    env = aura_env({**spec["env"], **(extra_env or {})})
    result = _run_measured([str(AURA), str(spec["aura"])], env, timeout)
    result["tool"] = "aura"
    if spec["latency"]:
        result["latency"] = _latency_stats(result["samples"])
    return result


def java_available() -> bool:
    return shutil.which("java") is not None and shutil.which("javac") is not None


def compile_java() -> None:
    JAVA_OUT.mkdir(parents=True, exist_ok=True)
    sources = sorted(str(p) for p in JAVA_SRC.glob("*.java"))
    subprocess.run(["javac", "-d", str(JAVA_OUT), *sources], check=True)
    subprocess.run(
        ["jar", "--create", "--file", str(JAVA_OUT.parent / "bench.jar"), "-C", str(JAVA_OUT), "."],
        check=False,
    )


def run_java(workload: str, jvm: str, heap_label: str = "default", timeout: float = 300) -> dict:
    spec = WORKLOADS[workload]
    flags = dict(JVM_CONFIGS)[jvm]
    # The 128 MiB tier makes the pause decomposition meaningful on these
    # small workloads; the 1 GiB tier is the tuned option for the 2 GiB
    # cgroup class. The default tier is the JVM's container-aware sizing.
    heap = dict(JVM_HEAPS)[heap_label]
    env = dict(os.environ)
    for key, value in spec["env"].items():
        env[key] = str(value)
    with tempfile.NamedTemporaryFile(suffix=".gc.log", delete=False) as gc_log:
        gc_path = gc_log.name
    cmd = [
        "java",
        *flags,
        *heap,
        f"-Xlog:gc:file={gc_path}",
        "-cp",
        str(JAVA_OUT),
        spec["java"],
    ]
    try:
        result = _run_measured(cmd, env, timeout)
        try:
            result["gc"] = _gc_pause_stats(Path(gc_path).read_text(encoding="utf-8", errors="replace"))
        except OSError:
            result["gc"] = {"count": 0, "p99_ms": 0.0, "max_ms": 0.0}
    finally:
        with contextlib.suppress(OSError):
            os.unlink(gc_path)
    result["tool"] = f"jvm-{jvm}" + ("" if heap_label == "default" else f"-{heap_label}")
    if spec["latency"]:
        result["latency"] = _latency_stats(result["samples"])
    return result


def _fmt_bytes(value: float) -> str:
    return f"{value / (1024 * 1024):.1f} MiB"


def _host_info() -> str:
    parts = [platform.system(), platform.machine()]
    if java_available():
        try:
            r = subprocess.run(
                ["java", "-version"], capture_output=True, text=True, timeout=wait_utils.scaled_timeout(20)
            )
            first = (r.stderr or r.stdout).splitlines()
            if first:
                parts.append(first[0])
        except (OSError, subprocess.SubprocessError):
            parts.append("jdk: version unknown")
    try:
        r = subprocess.run(
            ["git", "-C", str(ROOT), "rev-parse", "--short", "HEAD"],
            capture_output=True,
            text=True,
            timeout=wait_utils.scaled_timeout(10),
        )
        if r.returncode == 0:
            parts.append("commit " + r.stdout.strip())
    except (OSError, subprocess.SubprocessError):
        pass
    return " · ".join(parts)


def _summary_num(summary: dict, key: str):
    value = summary.get(key)
    return value if isinstance(value, (int, float)) and not isinstance(value, bool) else None


def _phase_split(total, build, fmt: str, unit: str = "") -> str:
    if total is None:
        return "—"
    if build is None:
        return f"{fmt.format(total)}{unit}"
    return (
        f"{fmt.format(total)}{unit} "
        f"(build {fmt.format(build)}{unit} / trickle {fmt.format(max(0, total - build))}{unit})"
    )


def _attribution_row(name: str, r: dict) -> str:
    summary = r.get("summary") or {}
    build_ms = _summary_num(summary, "build_ms")
    trickle_ms = _summary_num(summary, "wall_ms")
    wall1 = _summary_num(summary, "wall1_ms")
    walln = _summary_num(summary, "wallN_ms")
    if build_ms is not None:
        wall_split = f"build {build_ms:.0f} + trickle {trickle_ms:.0f} ms" if trickle_ms is not None else "—"
    elif wall1 is not None and walln is not None:
        wall_split = f"wall1 {wall1:.0f} + wallN {walln:.0f} ms"
    elif trickle_ms is not None:
        wall_split = f"script {trickle_ms:.0f} ms"
    else:
        wall_split = "—"
    minor = _summary_num(summary, "gc-cycles-minor")
    full = _summary_num(summary, "gc-cycles-full")
    slices = _summary_num(summary, "gc-pause-count")
    if slices is None:
        slices = _summary_num(summary, "pause_count")
    pause_us = _summary_num(summary, "gc-pause-total-us")
    compiles = _summary_num(summary, "jit_compiles")
    minor_txt = _phase_split(minor, _summary_num(summary, "build-gc-cycles-minor"), "{:.0f}")
    full_txt = _phase_split(full, _summary_num(summary, "build-gc-cycles-full"), "{:.0f}")
    slices_txt = _phase_split(slices, _summary_num(summary, "build-gc-pause-count"), "{:.0f}")
    pause_txt = _phase_split(
        pause_us / 1000.0 if pause_us is not None else None,
        (
            _summary_num(summary, "build-gc-pause-total-us") / 1000.0
            if _summary_num(summary, "build-gc-pause-total-us") is not None
            else None
        ),
        "{:.2f}",
        " ms",
    )
    return (
        f"| {name} | {wall_split} | {r['wall_ms']:.0f} ms | {r['cpu_s']:.2f} s | "
        f"{minor_txt} | {full_txt} | {slices_txt} | {pause_txt} | "
        f"{f'{compiles:.0f}' if compiles is not None else '—'} |"
    )


def _attribution_table(runs: dict) -> list[str]:
    lines = [
        "### Phase attribution (Aura rows; medians)",
        "",
        "| Row | Phase wall | Process wall | CPU | Minor cycles (build/trickle) | "
        "Full cycles (build/trickle) | STW slices (build/trickle) | "
        "STW total (build/trickle) | JIT compiles |",
        "|---|---|---|---|---|---|---|---|---|",
    ]
    for workload, rows in runs.items():
        for r in rows:
            if r.get("tool") != "aura":
                continue
            lines.append(_attribution_row(f"{workload} {r['tool']}", r))
    return lines


def _row(name: str, r: dict) -> str:
    if r.get("returncode") not in (0, None):
        return f"| {name} | failed (rc={r['returncode']}) | — | — | — | — | — |"
    lat = r.get("latency") or {}
    summary = r.get("summary") or {}
    p50 = f"{lat['p50_ms']:.2f}" if lat else "—"
    p99 = f"{lat['p99_ms']:.2f}" if lat else "—"
    metered = f"{lat['metered_p99_ms']:.2f}" if lat else "—"
    if "wall1_ms" in summary and summary.get("wallN_ms") and summary["wall1_ms"] >= 5:
        speed = f" ({summary['fibers'] * summary['wall1_ms'] / max(1, summary['wallN_ms']):.2f}x)"
    else:
        speed = ""
    wall = round(r["ready_ms"]) if r.get("ready_ms") is not None else summary.get("wall_ms", round(r["wall_ms"]))
    gc = r.get("gc") or {}
    gc_txt = f"{int(gc['count'])} / {gc['p99_ms']:.1f} / {gc['max_ms']:.1f}" if gc.get("count") is not None else "—"
    return (
        f"| {name} | {wall} ms{speed} | {p50} | {p99} | {metered} | "
        f"{_fmt_bytes(r['peak_rss_bytes'])} | {r['cpu_s']:.2f} s | {gc_txt} |"
    )


def run_bench(quick: bool, use_jvm: bool, repeats: int) -> dict:
    scale = 10 if quick else 1
    runs: dict[str, list[dict]] = {}
    jvm_ok = use_jvm and java_available()
    if use_jvm and not jvm_ok:
        print("JVM side skipped: java/javac not found (issue #5743 permits this).", file=sys.stderr)
    if jvm_ok:
        compile_java()

    for workload in WORKLOADS:
        spec = WORKLOADS[workload]
        scaled = {k: max(1, v // scale) for k, v in spec["env"].items()}
        spec["env"] = scaled
        rows = [_aggregate([run_aura(workload) for _ in range(repeats)])]
        if spec["lbo"]:
            baseline = _aggregate([run_aura(workload, {"AURA_GC_ALLOC_ONLY": "1"}) for _ in range(repeats)])
            normal = rows[0]
            rows[0]["lbo"] = {
                "cpu_ratio": normal["cpu_s"] / max(baseline["cpu_s"], 1e-9),
                "wall_ratio": normal["wall_ms"] / max(baseline["wall_ms"], 1e-9),
            }
        if jvm_ok:
            for jvm, _ in JVM_CONFIGS:
                for heap_label, _ in JVM_HEAPS:
                    rows.append(_aggregate([run_java(workload, jvm, heap_label) for _ in range(repeats)]))
        runs[workload] = rows
        status = ", ".join(f"{r['tool']}={'ok' if r.get('returncode') == 0 else r.get('returncode')}" for r in rows)
        print(f"{workload}: {status}")
    return runs


def write_report(runs: dict, quick: bool, repeats: int) -> None:
    stamp = datetime.now(timezone.utc).strftime("%Y-%m-%d %H:%M UTC")
    lines = [
        "<!-- vs-jvm:begin -->",
        f"Generated: {stamp}" + (" (quick sizes)" if quick else ""),
        f"Host: {_host_info()}",
        _cgroup_desc(cgroup_limits()),
        "",
        "| Workload | Wall | p50 ms | p99 ms | metered p99 ms | peak RSS | CPU | GC pauses (n / p99 / max ms) |",
        "|---|---|---|---|---|---|---|---|",
    ]
    for _workload, rows in runs.items():
        for r in rows:
            name = r["tool"]
            if r.get("lbo"):
                name += f" (LBO cpu x{r['lbo']['cpu_ratio']:.2f})"
            lines.append(_row(f"{_workload} {name}", r))
    lines.append("")
    lines += _attribution_table(runs)
    lines += [
        "",
        f"Each row is the median of {repeats} runs; per-row spread is kept in results/latest.json.",
        "Notes: metered latency = done - scheduled start at a fixed open-loop",
        "arrival rate, p99 over 100 ms windows. Pause p99 is a decomposition",
        "metric only. LBO = Aura run / Aura allocate-only run (CPU), where the",
        "baseline sets AURA_GC_ALLOC_ONLY=1. W1-W5 JVM rows use generational",
        "ZGC and G1 with the default heap plus fixed 128 MiB (-128m) and 1 GiB",
        "(-1g) tiers. For W5 the Wall column is spawn -> READY (cold start), not the sleep.",
        "Java rows report no pause decomposition (-1); JVM pauses are not used",
        "as the headline metric.",
        "",
        "<!-- vs-jvm:end -->",
    ]
    spread = {"wall_pct": 0.0, "cpu_pct": 0.0, "rss_pct": 0.0, "p99_pct": 0.0}
    for rows in runs.values():
        for r in rows:
            for key, value in (r.get("spread") or {}).items():
                spread[key] = max(spread[key], value)
    lines.insert(
        4,
        "Repeat spread (max over rows): wall {:.1f}% · CPU {:.1f}% · RSS {:.1f}% · p99 {:.1f}%".format(
            spread["wall_pct"], spread["cpu_pct"], spread["rss_pct"], spread["p99_pct"]
        ),
    )
    block = "\n".join(lines)
    if REPORT.exists():
        text = REPORT.read_text(encoding="utf-8")
        pattern = re.compile(r"<!-- vs-jvm:begin -->.*?<!-- vs-jvm:end -->", re.S)
        text = pattern.sub(block, text)
    else:
        text = "# Aura vs JVM GC Benchmark (Issue #5743)\n\n" + block + "\n"
    REPORT.write_text(text, encoding="utf-8")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--quick", action="store_true", help="10x smaller workloads")
    parser.add_argument("--no-jvm", action="store_true", help="Aura side only")
    parser.add_argument("--repeats", type=int, default=REPEATS, help="runs per row (default 5)")
    args = parser.parse_args()

    if not AURA.is_file():
        print(f"aura binary not found at {AURA} (set AURA_BIN)", file=sys.stderr)
        return 2
    RESULTS.mkdir(exist_ok=True)
    repeats = max(1, args.repeats)
    runs = run_bench(args.quick, use_jvm=not args.no_jvm, repeats=repeats)
    stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ")
    payload = {
        "issue": 5743,
        "quick": args.quick,
        "repeats": repeats,
        "cgroup": cgroup_limits(),
        "runs": runs,
    }
    (RESULTS / f"vs-jvm-{stamp}.json").write_text(json.dumps(payload, indent=1), encoding="utf-8")
    (RESULTS / "latest.json").write_text(json.dumps(payload, indent=1), encoding="utf-8")
    write_report(runs, args.quick, repeats)
    print(f"report: {REPORT}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
