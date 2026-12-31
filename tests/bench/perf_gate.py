#!/usr/bin/env python3
"""Issue #5721: PR and nightly performance regression gate."""

from __future__ import annotations

import argparse
import json
import math
import os
import statistics
import subprocess
import sys
import time
from pathlib import Path

import alloc_bench
import pause_bench as pause
from heartbeat_bench import measure_heartbeat
from perf_micro import measure_micro

import wait_utils

PAUSE_KEYS = ("p99_to_ref", "max_to_ref", "pause_fraction")
REQUEST_KEYS = ("request_p99_pause_to_ref", "collections_per_request")
METERED_KEYS = ("s2.metered_p99_ms", "s2.gc_cpu_overrun_windows", "s2.lbo_cpu_ratio")
FLOORS = {"jit.primitive_speedup", "jit.ffi_speedup", "aot.speedup_over_jit", "alloc.speedup_8"}
# S2's serving window usually contains one native GC pause (~1.4-1.7 ms) whose
# duration does not scale with the interpreted arithmetic control loop. The
# control loop itself spans 13-37 ms across shared runners, so dividing by it
# made the pause ratio drift by >30% while pause duration stayed flat. Cap the
# denominator at a 25 ms floor; arena-off regressions still push pauses to
# 4-9 ms (>0.16 against the same bound).
S2_REF_FLOOR_MS = 25.0
NIGHTLY_S2_EXTRA_KEYS = ("promotion_rate_pct", "region_fragmentation_pct")
PENDING = {}
METERED_SCRIPT = Path(__file__).resolve().parent / "metered_s2.aura"


def measure_pauses(name, core, details, full=False, *, extended=False):
    if name.startswith("s1"):
        runs = [pause.run_s1_once(200000 if full else 40000, 500 if full else 40, core, True) for _ in range(5)]
        keys = PAUSE_KEYS
    else:
        runs = [pause.run_s2_once(100000, 4, 40, core, True, min_ref_ms=S2_REF_FLOOR_MS) for _ in range(5)]
        keys = PAUSE_KEYS + REQUEST_KEYS
        if extended:
            keys = keys + NIGHTLY_S2_EXTRA_KEYS
    # Keep the actual milliseconds and their paired controls for diagnosis.
    details[name] = [
        {
            "ref_ms": r["ref_ms"],
            "effective_ref_ms": max(r["ref_ms"], S2_REF_FLOOR_MS) if name == "s2" else r["ref_ms"],
            "p999_ms": r["p999_ms"],
            "pause_fraction": r["pause_fraction"],
            "p99_ms": r["p99_to_ref"] * (max(r["ref_ms"], S2_REF_FLOOR_MS) if name == "s2" else r["ref_ms"]),
            "max_ms": r["max_to_ref"] * (max(r["ref_ms"], S2_REF_FLOOR_MS) if name == "s2" else r["ref_ms"]),
            **(
                {
                    "request_p99_pause_ms": r["request_p99_pause_to_ref"] * max(r["ref_ms"], S2_REF_FLOOR_MS),
                    "promotion_rate_pct": r["promotion_rate_pct"],
                    "region_fragmentation_pct": r["region_fragmentation_pct"],
                }
                if name == "s2"
                else {}
            ),
        }
        for r in runs
    ]
    return {f"{name}.{key}": statistics.median(r[key] for r in runs) for key in keys}


def measure_arena(core):
    # #5714's single-fiber case exposes collections hidden by concurrent
    # workers. Count collections during the requests only.
    sample = pause.run_s2_once(50000, 1, 250, core, True)
    return {"arena.collections_per_request": sample["collections_per_request"]}


def _percentile(values: list[float], q: float) -> float:
    if not values:
        return 0.0
    ordered = sorted(values)
    return ordered[min(len(ordered) - 1, max(0, int(round((len(ordered) - 1) * q))))]


def metered_stats(samples: list[tuple[int, int]]) -> dict[str, float]:
    """Issue #5721: done - scheduled start, p99 over 100 ms windows."""
    lats = [float(done - due) for due, done in samples]
    windowed: dict[int, float] = {}
    for due, done in samples:
        window = due // 100
        windowed[window] = max(windowed.get(window, 0.0), float(done - due))
    return {
        "p50_ms": _percentile(lats, 0.50),
        "p99_ms": _percentile(lats, 0.99),
        "metered_p99_ms": _percentile(list(windowed.values()), 0.99),
    }


def _parse_metered(stdout: str) -> tuple[list[tuple[int, int]], dict]:
    samples: list[tuple[int, int]] = []
    summary: dict = {}
    for line in stdout.splitlines():
        if line.startswith("SAMPLE "):
            parts = line.split()
            if len(parts) == 3:
                samples.append((int(parts[1]), int(parts[2])))
        elif line.startswith("S2M "):
            summary = json.loads(line[4:])
    return samples, summary


def checked_metered_run(core, *, alloc_only=False):
    env = {"S2_REQS": "500"}
    if alloc_only:
        env["AURA_GC_ALLOC_ONLY"] = "1"
    res = pause.run_aura_measured(METERED_SCRIPT, extra_env=env, pin_core=core)
    samples, summary = _parse_metered(res["stdout"])
    if res["returncode"] or summary.get("reqs") != 500 or len(samples) != 500:
        raise ValueError(f"incomplete metered S2: rc={res['returncode']} samples={len(samples)}")
    return res, samples, summary


def measure_metered(core, details):
    res, samples, summary = checked_metered_run(core)
    stats = metered_stats(samples)
    details["metered"] = {"samples": stats, "summary": summary, "cpu_s": res["cpu_s"]}
    return {
        "s2.metered_p99_ms": stats["metered_p99_ms"],
        "s2.gc_cpu_overrun_windows": float(summary["gc_overrun_windows"]),
    }


def measure_lbo(core, details):
    """Aura CPU relative to the allocate-only baseline (#5743 definition)."""
    normal, _, _ = checked_metered_run(core)
    baseline, _, _ = checked_metered_run(core, alloc_only=True)
    if normal["cpu_s"] <= 0 or baseline["cpu_s"] <= 0:
        raise ValueError(
            f"incomplete LBO pair: rc={normal['returncode']}/{baseline['returncode']} cpu={baseline['cpu_s']}"
        )
    ratio = normal["cpu_s"] / baseline["cpu_s"]
    details["lbo"] = {
        "normal_cpu_s": normal["cpu_s"],
        "alloc_only_cpu_s": baseline["cpu_s"],
        "ratio": ratio,
    }
    return {"s2.lbo_cpu_ratio": ratio}


def measure_soak(seconds, core, details):
    interval = min(30, seconds / 20)
    res = pause.run_aura_measured(
        pause.BENCH / "pause_s3_rebind_evo.aura",
        extra_env={"AURA_S3_SECONDS": str(seconds)},
        extra_args=["--grant", "mutate"],
        pin_core=core,
        sample_rss=True,
        rss_interval=interval,
        timeout=seconds + 120,
    )
    summary = pause.parse_summary_line(res["stdout"])
    if (
        res["returncode"]
        or summary.get("wall_ms", 0) < seconds * 1000
        or summary.get("iters", 0) <= 0
        or summary.get("keeps") != summary["iters"]
        or res["rss_sample_count"] < 0.9 * seconds / interval
        or res["rss_sample_span_s"] < 0.9 * seconds
    ):
        raise ValueError(f"incomplete S3 soak: {summary} {res['stderr'][-400:]}")
    details["s3"] = {
        "iterations": summary["iters"],
        "wall_ms": summary["wall_ms"],
        "rss_sample_count": res["rss_sample_count"],
        "rss_sample_span_s": res["rss_sample_span_s"],
    }
    return res["rss_slope_mb_per_hour"]


def measure_scaling():
    scaling = alloc_bench.run_s4()
    if scaling["exit"] or not scaling["totals_ok"] or min(scaling["walls_ms"].values()) <= 0:
        raise ValueError("incomplete #5637 allocation scaling workload")
    return {"alloc.speedup_8": scaling["speedup"]["8"]}


def measure_adaptive():
    """Issue #6038: adaptive-JIT micro metrics (recorded + enforced).

    Keeps the new gate cheap: recursive fib measures tier/native gain and
    hotness_overhead measures the profile switch at the 1M-call scale.
    """
    bench_dir = Path(__file__).resolve().parent
    env_base = os.environ.copy()
    env_base["AURA_SANDBOX"] = "off"

    def timed(script: str, extra: dict[str, str]) -> float:
        env = env_base.copy()
        env.update(extra)
        t0 = time.perf_counter()
        proc = subprocess.run(
            [pause.AURA, "--quiet", "--preset", "dev", str(bench_dir / script)],
            capture_output=True,
            text=True,
            timeout=wait_utils.scaled_timeout(60),
            env=env,
        )
        if proc.returncode != 0:
            raise ValueError(f"adaptive bench {script} failed: {proc.stderr[-240:]}")
        return time.perf_counter() - t0

    def median(values: list[float]) -> float:
        s = sorted(values)
        return s[len(s) // 2]

    tier_off = median([timed("adaptive_tier_math.aura", {"AURA_TIER_JIT": "0"}) for _ in range(3)])
    tier_on = median([timed("adaptive_tier_math.aura", {}) for _ in range(3)])
    speedup = tier_off / tier_on if tier_on > 0 else 0.0
    p_off_samples = []
    p_on_samples = []
    for _ in range(5):
        p_off_samples.append(timed("hotness_overhead.aura", {"AURA_FEEDBACK_PROFILE": "0", "AURA_TIER_JIT": "0"}))
        p_on_samples.append(timed("hotness_overhead.aura", {"AURA_FEEDBACK_PROFILE": "1", "AURA_TIER_JIT": "0"}))
    p_off = median(p_off_samples)
    p_on = median(p_on_samples)
    overhead = p_on / p_off - 1.0 if p_off > 0 else 1.0
    if speedup < 1.3:
        raise ValueError(f"adaptive.tier2_speedup {speedup:.3f} < 1.3")
    if overhead > 0.03:
        raise ValueError(f"adaptive.profile_overhead {overhead:.4f} > 3%")
    return {
        "adaptive.tier2_speedup": speedup,
        "adaptive.profile_overhead": overhead,
        "adaptive.warmup_ms": tier_on * 1000.0,
    }


def measure_embodied():
    """Issue #6224: embodied commonsense stdlib tick p99 < 1 ms gate."""
    script = Path(__file__).resolve().parent / "embodied_tick.aura"
    # Restricted default ignores AURA_SANDBOX=off; embodied tick loads std/ffi.
    res = pause.run_aura_measured(script, pin_core=None, extra_args=["--grant", "ffi"])
    line = next((ln for ln in res["stdout"].splitlines() if ln.startswith("EMBODIED_TICK ")), None)
    if line is None:
        raise ValueError(f"embodied tick benchmark missing result (rc={res['returncode']}): {res['stderr'][-300:]}")
    data = json.loads(line[len("EMBODIED_TICK ") :])
    p99_ms = float(data["p99_ns"]) / 1_000_000.0
    if not data.get("pass") or p99_ms >= 1.0:
        raise ValueError(f"embodied.tick_p99_ms {p99_ms:.4f} >= 1.0")
    return {"embodied.tick_p99_ms": p99_ms}


def compare(values, limits):
    rows = []
    for key, value in values.items():
        if not math.isfinite(value):
            raise ValueError(f"{key}: non-finite measurement")
        rule = limits.get(key)
        direction = "min" if key in FLOORS else "max"
        status = "record-only"
        if rule is not None:
            limit = rule[direction]
            if not math.isfinite(limit):
                raise ValueError(f"{key}: non-finite baseline")
            failed = value < limit if direction == "min" else value > limit
            status = "regression" if failed else "pass"
        rows.append({"metric": key, "value": value, "direction": direction, "baseline": rule, "status": status})
    return rows


def check_workload(measure, limits, confirm):
    rows = compare(measure(), limits)
    failures = {r["metric"]: r["value"] for r in rows if r["status"] == "regression"}
    if confirm and failures:
        second = {r["metric"]: r for r in compare(measure(), limits)}
        for i, row in enumerate(rows):
            key = row["metric"]
            if key in failures:
                rows[i] = {**second[key], "first_value": failures[key]}
    return rows


def calibrated_platform(reports):
    """Generate a candidate stanza; changing a checked-in limit requires review."""
    first = reports[0]
    identity = ("schema", "profile", "platform", "git_sha", "aura_version")
    if first["profile"] == "nightly":
        # Nightly baselines may aggregate the first complete report and later
        # nightly samples; PR baselines stay one revision/binary/code.
        identity = ("schema", "profile", "platform")
    minimum = 20 if first["profile"] == "pr" else 1
    if len(reports) < minimum or any(
        any(r[k] != first[k] for k in identity) or r.get("errors") or r.get("complete") is False for r in reports
    ):
        raise ValueError(f"need {minimum} complete reports with the same revision, binary, platform and profile")
    series = {}
    expected = {f"s1.{key}" for key in PAUSE_KEYS} | {f"s2.{key}" for key in PAUSE_KEYS + REQUEST_KEYS}
    expected.update(
        (
            "arena.collections_per_request",
            "jit.primitive_speedup",
            "jit.ffi_speedup",
            "aot.speedup_over_jit",
            "ffi.call_ratio",
            "ext.call_ratio",
            "embodied.tick_p99_ms",
            *METERED_KEYS,
        )
    )
    exclusive = (
        {f"s1_full.{key}" for key in PAUSE_KEYS}
        | {f"s2.{key}" for key in NIGHTLY_S2_EXTRA_KEYS}
        | {"alloc.speedup_8", "io.jitter_fraction", "s3.rss_mib_per_hour"}
    )
    if first["profile"] == "nightly":
        expected.update(exclusive)
    for report in reports:
        sample = {row["metric"]: row["value"] for row in report["results"]}
        if sample.keys() != expected:
            raise ValueError("inconsistent metric set in calibration reports")
        for key, value in sample.items():
            if not math.isfinite(value):
                raise ValueError(f"{key}: non-finite measurement")
            series.setdefault(key, []).append(value)
    limits = {}
    for key, values in series.items():
        if first["profile"] == "nightly" and key not in exclusive:
            continue
        floor = key in FLOORS
        edge = min(values) if floor else max(values)
        # Use the measured envelope and #5637's ratio headroom. In particular,
        # a negative RSS slope must move upward when adding upper-bound slack.
        slack = abs(edge) * alloc_bench.RATIO_RANGE
        limits[key] = {
            "median": statistics.median(values),
            ("min" if floor else "max"): edge - slack if floor else edge + slack,
        }
    source = reports[-1] if first["profile"] == "nightly" else first
    stanza = {
        "git_sha": source["git_sha"],
        "aura_version": source["aura_version"],
        "runs": len(reports),
        "limits": limits,
    }
    if first["profile"] == "nightly":
        shas = list(dict.fromkeys(r["git_sha"] for r in reports))
        if len(shas) > 1:
            stanza["git_shas"] = shas
    return {first["profile"]: stanza}


def markdown(report):
    lines = [
        f"### Performance gate · {report['platform']} · {report['profile']}",
        "",
        "| Metric | Observed | Baseline median | Limit | Result |",
        "|---|---:|---:|---:|---|",
    ]
    for r in report["results"]:
        rule, d = r["baseline"], r["direction"]
        median = f"{rule['median']:.5g}" if rule else "—"
        limit = f"{d} {rule[d]:.5g}" if rule else "—"
        lines.append(f"| {r['metric']} | {r['value']:.5g} | {median} | {limit} | {r['status']} |")
    for profile, sha in report["baselines"].items():
        lines.append(f"\n{profile} baseline `{sha}`, tested `{report['git_sha']}`.")
    for row in report["results"]:
        if "first_value" in row:
            lines.append(f"\n{row['metric']} first measured {row['first_value']:.5g}; the table shows the repeat.")
    for name, error in report.get("errors", {}).items():
        lines.append(f"\nMeasurement failed for {name}: {error}")
    lines.extend(f"\nPending {key} (#{issue})." for key, issue in PENDING.items())
    return "\n".join(lines) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--profile", choices=["pr", "nightly"], default="pr")
    parser.add_argument(
        "--calibrate",
        type=Path,
        nargs="+",
        metavar="REPORT",
        help="print a platform baseline candidate from repeated saved reports",
    )
    parser.add_argument("--output", type=Path, default=Path("perf-report.json"))
    parser.add_argument("--markdown", type=Path)
    args = parser.parse_args()
    if args.calibrate:
        print(json.dumps(calibrated_platform([json.loads(p.read_text()) for p in args.calibrate]), indent=2))
        return 0
    platform = pause.platform_tag()
    baseline = json.loads(pause.BASELINE_FILE.read_text())["performance"]["platforms"].get(platform, {})
    profiles = ["pr", "nightly"] if args.profile == "nightly" else ["pr"]
    limits = {key: rule for profile in profiles for key, rule in baseline.get(profile, {}).get("limits", {}).items()}
    version = subprocess.check_output([pause.AURA, "--version"], text=True).strip()
    core = min(os.sched_getaffinity(0))
    report = {
        "schema": 1,
        "profile": args.profile,
        "platform": platform,
        "git_sha": pause.git_sha(),
        "aura_version": version,
        "pin_core": core,
        "pending": PENDING,
        "samples": {},
        "errors": {},
        "baselines": {profile: baseline[profile]["git_sha"] for profile in profiles if profile in baseline},
        "complete": False,
        "results": [],
    }
    details = report["samples"]

    def heartbeat():
        jitter = measure_heartbeat(10000, pause.AURA)
        details["heartbeat"] = {"connections": 10000, "interval_ms": 20, "max_jitter_ms": jitter}
        return {"io.jitter_fraction": jitter / 20}

    # S1 is a single-threaded workload: leave it unpinned so the scheduler can
    # dodge a stolen/contended vCPU. Pinned to core 0 on shared runners, a
    # single host preemption showed up as the run's max pause (a 1.7-12 ms
    # spike) and failed the max_to_ref gate while p99 stayed flat.
    measurements = [
        ("S1", lambda: measure_pauses("s1", None, details)),
        (
            "S2",
            lambda: measure_pauses("s2", core, details, extended=args.profile == "nightly"),
        ),
        ("S2 metered", lambda: measure_metered(core, details)),
        ("S2 LBO", lambda: measure_lbo(core, details)),
        ("request arena", lambda: measure_arena(core)),
        ("JIT/AOT/FFI", lambda: measure_micro(core, details)),
        ("adaptive", measure_adaptive),
        ("embodied", measure_embodied),
    ]
    if args.profile == "nightly":
        measurements.extend(
            [
                ("S1 full", lambda: measure_pauses("s1_full", None, details, full=True)),
                ("8 fibers", measure_scaling),
                ("10000 idle connections", heartbeat),
                ("2h S3", lambda: {"s3.rss_mib_per_hour": measure_soak(7200, core, details)}),
            ]
        )
    for name, measure in measurements:
        try:
            rows = check_workload(measure, limits, args.profile == "pr")
            report["results"].extend(rows)
        except (ValueError, KeyError, RuntimeError, OSError, subprocess.SubprocessError) as exc:
            report["errors"][name] = str(exc)
            print(f"{name}: {exc}", file=sys.stderr, flush=True)
        # Preserve earlier workloads even if the runner interrupts the soak.
        args.output.write_text(json.dumps(report, indent=2, allow_nan=False) + "\n")
    report["complete"] = not report["errors"]
    args.output.write_text(json.dumps(report, indent=2, allow_nan=False) + "\n")
    body = markdown(report)
    if args.markdown:
        args.markdown.write_text(body)
    print(body)
    return int(
        bool(report["errors"]) or (args.profile == "pr" and any(r["status"] == "regression" for r in report["results"]))
    )


if __name__ == "__main__":
    sys.exit(main())
