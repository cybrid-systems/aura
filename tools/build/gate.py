"""Gate pipeline composition (#5246).

The ordered gate steps and the cmd_gate runner. Checks live in
tools/build/checks.py, soak/chaos in tools/build/chaos.py; the two
format/lint commands still live in build.py and are installed here
with set_commands() to avoid a circular import.
"""

from __future__ import annotations

import os
import subprocess
import sys
import tempfile
import time
from collections.abc import Callable

from tools.build.chaos import (
    cmd_chaos_pr_hard_fail_gate,
    cmd_chaos_release_blocker,
    cmd_soak_pr_short_coverage,
)
from tools.build.checks import (
    cmd_aot_env_linear_stamp,
    cmd_catch_silent_swallow,
    cmd_clean_code_metrics,
    cmd_cli_templates,
    cmd_dead_heap_push,
    cmd_docs,
    cmd_fixtures,
    cmd_legacy_test_inventory,
    cmd_new_test_files,
    cmd_primitive_surface,
    cmd_test_binding,
    cmd_test_registry,
    cmd_workflow_outputs,
)
from tools.build.core import (
    BUILD,
    COVERAGE_RUN_CHECKS,
    ROOT,
    B,
    N,
    _build_jobs,
    _env_flag,
    _git_changed_files,
    _ninja_build,
    fail,
    info,
    ok,
    run_with_stdin_variants,
)


def set_commands(*, lint, format_cmd) -> None:
    """Install the lint/format commands owned by build.py."""
    global _cmd_lint, _cmd_format
    _cmd_lint = lint
    _cmd_format = format_cmd


_cmd_lint = None
_cmd_format = None
_test_concurrent = None


def set_test_command(fn) -> None:
    global _test_concurrent
    _test_concurrent = fn


def _gate_parse_jobs() -> int:
    """Parallel workers for coverage checks (0 → run_checks default)."""
    if "--serial" in sys.argv[2:] or os.environ.get("AURA_GATE_SERIAL", "").strip() in (
        "1",
        "true",
        "yes",
    ):
        return 1
    argv = sys.argv[2:]
    for i, a in enumerate(argv):
        if a == "--jobs" and i + 1 < len(argv) and argv[i + 1].isdigit():
            return max(1, int(argv[i + 1]))
        if a.startswith("--jobs=") and a.split("=", 1)[1].isdigit():
            return max(1, int(a.split("=", 1)[1]))
    env = os.environ.get("AURA_GATE_JOBS", "").strip()
    if env.isdigit() and int(env) > 0:
        return int(env)
    return 0  # run_checks chooses min(16, nproc)


def _run_parallel_coverage_checks(*, changed: bool) -> int:
    """Drive scripts/coverage/run_checks.py (parallel + cascade-free)."""
    if not COVERAGE_RUN_CHECKS.is_file():
        fail(f"missing {COVERAGE_RUN_CHECKS}")
        return 1
    print(f"{B}═══ Coverage checks ({'changed' if changed else 'all'}, parallel) ═══{N}")
    # Cascade suppression is the default for gate: every check runs once.
    os.environ["AURA_COVERAGE_NO_CASCADE"] = "1"
    os.environ["AURA_LINT_SKIP_COVERAGE"] = "1"
    cmd = [sys.executable, str(COVERAGE_RUN_CHECKS)]
    cmd.append("--changed" if changed else "--all")
    jobs = _gate_parse_jobs()
    if jobs > 0:
        cmd.extend(["--jobs", str(jobs)])
    # Forward --base if present.
    argv = sys.argv[2:]
    for i, a in enumerate(argv):
        if a == "--base" and i + 1 < len(argv):
            cmd.extend(["--base", argv[i + 1]])
            break
        if a.startswith("--base="):
            cmd.append(a)
            break
    r = subprocess.run(cmd, cwd=ROOT)
    if r.returncode != 0:
        fail("coverage checks failed — see scripts/coverage/run_checks.py output above")
        return r.returncode
    ok("coverage checks clean")
    return 0


def _gate_run_issue_bin(target: str) -> int:
    """Ninja + run one issue binary from repo root (CI source-cite cwd)."""
    if not (BUILD / "build.ninja").is_file():
        info(f"changed: skip {target} (no ninja tree)")
        return 0
    print(f"{B}═══ Gate changed: {target} ═══{N}")
    jobs = _gate_parse_jobs() or _build_jobs()
    rc = _ninja_build([target], jobs=max(1, jobs))
    if rc:
        fail(f"ninja {target} failed")
        return rc
    bin_path = BUILD / target
    if not bin_path.is_file():
        fail(f"{target} binary not found")
        return 1
    env = os.environ.copy()
    # Match tests/python/run_bundle_tests.py — inherit hole is only
    # visible when the runner default AURA_SANDBOX=off is set.
    if not str(env.get("AURA_SANDBOX", "")).strip():
        env["AURA_SANDBOX"] = "off"
    env["AURA_IR_DIRTY_BATCH_ONLY"] = "0"
    r = subprocess.run([str(bin_path)], cwd=str(ROOT), env=env)
    if r.returncode != 0:
        fail(f"{target} rc={r.returncode}")
    return r.returncode


_GATE_SECRET_STORE: str | None = None
_GATE_XDG_RUNTIME: str | None = None

# Paths whose diff triggers the lightweight RelWithDebInfo ci-smoke (#6377).
_CI_SMOKE_PATH_PREFIXES = (
    "src/serve/",
    "src/offload/",
    "src/compiler/evaluator_gc",
    "src/compiler/evaluator_eval_flat",
    "src/compiler/aura_jit_runtime",
)


def _gate_runtime_env() -> dict[str, str]:
    """Hermetic env for runtime gate probes (mirrors _aura_test_env)."""
    global _GATE_SECRET_STORE, _GATE_XDG_RUNTIME
    if _GATE_SECRET_STORE is None:
        _GATE_SECRET_STORE = tempfile.mkdtemp(prefix="aura-gate-secrets-")
    if _GATE_XDG_RUNTIME is None:
        _GATE_XDG_RUNTIME = tempfile.mkdtemp(prefix="aura-gate-xdg-")
    env = os.environ.copy()
    env["AURA_BUILD_DIR"] = str(BUILD)
    env["AURA_SECRET_STORE"] = _GATE_SECRET_STORE
    env.setdefault("XDG_RUNTIME_DIR", _GATE_XDG_RUNTIME)
    env.setdefault("AURA_RUNTIME_DIR", str(ROOT))
    if not str(env.get("AURA_SANDBOX", "")).strip():
        env["AURA_SANDBOX"] = "off"
    if not str(env.get("AURA_PIPELINE_STRICT", "")).strip():
        env["AURA_PIPELINE_STRICT"] = "0"
    env["AURA_IR_DIRTY_BATCH_ONLY"] = "0"
    return env


def _gate_stdin_variant_checks() -> int:
    """Run scheduler/offload tests under the three CI stdin shapes (#6377)."""
    if not (BUILD / "CMakeCache.txt").is_file():
        info("stdin variants: no build tree (static gate) — skipped")
        return 0
    print(f"{B}═══ stdin variants: scheduler/offload tests ═══{N}")
    env = _gate_runtime_env()
    jobs = _gate_parse_jobs() or _build_jobs()
    park_bin = BUILD / "test_park_handoff_memory_order"
    if (BUILD / "build.ninja").is_file():
        rc = _ninja_build(["test_park_handoff_memory_order"], jobs=max(1, jobs))
        if rc:
            fail("ninja test_park_handoff_memory_order failed")
            return rc
    if not park_bin.is_file():
        fail(f"missing {park_bin} in a configured tree")
        return 1
    rc = run_with_stdin_variants([str(park_bin)], env=env, timeout_s=180, cwd=ROOT)
    if rc:
        fail(f"stdin variants: test_park_handoff_memory_order failed (rc={rc})")
        return rc
    ok("stdin variants: test_park_handoff_memory_order (3/3)")
    ext_test = ROOT / "tests" / "python" / "process" / "test_ext_offload.py"
    rc = run_with_stdin_variants([sys.executable, str(ext_test)], env=env, timeout_s=300, cwd=ROOT)
    if rc:
        fail(f"stdin variants: test_ext_offload.py failed (rc={rc})")
        return rc
    ok("stdin variants: test_ext_offload.py (3/3)")
    return 0


def _gate_ci_smoke_changed() -> int:
    """Trigger the changed-aware RelWithDebInfo smoke when core paths change."""
    changed = [p for p in _git_changed_files() if any(p.startswith(prefix) for prefix in _CI_SMOKE_PATH_PREFIXES)]
    if not changed:
        info("ci-smoke: no core scheduler/GC/JIT diff — skipped")
        return 0
    if not (BUILD / "CMakeCache.txt").is_file():
        info("ci-smoke: no build tree (static gate) — skipped")
        return 0
    print(f"{B}═══ ci-smoke ({len(changed)} core path(s) changed) ═══{N}")
    for path in changed[:10]:
        info(f"changed: {path}")
    if len(changed) > 10:
        info(f"... {len(changed) - 10} more")
    r = subprocess.run([sys.executable, str(ROOT / "build.py"), "ci-smoke"], cwd=ROOT)
    if r.returncode != 0:
        fail("ci-smoke failed")
        return r.returncode
    ok("ci-smoke clean")
    return 0


def _gate_changed_runtime_suites() -> int:
    """Run the slow CI leaves that gate --changed would otherwise skip.

    ci/concurrent and ci/issues are wave-only. Local Debug often misses
    RelWithDebInfo unused-result / AURA_SANDBOX=off isolate / source-cite
    wraps. Compile+run the touched leaf here so those cannot land blind.
    """
    changed = _git_changed_files()
    rc = 0
    if any(p == "tests/serve/test_concurrent.cpp" or p.startswith("src/serve/") for p in changed):
        if not (BUILD / "build.ninja").is_file():
            info("changed serve: skip test_concurrent (no ninja tree)")
        else:
            print(f"{B}═══ Gate changed: test_concurrent (serve/fiber surface) ═══{N}")
            jobs = _gate_parse_jobs() or _build_jobs()
            nrc = _ninja_build(["test_concurrent"], jobs=max(1, jobs))
            if nrc:
                fail("ninja test_concurrent failed")
                return nrc
            rc = _test_concurrent() or rc
    densify_hit = any(
        p
        in (
            "tests/core/test_moving_densify_fail_closed.cpp",
            "tests/core/test_densify_pin_batch.cpp",
            "src/core/arena.ixx",
            "src/core/densify_consistency_report.h",
        )
        for p in changed
    )
    if densify_hit:
        rc = _gate_run_issue_bin("test_densify_pin_batch") or rc
    # Do not ninja-run test_orch_agent_batch here: leftover isolate
    # members (apply-mutex join, schedule-gate SIGSEGV) flake the
    # 12-member binary. #3179 ACs are covered by densify-style
    # AURA_SANDBOX=off runs of that member in ci/issues.
    return rc


def _cmd_memory_regression_gate() -> int:
    """Issue #5760: run the PROCESS_GATE = "memory" process themes.

    The live-heap / RSS probes (evo-trial #5662, fiber reclaim #5754, tick
    leak #5668) lived only in the process tier, which the gate never ran:
    the #5662 window regressed to ~965 B/trial behind a green gate. They
    need the aura binary, so like the chaos runtime profiles they run when
    the tree is configured and are skipped only in a static (unconfigured)
    checkout.
    """
    print(f"{B}═══ Memory regression probes (process themes with PROCESS_GATE = memory, #5760) ═══{N}")
    aura_bin = BUILD / "aura"
    if not aura_bin.is_file():
        if not (BUILD / "CMakeCache.txt").is_file():
            info("memory probes: no build tree (static gate) — skipped")
            return 0
        fail(f"memory probes: {aura_bin} missing in a configured tree; build it first")
        return 1
    env = os.environ.copy()
    # Three short themes; at most three at once keeps the peak-RSS probes
    # off each other's cores without serialising the whole step.
    jobs = env.get("AURA_TEST_JOBS", "").strip()
    env["AURA_TEST_JOBS"] = str(min(3, int(jobs))) if jobs.isdigit() and int(jobs) > 0 else "3"
    runner = ROOT / "tests" / "python" / "run.py"
    r = subprocess.run([sys.executable, str(runner), "process", "--gate", "memory"], cwd=ROOT, env=env)
    if r.returncode != 0:
        fail("memory probes failed — a live-heap / RSS regression (see the theme output above)")
        return r.returncode
    ok("memory probes clean")
    return 0


def _cmd_subset_c_gate() -> int:
    """Issue #5764: the no-runtime C subset theme under both gcc and clang.

    The generated .c must build with -Wall -Wextra -Werror under either
    compiler (clang alone flags unused static inline helpers), so the
    PROCESS_GATE = "subset-c" themes run once per compiler on PATH.
    """
    import shutil

    print(f"{B}═══ No-runtime C subset under gcc and clang (process themes with PROCESS_GATE = subset-c, #5764) ═══{N}")
    if not (BUILD / "aura").is_file():
        if not (BUILD / "CMakeCache.txt").is_file():
            info("subset-c: no build tree (static gate) — skipped")
            return 0
        fail(f"subset-c: {BUILD / 'aura'} missing in a configured tree; build it first")
        return 1
    compilers = [cc for cc in ("gcc", "clang") if shutil.which(cc)]
    if not compilers:
        info("subset-c: no C compiler on PATH — skipped")
        return 0
    runner = ROOT / "tests" / "python" / "run.py"
    for cc in compilers:
        env = os.environ.copy()
        env["CC"] = cc
        r = subprocess.run([sys.executable, str(runner), "process", "--gate", "subset-c"], cwd=ROOT, env=env)
        if r.returncode != 0:
            fail(f"subset-c themes failed with CC={cc}")
            return r.returncode
    ok(f"subset-c themes clean with CC={' and CC='.join(compilers)}")
    return 0


def _cmd_cmake_no_llvm_configure() -> int:
    """Issue #5343: a configure without LLVM must succeed.

    LLVM is an optional JIT dependency; when it is absent the full-JIT
    issue tests are excluded from the default build (cmake/AuraTest.cmake).
    This pins the configure-time contract so a link helper cannot regress
    to FATAL_ERROR on a machine without LLVM.
    """
    import shutil
    import tempfile

    cmake = shutil.which("cmake")
    if not cmake or not shutil.which("ninja"):
        info("cmake-no-llvm: cmake/ninja not on PATH — skipped")
        return 0
    with tempfile.TemporaryDirectory(prefix="aura-nollvm-") as tmp:
        try:
            proc = subprocess.run(
                [
                    cmake,
                    "-S",
                    str(ROOT),
                    "-B",
                    tmp,
                    "-G",
                    "Ninja",
                    "-DCMAKE_BUILD_TYPE=Release",
                    "-DCMAKE_DISABLE_FIND_PACKAGE_LLVM=ON",
                ],
                capture_output=True,
                text=True,
                timeout=300,
                cwd=str(ROOT),
            )
        except (OSError, subprocess.SubprocessError) as exc:
            fail(f"cmake-no-llvm: configure could not run: {exc}")
            return 1
        out = (proc.stdout or "") + (proc.stderr or "")
        if proc.returncode != 0:
            fail("cmake-no-llvm: configure failed without LLVM (#5343)")
            print(out[-4000:])
            return 1
        if "full-JIT test excluded from the default build" not in out:
            fail("cmake-no-llvm: configure did not report the full-JIT skip (#5343)")
            print(out[-4000:])
            return 1
    ok("cmake-no-llvm: no-LLVM configure clean (#5343)")
    return 0


def _gate_steps(*, fix: bool, changed: bool, scripts_only: bool) -> list[tuple[str, Callable[[], int]]]:
    """Ordered gate pipeline: (label, callable); a non-zero return aborts.

    Issue #5246: this replaces the historical ~60-call hand-wired `or` chain.
    Coverage is a single step — scripts/coverage/run_checks.py owns the whole
    check_*.py set (parallel, cascade-free) plus the per-check argv that used
    to be spelled out here as ~40 separate 'or cmd_*_coverage()' calls.
    """
    check = not fix
    steps: list[tuple[str, Callable[[], int]]] = [
        ("docs", lambda: cmd_docs(check=check)),
        ("cli-templates", lambda: cmd_cli_templates(check=check)),
        ("lint", _cmd_lint),
    ]
    if not scripts_only:
        steps.append(("format", _cmd_format))
    steps.extend(
        [
            ("fixtures", cmd_fixtures),
            ("primitive-surface", cmd_primitive_surface),
            ("test-registry", cmd_test_registry),
            ("test-binding", cmd_test_binding),
            ("new-test-files", cmd_new_test_files),
            ("clean-code-metrics", cmd_clean_code_metrics),
            ("dead-heap-push", cmd_dead_heap_push),
            ("catch-silent-swallow", cmd_catch_silent_swallow),
            ("workflow-outputs", cmd_workflow_outputs),
            ("aot-env-linear-stamp", cmd_aot_env_linear_stamp),
            ("legacy-test-inventory", cmd_legacy_test_inventory),
            ("cmake-no-llvm", _cmd_cmake_no_llvm_configure),
            ("soak-pr-short-3387", cmd_soak_pr_short_coverage),
            ("coverage", lambda: _run_parallel_coverage_checks(changed=changed)),
        ]
    )
    return steps


def cmd_gate():
    """Fast static checks for CI / pre-push.

    Core: docs + ruff + clang-format + fixtures + surface audits.
    Coverage: scripts/coverage/run_checks.py — parallel custom check_*.py
    plus declarative manifests (runner.py). See tests/COVERAGE.md.

    Flags:
      --fix          auto-regen docs/registry/inventory; lint/format fix
      --scripts-only  skip clang-format
      --changed       only coverage/format for git-diff paths (pre-push)
      --serial        coverage jobs=1
      --jobs N        coverage parallel workers
      --full          force full coverage + chaos runtime even with --changed
                      (or AURA_GATE_FULL=1)

    Issue #1572/#1573/#1668/#1669/#1931/#1957/#1966/#2057/#2168 lineage
    preserved; execution order lives in the _gate_steps table (Issue #5246).
    """
    fix = "--fix" in sys.argv[2:]
    scripts_only = "--scripts-only" in sys.argv[2:] or _env_flag("AURA_GATE_SCRIPTS_ONLY")
    changed = "--changed" in sys.argv[2:] or _env_flag("AURA_GATE_CHANGED")
    full = "--full" in sys.argv[2:] or _env_flag("AURA_GATE_FULL")
    if full:
        changed = False

    mode = "fix" if fix else "check"
    if scripts_only:
        mode += "+scripts-only"
    if changed:
        mode += "+changed"
    if full:
        mode += "+full"
    print(f"{B}═══ Gate ({mode}) ═══{N}")

    os.environ["AURA_LINT_SKIP_COVERAGE"] = "1"
    os.environ["AURA_COVERAGE_NO_CASCADE"] = "1"
    if changed:
        os.environ["AURA_FORMAT_CHANGED"] = "1"

    t_gate = time.time()
    if scripts_only:
        info("scripts-only: skipping clang-format (cross-platform gate)")
    for label, step in _gate_steps(fix=fix, changed=changed, scripts_only=scripts_only):
        rc = step()
        if rc:
            fail(f"gate step failed: {label}")
            return rc

    if not scripts_only:
        rc = _gate_stdin_variant_checks()
        if rc:
            return rc
        rc = _gate_ci_smoke_changed()
        if rc:
            return rc

    # Chaos runtime profiles (need cmake tree / binary). Static coverage for
    # these issues already ran via run_checks. On --changed pre-push, skip the
    # multi-second runtime profiles unless --full.
    if changed and not full:
        info("changed mode: skipping chaos runtime profiles (static coverage already ran)")
    else:
        rc = (
            cmd_chaos_release_blocker()
            or cmd_chaos_pr_hard_fail_gate()
            or _cmd_memory_regression_gate()
            or _cmd_subset_c_gate()
        )
        if rc:
            return rc

    # Issue #3567: ci/concurrent is a stress-wave suite (~16s, x86 SIGSEGV).
    # Agents that only run gate --changed + unit never see it. When the
    # serve/fiber surface changes and a ninja tree exists, compile+run here.
    if changed and not scripts_only:
        rc = _gate_changed_runtime_suites()
        if rc:
            return rc

    ok(f"gate clean in {time.time() - t_gate:.1f}s ({mode})")
    return 0
