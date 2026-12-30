#!/usr/bin/env python3
"""Audit GitHub Actions workflows for broken job output references.

Catches silent CI skips where a job references `needs.<dep>.outputs.<key>`
or `needs.<dep>.result` for an undeclared job, missing `needs:` entry,
undeclared output key, or undeclared `dorny/paths-filter` filter key.
Also verifies `ci-ok` does not silently accept `tsan-concurrency=skipped`
when `changes.outputs.cpp` is true.

Usage:
  python3 scripts/audit/audit_workflow_outputs.py          # report, exit 0
  python3 scripts/audit/audit_workflow_outputs.py --strict # exit 1 on findings
  python3 scripts/audit/audit_workflow_outputs.py --json   # machine-readable
"""

from __future__ import annotations

import argparse
import json
import re
import sys
from dataclasses import dataclass, field
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
WORKFLOWS_DIR = ROOT / ".github" / "workflows"

NEEDS_OUTPUT_RE = re.compile(r"\bneeds\.([A-Za-z0-9_-]+)\.outputs\.([A-Za-z0-9_-]+)\b")
NEEDS_RESULT_RE = re.compile(r"\bneeds\.([A-Za-z0-9_-]+)\.result\b")
STEP_OUTPUT_RE = re.compile(r"\bsteps\.([A-Za-z0-9_-]+)\.outputs\.([A-Za-z0-9_-]+)\b")


@dataclass
class JobSpec:
    name: str
    start_line: int
    needs: list[str] = field(default_factory=list)
    outputs: dict[str, tuple[int, str]] = field(default_factory=dict)
    filter_keys: dict[str, set[str]] = field(default_factory=dict)
    lines: list[tuple[int, str]] = field(default_factory=list)


@dataclass
class Finding:
    file: str
    line: int
    kind: str
    job: str
    detail: str


def _indent(line: str) -> int:
    return len(line) - len(line.lstrip(" "))


def _strip_yaml_comment(line: str) -> str:
    """Strip unquoted YAML comments starting with #."""
    in_single = False
    in_double = False
    for idx, ch in enumerate(line):
        if ch == "'" and not in_double:
            in_single = not in_single
        elif ch == '"' and not in_single:
            in_double = not in_double
        elif ch == "#" and not in_single and not in_double and (idx == 0 or line[idx - 1].isspace()):
            return line[:idx]
    return line


def _parse_needs(lines: list[tuple[int, str]], start_idx: int, base_indent: int) -> list[str]:
    _, raw = lines[start_idx]
    after = _strip_yaml_comment(raw).split(":", 1)[1].strip()
    if after:
        if after.startswith("[") and after.endswith("]"):
            inner = after[1:-1]
            return [item.strip().strip("'\"") for item in inner.split(",") if item.strip()]
        return [after.strip("'\"")]
    result: list[str] = []
    idx = start_idx + 1
    while idx < len(lines):
        _, nxt = lines[idx]
        stripped = nxt.strip()
        if not stripped or stripped.startswith("#"):
            idx += 1
            continue
        if _indent(nxt) <= base_indent:
            break
        if stripped.startswith("- "):
            val = _strip_yaml_comment(stripped[2:]).strip().strip("'\"")
            if val:
                result.append(val)
        idx += 1
    return result


def _parse_outputs(lines: list[tuple[int, str]], start_idx: int, base_indent: int) -> dict[str, tuple[int, str]]:
    outputs: dict[str, tuple[int, str]] = {}
    idx = start_idx + 1
    out_indent: int | None = None
    while idx < len(lines):
        lineno, nxt = lines[idx]
        stripped = nxt.strip()
        if not stripped or stripped.startswith("#"):
            idx += 1
            continue
        ind = _indent(nxt)
        if ind <= base_indent:
            break
        if out_indent is None:
            out_indent = ind
        if ind == out_indent and ":" in stripped:
            key, val = stripped.split(":", 1)
            outputs[key.strip().strip("'\"")] = (lineno, _strip_yaml_comment(val).strip())
        idx += 1
    return outputs


def _parse_paths_filters(lines: list[tuple[int, str]]) -> dict[str, set[str]]:
    """Extract {step_id: {filter_name, ...}} for dorny/paths-filter steps."""
    step_filters: dict[str, set[str]] = {}
    idx = 0
    while idx < len(lines):
        _, raw = lines[idx]
        stripped = raw.strip()
        if stripped.startswith("- "):
            step_indent = _indent(raw)
            step_lines: list[tuple[int, str]] = [(lines[idx][0], raw)]
            j = idx + 1
            while j < len(lines):
                _, nxt = lines[j]
                ns = nxt.strip()
                if ns and not ns.startswith("#"):
                    nind = _indent(nxt)
                    if nind < step_indent or (nind == step_indent and ns.startswith("- ")):
                        break
                step_lines.append(lines[j])
                j += 1
            step_id = ""
            is_paths_filter = False
            filters_idx = -1
            for k, (_, sraw) in enumerate(step_lines):
                s = _strip_yaml_comment(sraw).strip()
                if s.startswith("- "):
                    s = s[2:].strip()
                if s.startswith("uses:") and "paths-filter" in s:
                    is_paths_filter = True
                elif s.startswith("id:"):
                    step_id = s.split(":", 1)[1].strip().strip("'\"")
                elif s.startswith("filters:"):
                    filters_idx = k
            if is_paths_filter and step_id and filters_idx >= 0:
                f_indent = _indent(step_lines[filters_idx][1])
                keys: set[str] = set()
                key_indent: int | None = None
                for _, fraw in step_lines[filters_idx + 1 :]:
                    fs = fraw.strip()
                    if not fs or fs.startswith("#"):
                        continue
                    fi = _indent(fraw)
                    if fi <= f_indent:
                        break
                    if key_indent is None:
                        key_indent = fi
                    if fi == key_indent and ":" in fs and not fs.startswith("-"):
                        keys.add(fs.split(":", 1)[0].strip().strip("'\""))
                step_filters[step_id] = keys
            idx = j
        else:
            idx += 1
    return step_filters


def parse_workflow(text: str) -> dict[str, JobSpec]:
    """Parse top-level jobs, their needs, outputs, and paths-filter keys."""
    raw_lines = text.splitlines()
    jobs_idx = -1
    for i, line in enumerate(raw_lines):
        if _indent(line) == 0 and _strip_yaml_comment(line).strip() == "jobs:":
            jobs_idx = i
            break
    if jobs_idx < 0:
        return {}

    jobs: dict[str, JobSpec] = {}
    job_indent: int | None = None
    current: JobSpec | None = None

    for i in range(jobs_idx + 1, len(raw_lines)):
        line = raw_lines[i]
        stripped = line.strip()
        if not stripped or stripped.startswith("#"):
            if current is not None:
                current.lines.append((i + 1, line))
            continue
        ind = _indent(line)
        if ind == 0:
            break
        if job_indent is None:
            job_indent = ind
        if ind == job_indent and stripped.endswith(":"):
            name = stripped[:-1].strip().strip("'\"")
            current = JobSpec(name=name, start_line=i + 1)
            jobs[name] = current
        elif current is not None:
            current.lines.append((i + 1, line))

    for job in jobs.values():
        prop_indent: int | None = None
        for idx, (_, line) in enumerate(job.lines):
            stripped = _strip_yaml_comment(line).strip()
            if not stripped:
                continue
            ind = _indent(line)
            if prop_indent is None:
                prop_indent = ind
            if ind == prop_indent:
                if stripped.startswith("needs:"):
                    job.needs = _parse_needs(job.lines, idx, prop_indent)
                elif stripped.startswith("outputs:"):
                    job.outputs = _parse_outputs(job.lines, idx, prop_indent)
        job.filter_keys = _parse_paths_filters(job.lines)

    return jobs


def _check_ci_ok_tsan_guard(rel: str, jobs: dict[str, JobSpec]) -> list[Finding]:
    """Verify ci-ok fails if tsan-concurrency is skipped when cpp=true."""
    ci_ok = jobs.get("ci-ok")
    if ci_ok is None or "tsan-concurrency" not in jobs or "changes" not in jobs:
        return []
    findings: list[Finding] = []
    if "tsan-concurrency" not in ci_ok.needs:
        findings.append(
            Finding(rel, ci_ok.start_line, "ci-ok-missing-tsan", "ci-ok", "ci-ok must list tsan-concurrency in needs")
        )
        return findings
    if "changes" not in ci_ok.needs:
        findings.append(
            Finding(
                rel,
                ci_ok.start_line,
                "ci-ok-missing-changes",
                "ci-ok",
                "ci-ok must list changes in needs to verify tsan-concurrency is not skipped when cpp=true",
            )
        )
        return findings
    body = "\n".join(_strip_yaml_comment(line) for _, line in ci_ok.lines)
    if "needs.changes.outputs.cpp" not in body:
        findings.append(
            Finding(
                rel,
                ci_ok.start_line,
                "ci-ok-unverified-tsan-skip",
                "ci-ok",
                "ci-ok must check needs.changes.outputs.cpp instead of unconditionally accepting tsan-concurrency=skipped",
            )
        )
    return findings


def scan_workflow_text(text: str, rel: str = "<memory>") -> list[Finding]:
    jobs = parse_workflow(text)
    findings: list[Finding] = []

    for job in jobs.values():
        # Validate job outputs referencing paths-filter step outputs.
        for out_key, (lineno, expr) in job.outputs.items():
            for step_id, filter_key in STEP_OUTPUT_RE.findall(expr):
                if step_id in job.filter_keys and filter_key not in job.filter_keys[step_id]:
                    findings.append(
                        Finding(
                            rel,
                            lineno,
                            "undeclared-filter",
                            job.name,
                            f"output '{out_key}' references steps.{step_id}.outputs.{filter_key}, "
                            f"not in paths-filter keys {sorted(job.filter_keys[step_id])}",
                        )
                    )

        # Validate needs.<dep>.outputs.<key> and needs.<dep>.result references.
        for lineno, raw in job.lines:
            code = _strip_yaml_comment(raw)
            for dep, out_key in NEEDS_OUTPUT_RE.findall(code):
                if dep not in jobs:
                    findings.append(
                        Finding(
                            rel,
                            lineno,
                            "unknown-job",
                            job.name,
                            f"needs.{dep}.outputs.{out_key}: job '{dep}' does not exist",
                        )
                    )
                    continue
                if dep not in job.needs:
                    findings.append(
                        Finding(
                            rel,
                            lineno,
                            "missing-needs",
                            job.name,
                            f"needs.{dep}.outputs.{out_key}: '{dep}' not in {job.name}.needs",
                        )
                    )
                if out_key not in jobs[dep].outputs:
                    declared = sorted(jobs[dep].outputs.keys())
                    findings.append(
                        Finding(
                            rel,
                            lineno,
                            "undeclared-output",
                            job.name,
                            f"needs.{dep}.outputs.{out_key}: '{out_key}' not declared in {dep}.outputs ({declared})",
                        )
                    )
            for dep in NEEDS_RESULT_RE.findall(code):
                if dep not in jobs:
                    findings.append(
                        Finding(rel, lineno, "unknown-job", job.name, f"needs.{dep}.result: job '{dep}' does not exist")
                    )
                    continue
                if dep not in job.needs:
                    findings.append(
                        Finding(
                            rel,
                            lineno,
                            "missing-needs",
                            job.name,
                            f"needs.{dep}.result: '{dep}' not in {job.name}.needs",
                        )
                    )

    findings.extend(_check_ci_ok_tsan_guard(rel, jobs))
    return findings


def scan_workflows_dir(workflows_dir: Path = WORKFLOWS_DIR) -> list[Finding]:
    findings: list[Finding] = []
    if not workflows_dir.is_dir():
        return findings
    for path in sorted(list(workflows_dir.glob("*.yml")) + list(workflows_dir.glob("*.yaml"))):
        try:
            rel = str(path.relative_to(ROOT))
        except ValueError:
            rel = str(path)
        findings.extend(scan_workflow_text(path.read_text(encoding="utf-8"), rel=rel))
    return findings


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Audit GitHub Actions workflow output references.")
    parser.add_argument("--strict", action="store_true", help="Exit 1 if any findings exist.")
    parser.add_argument("--json", action="store_true", help="Emit JSON report.")
    parser.add_argument("--workflows-dir", type=Path, default=WORKFLOWS_DIR)
    args = parser.parse_args(argv)

    findings = scan_workflows_dir(args.workflows_dir)
    if args.json:
        print(json.dumps([f.__dict__ for f in findings], indent=2))
    else:
        for f in findings:
            print(f"{f.file}:{f.line}: [{f.kind}] job={f.job}: {f.detail}")
        if not findings:
            print("workflow outputs audit clean")
    if args.strict and findings:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
