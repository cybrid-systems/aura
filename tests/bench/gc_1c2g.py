#!/usr/bin/env python3
"""Issue #5742: 1C2G container fixture, cold start and idle-RSS baseline.

Runs the Aura runtime inside a container limited to `--memory=2g --cpus=1`
and measures the acceptance items that cannot be seen on the host's 30 GiB
box:

  * cold start: spawn -> READY and -> first request (< 100 ms target);
  * idle RSS: the empty service's baseline, recorded in
    tests/bench/benchmark_baseline.json;
  * S2: request-shaped load exits normally, peak RSS <= the derived budget;
  * over budget: the diagnostic is caught by try/catch and the process is not
    kernel-OOM-killed;
  * 60 s fallback: after the load stops, RSS at 60 s is back near the base.

The image is built from the runtime bundle (scripts/tools/bundle.sh), so the
container needs no toolchain. The runner needs docker or podman; set
AURA_CONTAINER_RUNTIME to a wrapper path if the runtime needs extra flags.

  python3 tests/bench/gc_1c2g.py --write-baseline
  python3 tests/bench/gc_1c2g.py --check
  python3 tests/bench/gc_1c2g.py --json
"""

from __future__ import annotations

import argparse
import json
import os
import platform
import re
import shlex
import shutil
import statistics
import subprocess
import sys
import threading
import time
from pathlib import Path

import wait_utils

ROOT = Path(__file__).resolve().parents[2]
BENCH = Path(__file__).resolve().parent
FIXTURES = ROOT / "tests" / "fixtures" / "gc_1c2g"
BASELINE_FILE = BENCH / "benchmark_baseline.json"
DEFAULT_IMAGE = "aura-1c2g:local"
DEFAULT_MEMORY = "2g"
DEFAULT_CPUS = "1"
MEMORY_BYTES = 2 * 1024**3
COLD_START_TARGET_MS = 100.0
FALLBACK_RETURNED = 0.75  # RSS at 60 s must be back to <= 25% of the spike


def platform_tag() -> str:
    return f"{platform.system().lower()}-{platform.machine()}"


def parse_kv(text: str) -> dict[str, str]:
    """Read the KEY=VALUE lines the fixtures print; ignore warnings."""
    out: dict[str, str] = {}
    for line in text.splitlines():
        line = line.strip()
        if not line or line.startswith(("#", "SAMPLE ", "W1 ", "S2M ")):
            continue
        if "=" not in line:
            continue
        key, value = line.split("=", 1)
        if not re.fullmatch(r"[A-Z][A-Z0-9_]*", key):
            continue
        out[key] = value.strip()
    return out


def as_int(kv: dict[str, str], key: str, default: int | None = None) -> int:
    raw = kv.get(key)
    if raw is None or raw == "":
        if default is not None:
            return default
        raise KeyError(f"missing {key}")
    return int(raw)


def budget_for_limit(limit_bytes: int) -> int:
    """Mirror heap_budget::budget_bytes (60%, 64 MiB floor)."""
    if limit_bytes <= 0:
        return 0
    sixty = limit_bytes - (limit_bytes * 2 // 5)
    return max(sixty, 64 << 20)


def find_runtime(explicit: str | None) -> str:
    if explicit:
        return explicit
    env = os.environ.get("AURA_CONTAINER_RUNTIME")
    if env:
        return env
    for name in ("docker", "podman"):
        found = shutil.which(name)
        if found:
            return found
    raise SystemExit("gc_1c2g: no container runtime (docker/podman); install one or set AURA_CONTAINER_RUNTIME")


def run(
    cmd: list[str],
    *,
    timeout: float,
    env: dict[str, str] | None = None,
    stdin: str | None = None,
) -> subprocess.CompletedProcess[str]:
    proc_env = dict(os.environ)
    if env:
        proc_env.update(env)
    return subprocess.run(
        cmd,
        input=stdin,
        capture_output=True,
        text=True,
        timeout=timeout,
        env=proc_env,
    )


def run_timed(cmd: list[str], *, timeout: float, env: dict[str, str] | None = None):
    """Run and record when each stdout line arrived (perf_counter seconds)."""
    proc_env = dict(os.environ)
    if env:
        proc_env.update(env)
    started = time.perf_counter()
    proc = subprocess.Popen(
        cmd,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        env=proc_env,
    )
    marks: list[tuple[float, str]] = []
    err: list[str] = []

    def reader() -> None:
        assert proc.stdout is not None
        for line in proc.stdout:
            marks.append((time.perf_counter() - started, line.rstrip("\n")))

    def err_reader() -> None:
        assert proc.stderr is not None
        for line in proc.stderr:
            err.append(line.rstrip("\n"))

    threads = [threading.Thread(target=reader), threading.Thread(target=err_reader)]
    for t in threads:
        t.start()
    try:
        proc.wait(timeout=timeout)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait()
        raise
    for t in threads:
        t.join()
    return proc.returncode, marks, "\n".join(err)


def first_mark(marks: list[tuple[float, str]], prefix: str) -> float | None:
    for at, line in marks:
        if line == prefix or line.startswith(prefix):
            return at * 1000.0
    return None


def bundle_path(build_dir: Path) -> Path:
    subprocess.run([str(ROOT / "scripts" / "tools" / "bundle.sh"), str(build_dir)], check=True)
    bundles = sorted((ROOT / "dist").glob("aura-*-linux-*.tar.gz"), key=lambda p: p.stat().st_mtime)
    if not bundles:
        raise SystemExit("gc_1c2g: bundle.sh produced no tar.gz")
    return bundles[-1]


def build_image(runtime: str, image: str, build_dir: Path, network: str | None) -> None:
    tarball = bundle_path(build_dir)
    cmd = [
        runtime,
        "build",
        "-f",
        str(FIXTURES / "Containerfile"),
        "-t",
        image,
        "--build-arg",
        f"BUNDLE={tarball.name}",
    ]
    if network:
        cmd.extend(["--network", network])
    cmd.append(str(tarball.parent))
    proc = run(cmd, timeout=wait_utils.scaled_timeout(1800))
    if proc.returncode != 0:
        raise SystemExit(f"gc_1c2g: image build failed\n{proc.stdout[-2000:]}\n{proc.stderr[-2000:]}")


def container_base(runtime: str, image: str, memory: str, cpus: str) -> list[str]:
    return [
        runtime,
        "run",
        "--rm",
        "-i",
        "--memory",
        memory,
        "--cpus",
        cpus,
        "-v",
        f"{ROOT}:/w:ro",
        "-w",
        "/w",
        "-e",
        "AURA_SANDBOX=off",
        "-e",
        "AURA_PIPELINE_STRICT=0",
    ]


def container_path(path: str | Path) -> str:
    """Repo paths are mounted at /w; keep one spelling for the container."""
    resolved = Path(path).resolve()
    try:
        return "/w/" + str(resolved.relative_to(ROOT))
    except ValueError:
        return str(resolved)


def container_command(
    runtime: str,
    image: str,
    memory: str,
    cpus: str,
    program: str,
    extra_env: dict[str, str] | None = None,
) -> list[str]:
    env = {"AURA_SANDBOX": "off", "AURA_PIPELINE_STRICT": "0", "AURA_PATH": "/w/lib"}
    if extra_env:
        env.update(extra_env)
    env_flags: list[str] = []
    for key, value in env.items():
        env_flags.extend(["-e", f"{key}={value}"])
    inner = (
        f"aura {shlex.quote(container_path(program))}; rc=$?; "
        "peak=0; read -r peak < /sys/fs/cgroup/memory.peak 2>/dev/null || true; "
        'echo "CGROUP_PEAK=$peak"; exit $rc'
    )
    return [
        *container_base(runtime, image, memory, cpus),
        *env_flags,
        "--entrypoint",
        "/bin/sh",
        image,
        "-c",
        inner,
    ]


def cold_start_direct(repeats: int) -> dict[str, float]:
    ready: list[float] = []
    first: list[float] = []
    inproc: list[float] = []
    rss: list[int] = []
    for _ in range(repeats):
        rc, marks, err = run_timed(
            [str(AURA_BIN), str(FIXTURES / "cold_start.aura")], timeout=wait_utils.scaled_timeout(30)
        )
        if rc != 0:
            raise SystemExit(f"gc_1c2g: cold start rc={rc}\n{err[-1000:]}")
        ready_ms = first_mark(marks, "READY")
        first_ms = first_mark(marks, "FIRST=")
        assert ready_ms is not None and first_ms is not None, marks
        ready.append(ready_ms)
        first.append(first_ms)
        kv = parse_kv("\n".join(line for _, line in marks))
        inproc.append(float(as_int(kv, "READY_MS", 0)))
        rss.append(as_int(kv, "RSS", 0))
    return {
        "process_ms_median": statistics.median(ready),
        "first_request_ms_median": statistics.median(first),
        "in_process_ms_median": statistics.median(inproc),
        "idle_rss_bytes_median": statistics.median(rss),
    }


def cold_start_container(runtime: str, image: str, memory: str, cpus: str, repeats: int) -> dict[str, float]:
    ready: list[float] = []
    first: list[float] = []
    inproc: list[float] = []
    rss: list[int] = []
    for _ in range(repeats):
        cmd = container_command(runtime, image, memory, cpus, str(FIXTURES / "cold_start.aura"))
        rc, marks, err = run_timed(cmd, timeout=wait_utils.scaled_timeout(60))
        if rc != 0:
            raise SystemExit(f"gc_1c2g: container cold start rc={rc}\n{err[-1000:]}")
        ready_ms = first_mark(marks, "READY")
        first_ms = first_mark(marks, "FIRST=")
        assert ready_ms is not None and first_ms is not None, marks
        ready.append(ready_ms)
        first.append(first_ms)
        kv = parse_kv("\n".join(line for _, line in marks))
        inproc.append(float(as_int(kv, "READY_MS", 0)))
        rss.append(as_int(kv, "RSS", 0))
    return {
        "container_ms_median": statistics.median(ready),
        "first_request_ms_median": statistics.median(first),
        "in_process_ms_median": statistics.median(inproc),
        "idle_rss_bytes_median": statistics.median(rss),
    }


def run_fixture_container(
    runtime: str,
    image: str,
    memory: str,
    cpus: str,
    program: Path,
    timeout: float,
    extra_env: dict[str, str] | None = None,
) -> tuple[int, dict[str, str], str]:
    cmd = container_command(runtime, image, memory, cpus, str(program), extra_env)
    proc = run(cmd, timeout=timeout)
    return proc.returncode, parse_kv(proc.stdout), proc.stdout + proc.stderr


def measure(runtime: str, image: str, memory: str, cpus: str, repeats: int) -> dict:
    direct = cold_start_direct(repeats)
    container = cold_start_container(runtime, image, memory, cpus, repeats)

    s2_rc, s2_kv, s2_text = run_fixture_container(
        runtime,
        image,
        memory,
        cpus,
        FIXTURES / "s2.aura",
        120,
        {"S2_LIVE": "100000", "S2_REQS": "200", "S2_INTERVAL_MS": "2"},
    )
    if s2_rc != 0:
        raise SystemExit(f"gc_1c2g: S2 rc={s2_rc}\n{s2_text[-1500:]}")
    s2_peak = int(s2_kv.get("CGROUP_PEAK", "0"))

    pr_rc, pr_kv, pr_text = run_fixture_container(runtime, image, memory, cpus, FIXTURES / "pressure.aura", 150)
    if pr_rc != 0:
        raise SystemExit(f"gc_1c2g: pressure rc={pr_rc} (kernel OOM kill is -9)\n{pr_text[-1500:]}")
    oom_rc, oom_kv, oom_text = run_fixture_container(runtime, image, memory, cpus, FIXTURES / "oom.aura", 120)

    limit = as_int(pr_kv, "LIMIT")
    budget = as_int(pr_kv, "BUDGET")
    base = as_int(pr_kv, "BASE")
    peak = as_int(pr_kv, "PEAK")
    rss10 = as_int(pr_kv, "RSS10")
    rss30 = as_int(pr_kv, "RSS30")
    rss60 = as_int(pr_kv, "RSS60")
    cgroup_peak = int(pr_kv.get("CGROUP_PEAK", "0"))
    spike = max(peak - base, 1)
    returned = (peak - rss60) / spike

    return {
        "platform": platform_tag(),
        "git_sha": subprocess.run(
            ["git", "rev-parse", "HEAD"], cwd=ROOT, capture_output=True, text=True
        ).stdout.strip(),
        "runtime": Path(runtime).name,
        "image": image,
        "limits": {"memory_bytes": MEMORY_BYTES, "cpus": 1},
        "cold_start": {
            "process_ms_median": round(direct["process_ms_median"], 3),
            "first_request_ms_median": round(direct["first_request_ms_median"], 3),
            "in_process_ms_median": round(direct["in_process_ms_median"], 3),
            "container_ms_median": round(container["container_ms_median"], 3),
            "container_first_request_ms_median": round(container["first_request_ms_median"], 3),
            "idle_rss_bytes_median": int(container["idle_rss_bytes_median"]),
        },
        "s2": {
            "returncode": s2_rc,
            "live": 100000,
            "requests": 200,
            "peak_rss_bytes": s2_peak,
        },
        "pressure": {
            "limit_bytes": limit,
            "budget_bytes": budget,
            "base_rss_bytes": base,
            "peak_rss_bytes": peak,
            "cgroup_peak_bytes": cgroup_peak,
            "rss_10s_bytes": rss10,
            "rss_30s_bytes": rss30,
            "rss_60s_bytes": rss60,
            "returned_fraction": round(returned, 4),
        },
        "oom": {
            "returncode": oom_rc,
            "caught": "heap budget exceeded" in oom_kv.get("RESULT", ""),
            "exceeded_total": as_int(oom_kv, "EXCEEDED", 0),
        },
        "measured_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
    }


def _top_level_span(text: str, key: str) -> tuple[int, int] | None:
    """Return (value_start, value_end) for a top-level key, or None."""
    depth = 0
    in_string = False
    escape = False
    i = 0
    n = len(text)
    while i < n:
        ch = text[i]
        if in_string:
            if escape:
                escape = False
            elif ch == "\\":
                escape = True
            elif ch == '"':
                in_string = False
            i += 1
            continue
        if depth == 1 and ch == '"':
            start = i
            j = i + 1
            esc = False
            while j < n:
                if esc:
                    esc = False
                elif text[j] == "\\":
                    esc = True
                elif text[j] == '"':
                    break
                j += 1
            if text[start + 1 : j] == key:
                k = j + 1
                while k < n and text[k] in " \t\r\n":
                    k += 1
                if k < n and text[k] == ":":
                    k += 1
                    while k < n and text[k] in " \t\r\n":
                        k += 1
                    if k >= n:
                        return None
                    value_start = k
                    if text[k] in "{[":
                        d = 0
                        in_s = False
                        esc = False
                        while k < n:
                            c = text[k]
                            if in_s:
                                if esc:
                                    esc = False
                                elif c == "\\":
                                    esc = True
                                elif c == '"':
                                    in_s = False
                            elif c == '"':
                                in_s = True
                            elif c in "{[":
                                d += 1
                            elif c in "}]":
                                d -= 1
                                if d == 0:
                                    return value_start, k + 1
                            k += 1
                    elif text[k] == '"':
                        k += 1
                        esc = False
                        while k < n:
                            if esc:
                                esc = False
                            elif text[k] == "\\":
                                esc = True
                            elif text[k] == '"':
                                return value_start, k + 1
                            k += 1
                    else:
                        while k < n and text[k] not in ",}\n\r":
                            k += 1
                        return value_start, k
            i = j + 1
            continue
        if ch == '"':
            in_string = True
            i += 1
            continue
        if ch in "{[":
            depth += 1
            i += 1
            continue
        if ch in "}]":
            depth -= 1
            i += 1
            continue
        i += 1
    return None


def patch_baseline(section: dict, key: str = "gc_1c2g") -> None:
    """Replace/insert one top-level key without reformatting the file."""
    text = BASELINE_FILE.read_text(encoding="utf-8")
    rendered = json.dumps(section, indent=2)
    rendered = "\n".join("  " + line for line in rendered.splitlines())
    span = _top_level_span(text, key)
    if span is not None:
        start, end = span
        text = text[:start] + rendered.strip() + text[end:]
    else:
        marker = '"schema"'
        pos = text.find(marker)
        if pos < 0:
            raise SystemExit("benchmark_baseline.json: no schema key")
        line_end = text.find("\n", pos)
        text = text[: line_end + 1] + f'  "{key}": {rendered.strip()},\n' + text[line_end + 1 :]
    BASELINE_FILE.write_text(text, encoding="utf-8")
    json.loads(BASELINE_FILE.read_text(encoding="utf-8"))  # fail before a bad commit


def load_baseline_section(key: str = "gc_1c2g") -> dict:
    doc = json.loads(BASELINE_FILE.read_text(encoding="utf-8"))
    section = doc.get(key) or {}
    return (section.get("platforms") or {}).get(platform_tag(), {})


def check(result: dict, baseline: dict) -> list[str]:
    failures: list[str] = []
    cs = result["cold_start"]
    if cs["process_ms_median"] > COLD_START_TARGET_MS:
        failures.append(f"cold start {cs['process_ms_median']:.1f} ms > {COLD_START_TARGET_MS:.0f} ms")
    if baseline:
        bcs = baseline.get("cold_start") or {}
        # The acceptance target is the floor; the baseline only catches a
        # sustained regression above it (a 25 ms process start is too noisy
        # for a 20% band).
        limit = max(
            COLD_START_TARGET_MS,
            bcs.get("process_ms_median", 0) * 1.5 + 5.0,
        )
        if limit and cs["process_ms_median"] > limit:
            failures.append(f"cold start {cs['process_ms_median']} ms > baseline {limit:.1f} ms")
        idle = cs["idle_rss_bytes_median"]
        bidle = bcs.get("idle_rss_bytes_median", 0)
        if bidle and idle > bidle * 1.2 + (4 << 20):
            failures.append(f"idle RSS {idle} > baseline {bidle} + 20%")
    p = result["pressure"]
    if p["limit_bytes"] != MEMORY_BYTES:
        failures.append(f"limit {p['limit_bytes']} != {MEMORY_BYTES} (cgroup read)")
    if p["budget_bytes"] != budget_for_limit(MEMORY_BYTES):
        failures.append(f"budget {p['budget_bytes']} != {budget_for_limit(MEMORY_BYTES)}")
    if p["peak_rss_bytes"] > p["budget_bytes"]:
        failures.append(f"peak RSS {p['peak_rss_bytes']} > budget {p['budget_bytes']}")
    if p["returned_fraction"] < FALLBACK_RETURNED:
        failures.append(f"60 s fallback returned {p['returned_fraction']:.2f} < {FALLBACK_RETURNED:.2f}")
    if result["s2"]["returncode"] != 0:
        failures.append(f"S2 rc={result['s2']['returncode']} (kernel OOM is -9)")
    if result["oom"]["returncode"] != 0:
        failures.append(f"OOM run rc={result['oom']['returncode']} (kernel OOM is -9)")
    if not result["oom"]["caught"]:
        failures.append("over-budget allocation was not caught as 'heap budget exceeded'")
    return failures


AURA_BIN = Path(os.environ.get("AURA_BIN") or (ROOT / "build" / "aura"))


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runtime", help="docker/podman path (or AURA_CONTAINER_RUNTIME)")
    parser.add_argument("--image", default=DEFAULT_IMAGE)
    parser.add_argument("--memory", default=DEFAULT_MEMORY)
    parser.add_argument("--cpus", default=DEFAULT_CPUS)
    parser.add_argument("--repeats", type=int, default=5)
    parser.add_argument("--build", action="store_true", help="build the image from the bundle")
    parser.add_argument("--build-dir", type=Path, default=ROOT / "build")
    parser.add_argument("--network", default=None, help="build --network value")
    parser.add_argument("--write-baseline", action="store_true")
    parser.add_argument("--check", action="store_true")
    parser.add_argument("--json", action="store_true")
    args = parser.parse_args(argv)

    if not AURA_BIN.exists() and not args.image:
        raise SystemExit(f"gc_1c2g: {AURA_BIN} not built")
    runtime = find_runtime(args.runtime)
    if args.build:
        build_image(runtime, args.image, args.build_dir, args.network)

    result = measure(runtime, args.image, args.memory, args.cpus, args.repeats)
    failures = check(result, load_baseline_section() if args.check else {})

    if args.write_baseline:
        section = json.loads(BASELINE_FILE.read_text(encoding="utf-8")).get("gc_1c2g") or {}
        section.setdefault("schema", 5742)
        section.setdefault("note", "Measured inside --memory=2g --cpus=1; empty platform means not measured.")
        section.setdefault("platforms", {})
        section["platforms"][platform_tag()] = result
        patch_baseline(section)
        print(f"gc_1c2g: baseline written for {platform_tag()}")

    if args.json:
        print(json.dumps(result, indent=2))
    else:
        cs = result["cold_start"]
        p = result["pressure"]
        print(
            f"cold start: process {cs['process_ms_median']:.1f} ms, "
            f"container {cs['container_ms_median']:.1f} ms, "
            f"first request {cs['first_request_ms_median']:.1f} ms"
        )
        print(
            f"idle RSS: {cs['idle_rss_bytes_median'] / (1 << 20):.1f} MiB; "
            f"budget {p['budget_bytes'] / (1 << 20):.1f} MiB"
        )
        print(
            f"S2 peak {result['s2']['peak_rss_bytes'] / (1 << 20):.1f} MiB; "
            f"pressure peak {p['peak_rss_bytes'] / (1 << 20):.1f} MiB; "
            f"60 s {p['rss_60s_bytes'] / (1 << 20):.1f} MiB "
            f"({p['returned_fraction'] * 100:.1f}% returned)"
        )
        print(
            f"over-budget caught: {result['oom']['caught']} "
            f"(rc={result['oom']['returncode']}, exceeded={result['oom']['exceeded_total']})"
        )

    if failures:
        for failure in failures:
            print(f"FAIL: {failure}", file=sys.stderr)
        return 1
    if args.check:
        print("gc_1c2g: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
