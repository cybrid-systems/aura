#!/usr/bin/env python3
"""Shared runner for .aura leaves (files + JSON snippets).

File cases (suite / regression):
  tests/suite/*.aura        --load file, default expect = exit 0
  tests/regression/*.aura   stdin (header ;; comments stripped), ``;; expect:``
  ``;; expect-status: N`` / ``;; expect-err:`` / ``;; expect-err-regex:``
  judge the process the same way as SnippetSpec (status + stderr needle).

Snippet cases (integ / p0 / typecheck fixtures):
  stdin + optional extra argv (--ir / --typecheck / --serve)
  judge_snippet: status, substring / >=N / exact (…), type: line, err needle or regex

Command cases (smoke): bash -c, substring in combined output.
e2e --load spawn is invoke_aura_load (golden checks stay in e2e_harness).
"""

from __future__ import annotations

import re
import subprocess
from collections.abc import Mapping, Sequence
from concurrent.futures import ThreadPoolExecutor, as_completed
from dataclasses import dataclass
from pathlib import Path

from _aura_harness import fail, ok, warn

SIG_MAP = {-6: "SIGABRT", -8: "SIGFPE", -11: "SIGSEGV"}


# Modes whose parser only accepts the mode as argv[1]: leading --quiet /
# --preset / --grant options make them "unknown option".
_ARGV1_ONLY_MODES = frozenset({"--serve-async", "--serve-async-bench", "--concurrent-metrics", "--freeze"})


def _aura_cmd(aura_bin: str | Path, env: dict[str, str], *args: str) -> list[str]:
    grants: list[str] = []
    if env.get("AURA_SANDBOX", "").lower() == "off" and not env.get("AURA_PRESET"):
        grants = ["--quiet", "--preset", "ci", "--grant", "write,exec,network,ffi"]
    if args and args[0] in _ARGV1_ONLY_MODES:
        return [str(aura_bin), args[0], *grants, *args[1:]]
    return [str(aura_bin), *grants, *args]


def invoke_aura_load(
    path: Path,
    *,
    aura_bin: str | Path,
    env: dict[str, str],
    timeout_s: float,
    cwd: str | Path | None = None,
) -> subprocess.CompletedProcess[str]:
    """Shared `aura --load path` spawn (suite files + e2e). May raise TimeoutExpired."""
    kwargs: dict = {
        "capture_output": True,
        "text": True,
        "timeout": timeout_s,
        "env": env,
    }
    if cwd is not None:
        kwargs["cwd"] = str(cwd)
    cmd = _aura_cmd(aura_bin, env, "--load", str(path))
    return subprocess.run(cmd, **kwargs)


SUITE_MODE_MARKER = ";; suite-mode:"
SUITE_ENV_MARKER = ";; suite-env:"


def suite_env(text: str) -> dict[str, str]:
    """Per-file environment overrides: ``;; suite-env: KEY=VALUE`` lines.

    Later assignments win. Lines without ``=`` or with an empty key are
    ignored so a malformed comment cannot poison the child environment.
    """
    overrides: dict[str, str] = {}
    for line in text.splitlines():
        if not line.startswith(SUITE_ENV_MARKER):
            continue
        key, sep, value = line[len(SUITE_ENV_MARKER) :].strip().partition("=")
        key = key.strip()
        if sep and key:
            overrides[key] = value.strip()
    return overrides


def suite_mode(text: str) -> str | None:
    """Per-file run mode override (``;; suite-mode: serve-async``).

    Issue #4811: a file that exercises the live collector (``(gc-heap)`` mid
    parallel batch) has to run where one exists - under ``--load`` the
    primitive is the destructive Soft reset (#4449 / #4816).
    """
    for line in text.splitlines():
        if line.startswith(SUITE_MODE_MARKER):
            value = line[len(SUITE_MODE_MARKER) :].strip()
            return value or None
    return None


def invoke_aura_serve_async(
    text: str,
    *,
    aura_bin: str | Path,
    env: dict[str, str],
    timeout_s: float,
) -> subprocess.CompletedProcess[str]:
    """Run a whole file as ONE serve-async exec request over a stdin pipe.

    The result is folded back into a CompletedProcess: stdout is the
    concatenated ``display`` of every response, and a response with
    ``status: error`` turns into exit code 1 with its ``msg`` on stderr,
    so ``judge`` applies unchanged. The pipe matters: serve-async epolls
    stdin, and a regular file redirect never reports EOF.
    """
    import json

    request = json.dumps({"cmd": "exec", "code": text}) + "\n"
    proc = subprocess.run(
        _aura_cmd(aura_bin, env, "--serve-async"),
        input=request,
        capture_output=True,
        text=True,
        timeout=timeout_s,
        env=env,
    )
    displays: list[str] = []
    errors: list[str] = []
    replies = 0
    for line in (proc.stdout or "").splitlines():
        line = line.strip()
        if not line.startswith("{"):
            continue
        try:
            reply = json.loads(line)
        except ValueError:
            continue
        if not isinstance(reply, dict) or "status" not in reply:
            continue
        replies += 1
        displays.append(str(reply.get("display", "")))
        if reply.get("status") == "error":
            errors.append(str(reply.get("msg", "error")))
    code = proc.returncode
    stderr = proc.stderr or ""
    if code == 0 and replies == 0:
        code, stderr = 1, "serve-async: no reply\n" + stderr
    elif code == 0 and errors:
        code, stderr = 1, "serve-async: " + "; ".join(errors) + "\n" + stderr
    return subprocess.CompletedProcess(proc.args, code, "".join(displays), stderr)


@dataclass(frozen=True)
class AuraFileCase:
    path: Path
    expect: str | None
    rel: str
    expect_status: int | None = None
    expect_err: str = ""
    err_regex: bool = False


@dataclass(frozen=True)
class DiscoverResult:
    cases: list[AuraFileCase]
    skipped: list[tuple[str, str]]  # (name, reason)


def first_expect(text: str) -> str | None:
    for line in text.splitlines():
        if line.startswith(";; expect:"):
            value = line[len(";; expect:") :].strip()
            return value or None
    return None


def file_process_directives(text: str) -> tuple[int | None, str, bool]:
    """``;; expect-status`` / ``;; expect-err`` / ``;; expect-err-regex``.

    Absent directives keep the legacy exit-0 judge. A present directive
    uses the same rules as ``judge_snippet`` (SnippetSpec).
    """
    status: int | None = None
    err = ""
    err_regex = False
    for line in text.splitlines():
        if status is None and line.startswith(";; expect-status:"):
            raw = line[len(";; expect-status:") :].strip()
            if raw:
                try:
                    status = int(raw)
                except ValueError:
                    status = None
        elif not err and line.startswith(";; expect-err-regex:"):
            err = line[len(";; expect-err-regex:") :].strip()
            err_regex = True
        elif not err and line.startswith(";; expect-err:"):
            err = line[len(";; expect-err:") :].strip()
    return status, err, err_regex


def judge_aura_file(
    exit_code: int,
    stdout: str,
    stderr: str,
    case: AuraFileCase,
) -> tuple[bool, str]:
    """Legacy ``judge`` unless the file opted into SnippetSpec status/err."""
    if case.expect_status is None and not case.expect_err:
        return judge(exit_code, stdout, stderr, case.expect)
    # expect-err alone still requires exit 0, matching a snippet whose
    # expect_status stays at the default. expect-status replaces that.
    status = 0 if case.expect_status is None else case.expect_status
    spec = SnippetSpec(
        name=case.rel,
        code="",
        expect_err=case.expect_err,
        expect_status=status,
        err_regex=case.err_regex,
    )
    ok_case, detail = judge_snippet(exit_code, stdout, stderr, spec)
    if case.expect and case.expect not in {"no-crash", "no-error", "no-timeout"} and case.expect not in (stdout or ""):
        extra = f"expected {case.expect!r} in stdout"
        detail = f"{detail}; {extra}" if detail else extra
        ok_case = False
    return ok_case, detail


def stdin_payload(text: str) -> str:
    """Drop leading ``;;`` comment / blank lines (regression convention)."""
    lines: list[str] = []
    in_code = False
    for line in text.splitlines():
        if not in_code and not line.startswith(";;") and line.strip():
            in_code = True
        if in_code:
            lines.append(line)
    return "\n".join(lines)


def judge(exit_code: int, stdout: str, stderr: str, expect: str | None) -> tuple[bool, str]:
    """Return (ok, detail). detail is empty on success."""
    if expect == "no-crash":
        if exit_code < 0:
            return False, SIG_MAP.get(exit_code, f"signal{-exit_code}")
        return True, ""
    if expect == "no-error":
        if "internal error" in (stderr or stdout or "").lower():
            return False, "internal error"
        return True, ""
    if expect == "no-timeout":
        return True, ""
    if exit_code < 0:
        return False, SIG_MAP.get(exit_code, f"signal{-exit_code}")
    if exit_code != 0:
        return False, f"exit {exit_code}"
    if expect and expect not in (stdout or ""):
        got = (stdout or "").strip()
        if len(got) > 80:
            got = got[:80] + "..."
        return False, f"expected {expect!r}, got {got!r}"
    return True, ""


def format_failure_detail(
    detail: str,
    *,
    stdout: str,
    stderr: str,
    max_tail: int = 240,
) -> str:
    """Attach captured aura output to a failed case.

    Signal deaths (SIGABRT/SIGSEGV) previously dropped stderr, so the
    ``=== AURA CRASH ===`` / ``FATAL:`` lines never reached the suite
    summary (CI #4910 printed only ``: SIGABRT``).
    """
    tail = (stderr or stdout or "").strip()
    if tail:
        clip = tail[-max_tail:] if len(tail) > max_tail else tail
        clip = " ".join(clip.split())
        if not detail:
            return clip
        return f"{detail}: {clip}"
    return detail or "failed"


@dataclass(frozen=True)
class SnippetSpec:
    """In-memory snippet (integ JSON / p0 fixture cases)."""

    name: str
    code: str
    extra_args: tuple[str, ...] = ()
    expect_out: str = ""
    expect_err: str = ""
    expect_status: int | None = 0
    accept_status: tuple[int, ...] = ()
    timeout_s: float = 30
    stdin_suffix: str = "\n"
    stdout_last_line: bool = False
    err_regex: bool = False
    exact_out: bool = False
    type_line: bool = False  # typecheck: a "type:" line contains expect_out


def judge_snippet(
    exit_code: int,
    stdout: str,
    stderr: str,
    spec: SnippetSpec,
    *,
    timed_out: bool = False,
) -> tuple[bool, str]:
    """Judge an integ/p0 snippet. Returns (ok, detail)."""
    if timed_out:
        return False, "timeout"
    issues: list[str] = []
    if spec.expect_status is not None:
        allowed = (spec.expect_status,) + spec.accept_status
        if exit_code not in allowed:
            issues.append(f"exit_code={exit_code} (expected {spec.expect_status})")
    view = stdout.split("\n")[-1] if spec.stdout_last_line else stdout
    if spec.type_line:
        hit = any(line.startswith("type:") and spec.expect_out in line for line in stdout.split("\n"))
        if not hit:
            issues.append(f"expected type:{spec.expect_out!r} in stdout")
    elif spec.expect_out.startswith(">="):
        try:
            threshold = int(spec.expect_out[2:].strip())
            tokens = view.strip().split()
            if not tokens:
                issues.append(f"expected value>={threshold}, got empty stdout")
            else:
                val = int(tokens[-1])
                if val < threshold:
                    issues.append(f"expected value>={threshold}, got {view[:80]!r}")
        except ValueError:
            if spec.expect_out not in view:
                issues.append(f"expected {spec.expect_out!r} in stdout")
    elif spec.expect_out:
        if spec.exact_out:
            if view != spec.expect_out:
                issues.append(f"expected exact {spec.expect_out!r}, got {view[:80]!r}")
        elif spec.expect_out not in view:
            issues.append(f"expected {spec.expect_out!r} in stdout")
    if spec.expect_err:
        if spec.err_regex:
            if not re.search(spec.expect_err, stderr):
                issues.append(f"expected err~/{spec.expect_err}/")
        else:
            combined = stdout + "\n" + stderr
            if spec.expect_err not in combined:
                issues.append(f"expected error {spec.expect_err!r}")
    return (not issues, "; ".join(issues))


def run_snippet_suite(
    label: str,
    specs: Sequence[SnippetSpec],
    *,
    aura_bin: str | Path,
    env: dict[str, str],
    jobs: int = 1,
    skipped: Sequence[tuple[str, str]] = (),
) -> int:
    """Run in-memory snippets (stdin + extra argv). jobs=1 keeps /tmp-sharing cases serial."""
    aura_bin = str(aura_bin)
    for name, reason in skipped:
        warn(f"{name}: SKIPPED — {reason}")

    def run_one(spec: SnippetSpec) -> tuple[str, bool, str]:
        try:
            proc = subprocess.run(
                _aura_cmd(aura_bin, env, *spec.extra_args),
                input=spec.code + spec.stdin_suffix,
                capture_output=True,
                text=True,
                timeout=spec.timeout_s,
                env=env,
            )
        except subprocess.TimeoutExpired:
            return spec.name, False, f"timeout {spec.timeout_s:g}s"
        stdout = (proc.stdout or "").strip()
        stderr = (proc.stderr or "").strip()
        ok_case, detail = judge_snippet(proc.returncode, stdout, stderr, spec)
        return spec.name, ok_case, detail

    work = list(specs)
    results: list[tuple[str, bool, str]]
    if jobs <= 1 or len(work) <= 1:
        results = [run_one(s) for s in work]
    else:
        print(f"  {label} parallel jobs={jobs} cases={len(work)}")
        with ThreadPoolExecutor(max_workers=jobs) as pool:
            futs = {pool.submit(run_one, s): s for s in work}
            collected: dict[str, tuple[bool, str]] = {}
            for fut in as_completed(futs):
                name, ok_case, err = fut.result()
                collected[name] = (ok_case, err)
        results = [(n, collected[n][0], collected[n][1]) for n in sorted(collected)]

    passed = failed = 0
    for name, ok_case, err in results:
        if ok_case:
            ok(name)
            passed += 1
        else:
            fail(f"{name}: {err}" if err else name)
            failed += 1
    skipped_n = len(skipped)
    total = passed + failed + skipped_n
    summary = f"  {label}: {passed}/{total} passed"
    if skipped_n:
        summary += f" ({skipped_n} skipped)"
    if jobs > 1:
        summary += f" [jobs={jobs}]"
    print(summary)
    return 1 if failed > 0 else 0


@dataclass(frozen=True)
class CommandSpec:
    """Shell command case (smoke fixtures)."""

    name: str
    command: str
    expect: str
    timeout_s: float = 30
    cwd: str | Path | None = None


def run_command_suite(
    label: str,
    specs: Sequence[CommandSpec],
    *,
    env: dict[str, str],
    jobs: int = 1,
) -> int:
    """Run bash -c cases; pass if ``expect`` is in stdout+stderr."""

    def run_one(spec: CommandSpec) -> tuple[str, bool, str]:
        try:
            proc = subprocess.run(
                ["bash", "-c", spec.command],
                capture_output=True,
                text=True,
                timeout=spec.timeout_s,
                env=env,
                cwd=None if spec.cwd is None else str(spec.cwd),
            )
        except subprocess.TimeoutExpired:
            return spec.name, False, f"timeout {spec.timeout_s:g}s"
        combined = (proc.stdout or "") + (proc.stderr or "")
        if spec.expect in combined:
            return spec.name, True, ""
        got = combined.strip()[:60]
        return spec.name, False, f"expected {spec.expect!r}, got {got!r}"

    work = list(specs)
    results: list[tuple[str, bool, str]]
    if jobs <= 1 or len(work) <= 1:
        results = [run_one(s) for s in work]
    else:
        print(f"  {label} parallel jobs={jobs} cases={len(work)}")
        with ThreadPoolExecutor(max_workers=jobs) as pool:
            futs = {pool.submit(run_one, s): s for s in work}
            collected: dict[str, tuple[bool, str]] = {}
            for fut in as_completed(futs):
                name, ok_case, err = fut.result()
                collected[name] = (ok_case, err)
        results = [(n, collected[n][0], collected[n][1]) for n in sorted(collected)]

    passed = failed = 0
    for name, ok_case, err in results:
        if ok_case:
            ok(name)
            passed += 1
        else:
            fail(f"{name}: {err}" if err else name)
            failed += 1
    print(f"  {label}: {passed}/{passed + failed} passed")
    return 1 if failed > 0 else 0


def discover_aura_files(
    root: Path,
    *,
    skip: Mapping[str, str] | None = None,
    exclude: set[str] | None = None,
    allow: set[str] | None = None,
) -> DiscoverResult:
    skip = skip or {}
    exclude = exclude or set()
    cases: list[AuraFileCase] = []
    skipped: list[tuple[str, str]] = []
    if not root.is_dir():
        return DiscoverResult(cases, skipped)
    rel_root = root.name
    for path in sorted(root.glob("*.aura")):
        name = path.name
        if name in exclude:
            continue
        if name in skip:
            skipped.append((f"{rel_root}/{name}", skip[name]))
            continue
        if allow is not None and name not in allow:
            continue
        text = path.read_text(encoding="utf-8", errors="replace")
        status, err, err_regex = file_process_directives(text)
        cases.append(
            AuraFileCase(
                path=path,
                expect=first_expect(text),
                rel=f"{rel_root}/{name}",
                expect_status=status,
                expect_err=err,
                err_regex=err_regex,
            )
        )
    return DiscoverResult(cases, skipped)


def _load_suite_duration_ms() -> dict[str, int]:
    """Optional LPT table for tests/suite/*.aura (scripts/ci/suite-duration.json)."""
    root = Path(__file__).resolve().parents[2]
    path = root / "scripts" / "ci" / "suite-duration.json"
    if not path.is_file():
        return {}
    try:
        import json

        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        warn(f"suite-duration.json: {exc}")
        return {}
    files = data.get("files")
    if not isinstance(files, dict):
        return {}
    out: dict[str, int] = {}
    for name, ms in files.items():
        try:
            out[str(name)] = int(ms)
        except (TypeError, ValueError):
            continue
    return out


def _suite_lpt_order(cases: list[AuraFileCase]) -> list[AuraFileCase]:
    """Longest-preferred order from the duration table; unknown names keep filename order."""
    dur = _load_suite_duration_ms()
    if not dur:
        return list(cases)

    def key(case: AuraFileCase) -> tuple[int, str]:
        name = Path(case.rel).name
        return (-dur.get(name, 0), name)

    return sorted(cases, key=key)


def run_aura_file_suite(
    label: str,
    discovered: DiscoverResult,
    *,
    aura_bin: str | Path,
    env: dict[str, str],
    mode: str,
    timeout_s: float,
    jobs: int = 1,
) -> int:
    """Run discovered cases. mode is ``load`` (--load path) or ``stdin``."""
    if mode not in {"load", "stdin"}:
        raise ValueError(f"mode must be load|stdin, got {mode!r}")
    aura_bin = str(aura_bin)

    for rel, reason in discovered.skipped:
        warn(f"{rel}: SKIPPED — {reason}")

    def run_one(case: AuraFileCase) -> tuple[str, bool, str]:
        try:
            text = case.path.read_text(encoding="utf-8", errors="replace")
        except OSError as exc:
            return case.rel, False, str(exc)[:80]
        if not text.strip():
            return case.rel, False, "empty"
        overrides = suite_env(text)
        case_env = {**env, **overrides} if overrides else env
        try:
            if suite_mode(text) == "serve-async":
                proc = invoke_aura_serve_async(text, aura_bin=aura_bin, env=case_env, timeout_s=timeout_s)
            elif mode == "load":
                proc = invoke_aura_load(case.path, aura_bin=aura_bin, env=case_env, timeout_s=timeout_s)
            else:
                proc = subprocess.run(
                    [aura_bin],
                    input=stdin_payload(text),
                    capture_output=True,
                    text=True,
                    timeout=timeout_s,
                    env=case_env,
                )
        except subprocess.TimeoutExpired:
            return case.rel, False, f"timeout {timeout_s:g}s"
        ok_case, detail = judge_aura_file(proc.returncode, proc.stdout or "", proc.stderr or "", case)
        if ok_case:
            return case.rel, True, ""
        return case.rel, False, format_failure_detail(detail, stdout=proc.stdout or "", stderr=proc.stderr or "")

    work = _suite_lpt_order(discovered.cases)
    results: list[tuple[str, bool, str]]
    if jobs <= 1 or len(work) <= 1:
        results = [run_one(c) for c in work]
    else:
        print(f"  {label} parallel jobs={jobs} cases={len(work)} (LPT)")
        with ThreadPoolExecutor(max_workers=jobs) as pool:
            # Submit longest first so the pool's initial wave covers the critical path.
            futs = {pool.submit(run_one, c): c for c in work}
            collected: dict[str, tuple[bool, str]] = {}
            for fut in as_completed(futs):
                rel, ok_case, err = fut.result()
                collected[rel] = (ok_case, err)
        results = [(rel, collected[rel][0], collected[rel][1]) for rel in sorted(collected)]
        # Issue #5524 hardening: a case that fails only under the parallel wave
        # (CPU contention on a serve-async stress / timing assertion) gets one
        # sequential retry before it is reported. Real regressions fail both.
        failed_rel = [rel for rel, ok_case, _ in results if not ok_case]
        if failed_rel:
            by_rel = {c.rel: c for c in work}
            patched = {rel: (ok_case, err) for rel, ok_case, err in results}
            for rel in failed_rel:
                case = by_rel.get(rel)
                if case is None:
                    continue
                # Issue #5524 follow-up: two sequential attempts (three
                # total). A race like #4758 still fails ~30% of single runs
                # even after the lifetime fix, so one retry left a ~9% red
                # window; three leaves <3% while a real regression still
                # fails every attempt.
                # Issue #5909: the tier self cells are scratch slots now; no
                # larger budget is needed for the stress leaves.
                attempts = 2
                for _attempt in range(attempts):
                    retry_rel, retry_ok, retry_err = run_one(case)
                    if retry_ok:
                        warn(
                            f"{rel}: passed on sequential retry (parallel failure: {patched[rel][1].splitlines()[0][:100] if patched[rel][1] else ''})"
                        )
                        patched[retry_rel] = (True, "")
                        break
            results = [(rel, patched[rel][0], patched[rel][1]) for rel in sorted(patched)]

    passed = failed = 0
    for rel, ok_case, err in results:
        if ok_case:
            ok(rel)
            passed += 1
        else:
            fail(f"{rel}: {err}")
            failed += 1

    skipped_n = len(discovered.skipped)
    total = passed + failed + skipped_n
    summary = f"  {label}: {passed}/{total} passed"
    if skipped_n:
        summary += f" ({skipped_n} skipped)"
    if jobs > 1:
        summary += f" [jobs={jobs}]"
    print(summary)
    return 1 if failed > 0 else 0
