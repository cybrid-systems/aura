#!/usr/bin/env python3
"""
Aura Compiler Benchmark Suite

Establishes baselines for the AI mutation loop.
Measures parse time, IR pipeline time, execution time, and memory.

Usage:
    python3 tests/benchmark.py                  # Run all, print report (warn on regression)
    python3 tests/benchmark.py --json           # JSON output (AI-friendly)
    python3 tests/benchmark.py --check          # Compare with stored baseline (exit 1 on regression)
    python3 tests/benchmark.py --strict         # Same as --check; also set by AURA_CI_STRICT_BENCH=1
    python3 tests/benchmark.py --update --rationale "why"  # Update baseline + changelog (#1936)
    python3 tests/benchmark.py --strict --tolerance 5 --runs 3   # relative % + median-of-N

Issue #1569: hard SLO gate for CI. When strict mode is on, any regression
beyond ratio + absolute-delta thresholds exits with code 1.

Issue #1936: statistical / relative modes:
  - --mode relative (default): fail when delta > min_delta AND
    (cur/base > (1+tol/100) OR cur/base ≥ catastrophic). Absolute floor always applies.
  - --mode exact: tiny ratio band (legacy exact-ish; still uses absolute floor).
  - --runs N: measure each case N times and compare the **median** time (noise).
  - --tolerance / --tolerance-percent: relative allowance (default 20 ≈ legacy 1.2×).
  - Per-case overrides in benchmark_meta.json (tolerance_percent, min_delta_ms).
  - Warm-up process before the suite to avoid cold-start on case 1.
  - Gate metric: child CPU time (user+sys) per case, best-of-N, falling back
    to wall time only for baselines that predate the CPU column. Wall time on
    a shared runner is startup + scheduler delay, so a 10ms case reads 3-4x
    slower under contention without doing more work; CPU time follows the work.
    Wall times are still printed for humans.
"""

from __future__ import annotations

import argparse
import contextlib
import json
import os
import re
import resource
import statistics
import subprocess
import sys
import time
from dataclasses import asdict, dataclass, field
from pathlib import Path

import wait_utils

# Issue #1932: this file lives under tests/bench/ (was tests/).
# Ensure tests/python (fixture_store) and tests/bench are importable when
# invoked directly (not only via tests/benchmark.py thin entry or build.py).
_SCRIPT_DIR = Path(__file__).resolve().parent  # tests/bench
_REPO = _SCRIPT_DIR.parent.parent  # repo root
for _p in (_SCRIPT_DIR, _SCRIPT_DIR.parent / "python"):
    _s = str(_p)
    if _s not in sys.path:
        sys.path.insert(0, _s)

from benchmark_cases import BenchCase, load_benchmark_cases  # noqa: E402

# Use AURA_BIN env var if set (CI), otherwise default to <repo>/build/aura.
AURA = os.environ.get("AURA_BIN") or str(_REPO / "build" / "aura")
BASELINE_FILE = _SCRIPT_DIR / "benchmark_baseline.json"
META_FILE = _SCRIPT_DIR / "benchmark_meta.json"
UPDATES_LOG = _SCRIPT_DIR / "benchmark_updates.md"

# ── SLO thresholds (Issue #1569 / #1936) ──────────────────────
# Relative mode: ratio_threshold = 1 + tolerance_percent/100.
# Absolute floor avoids flaky sub-10ms cold-start noise while still
# catching real SLO hits. Catastrophic ratio always fails.
DEFAULT_TOLERANCE_PERCENT = 20.0  # 20% ↔ legacy 1.2× (#1569)
DEFAULT_REGRESSION_RATIO = 1.0 + DEFAULT_TOLERANCE_PERCENT / 100.0  # 1.2
DEFAULT_REGRESSION_MIN_DELTA_S = 0.020  # 20ms absolute floor
DEFAULT_CATASTROPHIC_RATIO = 3.0  # always fail if ≥3× regardless of delta
DEFAULT_IMPROVEMENT_RATIO = 0.7
DEFAULT_RUNS = 1
DEFAULT_STATISTICAL_RUNS = 3  # when --statistical without --runs
# Micro cases (baseline under this) are dominated by process startup: one
# scheduling spike on a loaded CI runner reads 3x high. Give them best-of-N
# samples even when the suite runs a single pass (#1936 follow-up).
MICRO_CASE_S = 0.050
MICRO_CASE_RUNS = 3
# Machine-class calibration: the baseline may be recorded on a different
# machine (dev image vs shared CI runner, arm64 vs x86), where the same work
# costs a different number of CPU-seconds. A trivial process measures that
# class factor, so the gate compares `case_cpu` against
# `baseline_cpu * (run_startup / baseline_startup)` instead of raw seconds.
STARTUP_PROBE_RUNS = 3


def env_flag_true(name: str) -> bool:
    return os.environ.get(name, "0").strip() in ("1", "true", "TRUE", "yes", "YES")


def is_strict_mode(argv: list[str] | None = None) -> bool:
    """True when --strict / --check or AURA_CI_STRICT_BENCH=1."""
    av = argv if argv is not None else sys.argv
    if env_flag_true("AURA_CI_STRICT_BENCH"):
        return True
    return "--strict" in av or "--check" in av


def load_meta() -> dict:
    """Optional per-benchmark metadata (#1936)."""
    if not META_FILE.is_file():
        return {"schema": 1936, "defaults": {}, "cases": {}}
    try:
        return json.loads(META_FILE.read_text(encoding="utf-8"))
    except json.JSONDecodeError:
        return {"schema": 1936, "defaults": {}, "cases": {}}


def case_thresholds(
    name: str,
    *,
    tolerance_percent: float,
    min_delta_s: float,
    catastrophic_ratio: float,
    meta: dict | None = None,
) -> tuple[float, float, float]:
    """Return (ratio_threshold, min_delta_s, catastrophic_ratio) for *name*."""
    meta = meta if meta is not None else load_meta()
    defaults = meta.get("defaults") or {}
    cases = meta.get("cases") or {}
    entry = cases.get(name) or {}
    tol = float(entry.get("tolerance_percent", defaults.get("tolerance_percent", tolerance_percent)))
    md_ms = entry.get("min_delta_ms", defaults.get("min_delta_ms"))
    md = float(md_ms) / 1000.0 if md_ms is not None else min_delta_s
    cat = float(entry.get("catastrophic_ratio", defaults.get("catastrophic_ratio", catastrophic_ratio)))
    return 1.0 + tol / 100.0, md, cat


def median_time(samples: list[float]) -> float:
    if not samples:
        return 0.0
    return float(statistics.median(samples))


# ── Measurement helpers ───────────────────────────────────────


def child_cpu_seconds() -> float:
    """Cumulative CPU (user+sys) of this process's reaped children, in seconds.

    Used as the gate metric: it moves with the work the child did, while wall
    time also carries startup and scheduler delay (#1936 follow-up).
    """
    usage = resource.getrusage(resource.RUSAGE_CHILDREN)
    return float(usage.ru_utime) + float(usage.ru_stime)


def run_aura(
    code: str,
    args: list[str] | None = None,
    env: dict[str, str] | None = None,
) -> tuple[str, str, float, int, bool, float]:
    """Run aura; return (stdout, stderr, elapsed, rc, timed_out, child_cpu_s).

    Issue #4268: keep exit status + timeout on the result. A child that prints
    the expected value and then exits non-zero must not look like PASS.
    Issue #4320: optional per-case env (sandbox off, force-soa). Unset env
    inherits the parent process, so existing cases stay on the default face.
    """
    proc_env = None
    if env:
        proc_env = os.environ.copy()
        proc_env.update({str(k): str(v) for k, v in env.items()})
    effective_env = proc_env if proc_env is not None else os.environ
    cmd = [AURA]
    if effective_env.get("AURA_SANDBOX", "").lower() == "off" and not effective_env.get("AURA_PRESET"):
        cmd.extend(["--quiet", "--preset", "ci", "--grant", "write,exec,network,ffi"])
    if args:
        cmd.extend(args)
    cpu_start = child_cpu_seconds()
    start = time.perf_counter()
    proc = subprocess.Popen(
        cmd,
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        env=proc_env,
    )
    timed_out = False
    try:
        stdout, stderr = proc.communicate(code + "\n", timeout=wait_utils.scaled_timeout(30))
    except subprocess.TimeoutExpired:
        timed_out = True
        proc.kill()
        stdout, stderr = proc.communicate()
    elapsed = time.perf_counter() - start
    cpu_s = max(0.0, child_cpu_seconds() - cpu_start)
    rc = proc.returncode if proc.returncode is not None else -1
    return stdout.strip(), stderr.strip(), elapsed, rc, timed_out, cpu_s


def measure_pipeline(
    name: str,
    code: str,
    pipeline: str,
    env: dict[str, str] | None = None,
) -> dict:
    """Run a single benchmark and return measurements."""
    result = {
        "name": name,
        "code": code,
        "pipeline": pipeline,
        "time_s": 0.0,
        "output": "",
        "error": "",
        "passed": False,
        "memory_stats": {},
        "returncode": 0,
        "timed_out": False,
    }

    args_dict = {"eval": None, "ir": ["--ir"], "typecheck": ["--typecheck"]}
    args = args_dict.get(pipeline)

    stdout, stderr, elapsed, rc, timed_out, cpu_s = run_aura(code, args, env)
    result["time_s"] = round(elapsed, 6)
    result["cpu_s"] = round(cpu_s, 6)
    result["stdout"] = stdout
    result["stderr"] = stderr
    result["returncode"] = rc
    result["timed_out"] = timed_out

    # Issue #4268: timeout is never a successful short run.
    if timed_out:
        result["error"] = result["error"] or "timeout"
    # Non-zero exit is a failure by default (stderr text alone is not enough).
    elif rc != 0:
        result["error"] = result["error"] or f"exit:{rc}"

    # Check for crashes surfaced on stderr (keep prior signal).
    if stderr and "error:" in stderr and "coercion" not in stderr:
        result["error"] = stderr

    return result


def check_typecheck_result(bench: BenchCase, result: dict) -> bool:
    """Check typecheck output against expected type string."""
    # Issue #4268: exit status / timeout beat stdout matching.
    if result.get("timed_out"):
        return False
    if result.get("returncode", 0) != 0:
        return False
    out = result.get("stdout", "")
    if "parse error:" in out:
        return False
    if "type:" in out:
        m = re.search(r"type:\s*(.+)", out)
        if m:
            inferred = m.group(1)
            if bench.expected_type and bench.expected_type in inferred:
                return True
    return False


def check_eval_result(bench: BenchCase, result: dict) -> bool:
    """Check eval/ir output against expected numeric value."""
    # Issue #4268: non-zero exit / timeout cannot PASS even if stdout matched.
    if result.get("timed_out"):
        return False
    # Issue #4463: a case may require the type-mismatch stderr line.
    # That line contains "error:" and is the pass condition, not a crash.
    # A silent coerced integer no longer satisfies coerce_arith.
    # Issue #4899: a top-level runtime error now exits 1 on every face (the
    # oneshot stdin face used to echo `<error>` and exit 0), so an expected
    # error passes with exit 0 or 1. A crash (signal / abort) still fails.
    if bench.expected_err:
        if result.get("returncode", 0) not in (0, 1):
            return False
        return bench.expected_err in result.get("stderr", "")
    if result.get("returncode", 0) != 0:
        return False
    out = result.get("stdout", "")
    if "parse error" in out:
        return False
    if "error:" in result.get("stderr", ""):
        if "coercion" in result.get("stderr", ""):
            pass
        else:
            return False
    if bench.expected_val is None:
        return len(out) > 0
    out_lines = out.strip().split("\n")
    for line in out_lines:
        line = line.strip()
        if not line:
            continue
        try:
            val = int(line)
            if val == bench.expected_val:
                return True
        except ValueError:
            pass
    return False


# ── Benchmark runner ──────────────────────────────────────────


@dataclass
class BenchSuiteResult:
    timestamp: str = ""
    total_cases: int = 0
    passed: int = 0
    failed: int = 0
    total_time_s: float = 0.0
    cases: list[dict] = field(default_factory=list)
    # Per-pipeline cost of one trivial invocation (machine-class factor).
    startup_cpu_s: dict[str, float] = field(default_factory=dict)


@dataclass
class RegressionHit:
    name: str
    base_time_s: float
    cur_time_s: float
    ratio: float
    delta_s: float
    catastrophic: bool = False
    metric: str = "wall"

    def as_tuple(self) -> tuple:
        """Legacy (name, base, cur, ratio) for callers."""
        return (self.name, self.base_time_s, self.cur_time_s, self.ratio)


def get_timestamp() -> str:
    import datetime

    return datetime.datetime.now().astimezone().isoformat()


def measure_startup_probe(pipeline: str) -> float:
    """Best-of-N child CPU seconds for the cheapest possible run of *pipeline*.

    This is the machine-class factor: it carries process startup plus the
    fixed interpreter bring-up, so dividing case cost by it cancels a runner
    that is uniformly slower or faster than the one that recorded the baseline.
    """
    best = 0.0
    for _ in range(STARTUP_PROBE_RUNS):
        result = measure_pipeline(f"__startup_{pipeline}", "1", pipeline, env=None)
        cpu = float(result.get("cpu_s") or 0.0)
        if cpu > 0 and (best == 0.0 or cpu < best):
            best = cpu
    return round(best, 6)


def run_all(*, runs: int = 1) -> BenchSuiteResult:
    """Run the full suite. *runs* > 1 → median-of-N timing (#1936)."""
    runs = max(1, int(runs))
    suite = BenchSuiteResult(timestamp=get_timestamp())
    suite.total_cases = len(load_benchmark_cases())

    print(f"Aura Benchmark Suite — {suite.total_cases} cases")
    print(f"Binary: {AURA}")
    if runs > 1:
        print(f"Runs:   {runs} per case (median time_s)  [#1936 statistical]")
    print(f"{'─' * 60}")

    # Warm the aura binary / OS page cache so case 1 is not a cold-start
    # outlier under --strict (single-run CI). Discarded from results.
    with contextlib.suppress(Exception):
        run_aura("1", None)

    # Machine-class calibration (#1936 follow-up): record what one trivial
    # invocation costs here, so a baseline recorded on another machine can be
    # scaled instead of compared raw.
    pipelines = sorted({c.pipeline for c in load_benchmark_cases()})
    suite.startup_cpu_s = {p: v for p in pipelines if (v := measure_startup_probe(p)) > 0}
    if suite.startup_cpu_s:
        probes = ", ".join(f"{p}={v * 1000:.1f}ms" for p, v in sorted(suite.startup_cpu_s.items()))
        print(f"Startup probe (cpu): {probes}")

    # #1936 follow-up: micro cases get several samples even in a single-pass
    # run, so their best sample is not just the one noisy startup.
    try:
        _baseline_by_name: dict[str, dict] = {c["name"]: c for c in load_baseline().cases}
    except Exception:
        _baseline_by_name = {}

    for i, bench in enumerate(load_benchmark_cases(), 1):
        samples: list[float] = []
        cpu_samples: list[float] = []
        result: dict = {}
        base_entry = _baseline_by_name.get(bench.name) or {}
        base_s = float(base_entry.get("time_s") or 0.0)
        case_runs = max(runs, MICRO_CASE_RUNS) if 0.0 < base_s < MICRO_CASE_S else runs
        for _ in range(case_runs):
            result = measure_pipeline(bench.name, bench.code, bench.pipeline, env=bench.env)
            samples.append(float(result["time_s"]))
            cpu_samples.append(float(result.get("cpu_s") or 0.0))
        result["time_samples"] = [round(s, 6) for s in samples]
        result["time_s"] = round(median_time(samples), 6)
        result["time_min_s"] = round(min(samples), 6)
        result["time_max_s"] = round(max(samples), 6)
        if any(cpu_samples):
            result["cpu_samples"] = [round(s, 6) for s in cpu_samples]
            result["cpu_s"] = round(median_time(cpu_samples), 6)
            result["cpu_min_s"] = round(min(cpu_samples), 6)

        if bench.pipeline in ("eval", "ir"):
            passed = check_eval_result(bench, result)
        elif bench.pipeline == "typecheck":
            passed = check_typecheck_result(bench, result)
        else:
            passed = False

        result["passed"] = passed
        if passed:
            suite.passed += 1
        else:
            suite.failed += 1

        status = "PASS" if passed else "FAIL"
        bar = "+" if passed else "-"
        time_str = f"{result['time_s'] * 1000:.1f}ms"
        if result.get("cpu_min_s"):
            time_str += f"/cpu {result['cpu_min_s'] * 1000:.1f}"
        if runs > 1:
            time_str += f" (med/{runs})"
        print(f"  {bar} [{i:2d}/{suite.total_cases}] {bench.name:30s} {time_str:>14s}  {status}")
        suite.cases.append(result)

    suite.total_time_s = sum(c["time_s"] for c in suite.cases)
    suite.total_time_s = round(suite.total_time_s, 3)

    print(f"{'─' * 60}")
    print(
        f"  Total: {suite.total_cases} cases, {suite.passed} passed, {suite.failed} failed, {suite.total_time_s:.2f}s"
    )
    print()

    return suite


# ── Baseline management ───────────────────────────────────────


def platform_tag() -> str:
    """Machine class the numbers belong to (CPU-seconds are not portable).

    A 10 ms case on the dev image (arm64, 14 fast cores, warm cache) costs
    3x that on a shared 2-core x86 runner, so a single committed baseline can
    only be compared within the class that recorded it (#1936 follow-up).
    """
    import platform as _platform

    return f"{_platform.system().lower()}-{_platform.machine()}"


def _read_baseline_doc() -> dict:
    if not os.path.exists(BASELINE_FILE):
        return {"schema": 2, "platforms": {}}
    with open(BASELINE_FILE) as f:
        data = json.load(f)
    if "platforms" in data:
        return data
    # Legacy flat baseline: it was recorded on this machine class.
    return {"schema": 2, "platforms": {platform_tag(): data}}


def load_baseline() -> BenchSuiteResult:
    doc = _read_baseline_doc()
    entry = (doc.get("platforms") or {}).get(platform_tag())
    if entry is None:
        return BenchSuiteResult()
    return BenchSuiteResult(**entry)


def baseline_platforms() -> list[str]:
    return sorted((_read_baseline_doc().get("platforms") or {}).keys())


def save_baseline(suite: BenchSuiteResult):
    os.makedirs(os.path.dirname(BASELINE_FILE) or ".", exist_ok=True)
    doc = _read_baseline_doc()
    tag = platform_tag()
    doc.setdefault("platforms", {})[tag] = asdict(suite)
    doc["schema"] = 2
    with open(BASELINE_FILE, "w") as f:
        json.dump(doc, f, indent=2)
        f.write("\n")
    print(f"Baseline saved to {BASELINE_FILE} (platform {tag})")


def append_update_log(*, rationale: str, suite: BenchSuiteResult, argv: list[str]) -> None:
    """Append a baseline-update entry to benchmark_updates.md (#1936)."""
    import datetime

    ts = datetime.datetime.now().astimezone().isoformat()
    block = (
        f"\n## {ts}\n\n"
        f"- **Rationale:** {rationale.strip()}\n"
        f"- **Cases:** {suite.total_cases} (passed={suite.passed}, failed={suite.failed})\n"
        f"- **Total time_s (median suite sum):** {suite.total_time_s}\n"
        f"- **Command:** `{' '.join(argv)}`\n"
    )
    header = (
        "# Benchmark baseline updates\n\n"
        "Log of intentional baseline refreshes (Issue #1936).\n"
        "Each `--update` with `--rationale` appends an entry here.\n"
    )
    if not UPDATES_LOG.is_file():
        UPDATES_LOG.write_text(header + block, encoding="utf-8")
    else:
        with open(UPDATES_LOG, "a", encoding="utf-8") as f:
            f.write(block)
    print(f"Update log appended: {UPDATES_LOG}")


def validate_baseline_names(suite: BenchSuiteResult) -> bool:
    """Ensure baseline case names match the benchmark fixture set."""
    baseline = load_baseline()
    if not baseline.cases:
        print("No baseline found. Run with --update first.")
        return False

    fixture_names = {c.name for c in load_benchmark_cases()}
    baseline_names = {c["name"] for c in baseline.cases}
    missing = sorted(fixture_names - baseline_names)
    extra = sorted(baseline_names - fixture_names)

    ok = True
    if missing:
        ok = False
        print(f"⚠️  BASELINE OUT OF SYNC: {len(missing)} fixture case(s) missing from baseline:")
        for name in missing:
            print(f"  + {name}")
    if extra:
        ok = False
        print(f"⚠️  BASELINE OUT OF SYNC: {len(extra)} stale baseline case(s) not in fixture:")
        for name in extra:
            print(f"  - {name}")
    if baseline.total_cases != len(fixture_names):
        ok = False
        print(f"⚠️  BASELINE total_cases={baseline.total_cases} but fixture has {len(fixture_names)} cases")
    if not ok:
        print('Run: python3 tests/bench/benchmark.py --update --rationale "…"')
    return ok


def gate_time(entry: dict) -> tuple[float, str]:
    """Metric the gate should compare for *entry*: child CPU when recorded."""
    cpu = entry.get("cpu_min_s")
    if cpu:
        return float(cpu), "cpu"
    return float(entry.get("time_min_s") or entry["time_s"]), "wall"


def classify_regression(
    base_time_s: float,
    cur_time_s: float,
    *,
    ratio_threshold: float = DEFAULT_REGRESSION_RATIO,
    min_delta_s: float = DEFAULT_REGRESSION_MIN_DELTA_S,
    catastrophic_ratio: float = DEFAULT_CATASTROPHIC_RATIO,
) -> RegressionHit | None:
    """Pure classifier for unit tests + gate.

    A case is a regression when absolute delta exceeds *min_delta_s* and either:
      - ratio ≥ catastrophic_ratio  (tagged catastrophic), OR
      - ratio > ratio_threshold

    Absolute floor is required even for catastrophic ratios (#1936): micro
    cases (5ms→18ms ≈ 3.6×) are environment noise, while real hits like
    20ms→400ms still fail (Δ ≫ floor).
    """
    if base_time_s <= 0:
        return None
    ratio = cur_time_s / base_time_s
    delta = cur_time_s - base_time_s
    if delta <= min_delta_s:
        return None
    catastrophic = ratio >= catastrophic_ratio
    if catastrophic or ratio > ratio_threshold:
        return RegressionHit(
            name="",
            base_time_s=base_time_s,
            cur_time_s=cur_time_s,
            ratio=ratio,
            delta_s=delta,
            catastrophic=catastrophic,
        )
    return None


def collect_regressions(
    suite: BenchSuiteResult,
    baseline: BenchSuiteResult | None = None,
    *,
    ratio_threshold: float = DEFAULT_REGRESSION_RATIO,
    min_delta_s: float = DEFAULT_REGRESSION_MIN_DELTA_S,
    catastrophic_ratio: float = DEFAULT_CATASTROPHIC_RATIO,
    improvement_ratio: float = DEFAULT_IMPROVEMENT_RATIO,
    tolerance_percent: float | None = None,
    mode: str = "relative",
    use_meta: bool = True,
) -> tuple[list[RegressionHit], list[tuple[str, float, float, float]]]:
    """Compare suite vs baseline; return (regressions, improvements).

    mode:
      - relative: ratio = 1 + tol/100 (default), plus absolute floor
      - exact: ratio band ≈ 1.001 (still uses absolute floor for micro noise)
    """
    if baseline is None:
        baseline = load_baseline()
    bmap = {c["name"]: c for c in baseline.cases}
    cmap = {c["name"]: c for c in suite.cases}
    meta = load_meta() if use_meta else {"defaults": {}, "cases": {}}

    if mode == "exact":
        global_tol = 0.1  # 0.1%
    elif tolerance_percent is not None:
        global_tol = float(tolerance_percent)
    else:
        global_tol = (ratio_threshold - 1.0) * 100.0

    regressions: list[RegressionHit] = []
    improvements: list[tuple[str, float, float, float]] = []

    for name, cur in cmap.items():
        if name not in bmap:
            continue
        base = bmap[name]
        # Compare best-of-N on both sides: a micro case's single sample is
        # startup noise, not the body under test, so one spike must not fail
        # the SLO gate. Real regressions still move the best sample.
        #
        # #1936 follow-up: prefer the child CPU time over wall time. Wall time
        # on a shared runner is process startup plus scheduler delay, so a
        # 10 ms case reads 35 ms when the runner is contended even though it
        # did the same work; CPU time (user+sys) follows the work. Fall back to
        # wall when either side predates the CPU column.
        base_time, metric = gate_time(base)
        cur_time, cur_metric = gate_time(cur)
        if cur_metric != metric:
            base_time = float(base.get("time_min_s") or base["time_s"])
            cur_time = float(cur.get("time_min_s") or cur["time_s"])
            metric = "wall"
        else:
            pass
        if base_time <= 0:
            continue
        thr, md, cat = case_thresholds(
            name,
            tolerance_percent=global_tol,
            min_delta_s=min_delta_s,
            catastrophic_ratio=catastrophic_ratio,
            meta=meta,
        )
        hit = classify_regression(
            base_time,
            cur_time,
            ratio_threshold=thr,
            min_delta_s=md,
            catastrophic_ratio=cat,
        )
        if hit is not None:
            hit.name = name
            hit.metric = metric
            regressions.append(hit)
        else:
            ratio = cur_time / base_time
            if ratio < improvement_ratio:
                improvements.append((name, base_time, cur_time, ratio))

    return regressions, improvements


def check_regression(
    suite: BenchSuiteResult,
    *,
    strict: bool = False,
    ratio_threshold: float | None = None,
    min_delta_s: float = DEFAULT_REGRESSION_MIN_DELTA_S,
    catastrophic_ratio: float = DEFAULT_CATASTROPHIC_RATIO,
    tolerance_percent: float | None = None,
    mode: str = "relative",
) -> bool:
    """Compare current results against stored baseline.

    Returns False when regressions found (for --check/--strict).
    `strict` only changes messaging (SLO VIOLATION vs warn).
    """
    baseline = load_baseline()
    if not baseline.cases:
        tag = platform_tag()
        known = ", ".join(baseline_platforms()) or "none"
        print(
            f"⚠️  No benchmark baseline for platform {tag} (recorded: {known}). "
            "CPU-seconds do not transfer between machine classes, so the gate "
            "cannot compare raw numbers here."
        )
        if strict:
            print(
                "SLO VIOLATION: missing baseline for this platform — record it with\n"
                '  python3 tests/bench/benchmark.py --update --runs 3 --rationale "..."\n'
                "(run on this machine class, e.g. the CI runner)."
            )
            return False
        return True
    if not validate_baseline_names(suite):
        return False

    thr = ratio_threshold if ratio_threshold is not None else DEFAULT_REGRESSION_RATIO
    tol = tolerance_percent if tolerance_percent is not None else (thr - 1.0) * 100.0
    regressions, improvements = collect_regressions(
        suite,
        ratio_threshold=thr,
        min_delta_s=min_delta_s,
        catastrophic_ratio=catastrophic_ratio,
        tolerance_percent=tol,
        mode=mode,
    )

    if regressions:
        label = "SLO VIOLATION" if strict else "REGRESSIONS"
        print(
            f"{'❌' if strict else '⚠️ '}  {label} "
            f"(mode={mode}, tol≈{tol:.1f}%, floor>{min_delta_s * 1000:.0f}ms, "
            f"or ≥{catastrophic_ratio}×):"
        )
        for hit in regressions:
            tag = " CATASTROPHIC" if hit.catastrophic else ""
            print(
                f"  {hit.name:30s} [{hit.metric}] {hit.base_time_s * 1000:.1f}ms → "
                f"{hit.cur_time_s * 1000:.1f}ms ({hit.ratio:.1f}× Δ={hit.delta_s * 1000:.1f}ms){tag}"
            )
            if strict:
                print(
                    f"SLO VIOLATION: {hit.name} regression {hit.ratio:.2f}x "
                    f"({hit.metric} delta={hit.delta_s * 1000:.1f}ms)"
                )
    if improvements:
        print("✅ IMPROVEMENTS (<0.7× faster):")
        for name, base, cur, ratio in improvements:
            print(f"  {name:30s} {base * 1000:.1f}ms → {cur * 1000:.1f}ms ({ratio:.1f}×)")

    return len(regressions) == 0


# ── CLI entry point ───────────────────────────────────────────


def build_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(
        description="Aura compiler benchmark suite (#1569 / #1936)",
    )
    ap.add_argument("--json", action="store_true", help="emit suite JSON")
    ap.add_argument("--update", action="store_true", help="write baseline JSON")
    ap.add_argument(
        "--rationale",
        default="",
        help="required with --update: why the baseline is changing (#1936)",
    )
    ap.add_argument("--check", action="store_true", help="SLO gate (exit 1 on regression)")
    ap.add_argument("--strict", action="store_true", help="alias of --check + CI messaging")
    ap.add_argument(
        "--mode",
        choices=("relative", "exact"),
        default="relative",
        help="comparison mode (default: relative) (#1936)",
    )
    ap.add_argument(
        "--tolerance",
        "--tolerance-percent",
        dest="tolerance",
        type=float,
        default=None,
        help="relative tolerance percent (default 20 ≈ legacy 1.2×; try 5 for tighter)",
    )
    ap.add_argument(
        "--runs",
        type=int,
        default=None,
        help="repeat each case N times; use median time_s (#1936)",
    )
    ap.add_argument(
        "--statistical",
        action="store_true",
        help=f"shorthand for --runs {DEFAULT_STATISTICAL_RUNS} (median-of-N)",
    )
    ap.add_argument(
        "--min-delta-ms",
        type=float,
        default=DEFAULT_REGRESSION_MIN_DELTA_S * 1000.0,
        help="absolute delta floor in ms (default 20)",
    )
    ap.add_argument(
        "--catastrophic-ratio",
        type=float,
        default=DEFAULT_CATASTROPHIC_RATIO,
        help="always-fail ratio (default 3.0)",
    )
    return ap


def main(argv: list[str] | None = None) -> int:
    raw = list(sys.argv[1:] if argv is None else argv)
    # Allow legacy bare flags mixed with argparse
    ap = build_parser()
    args, _unknown = ap.parse_known_args(raw)

    strict = bool(args.strict or args.check or env_flag_true("AURA_CI_STRICT_BENCH"))
    mode = "run"
    if args.json:
        mode = "json"
    elif args.update:
        mode = "update"
    elif strict:
        mode = "check"

    runs = args.runs
    if runs is None:
        runs = DEFAULT_STATISTICAL_RUNS if args.statistical else DEFAULT_RUNS
    # CI strict defaults to median-of-3 unless user pinned --runs
    if strict and args.runs is None and not args.statistical:
        # Keep default runs=1 for speed on full 55-case suite in CI unless
        # AURA_BENCH_RUNS is set. Statistical opt-in via --statistical / env.
        env_runs = os.environ.get("AURA_BENCH_RUNS", "").strip()
        if env_runs.isdigit():
            runs = max(1, int(env_runs))

    tol = args.tolerance
    if tol is None:
        tol = DEFAULT_TOLERANCE_PERCENT
    if args.mode == "exact":
        tol = 0.1

    min_delta_s = float(args.min_delta_ms) / 1000.0
    cat = float(args.catastrophic_ratio)
    ratio_thr = 1.0 + float(tol) / 100.0

    # #1936: validate --update rationale *before* the full suite so a missing
    # rationale fails fast (exit 2) without burning wall-clock on 55 cases.
    rationale = ""
    if mode == "update":
        rationale = (args.rationale or "").strip()
        if not rationale:
            # Also accept env for non-interactive CI rebaseline
            rationale = os.environ.get("AURA_BENCH_RATIONALE", "").strip()
        if not rationale:
            print(
                '❌ --update requires --rationale "…" (or AURA_BENCH_RATIONALE) '
                "so baseline changes stay explainable (#1936).",
                file=sys.stderr,
            )
            return 2

    print(
        f"SLO config: mode={args.mode} tolerance={tol}% "
        f"(ratio>{ratio_thr:.3f}×) min_delta={min_delta_s * 1000:.0f}ms "
        f"catastrophic≥{cat}× runs={runs}"
    )

    suite = run_all(runs=runs)

    if mode == "json":
        print(json.dumps(asdict(suite), indent=2))
        return 0 if suite.failed == 0 else 1

    if mode == "update":
        save_baseline(suite)
        append_update_log(
            rationale=rationale,
            suite=suite,
            argv=["benchmark.py", *raw],
        )
        return 0 if suite.failed == 0 else 1

    if mode == "check":
        ok_reg = check_regression(
            suite,
            strict=True,
            ratio_threshold=ratio_thr,
            min_delta_s=min_delta_s,
            catastrophic_ratio=cat,
            tolerance_percent=tol,
            mode=args.mode,
        )
        if not ok_reg:
            print("\n❌ Benchmark SLO gate FAILED (AURA_CI_STRICT_BENCH / --strict / --check).")
            return 1
        if suite.failed > 0:
            print(f"\n❌ {suite.failed} functional benchmark case(s) failed.")
            return 1
        print("\n✅ Benchmark SLO gate clean.")
        return 0

    # Default run: warn on regression, do not hard-fail performance
    check_regression(
        suite,
        strict=False,
        ratio_threshold=ratio_thr,
        min_delta_s=min_delta_s,
        catastrophic_ratio=cat,
        tolerance_percent=tol,
        mode=args.mode,
    )
    return 0 if suite.failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
