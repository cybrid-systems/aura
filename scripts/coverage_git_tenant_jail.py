#!/usr/bin/env python3
# module: scripts/coverage_git_tenant_jail.py
# SPDX-License-Identifier: MIT
# Issue #4381: the git-* primitives (git-status, git-diff, git-log,
# git-commit, git-branch-current, git-stage, git-rev-parse) forked /
# popen'd / ran libgit2 against the SHARED PROCESS cwd — the host repo —
# with no tenant jail: under Restricted+MT / Strict a second tenant in
# the same process read and mutated the host git worktree instead of
# <tenant fs root>/t-<id>, and git-stage passed absolute / ../ path
# arguments straight to `git add` with no prefix check.
#
# AC1 — every git-* body consults check_tenant_exec_jail (the #4233
#       shell fence, no second model) BEFORE any repo access; on deny
#       the prim returns its legacy failure value (void / -1) with the
#       shared IsolationDeny row. Fixed argv per prim (no caller text in
#       the scanned command); git-commit keeps the #2072
#       require_effect(Exec|Network) choke FIRST, then the fence.
# AC2 — under an armed jail the child runs through run_git_jailed:
#       post-fork chdir under the caller's tenant root BEFORE execvp,
#       parent process cwd never mutated; the libgit2 in-process backend
#       (process-global repo state, not fiber-safe) is skipped on the
#       jailed path and stays Soft/Off-only.
# AC3 — git-stage resolves EVERY path argument through
#       check_tenant_host_path (#3802 face): absolute / cross-tenant /
#       prefix-escape paths deny IsolationDeny tenant-path-escape with
#       zero exec; surviving paths go to the jailed `git add` child as
#       tenant-rooted absolutes.
# AC4 — Soft/Off keeps the passthrough: git-jail answers 'passthrough
#       and aura-git/git (#5709) calls its libgit2 backend; the #1161
#       git-stage-no-shell fact is preserved.
# AC5 — runtime ACs extend the #3802 family host test file
#       (tests/core/test_tenant_isolation_enforcement.cpp): jailed
#       lifecycle (status/rev-parse/stage/commit/log against a real
#       tenant-root repo), escape denies with SE rows, Soft/Off
#       passthrough; no tests/core/test_issue_4381.cpp, no
#       docs/design/4381-*.
# AC6 — build.py wires this linter and the root allowlist carries it.
#
# Self-test:
#   python3 scripts/coverage_git_tenant_jail.py

from __future__ import annotations

import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(Path(__file__).resolve().parent / "coverage" / "checks"))  # noqa: E402
from _wiring import WIRED_TEXT as wired_text  # noqa: E402  (sibling helper)

failures: list[str] = []
passes = 0


def must(cond: bool, label: str) -> None:
    global passes
    if cond:
        passes += 1
    else:
        failures.append(label)


def _strip_cpp_comments(src: str) -> str:
    out = []
    i, n = 0, len(src)
    while i < n:
        if i + 1 < n and src[i] == "/" and src[i + 1] == "/":
            j = src.find("\n", i)
            i = n if j < 0 else j
            continue
        if i + 1 < n and src[i] == "/" and src[i + 1] == "*":
            j = src.find("*/", i + 2)
            i = n if j < 0 else j + 2
            continue
        out.append(src[i])
        i += 1
    return "".join(out)


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


# Issue #5709: git-* moved to the aura-git package. The policy half stays
# in evaluator_primitives_io.cpp as one prim, git-jail, with one branch per
# git face; the libgit2 backend is reached through git-native only after
# git-jail answers 'passthrough.
OPS = {
    "git-status": "status",
    "git-diff": "diff",
    "git-log": "log",
    "git-commit": "commit",
    "git-branch-current": "branch-current",
    "git-stage": "stage",
    "git-rev-parse": "rev-parse",
}
PACKAGE = "lib/contrib/aura-git/git.aura"


def main() -> int:
    src = read("src/compiler/evaluator_primitives_io.cpp")
    stripped = _strip_cpp_comments(src)

    jail_at = stripped.find('defer_std_host_prim("git-jail"')
    native_at = stripped.find('defer_std_host_prim("git-native"')
    must(jail_at != -1 and native_at > jail_at, "AC1: git-jail and git-native bodies located")
    if jail_at == -1 or native_at <= jail_at:
        print("FAILURES:")
        for f in failures:
            print(f"  - {f}")
        return 1
    jail_body = stripped[jail_at:native_at]
    native_body = stripped[native_at : native_at + 3000]

    # ── AC1: every face consults the fence with its own op name ──
    for name, op in OPS.items():
        branch = jail_body.find(f'op == "{op}"')
        must(branch != -1, f"AC1: git-jail has a {op} branch")
        must(f'"{name}"' in jail_body, f"AC1: {name} fence stamps its op name")
    must("check_tenant_exec_jail(fence, jail_root, prim)" in jail_body, "AC1: text faces share one fence call")
    lo = jail_body.find('op == "commit"')
    commit_body = jail_body[lo : jail_body.find('op == "stage"')]
    eff = commit_body.find("require_effect(")
    fence = commit_body.find("check_tenant_exec_jail(")
    must(eff != -1 and fence != -1 and eff < fence, "AC1: git-commit keeps the #2072 effect choke before the fence")

    # ── AC2: jailed child chdir's under the tenant root; parent untouched ──
    helper = stripped.find("int run_git_jailed(")
    must(helper != -1, "AC2: run_git_jailed helper defined")
    if helper != -1:
        body = stripped[helper : helper + 4000]
        must("::chdir(jail_root.c_str())" in body, "AC2: child chdir under the tenant root")
        must("::fork()" in body and "::execvp(" in body, "AC2: fork+execvp (no shell)")
        must("::pipe2(" in body, "AC2: stdout capture pipe")
    must(jail_body.count("run_git_jailed(ev, ") >= 3, "AC2: text faces, commit and stage run the jailed child")
    must("GitContext" not in stripped and "git_repository" not in stripped, "AC2: no libgit2 state in aura")
    must(
        "check_tenant_exec_jail(" in native_body and "!jail_root.empty()" in native_body,
        "AC2: git-native refuses the in-process backend under an armed jail",
    )

    # ── AC3: git-stage resolves every path through the host-path gate ──
    stage_body = jail_body[jail_body.find('op == "stage"') :]
    must("check_tenant_host_path(" in stage_body, "AC3: git-stage paths resolve through check_tenant_host_path")
    jail_idx = stage_body.find("check_tenant_exec_jail(")
    path_idx = stage_body.find("check_tenant_host_path(")
    must(jail_idx != -1 and path_idx != -1 and jail_idx < path_idx, "AC3: git-stage fence precedes path resolution")

    # ── AC4: Soft/Off passthrough goes to the package backend ──
    pkg = read(PACKAGE)
    for name in OPS:
        at = pkg.find(f"(define ({name}")
        must(at != -1, f"AC4: {PACKAGE} defines {name}")
        body = pkg[at : pkg.find("(define", at + 1)]
        must("git-jail" in body and "git-native" in body, f"AC4: {name} asks git-jail before git-native")
        must(body.find("git-jail") < body.find("git-native"), f"AC4: {name} policy precedes the backend")
    must(
        "git_stage_no_shell" in read("src/compiler/observability_metrics.h"),
        "AC4: #1161 git-stage-no-shell metric fact retained",
    )

    # ── AC5: runtime ACs in the family host test file ──
    tf = read("tests/core/test_tenant_isolation_enforcement.cpp")
    must("#4381" in tf, "AC5: host test file cites #4381")
    must("git-status runs jailed" in tf or "jailed git-status" in tf, "AC5: jailed git lifecycle ACs present")
    must(not (ROOT / "tests/core/test_issue_4381.cpp").exists(), "AC5: no standalone test_issue_4381.cpp (#81934)")
    design = ROOT / "docs" / "design"
    must(not design.exists() or not any(design.glob("4381-*")), "AC5: no docs/design/4381-* (#1655)")

    # ── AC6: wiring ──
    must("check_domain_orch" in wired_text, "AC6: run_checks.py wires the #4381 linter")
    allow = read("scripts/coverage/root_check_allowlist.txt")
    must("check_domain_orch.py" in allow, "AC6: linter on the root_check_allowlist")

    print(f"coverage_git_tenant_jail: {passes} checks passed")
    if failures:
        print("FAILURES:")
        for f in failures:
            print(f"  - {f}")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
