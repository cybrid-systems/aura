#!/usr/bin/env python3
"""Offline summarizer for AURA_GC_TRACE JSONL files (Issue #6086 G2).

Outputs STW counts, window ratio, single-STW percentiles (P50/P95/P99/P99.9/max),
per-phase breakdown (safepoint / safepoint_timeout / roots / mark / sweep /
compact / malloc_trim), per-cycle attribution (full vs sticky minor, slices/cycle),
and GC-related non-STW after-STW sweep timings (closures_after_stw /
envframes_after_stw).

STW definition matches #6079 / #6084 / #6086:
  STW = phase=="total" + phase=="safepoint_timeout"
"""

from __future__ import annotations

import argparse
import json
import sys
from collections import defaultdict
from pathlib import Path
from typing import Any


def percentile(sorted_vals: list[int], p: float) -> int:
    if not sorted_vals:
        return 0
    idx = min(len(sorted_vals) - 1, int(p * (len(sorted_vals) - 1)))
    return sorted_vals[idx]


def summarize_phase(vals: list[int]) -> dict[str, Any]:
    if not vals:
        return {
            "count": 0,
            "total_us": 0,
            "p50_us": 0,
            "p95_us": 0,
            "p99_us": 0,
            "p999_us": 0,
            "max_us": 0,
        }
    s = sorted(vals)
    return {
        "count": len(s),
        "total_us": sum(s),
        "p50_us": percentile(s, 0.50),
        "p95_us": percentile(s, 0.95),
        "p99_us": percentile(s, 0.99),
        "p999_us": percentile(s, 0.999),
        "max_us": s[-1],
    }


def parse_trace_files(paths: list[Path]) -> dict[str, Any]:
    phases: dict[str, list[int]] = defaultdict(list)
    stw_vals: list[int] = []
    grow_vals: list[int] = []
    min_start_us: int | None = None
    max_end_us: int | None = None

    cycle_slices: dict[int, int] = defaultdict(int)
    cycle_type: dict[int, str] = {}

    for path in paths:
        with path.open("r", encoding="utf-8", errors="replace") as fh:
            for raw_line in fh:
                line = raw_line.strip()
                if not line or not line.startswith("{"):
                    continue
                try:
                    ev = json.loads(line)
                except json.JSONDecodeError:
                    continue
                event_kind = ev.get("event")
                dur_us = int(ev.get("dur_us", 0))
                start_us = int(ev.get("start_us", 0))
                end_us = int(ev.get("end_us", 0))

                if event_kind == "grow":
                    grow_vals.append(dur_us)
                    continue
                if event_kind != "gc_stw":
                    continue

                if start_us > 0 and (min_start_us is None or start_us < min_start_us):
                    min_start_us = start_us
                if end_us > 0 and (max_end_us is None or end_us > max_end_us):
                    max_end_us = end_us

                phase = str(ev.get("phase", ""))
                phases[phase].append(dur_us)
                if phase in ("total", "safepoint_timeout"):
                    stw_vals.append(dur_us)

                cid = ev.get("cycle_id")
                if cid is not None and int(cid) > 0:
                    cid_i = int(cid)
                    if phase == "total":
                        cycle_slices[cid_i] += 1
                    ctype = ev.get("cycle_type")
                    if isinstance(ctype, str):
                        cycle_type[cid_i] = ctype

    window_us = (
        (max_end_us - min_start_us)
        if (min_start_us is not None and max_end_us is not None and max_end_us > min_start_us)
        else 0
    )
    stw = summarize_phase(stw_vals)
    total_only = summarize_phase(phases.get("total", []))
    stw_ratio_pct = (stw["total_us"] * 100.0 / window_us) if window_us > 0 else 0.0
    stw_per_sec = (stw["count"] * 1_000_000.0 / window_us) if window_us > 0 else 0.0

    full_cycles = sum(1 for cid in cycle_slices if cycle_type.get(cid, "full") != "minor")
    minor_cycles = sum(1 for cid in cycle_slices if cycle_type.get(cid) == "minor")
    total_cycles = full_cycles + minor_cycles
    slices_list = list(cycle_slices.values())
    avg_slices = (sum(slices_list) / len(slices_list)) if slices_list else 0.0
    max_slices = max(slices_list) if slices_list else 0

    phase_names = (
        "safepoint",
        "safepoint_timeout",
        "roots",
        "mark",
        "sweep",
        "compact",
        "malloc_trim",
    )
    after_stw_names = ("closures_after_stw", "envframes_after_stw")

    phase_summary = {name: summarize_phase(phases.get(name, [])) for name in phase_names}
    after_stw_summary = {name: summarize_phase(phases.get(name, [])) for name in after_stw_names}
    after_stw_total_us = sum(v["total_us"] for v in after_stw_summary.values())

    return {
        "window_us": window_us,
        "stw": stw,
        "total_only": total_only,
        "stw_ratio_pct": stw_ratio_pct,
        "stw_per_sec": stw_per_sec,
        "phases": phase_summary,
        "after_stw": after_stw_summary,
        "after_stw_total_us": after_stw_total_us,
        "after_stw_ratio_pct": (after_stw_total_us * 100.0 / window_us) if window_us > 0 else 0.0,
        "cycles": {
            "total": total_cycles,
            "full": full_cycles,
            "minor": minor_cycles,
            "avg_slices": avg_slices,
            "max_slices": max_slices,
        },
        "grow_over_1ms": summarize_phase(grow_vals),
    }


def format_table(res: dict[str, Any]) -> str:
    lines: list[str] = []
    win_s = res["window_us"] / 1_000_000.0
    stw = res["stw"]
    lines.append(
        f"Window: {win_s:.3f} s | STW count: {stw['count']} ({res['stw_per_sec']:.2f}/s) | "
        f"STW total: {stw['total_us'] / 1000.0:.2f} ms ({res['stw_ratio_pct']:.2f}%)"
    )
    lines.append(
        f"Single STW: P50={stw['p50_us'] / 1000.0:.3f} ms, P95={stw['p95_us'] / 1000.0:.3f} ms, "
        f"P99={stw['p99_us'] / 1000.0:.3f} ms, max={stw['max_us'] / 1000.0:.3f} ms"
    )
    cyc = res["cycles"]
    lines.append(
        f"Cycles: total={cyc['total']} (full={cyc['full']}, minor={cyc['minor']}) | "
        f"slices/cycle avg={cyc['avg_slices']:.2f}, max={cyc['max_slices']}"
    )
    lines.append("")
    lines.append("| Phase (STW) | Count | Total (ms) | % STW | P50 (us) | P95 (us) | Max (us) |")
    lines.append("|---|---:|---:|---:|---:|---:|---:|")
    stw_tot = stw["total_us"]
    for name, st in res["phases"].items():
        if st["count"] == 0:
            continue
        pct = (st["total_us"] * 100.0 / stw_tot) if stw_tot > 0 else 0.0
        lines.append(
            f"| {name} | {st['count']} | {st['total_us'] / 1000.0:.2f} | {pct:.1f}% | "
            f"{st['p50_us']} | {st['p95_us']} | {st['max_us']} |"
        )
    lines.append("")
    lines.append(
        f"GC-related non-STW (after STW): total={res['after_stw_total_us'] / 1000.0:.2f} ms "
        f"({res['after_stw_ratio_pct']:.2f}% of window)"
    )
    lines.append("| Phase (non-STW) | Count | Total (ms) | P50 (us) | P95 (us) | Max (us) |")
    lines.append("|---|---:|---:|---:|---:|---:|")
    for name, st in res["after_stw"].items():
        if st["count"] == 0:
            continue
        lines.append(
            f"| {name} | {st['count']} | {st['total_us'] / 1000.0:.2f} | "
            f"{st['p50_us']} | {st['p95_us']} | {st['max_us']} |"
        )
    return "\n".join(lines)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Summarize AURA_GC_TRACE JSONL files.")
    parser.add_argument("files", nargs="+", type=Path, help="JSONL trace file(s)")
    parser.add_argument("--json", action="store_true", help="Output JSON instead of markdown table")
    args = parser.parse_args(argv)
    summary = parse_trace_files(args.files)
    if args.json:
        print(json.dumps(summary, indent=2, sort_keys=True))
    else:
        print(format_table(summary))
    return 0


if __name__ == "__main__":
    sys.exit(main())
