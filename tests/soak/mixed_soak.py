#!/usr/bin/env python3
"""Issue #5722: mixed long-run soak (serve + rebind + evo:trial + heal).

Runs ``mixed_soak.aura`` on one Aura process, samples the process RSS,
file descriptors and thread count, and records the heap sample the
workload writes. The verdict follows the issue's acceptance rule:

* discard the first 30 minutes (or the first 25% of a shorter run),
* least-squares RSS slope < 1 MiB/hour,
* no live heap field that only grows over the post-warmup window,
* no slot-pool high-water field that keeps growing through the final tail
  (a bounded GC-window step stays flat and is reported as context only).

The 72-hour form is the weekly acceptance run; the 2-hour form is the
nightly one. Both use the same script:

    python3 tests/soak/mixed_soak.py --hours 72
    python3 tests/soak/mixed_soak.py --hours 2 --output /tmp/soak-nightly

A short smoke run:

    python3 tests/soak/mixed_soak.py --hours 0.01 --sample-seconds 1 \
        --rebind-seconds 1 --trial-seconds 2 --heal-seconds 4
"""

from __future__ import annotations

import argparse
import json
import os
import signal
import subprocess
import sys
import time
from pathlib import Path
from typing import Any

import wait_utils

ROOT = Path(__file__).resolve().parents[2]
SOAK = Path(__file__).resolve().parent


def aura_bin() -> str:
    return os.environ.get("AURA_BIN") or str(ROOT / "build" / "aura")


def read_status(pid: int) -> dict[str, int]:
    out: dict[str, int] = {}
    try:
        text = Path(f"/proc/{pid}/status").read_text()
    except OSError:
        return out
    for line in text.splitlines():
        if line.startswith(("VmRSS:", "Threads:")):
            key, _, rest = line.partition(":")
            parts = rest.split()
            if parts and parts[0].isdigit():
                out[key] = int(parts[0]) * (1024 if key == "VmRSS" else 1)
    return out


def fd_count(pid: int) -> int:
    try:
        return len(os.listdir(f"/proc/{pid}/fd"))
    except OSError:
        return 0


def flatten(value: Any, prefix: str = "") -> dict[str, float]:
    out: dict[str, float] = {}
    if isinstance(value, dict):
        for key, item in value.items():
            out.update(flatten(item, f"{prefix}.{key}" if prefix else str(key)))
    elif isinstance(value, (int, float)) and not isinstance(value, bool):
        out[prefix] = float(value)
    return out


# Live heap fields from engine:alloc-stats that may only grow if something
# is retained. Counters (requests, reclaims, pauses) are intentionally
# absent: they grow by design. Issue #6039: cells and env frames use their
# live counts, not the append-only slot high-water.
HEAP_KEYS = (
    "env_frames_live",
    "switch_snaps",
    "closures",
    "pair_arena_owned",
    "live_hash_tables",
    "subsystems.ast_arena.live_objects",
    "flat_live_nodes",
    "subsystems.ast_arena.used",
    "subsystems.runtime_pairs.used",
    "subsystems.runtime_cells.live_objects",
    "subsystems.string_heap.used",
    "subsystems.name_res_by_node.used",
    "subsystems.type_registry.used",
)

# Issue #6039: append-only slot-pool high-water fields. A GC-window freelist
# miss can ratchet these once and leave them flat for the rest of a 24h soak,
# so they are reported and only gated when they keep climbing through the
# final tail of the post-warmup window.
HIGH_WATER_KEYS = (
    "env_frames",
    "env_frames_high_water",
    "subsystems.runtime_cells.used",
    "subsystems.runtime_cells.high_water_objects",
    "subsystems.runtime_cells.capacity",
)

# alloc_account.hh documents these bytes as monotonic on purpose ("a free on
# another thread cannot subtract from a uint64 shard"), so they always grow
# with allocation. They are reported for context, never gated as a leak.
CUMULATIVE_KEYS = (
    "flat_total_nodes",
    "flat_free_slots",
    "tag_arity_buckets",
    "tag_arity_keys",
    "subsystems.runtime_heap.used",
    "subsystems.flat_ast_columns.used",
    "subsystems.pcv_heap.used",
    "subsystems.ir_soa_slab.used",
    "subsystems.fiber_nursery.used",
)


def slope_per_hour(samples: list[tuple[float, float]], warmup_seconds: float) -> float:
    kept = [sample for sample in samples if sample[0] >= warmup_seconds]
    if len(kept) < 2:
        return 0.0
    t0 = kept[0][0]
    xs = [t - t0 for t, _ in kept]
    ys = [y for _, y in kept]
    mx = sum(xs) / len(xs)
    my = sum(ys) / len(ys)
    num = sum((x - mx) * (y - my) for x, y in zip(xs, ys, strict=True))
    den = sum((x - mx) ** 2 for x in xs)
    if den <= 1e-12:
        return 0.0
    return (num / den) * 3600.0


def growth_fields(rows: list[dict[str, float]], keys: tuple[str, ...]) -> dict[str, dict[str, float]]:
    found: dict[str, dict[str, float]] = {}
    for key in keys:
        series = [row[key] for row in rows if key in row]
        if len(series) < 3:
            continue
        non_decreasing = all(b >= a for a, b in zip(series[:-1], series[1:], strict=True))
        if non_decreasing and series[-1] > series[0]:
            found[key] = {"first": series[0], "last": series[-1], "growth": series[-1] - series[0]}
    return found


def sustained_growth_fields(
    rows: list[dict[str, float]],
    keys: tuple[str, ...],
    tail_fraction: float = 0.25,
) -> dict[str, dict[str, float]]:
    """Issue #6039: growth still ratcheting through the final tail.

    High-water slot pools only grow when a GC-window freelist miss appends a
    slot; a bounded step ratchets once and stays flat. Fail only when the last
    ``tail_fraction`` of post-warmup samples still shows at least two strict
    increases, so a historic step is context while sustained growth fails.
    """
    if len(rows) < 3:
        return {}
    tail_count = max(3, int(len(rows) * tail_fraction))
    tail = rows[-tail_count:]
    found: dict[str, dict[str, float]] = {}
    for key in keys:
        series = [row[key] for row in tail if key in row]
        if len(series) < 3:
            continue
        increases = sum(1 for a, b in zip(series[:-1], series[1:], strict=True) if b > a)
        if increases >= 2 and series[-1] > series[0]:
            found[key] = {
                "first": series[0],
                "last": series[-1],
                "growth": series[-1] - series[0],
                "tail_increases": float(increases),
            }
    return found


# Issue #6044: request quality counters/gauges emitted by mixed_soak.aura.
REQUEST_QUALITY_KEYS = (
    "request_errors",
    "client_errors",
    "reconnects",
    "latency_samples",
    "latency_p50_ms",
    "latency_p99_ms",
    "latency_max_ms",
)


def request_quality_summary(samples: list[dict[str, Any]]) -> dict[str, Any] | None:
    """Summarize request error/reconnect counters and cumulative latency gauges."""
    rows: list[tuple[float, dict[str, Any]]] = []
    for sample in samples:
        workload = sample.get("workload")
        if not isinstance(workload, dict) or not all(key in workload for key in REQUEST_QUALITY_KEYS):
            continue
        rows.append((float(sample.get("t", 0.0)), workload))
    if not rows:
        return None

    def trend(key: str) -> dict[str, float]:
        values = [float(workload[key]) for _, workload in rows]
        return {"first": values[0], "last": values[-1], "min": min(values), "max": max(values)}

    first_t, first = rows[0]
    last_t, last = rows[-1]
    request_rate = 0.0
    if last_t > first_t:
        request_rate = (float(last.get("requests", 0)) - float(first.get("requests", 0))) / (last_t - first_t)
    return {
        "samples": len(rows),
        "requests_per_second": request_rate,
        "requests": trend("requests"),
        "request_errors": trend("request_errors"),
        "client_errors": trend("client_errors"),
        "reconnects": trend("reconnects"),
        "latency_samples": trend("latency_samples"),
        "latency_p50_ms": trend("latency_p50_ms"),
        "latency_p99_ms": trend("latency_p99_ms"),
        "latency_max_ms": trend("latency_max_ms"),
    }


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--hours", type=float, default=72.0)
    parser.add_argument("--sample-seconds", type=float, default=60.0)
    parser.add_argument("--rebind-seconds", type=float, default=60.0)
    parser.add_argument("--trial-seconds", type=float, default=300.0)
    parser.add_argument("--heal-seconds", type=float, default=600.0)
    parser.add_argument("--port", type=int, default=18911)
    parser.add_argument("--output", type=Path, default=SOAK / "out" / "mixed")
    parser.add_argument("--rss-limit-mib-per-hour", type=float, default=1.0)
    parser.add_argument(
        "--no-gate", action="store_true", help="report threshold failures without failing a completed workload"
    )
    args = parser.parse_args()

    args.output.mkdir(parents=True, exist_ok=True)
    latest = args.output / "latest.json"
    samples_path = args.output / "samples.jsonl"
    stdout_path = args.output / "workload.log"
    for path in (latest, samples_path, stdout_path):
        path.unlink(missing_ok=True)

    env = os.environ.copy()
    env["AURA_SANDBOX"] = "off"
    env["AURA_PATH"] = str(ROOT / "lib")
    env.pop("AURA_GC_TRACE", None)
    env.update(
        {
            "SOAK_SECONDS": str(max(1, int(args.hours * 3600))),
            "SOAK_SAMPLE_MS": str(max(100, int(args.sample_seconds * 1000))),
            "SOAK_REBIND_MS": str(max(100, int(args.rebind_seconds * 1000))),
            "SOAK_TRIAL_MS": str(max(100, int(args.trial_seconds * 1000))),
            "SOAK_HEAL_MS": str(max(100, int(args.heal_seconds * 1000))),
            "SOAK_PORT": str(args.port),
            "SOAK_OUT": str(latest),
        }
    )

    cmd = [aura_bin(), "--preset", "dev", "--grant", "network", "--grant", "ffi", str(SOAK / "mixed_soak.aura")]
    binary_version = subprocess.check_output([cmd[0], "--version"], text=True).strip()
    started = time.monotonic()
    with stdout_path.open("w") as log:
        proc = subprocess.Popen(cmd, cwd=ROOT, stdout=log, stderr=subprocess.STDOUT, env=env)
        deadline = started + args.hours * 3600 + 300
        samples: list[dict[str, Any]] = []
        rows: list[dict[str, float]] = []
        last_t: float | None = None
        poll = max(0.1, min(args.sample_seconds, 60.0) / 2)
        try:
            while proc.poll() is None and time.monotonic() < deadline:
                wait_utils.pause_for(poll)
                status = read_status(proc.pid)
                if not status:
                    continue
                record: dict[str, Any] = {
                    "t": time.monotonic() - started,
                    "rss": status.get("VmRSS", 0),
                    "threads": status.get("Threads", 0),
                    "fds": fd_count(proc.pid),
                }
                if latest.exists():
                    try:
                        payload = json.loads(latest.read_text())
                    except (OSError, json.JSONDecodeError):
                        payload = None
                    if payload is not None and payload.get("t_ms") != last_t:
                        last_t = payload.get("t_ms")
                        record["workload"] = payload
                        samples.append(record)
                        with samples_path.open("a") as sink:
                            sink.write(json.dumps(record) + "\n")
                else:
                    samples.append(record)
                payload = record.get("workload") or {}
                flat = flatten(payload.get("alloc", {}))
                if "hash_tables" in flat and "hash_free" in flat:
                    flat["live_hash_tables"] = flat["hash_tables"] - flat["hash_free"]
                for key in ("requests",) + REQUEST_QUALITY_KEYS:
                    if key in payload:
                        flat[key] = float(payload[key])
                flat["rss"] = float(record["rss"])
                flat["fds"] = float(record["fds"])
                flat["t"] = float(record["t"])
                rows.append(flat)
        except KeyboardInterrupt:
            proc.send_signal(signal.SIGINT)
        finally:
            try:
                proc.wait(timeout=wait_utils.scaled_timeout(30))
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()

    wall_hours = max(1e-9, (time.monotonic() - started) / 3600.0)
    workload_done = "SOAK-DONE" in stdout_path.read_text(errors="replace")
    warmup = min(1800.0, max(0.0, (samples[-1]["t"] if samples else 0.0) * 0.25))

    rss_points = [(float(row["t"]), row["rss"]) for row in rows if row.get("rss", 0) > 0]
    rss_slope = slope_per_hour(rss_points, warmup) / (1024 * 1024)
    heap_rows = [row for row in rows if row["t"] >= warmup]
    growing = growth_fields(heap_rows, HEAP_KEYS)
    high_water_observed = growth_fields(heap_rows, HIGH_WATER_KEYS)
    high_water_sustained = sustained_growth_fields(heap_rows, HIGH_WATER_KEYS)
    cumulative = growth_fields(heap_rows, CUMULATIVE_KEYS)
    request_quality = request_quality_summary(samples)
    try:
        workload = json.loads(latest.read_text())
    except (OSError, json.JSONDecodeError):
        workload = {}
    # The issue's verdict is defined for the 2 h nightly and 72 h weekly
    # forms. A shorter run validates the workload and the sampler; it is
    # reported as record-only, not as a pass.
    record_only = args.hours < 2.0
    failures: list[str] = []
    if proc.returncode != 0:
        failures.append(f"workload exited with status {proc.returncode}")
    if workload.get("tag") != "end" or workload.get("t_ms", 0) < int(args.hours * 3600) * 1000:
        failures.append("missing full-duration final workload sample")
    if workload.get("requests", 0) <= 0:
        failures.append("no served requests")
    if workload.get("keeps") != (workload.get("trials", 0) + 1) // 2:
        failures.append("unexpected accepted/discarded trial counts")
    if not record_only:
        if not all(workload.get(k, 0) > 0 for k in ("rebinds", "trials", "heals")):
            failures.append("missing scheduled workload operation")
        required = HEAP_KEYS + HIGH_WATER_KEYS + REQUEST_QUALITY_KEYS
        sampled = [r for r in heap_rows if r.get("rss", 0) > 0 and all(k in r for k in required)]
        expected = (args.hours * 3600 - warmup) / args.sample_seconds
        if len(sampled) < max(3, 0.9 * expected):
            failures.append("insufficient complete post-warmup RSS and live-heap samples")
    workload_failed = bool(failures) or not workload_done
    if not workload_done:
        failures.append("workload did not reach SOAK-DONE")
    if rss_slope >= args.rss_limit_mib_per_hour:
        failures.append(f"RSS slope {rss_slope:.3f} MiB/h exceeds {args.rss_limit_mib_per_hour:.3f}")
    if growing:
        failures.append("monotonically growing heap fields: " + ", ".join(sorted(growing)))
    if high_water_sustained:
        failures.append("sustained high-water slot growth: " + ", ".join(sorted(high_water_sustained)))
    request_errors = int(workload.get("request_errors", 0) or 0)
    client_errors = int(workload.get("client_errors", 0) or 0)
    if request_errors or client_errors:
        failures.append(
            "request errors: "
            f"request_errors={request_errors}, client_errors={client_errors}, "
            f"reconnects={int(workload.get('reconnects', 0) or 0)}"
        )
    if int(workload.get("requests", 0) or 0) > 0 and int(workload.get("latency_samples", 0) or 0) <= 0:
        failures.append("no request latency samples recorded")

    report = {
        "issue": 5722,
        "binary_version": binary_version,
        "hours_requested": args.hours,
        "wall_hours": wall_hours,
        "samples": len(samples),
        "workload_done": workload_done,
        "warmup_seconds": warmup,
        "rss_slope_mib_per_hour": rss_slope,
        "rss_limit_mib_per_hour": args.rss_limit_mib_per_hour,
        "growing_heaps": growing,
        "high_water_growth": high_water_observed,
        "high_water_sustained_growth": high_water_sustained,
        "cumulative_growth": cumulative,
        "request_quality": request_quality,
        "final": {
            "rebinds": workload.get("rebinds"),
            "trials": workload.get("trials"),
            "keeps": workload.get("keeps"),
            "heals": workload.get("heals"),
            "requests": workload.get("requests"),
            "request_errors": workload.get("request_errors"),
            "client_errors": workload.get("client_errors"),
            "reconnects": workload.get("reconnects"),
            "latency_samples": workload.get("latency_samples"),
            "latency_p50_ms": workload.get("latency_p50_ms"),
            "latency_p99_ms": workload.get("latency_p99_ms"),
            "latency_max_ms": workload.get("latency_max_ms"),
        },
        "record_only": record_only,
        "failures": failures,
        "ok": not workload_failed and (not failures or record_only),
    }
    (args.output / "report.json").write_text(json.dumps(report, indent=2) + "\n")

    lines = [
        "# Mixed soak report (issue #5722)",
        "",
        f"- requested: {args.hours:g} h, measured: {wall_hours:.3f} h",
        f"- samples: {len(samples)}, workload finished: {workload_done}",
        f"- RSS slope: {rss_slope:.3f} MiB/h (limit {args.rss_limit_mib_per_hour:g})",
        f"- rebinds/trials/keeps/heals/requests: "
        f"{report['final']['rebinds']}/{report['final']['trials']}/{report['final']['keeps']}/"
        f"{report['final']['heals']}/{report['final']['requests']}",
        "",
    ]
    if growing:
        lines += ["## Monotonic live-heap growth", ""]
        for key, info in sorted(growing.items()):
            lines.append(f"- `{key}`: {info['first']:.0f} -> {info['last']:.0f}")
        lines.append("")
    else:
        lines += ["No monotonic live-heap growth after warmup.", ""]
    if high_water_sustained:
        lines += ["## Sustained high-water slot growth", ""]
        for key, info in sorted(high_water_sustained.items()):
            lines.append(
                f"- `{key}`: {info['first']:.0f} -> {info['last']:.0f} ({info['tail_increases']:.0f} tail increases)"
            )
        lines.append("")
    if high_water_observed:
        lines += [
            "## Slot-pool high-water (append-only; bounded steps are context, not gated)",
            "",
        ]
        for key, info in sorted(high_water_observed.items()):
            lines.append(f"- `{key}`: {info['first']:.0f} -> {info['last']:.0f}")
        lines.append("")
    if cumulative:
        lines += [
            "## Cumulative accounting (monotonic by design, not gated)",
            "",
            "`src/core/alloc_account.hh` keeps these byte counters monotonic; they are context only.",
            "",
        ]
        for key, info in sorted(cumulative.items()):
            lines.append(f"- `{key}`: {info['first']:.0f} -> {info['last']:.0f}")
        lines.append("")
    lines += ["## Request quality", ""]
    if request_quality:
        rq = request_quality
        lines += [
            f"- samples: {rq['samples']}, request rate: {rq['requests_per_second']:.2f} r/s",
            f"- requests: {rq['requests']['first']:.0f} -> {rq['requests']['last']:.0f}",
            f"- request_errors: {rq['request_errors']['first']:.0f} -> {rq['request_errors']['last']:.0f}; "
            f"client_errors: {rq['client_errors']['first']:.0f} -> {rq['client_errors']['last']:.0f}; "
            f"reconnects: {rq['reconnects']['first']:.0f} -> {rq['reconnects']['last']:.0f}",
            f"- latency p50 ms: {rq['latency_p50_ms']['first']:.0f} -> {rq['latency_p50_ms']['last']:.0f} "
            f"(max {rq['latency_p50_ms']['max']:.0f})",
            f"- latency p99 ms: {rq['latency_p99_ms']['first']:.0f} -> {rq['latency_p99_ms']['last']:.0f} "
            f"(max {rq['latency_p99_ms']['max']:.0f})",
            f"- latency max ms: {rq['latency_max_ms']['first']:.0f} -> {rq['latency_max_ms']['last']:.0f} "
            f"(max {rq['latency_max_ms']['max']:.0f})",
            "",
        ]
    else:
        lines += ["Request quality fields were not recorded by this workload.", ""]
    verdict = "FAIL" if not report["ok"] else ("RECORD-ONLY (shorter than 2 h)" if record_only else "PASS")
    lines += ["## Verdict", "", verdict, ""]
    if record_only:
        lines.append("Run at least 2 h for a gated verdict (72 h is the weekly form).")
        lines.append("")
    for failure in failures:
        lines.append(f"- {failure}")
    (args.output / "report.md").write_text("\n".join(lines) + "\n")
    print("\n".join(lines))
    if workload_failed or (failures and not record_only and not args.no_gate):
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
