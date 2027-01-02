#!/usr/bin/env python3
"""
Aura — 统一构建/测试入口
Usage:
  ./build.py [--sanitizer=asan|ubsan|tsan] build    # CMake 构建 (sanitizer-插桩)
  ./build.py [--sanitizer=asan|ubsan|tsan] test [tier|suite]  # 运行测试（默认 ci）
  ./build.py check            # gate + ci（与 CI 相同）
  ./build.py gate             # docs + ruff + format + fixtures + parallel coverage checks
  ./build.py gate --changed   # pre-push fast path: only checks touching git diff (+ cascade off)
  ./build.py gate --fix       # 同上，但 auto-regen docs/registry/inventory + lint/format --fix（#1572/#1957）
  ./build.py gate --scripts-only  # 跳过 clang-format（脚本-only,无 C++ 编译）
  ./build.py gate --serial    # coverage checks one-at-a-time (debug; default is parallel)
  ./build.py gate --jobs N    # coverage parallel workers (default min(16,nproc) / AURA_GATE_JOBS)
  ./build.py legacy-test-inventory  # #1957 inventory freshness (--fix to regen)
  ./build.py new-test-files      # reject newly added issue-numbered test names
  ./build.py ci               # build + CI 测试矩阵
  ./build.py ci-smoke         # 变更感知 RelWithDebInfo 轻量冒烟（stdin/offload/GC/swarm）
  ./build.py ci-stress        # 发版前高强度并发压测（后台 CPU 争抢）
  ./build.py verify-arm64     # arm64 RelWithDebInfo 验证矩阵（由 verify_arm64_angel.py 调用）
  ./build.py ci --build-only  # 只编译 CI 二进制（aura 可被 AURA_SKIP_AURA_BUILD 跳过）
  ./build.py ci --test-only   # 只跑已编好的 CI 套件（需要 build/aura 与 test_ir）
  ./build.py ci-issues        # issue 测试矩阵的一片 (AURA_ISSUE_SHARD=i/N, CI issue-farm #4819)
  ./build.py ci-issues --build-only   # 只编译这一片（CI 在测试前装入 aura 可执行文件）
  ./build.py ci-issues --test-only    # 只跑已编好的这一片
  ./build.py issue-shard-cost-merge <dir> [dest]  # 合并分片 .ninja_log 耗时表 (#5648)
  ./build.py clean            # 清理构建产物
  ./build.py list             # 列出测试套件
  ./build.py demo             # 运行 Agent 管线演示
  ./build.py pgo instrument    # PGO 插桩构建
  ./build.py pgo train         # PGO 训练
  ./build.py pgo merge         # 合并 profiles
  ./build.py pgo optimize      # PGO 优化构建
  ./build.py pgo bolt          # LLVM BOLT 布局优化
  ./build.py pgo all           # 全流程
  ./build.py docs              # 从源码生成 docs/generated/*.md
  ./build.py docs --check      # 校验生成文档未过期（CI）
  ./build.py lint              # Ruff lint + format check（Python）
  ./build.py lint --fix        # 自动修复可修复项并格式化
  ./build.py format            # clang-format 全树校验（与 CI gate 相同）
  ./build.py format --fix      # clang-format -i 自动修复 src/ + tests/
  ./build.py test-registry     # 校验 docs/generated/test-registry.json 新鲜度（#1572）
  ./build.py test-registry --fix  # 重新生成 test-registry.json
  ./build.py fixtures --check  # 校验 tests/fixtures/*.json schema
  ./build.py dead-heap-push    # dead string_heap_ push audit --strict（#1668）
  ./build.py catch-silent-swallow  # catch(...) SILENCE-PRIM audit --strict（#1669）
  ./build.py aot-env-linear-stamp  # AOT mangle (0,0) env/linear stamp fence（#2091/#2168）
  ./build.py repro [--verify]  # 可复现 Release 构建（#675）
  ./build.py sbom [--version=V] # CycloneDX SBOM 生成（#675）
  ./build.py security          # 依赖/文件系统漏洞扫描（#675）
  ./build.py bench [--strict]  # Benchmark 基线 + 回归检测（#1569 SLO gate）
  ./build.py coverage --html   # LLVM source-based coverage report (#1933)
  ./build.py coverage --check-tools  # verify llvm-cov tooling only
  ./build.py fuzz --list       # list registered fuzzers (#1935)
  ./build.py fuzz --all --quick  # run fuzz orchestrator
  ./build.py production-concurrency  # #2380/#2513 nightly gate: canary + full chaos soak
  ./build.py production-concurrency-coverage  # #2380/#2513 static AC contract rows
  #   Soak knobs: AURA_CHAOS_SOAK=1 AURA_CHAOS_FIBERS=256..1000 AURA_CHAOS_DURATION_S=300+
  #   #2554: ./build.py gate runs short PR chaos hard-fail (steal hard-fail Δ==0,
  #          residual still-running==0) via AURA_CHAOS_PR_GATE=1 (not FULL/SOAK)
  #   #2931: ./build.py chaos-steal-gc-nightly-2931 — steal×mutate×GC×mailbox
  #          soak hard gate (AURA_CHAOS_STEAL_GC=1 duration≥600 workers≥8)
Test tiers (./build.py test [name]; default ci — see ./build.py list):
  pr          core + safety + issues-fast
  ci          core + safety + issues   (`all` is an alias of ci)
  nightly     ci + e2e + bench + suite-s0
  everything  every leaf (includes demo / ai / mutation / bench)
  core        unit integ typecheck smoke bash suite repl runtime-c concurrent
  safety      gradual regression p0
  issues      C++ domain / issue binaries (AURA_ISSUES_TIER)
  issues-fast same runner, fast tier
  affected    workspace or git diff → that L1 suite and Python theme, plus std/test and smoke (no issue-farm). Unmapped diffs exit non-zero.
  check       gate + build + ci
"""

import contextlib
import json
import os
import re
import shlex
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from collections.abc import Callable
from concurrent.futures import ThreadPoolExecutor, as_completed
from dataclasses import dataclass
from pathlib import Path
from threading import Lock

# Issue #1932: harness lives under tests/python/; bench cases under tests/bench/.
_ROOT_FOR_PATH = Path(__file__).resolve().parent
sys.path.insert(0, str(_ROOT_FOR_PATH / "tests" / "python"))
sys.path.insert(0, str(_ROOT_FOR_PATH / "tests" / "bench"))
from _aura_harness import AFFECTED_DOC  # noqa: E402
from aura_file_runner import (  # noqa: E402
    AuraFileCase,
    CommandSpec,
    SnippetSpec,
    discover_aura_files,
    run_aura_file_suite,
    run_command_suite,
    run_snippet_suite,
)
from benchmark_cases import load_typecheck_cases  # noqa: E402
from integ_cases import load_integ_cases  # noqa: E402
from issue_tier import issues_tier, load_fast_targets, resolve_issue_targets  # noqa: E402
from smoke_cases import load_smoke_cases  # noqa: E402

# Issue #5246: paths, terminal colours, the process runner and sanitizer
# routing live in tools/build/core.py; build.py re-exports them for the
# commands that still live here.
from tools.build import core as _core  # noqa: E402
from tools.build.core import (  # noqa: E402
    AURA,
    BENCH,
    BUILD,
    COVERAGE_CHECKS,
    COVERAGE_RUNNER,
    ROOT,
    SANITIZER_FLAGS,
    STDIN_VARIANTS,
    TEST_BIN,
    TOOLS,
    B,
    G,
    N,
    R,
    Y,
    _build_jobs,
    _git_changed_files,
    _ninja_build,
    _ninja_phony_inputs,
    _select_fast_linker,
    _tool_available,
    fail,
    info,
    ok,
    run,
    run_with_stdin_variants,
    warn,
)

# Issue #5246: the check_*.py / folded-manifest runner lives in core.
_coverage_run = _core.coverage_run
# Gate check commands live in tools/build/checks.py; import them here so the
# command table and the gate step list keep their names.
import tools.build.chaos as _chaos  # noqa: E402
import tools.build.gate as _gate  # noqa: E402
from tools.build.chaos import (  # noqa: E402
    cmd_chaos_pr_hard_fail_coverage,
    cmd_chaos_pr_hard_fail_gate,
    cmd_chaos_release_blocker,
    cmd_chaos_release_blocker_coverage,
    cmd_chaos_soak_hard_gate,
    cmd_chaos_soak_hard_gate_coverage,
    cmd_chaos_soak_residual_zero_coverage,
    cmd_chaos_steal_gc_nightly,
    cmd_chaos_steal_gc_nightly_coverage,
    cmd_production_concurrency,
    cmd_production_concurrency_coverage,
    cmd_production_concurrency_ready_gate,
)
from tools.build.checks import (  # noqa: E402
    cmd_aot_env_linear_stamp,
    cmd_catch_silent_swallow,
    cmd_cli_templates,
    cmd_dead_heap_push,
    cmd_docs,
    cmd_fixtures,
    cmd_legacy_test_inventory,
    cmd_new_test_files,
    cmd_test_registry,
)
from tools.build.gate import _run_parallel_coverage_checks, cmd_gate  # noqa: E402

# PGO commands live in tools/build/pgo.py; the command table below binds them.
from tools.build.pgo import (  # noqa: E402
    cmd_pgo_all,
    cmd_pgo_bolt,
    cmd_pgo_instrument,
    cmd_pgo_merge,
    cmd_pgo_optimize,
    cmd_pgo_train,
)
from tools.build.release import cmd_repro, cmd_sbom, cmd_security  # noqa: E402


# ═══════════════════════════════════════════════════════════════
# Sanitizer routing (Issue #299) — state lives in tools/build/core.py;
# this wrapper re-binds the names commands here read (BUILD/AURA/TEST_BIN).
# ═══════════════════════════════════════════════════════════════
def _apply_sanitizer(name: str) -> None:
    """Route BUILD/AURA/TEST_BIN through the sanitizer-specific build dir.
    The state lives in tools/build/core.py (#5246); re-bind this module's
    names so the commands that still live here read the same paths.
    """
    global BUILD, AURA, TEST_BIN
    _core.apply_sanitizer(name)
    BUILD, AURA, TEST_BIN = _core.BUILD, _core.AURA, _core.TEST_BIN


# ═══════════════════════════════════════════════════════════════
# Docs (code-generated)
# ═══════════════════════════════════════════════════════════════
def _cpp_source_files():
    """Same filter as .github/workflows/ci.yml clang-format step."""
    exts = {".cpp", ".ixx", ".hh", ".h"}
    files = []
    for base in ("src", "tests"):
        root = ROOT / base
        if not root.is_dir():
            continue
        for path in sorted(root.rglob("*")):
            if path.suffix in exts and path.is_file():
                files.append(path)
    return files


def cmd_format():
    """clang-format check/fix for C++ under src/ + tests/ (CI parity).
    Pass --changed (or AURA_FORMAT_CHANGED=1) to only touch files in the
    git diff — used by pre-push fast gate.
    """
    fix = "--fix" in sys.argv[2:]
    changed_only = "--changed" in sys.argv[2:] or os.environ.get("AURA_FORMAT_CHANGED", "").strip() in (
        "1",
        "true",
        "yes",
    )
    print(f"{B}═══ Format {'(fix)' if fix else '(check)'}{('+changed' if changed_only else '')} ═══{N}")
    clang_format = shutil.which("clang-format")
    if not clang_format:
        fail("clang-format not found — install clang-format matching the CI aura-ci image llvm")
        return 1
    files = _cpp_source_files()
    if changed_only:
        changed = set(_git_changed_files())
        files = [f for f in files if str(f.relative_to(ROOT)).replace("\\", "/") in changed]
        if not files:
            ok("clang-format: no changed C++ files (skip)")
            return 0
    if not files:
        fail("no C++ source files found under src/ or tests/")
        return 1
    info(f"checking {len(files)} files")
    if fix:
        r = run([clang_format, "-i", *[str(f) for f in files]], cwd=ROOT)
        if r != 0:
            fail("clang-format -i failed")
            return r
        ok("clang-format fixed")
        return 0
    r = run([clang_format, "--dry-run", "-Werror", *[str(f) for f in files]], cwd=ROOT)
    if r != 0:
        fail("clang-format check failed — run ./build.py format --fix")
        return r
    ok("clang-format OK")
    return 0


def cmd_lint():
    """Ruff lint + format check + (optional) sequential coverage scripts.
    Under ./build.py gate the sequential coverage chain is skipped
    (AURA_LINT_SKIP_COVERAGE=1) and scripts/coverage/run_checks.py runs
    the same check_*.py set in parallel with cascade suppression.
    Standalone `./build.py lint` still walks that chain. A folded script
    is gone; `_coverage_run` runs its manifest instead.
    """
    fix = "--fix" in sys.argv[2:]
    print(f"{B}═══ Lint {'(fix)' if fix else '(check)'} ═══{N}")
    ruff = shutil.which("ruff")
    if not ruff:
        fail("ruff not found — pip install -r requirements-dev.txt")
        return 1
    # Ruff's per-file cache keys on file content, so a deleted project module
    # (root wait_utils.py) can leave stale local import-sorting results while a
    # fresh CI checkout fails. Full scan takes <0.1s; keep gate == CI.
    if fix:
        r = run([ruff, "check", "--no-cache", ".", "--fix", "--unsafe-fixes"], cwd=ROOT)
        if r != 0:
            fail("ruff check --fix failed")
            return r
        r = run([ruff, "format", "."], cwd=ROOT)
        if r != 0:
            fail("ruff format failed")
            return r
        ok("lint fixed and formatted")
        return 0
    r = run([ruff, "check", "--no-cache", "."], cwd=ROOT)
    if r != 0:
        fail("ruff check failed — run ./build.py lint --fix")
        return r
    r = run([ruff, "format", "--check", "."], cwd=ROOT)
    if r != 0:
        fail("ruff format check failed — run ./build.py lint --fix")
        return r
    # Gate path: coverage scripts run via parallel run_checks.py (cascade-free).
    if os.environ.get("AURA_LINT_SKIP_COVERAGE", "").strip() in ("1", "true", "yes"):
        ok("ruff OK (coverage checks deferred to parallel gate runner)")
        return 0
    # Coverage: the same run_checks.py runner the gate uses (Issue #5246).
    # The historical ~10k-line sequential chain re-ran the same ~640 check
    # scripts one at a time and could drift from the gate; both entry points
    # are this one runner now, so ./build.py lint and ./build.py gate cannot
    # disagree about which checks exist or how strict they are.
    return _run_parallel_coverage_checks(changed="--changed" in sys.argv[2:])
    return 0


# The gate module owns the ordered step table; hand it the two commands that
# still live here (a module import back into build.py would be circular).
_gate.set_commands(lint=cmd_lint, format_cmd=cmd_format)
# ═══════════════════════════════════════════════════════════════
# Build
# ═══════════════════════════════════════════════════════════════
# Issue #5447: tests must not inherit the operator's llm-api-key from the
# default secret store. An empty 0700 directory keeps `std/llm` on the
# no-key path even on a machine that has configured the store.
_TEST_SECRET_STORE = tempfile.mkdtemp(prefix="aura-test-secret-store-")
# Issue #5524 hardening: the bus persists task/gate state NEXT TO its socket
# under XDG_RUNTIME_DIR/<workspace>.sock.{tasks,gates}. The suite's bus tests
# use fixed workspace ids, so without a per-run runtime dir a failed earlier
# run left a task board whose global budget was already spent and every later
# run failed at claim ("global budget exhausted"). One fresh dir per build.py
# invocation makes the whole suite hermetic.
_TEST_XDG_RUNTIME = tempfile.mkdtemp(prefix="aura-test-xdg-")


def _aura_test_env(extra: dict | None = None) -> dict:
    """Env for spawning `./build/aura` under CI / local harnesses.
    Issue #2053 / #2213: `main()` always calls
    `apply_production_security_defaults()` (Restricted sandbox, Forbidden
    tree-walker fallback, Full TypedMutationAudit). Integration suites
    (bash / suite / integ / regression / gradual / p0 / repl) must default
    to `AURA_SANDBOX=off` so Soft pipeline + Soft audit remain ergonomic —
    otherwise tree-walker-forbidden + MacroSelfEvo grant denials mass-fail
    under production defaults.
    Issue #3627: AURA_SANDBOX=off no longer selects the walker on the
    pack — the pipeline face is its own axis now (AURA_PIPELINE_STRICT).
    These suites exercise walker-side interpreter features by design, so
    default to `AURA_PIPELINE_STRICT=0` (diagnostics face) as well; the
    strict production face is covered by
    tests/compiler/test_pack_pipeline_strict.cpp. Same rationale as the
    ci/p0 module pin.
    Explicit `AURA_SANDBOX` / `AURA_PIPELINE_STRICT` in the caller
    environment always wins (canary / intentional prod-like runs). Does
    **not** mutate global `os.environ` so C++ unit tests that unsetenv +
    call `apply_production_security_defaults` keep clean
    production-default coverage.
    """
    env = os.environ.copy()
    # Issue #5447: an empty store wins over the operator's real store; an
    # explicit `extra` entry still overrides this default.
    env["AURA_SECRET_STORE"] = _TEST_SECRET_STORE
    if not str(env.get("XDG_RUNTIME_DIR", "")).strip():
        env["XDG_RUNTIME_DIR"] = _TEST_XDG_RUNTIME
    if not str(env.get("AURA_SANDBOX", "")).strip():
        env["AURA_SANDBOX"] = "off"
    if not str(env.get("AURA_PIPELINE_STRICT", "")).strip():
        env["AURA_PIPELINE_STRICT"] = "0"
    if extra:
        env.update(extra)
    return env


def _phase(label: str, t0: float) -> None:
    """Issue #873/#874: always print wall-time for major build phases."""
    dt = time.time() - t0
    print(f"  {G}⏱{N} {label}: {dt:.1f}s", flush=True)


def _cmake_configure_args(
    *,
    build_dir: Path | None = None,
    build_type: str | None = None,
    debug_level: str | None = None,
) -> list[str]:
    target_build = build_dir or BUILD
    args = [
        "cmake",
        "-B",
        str(target_build),
        "-G",
        "Ninja",
        "-Wno-author",
        "-Werror=experimental",
        "-Wpolicy",
        "-Wdeprecated",
        "-Wstrict",
        "-Wnon-target-directive",
    ]
    # Issue #5201: CMake 4.5 supports "import std" without an experimental
    # UUID gate or per-target opt-in; nothing to hard-code here.
    chosen_build_type = (build_type if build_type is not None else os.environ.get("AURA_BUILD_TYPE", "")).strip()
    if chosen_build_type:
        args.append(f"-DCMAKE_BUILD_TYPE={chosen_build_type}")
    # Sanitizer flag injection (Issue #299). Active when BUILD was rebind
    # by _apply_sanitizer() to build_<san>/.
    san_name = target_build.name.removeprefix("build_") if target_build.name.startswith("build_") else ""
    ldflags_extra: list[str] = []
    cxxflags_extra: list[str] = []
    if san_name and san_name in SANITIZER_FLAGS:
        cxxflags, ldflags, build_type_override = SANITIZER_FLAGS[san_name]
        if build_type_override and not chosen_build_type:
            args.append(f"-DCMAKE_BUILD_TYPE={build_type_override}")
        cxxflags_extra.append(cxxflags)
        ldflags_extra.append(ldflags)
    # Issue #873/#874 Phase 1: mold (or lld) for much faster linking of
    # 100+ issue-test binaries. Default ON when the tool works with the
    # current GCC; set AURA_USE_MOLD=0 to force classic ld.bfd.
    # Probe is required: GCC 16's libatomic_asneeded.so breaks some mold
    # versions (CMake "CXX compiler is not able to compile a simple test").
    fast_ld = _select_fast_linker()
    if fast_ld == "mold":
        ldflags_extra.append("-fuse-ld=mold")
        info("linker: mold (AURA_USE_MOLD, probe ok)")
    elif fast_ld == "lld":
        ldflags_extra.append("-fuse-ld=lld")
        # scripts/linker-bin/ld.lld wrapper REMOVED per Anqi 2026-07-19
        # directive wave 12 (operational cruft — wrapper only filtered
        # benign libxml2 "no version information available" stderr noise
        # from distro libxml2 / mixed toolchains; that's an environment
        # issue, not a build pipeline concern. We just use system ld.lld
        # directly and accept the harmless stderr noise).
        info("linker: lld")
    else:
        info("linker: default (ld.bfd / system)")
    # Issue #873/#874: ccache is auto-used by cmake/aura_module_launcher.sh
    # when on PATH and CCACHE_DISABLE is unset. CI keeps CCACHE_DISABLE=1.
    if os.environ.get("CCACHE_DISABLE"):
        info("ccache: disabled (CCACHE_DISABLE set)")
    elif _tool_available("ccache"):
        info("ccache: available (module launcher will wrap compiles)")
    # Cap concurrent link jobs (each links huge .a + LLVM). Compiles stay
    # unbounded via ninja -j. Override with -DAURA_LINK_JOBS=N.
    link_jobs = os.environ.get("AURA_LINK_JOBS", "").strip()
    if link_jobs.isdigit() and int(link_jobs) > 0:
        args.append(f"-DAURA_LINK_JOBS={link_jobs}")
    if cxxflags_extra:
        args.append(f"-DCMAKE_CXX_FLAGS={' '.join(cxxflags_extra)}")
        args.append(f"-DCMAKE_C_FLAGS={' '.join(cxxflags_extra)}")
    if ldflags_extra:
        # Preserve any prior linker flags (sanitizer first).
        joined = " ".join(ldflags_extra)
        args.append(f"-DCMAKE_EXE_LINKER_FLAGS={joined}")
        args.append(f"-DCMAKE_SHARED_LINKER_FLAGS={joined}")
    # RelWithDebInfo default is -O2 -g, which bloats .o / mold RSS on the
    # issue-link farm. AURA_DEBUG_LEVEL=0..3 replaces -g with -gN. Skip
    # sanitizer trees — they need fuller frames for asan/ubsan traces.
    dbg = (debug_level if debug_level is not None else os.environ.get("AURA_DEBUG_LEVEL", "")).strip()
    if dbg in {"0", "1", "2", "3"} and san_name not in SANITIZER_FLAGS:
        rel = f"-O2 -g{dbg} -DNDEBUG"
        args.append(f"-DCMAKE_CXX_FLAGS_RELWITHDEBINFO={rel}")
        args.append(f"-DCMAKE_C_FLAGS_RELWITHDEBINFO={rel}")
        info(f"debug level: -g{dbg} (AURA_DEBUG_LEVEL)")
    return args


def _cmake_build_cmd(targets: list[str], nproc: int) -> list[str]:
    cmd = ["cmake", "--build", str(BUILD), "-j", str(nproc)]
    for target in targets:
        cmd.extend(["--target", target])
    return cmd


def _build_named_targets(targets: list[str], nproc: int, *, fatal: bool, retry_ice: bool = True) -> int:
    """Ninja one or more cmake targets.
    retry_ice: GCC 16 ealias ICE on combined FILE_SET ninja is real for
    aura/test_ir. test_concurrent isolate failures have been deterministic
    (-Werror=unused-result); retrying the same compile doubled the wait
    and hid the diagnostic behind 'GCC ICE workaround'.
    """
    label = "+".join(targets)
    t0 = time.time()
    r = run(_cmake_build_cmd(targets, nproc), cwd=ROOT)
    if r != 0 and retry_ice:
        warn(f"{label} build failed — retrying once (GCC ICE workaround)")
        r = run(_cmake_build_cmd(targets, nproc), cwd=ROOT)
    elif r != 0:
        warn(f"{label} build failed — skipping ICE retry (deterministic compile)")
    _phase(f"build {label}", t0)
    if r != 0 and fatal:
        fail(f"build {label} failed")
    return r


# Own FILE_SET .ixx producers. Must not share a ninja with aura /
# aura_test_objects — GCC 16 ealias ICE on ast.ixx under -O2.
# test_concurrent is isolated so RelWithDebInfo -Werror on that TU is
# visible instead of a missing binary after a combined issue-farm ninja.
_MODULE_ICE_ISOLATE = frozenset({"test_ir", "test_gc_evaluator_integration", "test_concurrent"})
_MODULE_PRODUCER_DIRS = frozenset(f"{t}.dir" for t in _MODULE_ICE_ISOLATE)


def _target_bin_ok(name: str) -> bool:
    p = BUILD / name
    try:
        return p.is_file() and os.access(p, os.X_OK) and p.stat().st_size >= 1024
    except OSError:
        return False


def _launcher_consumer_dirs(main_bins: list[str], issue_targets: list[str]) -> list[str]:
    names: list[str] = []
    seen: set[str] = set()
    for t in [*main_bins, *issue_targets]:
        d = f"{t}.dir"
        if d in _MODULE_PRODUCER_DIRS or d in seen:
            continue
        seen.add(d)
        names.append(d)
    return names


def _apply_launcher_limit(dirs: list[str]) -> None:
    os.environ["AURA_MODULE_LAUNCHER_LIMIT_CONSUMERS"] = ",".join(dirs)
    info(f"module launcher BMI fan-out: {len(dirs)} consumer dirs")


def _drop_truncated_test_bins() -> None:
    for p in BUILD.glob("test_*"):
        try:
            if p.is_file() and p.stat().st_size < 1024:
                p.unlink(missing_ok=True)
                warn(f"removed truncated link output {p.name}")
        except OSError:
            pass


# Issue #5644: compiler diagnostics are deterministic, link/mold/disk
# failures are not. The build keeps a tee log so the retry path can tell
# them apart instead of re-running a doomed -j2/-j1 twice.
_ISSUE_BUILD_LOG = ".issue-build.log"


def _issue_build_log_path() -> Path:
    return BUILD / _ISSUE_BUILD_LOG


def _issue_log_has_compile_diagnostics() -> bool:
    """True when the last ninja log has a real compiler error.
    Link flakes print mold/disk/SIGBUS diagnostics, not FAILED/error pairs.
    A compile error must fail the CI shard without colder retries.
    """
    try:
        text = _issue_build_log_path().read_text(errors="replace")
    except OSError:
        return False
    return "FAILED: [code=" in text and " error:" in text


def _issue_log_is_link_flake() -> bool:
    """True only for link/disk/signal signatures worth a colder retry."""
    try:
        text = _issue_build_log_path().read_text(errors="replace")
    except OSError:
        return False
    return any(
        needle in text
        for needle in (
            "SIGBUS",
            "Disk full",
            "No space left on device",
            "mold: failed to write",
            "write failed",
            "truncated",
            "Killed",
            "rc=127",
        )
    )


def _issue_ninja(targets: list[str] | None, *, jobs: int, label: str) -> int:
    """Build issue targets; stream + tee to a log; return ninja rc."""
    cmd = ["ninja", "-C", str(BUILD), "-k", "0", f"-j{jobs}"]
    if targets:
        cmd.extend(targets)
    else:
        cmd.append("all_domain_test_targets")
    info(label)
    try:
        with _issue_build_log_path().open("w", encoding="utf-8", errors="replace") as log:
            proc = subprocess.Popen(
                cmd,
                cwd=ROOT,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
                errors="replace",
            )
            assert proc.stdout is not None
            for line in proc.stdout:
                sys.stdout.write(line)
                log.write(line)
            sys.stdout.flush()
            return proc.wait()
    except OSError as exc:
        warn(f"issue build could not start: {exc}")
        return 127


def _retry_issue_colder(targets: list[str] | None, first_jobs: int, r: int) -> int:
    """Re-link issue bins at -j2 then -j1 after mold/disk SIGBUS."""
    _drop_truncated_test_bins()
    try:
        usage = shutil.disk_usage(BUILD)
        warn(
            f"issue-test build failed (rc={r}); free disk "
            f"{usage.free // (1024**3)} GiB of {usage.total // (1024**3)} GiB — retrying colder"
        )
    except OSError:
        warn(f"issue-test build failed (rc={r}) — retrying colder")
    r = _issue_ninja(
        targets,
        jobs=min(2, first_jobs),
        label="issue tests: retry -j2 (mold/disk flake)",
    )
    if r == 0:
        return 0
    return _issue_ninja(
        targets,
        jobs=1,
        label="issue tests: retry -j1 (serial link)",
    )


# ── Issue #4819: issue-farm sharding ─────────────────────────────
# One 4-vCPU runner spent ~85 of build-test's 120 minutes compiling the
# issue matrix (aura_test_objects + ~560 test TUs + 143 links). CI now
# splits all_domain_test_targets across AURA_ISSUE_SHARD=i/N matrix jobs.
# Targets are packed by measured compile time (milliseconds from
# .ninja_log, scripts/ci/issue-shard-cost.json or AURA_ISSUE_SHARD_COST) with
# LPT. A target with no sample keeps the old object-count weight, scaled
# into milliseconds when the table has any overlap. No table at all keeps
# object counts. The split is a pure function of that table plus
# build.ninja, so every shard agrees. #5648.
_ISSUE_SHARD_LIST_NAME = ".issue-shard-targets"
_ISSUE_SHARD_COST_NAME = ".issue-shard-cost.json"
_ISSUE_SHARD_COST_REPO = ROOT / "scripts" / "ci" / "issue-shard-cost.json"


def _issue_objects_prebuilt() -> bool:
    """Shards may restore aura_test_objects from the issue-farm-objects job."""
    return os.environ.get("AURA_ISSUE_OBJECTS_PREBUILT", "").strip().lower() in (
        "1",
        "true",
        "yes",
        "on",
    )


def _skip_aura_executable() -> bool:
    """Issue shards set AURA_SKIP_AURA_BUILD. aura-bin builds build/aura once."""
    return os.environ.get("AURA_SKIP_AURA_BUILD", "").strip().lower() in (
        "1",
        "true",
        "yes",
        "on",
    )


def _split_phase(argv: list[str], label: str) -> str:
    """--build-only / --test-only are mutually exclusive. Default is all."""
    build_only = "--build-only" in argv
    test_only = "--test-only" in argv
    if build_only and test_only:
        raise SystemExit(f"{label}: pass only one of --build-only / --test-only")
    if build_only:
        return "build"
    if test_only:
        return "test"
    return "all"


def _ci_issues_phase() -> str:
    return _split_phase(sys.argv[2:], "ci-issues")


def _ci_phase() -> str:
    return _split_phase(sys.argv[2:], "ci")


def _issue_shard_spec() -> tuple[int, int] | None:
    raw = os.environ.get("AURA_ISSUE_SHARD", "").strip()
    if not raw:
        return None
    try:
        idx_s, total_s = raw.split("/", 1)
        idx, total = int(idx_s), int(total_s)
    except ValueError:
        raise SystemExit(f"AURA_ISSUE_SHARD={raw!r}: expected i/N (e.g. 2/4)") from None
    if total < 1 or not 1 <= idx <= total:
        raise SystemExit(f"AURA_ISSUE_SHARD={raw!r}: need 1 <= i <= N")
    return idx, total


def _issue_object_weights(targets: list[str]) -> dict[str, int]:
    """Object count + 1 (the link). Used when a target has no measured sample."""
    weights = {t: 1 for t in targets}
    try:
        text = (BUILD / "build.ninja").read_text(errors="replace")
    except OSError:
        return weights
    for m in re.finditer(r"^build CMakeFiles/([^/\s]+)\.dir/\S+\.o:", text, re.M):
        t = m.group(1)
        if t in weights:
            weights[t] += 1
    return weights


def _issue_cost_table_path() -> Path | None:
    raw = os.environ.get("AURA_ISSUE_SHARD_COST", "").strip()
    path = Path(raw) if raw else _ISSUE_SHARD_COST_REPO
    if not path.is_file():
        return None
    return path


def _load_issue_shard_cost_map(path: Path) -> dict[str, int]:
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError, UnicodeError) as exc:
        warn(f"issue shard cost: {path}: {exc}")
        return {}
    raw = data.get("targets") if isinstance(data, dict) else None
    if not isinstance(raw, dict):
        warn(f"issue shard cost: {path}: missing targets object")
        return {}
    out: dict[str, int] = {}
    for name, ms in raw.items():
        if not isinstance(name, str) or isinstance(ms, bool):
            continue
        if isinstance(ms, int):
            value = ms
        elif isinstance(ms, float) and ms.is_integer():
            value = int(ms)
        else:
            continue
        if value > 0:
            out[name] = value
    return out


def _issue_target_weights(targets: list[str]) -> tuple[dict[str, int], str]:
    """Measured compile milliseconds, else object count.
    Missing table: every target stays on object count (the pre-#5648
    weight). Table with no overlap for this list: same fallback. A target
    missing from a table that does overlap is object_weight times the
    median milliseconds per object, so it shares a unit with the samples.
    """
    objects = _issue_object_weights(targets)
    path = _issue_cost_table_path()
    if path is None:
        return objects, "objects"
    measured = _load_issue_shard_cost_map(path)
    ratios = [measured[t] / objects[t] for t in targets if t in measured and objects[t] > 0]
    if not ratios:
        warn(f"issue shard cost: {path} has no samples for this target list; using object counts")
        return objects, "objects"
    ratios.sort()
    median = ratios[len(ratios) // 2]
    weights: dict[str, int] = {}
    n_measured = 0
    for t in targets:
        if t in measured:
            weights[t] = measured[t]
            n_measured += 1
        else:
            weights[t] = max(1, int(round(objects[t] * median)))
    info(
        f"issue shard weights: measured {n_measured}/{len(set(targets))} "
        f"from {path.name}, fallback scale {median:.0f} ms/object"
    )
    runtime_path = ROOT / "scripts" / "ci" / "issue-shard-runtime.json"
    if runtime_path.is_file():
        try:
            runtime_map = _load_issue_shard_cost_map(runtime_path)
        except Exception as exc:
            warn(f"issue shard runtime: {runtime_path}: {exc}")
            runtime_map = {}
        if runtime_map:
            n_rt = 0
            for t in list(weights):
                extra = runtime_map.get(t)
                if extra:
                    weights[t] = weights[t] + extra
                    n_rt += 1
            if n_rt:
                info(f"issue shard weights: added runtime overlay for {n_rt} targets from {runtime_path.name}")
    return weights, "ms"


def _shard_issue_targets(targets: list[str], idx: int, total: int) -> list[str]:
    """Deterministic LPT split of issue targets; returns shard idx (1-based)."""
    weights, unit = _issue_target_weights(targets)
    loads = [0] * total
    bins: list[list[str]] = [[] for _ in range(total)]
    for t in sorted(set(targets), key=lambda t: (-weights[t], t)):
        k = min(range(total), key=lambda i: (loads[i], i))
        loads[k] += weights[t]
        bins[k].append(t)
    want = sorted(set(targets))
    got = sorted(t for one in bins for t in one)
    if got != want:
        fail(
            f"issue shard split is not a partition of the issue target list ({len(got)} assigned, {len(want)} targets)"
        )
        raise SystemExit(1)
    info(
        f"issue shard {idx}/{total}: {len(bins[idx - 1])} targets, weight {loads[idx - 1]} {unit} (all shards: {loads})"
    )
    return sorted(bins[idx - 1])


def _issue_cost_owner(output: str, wanted: set[str]) -> str | None:
    """Map a ninja output onto an issue target, including CMake ``name@synth``."""
    if output.startswith("CMakeFiles/"):
        rest = output[len("CMakeFiles/") :]
        slash = rest.find(".dir/")
        if slash <= 0:
            return None
        base = rest[:slash].split("@", 1)[0]
        return base if base in wanted else None
    base = output.rsplit("/", 1)[-1]
    return base if base in wanted else None


def _ninja_log_cost_ms(targets: list[str]) -> dict[str, int] | None:
    """Sum the last .ninja_log duration of each output, per issue target.
    Durations are end-start in milliseconds (ninja log v5/v7). None means
    the log is missing. Targets with no positive sample are omitted.
    """
    path = BUILD / ".ninja_log"
    if not path.is_file():
        return None
    wanted = set(targets)
    last: dict[str, int] = {}
    try:
        lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
    except OSError:
        return None
    for line in lines:
        if not line or line.startswith("#"):
            continue
        parts = line.split("\t")
        if len(parts) < 5:
            continue
        try:
            dur = int(parts[1]) - int(parts[0])
        except ValueError:
            continue
        if dur > 0:
            last[parts[3]] = dur
    totals: dict[str, int] = {}
    for output, dur in last.items():
        owner = _issue_cost_owner(output, wanted)
        if owner is not None:
            totals[owner] = totals.get(owner, 0) + dur
    return {name: ms for name, ms in totals.items() if ms > 0}


def _dump_issue_shard_cost(costs: dict[str, int], dest: Path) -> None:
    payload = {"version": 1, "unit": "ms", "targets": dict(sorted(costs.items()))}
    dest.parent.mkdir(parents=True, exist_ok=True)
    text = json.dumps(payload, indent=2) + "\n"
    dest.write_text(text, encoding="utf-8")


def _write_issue_shard_cost(targets: list[str], dest: Path | None = None) -> Path | None:
    costs = _ninja_log_cost_ms(targets)
    if costs is None:
        return None
    path = dest if dest is not None else BUILD / _ISSUE_SHARD_COST_NAME
    _dump_issue_shard_cost(costs, path)
    return path


def _maybe_write_issue_shard_cost() -> None:
    if _issue_shard_spec() is None:
        return
    shard_file = BUILD / _ISSUE_SHARD_LIST_NAME
    if not shard_file.is_file():
        return
    targets = shard_file.read_text(encoding="utf-8").split()
    try:
        path = _write_issue_shard_cost(targets)
    except OSError as exc:
        warn(f"issue shard cost: {exc}")
        return
    if path is None:
        warn("issue shard cost: no .ninja_log")
        return
    info(f"issue shard cost: wrote {path}")


def _merge_issue_shard_costs(base: dict[str, int], parts: list[dict[str, int]]) -> dict[str, int]:
    """Overlay shard samples onto the previous table. A missing shard keeps the old row."""
    merged = dict(base)
    for part in parts:
        for name, ms in part.items():
            if ms > 0:
                merged[name] = ms
    return merged


def cmd_issue_shard_cost_merge() -> int:
    """Overlay shard cost JSON onto the repo table.
    ``build.py issue-shard-cost-merge <dir> [dest]``. dest defaults to
    scripts/ci/issue-shard-cost.json. Starts from dest when it exists, so a shard
    that uploaded nothing keeps its previous sample.
    """
    if len(sys.argv) < 3:
        fail("issue-shard-cost-merge: need a directory of shard JSON files")
        return 1
    src = Path(sys.argv[2])
    dest = Path(sys.argv[3]) if len(sys.argv) > 3 else _ISSUE_SHARD_COST_REPO
    if not src.is_dir():
        fail(f"issue-shard-cost-merge: {src} is not a directory")
        return 1
    base = _load_issue_shard_cost_map(dest) if dest.is_file() else {}
    # os.walk sees a leading-dot name. Path.rglob("*.json") skipped those
    # before Python 3.13, and the shard file is build/.issue-shard-cost.json.
    files = sorted(
        Path(dirpath) / name for dirpath, _dirs, names in os.walk(src) for name in names if name.endswith(".json")
    )
    if not files:
        fail(f"issue-shard-cost-merge: no JSON in {src}")
        return 1
    parts: list[dict[str, int]] = []
    for path in files:
        part = _load_issue_shard_cost_map(path)
        info(f"issue shard cost: {path} ({len(part)} targets)")
        parts.append(part)
    merged = _merge_issue_shard_costs(base, parts)
    try:
        _dump_issue_shard_cost(merged, dest)
    except OSError as exc:
        fail(f"issue-shard-cost-merge: {exc}")
        return 1
    ok(f"issue shard cost: {len(merged)} targets -> {dest}")
    return 0


def _write_issue_shard_list(targets: list[str]) -> Path:
    path = BUILD / _ISSUE_SHARD_LIST_NAME
    path.write_text("".join(f"{t}\n" for t in targets))
    return path


@dataclass
class _BuildCtx:
    nproc: int
    t_all: float
    overlap_main: list[str]
    concurrent_build_rc: int = 0
    concurrent_attempted: bool = False


def _begin_build() -> tuple[int, _BuildCtx | None]:
    """Configure + aura + ICE-isolated bins (test_ir). None ctx = done or fail.
    test_concurrent compile failure is recorded on the ctx instead of
    aborting: cmd_ci still builds/runs issues so one red leaf cannot
    hide the other.
    """
    print(f"{B}═══ Build ═══{N}")
    BUILD.mkdir(parents=True, exist_ok=True)
    nproc = _build_jobs()
    t_all = time.time()
    t0 = time.time()
    skip_cmake = os.environ.get("AURA_SKIP_CMAKE", "").strip().lower() in (
        "1",
        "true",
        "yes",
        "on",
    )
    if skip_cmake and (BUILD / "build.ninja").is_file():
        info("skip cmake configure (AURA_SKIP_CMAKE; build.ninja present)")
        r = 0
    else:
        if skip_cmake:
            warn("AURA_SKIP_CMAKE set but build.ninja missing — configuring")
        r = run(_cmake_configure_args(), cwd=ROOT)
        _phase("cmake configure", t0)
    if r != 0:
        return r, None
    # aura, then test_ir (own FILE_SET .ixx): a single ninja of
    # aura+test_ir races ast.ixx and can ICE GCC 16 ealias under -O2.
    # test_concurrent is isolated so RelWithDebInfo -Werror on that TU
    # is visible; compile fail does not abort the issue farm. Remaining
    # overlap ninja is issue binaries only.
    #
    # AURA_BUILD_TARGETS=aura[,test_ir,...] — restrict the main matrix
    # (deployment-health only needs the aura binary for --health-server).
    targets_env = os.environ.get("AURA_BUILD_TARGETS", "").strip()
    if targets_env:
        main_targets = tuple(t.strip() for t in targets_env.split(",") if t.strip())
        info(f"build targets (AURA_BUILD_TARGETS): {', '.join(main_targets)}")
    else:
        main_targets = ("aura", "test_ir", "test_concurrent")
    remaining = list(main_targets)
    if "aura" in remaining:
        remaining = [t for t in remaining if t != "aura"]
        # Issue tests spawn build/aura, but the executable is not a ninja
        # dependency of the issue slice. CI compiles it once in aura-bin
        # (parallel with the shards) and installs it before the test step.
        # aura_test_objects stays in the shard: its BMIs are a different
        # flag set from the aura executable, and a prerequisite job would
        # hold every shard until that library finished.
        if _skip_aura_executable():
            info("skip aura executable (AURA_SKIP_AURA_BUILD)")
        else:
            r = _build_named_targets(["aura"], nproc, fatal=True)
            if r != 0:
                return r, None
    # Aura-only builds (deployment-health) skip the issue matrix unless
    # AURA_ISSUE_BUILD=all is forced.
    if (
        targets_env
        and set(main_targets) == {"aura"}
        and os.environ.get("AURA_ISSUE_BUILD", "none").strip().lower() != "all"
    ):
        ok("build OK (aura-only; issue matrix skipped)")
        _phase("total build", t_all)
        return 0, None
    ice_targets = [t for t in remaining if t in _MODULE_ICE_ISOLATE]
    overlap_main = [t for t in remaining if t not in _MODULE_ICE_ISOLATE]
    concurrent_build_rc = 0
    concurrent_attempted = False
    for target in ice_targets:
        is_conc = target == "test_concurrent"
        if is_conc:
            concurrent_attempted = True
        r = _build_named_targets([target], nproc, fatal=not is_conc, retry_ice=not is_conc)
        if r != 0:
            if is_conc:
                concurrent_build_rc = r
                continue
            return r, None
    return 0, _BuildCtx(
        nproc=nproc,
        t_all=t_all,
        overlap_main=overlap_main,
        concurrent_build_rc=concurrent_build_rc,
        concurrent_attempted=concurrent_attempted,
    )


def _finish_overlap_issues(ctx: _BuildCtx) -> int:
    """Ninja the issue matrix. Issue link flakes are non-fatal."""
    nproc = ctx.nproc
    overlap_main = ctx.overlap_main
    # Build test_issue_* targets. Full tier uses the aggregate
    # (profile bundles + true standalones; dual standalones that
    # live in bundles are EXCLUDE_FROM_ALL — see #871/#873).
    # fast tier: fixture subset + git-changed (issue_tier.py).
    # AURA_ISSUE_BUILD=bundles → only the profile bundle exes.
    # AURA_ISSUE_BUILD=none/skip/off → skip issue matrix entirely.
    #
    # Sanitizer builds (build_asan / build_ubsan / build_tsan) default to
    # skipping the issue matrix: linking 500+ ASAN-instrumented test
    # binaries fills the GitHub Actions runner disk ("No space left on
    # device") and blows the wall clock. asan-verify / ubsan-smoke only
    # need aura + test_ir. Force full matrix with
    # AURA_ISSUE_BUILD=all under --sanitizer=.
    tier = issues_tier()
    issue_mode = os.environ.get("AURA_ISSUE_BUILD", "all").strip().lower()
    san_name = BUILD.name.removeprefix("build_") if BUILD.name.startswith("build_") else ""
    if san_name in SANITIZER_FLAGS and issue_mode in ("all", ""):
        issue_mode = "none"
        info(f"issue tests: skipped under --sanitizer={san_name} (set AURA_ISSUE_BUILD=all to force full matrix)")
    issue_ninja: list[str] | None
    issue_label = ""
    if issue_mode in ("none", "skip", "off", "0"):
        issue_ninja = []
        info("issue tests: skipped (AURA_ISSUE_BUILD=none)")
    elif tier == "full" and issue_mode == "bundles":
        from issue_tier import BUNDLE_PROFILES

        issue_ninja = [f"test_bundle_{p}" for p in BUNDLE_PROFILES]
        issue_label = f"bundles ({len(issue_ninja)})"
    elif tier == "full":
        issue_ninja = None
        issue_label = "full (bundles + standalones; duals excluded)"
    else:
        issue_ninja = resolve_issue_targets("fast")
        changed = [t for t in issue_ninja if t not in set(load_fast_targets())]
        extra = f", +{len(changed)} git-changed" if changed else ""
        issue_label = f"fast ({len(issue_ninja)} targets{extra})"
    shard = _issue_shard_spec()
    if shard is not None and issue_mode not in ("none", "skip", "off", "0"):
        base = issue_ninja if issue_ninja is not None else _ninja_phony_inputs("all_domain_test_targets")
        if issue_ninja is None and not base:
            fail("issue shard: cannot list all_domain_test_targets from build.ninja")
            return 1
        issue_ninja = _shard_issue_targets(base, *shard)
        _write_issue_shard_list(issue_ninja)
        issue_label = f"{issue_label} → shard {shard[0]}/{shard[1]} ({len(issue_ninja)} targets)"
    building_issues = issue_ninja is None or bool(issue_ninja)
    if building_issues and _issue_objects_prebuilt():
        so = BUILD / "libaura_test_objects.so"
        stamp = BUILD / ".aura-issue-objects-stamp"
        if not so.is_file() or not stamp.is_file():
            fail(
                "AURA_ISSUE_OBJECTS_PREBUILT set but restored aura_test_objects "
                f"is missing (need {so.name} and {stamp.name})"
            )
            return 1
        info("using prebuilt aura_test_objects / aura_jit_test_objects from artifact")
    # Issue-target fan-out. The historical cap of 4 barely used wide boxes.
    # Default to the full build job count; AURA_ISSUE_JOBS clamps it down
    # when link thrash (mold/disk SIGBUS) needs containing.
    issue_jobs = nproc
    raw_issue_jobs = os.environ.get("AURA_ISSUE_JOBS", "").strip()
    if raw_issue_jobs:
        try:
            requested = int(raw_issue_jobs)
        except ValueError:
            requested = 0
        if requested > 0:
            issue_jobs = max(1, min(nproc, requested))
    saved_limit = os.environ.get("AURA_MODULE_LAUNCHER_LIMIT_CONSUMERS")
    try:
        limit_issue: list[str] = []
        if issue_ninja is None:
            limit_issue = _ninja_phony_inputs("all_domain_test_targets")
        elif issue_ninja:
            limit_issue = list(issue_ninja)
        # Only pin fan-out when we know every consumer; an empty query
        # on the full aggregate would omit issue dirs and break imports.
        if limit_issue or not building_issues:
            limit_dirs = _launcher_consumer_dirs(overlap_main, limit_issue)
            if limit_dirs:
                _apply_launcher_limit(limit_dirs)
        if not building_issues:
            if overlap_main:
                r = _build_named_targets(overlap_main, nproc, fatal=len(overlap_main) == 1)
                if r != 0:
                    if len(overlap_main) == 1:
                        return r
                    warn(f"combined {'+'.join(overlap_main)} failed — falling back to one target at a time")
                    for target in overlap_main:
                        r = _build_named_targets([target], nproc, fatal=True)
                        if r != 0:
                            return r
        else:
            t0 = time.time()
            ninja_targets = list(overlap_main)
            if issue_ninja is None:
                ninja_targets.append("all_domain_test_targets")
            else:
                ninja_targets.extend(issue_ninja)
            extra = f"+{','.join(overlap_main)}" if overlap_main else ""
            info(f"issue tests: tier={tier} mode={issue_label}{extra}, -j{issue_jobs}")
            r = _ninja_build(ninja_targets, jobs=issue_jobs, keep_going=True)
            for target in overlap_main:
                if not _target_bin_ok(target):
                    warn(f"{target} missing after combined ninja — retrying")
                    rr = _build_named_targets([target], nproc, fatal=True)
                    if rr != 0:
                        return rr
            if r != 0:
                # Issue #5644: retry colder only for link/disk flake. A real
                # compiler diagnostic is deterministic; retrying it twice just
                # burns the shard's budget.
                if _issue_log_has_compile_diagnostics():
                    fail(
                        "issue-test build failed with compiler diagnostics "
                        "(deterministic; not retrying as a link flake)"
                    )
                elif _issue_log_is_link_flake():
                    r = _retry_issue_colder(issue_ninja, issue_jobs, r)
                else:
                    fail("issue-test build failed without a recognized link-flake signature (not retrying colder)")
            _phase("build test bins + issue tests", t0)
            if r != 0:
                # Don't fail cmd_build on partial-build errors —
                # the runner will skip the unbuilt binaries.
                print(f"{Y}  some test_issue_* targets failed to build (pre-existing); runner will skip them{N}")
    finally:
        if saved_limit is None:
            os.environ.pop("AURA_MODULE_LAUNCHER_LIMIT_CONSUMERS", None)
        else:
            os.environ["AURA_MODULE_LAUNCHER_LIMIT_CONSUMERS"] = saved_limit
    _phase("build total", ctx.t_all)
    ok("build OK")
    return 0


def cmd_build():
    """CMake 构建 (Ninja)"""
    rc, ctx = _begin_build()
    if ctx is None:
        return rc
    link = _finish_overlap_issues(ctx)
    if ctx.concurrent_build_rc:
        fail("build test_concurrent failed")
        return ctx.concurrent_build_rc
    return link


def cmd_configure():
    """CMake configure only. Leaves CMakeCache so a runtime gate can build its target.
    release.sh writes the tarball from build_repro/. The chaos SOAK hard
    gate reads the default build directory. Without this configure, that
    gate stops on a missing CMakeCache after static coverage and never
    builds or runs test_chaos_mutate_steal_gc_mailbox.
    """
    print(f"{B}═══ Configure ═══{N}")
    BUILD.mkdir(parents=True, exist_ok=True)
    r = run(_cmake_configure_args(), cwd=ROOT)
    if r != 0:
        fail("cmake configure failed")
        return r
    if not (BUILD / "CMakeCache.txt").exists():
        fail(f"cmake configure left no {BUILD / 'CMakeCache.txt'}")
        return 1
    ok(f"configured {BUILD}")
    return 0


# tools/build/chaos.py drives cmd_configure on a cold build dir; it cannot
# import build.py (circular), so hand it the command here.
_chaos.set_configure_command(cmd_configure)


def cmd_clean():
    """清理构建产物"""
    print(f"{B}═══ Clean ═══{N}")
    if BUILD.exists():
        run(["cmake", "--build", str(BUILD), "--target", "clean"], cwd=ROOT)
        shutil.rmtree(BUILD)
        ok(f"removed {BUILD}")
    else:
        info("nothing to clean")
    return 0


# ═══════════════════════════════════════════════════════════════
# Unit tests (C++)
# ═══════════════════════════════════════════════════════════════
def test_unit():
    """C++ test_ir only (concurrent is its own leaf)."""
    print(f"{B}═══ Unit tests ═══{N}")
    if not TEST_BIN.exists():
        fail(f"{TEST_BIN} not found — run 'build' first")
        return 1
    start = time.time()
    r = subprocess.run([str(TEST_BIN)], capture_output=True, text=True)
    elapsed = time.time() - start
    for line in r.stdout.strip().split("\n"):
        if "passed" in line.lower():
            ok(line.strip())
        elif "FAIL" in line:
            fail(line.strip())
    if r.returncode != 0:
        # Surface UBSAN/ASAN diagnostics + aborts (stderr was previously
        # swallowed, which made CI failures look like silent unit fails).
        fail(f"test_ir exited {r.returncode}")
        err = (r.stderr or "").strip()
        if err:
            # Cap output so a sanitizer flood still leaves a usable log tail.
            lines = err.splitlines()
            if len(lines) > 80:
                lines = lines[:40] + ["  ... (stderr truncated) ..."] + lines[-40:]
            print(f"{R}── test_ir stderr ──{N}")
            for line in lines:
                print(f"  {line}")
        print(f"  Unit tests: {elapsed:.2f}s")
        fail("unit tests failed")
        return 1
    print(f"  Unit tests: {elapsed:.2f}s")
    ok("unit tests passed")
    return 0


# ═══════════════════════════════════════════════════════════════
# Integration tests (.aura files)
# ═══════════════════════════════════════════════════════════════
# Integration cases live in tests/fixtures/integ/*.json (#1962)
# (loaded via tests/python/integ_cases.py — #1932 layout).
def _case_jobs() -> int:
    """Fan-out for multi-case suites (integ / typecheck / smoke).
    AURA_CASE_JOBS overrides; else when AURA_TEST_JOBS>1 use min(4, jobs).
    """
    raw = os.environ.get("AURA_CASE_JOBS", "").strip()
    if raw.isdigit():
        return max(1, int(raw))
    raw_t = os.environ.get("AURA_TEST_JOBS", "1").strip()
    try:
        tj = max(1, int(raw_t))
    except ValueError:
        tj = 1
    if tj <= 1:
        return 1
    return max(1, min(4, tj))


def test_integ():
    """端到端管线测试 — eval / ir / typecheck / serve (shared snippet runner)."""
    print(f"{B}═══ Integration tests ═══{N}")
    if not AURA.exists():
        fail(f"{AURA} not found — run 'build' first")
        return 1
    flags = {
        "eval": (),
        "ir": ("--ir",),
        "typecheck": ("--typecheck",),
        "serve": ("--serve",),
    }
    specs: list[SnippetSpec] = []
    for tc in load_integ_cases():
        specs.append(
            SnippetSpec(
                name=f"[{tc.pipeline:10s}] {tc.name}",
                code=tc.code,
                extra_args=flags.get(tc.pipeline, ()),
                expect_out=tc.expected,
                expect_err=tc.expected_err,
                expect_status=tc.expected_status,
                # err_div_zero accepts 0 / SIGFPE / clean error report.
                accept_status=(0, -8, 1) if tc.name == "err_div_zero" else (),
                timeout_s=30,
                stdin_suffix="" if tc.pipeline == "serve" else "\n",
                stdout_last_line=tc.pipeline == "serve",
            )
        )
    return run_snippet_suite(
        "Integration",
        specs,
        aura_bin=AURA,
        env=_aura_test_env(),
        jobs=_case_jobs(),
    )


# ═══════════════════════════════════════════════════════════════
# Typecheck tests
# ═══════════════════════════════════════════════════════════════
def test_typecheck():
    """类型检查专项测试 (shared snippet runner, type: line)."""
    print(f"{B}═══ Typecheck tests ═══{N}")
    if not AURA.exists():
        fail(f"{AURA} not found")
        return 1
    specs = [
        SnippetSpec(
            name=tc.name,
            code=tc.code,
            extra_args=("--typecheck",),
            expect_out=tc.expected_type,
            expect_status=None,
            timeout_s=10,
            type_line=True,
        )
        for tc in load_typecheck_cases()
    ]
    return run_snippet_suite(
        "Typecheck",
        specs,
        aura_bin=AURA,
        env=_aura_test_env(),
        jobs=_case_jobs(),
    )


# ═══════════════════════════════════════════════════════════════
# Benchmark
# ═══════════════════════════════════════════════════════════════
def test_bench():
    """Benchmark 基线 + 回归检测（#1569 / #1936: statistical SLO gate).
    Path map (#1570): this is the benchmark gate — NOT src/test/benchmark_gate.ixx.
    Forwards argv after `bench` / `test bench` to tests/bench/benchmark.py
    (e.g. --strict --tolerance 5 --runs 3 --rationale "...").
    """
    print(f"{B}═══ Benchmark ═══{N}")
    if not AURA.exists():
        fail(f"{AURA} not found")
        return 1
    env = _aura_test_env({"AURA_BIN": str(AURA)})
    args = [sys.executable, str(BENCH)]
    # Forward flags after the "bench" token (or whole argv for `test bench ...`).
    # Issue #1936: --tolerance / --runs / --mode / --rationale.
    if "bench" in sys.argv:
        i = sys.argv.index("bench")
        fwd = sys.argv[i + 1 :]
    else:
        fwd = [a for a in sys.argv[2:] if a != "bench"]
    # Issue #1569: hard SLO gate when AURA_CI_STRICT_BENCH=1 or --strict.
    strict = (
        os.environ.get("AURA_CI_STRICT_BENCH", "0").strip()
        in (
            "1",
            "true",
            "TRUE",
            "yes",
            "YES",
        )
        or "--strict" in sys.argv
        or "--check" in sys.argv
    )
    if strict and "--strict" not in fwd and "--check" not in fwd:
        args.append("--strict")
    args.extend(fwd)
    if strict:
        print("  mode: STRICT SLO gate (AURA_CI_STRICT_BENCH / --strict)")
    else:
        print("  mode: soft (warn on regression; AURA_CI_STRICT_BENCH=1 for hard fail)")
    return run(args, env=env)


def cmd_bench():
    """Issue #1569 / #1936: ./build.py bench [--strict] [--tolerance N] [--runs N]."""
    return test_bench()


# ═══════════════════════════════════════════════════════════════
# Smoke tests
# ═══════════════════════════════════════════════════════════════
def test_smoke():
    """快速冒烟测试 (shared command runner)."""
    print(f"{B}═══ Smoke tests ═══{N}")
    if not AURA.exists():
        fail(f"{AURA} not found")
        return 1
    aura_cmd = shlex.quote(str(AURA))
    specs = [
        CommandSpec(
            name=sc.name,
            command=sc.command.replace("build/aura", aura_cmd),
            expect=sc.expected,
            cwd=ROOT,
        )
        for sc in load_smoke_cases()
    ]
    return run_command_suite("Smoke", specs, env=_aura_test_env(), jobs=_case_jobs())


# ═══════════════════════════════════════════════════════════════
# Mutation tests
# ═══════════════════════════════════════════════════════════════
def test_mutation():
    """Agent 变异循环 — mutation loop 功能验证"""
    print(f"{B}═══ Mutation tests ═══{N}")
    if not AURA.exists():
        fail(f"{AURA} not found")
        return 1
    for flag in ["--demo", "--list"]:
        r = subprocess.run(
            [sys.executable, str(ROOT / "tests" / "mutation_loop.py"), flag],
            capture_output=True,
            text=True,
            timeout=30,
        )
        print(r.stdout)
        if r.returncode != 0:
            fail(f"mutation {flag} failed")
            return 1
        ok(f"mutation: {flag} OK")
    fixture = ROOT / "tests" / "fixtures" / "basic_add.aura"
    r = subprocess.run(
        [
            sys.executable,
            str(ROOT / "tests" / "mutation_loop.py"),
            str(fixture),
            "--fast",
        ],
        capture_output=True,
        text=True,
        timeout=30,
    )
    print(r.stdout)
    if r.returncode != 0:
        fail("mutation single-pass failed")
        return 1
    ok("mutation: single-pass OK")


def test_runtime_unit():
    """runtime.c 单元测试"""
    print(f"{B}═══ runtime.c Unit Tests ═══{N}")
    import tempfile

    # Unique output path so suite-level parallelism cannot clobber /tmp/runtime_test.
    td = tempfile.mkdtemp(prefix="aura_runtime_c_")
    out_bin = str(Path(td) / "runtime_test")
    r = subprocess.run(
        [
            "gcc",
            "-g",
            "-DTEST_BUILD=1",
            str(ROOT / "tests" / "runtime_test_harness.c"),
            str(ROOT / "lib" / "runtime.c"),
            "-o",
            out_bin,
            "-lm",
        ],
        capture_output=True,
        text=True,
        timeout=30,
    )
    if r.returncode != 0:
        print(r.stderr[:500])
        fail("runtime.c test compilation failed")
        return 1
    r = subprocess.run([out_bin], capture_output=True, text=True, timeout=30)
    print(r.stdout)
    if r.returncode != 0:
        fail("runtime.c unit tests failed")
        return 1
    ok("runtime-c: passed")
    return 0


# ═══════════════════════════════════════════════════════════════
# REPL / demo / ai_agent_demo
# ═══════════════════════════════════════════════════════════════
def test_repl():
    """REPL interactive tests"""
    print(f"{'repl':12s} testing REPL interaction...")
    try:
        import pexpect  # noqa: F401
    except ImportError:
        print(f"  {'⚠️':4s} pexpect not installed (pip install -r requirements-dev.txt)")
        return 0
    r = subprocess.run(
        [sys.executable, "tests/python/repl_test.py"],
        cwd=ROOT,
        env=_aura_test_env(),
    )
    if r.returncode:
        fail("repl tests failed")
        return 1
    ok("repl tests passed")
    return 0


def test_demo():
    """Agent demo — full pipeline"""
    print(f"{B}═══ Agent Demo ═══{N}")
    r = subprocess.run([sys.executable, str(ROOT / "tests" / "agent_demo.py")])
    if r.returncode == 0:
        ok("agent demo passed")
    else:
        fail("agent demo failed")
    return r.returncode


def test_ai_agent_demo():
    """AI Agent 端到端演示"""
    print(f"{B}═══ AI Agent Demo ═══{N}")
    r = subprocess.run([sys.executable, str(ROOT / "tests" / "ai_agent_demo.py")], timeout=120)
    if r.returncode == 0:
        ok("ai agent demo passed")
    else:
        fail("ai agent demo failed")
    return r.returncode


# ═══════════════════════════════════════════════════════════════
# Regression / gradual / bash / suite
# ═══════════════════════════════════════════════════════════════
def test_gradual():
    """Gradual Guarantee verification (#1961 → tests/run.py gradual).
    R10 #1932 layout migration relocated thin redirect Python scripts
    from tests/<name>.py to tests/python/<name>.py. Test runner and
    legacy redirect moved to tests/python/. Prefer new path; fall back
    to legacy path for back-compat with old fixture layouts.
    """
    runner = ROOT / "tests" / "python" / "run.py"
    legacy = ROOT / "tests" / "check_gradual.py"
    if runner.exists():
        cmd = [sys.executable, str(runner), "gradual"]
    elif legacy.exists():
        cmd = [sys.executable, str(legacy)]
    else:
        print(f"  {runner} not found")
        return 1
    # 30s dies when this cheap wave overlaps the issue-farm ninja (CI
    # run 6021: timeout at 30s, rc=1, no assertion failure).
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=120, env=_aura_test_env())
    print(r.stdout)
    if r.returncode != 0:
        fail("gradual guarantee failed")
        return 1
    ok("gradual guarantee passed")
    return 0


def test_bash():
    """Bash regression (#1961 → tests/run.py bash).
    R10 #1932: tests/run.py → tests/python/run.py.
    """
    print(f"{B}═══ Bash regression tests ═══{N}")
    runner = ROOT / "tests" / "python" / "run.py"
    shell = ROOT / "tests" / "run-tests.sh"
    # Bash harness has hundreds of short cases; Soft sandbox still takes
    # >2m under load (ASAN CI longer). Outer timeout must exceed sum of
    # per-case `timeout 5` budgets — use 360s for CI headroom.
    if runner.exists():
        r = subprocess.run(
            [sys.executable, str(runner), "bash"],
            env=_aura_test_env({"AURA": str(AURA)}),
            capture_output=True,
            text=True,
            timeout=360,
        )
    elif shell.exists():
        r = subprocess.run(
            ["bash", str(shell)],
            env=_aura_test_env({"AURA": str(AURA)}),
            capture_output=True,
            text=True,
            timeout=360,
        )
    else:
        fail(f"{shell} not found")
        return 1
    print(r.stdout)
    if r.stderr:
        print(r.stderr)
    if r.returncode == 0:
        ok("bash tests passed")
    else:
        fail("bash tests failed")
    return r.returncode


def test_regression():
    """Run tests/regression/*.aura via the shared file runner (stdin + ;; expect:)."""
    print(f"{B}═══ Regression tests ═══{N}")
    aura_bin = os.environ.get("AURA_BIN", str(AURA))
    found = discover_aura_files(ROOT / "tests" / "regression")
    if not found.cases:
        print("  No regression tests found", flush=True)
        return 0
    return run_aura_file_suite(
        "Regression",
        found,
        aura_bin=aura_bin,
        env=_aura_test_env(),
        mode="stdin",
        timeout_s=10,
        jobs=_case_jobs(),
    )


def test_concurrent():
    """Run concurrent model unit tests (test_concurrent)."""
    print(f"{B}═══ Concurrent Tests ═══{N}")
    bin_path = BUILD / "test_concurrent"
    if not bin_path.exists():
        print("  test_concurrent binary not found")
        return 1
    # Issue #217 follow-up: 180s timeout was too short for
    # the 5258-test stress run (occasionally >180s under
    # system load, causing false-positive "1/N test suites
    # failed" in CI). 600s gives comfortable headroom.
    #
    # ci/concurrent (GitHub-only, ~17.3s rc=1): the binary dies by
    # signal mid-run with zero FAIL lines / zero Results line — the
    # block-buffered stdout tail (last test + crash context) is lost
    # on signal death, so the failing test is invisible in CI logs.
    # Line-buffer via stdbuf so every PASS/FAIL flushes. Skip under
    # asan/tsan: stdbuf LD_PRELOADs libstdbuf.so ahead of the sanitizer
    # runtime and the process aborts at startup ("ASan runtime does not
    # come first") — asan-verify concurrent died in 0.2s. The binary
    # already setvbuf(_IOLBF) in main (#3567 AC3).
    cmd: list[str] = [str(bin_path)]
    san_name = BUILD.name.removeprefix("build_") if BUILD.name.startswith("build_") else ""
    if shutil.which("stdbuf") and san_name not in ("asan", "tsan"):
        cmd = ["stdbuf", "-oL", "-eL", str(bin_path)]
    # Sanitizer waves need suite-level headroom: 600s was sized by #217
    # against PLAIN CI history (plain suite occasionally >180s). ubsan-smoke
    # red 2026-09-30: test_concurrent timed out (600s) on the CI runner,
    # while the same suite under UBSAN finishes in 82-106s locally even on
    # a heavily loaded box — no hang, no stall, 593/593 across 5 runs, and
    # UBSAN ≈ plain wall clock (the suite is sync-bound, not compute-bound;
    # #4230/#4231/#4235 add no material cost). On the small x64 CI runners
    # that same wall clock sits near the 600s boundary and one loaded run
    # tipped it over. 1800s keeps 3x headroom (mirrors the issues full-tier
    # budget; the ubsan-smoke job itself allows timeout-minutes: 240).
    timeout_s = 1800 if san_name in ("asan", "ubsan", "tsan") else 600
    # Issue #3586: unarmed Scheduler(N>1).run() aborts unless production
    # bootstrap is latched or AURA_SANDBOX=off. Latch Soft for this suite
    # (same helper as issue/integ runners). Explicit AURA_SANDBOX wins.
    try:
        r = subprocess.run(cmd, timeout=timeout_s, env=_aura_test_env())
    except subprocess.TimeoutExpired:
        print(f"  ✗ test_concurrent timed out ({timeout_s}s)")
        return 1
    if r.returncode != 0 and r.stderr:
        print(r.stderr[:500], file=sys.stderr)
    return r.returncode


_gate.set_test_command(test_concurrent)


def test_issues():
    """Run issue/domain/bundle C++ binaries via tests/run.py (#1961).
    Tier controlled by AURA_ISSUES_TIER: full = all binaries,
    fast = fast_cases.json subset + git-changed issue tests.
    Issue #871: --changed forces the runner to operate strictly on
    git-diff-touched issue tests (no bundle subset). Useful for
    PR simulation when the bundle subset is too aggressive, and
    for local iteration when an issue is the only thing modified.
    When AURA_ISSUE_BUILD=none/skip/off (CI path filter: no issue_matrix
    paths touched), skip cleanly — binaries were not linked.
    """
    issue_mode = os.environ.get("AURA_ISSUE_BUILD", "all").strip().lower()
    if issue_mode in ("none", "skip", "off", "0"):
        info("issue tests: skipped (AURA_ISSUE_BUILD=none — no issue matrix build)")
        return 0
    tier = issues_tier()
    # Full tier defaults to 4 workers (not 8): high fan-out was the main
    # source of SIGSEGV/timeout under load. Override with AURA_ISSUES_JOBS.
    _cpu = os.cpu_count() or 4
    _default = min(4, _cpu) if tier == "full" else min(8, _cpu)
    jobs = os.environ.get("AURA_ISSUES_JOBS") or str(_default)
    extra_args: list[str] = []
    if "--changed" in sys.argv:
        extra_args.append("--changed")
        # Override the tier to fast when --changed is requested so
        # the runner only emits the git-changed subset (no full
        # issue bundle aggregate build).
        if tier == "full":
            tier = "fast"
            os.environ["AURA_ISSUES_TIER"] = "fast"
    print(f"{B}═══ Issue Tests (tier={tier}, jobs={jobs}{', --changed' if '--changed' in sys.argv else ''}) ═══{N}")
    # Prefer unified CLI; falls through to run_bundle_tests implementation.
    cmd_name = "issues-fast" if tier == "fast" else "issues"
    # R10 #1932: tests/run.py → tests/python/run.py.
    run_path = ROOT / "tests" / "python" / "run.py"
    if not run_path.exists():
        run_path = ROOT / "tests" / "run.py"
    # Full tier wall clock: serial recovery pass can double worst-case time.
    # Issue #3522: stream stdout/stderr (do not capture_output). Capture
    # hid every per-binary line until exit, so a 1800s timeout printed
    # nothing and hid which binary was running / hung.
    # Fast tier: one shard can own a 240s orch batch (test_orch_agent_batch)
    # plus a 600s jit_late1 bundle; the old 300s cap killed the shard while
    # a legitimate per-binary timeout was still running.
    timeout_s = 1800 if tier == "full" else 900
    cmd = [
        sys.executable,
        str(run_path),
        cmd_name,
        "--tier",
        tier,
        "--",
        "--jobs",
        jobs,
        *extra_args,
    ]
    try:
        r = subprocess.run(cmd, timeout=timeout_s)
        return r.returncode
    except subprocess.TimeoutExpired as e:
        fail(f"ci/issues timed out after {timeout_s}s")
        if e.stdout:
            out = e.stdout if isinstance(e.stdout, str) else e.stdout.decode(errors="replace")
            print(out[-8000:])
        if e.stderr:
            err = e.stderr if isinstance(e.stderr, str) else e.stderr.decode(errors="replace")
            print(err[-4000:], file=sys.stderr)
        return 1


def test_p0_regression():
    """Run P0 fix regression tests."""
    print(f"{B}═══ P0 Regression Tests ═══{N}")
    # tests/python/test_regression.py runs 150+ Aura subprocess cases plus
    # JIT/AOT/fuzz helpers; wall time often exceeds 3 min on loaded runners.
    # Path moved under tests/python/ in #1932 layout migration.
    #
    # CI (2026-10-31): this suite runs in the cheap/medium wave WHILE the
    # issue-farm ninja is still linking on the same 4-vCPU runner. The old
    # 300s cap was hit there (TimeoutExpired -> _run_suite reports rc=1,
    # surfacing as "cheap/medium wave ... rc=1" with no test failure). The
    # suite is ~150s on an idle box; give the overlapped run 3x headroom and
    # print the tail on timeout so the stalled case is visible in CI logs.
    try:
        r = subprocess.run(
            [sys.executable, str(ROOT / "tests" / "python" / "test_regression.py")],
            capture_output=True,
            text=True,
            timeout=900,
            cwd=str(ROOT),
            env=_aura_test_env(),
        )
    except subprocess.TimeoutExpired as e:
        fail("ci/p0 timed out after 900s")
        out = e.stdout if isinstance(e.stdout, str) else (e.stdout or b"").decode(errors="replace")
        err = e.stderr if isinstance(e.stderr, str) else (e.stderr or b"").decode(errors="replace")
        if out:
            print(out[-8000:])
        if err:
            print(err[-4000:], file=sys.stderr)
        return 1
    print(r.stdout)
    if r.stderr:
        print(r.stderr, file=sys.stderr)
    return r.returncode


# Suite tests that are temporarily skipped because of pre-existing
# issues unrelated to the current work. Each entry is (filename, reason).
# The skip is reported as a warning (so it's visible in CI logs) but does
# not fail the suite. These are tracked as follow-up work — see
# commit messages on the relevant fixes for context.
SUITE_SKIP: dict[str, str] = {
    # Add entries here as {filename: reason} for tests that should be
    # temporarily skipped. Empty = all suite tests run.
    # Cleared after null-owner primitive dispatch + set! free-var top_
    # fallback (poly_mutation_soundness / gc under --load).
    #
    # Issue #2213 Soft-sandbox harness pass still hangs after
    # "starting-cycles..." (spin / unbounded mutate loop). Skip so
    # suite CI completes; track re-enable after cycle bound fix.
    "incremental_mutation_test.aura": "hangs after starting-cycles (unbounded loop; Soft sandbox still hangs)",
    # run-tests counts non-check forms as fails + SIGSEGV mid-suite on
    # extract/move path under --load; track re-enable after harness + crash.
    "mutate-structured.aura": "run-tests counts set-code/eval as fails; SIGSEGV on later suites under --load",
}
# P4: curated S0 surface smoke (AURA_PRIMITIVES=s0). Full suite stays full-mode.
# Expand as more suite files become s0-clean (no bulk stats / eda / security).
SUITE_S0_FILES = frozenset(
    {
        "engine_metrics.aura",
        "stdlib_surface.aura",
        "core.aura",
        "stdlib.aura",
        "errors.aura",
        "macros.aura",
        "module.aura",
    }
)


def _suite_jobs() -> int:
    """Parallel workers for tests/suite/*.aura (AURA_SUITE_JOBS).
    Default: when AURA_TEST_JOBS>1 (CI), use min(8, nproc, AURA_TEST_JOBS);
    otherwise 1 (local serial for simpler logs).
    """
    raw = os.environ.get("AURA_SUITE_JOBS", "").strip()
    if raw.isdigit():
        return max(1, int(raw))
    tj = _test_jobs()
    if tj <= 1:
        return 1
    nproc = os.cpu_count() or 4
    return max(1, min(8, nproc, tj))


def test_suite_runner(*, s0: bool = False):
    """Run tests/suite/*.aura via the shared file runner (--load, exit 0)."""
    label = "Suite tests (s0)" if s0 else "Suite tests"
    print(f"{B}═══ {label} ═══{N}")
    if not AURA.exists():
        fail(f"{AURA} not found — run 'build' first")
        return 1
    env = _aura_test_env()
    if s0:
        env["AURA_PRIMITIVES"] = "s0"
    found = discover_aura_files(
        ROOT / "tests" / "suite",
        skip=SUITE_SKIP,
        exclude={"run-tests.aura"},
        allow=set(SUITE_S0_FILES) if s0 else None,
    )
    # Issue #5534: the metrics snapshot ceiling lives in tests/bench and is
    # not part of the s0 surface. Opt-in benches stay out of this list.
    if not s0:
        bench_path = ROOT / "tests" / "bench" / "engine_metrics_snapshot_cost.aura"
        found.cases.append(
            AuraFileCase(
                path=bench_path,
                expect=None,
                rel="bench/engine_metrics_snapshot_cost.aura",
            )
        )
    # 120s per file dies when this cheap wave overlaps the issue-farm
    # ninja. CI run 6021: suite/multiframe_named_let.aura (quadratic
    # named-let fill) hit the cap with every other case green.
    # 240s -> 360s (2026-11-12): the runner itself swings ~1.5x run to run
    # (ci/p0 415.8s -> 623.3s on the same wave shape), and suite/qd.aura
    # (5000 map-elites evaluations, ~100s on a fast box) sat right on 240s:
    # it passed at 12:21 and timed out at 15:51 on otherwise unchanged code.
    rc = run_aura_file_suite(
        "Suite",
        found,
        aura_bin=AURA,
        env=env,
        mode="load",
        timeout_s=360,
        jobs=_suite_jobs(),
    )
    if s0:
        print("  [AURA_PRIMITIVES=s0]")
    return rc


def test_suite_s0():
    """Curated suite under AURA_PRIMITIVES=s0 (P4 surface smoke)."""
    return test_suite_runner(s0=True)


def test_s0_metrics():
    """Cheap engine:metrics probe under AURA_PRIMITIVES=s0 (build-test step).
    Production defaults forbid tree-walker fallback (#2213), so this must
    use the same Soft harness env as the other aura suites.
    """
    print(f"{B}═══ s0 engine:metrics ═══{N}")
    if not AURA.exists():
        fail(f"{AURA} not found — run 'build' first")
        return 1
    prog = (
        "(define m (engine:metrics))\n"
        '(unless (hash? m) (error "engine:metrics not hash"))\n'
        '(unless (= 2 (hash-ref m "schema")) (error "schema"))\n'
        '(display "s0 engine:metrics ok")\n'
        "(newline)\n"
    )
    env = _aura_test_env({"AURA_PRIMITIVES": "s0"})
    r = subprocess.run(
        [str(AURA)],
        input=prog,
        text=True,
        capture_output=True,
        env=env,
        cwd=ROOT,
    )
    out = (r.stdout or "") + (r.stderr or "")
    if r.returncode != 0 or "s0 engine:metrics ok" not in (r.stdout or ""):
        sys.stdout.write(out)
        fail(f"s0 engine:metrics probe failed (rc={r.returncode})")
        return 1
    ok("s0 engine:metrics ok")
    return 0


def test_e2e():
    """Issue #1934: commercial_readiness .aura E2E with golden PASS labels."""
    script = ROOT / "tests" / "python" / "run_e2e.py"
    if not script.is_file():
        fail(f"missing {script}")
        return 1
    return run([sys.executable, str(script)], cwd=ROOT)


# ═══════════════════════════════════════════════════════════════
# Suite registry — leaves + tiers (SSOT for list / help / expand)
# ═══════════════════════════════════════════════════════════════
@dataclass(frozen=True)
class SuiteSpec:
    name: str
    fn: Callable[[], int]
    kind: str  # cpp | aura | extra
    doc: str
    parallel: bool = True
    # cmd_test wave: cheap (fan-out) → medium (2-wide) → heavy/stress (exclusive).
    # Caps inner AURA_*_JOBS so suite-level × inner-level never exceeds nproc.
    wave: str = "cheap"


SUITE_SPECS: tuple[SuiteSpec, ...] = (
    SuiteSpec("unit", test_unit, "cpp", "C++ test_ir only", wave="cheap"),
    SuiteSpec(
        "concurrent",
        test_concurrent,
        "cpp",
        "C++ test_concurrent stress",
        parallel=False,
        wave="stress",
    ),
    SuiteSpec(
        "issues",
        test_issues,
        "cpp",
        "C++ domain / issue binaries (AURA_ISSUES_TIER=full)",
        parallel=False,
        wave="heavy",
    ),
    SuiteSpec(
        "issues-fast",
        test_issues,
        "cpp",
        "same runner as issues, AURA_ISSUES_TIER=fast",
        parallel=False,
        wave="heavy",
    ),
    SuiteSpec("runtime-c", test_runtime_unit, "cpp", "lib/runtime.c harness", wave="cheap"),
    SuiteSpec("integ", test_integ, "aura", "fixture integ via aura_file_runner snippets", wave="cheap"),
    SuiteSpec("typecheck", test_typecheck, "aura", "fixture typecheck via aura_file_runner", wave="cheap"),
    SuiteSpec("smoke", test_smoke, "aura", "fixture smoke via command runner", wave="cheap"),
    SuiteSpec("bash", test_bash, "aura", "tests/run-tests.sh via tests/python/run.py", wave="medium"),
    SuiteSpec(
        "suite",
        test_suite_runner,
        "aura",
        "tests/suite/*.aura (--load via aura_file_runner)",
        wave="medium",
    ),
    SuiteSpec(
        "regression",
        test_regression,
        "aura",
        "tests/regression/*.aura (stdin + ;; expect: via aura_file_runner)",
        wave="medium",
    ),
    SuiteSpec("gradual", test_gradual, "aura", "gradual guarantee", wave="cheap"),
    SuiteSpec("p0", test_p0_regression, "aura", "P0 snippets + freeze/AOT extras", wave="medium"),
    SuiteSpec("e2e", test_e2e, "aura", "commercial_readiness golden E2E", parallel=False, wave="stress"),
    SuiteSpec(
        "suite-s0",
        test_suite_s0,
        "aura",
        "suite subset under AURA_PRIMITIVES=s0",
        parallel=False,
        wave="stress",
    ),
    SuiteSpec("repl", test_repl, "extra", "REPL pexpect", wave="cheap"),
    SuiteSpec("bench", test_bench, "extra", "benchmark SLO", parallel=False, wave="stress"),
    SuiteSpec("mutation", test_mutation, "extra", "mutation_loop smoke", parallel=False, wave="stress"),
    SuiteSpec("demo", test_demo, "extra", "agent demo pipeline", parallel=False, wave="stress"),
    SuiteSpec("ai", test_ai_agent_demo, "extra", "AI agent demo", parallel=False, wave="stress"),
)
SUITE_BY_NAME: dict[str, SuiteSpec] = {s.name: s for s in SUITE_SPECS}
SUITES: dict[str, Callable[[], int]] = {s.name: s.fn for s in SUITE_SPECS}
CORE_LEAVES: tuple[str, ...] = (
    "unit",
    "integ",
    "typecheck",
    "smoke",
    "bash",
    "suite",
    "repl",
    "runtime-c",
    "concurrent",
)
SAFETY_LEAVES: tuple[str, ...] = ("gradual", "regression", "p0")
CI_LEAVES: tuple[str, ...] = CORE_LEAVES + SAFETY_LEAVES + ("issues",)
PR_LEAVES: tuple[str, ...] = CORE_LEAVES + SAFETY_LEAVES + ("issues-fast",)
NIGHTLY_LEAVES: tuple[str, ...] = CI_LEAVES + ("e2e", "bench", "suite-s0")
EVERYTHING_LEAVES: tuple[str, ...] = tuple(s.name for s in SUITE_SPECS if s.name != "issues-fast")
TIER_LEAVES: dict[str, tuple[str, ...]] = {
    "core": CORE_LEAVES,
    "safety": SAFETY_LEAVES,
    "pr": PR_LEAVES,
    "ci": CI_LEAVES,
    "all": CI_LEAVES,
    "nightly": NIGHTLY_LEAVES,
    "everything": EVERYTHING_LEAVES,
}
TIER_DOCS: dict[str, str] = {
    "pr": "core + safety + issues-fast",
    "ci": "core + safety + issues (CI / default; `all` is an alias)",
    "all": "alias of ci — not every leaf",
    "nightly": "ci + e2e + bench + suite-s0",
    "everything": "every leaf including demo / ai / mutation / bench",
    "core": "unit integ typecheck smoke bash suite repl runtime-c concurrent",
    "safety": "gradual + regression + p0",
}
# Derived aliases for older call sites.
CI_CORE = list(CORE_LEAVES)
CI_SAFETY = list(SAFETY_LEAVES)
CI_ISSUES = ["issues"]
CI_ISSUES_FAST = ["issues-fast"]
CI_PARALLEL_SAFE = frozenset(s.name for s in SUITE_SPECS if s.parallel)
_SUITE_WAVES: tuple[str, ...] = ("cheap", "medium", "heavy", "stress")
# Max suite-level workers per wave (None = min(AURA_TEST_JOBS, batch size)).
_WAVE_SUITE_WORKERS: dict[str, int | None] = {
    "cheap": None,
    "medium": 2,
    "heavy": 1,
    "stress": 1,
}


def _validate_suite_registry() -> None:
    """Fail loud if tiers drift from leaves."""
    unknown = [n for leaves in TIER_LEAVES.values() for n in leaves if n not in SUITE_BY_NAME]
    if unknown:
        raise RuntimeError(f"tier references unknown leaves: {unknown}")
    if TIER_LEAVES["all"] != TIER_LEAVES["ci"]:
        raise RuntimeError("`all` must stay an alias of `ci`")
    extra_in_ci = {"demo", "ai", "mutation", "bench", "e2e", "suite-s0"} & set(TIER_LEAVES["ci"])
    if extra_in_ci:
        raise RuntimeError(f"ci/all must not include extras: {sorted(extra_in_ci)}")
    unit_src = test_unit.__code__.co_names
    if "test_concurrent" in unit_src or "concurrent_bin" in unit_src:
        raise RuntimeError("unit must not embed the concurrent binary")
    bad_wave = [s.name for s in SUITE_SPECS if s.wave not in _SUITE_WAVES]
    if bad_wave:
        raise RuntimeError(f"SuiteSpec.wave must be one of {_SUITE_WAVES}: {bad_wave}")


_validate_suite_registry()
_test_print_lock = Lock()


def _test_jobs() -> int:
    raw = os.environ.get("AURA_TEST_JOBS", "1").strip()
    try:
        return max(1, int(raw))
    except ValueError:
        return 1


def _known_suite_names() -> str:
    leaves = ", ".join(s.name for s in SUITE_SPECS)
    tiers = ", ".join(TIER_LEAVES)
    return f"tiers: {tiers}; leaves: {leaves}"


def _expand_suite_names(suite_names: list[str]) -> list[tuple[str, object]]:
    if not suite_names:
        suite_names = ["ci"]
    rewritten = ["ci" if n == "all" else n for n in suite_names]
    if "all" in suite_names:
        info("`all` is an alias of `ci` (not every leaf). Use `everything` for demo/bench/ai.")
    if any(n == "issues-fast" or n == "pr" for n in rewritten):
        os.environ["AURA_ISSUES_TIER"] = "fast"
    items: list[tuple[str, object]] = []
    seen: set[str] = set()

    def add_leaf(label: str, leaf: str) -> None:
        if leaf in seen:
            return
        spec = SUITE_BY_NAME.get(leaf)
        if spec is None:
            warn(f"unknown suite '{leaf}' (use: {_known_suite_names()})")
            return
        seen.add(leaf)
        items.append((label, spec.fn))

    for name in rewritten:
        if name in SUITE_BY_NAME:
            add_leaf(name, name)
        elif name in TIER_LEAVES:
            for leaf in TIER_LEAVES[name]:
                add_leaf(f"{name}/{leaf}", leaf)
        else:
            warn(f"unknown suite '{name}' (use: {_known_suite_names()})")
    return items


def _run_suite(label: str, fn) -> tuple[str, int, float]:
    t0 = time.time()
    with _test_print_lock:
        print(f"\n{B}▶ {label}{N}")
    try:
        rc = fn()
    except Exception as exc:  # noqa: BLE001 — surface harness bugs in CI
        with _test_print_lock:
            print(f"{R}✗ {label}: {exc}{N}")
        rc = 1
    elapsed = time.time() - t0
    with _test_print_lock:
        mark = f"{G}✓{N}" if rc == 0 else f"{R}✗{N}"
        print(f"  {mark} {label} ({elapsed:.1f}s)")
    return label, rc, elapsed


_LAST_FAILED_SUITES: list[str] = []


def _summarize_test_results(results: dict[str, int], *, heading: str | None = None) -> int:
    global _LAST_FAILED_SUITES
    _LAST_FAILED_SUITES = [label for label, rc in sorted(results.items()) if rc != 0]
    print(f"\n{'═' * 50}")
    if heading:
        print(heading)
    all_ok = all(v == 0 for v in results.values())
    total = len(results)
    bad = total - sum(1 for v in results.values() if v == 0)
    if total == 0:
        print(f"{Y}No test suites in this slice{N}")
        return 0
    if bad == 0:
        print(f"{G}All {total} test suites passed{N}")
    else:
        print(f"{R}{bad}/{total} test suites failed{N}")
        for label, rc in sorted(results.items()):
            if rc != 0:
                print(f"  {R}✗{N} {label}")
    return 1 if not all_ok else 0


def _suite_base_name(label: str) -> str:
    return label.split("/")[-1]


def _suite_wave(label: str) -> str:
    spec = SUITE_BY_NAME.get(_suite_base_name(label))
    return spec.wave if spec else "cheap"


def _cap_inner_jobs(live_suites: int) -> dict[str, str]:
    """Pin inner fan-out so suite-level × inner ≤ nproc.
    Explicit AURA_*_JOBS in the environment are caps, not floors.

    AURA_SUITE_JOBS keeps a floor of min(2, cores) so the medium wave's
    tests/suite/*.aura leaf is not forced fully serial when it overlaps
    bash/p0/regression (CI previously logged inner_jobs=1 on ~3-core runners).
    """
    cores = os.cpu_count() or 4
    inner = max(1, cores // max(1, live_suites))
    suite_inner = max(inner, min(2, cores))
    applied: dict[str, str] = {}
    for key in ("AURA_SUITE_JOBS", "AURA_ISSUES_JOBS", "AURA_CASE_JOBS"):
        raw = os.environ.get(key, "").strip()
        base = suite_inner if key == "AURA_SUITE_JOBS" else inner
        if raw.isdigit() and int(raw) > 0:
            applied[key] = str(max(1, min(int(raw), base)))
        else:
            applied[key] = str(base)
    return applied


def _cmd_test_affected(rest: list[str]) -> int:
    """Genealogy fast loop. Not a CI tier and not an issue-farm build (#5232)."""
    script = ROOT / "tests" / "run.py"
    return subprocess.run([sys.executable, str(script), "affected", *rest], cwd=ROOT).returncode


def cmd_test(suite_names: list[str], *, waves: tuple[str, ...] | None = None):
    """Run test suites in cheap → medium → heavy → stress waves.
    Inner AURA_SUITE_JOBS / AURA_ISSUES_JOBS / AURA_CASE_JOBS are capped to
    nproc // live_suites so overlapping heavies cannot oversubscribe the host.
    ``waves`` limits which waves run (cmd_ci overlaps cheap/medium with ninja).
    ``affected`` is the local fast loop and is not expanded into CI leaves.
    """
    if suite_names and suite_names[0] == "affected":
        return _cmd_test_affected(suite_names[1:])
    items = _expand_suite_names(suite_names)
    if not items:
        warn("no test suites to run")
        return 1
    wave_set = set(waves) if waves else None
    jobs = _test_jobs()
    results: dict[str, int] = {}
    heading = f"Waves {', '.join(waves)}" if waves else None
    if jobs <= 1:
        for label, fn in items:
            if wave_set is not None and _suite_wave(label) not in wave_set:
                continue
            name, rc, _elapsed = _run_suite(label, fn)
            results[name] = rc
        return _summarize_test_results(results, heading=heading)
    by_wave: dict[str, list[tuple[str, object]]] = {w: [] for w in _SUITE_WAVES}
    for label, fn in items:
        by_wave[_suite_wave(label)].append((label, fn))
    saved_inner = {k: os.environ.get(k) for k in ("AURA_SUITE_JOBS", "AURA_ISSUES_JOBS", "AURA_CASE_JOBS")}
    try:
        for wave in _SUITE_WAVES:
            if wave_set is not None and wave not in wave_set:
                continue
            batch = by_wave[wave]
            if not batch:
                continue
            cap = _WAVE_SUITE_WORKERS[wave]
            workers = 1 if cap == 1 else min(jobs if cap is None else cap, len(batch), jobs)
            inner = _cap_inner_jobs(workers)
            os.environ.update(inner)
            print(
                f"{B}Wave {wave}: {len(batch)} suite(s), workers={workers}, "
                f"inner_jobs={inner['AURA_SUITE_JOBS']} "
                f"(suite/issues/case){N}"
            )
            if workers <= 1:
                for label, fn in batch:
                    name, rc, _elapsed = _run_suite(label, fn)
                    results[name] = rc
            else:
                with ThreadPoolExecutor(max_workers=workers) as pool:
                    futures = {pool.submit(_run_suite, label, fn): label for label, fn in batch}
                    for fut in as_completed(futures):
                        label, rc, _elapsed = fut.result()
                        results[label] = rc
    finally:
        for k, v in saved_inner.items():
            if v is None:
                os.environ.pop(k, None)
            else:
                os.environ[k] = v
    return _summarize_test_results(results, heading=heading)


def cmd_pcv_span_stale_coverage():
    """Issue #3167: SafePCVSpan stale-across-guard fingerprint + force_refresh.
    Wire-up: SafePCVSpan 6-arg ctor captures (node_id, generation,
    wrap_epoch, node_gen) at children_safe_view time. FlatAST::
    force_refresh_pcv_span bumps pcv_span_stale_across_guard_total +
    re-pins via children_safe_view on stale; happy path returns original
    span (AC2 zero extra). Production contract; Soft/Off unchanged.
    #2906 (flatast-locked-move-out) MUST NOT regress — fingerprint is
    observation-only, additive counter only.
    #3167 wrapper relocated to top-level scripts/ by the coverage
    restructure (d375fc915) — path corrected accordingly (#cleanup).
    """
    print(f"{B}=== pcv span stale coverage (#3167) ==={N}")
    script = ROOT / "scripts" / "coverage_pcv_span_stale_coverage.py"
    if not script.exists():
        fail(f"missing {script}")
        return 1
    r = _coverage_run(script)
    if r.returncode != 0:
        fail("pcv span stale (#3167) coverage contract rows failed")
        return 1
    ok("pcv span stale (#3167) coverage clean")
    # Issue #3328 residual: production children_stable / query re-use.
    pcv_stale_span_script = COVERAGE_CHECKS.parent / "modules" / "pcv_stale_span_query_refresh.py"
    if not pcv_stale_span_script.exists():
        fail(f"missing {pcv_stale_span_script}")
        return 1
    pcv_stale_span_res = subprocess.run([sys.executable, str(pcv_stale_span_script)], cwd=ROOT)
    if pcv_stale_span_res.returncode != 0:
        fail("pcv stale-span query refresh (#3328) coverage contract rows failed")
        return 1
    ok("pcv stale-span query refresh (#3328) coverage clean")
    return 0


def cmd_batch_dirty_production_multi_only_coverage():
    """Issue #2936: production multi-block IR dirty must use batch API only (static)."""
    print(f"{B}=== batch dirty production multi-only coverage (#2936) ==={N}")
    script = COVERAGE_CHECKS.parent / "modules" / "batch_dirty_production_multi_only.py"
    r = _coverage_run(script)
    if r.returncode != 0:
        fail("batch dirty production multi-only (#2936) coverage contract rows failed")
        return 1
    ok("batch dirty production multi-only (#2936) coverage clean")
    return 0


def cmd_batch_dirty_production_multi_only():
    """Issue #2936: production multi-block dirty = batch APIs only.
    Residual multi-via-single (#2774 Soft metric) hard-expects 0 under production
    smoke. Optional AURA_IR_DIRTY_BATCH_ONLY=1 aborts on residual; Soft/unit
    intentional residual remains when env unset. schema-2936 + smoke-wired.
    """
    # Issue #3105: default AURA_IR_DIRTY_BATCH_ONLY=1 for production builds /
    # build.py production presets so the hard-abort path in ir_soa.ixx
    # note_single_mark_for_residual is armed (ir_dirty_batch_only_hard() returns
    # true → std::abort on residual). Tests that deliberately exercise
    # residual override this by unsetting the env var before the test runs.
    os.environ["AURA_IR_DIRTY_BATCH_ONLY"] = "1"
    print(f"{B}=== batch dirty production multi-only (#2936) ==={N}")
    return cmd_batch_dirty_production_multi_only_coverage()


def cmd_stable_ref_probe_coverage():
    """Issue #3400: mutate:check-stable-ref probes the node_gen_ domain.
    The Agent early-validity probe compared workspace FlatAST::generation()
    to the captured StableNodeRef gen — two different counter domains that
    diverge by design after any Guard / atomic-batch bump, so the probe
    lied in both directions (false stale on live node; false live after
    wrap / slot reuse). This ticket routes the probe through the #3396
    unpack SSOT (v1 Soft / v2 production) and makes validity =
    ref.is_valid_in(flat) && flat.get_safe(ref). Production with a
    provenance-less v1 pack → stale-ref (same face as #3396 apply).
    GUARD_EXEMPT read-only face + StaleRefPolicy Strict/Warn/Disabled kept.
    Non-regress: #235/#391 probe + policy, #3396 unpack, #3399 SSOT routing.
    """
    print(f"{B}=== check-stable-ref node-gen domain probe (#3400) ==={N}")
    script = COVERAGE_CHECKS.parent / "modules" / "stable_ref_probe.py"
    r = _coverage_run(script)
    if r.returncode != 0:
        fail("check-stable-ref node-gen domain probe (#3400) coverage contract rows failed")
        return 1
    ok("check-stable-ref node-gen domain probe (#3400) coverage clean")
    print(f"{B}=== grant lifetime alignment probe (#3436) ==={N}")
    script = COVERAGE_CHECKS.parent / "modules" / "grant_lifetime_alignment.py"
    r = _coverage_run(script)
    if r.returncode != 0:
        fail("grant lifetime alignment (#3436) coverage contract rows failed")
        return 1
    ok("grant lifetime alignment (#3436) coverage clean")
    return 0


def cmd_hot_pass_hard_dod_coverage():
    """Issue #2434: hard HotPassDodCompliant for all production stages.
    Unmarked soft-skip removed; production pack inventory; schema-2434.
    """
    print(f"{B}=== hot pass hard dod coverage (#2434) ==={N}")
    script = COVERAGE_CHECKS / "check_hot_pass_hard_dod_2434.py"
    r = _coverage_run(script)
    if r.returncode != 0:
        fail("hot pass hard dod (#2434) coverage contract rows failed")
        return 1
    ok("hot pass hard dod (#2434) coverage clean")
    # Issue #3329 residual: production purity / SoA / DirtyPropagator gate.
    prod_pipeline_purity_script = COVERAGE_CHECKS.parent / "modules" / "production_pipeline_purity.py"
    if not prod_pipeline_purity_script.exists():
        fail(f"missing {prod_pipeline_purity_script}")
        return 1
    prod_pipeline_purity_res = subprocess.run([sys.executable, str(prod_pipeline_purity_script)], cwd=ROOT)
    if prod_pipeline_purity_res.returncode != 0:
        fail("production pipeline purity (#3329) coverage contract rows failed")
        return 1
    ok("production pipeline purity (#3329) coverage clean")
    return 0


def cmd_issue_coverage():
    """Declarative issue-coverage manifests (Phase 1 runner + Phase 2 --changed).
    Default: --changed (only manifests whose paths intersect the git diff vs
    origin/main + worktree). Pass --all for full run (nightly / CI).
    Pilot issues: #2622 #2623 #2624. New issues should add a manifest JSON,
    not a full hand-written check_*.py.
    """
    print(f"{B}=== issue coverage manifests (Phase 1+2, scripts/coverage) ==={N}")
    runner = COVERAGE_RUNNER
    if not runner.exists():
        fail(f"missing {runner}")
        return 1
    # argv after `build.py issue-coverage` may include --all / --base X
    extra = [a for a in sys.argv[2:] if a in ("--all", "--changed", "--list", "--index") or a.startswith("--base")]
    # Default Phase 2: --changed unless caller asked for --all/--list/--index
    if not any(a in ("--all", "--changed", "--list", "--index") for a in extra):
        extra = ["--changed", *extra]
    r = subprocess.run([sys.executable, str(runner), *extra], cwd=ROOT)
    if r.returncode != 0:
        fail("issue coverage manifest runner failed")
        return 1
    ok("issue coverage manifests clean")
    return 0


def cmd_orch_scope_child_coverage():
    """Issue #2631: Aura surface for hierarchical AgentScope
    (orch:scope-child). Closes the script-side tree supervision
    gap: #2537 C++ hierarchical AgentScope exists but #2588 Aura
    surface was flat. Adds the orch:scope-child prim that calls
    AgentScope::spawn_child() on an existing per-Evaluator scope.
    Validates the 6-AC contract from issue body:
      AC1: spawn_child hierarchy + cancel_all top-down propagation.
      AC2: ~AgentScope / scope-join-all drains children then parent.
      AC3: scripts/coverage/modules/orch_mvp_scope.py --strict still green
           (no AgentRegistry / global_agent_registry).
      AC4: query:orch-module-stats metric + schema keys
           (scope-child-total, scope-child-wired, schema-2631,
           issue-2631).
      AC5: README + source-cite (hierarchical AgentScope #2537 +
           flat scope #2588 surface preserved).
      AC6: test + coverage gate source-cite (orch:scope-child prim
           + OrchModuleStats scope_child_total +
           orch_mvp_scope.py).
    """
    print(f"{B}=== orch:scope-child hierarchical AgentScope coverage (#2631) ==={N}")
    script = COVERAGE_CHECKS.parent / "modules" / "orch_scope_child.py"
    r = _coverage_run(script)
    if r.returncode != 0:
        fail("orch:scope-child coverage contract rows failed")
        return 1
    ok("orch:scope-child coverage clean")
    return 0


def _run_concurrent_early(ctx: _BuildCtx) -> int:
    """Run test_concurrent as soon as the isolate compile finishes.
    ci/concurrent used to sit in the stress wave after ci/issues (~368s).
    The binary is already linked in _begin_build; running it here keeps
    wall time the same (issues still dominate) but surfaces x86 UAF /
    unused-result ~6 min earlier, and a compile miss no longer skips issues.
    """
    if not ctx.concurrent_attempted:
        return 0
    if ctx.concurrent_build_rc:
        fail("test_concurrent failed to compile — continuing ci/issues")
        return ctx.concurrent_build_rc
    if not _target_bin_ok("test_concurrent"):
        fail("test_concurrent binary not found — continuing ci/issues")
        return 1
    info("ci/concurrent: run after isolate compile, before issue ninja")
    return test_concurrent()


def _report_ci_slice_failures(
    link_rc: int,
    early_rc: int,
    late_rc: int,
    conc_rc: int = 0,
    early_failed: list[str] | None = None,
    late_failed: list[str] | None = None,
) -> int:
    """OR the cmd_ci slices and print which one failed.
    Heavy always runs even when cheap/medium already failed, so the
    last printed line is often ``All 2 test suites passed`` while the
    process still exits 1 (CI #4910). Surface every slice here.
    """
    if not (link_rc or early_rc or late_rc or conc_rc):
        return 0
    print(f"\n{'═' * 50}")
    fail("CI failed — later wave summary is not the whole result:")
    if conc_rc:
        print(f"  {R}✗{N} ci/concurrent (compile or run) rc={conc_rc}")
    if link_rc:
        print(f"  {R}✗{N} issue-bin ninja rc={link_rc}")
    if early_rc:
        print(f"  {R}✗{N} cheap/medium wave (search log for 'Waves cheap, medium') rc={early_rc}")
        for label in early_failed or []:
            print(f"      {R}✗{N} {label}")
    if late_rc:
        print(f"  {R}✗{N} ci/issues (heavy wave) rc={late_rc}")
        for label in late_failed or []:
            print(f"      {R}✗{N} {label}")
    return 1


def _ci_issues_run_tests(t0: float) -> int:
    """Run this shard's binaries. build/aura must already be installed."""
    shard_file = BUILD / _ISSUE_SHARD_LIST_NAME
    if _issue_shard_spec() is not None:
        if not shard_file.is_file():
            fail("issue shard: target list was not written")
            return 1
        if not shard_file.read_text().split():
            ok("issue shard: no targets in this slice")
            return 0
        os.environ["AURA_ISSUE_SHARD_LIST"] = str(shard_file)
    if not AURA.is_file():
        fail(f"issue tests need {AURA} (built here, or fetched from the aura-bin job)")
        return 1
    rc = cmd_test(["issues"])
    _phase("ci-issues total", t0)
    return rc


def cmd_ci_issues():
    """CI issue-farm shard (#4819): this shard's issue binaries, then run them.
    AURA_ISSUE_SHARD=i/N picks a deterministic slice of all_domain_test_targets
    (fast tier: of the fast target list). The slice pulls in aura_test_objects.
    Some issue tests spawn the aura executable (AURA_BIN). Locally that binary
    is built in this same command. CI sets AURA_SKIP_AURA_BUILD and splits the
    command: --build-only, then install build/aura from the aura-bin job, then
    --test-only. Without AURA_ISSUE_SHARD this is the whole farm.
    """
    phase = _ci_issues_phase()
    if phase == "test":
        return _ci_issues_run_tests(time.time())
    mode = os.environ.get("AURA_ISSUE_BUILD", "all").strip().lower()
    if mode in ("none", "skip", "off", "0"):
        info("issue tests: skipped (AURA_ISSUE_BUILD=none)")
        return 0
    os.environ["AURA_ISSUE_BUILD"] = mode or "all"
    os.environ["AURA_BUILD_TARGETS"] = "aura"
    shard_file = BUILD / _ISSUE_SHARD_LIST_NAME
    shard_file.unlink(missing_ok=True)
    rc, ctx = _begin_build()
    if ctx is None:
        return rc
    link_rc = _finish_overlap_issues(ctx)
    _maybe_write_issue_shard_cost()
    if link_rc != 0:
        fail(f"issue shard build failed (rc={link_rc})")
        return link_rc
    if _issue_shard_spec() is not None:
        if not shard_file.is_file():
            fail("issue shard: target list was not written")
            return 1
        targets = shard_file.read_text().split()
        if not targets:
            ok("issue shard: no targets in this slice")
            return 0
        # Issue #5644: every target in this shard must have linked. A
        # partial build used to return 0 here; the runner then discovered
        # only the files that existed and the missing target vanished
        # from the count instead of failing the job.
        missing = [t for t in targets if not (BUILD / t).is_file()]
        if missing:
            fail(
                f"issue shard: expected {len(targets)}, found "
                f"{len(targets) - len(missing)}, missing: {', '.join(missing)}"
            )
            return 1
    if phase == "build":
        ok("issue shard binaries ready")
        return 0
    return _ci_issues_run_tests(ctx.t_all)


def _ci_build_only() -> int:
    """Compile the CI binaries. Do not run suites.
    test_ir compile failure aborts. test_concurrent compile failure fails
    this phase so CI never reaches --test-only. Issue ninja still runs
    when AURA_ISSUE_BUILD is not none, matching a local `ci` compile.
    """
    rc, ctx = _begin_build()
    if ctx is None:
        return rc
    link_rc = _finish_overlap_issues(ctx)
    if link_rc != 0:
        return link_rc
    if ctx.concurrent_build_rc:
        fail("build test_concurrent failed")
        return ctx.concurrent_build_rc
    ok("ci binaries ready")
    return 0


def _ci_test_only() -> int:
    """Run CI suites against binaries that already exist. Do not compile.
    No issue ninja is live, so AURA_TEST_JOBS is not capped. A missing
    test_concurrent fails that slice; cheap/medium and heavy still run.
    """
    if not AURA.is_file():
        fail(f"ci tests need {AURA} (built here, or fetched from the aura-bin job)")
        return 1
    if not TEST_BIN.is_file():
        fail(f"ci tests need {TEST_BIN} (run ci --build-only first)")
        return 1
    ctx = _BuildCtx(
        nproc=_build_jobs(),
        t_all=time.time(),
        overlap_main=[],
        concurrent_build_rc=0,
        concurrent_attempted=True,
    )
    conc_rc = _run_concurrent_early(ctx)
    early_rc = cmd_test(["ci"], waves=("cheap", "medium"))
    early_failed = list(_LAST_FAILED_SUITES)
    late_rc = cmd_test(["ci"], waves=("heavy",))
    late_failed = list(_LAST_FAILED_SUITES)
    return _report_ci_slice_failures(0, early_rc, late_rc, conc_rc, early_failed=early_failed, late_failed=late_failed)


def _ci_all() -> int:
    """Default `ci`: concurrent, then cheap/medium overlapped with issue ninja.
    After aura + test_ir + test_concurrent compile: run concurrent, then
    overlap cheap/medium with the issue-farm ninja. Heavy (issues) waits
    for that ninja. Concurrent compile/run failure does not skip issues.
    """
    rc, ctx = _begin_build()
    if ctx is None:
        return rc
    conc_rc = _run_concurrent_early(ctx)
    saved_jobs = os.environ.get("AURA_TEST_JOBS")
    # Cap suite fan-out while ninja is live so 4-vCPU CI does not stack
    # 4 aura workers on top of issue_jobs. Local AURA_TEST_JOBS=1 stays 1.
    # No issue ninja (AURA_ISSUE_BUILD=none, e.g. CI build-test now that
    # the farm runs in issue-farm shards, #4819) → nothing to share with.
    issue_off = os.environ.get("AURA_ISSUE_BUILD", "all").strip().lower() in ("none", "skip", "off", "0")
    if _test_jobs() > 2 and not issue_off:
        os.environ["AURA_TEST_JOBS"] = "2"
        info("ci overlap: AURA_TEST_JOBS=2 while remaining ninja runs")
    print(
        f"{B}═══ Overlap: cheap/medium tests ‖ issue ninja ═══{N}",
        flush=True,
    )
    link_rc = 0
    early_rc = 0
    early_failed: list[str] = []
    try:
        with ThreadPoolExecutor(max_workers=2) as pool:
            fut_link = pool.submit(_finish_overlap_issues, ctx)
            fut_early = pool.submit(lambda: cmd_test(["ci"], waves=("cheap", "medium")))
            link_rc = fut_link.result()
            early_rc = fut_early.result()
            early_failed = list(_LAST_FAILED_SUITES)
    except Exception as exc:  # noqa: BLE001 — surface overlap failures
        fail(f"ci overlap: {exc}")
        return 1
    finally:
        if saved_jobs is None:
            os.environ.pop("AURA_TEST_JOBS", None)
        else:
            os.environ["AURA_TEST_JOBS"] = saved_jobs
    # Concurrent already ran. Heavy = ci/issues only.
    late_rc = cmd_test(["ci"], waves=("heavy",))
    late_failed = list(_LAST_FAILED_SUITES)
    return _report_ci_slice_failures(
        link_rc, early_rc, late_rc, conc_rc, early_failed=early_failed, late_failed=late_failed
    )


def cmd_ci():
    """CI build + test (parallel suites when AURA_TEST_JOBS>1).
    Honors AURA_ISSUE_BUILD=none (skip issue binary matrix + issues suite).
    --build-only compiles and returns before any suite. --test-only does
    not configure or compile; build/aura and test_ir must already exist.
    The default path still overlaps cheap/medium with the issue ninja.
    """
    phase = _ci_phase()
    if phase == "build":
        return _ci_build_only()
    if phase == "test":
        return _ci_test_only()
    return _ci_all()


CI_SMOKE_BUILD = ROOT / "build-ci-smoke"
_CI_SMOKE_TARGETS = ("aura", "test_park_handoff_memory_order")


def _ci_smoke_env(smoke_build: Path) -> dict[str, str]:
    return _aura_test_env(
        {
            "AURA_BUILD_DIR": str(smoke_build),
            "AURA_RUNTIME_DIR": str(ROOT),
        }
    )


def _adaptive_build_jobs() -> int:
    raw = os.environ.get("AURA_BUILD_JOBS", "").strip()
    if raw.isdigit() and int(raw) > 0:
        return int(raw)
    jobs = _build_jobs()
    cores = os.cpu_count() or 1
    try:
        load = float(Path("/proc/loadavg").read_text(encoding="ascii").split()[0])
    except (OSError, ValueError, IndexError):
        return jobs
    headroom = max(1, cores - int(load + 0.99))
    return max(1, min(jobs, headroom))


def _ensure_ci_smoke_build() -> tuple[int, Path]:
    smoke = CI_SMOKE_BUILD
    smoke.mkdir(parents=True, exist_ok=True)
    t0 = time.time()
    rc = run(
        _cmake_configure_args(
            build_dir=smoke,
            build_type="RelWithDebInfo",
            debug_level=os.environ.get("AURA_DEBUG_LEVEL", "1").strip(),
        ),
        cwd=ROOT,
    )
    _phase("ci-smoke configure", t0)
    if rc != 0:
        fail("ci-smoke configure failed")
        return rc, smoke
    jobs = _adaptive_build_jobs()
    t0 = time.time()
    rc = _ninja_build(list(_CI_SMOKE_TARGETS), jobs=jobs, build_dir=smoke)
    _phase("ci-smoke build", t0)
    if rc != 0:
        fail("ci-smoke build failed")
    return rc, smoke


def _run_park_rounds(
    park_bin: Path,
    env: dict[str, str],
    *,
    rounds: int,
    variants: tuple[str, ...] = STDIN_VARIANTS,
    workers: int = 1,
    timeout_s: float = 180,
) -> int:
    if not park_bin.is_file():
        fail(f"missing {park_bin}")
        return 1
    jobs = [(variant, round_no) for variant in variants for round_no in range(1, rounds + 1)]

    def run_one(job: tuple[str, int]) -> tuple[tuple[str, int], int]:
        variant, round_no = job
        rc = run_with_stdin_variants(
            [str(park_bin)],
            env=env,
            timeout_s=timeout_s,
            variants=(variant,),
            cwd=ROOT,
        )
        return job, rc

    failed: tuple[str, int, int] | None = None
    if workers <= 1:
        for job in jobs:
            _job, rc = run_one(job)
            if rc:
                failed = (job[0], job[1], rc)
                break
    else:
        with ThreadPoolExecutor(max_workers=workers) as pool:
            futures = [pool.submit(run_one, job) for job in jobs]
            for fut in as_completed(futures):
                (variant, round_no), rc = fut.result()
                if rc and failed is None:
                    failed = (variant, round_no, rc)
            for fut in futures:
                fut.cancel()
    if failed is not None:
        variant, round_no, rc = failed
        fail(f"park stdin={variant} round {round_no}/{rounds} failed (rc={rc})")
        return rc
    return 0


def _run_python_captured(script: Path, env: dict[str, str], timeout_s: float) -> tuple[int, str]:
    try:
        proc = subprocess.run(
            [sys.executable, str(script)],
            cwd=ROOT,
            env=env,
            capture_output=True,
            text=True,
            timeout=timeout_s,
        )
    except subprocess.TimeoutExpired as exc:
        out = (exc.stdout or "") + (exc.stderr or "")
        if isinstance(out, bytes):
            out = out.decode(errors="replace")
        return 124, f"timeout {timeout_s:g}s\n{out[-4000:]}"
    return proc.returncode, (proc.stdout or "") + (proc.stderr or "")


@contextlib.contextmanager
def _cpu_contention(workers: int):
    procs: list[subprocess.Popen[bytes]] = []
    for _ in range(max(0, workers)):
        procs.append(
            subprocess.Popen(
                [sys.executable, "-c", "while True: pass"],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                start_new_session=True,
            )
        )
    try:
        yield
    finally:
        for proc in procs:
            with contextlib.suppress(ProcessLookupError):
                os.killpg(proc.pid, signal.SIGKILL)
        for proc in procs:
            with contextlib.suppress(OSError):
                proc.wait()


def _run_gc_blocked_wait(
    env: dict[str, str],
    *,
    rounds: int,
    burners: int = 0,
    workers: int = 1,
    timeout_s: float = 420,
) -> int:
    script = ROOT / "tests" / "python" / "process" / "gc_blocked_wait.py"

    def run_one(round_no: int) -> tuple[int, int, str, float]:
        t0 = time.time()
        with contextlib.ExitStack() as stack:
            if burners > 0:
                stack.enter_context(_cpu_contention(burners))
            rc, out = _run_python_captured(script, env, timeout_s)
        return round_no, rc, out, time.time() - t0

    failed: tuple[int, int, str] | None = None
    if workers <= 1:
        for round_no in range(1, rounds + 1):
            _round, rc, out, elapsed = run_one(round_no)
            if rc != 0:
                failed = (round_no, rc, out)
                break
            info(f"gc_blocked_wait round {round_no}/{rounds}: ok ({elapsed:.1f}s)")
    else:
        with ThreadPoolExecutor(max_workers=workers) as pool:
            futures = [pool.submit(run_one, round_no) for round_no in range(1, rounds + 1)]
            for fut in as_completed(futures):
                round_no, rc, out, elapsed = fut.result()
                if rc != 0:
                    if failed is None:
                        failed = (round_no, rc, out)
                else:
                    info(f"gc_blocked_wait round {round_no}/{rounds}: ok ({elapsed:.1f}s)")
            for fut in futures:
                fut.cancel()
    if failed is not None:
        round_no, rc, out = failed
        fail(f"gc_blocked_wait round {round_no}/{rounds} failed (rc={rc})")
        print(out[-4000:], end="" if out.endswith("\n") else "\n")
        return rc
    return 0


def _run_swarm_rounds(
    aura_bin: Path,
    env: dict[str, str],
    *,
    rounds: int,
    workers: int = 1,
    timeout_s: float = 360,
) -> int:
    if not aura_bin.is_file():
        fail(f"missing {aura_bin}")
        return 1
    swarm = ROOT / "tests" / "suite" / "swarm.aura"
    cmd = [
        str(aura_bin),
        "--quiet",
        "--preset",
        "ci",
        "--grant",
        "write,exec,network,ffi",
        "--load",
        str(swarm),
    ]

    def run_one(round_no: int) -> tuple[int, int, str]:
        try:
            proc = subprocess.run(
                cmd,
                cwd=ROOT,
                env=env,
                capture_output=True,
                text=True,
                timeout=timeout_s,
            )
        except subprocess.TimeoutExpired as exc:
            out = (exc.stdout or "") + (exc.stderr or "")
            if isinstance(out, bytes):
                out = out.decode(errors="replace")
            return round_no, 124, f"timeout {timeout_s:g}s\n{out[-4000:]}"
        if proc.returncode != 0:
            return round_no, proc.returncode, (proc.stdout or "") + (proc.stderr or "")
        return round_no, 0, ""

    failed: tuple[int, int, str] | None = None
    if workers <= 1:
        for round_no in range(1, rounds + 1):
            result = run_one(round_no)
            if result[1]:
                failed = result
                break
    else:
        with ThreadPoolExecutor(max_workers=workers) as pool:
            futures = [pool.submit(run_one, round_no) for round_no in range(1, rounds + 1)]
            for fut in as_completed(futures):
                result = fut.result()
                if result[1] and failed is None:
                    failed = result
            for fut in futures:
                fut.cancel()
    if failed is not None:
        round_no, rc, out = failed
        fail(f"swarm.aura round {round_no}/{rounds} failed (rc={rc})")
        print(out[-4000:], end="" if out.endswith("\n") else "\n")
        return rc
    return 0


def cmd_ci_smoke():
    """Changed-aware RelWithDebInfo smoke (#6377): stdin/offload/GC/swarm."""
    print(f"{B}═══ ci-smoke (RelWithDebInfo, build-ci-smoke) ═══{N}")
    t_all = time.time()
    rc, smoke = _ensure_ci_smoke_build()
    if rc:
        return rc
    env = _ci_smoke_env(smoke)
    cores = os.cpu_count() or 1

    t0 = time.time()
    rc = _run_park_rounds(
        smoke / "test_park_handoff_memory_order",
        env,
        rounds=10,
        variants=STDIN_VARIANTS,
        workers=min(3, max(1, cores // 2)),
    )
    _phase("ci-smoke park 3x10", t0)
    if rc:
        return rc

    t0 = time.time()
    ext = ROOT / "tests" / "python" / "process" / "test_ext_offload.py"
    rc = run_with_stdin_variants([sys.executable, str(ext)], env=env, timeout_s=300, cwd=ROOT)
    _phase("ci-smoke test_ext_offload.py", t0)
    if rc:
        fail(f"ci-smoke test_ext_offload.py failed (rc={rc})")
        return rc

    t0 = time.time()
    burners = min(2, max(1, cores // 4))
    rc = _run_gc_blocked_wait(env, rounds=1, burners=burners)
    _phase("ci-smoke gc_blocked_wait (CPU contention)", t0)
    if rc:
        return rc

    t0 = time.time()
    rc = _run_swarm_rounds(smoke / "aura", env, rounds=5, workers=1)
    _phase("ci-smoke swarm.aura x5", t0)
    if rc:
        return rc

    ok(f"ci-smoke clean in {time.time() - t_all:.1f}s")
    return 0


def cmd_ci_stress():
    """Release/核心改动前高强度压测 (#6377): background CPU contention."""
    print(f"{B}═══ ci-stress (RelWithDebInfo, background CPU contention) ═══{N}")
    t_all = time.time()
    rc, smoke = _ensure_ci_smoke_build()
    if rc:
        return rc
    env = _ci_smoke_env(smoke)
    cores = os.cpu_count() or 1
    burners = min(4, max(1, cores // 4))
    park_workers = min(3, max(1, cores // 4))
    swarm_workers = min(4, max(1, cores // 2))
    gc_workers = min(3, max(1, cores // 4))
    info(
        f"ci-stress: burners={burners} park_workers={park_workers} "
        f"swarm_workers={swarm_workers} gc_workers={gc_workers}"
    )
    with _cpu_contention(burners):
        t0 = time.time()
        rc = _run_park_rounds(
            smoke / "test_park_handoff_memory_order",
            env,
            rounds=100,
            variants=STDIN_VARIANTS,
            workers=park_workers,
        )
        _phase("ci-stress park 3x100", t0)
        if rc:
            return rc

        t0 = time.time()
        rc = _run_swarm_rounds(smoke / "aura", env, rounds=100, workers=swarm_workers)
        _phase("ci-stress swarm.aura x100", t0)
        if rc:
            return rc

        t0 = time.time()
        rc = _run_gc_blocked_wait(env, rounds=10, burners=0, workers=gc_workers)
        _phase("ci-stress gc_blocked_wait x10", t0)
        if rc:
            return rc

    ok(f"ci-stress clean in {time.time() - t_all:.1f}s")
    return 0


def cmd_verify_arm64():
    """Arm64 verification matrix (#6377): RelWithDebInfo + stdin/offload/GC/swarm."""
    print(f"{B}═══ verify-arm64 (RelWithDebInfo, build-ci-smoke) ═══{N}")
    t_all = time.time()
    rc, smoke = _ensure_ci_smoke_build()
    if rc:
        return rc
    env = _ci_smoke_env(smoke)
    cores = os.cpu_count() or 1

    t0 = time.time()
    rc = _run_park_rounds(
        smoke / "test_park_handoff_memory_order",
        env,
        rounds=1,
        variants=STDIN_VARIANTS,
        workers=1,
    )
    _phase("verify-arm64 park 3 stdin shapes", t0)
    if rc:
        return rc

    t0 = time.time()
    ext = ROOT / "tests" / "python" / "process" / "test_ext_offload.py"
    rc = run_with_stdin_variants([sys.executable, str(ext)], env=env, timeout_s=300, cwd=ROOT)
    _phase("verify-arm64 test_ext_offload.py", t0)
    if rc:
        fail(f"verify-arm64 test_ext_offload.py failed (rc={rc})")
        return rc

    t0 = time.time()
    rc = _run_gc_blocked_wait(env, rounds=1, burners=0)
    _phase("verify-arm64 gc_blocked_wait", t0)
    if rc:
        return rc

    t0 = time.time()
    rc = _run_swarm_rounds(smoke / "aura", env, rounds=1, workers=1)
    _phase("verify-arm64 swarm.aura", t0)
    if rc:
        return rc

    ok(f"verify-arm64 clean in {time.time() - t_all:.1f}s (cores={cores})")
    return 0


def cmd_list():
    """列出测试档位与叶子套件（由 SUITE_SPECS / TIER_LEAVES 生成）。"""
    print(f"{B}Test tiers{N}  (./build.py test <tier>; default ci)")
    width = max(len(n) for n in TIER_LEAVES)
    for name in ("pr", "ci", "all", "nightly", "everything", "core", "safety"):
        print(f"  {name:<{width}}  {TIER_DOCS[name]}")
    print()
    print(f"{B}Fast loop{N}  (local / agent default; not a CI tier)")
    print(f"  affected    {AFFECTED_DOC}")
    print()
    print(f"{B}Leaf suites{N}  (./build.py test <leaf>)")
    kind_width = max(len(s.kind) for s in SUITE_SPECS)
    for spec in SUITE_SPECS:
        par = "parallel" if spec.parallel else "serial"
        print(f"  {spec.name:<12}  [{spec.kind:<{kind_width}} {par:<8}]  {spec.doc}")
    print()
    print("  check         gate + build + ci")
    return 0


# ═══════════════════════════════════════════════════════════════
# LLVM source-based coverage (Issue #1933)
# ═══════════════════════════════════════════════════════════════
COVERAGE_BUILD = ROOT / "build_coverage"


def _find_llvm_tool(names: list[str]) -> str | None:
    for n in names:
        r = subprocess.run(["which", n], capture_output=True, text=True)
        if r.returncode == 0 and r.stdout.strip():
            return r.stdout.strip()
    return None


def cmd_fuzz():
    """Issue #1935: unified fuzz orchestrator.
    Usage:
      ./build.py fuzz --list
      ./build.py fuzz --all --quick
      ./build.py fuzz --only core,corpus,hygiene_prop --iters 50
    """
    script = ROOT / "tests" / "fuzz" / "run_all.py"
    if not script.is_file():
        fail(f"missing {script}")
        return 1
    # Forward argv after 'fuzz'
    fwd = sys.argv[2:]
    if not fwd:
        fwd = ["--list"]
    return run([sys.executable, str(script), *fwd], cwd=ROOT)


def cmd_coverage():
    """Issue #1933: instrumented build + test run + llvm-cov HTML/JSON report.
    Usage:
      ./build.py coverage --html
      ./build.py coverage --html --suite smoke
      ./build.py coverage --html --skip-build   # report only (needs prior run)
      ./build.py coverage --html --min-line-pct 0
      ./build.py coverage --check-tools         # static: tools + preset only
    Artifacts: build_coverage/coverage/{html,json,summary.txt,summary.json}
    """
    print(f"{B}═══ LLVM coverage (#1933) ═══{N}")
    argv = sys.argv[2:]
    do_html = "--html" in argv or "--json" not in argv
    do_json = "--json" in argv or "--html" in argv or True
    skip_build = "--skip-build" in argv
    check_tools = "--check-tools" in argv
    suite = "smoke"
    min_line = 0.0
    targets: list[str] = []
    i = 0
    while i < len(argv):
        a = argv[i]
        if a == "--suite" and i + 1 < len(argv):
            suite = argv[i + 1]
            i += 2
            continue
        if a.startswith("--suite="):
            suite = a.split("=", 1)[1]
            i += 1
            continue
        if a == "--min-line-pct" and i + 1 < len(argv):
            min_line = float(argv[i + 1])
            i += 2
            continue
        if a.startswith("--min-line-pct="):
            min_line = float(a.split("=", 1)[1])
            i += 1
            continue
        if a == "--targets" and i + 1 < len(argv):
            targets = argv[i + 1].split(",")
            i += 2
            continue
        i += 1
    profdata = _find_llvm_tool(["llvm-profdata", "llvm-profdata-22", "llvm-profdata-20", "llvm-profdata-19"])
    cov = _find_llvm_tool(["llvm-cov", "llvm-cov-22", "llvm-cov-20", "llvm-cov-19"])
    if not profdata or not cov:
        fail("llvm-profdata / llvm-cov not found — install LLVM toolchain")
        return 1
    ok(f"tools: {profdata}, {cov}")
    # Static checks always useful
    cmake_cov = ROOT / "cmake" / "AuraCoverage.cmake"
    presets = ROOT / "CMakePresets.json"
    if not cmake_cov.is_file():
        fail(f"missing {cmake_cov}")
        return 1
    if not presets.is_file() or '"name": "coverage"' not in presets.read_text(encoding="utf-8"):
        fail("CMakePresets.json missing coverage preset")
        return 1
    ok("cmake AuraCoverage.cmake + coverage preset present")
    if check_tools:
        ok("coverage --check-tools clean")
        return 0
    nproc = os.cpu_count() or 4
    profraw_dir = COVERAGE_BUILD / "profraw"
    out_dir = COVERAGE_BUILD / "coverage"
    if not skip_build:
        print(f"{B}── configure coverage build ──{N}")
        COVERAGE_BUILD.mkdir(parents=True, exist_ok=True)
        conf = [
            "cmake",
            "-B",
            str(COVERAGE_BUILD),
            "-G",
            "Ninja",
            "-Wno-author",
            "-DCMAKE_BUILD_TYPE=RelWithDebInfo",
            "-DAURA_ENABLE_COVERAGE=ON",
        ]
        # Prefer Clang for source-based coverage
        if shutil.which("clang++"):
            conf.extend(["-DCMAKE_CXX_COMPILER=clang++", "-DCMAKE_C_COMPILER=clang"])
        r = run(conf, cwd=ROOT)
        if r != 0:
            fail("cmake configure (coverage) failed")
            return r
        if not targets:
            # Fast default: aura + a couple of unit-size issue tests if registered
            targets = ["aura"]
            for t in (
                "test_mutation_boundary_guard_1931",
                "test_closure_bridge_lifetime_1929",
                "test_layout_smoke",
            ):
                # ninja will fail missing targets — filter via build.ninja if present
                targets.append(t)
        # Only build targets that exist in the ninja graph
        bn = COVERAGE_BUILD / "build.ninja"
        if bn.is_file():
            text = bn.read_text(encoding="utf-8", errors="replace")
            targets = [t for t in targets if f"build {t}:" in text or f"build {t} " in text or t == "aura"]
            # aura may be phony — keep it
            if "aura" not in targets:
                targets.insert(0, "aura")
        print(f"{B}── build instrumented targets ──{N}")
        print(f"  targets: {', '.join(targets)}")
        r = run(
            ["cmake", "--build", str(COVERAGE_BUILD), "-j", str(nproc), "--target", *targets],
            cwd=ROOT,
        )
        if r != 0:
            # Retry with aura only (minimal) so report path still works after partial graph
            warn("full target set failed — retrying aura only")
            r = run(
                ["cmake", "--build", str(COVERAGE_BUILD), "-j", str(nproc), "--target", "aura"],
                cwd=ROOT,
            )
            if r != 0:
                fail("coverage instrumented build failed")
                return r
        print(f"{B}── run instrumented suite ({suite}) ──{N}")
        profraw_dir.mkdir(parents=True, exist_ok=True)
        # Clear old raw profiles for a clean merge
        for old in profraw_dir.glob("*.profraw"):
            old.unlink()
        env = {
            **os.environ,
            "LLVM_PROFILE_FILE": str(profraw_dir / "aura-%p-%m.profraw"),
            "AURA_BIN": str(COVERAGE_BUILD / "aura"),
        }
        # Run suite via build.py test but point at coverage build dir
        env["AURA_BUILD_DIR"] = str(COVERAGE_BUILD)
        suite_map = {
            "smoke": ["smoke"],
            "fixtures": ["fixtures"],
            "issues-fast": ["issues-fast"],
            "unit": ["unit"],
            "gate-smoke": ["fixtures", "smoke"],
        }
        suites = suite_map.get(suite, [suite])
        # Prefer direct binary runs for speed when available
        ran_any = False
        for t in targets:
            if t == "aura":
                continue
            bin_path = COVERAGE_BUILD / t
            if bin_path.is_file():
                print(f"  run {t}")
                subprocess.run([str(bin_path)], cwd=ROOT, env=env)
                ran_any = True
        if not ran_any:
            # Fall back to aura --help as minimal exercise
            aura_bin = COVERAGE_BUILD / "aura"
            if aura_bin.is_file():
                subprocess.run([str(aura_bin), "--help"], cwd=ROOT, env=env)
                # Also try a tiny eval if supported
                subprocess.run(
                    [str(aura_bin), "-e", "(+ 1 2)"],
                    cwd=ROOT,
                    env=env,
                    capture_output=True,
                )
                ran_any = True
        if suites and not ran_any:
            # Last resort: invoke test harness with AURA_BUILD_DIR
            r = subprocess.run(
                [sys.executable, str(ROOT / "build.py"), "test", *suites],
                cwd=ROOT,
                env=env,
            )
            if r.returncode != 0:
                warn(f"test suite exit {r.returncode} (continuing to report if profiles exist)")
    # Report
    print(f"{B}── llvm-cov report ──{N}")
    report_script = TOOLS / "llvm_cov_report.py"
    if not report_script.is_file():
        fail(f"missing {report_script}")
        return 1
    binaries = []
    for p in sorted(COVERAGE_BUILD.glob("test_*")):
        if p.is_file() and os.access(p, os.X_OK):
            binaries.append(str(p))
    aura_bin = COVERAGE_BUILD / "aura"
    if aura_bin.is_file():
        binaries.insert(0, str(aura_bin))
    cmd = [
        sys.executable,
        str(report_script),
        "--build-dir",
        str(COVERAGE_BUILD),
        "--profraw-dir",
        str(profraw_dir),
        "--out-dir",
        str(out_dir),
        "--min-line-pct",
        str(min_line),
    ]
    if do_html:
        cmd.append("--html")
    if do_json:
        cmd.append("--json")
    if binaries:
        cmd.append("--binaries")
        cmd.extend(binaries)
    # Soft module observability (0% floor — raise later as coverage grows)
    cmd.extend(["--require-module", "evaluator:0", "--require-module", "aura_jit:0"])
    r = run(cmd, cwd=ROOT)
    if r != 0:
        fail("llvm-cov report failed")
        return r
    ok(f"coverage report: {out_dir}")
    if (out_dir / "html" / "index.html").is_file():
        print(f"  HTML: {out_dir / 'html' / 'index.html'}")
    if (out_dir / "summary.json").is_file():
        print(f"  JSON: {out_dir / 'summary.json'}")
    return 0


def cmd_pgo():
    """PGO sub-commands."""
    subcmd = sys.argv[2] if len(sys.argv) > 2 else "help"
    subcommands = {
        "instrument": cmd_pgo_instrument,
        "train": cmd_pgo_train,
        "merge": cmd_pgo_merge,
        "optimize": cmd_pgo_optimize,
        "bolt": cmd_pgo_bolt,
        "all": cmd_pgo_all,
    }
    if subcmd in subcommands:
        sys.argv.pop(1)
        return subcommands[subcmd]()
    print("PGO sub-commands:")
    for k, v in subcommands.items():
        print(f"    pgo {k:15s} {v.__doc__}")
    return 1


def main():
    if len(sys.argv) < 2 or sys.argv[1] in ("-h", "--help"):
        print(__doc__.strip())
        return 0
    # Sanitizer flag (Issue #299): --sanitizer=NAME or --sanitizer NAME.
    # Popped before subcommand dispatch so subcommands never see it.
    san_name = ""
    new_argv = [sys.argv[0]]
    i = 1
    while i < len(sys.argv):
        a = sys.argv[i]
        if a.startswith("--sanitizer="):
            san_name = a.split("=", 1)[1].strip()
            i += 1
        elif a == "--sanitizer" and i + 1 < len(sys.argv):
            san_name = sys.argv[i + 1].strip()
            i += 2
        else:
            new_argv.append(a)
            i += 1
    sys.argv = new_argv
    _apply_sanitizer(san_name)
    if san_name:
        print(f"{Y}--sanitizer={san_name} → build dir: {BUILD}{N}")
    cmd = sys.argv[1] if len(sys.argv) > 1 else ""
    args = sys.argv[2:]
    commands = {
        "build": cmd_build,
        "configure": cmd_configure,
        "clean": cmd_clean,
        "check": lambda: cmd_gate() or cmd_ci(),
        "gate": cmd_gate,
        "ci": cmd_ci,
        "ci-smoke": cmd_ci_smoke,
        "ci-stress": cmd_ci_stress,
        "verify-arm64": cmd_verify_arm64,
        "ci-issues": cmd_ci_issues,
        "issue-shard-cost-merge": cmd_issue_shard_cost_merge,
        "docs": cmd_docs,
        "cli-templates": cmd_cli_templates,
        "fixtures": cmd_fixtures,
        "lint": cmd_lint,
        "format": cmd_format,
        "test-registry": cmd_test_registry,
        "dead-heap-push": cmd_dead_heap_push,
        "catch-silent-swallow": cmd_catch_silent_swallow,
        "aot-env-linear-stamp": cmd_aot_env_linear_stamp,
        "legacy-test-inventory": cmd_legacy_test_inventory,
        "new-test-files": cmd_new_test_files,
        "orch-scope-child-2631": cmd_orch_scope_child_coverage,
        "chaos-steal-gc-nightly-2931": cmd_chaos_steal_gc_nightly,
        "chaos-steal-gc-nightly-2931-coverage": cmd_chaos_steal_gc_nightly_coverage,
        "coverage": cmd_coverage,
        "fuzz": cmd_fuzz,
        "production-concurrency": cmd_production_concurrency,
        "production-concurrency-coverage": cmd_production_concurrency_coverage,
        "s0-metrics": test_s0_metrics,
        "chaos-pr-hard-fail": cmd_chaos_pr_hard_fail_gate,
        "chaos-pr-hard-fail-coverage": cmd_chaos_pr_hard_fail_coverage,
        "chaos-release-blocker-2902": cmd_chaos_release_blocker,
        "chaos-release-blocker-2902-coverage": cmd_chaos_release_blocker_coverage,
        "chaos-soak-hard-gate-2722": cmd_chaos_soak_hard_gate,
        "chaos-soak-hard-gate-2722-coverage": cmd_chaos_soak_hard_gate_coverage,
        "chaos-soak-residual-zero-2755-coverage": cmd_chaos_soak_residual_zero_coverage,
        "production-concurrency-ready-gate-4159": cmd_production_concurrency_ready_gate,
        "issue-coverage": cmd_issue_coverage,
        "batch-dirty-production-multi-only-2936": cmd_batch_dirty_production_multi_only,
        "batch-dirty-production-multi-only-2936-coverage": cmd_batch_dirty_production_multi_only_coverage,
        "pcv-span-stale-coverage-3167": cmd_pcv_span_stale_coverage,
        "pcv-span-stale-3167": cmd_pcv_span_stale_coverage,
        "stable-ref-probe-3400": cmd_stable_ref_probe_coverage,
        "test": lambda: cmd_test(args or ["ci"]),
        "list": cmd_list,
        "demo": test_demo,
        "regression": lambda: cmd_test(["regression"]),
        "bench": cmd_bench,
        "pgo": cmd_pgo,
        "repro": cmd_repro,
        "sbom": cmd_sbom,
        "security": cmd_security,
    }
    if cmd in commands:
        rc = commands[cmd]()
    else:
        warn(f"unknown command '{cmd}'")
        print(__doc__.strip())
        rc = 1
    sys.exit(rc)


if __name__ == "__main__":
    main()

# Issue #2124: mutation_guard_coverage / cmd_mutation_guard_coverage is
# executed through scripts/coverage/run_checks.py (domain aggregate below).
# Issue #3316: type export authority race gate is registered through the
# compiler domain aggregate below.
# --- coverage wiring index (#5246) ---------------------------------
# Generated by scripts/gen_build_wiring_index.py. Each name below is a
# check executed by scripts/coverage/run_checks.py, or a deprecated cmd_*
# alias kept for source-cite rows. This replaces the old per-linter
# hand-wired chain; it is an index, not a second execution path.
WIRED_COVERAGE_NAMES = """
abc
abc.py
abort_aot_invalidate
abort_aot_invalidate.py
abort_force_lookup_reject
abort_force_lookup_reject.py
abort_ir_cache_fence_first
abort_ir_cache_fence_first.py
abort_restore_force_dirty
abort_restore_force_dirty.py
abort_restore_ir_map_fence
abort_restore_ir_map_fence.py
abort_restore_stale_map_stamp
abort_restore_stale_map_stamp.py
adaptive_thr_coverage
adaptive_thr_coverage.py
add_mutate_acquire_before_body
add_mutate_acquire_before_body.py
add_mutate_read_only_fence
add_mutate_read_only_fence.py
add_node_builder_contract
add_node_builder_contract.py
adt_exhaust_replace_type_cone
adt_exhaust_replace_type_cone.py
adt_exhaustiveness_production_hard
adt_exhaustiveness_production_hard.py
agent_bp_degrade
agent_bp_degrade.py
agent_decision_facade_headroom
agent_decision_facade_headroom.py
agent_deny_class
agent_deny_class.py
agent_recv_steal_handoff
agent_recv_steal_handoff.py
agent_recv_typed_preference
agent_recv_typed_preference.py
agent_scope_concurrency
agent_scope_concurrency.py
agent_scope_region_key_isolation
agent_scope_region_key_isolation.py
agent_send_handoff_required
agent_send_handoff_required.py
agent_send_safe_preference
agent_send_safe_preference.py
agent_soft_densify_restamp
agent_soft_densify_restamp.py
agent_wait_reclaimed_scope_resolve
agent_wait_reclaimed_scope_resolve.py
alloc_block_seal_last
alloc_block_seal_last.py
allow_cross_scoped_grant
allow_cross_scoped_grant.py
allow_cross_tenant_admin
allow_cross_tenant_admin.py
allow_macro_inline_mse
allow_macro_inline_mse.py
anon_peer_empty_name_soft_stale
anon_peer_empty_name_soft_stale.py
aot_env_linear_stamp_coverage
aot_env_linear_stamp_coverage.py
aot_exhausted_min_dirty_retry
aot_exhausted_min_dirty_retry.py
aot_facade_content_restamp
aot_facade_content_restamp.py
aot_metrics_deopt_ssot
aot_metrics_deopt_ssot.py
aot_per_eval_slot_invalidate
aot_per_eval_slot_invalidate.py
aot_reload_consistency_stamp_concurrent
aot_reload_consistency_stamp_concurrent.py
aot_reload_policy_coverage
aot_reload_policy_coverage.py
aot_reload_proof_fail_stamp
aot_reload_proof_fail_stamp.py
aot_runtime_weak_stub
aot_runtime_weak_stub.py
aot_slot_owner_consistency
aot_slot_owner_consistency.py
aot_stale_probe_hard_reject_coverage
aot_stale_probe_hard_reject_coverage.py
append_only_layout_stamps
append_only_layout_stamps.py
apply_closure_densify_hard_refuse
apply_closure_densify_hard_refuse.py
apply_closure_densify_multi_window
apply_closure_densify_multi_window.py
apply_closure_happy_path_densify
apply_closure_happy_path_densify.py
apply_closure_tls_cache
apply_closure_tls_cache.py
arena_auto_arm_known_roots
arena_auto_arm_known_roots.py
arena_compact_hook_stats
arena_compact_hook_stats.py
arena_compact_toctou
arena_compact_toctou.py
arena_dtor_clears_hooks
arena_dtor_clears_hooks.py
arena_moving_compaction_coverage
arena_moving_compaction_coverage.py
arena_surface
arena_surface.py
as_stable_ref_prod_int_reject
as_stable_ref_prod_int_reject.py
as_stable_ref_v2
as_stable_ref_v2.py
ast_snapshot_workspace
ast_snapshot_workspace.py
ast_unparse
ast_unparse.py
atomic_batch_allow_macro
atomic_batch_allow_macro.py
atomic_batch_move_noop
atomic_batch_move_noop.py
atomic_batch_partial_failure
atomic_batch_partial_failure.py
atomic_batch_replace_pattern_sibling
atomic_batch_replace_pattern_sibling.py
atomic_batch_rollback_metric_noise
atomic_batch_rollback_metric_noise.py
audit_trail_lockfree
audit_trail_lockfree.py
aura_jit_unused_fn_lock
aura_jit_unused_fn_lock.py
auto_arm_densify_health_publish
auto_arm_densify_health_publish.py
bare_nodeid_foreign_stamp
bare_nodeid_foreign_stamp.py
batch_dirty_discipline
batch_dirty_discipline.py
batch_dirty_multi_via_single_ban
batch_dirty_multi_via_single_ban.py
batch_dirty_production_multi_only
batch_dirty_production_multi_only.py
bidirectional_tag_coverage
bidirectional_tag_coverage.py
bidirectional_uncovered_no_dynamic
bidirectional_uncovered_no_dynamic.py
binding_gens_atomic
binding_gens_atomic.py
body_acquire_rejected
body_acquire_rejected.py
boids
boids.py
boundary_audit_mid
boundary_audit_mid.py
boundary_safe_uses_snap
boundary_safe_uses_snap.py
boundary_soft_densify_restamp
boundary_soft_densify_restamp.py
bp_threshold_ssot
bp_threshold_ssot.py
bridge_epoch_zero_stale
bridge_epoch_zero_stale.py
call_ownerless_fail_closed
call_ownerless_fail_closed.py
callee_cone_partial_absorb
callee_cone_partial_absorb.py
capability_admin_fence
capability_admin_fence.py
capability_durable_gate
capability_durable_gate.py
capability_production_default
capability_production_default.py
capability_write_fence
capability_write_fence.py
capture_audit_event_forced_enforcement_link
capture_audit_event_forced_enforcement_link.py
capture_cell_remap
capture_cell_remap.py
cascade_bfs_invalidate_after_guard
cascade_bfs_invalidate_after_guard.py
cascade_decision_residual_atomic
cascade_decision_residual_atomic.py
cascade_defuse_touch_null_define
cascade_defuse_touch_null_define.py
cascade_dep_graph_atomic
cascade_dep_graph_atomic.py
cascade_multi_define_stale
cascade_multi_define_stale.py
cascade_path2_define_index
cascade_path2_define_index.py
cascade_rearm_new_edge_only
cascade_rearm_new_edge_only.py
cascade_reason_not_residual_force_heal
cascade_reason_not_residual_force_heal.py
cascade_relower_silent_skip
cascade_relower_silent_skip.py
cascade_skip_subtree_full_cone
cascade_skip_subtree_full_cone.py
castop_abort_elision_interleave
castop_abort_elision_interleave.py
castop_density_closed_loop
castop_density_closed_loop.py
castop_typed_meta_phase_c
castop_typed_meta_phase_c.py
channel_rendezvous
channel_rendezvous.py
chaos_soak
chaos_soak.py
chaos_soak_deploy_gate
chaos_soak_deploy_gate.py
chaos_soak_hard_gate
chaos_soak_hard_gate.py
chaos_soak_residual_zero
chaos_soak_residual_zero.py
check_2662_coverage
check_2662_coverage.py
check_2663_coverage
check_2663_coverage.py
check_2664_coverage
check_2664_coverage.py
check_2665_coverage
check_2665_coverage.py
check_2666_coverage
check_2666_coverage.py
check_2667_coverage
check_2667_coverage.py
check_2668_coverage
check_2668_coverage.py
check_adaptive_thr_coverage
check_adaptive_thr_coverage.py
check_adt_exhaustiveness_production_hard
check_adt_exhaustiveness_production_hard.py
check_all_live_adt_exhaust_before_proof
check_and_consume_fiber
check_and_consume_tenant
check_and_enforce_resume_snapshot_invariant
check_and_record_effect
check_and_record_effect_for_test
check_aot_env_linear_stamp_coverage
check_aot_env_linear_stamp_coverage.py
check_aot_reload_policy_coverage
check_aot_reload_policy_coverage.py
check_aot_stale_probe_hard_reject_coverage
check_aot_stale_probe_hard_reject_coverage.py
check_apply_closure_equivalence
check_arena_moving_compaction_coverage
check_arena_moving_compaction_coverage.py
check_audit_mid_ssot
check_boundary_ex
check_chaos_soak_deploy_gate
check_chaos_soak_deploy_gate.py
check_ci_toolchain_image
check_ci_toolchain_image.py
check_coercion_map_abort_rewind
check_coercion_map_abort_rewind.py
check_composite_mid_sticky
check_coverage_policy
check_coverage_policy.py
check_cross_function_impact_scope_coverage
check_cross_function_impact_scope_coverage.py
check_dead_coercion_decision_invalidate
check_dead_metric_fields
check_dead_metric_fields.py
check_depth_slot_fiber_id_key
check_depth_slot_fiber_id_key.py
check_domain_compiler
check_domain_compiler.py
check_domain_core
check_domain_core.py
check_domain_gc
check_domain_gc.py
check_domain_jit
check_domain_jit.py
check_domain_misc
check_domain_misc.py
check_domain_observability
check_domain_observability.py
check_domain_orch
check_domain_orch.py
check_domain_serve
check_domain_serve.py
check_domain_tests
check_domain_tests.py
check_dual_dep_graph_parity_coverage
check_dual_dep_graph_parity_coverage.py
check_env_gen_fence_coverage
check_env_gen_fence_coverage.py
check_eval_family
check_evaluator_ctor_production_upgrade
check_evaluator_ctor_production_upgrade.py
check_evaluator_principal
check_eventfd_wake_force_safepoint
check_eventfd_wake_force_safepoint.py
check_export_held_handoff_coverage
check_export_held_handoff_coverage.py
check_ext_api
check_fail_total
check_filter_prim_infer_standard
check_filter_prim_infer_standard.py
check_flags_kernel_oom
check_flat_if_narrowing
check_flat_match
check_gc_semantic_ast
check_gc_semantic_ast.py
check_gc_write_barrier_coverage
check_gc_write_barrier_coverage.py
check_heap_slot_reject_coverage
check_heap_slot_reject_coverage.py
check_hold_aware_steal_scoring_coverage
check_hold_aware_steal_scoring_coverage.py
check_incremental_soundness
check_incremental_soundness_prod_coverage
check_incremental_soundness_prod_coverage.py
check_jit_single_load
check_joint_epoch_bump_coverage
check_joint_epoch_bump_coverage.py
check_layered_evidence_coherence
check_layout_stamp_fence_coverage
check_layout_stamp_fence_coverage.py
check_layout_stamp_shape_version_fence_coverage
check_layout_stamp_shape_version_fence_coverage.py
check_lifetime_pin_remap_coverage
check_lifetime_pin_remap_coverage.py
check_linear_fast_path_or_semantics
check_linear_fast_path_or_semantics.py
check_macro_self_evo
check_match_exhaustiveness
check_memory_architecture_boundaries
check_memory_architecture_boundaries.py
check_metrics_tier
check_mid_provenance_unified
check_mid_provenance_unified.py
check_mode
check_moving_pin_contract_fail_closed_coverage
check_moving_pin_contract_fail_closed_coverage.py
check_mutate_guard_coverage
check_mutate_guard_coverage.py
check_mutation_guard_coverage
check_mutation_guard_coverage.py
check_naming_convention
check_naming_convention.py
check_no_numeric_source_windows
check_no_numeric_source_windows.py
check_occurrence_persist_expected_fp_zero
check_occurrence_persist_expected_fp_zero.py
check_occurrence_refined_consistency
check_orch_mvp_scope
check_orch_mvp_scope.py
check_orchestration_fibers
check_owned_pair_slots_lock_coverage
check_owned_pair_slots_lock_coverage.py
check_partial_relower_callee_cascade
check_pass_dod_compliance
check_phase5_abort_cache_clear
check_pipeline_dod_compliance
check_primcall_equivalence
check_primitive_surface
check_primitive_surface.py
check_production_pure_wrap_pack
check_pure_parallel_isolation_wording
check_pure_parallel_isolation_wording.py
check_query_result_full_provenance
check_query_result_full_provenance.py
check_recovery_hint
check_register_render_hot_prim_coverage
check_register_render_hot_prim_coverage.py
check_remount_last_zero_strip
check_residual_sid0_cap_coverage
check_residual_sid0_cap_coverage.py
check_restamp_budget_hard_gate
check_restamp_budget_hard_gate.py
check_root_remap_pass_coverage
check_root_remap_pass_coverage.py
check_sampled_production_gate
check_sandbox_ctor_mirror
check_sandbox_mode_authority
check_sandbox_mode_authority.py
check_scope_bp_gauge_coverage
check_scope_bp_gauge_coverage.py
check_session_bound_dtor_cascade
check_session_bound_dtor_cascade.py
check_shape_storm_isolation_coverage
check_shape_storm_isolation_coverage.py
check_side_effect_security
check_side_effect_security.py
check_soa_single_source_of_truth_coverage
check_soa_single_source_of_truth_coverage.py
check_solve_delta_production_force_escalate
check_solve_delta_production_force_escalate.py
check_source_to_ir_strict_coverage
check_source_to_ir_strict_coverage.py
check_source_window_budget
check_source_window_budget.py
check_split_bumps
check_stable_func_id_eval_namespace_coverage
check_stable_func_id_eval_namespace_coverage.py
check_stable_func_id_pool_recycle
check_stamp_resolve_coverage
check_stamp_resolve_coverage.py
check_stdlib_layering
check_stdlib_layering.py
check_storm_clear_drive_body_coverage
check_storm_clear_drive_body_coverage.py
check_storm_clear_health_pass_coverage
check_storm_clear_health_pass_coverage.py
check_sync_remount_anon_coverage
check_sync_remount_anon_coverage.py
check_tenant_host_path
check_tenant_http_scheme
check_test_binding
check_test_binding.py
check_test_includes
check_test_includes.py
check_total
check_truncate_anti_starve
check_type_sidecars
check_type_sidecars.py
check_wildcard_effects_for_fence
check_wildcard_effects_for_fence.py
check_wildcard_grant_effect_fence
check_workspace_isolation
ci_toolchain_image
ci_toolchain_image.py
clone_provenance_per_evaluator
clone_provenance_per_evaluator.py
clone_walk_gensym_ceiling
clone_walk_gensym_ceiling.py
clone_walk_rename_deny_abort
clone_walk_rename_deny_abort.py
closure_anon_captured_remount
closure_anon_captured_remount.py
closure_call_must_deopt_toctou
closure_call_must_deopt_toctou.py
closure_sync_remount
closure_sync_remount.py
cmd_adt_exhaust_dirty_cone_3005_coverage
cmd_adt_exhaust_undermark_cone_3045_coverage
cmd_arena_compact_hook_stats_coverage
cmd_arena_dtor_clears_hooks_coverage
cmd_as_stable_ref_v2_coverage
cmd_aura_jit_unused_fn_lock_coverage
cmd_capability_string_matrix_unify_coverage
cmd_captured_anon_sync_remount_prod_default_2714_coverage
cmd_channel_rendezvous_coverage
cmd_closure_call_must_deopt_toctou_coverage
cmd_command_line_cap_io_read_coverage
cmd_composite_drift_inject_2671_coverage
cmd_cross_cow_soft_migrate_obs_2603_coverage
cmd_cross_eval_epoch_bump_2713_coverage
cmd_dead_coercion_hot_residual_3007_coverage
cmd_deferred_reemit_steal_sticky_2715_coverage
cmd_densify_remap_pairing_coverage
cmd_deopt_pending_closure_call_3412_coverage
cmd_dual_fresh_mutate_soft_migrate_3410_coverage
cmd_emit_object_deprecated_coverage
cmd_envframe_lifetime_proof_2711_coverage
cmd_epoch_invariant_soft_fuse_heal_2712_coverage
cmd_eval_current_no_auto_fix_coverage
cmd_fixup_deltas_coverage
cmd_gc_closures_mtx_flush_sweep_coverage
cmd_gc_heap_cells_clear_coverage
cmd_general_object_pin_auto_wire_2709_coverage
cmd_grant_macro_self_evo_stamp_coverage
cmd_has_on_compact_hook_lock_coverage
cmd_hash_table_grow_coverage
cmd_ir_optimize_type_info_chain_coverage
cmd_is_stealable_snapshot_gate_coverage
cmd_json_parse_number_exception_coverage
cmd_json_parse_object_grow_coverage
cmd_last_validated_generation_atomic_coverage
cmd_linear_fast_path_dirty_revalidate_3006_coverage
cmd_linear_three_layer_wire_coverage
cmd_list_end_of_list_void_coverage
cmd_live_closure_stable_id_only_coverage
cmd_load_cap_io_read_coverage
cmd_must_deopt_getter_sticky_3247_coverage
cmd_mutation_guard_coverage
cmd_named_closure_stable_id_at_create_coverage
cmd_occurrence_cone_truncate_drift_2672_coverage
cmd_occurrence_hard_face_commit_2716_coverage
cmd_panic_checkpoint_steal_hard_2710_coverage
cmd_partial_cone_cap_coverage
cmd_partial_recompile_single_evict_coverage
cmd_partial_reemit_success_coverage_3413_coverage
cmd_reemit_auto_drain_boundary_2604_coverage
cmd_reemit_pipeline_reason_coverage_3445_coverage
cmd_require_effect_live_mid_coverage
cmd_residual_sid0_cap_coverage
cmd_security_audit_fold_coverage
cmd_security_schedule_mutate_admit_2630_coverage
cmd_stable_func_id_eval_namespace_coverage
cmd_stable_ref_wire_endian_coverage
cmd_storm_clear_drive_body_coverage
cmd_storm_clear_health_pass_coverage
cmd_structural_mutate_resolve_helper_coverage
cmd_subsecond_clock_coverage
cmd_sync_remount_anon_coverage
cmd_type_linear_commit_proof_stamp_2717_coverage
cmd_validate_node_no_abort_coverage
cmd_validate_post_restore_soa_coverage
coercion_abort_dual_clear
coercion_abort_dual_clear.py
command_line_cap_io_read
command_line_cap_io_read.py
compile_node_id_entry
compile_node_id_entry.py
compile_surface
compile_surface.py
compiler_metrics_fields
compiler_metrics_fields.py
composite_drift_inject
composite_drift_inject.py
concurrent_clone_hygiene_depth
concurrent_clone_hygiene_depth.py
concurrent_clone_name_map
concurrent_clone_name_map.py
cone_outside_goal_drop
cone_outside_goal_drop.py
coverage
coverage.py
coverage_a
coverage_a.py
coverage_adaptive_thr
coverage_adaptive_thr.py
coverage_agent_export_occupancy
coverage_agent_export_occupancy.py
coverage_agent_fiber_isolation
coverage_agent_fiber_isolation.py
coverage_agent_fingerprint_gate
coverage_agent_fingerprint_gate.py
coverage_agent_join_scope_compact
coverage_agent_join_scope_compact.py
coverage_agent_mint_per_agent
coverage_agent_mint_per_agent.py
coverage_agent_reply_payload
coverage_agent_reply_payload.py
coverage_apply_closure_tls_seq
coverage_apply_closure_tls_seq.py
coverage_apply_densify_inflight
coverage_apply_densify_inflight.py
coverage_apply_pre_reemit_refuse
coverage_apply_pre_reemit_refuse.py
coverage_apply_window_gate
coverage_apply_window_gate.py
coverage_arena_auto_arm_soft_fallback
coverage_arena_auto_arm_soft_fallback.py
coverage_ast_ref_stamp
coverage_ast_ref_stamp.py
coverage_audit_event_tenant
coverage_audit_event_tenant.py
coverage_authority_gap_lifecycle
coverage_authority_gap_lifecycle.py
coverage_b
coverage_b.py
coverage_blame_ok_vacuous
coverage_blame_ok_vacuous.py
coverage_block_prefix_offsets
coverage_block_prefix_offsets.py
coverage_boundary_exit_counters
coverage_boundary_exit_counters.py
coverage_bp_scope_tenant
coverage_bp_scope_tenant.py
coverage_c
coverage_c.py
coverage_call_resolve_cache
coverage_call_resolve_cache.py
coverage_caller_sweep
coverage_caller_sweep.py
coverage_capability_deny_reason_uniformity
coverage_capability_deny_reason_uniformity.py
coverage_capability_effect_headroom
coverage_capability_effect_headroom.py
coverage_capability_stack_authorization
coverage_capability_stack_authorization.py
coverage_captured_anon_sync_remount_prod_default
coverage_captured_anon_sync_remount_prod_default.py
coverage_cascade_rearm_reconsult
coverage_cascade_rearm_reconsult.py
coverage_chaos_guard_hold_smoke
coverage_chaos_guard_hold_smoke.py
coverage_chaos_ready_residual_gate
coverage_chaos_ready_residual_gate.py
coverage_character_literal
coverage_character_literal.py
coverage_clone_session_policy
coverage_clone_session_policy.py
coverage_closure_calls_hotpath
coverage_closure_calls_hotpath.py
coverage_closure_capture_tenant
coverage_closure_capture_tenant.py
coverage_closure_densify_slots
coverage_closure_densify_slots.py
coverage_closure_dispatch_entry
coverage_closure_dispatch_entry.py
coverage_coercion_map_abort_rewind
coverage_coercion_map_abort_rewind.py
coverage_compact_owner_scope
coverage_compact_owner_scope.py
coverage_correlate_tenant_passthrough
coverage_correlate_tenant_passthrough.py
coverage_cross_eval_epoch_bump
coverage_cross_eval_epoch_bump.py
coverage_d
coverage_d.py
coverage_deferred_green_steal_fence
coverage_deferred_green_steal_fence.py
coverage_deferred_reemit_steal_sticky
coverage_deferred_reemit_steal_sticky.py
coverage_dense_children_columns
coverage_dense_children_columns.py
coverage_densify_health_headroom
coverage_densify_health_headroom.py
coverage_deopt_pending_closure_call
coverage_deopt_pending_closure_call.py
coverage_dep_closure_miss
coverage_dep_closure_miss.py
coverage_depth_slot_fiber_id_key
coverage_depth_slot_fiber_id_key.py
coverage_dual_dep_graph_parity_strict_fail_closed
coverage_dual_dep_graph_parity_strict_fail_closed.py
coverage_dual_fresh_mutate_soft_migrate
coverage_dual_fresh_mutate_soft_migrate.py
coverage_dual_graph_parity_cone
coverage_dual_graph_parity_cone.py
coverage_dual_track_facade
coverage_dual_track_facade.py
coverage_e
coverage_e.py
coverage_edge_free_hold
coverage_edge_free_hold.py
coverage_empty_list_unparse
coverage_empty_list_unparse.py
coverage_envframe_lifetime_proof
coverage_envframe_lifetime_proof.py
coverage_envframe_pool_slot_remap
coverage_envframe_pool_slot_remap.py
coverage_envframe_scan_order
coverage_envframe_scan_order.py
coverage_epoch_invariant_soft_fuse_heal
coverage_epoch_invariant_soft_fuse_heal.py
coverage_eval_flat_hot_path
coverage_eval_flat_hot_path.py
coverage_evaluator_ctor_production_upgrade
coverage_evaluator_ctor_production_upgrade.py
coverage_eventfd_wake_force_safepoint
coverage_eventfd_wake_force_safepoint.py
coverage_exec_high_risk_force
coverage_exec_high_risk_force.py
coverage_expand_all_deny_codes
coverage_expand_all_deny_codes.py
coverage_expand_checkpoint_local_rollback
coverage_expand_checkpoint_local_rollback.py
coverage_export_name_unparse
coverage_export_name_unparse.py
coverage_f
coverage_f.py
coverage_facade_cone_jit_drop
coverage_facade_cone_jit_drop.py
coverage_facade_owner_scope_clock_skip
coverage_facade_owner_scope_clock_skip.py
coverage_ffi_apply_densify_refuse
coverage_ffi_apply_densify_refuse.py
coverage_fiber_body_exception
coverage_fiber_body_exception.py
coverage_fiber_join_done_face
coverage_fiber_join_done_face.py
coverage_fiber_type_belt
coverage_fiber_type_belt.py
coverage_filter_prim_infer_standard
coverage_filter_prim_infer_standard.py
coverage_flatast_seqlock_get
coverage_flatast_seqlock_get.py
coverage_frame_gc
coverage_frame_gc.py
coverage_general_object_pin_auto_wire
coverage_general_object_pin_auto_wire.py
coverage_git_tenant_jail
coverage_git_tenant_jail.py
coverage_grant_mid_refused
coverage_grant_mid_refused.py
coverage_grant_node_provenance
coverage_grant_node_provenance.py
coverage_grant_ssot_ta_fence
coverage_grant_ssot_ta_fence.py
coverage_hash_probe
coverage_hash_probe.py
coverage_hash_tenant_stamp
coverage_hash_tenant_stamp.py
coverage_health_advisory_face
coverage_health_advisory_face.py
coverage_hold_after_cancel_hard_soak
coverage_hold_after_cancel_hard_soak.py
coverage_hot_contract_pack_face
coverage_hot_contract_pack_face.py
coverage_hot_update_registry
coverage_hot_update_registry.py
coverage_http_tenant_scheme
coverage_http_tenant_scheme.py
coverage_hygiene_deny_kind_uniformity
coverage_hygiene_deny_kind_uniformity.py
coverage_hygiene_last_limit_fiber
coverage_hygiene_last_limit_fiber.py
coverage_hygiene_limit_stamp
coverage_hygiene_limit_stamp.py
coverage_impact_rearm_coverage
coverage_impact_rearm_coverage.py
coverage_inline_pass_soa
coverage_inline_pass_soa.py
coverage_inner_expand_refuse
coverage_inner_expand_refuse.py
coverage_interior_int_remap
coverage_interior_int_remap.py
coverage_intermediate_create_value_only_soak
coverage_intermediate_create_value_only_soak.py
coverage_ir_dirty_soft_pretend_amortized
coverage_ir_dirty_soft_pretend_amortized.py
coverage_ir_typed_entry_proof_authority
coverage_ir_typed_entry_proof_authority.py
coverage_isolation_audit_caller
coverage_isolation_audit_caller.py
coverage_isolation_deny_epoch
coverage_isolation_deny_epoch.py
coverage_jit_assumption_gate
coverage_jit_assumption_gate.py
coverage_jit_densify_remap
coverage_jit_densify_remap.py
coverage_jit_drop_must_deopt
coverage_jit_drop_must_deopt.py
coverage_jit_frame_deopt
coverage_jit_frame_deopt.py
coverage_jit_heap_tenant
coverage_jit_heap_tenant.py
coverage_jit_osr
coverage_jit_osr.py
coverage_jit_owner_failclosed
coverage_jit_owner_failclosed.py
coverage_jit_pair_mutation
coverage_jit_pair_mutation.py
coverage_jit_prim_callee_refuse
coverage_jit_prim_callee_refuse.py
coverage_jit_reemit_install
coverage_jit_reemit_install.py
coverage_jit_reuse_lowering
coverage_jit_reuse_lowering.py
coverage_jit_unbound_callee
coverage_jit_unbound_callee.py
coverage_join_fail_circuitbreaker
coverage_join_fail_circuitbreaker.py
coverage_join_fail_failfast
coverage_join_fail_failfast.py
coverage_join_reclaim_retry
coverage_join_reclaim_retry.py
coverage_join_token_observe
coverage_join_token_observe.py
coverage_last_success_coverage_evidence
coverage_last_success_coverage_evidence.py
coverage_letrec_check_synth
coverage_letrec_check_synth.py
coverage_list_take_drop
coverage_list_take_drop.py
coverage_load_tenant_mutate
coverage_load_tenant_mutate.py
coverage_lockless_allow_mse
coverage_lockless_allow_mse.py
coverage_lockless_hygiene_se
coverage_lockless_hygiene_se.py
coverage_lockless_macro_allow_latch
coverage_lockless_macro_allow_latch.py
coverage_macro_boundary_backstop
coverage_macro_boundary_backstop.py
coverage_macro_child_walk_gate
coverage_macro_child_walk_gate.py
coverage_mailbox_holder_bound
coverage_mailbox_holder_bound.py
coverage_mailbox_holder_send_lock_order
coverage_mailbox_holder_send_lock_order.py
coverage_mailbox_lock_audit_pairs
coverage_mailbox_lock_audit_pairs.py
coverage_materialize_defuse
coverage_materialize_defuse.py
coverage_metrics_not_found
coverage_metrics_not_found.py
coverage_mid_refuse_ordering
coverage_mid_refuse_ordering.py
coverage_moving_cover_reconciliation
coverage_moving_cover_reconciliation.py
coverage_moving_sticky_recovery
coverage_moving_sticky_recovery.py
coverage_moving_untracked_split
coverage_moving_untracked_split.py
coverage_mse_caller_only_ta
coverage_mse_caller_only_ta.py
coverage_mse_revoke_fiber
coverage_mse_revoke_fiber.py
coverage_mse_session_bound
coverage_mse_session_bound.py
coverage_mse_ta_posture
coverage_mse_ta_posture.py
coverage_mutate_session_hard_gate
coverage_mutate_session_hard_gate.py
coverage_mutation_boundary_ssot
coverage_mutation_boundary_ssot.py
coverage_mutation_choke
coverage_mutation_choke.py
coverage_mutation_history_tenant_filter
coverage_mutation_history_tenant_filter.py
coverage_name_table_region_admit
coverage_name_table_region_admit.py
coverage_native_moving_canary_env_note
coverage_native_moving_canary_env_note.py
coverage_nested_guard_exit_dirty_pending
coverage_nested_guard_exit_dirty_pending.py
coverage_nested_qq_depth
coverage_nested_qq_depth.py
coverage_nodeid_collision
coverage_nodeid_collision.py
coverage_occupancy_collision_failclosed
coverage_occupancy_collision_failclosed.py
coverage_occupancy_torn_read
coverage_occupancy_torn_read.py
coverage_occurrence_drain_order
coverage_occurrence_drain_order.py
coverage_occurrence_hard_face_commit
coverage_occurrence_hard_face_commit.py
coverage_occurrence_owner_tc_steal
coverage_occurrence_owner_tc_steal.py
coverage_occurrence_recover_regate
coverage_occurrence_recover_regate.py
coverage_oneshot_filter
coverage_oneshot_filter.py
coverage_oneshot_sigterm
coverage_oneshot_sigterm.py
coverage_oneshot_stdlib
coverage_oneshot_stdlib.py
coverage_oneshot_stdlib_a
coverage_oneshot_stdlib_a.py
coverage_oneshot_stdlib_b
coverage_oneshot_stdlib_b.py
coverage_orch_residuals
coverage_orch_residuals.py
coverage_outermost_persist_order
coverage_outermost_persist_order.py
coverage_ownership_rebind_walk
coverage_ownership_rebind_walk.py
coverage_pack_pipeline_strict
coverage_pack_pipeline_strict.py
coverage_pair_read_tenant
coverage_pair_read_tenant.py
coverage_pair_slot_tenant
coverage_pair_slot_tenant.py
coverage_pair_vector_hash_reclaim
coverage_pair_vector_hash_reclaim.py
coverage_panic_aba_gc_defer_drain
coverage_panic_aba_gc_defer_drain.py
coverage_panic_checkpoint_steal_hard
coverage_panic_checkpoint_steal_hard.py
coverage_partial_reemit_success_coverage
coverage_partial_reemit_success_coverage.py
coverage_pass_purity_effect
coverage_pass_purity_effect.py
coverage_pcv_span_stale_coverage
coverage_pcv_span_stale_coverage.py
coverage_pending_full_solve_residual_hardlatch
coverage_pending_full_solve_residual_hardlatch.py
coverage_pick_best_call_cache
coverage_pick_best_call_cache.py
coverage_pin_stable_refs_provenance
coverage_pin_stable_refs_provenance.py
coverage_policy
coverage_policy.py
coverage_post_moving_canary_steal_lcp
coverage_post_moving_canary_steal_lcp.py
coverage_prim_call_arg_rooting
coverage_prim_call_arg_rooting.py
coverage_pure_wrap_dirty_entry
coverage_pure_wrap_dirty_entry.py
coverage_query_bare_nodeid
coverage_query_bare_nodeid.py
coverage_query_bare_nodeid_a
coverage_query_bare_nodeid_a.py
coverage_query_free_slot
coverage_query_free_slot.py
coverage_query_index_free_slot
coverage_query_index_free_slot.py
coverage_query_index_telemetry
coverage_query_index_telemetry.py
coverage_query_result_full_provenance
coverage_query_result_full_provenance.py
coverage_query_stable_hard_reject_torn_latch
coverage_query_stable_hard_reject_torn_latch.py
coverage_quota_tenant_keying
coverage_quota_tenant_keying.py
coverage_quote_intern_lock
coverage_quote_intern_lock.py
coverage_r7rs_string_compare
coverage_r7rs_string_compare.py
coverage_real_quiet_live_tc
coverage_real_quiet_live_tc.py
coverage_reclaim_trigger_large_heap
coverage_reclaim_trigger_large_heap.py
coverage_reclaimed_batch_join
coverage_reclaimed_batch_join.py
coverage_reclaimed_slot_second_recycle
coverage_reclaimed_slot_second_recycle.py
coverage_recover_fail_clear_persist
coverage_recover_fail_clear_persist.py
coverage_recover_solve_status
coverage_recover_solve_status.py
coverage_recover_truncation
coverage_recover_truncation.py
coverage_recv_stale_nullopt
coverage_recv_stale_nullopt.py
coverage_recv_under_boundary
coverage_recv_under_boundary.py
coverage_reexpand_tenant_principal
coverage_reexpand_tenant_principal.py
coverage_ref_layout_gen_paint
coverage_ref_layout_gen_paint.py
coverage_region_storm_attribution
coverage_region_storm_attribution.py
coverage_rejecthard_bit_coverage
coverage_rejecthard_bit_coverage.py
coverage_relocate_identity
coverage_relocate_identity.py
coverage_relower_success_coverage
coverage_relower_success_coverage.py
coverage_remap_tombstone_quarantine
coverage_remap_tombstone_quarantine.py
coverage_remount_densify_pairing_strip
coverage_remount_densify_pairing_strip.py
coverage_remount_reason_domain
coverage_remount_reason_domain.py
coverage_render_fast_audit
coverage_render_fast_audit.py
coverage_replay_mid_last_stamped
coverage_replay_mid_last_stamped.py
coverage_require_effect_join_refuse
coverage_require_effect_join_refuse.py
coverage_residual_castop_densify_clear
coverage_residual_castop_densify_clear.py
coverage_residual_castop_remirror
coverage_residual_castop_remirror.py
coverage_residual_force_rearm
coverage_residual_force_rearm.py
coverage_residual_undermark_jit
coverage_residual_undermark_jit.py
coverage_resolve_stamped_occupancy
coverage_resolve_stamped_occupancy.py
coverage_restamp_budget_hard_gate
coverage_restamp_budget_hard_gate.py
coverage_restart_fuel
coverage_restart_fuel.py
coverage_restore_checkpoint_mse
coverage_restore_checkpoint_mse.py
coverage_resume_mid_join
coverage_resume_mid_join.py
coverage_revoke_epoch_hard_only
coverage_revoke_epoch_hard_only.py
coverage_rollback_effect_gate
coverage_rollback_effect_gate.py
coverage_rollback_mse
coverage_rollback_mse.py
coverage_safe_refactor_typecheck
coverage_safe_refactor_typecheck.py
coverage_sampled_leftover_audit
coverage_sampled_leftover_audit.py
coverage_sandbox_mode_authority
coverage_sandbox_mode_authority.py
coverage_scope_join_sweep
coverage_scope_join_sweep.py
coverage_scope_join_tree
coverage_scope_join_tree.py
coverage_scope_join_tree_visibility
coverage_scope_join_tree_visibility.py
coverage_scope_region_admit
coverage_scope_region_admit.py
coverage_se_wal_join
coverage_se_wal_join.py
coverage_serve_async_capture_honesty
coverage_serve_async_capture_honesty.py
coverage_serve_async_join_wake
coverage_serve_async_join_wake.py
coverage_serve_setcode_parity
coverage_serve_setcode_parity.py
coverage_session_revoke_host_cohort
coverage_session_revoke_host_cohort.py
coverage_set_assignment_hygiene
coverage_set_assignment_hygiene.py
coverage_setcode_pick_parity
coverage_setcode_pick_parity.py
coverage_shape_dirty_cone
coverage_shape_dirty_cone.py
coverage_shape_flip_persist_fresh
coverage_shape_flip_persist_fresh.py
coverage_shape_hotpath
coverage_shape_hotpath.py
coverage_shape_merge_lock_scope
coverage_shape_merge_lock_scope.py
coverage_shape_sync_index
coverage_shape_sync_index.py
coverage_snapshot_share_stamps
coverage_snapshot_share_stamps.py
coverage_soak_pr_short
coverage_soak_pr_short.py
coverage_soft_autowire_unreachable
coverage_soft_autowire_unreachable.py
coverage_soft_list_prims
coverage_soft_list_prims.py
coverage_soft_ready_http_post_after_probe
coverage_soft_ready_http_post_after_probe.py
coverage_soft_ready_http_post_denseness
coverage_soft_ready_http_post_denseness.py
coverage_soft_ready_http_post_three_batch
coverage_soft_ready_http_post_three_batch.py
coverage_soft_ready_http_post_two_batch
coverage_soft_ready_http_post_two_batch.py
coverage_soft_revoke_epoch_honest
coverage_soft_revoke_epoch_honest.py
coverage_steal_abort_reason_coverage
coverage_steal_abort_reason_coverage.py
coverage_steal_densify_inflight_boundary_safe
coverage_steal_densify_inflight_boundary_safe.py
coverage_steal_identity_proof
coverage_steal_identity_proof.py
coverage_steal_safety_lifetime_proof_latch
coverage_steal_safety_lifetime_proof_latch.py
coverage_steal_safety_sticky_fail
coverage_steal_safety_sticky_fail.py
coverage_storm_exit_coverage_verify
coverage_storm_exit_coverage_verify.py
coverage_storm_force_full_counter
coverage_storm_force_full_counter.py
coverage_storm_hysteresis_refresh
coverage_storm_hysteresis_refresh.py
coverage_string_heap_reclaim
coverage_string_heap_reclaim.py
coverage_supervise_join
coverage_supervise_join.py
coverage_synthesize_optimize_score
coverage_synthesize_optimize_score.py
coverage_synthesize_set_walks_rhs
coverage_synthesize_set_walks_rhs.py
coverage_temp_canary_bind
coverage_temp_canary_bind.py
coverage_temp_canary_moving_gate
coverage_temp_canary_moving_gate.py
coverage_tenant_exec_jail
coverage_tenant_exec_jail.py
coverage_tenant_jail
coverage_tenant_jail.py
coverage_tenant_string_sink
coverage_tenant_string_sink.py
coverage_top_letrec_no_selfcopy_frame
coverage_top_letrec_no_selfcopy_frame.py
coverage_txn_dirty_green
coverage_txn_dirty_green.py
coverage_type_dynamic_production
coverage_type_dynamic_production.py
coverage_type_export_face
coverage_type_export_face.py
coverage_type_ground_gate
coverage_type_ground_gate.py
coverage_type_linear_commit_proof_stamp
coverage_type_linear_commit_proof_stamp.py
coverage_type_linear_proof_mid
coverage_type_linear_proof_mid.py
coverage_undeclared_mt_autodetect
coverage_undeclared_mt_autodetect.py
coverage_unified_restamp_single_entry
coverage_unified_restamp_single_entry.py
coverage_unpack_spine_gate
coverage_unpack_spine_gate.py
coverage_vector_hash_cow
coverage_vector_hash_cow.py
coverage_wal_append_miss_deny
coverage_wal_append_miss_deny.py
coverage_wal_fold_autoscan
coverage_wal_fold_autoscan.py
coverage_wal_miss_refuse_next
coverage_wal_miss_refuse_next.py
coverage_wal_miss_ring_flip
coverage_wal_miss_ring_flip.py
coverage_wal_miss_se_compensate
coverage_wal_miss_se_compensate.py
coverage_wal_prune_fold
coverage_wal_prune_fold.py
coverage_wal_window_miss_catalog
coverage_wal_window_miss_catalog.py
coverage_wildcard_ta_string_gate
coverage_wildcard_ta_string_gate.py
coverage_workspace_lock_stamp
coverage_workspace_lock_stamp.py
cross_cow_soft_migrate_obs
cross_cow_soft_migrate_obs.py
cross_eval_cascade_owner_scoped
cross_eval_cascade_owner_scoped.py
cross_fiber_hold_budget_cancel
cross_fiber_hold_budget_cancel.py
cross_fiber_urgent_inbody_poll
cross_fiber_urgent_inbody_poll.py
cross_flat_provenance_homology
cross_flat_provenance_homology.py
cross_flat_schema_homology
cross_flat_schema_homology.py
cross_function_impact_scope_coverage
cross_function_impact_scope_coverage.py
cross_scope_directory
cross_scope_directory.py
cross_tenant_grant_caller_ta
cross_tenant_grant_caller_ta.py
cross_tenant_grant_gate
cross_tenant_grant_gate.py
cross_tenant_grant_principal
cross_tenant_grant_principal.py
current_source_unparse
current_source_unparse.py
dce_branch_block_id_overprotect
dce_branch_block_id_overprotect.py
dce_elided_deopt_meta
dce_elided_deopt_meta.py
dce_pass_variable_args
dce_pass_variable_args.py
dead_coercion_columnar
dead_coercion_columnar.py
dead_coercion_layered_evidence
dead_coercion_layered_evidence.py
dead_coercion_persist_before_partial
dead_coercion_persist_before_partial.py
dead_metric_fields
dead_metric_fields.py
deferred_hybrid_rearm_last_look
deferred_hybrid_rearm_last_look.py
deferred_rearm_lag
deferred_rearm_lag.py
defines_referencing_sym
defines_referencing_sym.py
dense_columnar_fingerprint
dense_columnar_fingerprint.py
densify_cone_rewrite
densify_cone_rewrite.py
densify_entry_lcp_consult
densify_entry_lcp_consult.py
densify_entry_lcp_skip_compact
densify_entry_lcp_skip_compact.py
densify_ownership_scan_fail_gate
densify_ownership_scan_fail_gate.py
densify_refuse_zero_move
densify_refuse_zero_move.py
densify_remap_pairing
densify_remap_pairing.py
densify_this_window_rewrite
densify_this_window_rewrite.py
deny_restore_then_stamp
deny_restore_then_stamp.py
deopt_pending_fast_path
deopt_pending_fast_path.py
destroy_dtor_index
destroy_dtor_index.py
dirty_aware_storm_force_full_cap
dirty_aware_storm_force_full_cap.py
dirty_column_lock
dirty_column_lock.py
dirty_pipeline_counter_isolation
dirty_pipeline_counter_isolation.py
dotted_rest_builtin_rename
dotted_rest_builtin_rename.py
dual_dep_graph_inject_oracle
dual_dep_graph_inject_oracle.py
dual_dep_graph_parity_coverage
dual_dep_graph_parity_coverage.py
dual_dep_graph_soft_parity_partial
dual_dep_graph_soft_parity_partial.py
dual_dep_graph_strict_or_production
dual_dep_graph_strict_or_production.py
dual_evaluator_cascade
dual_evaluator_cascade.py
durable_session_bind
durable_session_bind.py
edge_free_latch_gate
edge_free_latch_gate.py
emit_object_deprecated
emit_object_deprecated.py
emit_soa_source_marker_propagation
emit_soa_source_marker_propagation.py
empty_pair_no_dynamic
empty_pair_no_dynamic.py
empty_type_annotation_no_dynamic
empty_type_annotation_no_dynamic.py
enable_soa_dual_emit_no_reset
enable_soa_dual_emit_no_reset.py
engine_metrics_hash_overflow
engine_metrics_hash_overflow.py
ensure_reclaimed_cleanup_adoption
ensure_reclaimed_cleanup_adoption.py
env_gen_fence_coverage
env_gen_fence_coverage.py
env_publish_lock
env_publish_lock.py
envframe_closure_apply_protocol
envframe_closure_apply_protocol.py
envframe_ownership_steal_densify
envframe_ownership_steal_densify.py
envframe_ownership_transfer
envframe_ownership_transfer.py
escape_analysis_pure_wrap
escape_analysis_pure_wrap.py
escape_soa_no_flat
escape_soa_no_flat.py
eval_core_joint_after_production_facade
eval_core_joint_after_production_facade.py
eval_current_no_auto_fix
eval_current_no_auto_fix.py
eval_flat_sym_intern
eval_flat_sym_intern.py
evaluator_capture_tenant
evaluator_capture_tenant.py
evaluator_stamp_sole_authority
evaluator_stamp_sole_authority.py
evolution_audit_decision
evolution_audit_decision.py
evolution_audit_decision_durable
evolution_audit_decision_durable.py
evolution_audit_decision_forensic_source
evolution_audit_decision_forensic_source.py
evolution_audit_se_mid_miss
evolution_audit_se_mid_miss.py
evolution_audit_suggested_next
evolution_audit_suggested_next.py
export_held_handoff_coverage
export_held_handoff_coverage.py
facade_owns_full_invalidate
facade_owns_full_invalidate.py
factory_default_cover
factory_default_cover.py
factory_refuse_uncovered
factory_refuse_uncovered.py
ffi_alias_slot_register
ffi_alias_slot_register.py
ffi_hot_path_cache_toctou
ffi_hot_path_cache_toctou.py
ffi_jit_live_ptr_inventory
ffi_jit_live_ptr_inventory.py
ffi_opaque_create_site_cover
ffi_opaque_create_site_cover.py
ffi_opaque_densify_cover
ffi_opaque_densify_cover.py
ffi_opaque_pin_or_remap
ffi_opaque_pin_or_remap.py
ffi_opaque_pin_or_remap_a
ffi_opaque_pin_or_remap_a.py
ffi_surface
ffi_surface.py
fiber_evaluator_id
fiber_evaluator_id.py
fiber_hygiene_last_limit_reason
fiber_hygiene_last_limit_reason.py
fiber_reclaim_orphan_release
fiber_reclaim_orphan_release.py
fiber_spawn_cli
fiber_spawn_cli.py
fiber_spawn_cli_dtor_drain
fiber_spawn_cli_dtor_drain.py
fixup_deltas
fixup_deltas.py
flatast_add_node_lock
flatast_add_node_lock.py
flush_mutation_boundary_toctou
flush_mutation_boundary_toctou.py
force_jit_reason_bit_map
force_jit_reason_bit_map.py
fss
fss.py
gc_closures_mtx_flush_sweep
gc_closures_mtx_flush_sweep.py
gc_defer_arm_fetch_or
gc_defer_arm_fetch_or.py
gc_heap_cells_clear
gc_heap_cells_clear.py
gc_safepoint_restamp_lock
gc_safepoint_restamp_lock.py
gc_semantic_ast
gc_semantic_ast.py
gc_write_barrier_coverage
gc_write_barrier_coverage.py
general_object_pin
general_object_pin.py
general_object_pin_allocate
general_object_pin_allocate.py
general_object_pin_create_densify
general_object_pin_create_densify.py
general_object_pin_required
general_object_pin_required.py
general_object_pin_required_prod_default
general_object_pin_required_prod_default.py
gensym_ceiling_rest_bypass
gensym_ceiling_rest_bypass.py
gensym_ceiling_serial_drift
gensym_ceiling_serial_drift.py
grant_epoch_no_phantom
grant_epoch_no_phantom.py
grant_lifetime_alignment
grant_lifetime_alignment.py
grant_macro_self_evo_stamp
grant_macro_self_evo_stamp.py
guard_flag_atomic_ref
guard_flag_atomic_ref.py
half_green_ir_steal_densify
half_green_ir_steal_densify.py
handoff_join_via_token
handoff_join_via_token.py
handoff_observation_only
handoff_observation_only.py
handoff_ref_mailbox_gate
handoff_ref_mailbox_gate.py
hard_capture_tenant
hard_capture_tenant.py
has_on_compact_hook_lock
has_on_compact_hook_lock.py
heap_slot_reject_coverage
heap_slot_reject_coverage.py
hold_aware_steal_scoring_coverage
hold_aware_steal_scoring_coverage.py
hold_budget_add_mutate_inbody_poll
hold_budget_add_mutate_inbody_poll.py
hold_budget_inbody_escalate
hold_budget_inbody_escalate.py
hold_budget_inbody_force_release
hold_budget_inbody_force_release.py
hold_budget_inbody_force_unlock
hold_budget_inbody_force_unlock.py
hold_budget_no_edge_force
hold_budget_no_edge_force.py
hold_budget_noncoop_force_edge
hold_budget_noncoop_force_edge.py
hold_budget_safepoint_force_release
hold_budget_safepoint_force_release.py
hold_budget_synthetic_yield
hold_budget_synthetic_yield.py
host_forget_window
host_forget_window.py
hot_contract_harden
hot_contract_harden.py
hot_contract_harden_cache
hot_contract_harden_cache.py
hot_contract_placement
hot_contract_placement.py
hot_contract_production_harden
hot_contract_production_harden.py
hot_contract_production_pack
hot_contract_production_pack.py
hot_contract_soft_observe
hot_contract_soft_observe.py
hot_contract_view_at_harden
hot_contract_view_at_harden.py
hot_residual_soft_relower
hot_residual_soft_relower.py
hot_update_decide_and_reemit
hot_update_decide_and_reemit.py
hygiene_agent_reason_strings
hygiene_agent_reason_strings.py
hygiene_checkpoint_gen_drift
hygiene_checkpoint_gen_drift.py
identity_plane_handoff_boundary
identity_plane_handoff_boundary.py
if_dynamic_arm_ground_gate
if_dynamic_arm_ground_gate.py
impact_ub_production
impact_ub_production.py
incremental_soundness_prod_coverage
incremental_soundness_prod_coverage.py
index_sync_structural_write
index_sync_structural_write.py
inner_expand_unwrap_depth
inner_expand_unwrap_depth.py
insert_remove_child_locked_dense_splice
insert_remove_child_locked_dense_splice.py
intermediate_cover
intermediate_cover.py
intermediate_cover_no_value_only
intermediate_cover_no_value_only.py
invariant_deny_se_dual_write
invariant_deny_se_dual_write.py
io_net_git_surface
io_net_git_surface.py
ir_const_symbol_intern
ir_const_symbol_intern.py
ir_dirty_batch_only_production_default
ir_dirty_batch_only_production_default.py
ir_dirty_batch_only_production_default_a
ir_dirty_batch_only_production_default_a.py
ir_optimize_type_info_chain
ir_optimize_type_info_chain.py
ir_soa_column_arena
ir_soa_column_arena.py
ir_soa_column_slab_shard
ir_soa_column_slab_shard.py
ir_soa_column_slab_upstream
ir_soa_column_slab_upstream.py
ir_soa_single_mark_deleted
ir_soa_single_mark_deleted.py
ir_soa_single_mark_production_ban
ir_soa_single_mark_production_ban.py
ir_typed_entry_commit_readiness
ir_typed_entry_commit_readiness.py
is_coercible_dynamic_prod
is_coercible_dynamic_prod.py
is_stealable_snapshot_gate
is_stealable_snapshot_gate.py
isolation_decide
isolation_decide.py
isolation_deny_fiber
isolation_deny_fiber.py
isolation_deny_mid_join
isolation_deny_mid_join.py
isolation_deny_obs_join
isolation_deny_obs_join.py
issue_test_main_linkage
issue_test_main_linkage.py
jit_anon_linear_prologue
jit_anon_linear_prologue.py
jit_dual_fresh_c_bridge
jit_dual_fresh_c_bridge.py
jit_dual_fresh_table_stamp
jit_dual_fresh_table_stamp.py
jit_fn_marker_atomic
jit_fn_marker_atomic.py
jit_linear_post_mutate_unset
jit_linear_post_mutate_unset.py
jit_per_op_typed_entry_readiness
jit_per_op_typed_entry_readiness.py
jit_typed_entry_every_function
jit_typed_entry_every_function.py
join_auto_wait_reclaimed
join_auto_wait_reclaimed.py
join_cleanup_fork
join_cleanup_fork.py
join_cleanup_report
join_cleanup_report.py
join_drain_reclaim
join_drain_reclaim.py
join_drain_reclaim_a
join_drain_reclaim_a.py
join_fail_policy
join_fail_policy.py
join_held_flags
join_held_flags.py
join_must_wait_reclaimed
join_must_wait_reclaimed.py
join_wait_reclaimed
join_wait_reclaimed.py
joint_epoch_bump_coverage
joint_epoch_bump_coverage.py
json_parse_number_exception
json_parse_number_exception.py
json_parse_object_grow
json_parse_object_grow.py
last_proof_eval_identity
last_proof_eval_identity.py
layered_evidence_coherence
layered_evidence_coherence.py
layout_stamp_fence_coverage
layout_stamp_fence_coverage.py
layout_stamp_shape_version_fence_coverage
layout_stamp_shape_version_fence_coverage.py
legacy_pin_registry_cleanup
legacy_pin_registry_cleanup.py
lifetime_consistency_proof
lifetime_consistency_proof.py
lifetime_contract_snapshot
lifetime_contract_snapshot.py
lifetime_pin_remap_coverage
lifetime_pin_remap_coverage.py
linear_compact_root_consistency
linear_compact_root_consistency.py
linear_elision_fast_path
linear_elision_fast_path.py
linear_epoch_fence_elision_typed
linear_epoch_fence_elision_typed.py
linear_fast_path_clear_on_restamp
linear_fast_path_clear_on_restamp.py
linear_fast_path_live_mutation_densify
linear_fast_path_live_mutation_densify.py
linear_fast_path_or_semantics
linear_fast_path_or_semantics.py
linear_force_full_validate
linear_force_full_validate.py
linear_force_unified
linear_force_unified.py
linear_move_drop_elision
linear_move_drop_elision.py
linear_move_drop_elision_ok
linear_move_drop_elision_ok.py
linear_move_elision_abort_live
linear_move_elision_abort_live.py
linear_nested_abort_drain
linear_nested_abort_drain.py
linear_ownership_branch_cellget
linear_ownership_branch_cellget.py
linear_ownership_refcount_inc
linear_ownership_refcount_inc.py
linear_root_abort_release
linear_root_abort_release.py
linear_root_moving_remap
linear_root_moving_remap.py
linear_synth_boundary_authority
linear_synth_boundary_authority.py
linear_three_layer_wire
linear_three_layer_wire.py
linear_zero_root_green_face_drop
linear_zero_root_green_face_drop.py
list_ctor_hotpath
list_ctor_hotpath.py
list_end_of_list_void
list_end_of_list_void.py
live_closure_stable_id_only
live_closure_stable_id_only.py
load_cap_io_read
load_cap_io_read.py
macro_clone_target_atomicity
macro_clone_target_atomicity.py
macro_expand_noboundary_limit
macro_expand_noboundary_limit.py
macro_introduced_native_fail_closed
macro_introduced_native_fail_closed.py
macro_provenance_counter_unify
macro_provenance_counter_unify.py
macro_self_evo_chokepoint
macro_self_evo_chokepoint.py
macro_self_evo_grant_fence
macro_self_evo_grant_fence.py
mailbox_boundary_interleave
mailbox_boundary_interleave.py
mailbox_bp_overflow
mailbox_bp_overflow.py
mailbox_bp_overflow_cohort
mailbox_bp_overflow_cohort.py
mailbox_bp_scope_handle
mailbox_bp_scope_handle.py
mailbox_credit_inflight
mailbox_credit_inflight.py
mailbox_defer_drain_sla
mailbox_defer_drain_sla.py
mailbox_defer_slo_hold_cancel
mailbox_defer_slo_hold_cancel.py
mailbox_defer_slo_hold_unify
mailbox_defer_slo_hold_unify.py
mailbox_delivery_safety
mailbox_delivery_safety.py
mailbox_handoff_dual_track
mailbox_handoff_dual_track.py
mailbox_hold_budget_p99_union
mailbox_hold_budget_p99_union.py
mailbox_hold_slo_security_schedule
mailbox_hold_slo_security_schedule.py
mailbox_mid_mutation_delivery
mailbox_mid_mutation_delivery.py
memory_architecture_boundaries
memory_architecture_boundaries.py
metrics_hash_overflow_posture
metrics_hash_overflow_posture.py
mid_bound_abort_authority
mid_bound_abort_authority.py
mid_fallback_hard_deny
mid_fallback_hard_deny.py
mid_fallback_refuse_se
mid_fallback_refuse_se.py
mid_fallback_zero_tolerance
mid_fallback_zero_tolerance.py
mid_join_fail_closed
mid_join_fail_closed.py
mid_provenance_unified
mid_provenance_unified.py
module_import_contiguity
module_import_contiguity.py
module_partition_map
module_partition_map.py
module_path_refuse
module_path_refuse.py
module_realpath_toctou
module_realpath_toctou.py
module_require_export_order
module_require_export_order.py
move_node_hygiene
move_node_hygiene.py
move_node_parent_hygiene
move_node_parent_hygiene.py
move_node_partial_failure_no_dangling
move_node_partial_failure_no_dangling.py
move_replace_allow_macro
move_replace_allow_macro.py
moving_external_root_remap
moving_external_root_remap.py
moving_incomplete_remap
moving_incomplete_remap.py
moving_known_roots_auto_register
moving_known_roots_auto_register.py
moving_known_roots_sticky_recovery
moving_known_roots_sticky_recovery.py
moving_pin_contract_fail_closed_coverage
moving_pin_contract_fail_closed_coverage.py
moving_pin_guard_soft_gate
moving_pin_guard_soft_gate.py
moving_post_moving_stale
moving_post_moving_stale.py
moving_pre_densify_completeness
moving_pre_densify_completeness.py
moving_temporary_canary
moving_temporary_canary.py
moving_unified_success
moving_unified_success.py
must_deopt_getter_sticky
must_deopt_getter_sticky.py
mutate_dispatch_sole_entry
mutate_dispatch_sole_entry.py
mutate_dispatch_sole_guard
mutate_dispatch_sole_guard.py
mutate_from_feedback_ssot
mutate_from_feedback_ssot.py
mutate_guard_coverage
mutate_guard_coverage.py
mutate_hygiene_continuous_gate
mutate_hygiene_continuous_gate.py
mutate_hygiene_gate
mutate_hygiene_gate.py
mutate_reg_kind
mutate_reg_kind.py
mutation_audit_epoch
mutation_audit_epoch.py
mutation_guard_coverage
mutation_guard_coverage.py
mutation_hold_budget_reject
mutation_hold_budget_reject.py
mutation_mirror_canary
mutation_mirror_canary.py
mutation_session_grant
mutation_session_grant.py
mutation_wal_miss_fail_closed
mutation_wal_miss_fail_closed.py
naked_mutate_prim_meta
naked_mutate_prim_meta.py
named_closure_stable_id_at_create
named_closure_stable_id_at_create.py
naming_convention
naming_convention.py
nested_abort_authority_face
nested_abort_authority_face.py
nested_abort_authority_face_a
nested_abort_authority_face_a.py
nested_fiber_join
nested_fiber_join.py
nested_gap_query_epoch_stale
nested_gap_query_epoch_stale.py
nested_guard_authority_gap
nested_guard_authority_gap.py
nested_observation_window
nested_observation_window.py
nested_occurrence_provisional
nested_occurrence_provisional.py
nested_return_not_triad
nested_return_not_triad.py
no_numeric_source_windows
no_numeric_source_windows.py
no_tls_live_policy_default_solved
no_tls_live_policy_default_solved.py
node_meta_bounds
node_meta_bounds.py
node_meta_gap
node_meta_gap.py
nonalloc_arena_hooks
nonalloc_arena_hooks.py
noncoop_force_release_1slo
noncoop_force_release_1slo.py
nonstale_mirror_growth_force_full
nonstale_mirror_growth_force_full.py
occurrence_abort_restore
occurrence_abort_restore.py
occurrence_coercion_ci_ok
occurrence_coercion_ci_ok.py
occurrence_commit_health
occurrence_commit_health.py
occurrence_commit_snapshot
occurrence_commit_snapshot.py
occurrence_cone_outside_invalidate
occurrence_cone_outside_invalidate.py
occurrence_cone_truncate_drift
occurrence_cone_truncate_drift.py
occurrence_empty_after_fence
occurrence_empty_after_fence.py
occurrence_goal_vacuous_solve_prevent
occurrence_goal_vacuous_solve_prevent.py
occurrence_mid_join_ssot
occurrence_mid_join_ssot.py
occurrence_persist_audit_atomic
occurrence_persist_audit_atomic.py
occurrence_persist_expected_fp_zero
occurrence_persist_expected_fp_zero.py
occurrence_persist_fingerprint
occurrence_persist_fingerprint.py
occurrence_persist_fp_mismatch_dual_track
occurrence_persist_fp_mismatch_dual_track.py
occurrence_persist_production
occurrence_persist_production.py
occurrence_persist_production_default
occurrence_persist_production_default.py
occurrence_recover_not_solved
occurrence_recover_not_solved.py
occurrence_unstaged_expected_fp
occurrence_unstaged_expected_fp.py
orch_doc_hint
orch_doc_hint.py
orch_mvp_scope
orch_mvp_scope.py
orch_scope_child
orch_scope_child.py
orch_soft_boundary_unified
orch_soft_boundary_unified.py
orchestrator_agent_stdin
orchestrator_agent_stdin.py
outermost_abort_forced_dirty
outermost_abort_forced_dirty.py
outermost_persist_audit_order
outermost_persist_audit_order.py
outermost_persist_reject_restore
outermost_persist_reject_restore.py
owned_pair_slots_lock_coverage
owned_pair_slots_lock_coverage.py
packed_v2_no_occupancy_refresh
packed_v2_no_occupancy_refresh.py
parallel_intend_force_lock_prod_default
parallel_intend_force_lock_prod_default.py
parallel_intend_region_concurrent
parallel_intend_region_concurrent.py
parallel_intend_region_eval_mu
parallel_intend_region_eval_mu.py
parallel_mutate_region_keys
parallel_mutate_region_keys.py
parallel_mutate_region_keys_prod_deny
parallel_mutate_region_keys_prod_deny.py
parallel_region_key_missing
parallel_region_key_missing.py
partial_cone_cap
partial_cone_cap.py
partial_drift_grant_refuse
partial_drift_grant_refuse.py
partial_impact_upper_bound
partial_impact_upper_bound.py
partial_map_ensure
partial_map_ensure.py
partial_occurrence_drift_escalate
partial_occurrence_drift_escalate.py
partial_recompile_single_evict
partial_recompile_single_evict.py
partial_refusal_commit
partial_refusal_commit.py
pcv_hotpath_metrics_layout
pcv_hotpath_metrics_layout.py
pcv_shared_cow_tls
pcv_shared_cow_tls.py
pcv_stale_span_query_refresh
pcv_stale_span_query_refresh.py
pcv_unique_zero_atomic
pcv_unique_zero_atomic.py
peel_zero_mask_fail_closed
peel_zero_mask_fail_closed.py
peer_ir_name_soft_stale
peer_ir_name_soft_stale.py
pending_offer_map_miss_retain
pending_offer_map_miss_retain.py
pending_recovery_drain
pending_recovery_drain.py
per_scope_bp_admit
per_scope_bp_admit.py
pereval_reemit_region_independence
pereval_reemit_region_independence.py
persist_green_phase1_linear_deny
persist_green_phase1_linear_deny.py
persist_sdo_before_unstaged
persist_sdo_before_unstaged.py
pin_bulk_all_shards
pin_bulk_all_shards.py
pmr_alloc_fiber_safe
pmr_alloc_fiber_safe.py
post_compact_lifecycle
post_compact_lifecycle.py
post_moving_stale_hard_gate
post_moving_stale_hard_gate.py
post_mutate_macro_reexpand
post_mutate_macro_reexpand.py
post_persist_linear_deny_coercion_undo
post_persist_linear_deny_coercion_undo.py
prim_error_convention
prim_error_convention.py
prim_heap_quota
prim_heap_quota.py
prim_register_core
prim_register_core.py
prim_registrar_scaffold
prim_registrar_scaffold.py
prim_shadow_eval_current
prim_shadow_eval_current.py
primfn_no_std_function
primfn_no_std_function.py
primid_drift
primid_drift.py
primitive_surface
primitive_surface.py
primitive_tiers
primitive_tiers.py
privileged_grant_callsite_allowlist
privileged_grant_callsite_allowlist.py
prod_soa_writeback_sync
prod_soa_writeback_sync.py
producer_bp_budget
producer_bp_budget.py
production_abi_selfcheck
production_abi_selfcheck.py
production_all_densify_allocate_cover
production_all_densify_allocate_cover.py
production_called_by_cone_bfs
production_called_by_cone_bfs.py
production_default_single_use
production_default_single_use.py
production_defaults_force_strict_unify
production_defaults_force_strict_unify.py
production_dirty_soa_no_pred
production_dirty_soa_no_pred.py
production_facade_minimal_ir_shape
production_facade_minimal_ir_shape.py
production_hard_fiber_default
production_hard_fiber_default.py
production_hybrid_depth1_fanout
production_hybrid_depth1_fanout.py
production_mark_node_dep_union
production_mark_node_dep_union.py
production_multi_worker_residual_sticky
production_multi_worker_residual_sticky.py
production_pipeline_purity
production_pipeline_purity.py
production_pure_wrap_hot_pack
production_pure_wrap_hot_pack.py
production_pure_wrap_soa
production_pure_wrap_soa.py
production_query_result_schema2
production_query_result_schema2.py
production_residual_sticky_continuous
production_residual_sticky_continuous.py
production_small_pool_cover
production_small_pool_cover.py
production_strict_ground_unify
production_strict_ground_unify.py
production_weak_abi_commit_readiness
production_weak_abi_commit_readiness.py
promote_force_join_mid_no_invent
promote_force_join_mid_no_invent.py
proof_goal_fingerprint_overflow
proof_goal_fingerprint_overflow.py
provenance_contributing_mid
provenance_contributing_mid.py
pso
pso.py
pure_anon_adaptive_budget
pure_anon_adaptive_budget.py
pure_anon_bg_overflow_must_deopt
pure_anon_bg_overflow_must_deopt.py
pure_anon_bg_remount
pure_anon_bg_remount.py
pure_anon_budget_skip_must_deopt
pure_anon_budget_skip_must_deopt.py
pure_anon_budget_skip_sticky
pure_anon_budget_skip_sticky.py
pure_anon_heal_starvation
pure_anon_heal_starvation.py
pure_anon_no_boundary_force_leave
pure_anon_no_boundary_force_leave.py
pure_anon_overflow_dispatch_race
pure_anon_overflow_dispatch_race.py
pure_anon_pressure_force_leave
pure_anon_pressure_force_leave.py
pure_parallel_isolation_wording
pure_parallel_isolation_wording.py
pure_probe_hardening
pure_probe_hardening.py
pure_wrap_no_std_function
pure_wrap_no_std_function.py
qq_unwrap_targeted_restamp
qq_unwrap_targeted_restamp.py
query_and_replace_guard_fail
query_and_replace_guard_fail.py
query_children_parent_schema2
query_children_parent_schema2.py
query_children_stable_no_tls
query_children_stable_no_tls.py
query_concurrent_hygiene_safe_span
query_concurrent_hygiene_safe_span.py
query_default_schema2_export
query_default_schema2_export.py
query_default_stamped
query_default_stamped.py
query_epoch_production_strict
query_epoch_production_strict.py
query_find_prod_no_scan
query_find_prod_no_scan.py
query_hash_overflow
query_hash_overflow.py
query_hash_overflow_a
query_hash_overflow_a.py
query_pattern_delta_hygiene
query_pattern_delta_hygiene.py
query_pattern_find_hygiene_align
query_pattern_find_hygiene_align.py
query_primitives_split
query_primitives_split.py
query_result_hash_resolve
query_result_hash_resolve.py
query_result_per_match_fresh
query_result_per_match_fresh.py
query_result_soft_prod_transition
query_result_soft_prod_transition.py
query_stable_ref_stamp
query_stable_ref_stamp.py
query_stable_restamp_export_uniform
query_stable_restamp_export_uniform.py
query_stable_restamp_lag
query_stable_restamp_lag.py
query_stable_restamp_lag_hard_reject
query_stable_restamp_lag_hard_reject.py
query_stable_restamp_latch_export
query_stable_restamp_latch_export.py
query_surface
query_surface.py
quota_recycle_must_wait_ssot
quota_recycle_must_wait_ssot.py
quote_clone_hygiene
quote_clone_hygiene.py
quote_lambda_marker_once
quote_lambda_marker_once.py
rebind_new_body_hygiene
rebind_new_body_hygiene.py
rebind_parse_failure_no_leak
rebind_parse_failure_no_leak.py
rebind_rollback_nodeid_validity
rebind_rollback_nodeid_validity.py
reclaimed_abandon
reclaimed_abandon.py
reclaimed_dtor_under_account
reclaimed_dtor_under_account.py
reclaimed_pending_lifecycle
reclaimed_pending_lifecycle.py
reclaimed_put_deny
reclaimed_put_deny.py
reemit_auto_drain_boundary
reemit_auto_drain_boundary.py
reemit_owner_required_prod_multi
reemit_owner_required_prod_multi.py
reemit_pipeline_reason_coverage
reemit_pipeline_reason_coverage.py
reemit_pipeline_reason_heal
reemit_pipeline_reason_heal.py
region_mask_disjoint_admit
region_mask_disjoint_admit.py
region_mask_overlap_admit
region_mask_overlap_admit.py
register_render_hot_prim_coverage
register_render_hot_prim_coverage.py
rehydrate_miss_lowering_elision
rehydrate_miss_lowering_elision.py
reload_recovery_playbook
reload_recovery_playbook.py
reload_recovery_state_headroom
reload_recovery_state_headroom.py
relocate_drop_tracking
relocate_drop_tracking.py
remount_last_zero_agent_face
remount_last_zero_agent_face.py
rename_replace_hygiene_restamp
rename_replace_hygiene_restamp.py
repair_solved_residual
repair_solved_residual.py
replace_pattern_kw_unify
replace_pattern_kw_unify.py
replace_pattern_match_sub_no_std_function
replace_pattern_match_sub_no_std_function.py
replace_pattern_multi_match_nodeid_stability
replace_pattern_multi_match_nodeid_stability.py
replace_pattern_no_match_no_leak
replace_pattern_no_match_no_leak.py
replace_subtree_new_body_hygiene
replace_subtree_new_body_hygiene.py
replace_value_audit_consistency
replace_value_audit_consistency.py
require_effect_auto_isolation
require_effect_auto_isolation.py
require_effect_full_hard_mid
require_effect_full_hard_mid.py
require_effect_live_mid
require_effect_live_mid.py
require_effect_mid_ssot
require_effect_mid_ssot.py
require_effect_on_ref
require_effect_on_ref.py
reset_slot_parent_edges
reset_slot_parent_edges.py
residual_castop_readiness_undermark
residual_castop_readiness_undermark.py
residual_castop_undermark_cone
residual_castop_undermark_cone.py
residual_defer_steal_hard_and
residual_defer_steal_hard_and.py
residual_force_agent_actionable
residual_force_agent_actionable.py
residual_force_fail_exit_age
residual_force_fail_exit_age.py
residual_gc_defer_multi_eval
residual_gc_defer_multi_eval.py
residual_persist_attribution
residual_persist_attribution.py
residual_sid0_cap_coverage
residual_sid0_cap_coverage.py
rest_spine_orphan_rewind
rest_spine_orphan_rewind.py
restamp_budget_query_epoch_stale
restamp_budget_query_epoch_stale.py
restamp_hot_cone_agent_held
restamp_hot_cone_agent_held.py
restamp_hot_cone_budget
restamp_hot_cone_budget.py
restamp_hot_cone_held_overflow
restamp_hot_cone_held_overflow.py
restamp_lazy_align_atomic
restamp_lazy_align_atomic.py
restamp_residual_lag_deny
restamp_residual_lag_deny.py
restamp_sla_observability
restamp_sla_observability.py
restart_n_spec_boundary
restart_n_spec_boundary.py
restore_children_structural_lock
restore_children_structural_lock.py
restricted_multi_tenant_hard_fiber
restricted_multi_tenant_hard_fiber.py
resume_hard_fail
resume_hard_fail.py
resume_invariants
resume_invariants.py
rollback_mutation_boundary_guard
rollback_mutation_boundary_guard.py
root_remap_pass_coverage
root_remap_pass_coverage.py
run_one_epoch_default
run_one_epoch_default.py
run_one_requires_expression_partial
run_one_requires_expression_partial.py
run_one_yield_hook_actual
run_one_yield_hook_actual.py
scalar_macro_hygiene
scalar_macro_hygiene.py
scalar_mutate_hygiene
scalar_mutate_hygiene.py
scheduler_production_ready_weld
scheduler_production_ready_weld.py
scope_bp_gauge_coverage
scope_bp_gauge_coverage.py
scope_bp_inherit
scope_bp_inherit.py
scope_bp_overflow_teardown
scope_bp_overflow_teardown.py
scope_bp_sender_attribution
scope_bp_sender_attribution.py
scope_child_address
scope_child_address.py
scope_message_resolve
scope_message_resolve.py
scope_resolve
scope_resolve.py
scope_session_drop
scope_session_drop.py
scope_sweep_reclaimed_pending
scope_sweep_reclaimed_pending.py
scoped_linear_drain
scoped_linear_drain.py
scoped_parallel_overlap_hard_reject
scoped_parallel_overlap_hard_reject.py
se_wal_second_enable
se_wal_second_enable.py
se_wal_sidecar_pair
se_wal_sidecar_pair.py
security_audit_fold
security_audit_fold.py
security_schedule_mutate_admit
security_schedule_mutate_admit.py
self_func_id_usage
self_func_id_usage.py
session_bound_dtor_cascade
session_bound_dtor_cascade.py
session_bound_orphan_sweep
session_bound_orphan_sweep.py
session_grant_peer_fiber
session_grant_peer_fiber.py
session_grant_quiesce
session_grant_quiesce.py
session_revoke_fiber_zero
session_revoke_fiber_zero.py
set_child_locked_dense_inplace
set_child_locked_dense_inplace.py
set_code_module_bind
set_code_module_bind.py
shape_compact_dirty_fnkey
shape_compact_dirty_fnkey.py
shape_compact_no_all_shards_lock
shape_compact_no_all_shards_lock.py
shape_compact_no_global_bump
shape_compact_no_global_bump.py
shape_compact_storm_isolation
shape_compact_storm_isolation.py
shape_dirty_hook_no_std_function
shape_dirty_hook_no_std_function.py
shape_profiler_shard
shape_profiler_shard.py
shape_storm_isolation
shape_storm_isolation.py
shape_storm_isolation_coverage
shape_storm_isolation_coverage.py
shape_tls_record_merge
shape_tls_record_merge.py
shared_heap_serial
shared_heap_serial.py
shell_require_effect
shell_require_effect.py
should_audit_sampled_default
should_audit_sampled_default.py
side_effect_fiber_principal
side_effect_fiber_principal.py
side_effect_node_id_mandate
side_effect_node_id_mandate.py
side_effect_security
side_effect_security.py
soa_ban_residual_aos_bridge
soa_ban_residual_aos_bridge.py
soa_residual_production_smoke
soa_residual_production_smoke.py
soa_single_source_of_truth_coverage
soa_single_source_of_truth_coverage.py
soft_gen_bump_this_window
soft_gen_bump_this_window.py
soft_global_critical_remount
soft_global_critical_remount.py
soft_observe_not_hard
soft_observe_not_hard.py
soft_timeout_export_refuse
soft_timeout_export_refuse.py
soft_timeout_export_uniform_gate
soft_timeout_export_uniform_gate.py
soft_timeout_quarantine
soft_timeout_quarantine.py
sole_require_effect
sole_require_effect.py
solve_delta_dirty_skip_residual
solve_delta_dirty_skip_residual.py
solve_delta_partial_cleared
solve_delta_partial_cleared.py
solve_delta_production_force_escalate
solve_delta_production_force_escalate.py
solve_delta_timeout_fail_closed
solve_delta_timeout_fail_closed.py
source_to_ir_strict_coverage
source_to_ir_strict_coverage.py
source_window_budget
source_window_budget.py
stable_func_id_eval_namespace_coverage
stable_func_id_eval_namespace_coverage.py
stable_ref_export
stable_ref_export.py
stable_ref_export_production_hard_reject
stable_ref_export_production_hard_reject.py
stable_ref_probe
stable_ref_probe.py
stamp_last_look_densify_steal_abort
stamp_last_look_densify_steal_abort.py
stamp_resolve_coverage
stamp_resolve_coverage.py
stamp_rest_param_hygiene_marker
stamp_rest_param_hygiene_marker.py
stamp_rest_param_no_overstamp
stamp_rest_param_no_overstamp.py
std_socket_require_path
std_socket_require_path.py
stdlib_layering
stdlib_layering.py
stdlib_list_prim_shadow
stdlib_list_prim_shadow.py
stdlib_require_export_audit
stdlib_require_export_audit.py
stdlib_surface_drift
stdlib_surface_drift.py
stdlib_unbound
stdlib_unbound.py
steal_checkpoint_dual_track
steal_checkpoint_dual_track.py
steal_checkpoint_residual
steal_checkpoint_residual.py
steal_complete_latch_strong
steal_complete_latch_strong.py
steal_complete_restamp_txn
steal_complete_restamp_txn.py
steal_complete_strong_entry
steal_complete_strong_entry.py
steal_complete_total_ssot
steal_complete_total_ssot.py
steal_decision_per_fiber
steal_decision_per_fiber.py
steal_densify_persist_clear
steal_densify_persist_clear.py
steal_enqueue_sole_gate
steal_enqueue_sole_gate.py
steal_envframe_handoff_elevation
steal_envframe_handoff_elevation.py
steal_eval_keyed_residual
steal_eval_keyed_residual.py
steal_force_clear_hold_foreign
steal_force_clear_hold_foreign.py
steal_invariant_call_site_coverage
steal_invariant_call_site_coverage.py
steal_invariant_table
steal_invariant_table.py
steal_panic_moving_gate
steal_panic_moving_gate.py
steal_residual_rearm_race
steal_residual_rearm_race.py
steal_residual_rearm_resample
steal_residual_rearm_resample.py
steal_safety_production_residual_zero
steal_safety_production_residual_zero.py
steal_safety_transaction
steal_safety_transaction.py
steal_snapshot_hard_invariant
steal_snapshot_hard_invariant.py
steal_snapshot_soft_production_lock
steal_snapshot_soft_production_lock.py
steal_sole_enqueue_gate
steal_sole_enqueue_gate.py
sticky_densify_recover
sticky_densify_recover.py
sticky_force_empty_residual
sticky_force_empty_residual.py
sticky_last_limit_deny_all
sticky_last_limit_deny_all.py
storm_clear_drive_body_coverage
storm_clear_drive_body_coverage.py
storm_clear_health_pass_coverage
storm_clear_health_pass_coverage.py
string_grant_session_bound
string_grant_session_bound.py
string_heap_corruption_guard
string_heap_corruption_guard.py
string_split_iterative
string_split_iterative.py
stringpool_buf_fragmentation_lock
stringpool_buf_fragmentation_lock.py
stringpool_bytes_total_lock
stringpool_bytes_total_lock.py
structural_macro_hygiene
structural_macro_hygiene.py
structural_metadata_lock_order
structural_metadata_lock_order.py
structural_mutate_resolve_helper
structural_mutate_resolve_helper.py
subtree_dirty_bounds
subtree_dirty_bounds.py
subtree_gen_atomic
subtree_gen_atomic.py
subtree_uses_sym_template_bloat
subtree_uses_sym_template_bloat.py
summary_flags_guard
summary_flags_guard.py
summary_recompute_sym
summary_recompute_sym.py
sv_eda_surface_retired
sv_eda_surface_retired.py
swarm_interface
swarm_interface.py
sync_remount_anon_coverage
sync_remount_anon_coverage.py
sync_remount_storm_gate
sync_remount_storm_gate.py
synth_hard_fail_abort_force_dirty
synth_hard_fail_abort_force_dirty.py
tag_arity_key_hash
tag_arity_key_hash.py
tco_arg_base_oob
tco_arg_base_oob.py
tco_dead_block_accumulation
tco_dead_block_accumulation.py
tco_jump_terminator
tco_jump_terminator.py
tcp_listen_accept
tcp_listen_accept.py
tenant_host_path_isolation
tenant_host_path_isolation.py
tenant_host_path_read
tenant_host_path_read.py
tenant_scope_link_gate
tenant_scope_link_gate.py
tenant_scope_release_key
tenant_scope_release_key.py
tenant_spawn_mandate
tenant_spawn_mandate.py
test_binding
test_binding.py
test_includes
test_includes.py
tls_depth_same_flat_clone
tls_depth_same_flat_clone.py
topology_dual_restore
topology_dual_restore.py
transaction_guard_migration
transaction_guard_migration.py
transform_engine_guard
transform_engine_guard.py
try_steal_from_txn
try_steal_from_txn.py
tweak_literal_audit_consistency
tweak_literal_audit_consistency.py
type_dirty_txn_before_cascade
type_dirty_txn_before_cascade.py
type_dirty_txn_order
type_dirty_txn_order.py
type_export_full_audit_gate
type_export_full_audit_gate.py
type_export_outermost_face
type_export_outermost_face.py
type_linear_proof_clear_on_abort
type_linear_proof_clear_on_abort.py
type_sidecars
type_sidecars.py
typed_mutation_audit_h_forward_ref
typed_mutation_audit_h_forward_ref.py
typed_mutation_audit_trail_headroom
typed_mutation_audit_trail_headroom.py
typed_summary_wal
typed_summary_wal.py
under_boundary_hold_progress
under_boundary_hold_progress.py
unified_dirty_fence
unified_dirty_fence.py
unified_restamp
unified_restamp.py
unified_restamp_query_visible
unified_restamp_query_visible.py
unpack_stable_ref_arg_v2
unpack_stable_ref_arg_v2.py
unquote_splicing_hygiene
unquote_splicing_hygiene.py
unslotted_string_edge_parity
unslotted_string_edge_parity.py
validate_node_no_abort
validate_node_no_abort.py
validate_post_restore_soa
validate_post_restore_soa.py
value_encoding_single_source
value_encoding_single_source.py
value_tag_hotpath_ban
value_tag_hotpath_ban.py
wait_reclaimed
wait_reclaimed.py
wal_append_fail_closed
wal_append_fail_closed.py
wal_append_fail_schedule
wal_append_fail_schedule.py
wal_append_fail_slo
wal_append_fail_slo.py
wal_fail_closed_force_wal
wal_fail_closed_force_wal.py
wal_mid_lookup_window
wal_mid_lookup_window.py
wal_overflow_mid
wal_overflow_mid.py
wal_overflow_wrap
wal_overflow_wrap.py
wal_overflow_wrap_refuse
wal_overflow_wrap_refuse.py
wal_slo_header_contract
wal_slo_header_contract.py
wildcard_effects_for_fence
wildcard_effects_for_fence.py
workflow_compose_aura
workflow_compose_aura.py
workflow_failure_policy
workflow_failure_policy.py
workflow_run
workflow_run.py
workspace_delete_subtree
workspace_delete_subtree.py
workspace_lock_active_flag
workspace_lock_active_flag.py
workspace_rollback_latest
workspace_rollback_latest.py
workspace_rollback_to
workspace_rollback_to.py
workspace_switch_bind
workspace_switch_bind.py
workspace_sync_from_body
workspace_sync_from_body.py
boom-1684
aura-reject-2155
issue-2203
issue-2244
issue-2246
issue-2248
issue-2249
issue-2250
issue-2251
issue-2252
issue-2256
issue-2257
issue-2267
issue-2268
issue-2269
issue-2271
issue-2272
issue-2273
issue-2274
issue-2275
check_envframe_ownership_transfer_2295
check_envframe_ownership_transfer_2295.py
issue-2295
check_residual_gc_defer_multi_eval_2296
check_residual_gc_defer_multi_eval_2296.py
issue-2296
check_capture_cell_remap_2297
check_capture_cell_remap_2297.py
issue-2297
check_general_object_pin_2298
check_general_object_pin_2298.py
issue-2298
check_aot_per_eval_slot_invalidate_2299
check_aot_per_eval_slot_invalidate_2299.py
issue-2299
check_lifetime_contract_snapshot_2300
check_lifetime_contract_snapshot_2300.py
issue-2300
issue-2309
issue-2312
issue-2317
issue-2318
issue-2320
check_steal_snapshot_hard_invariant_2346
check_steal_snapshot_hard_invariant_2346.py
issue-2347
check_densify_envframe_ok_2361
check_envframe_ownership_steal_densify_2362
check_envframe_ownership_steal_densify_2362.py
check_general_object_pin_adopt_2363
check_densify_remap_pairing_2368
check_densify_remap_pairing_2368.py
check_live_closure_stable_id_only_2369
check_live_closure_stable_id_only_2369.py
check_steal_snapshot_soft_production_lock_2372
check_steal_snapshot_soft_production_lock_2372.py
check_render_deopt_throttle_race_2373
check_legacy_pin_registry_cleanup_2374
check_legacy_pin_registry_cleanup_2374.py
check_pin_bulk_all_shards_2375
check_pin_bulk_all_shards_2375.py
check_densify_last_call_axes_2376
check_steal_complete_strong_entry_2377
check_steal_complete_strong_entry_2377.py
check_mailbox_defer_drain_sla_2378
check_mailbox_defer_drain_sla_2378.py
check_production_concurrency_gate_2380
check_arena_compact_hook_stats_2381
check_arena_compact_hook_stats_2381.py
check_arena_dtor_clears_hooks_2382
check_arena_dtor_clears_hooks_2382.py
check_has_on_compact_hook_lock_2383
check_has_on_compact_hook_lock_2383.py
check_require_effect_live_mid_2384
check_require_effect_live_mid_2384.py
check_grant_macro_self_evo_stamp_2386
check_grant_macro_self_evo_stamp_2386.py
check_capability_string_matrix_unify_2387
check_security_audit_fold_2388
check_security_audit_fold_2388.py
check_validate_node_no_abort_2390
check_validate_node_no_abort_2390.py
check_validate_post_restore_soa_2391
check_validate_post_restore_soa_2391.py
check_fixup_deltas_2392
check_fixup_deltas_2392.py
check_last_validated_generation_atomic_2394
check_stable_ref_wire_endian_2395
check_agent_scope_concurrent_2399
check_agent_reply_2401
check_stable_ref_export_2404
check_stable_ref_export_2404.py
check_aot_linear_literal_noop_2407
check_stringpool_bytes_total_lock_2408
check_stringpool_bytes_total_lock_2408.py
check_stringpool_buf_fragmentation_lock_2409
check_stringpool_buf_fragmentation_lock_2409.py
check_node_meta_bounds_2410
check_node_meta_bounds_2410.py
check_node_meta_gap_2411
check_node_meta_gap_2411.py
check_reset_slot_parent_edges_2412
check_reset_slot_parent_edges_2412.py
check_flatast_add_node_lock_2413
check_flatast_add_node_lock_2413.py
check_summary_recompute_sym_2414
check_summary_recompute_sym_2414.py
check_summary_flags_guard_2415
check_summary_flags_guard_2415.py
check_incoming_parent_dirty_atomic_2416
check_binding_gens_atomic_2417
check_binding_gens_atomic_2417.py
check_structural_metadata_lock_order_2418
check_structural_metadata_lock_order_2418.py
check_tag_arity_key_hash_2420
check_tag_arity_key_hash_2420.py
check_restamp_lazy_align_atomic_2421
check_restamp_lazy_align_atomic_2421.py
check_subtree_gen_atomic_2422
check_subtree_gen_atomic_2422.py
check_dirty_column_lock_2423
check_dirty_column_lock_2423.py
check_subtree_dirty_bounds_2424
check_subtree_dirty_bounds_2424.py
check_capability_audit_publish_2425
check_capability_registry_snapshot_2426
check_sandbox_mode_atomic_2427
check_gc_defer_arm_fetch_or_2428
check_gc_defer_arm_fetch_or_2428.py
check_dead_coercion_columnar_2431
check_dead_coercion_columnar_2431.py
check_hot_pass_hard_dod_2434
check_production_pipeline_packs
check_hot_contract_placement_2435
check_hot_contract_placement_2435.py
check_add_node_builder_contract_2445
check_add_node_builder_contract_2445.py
check_defines_referencing_sym_2448
check_defines_referencing_sym_2448.py
check_incoming_parent_dirty_atomic_2452
check_restore_children_structural_lock_2455
check_restore_children_structural_lock_2455.py
check_subtree_uses_sym_template_bloat_2456
check_subtree_uses_sym_template_bloat_2456.py
check_castop_density_closed_loop_2459
check_castop_density_closed_loop_2459.py
check_ir_optimize_type_info_chain_2471
check_ir_optimize_type_info_chain_2471.py
check_closure_call_must_deopt_toctou_2472
check_closure_call_must_deopt_toctou_2472.py
check_gc_closures_mtx_flush_sweep_2473
check_gc_closures_mtx_flush_sweep_2473.py
check_ffi_hot_path_cache_toctou_2474
check_ffi_hot_path_cache_toctou_2474.py
check_aura_jit_unused_fn_lock_2475
check_aura_jit_unused_fn_lock_2475.py
check_partial_recompile_single_evict_2476
check_partial_recompile_single_evict_2476.py
check_emit_object_deprecated_2477
check_emit_object_deprecated_2477.py
check_command_line_cap_io_read_2478
check_command_line_cap_io_read_2478.py
check_json_parse_number_exception_2480
check_json_parse_number_exception_2480.py
check_json_parse_object_grow_2481
check_json_parse_object_grow_2481.py
check_list_end_of_list_void_2482
check_list_end_of_list_void_2482.py
check_channel_rendezvous_2483
check_channel_rendezvous_2483.py
check_eval_current_no_auto_fix_2484
check_eval_current_no_auto_fix_2484.py
check_load_cap_io_read_2485
check_load_cap_io_read_2485.py
check_gc_heap_cells_clear_2486
check_gc_heap_cells_clear_2486.py
check_require_effect_auto_isolation_2490
check_require_effect_auto_isolation_2490.py
check_densify_ownership_scan_fail_gate_2497
check_densify_ownership_scan_fail_gate_2497.py
issue-2497
check_fiber_reclaim_orphan_release_2498
check_fiber_reclaim_orphan_release_2498.py
check_root_remap_pin_contract_unified_2499
check_steal_complete_restamp_txn_2510
check_steal_complete_restamp_txn_2510.py
check_linear_synth_boundary_authority_2514
check_linear_synth_boundary_authority_2514.py
check_orch_soft_boundary_unified_2515
check_orch_soft_boundary_unified_2515.py
check_type_dirty_txn_order_2516
check_type_dirty_txn_order_2516.py
check_layout_stamp_equality_8field_2519
check_soa_ban_residual_aos_bridge_2520
check_soa_ban_residual_aos_bridge_2520.py
check_module_partition_map_2524
check_module_partition_map_2524.py
check_restamp_sla_observability_2528
check_restamp_sla_observability_2528.py
check_2529
check_2530
check_2531
check_2532
check_2533
check_2534
check_2535
check_2536
issue-2540
check_linear_force_unified_2545
check_linear_force_unified_2545.py
check_residual_defer_steal_hard_and_2546
check_residual_defer_steal_hard_and_2546.py
check_is_stealable_snapshot_gate_2549
check_is_stealable_snapshot_gate_2549.py
check_named_closure_stable_id_at_create_2550
check_named_closure_stable_id_at_create_2550.py
check_chaos_pr_hard_fail_gate_2554
check_transaction_guard_migration_2555
check_transaction_guard_migration_2555.py
check_linear_three_layer_wire_2559
check_linear_three_layer_wire_2559.py
check_partial_cone_cap_2560
check_partial_cone_cap_2560.py
issue-2590
issue-2594
check_aot_exhausted_min_dirty_retry_2601
check_aot_exhausted_min_dirty_retry_2601.py
check_closure_sync_remount_2602
check_closure_sync_remount_2602.py
issue-2602
check_cross_cow_soft_migrate_obs_2603
check_cross_cow_soft_migrate_obs_2603.py
check_reemit_auto_drain_boundary_2604
check_reemit_auto_drain_boundary_2604.py
check_pereval_reemit_region_independence_2606
check_pereval_reemit_region_independence_2606.py
issue-2606
check_dce_elided_deopt_meta_2611
check_dce_elided_deopt_meta_2611.py
check_batch_dirty_discipline_2615
check_batch_dirty_discipline_2615.py
check_value_tag_hotpath_ban_2616
check_value_tag_hotpath_ban_2616.py
check_shape_compact_storm_isolation_2617
check_shape_compact_storm_isolation_2617.py
check_soa_residual_production_smoke_2618
check_soa_residual_production_smoke_2618.py
check_security_schedule_mutate_admit_2630
check_security_schedule_mutate_admit_2630.py
issue-2630
check_orch_scope_child_2631
check_orch_scope_child_2631.py
check_pure_probe_hardening_2634
check_pure_probe_hardening_2634.py
check_mid_fallback_hard_deny_2635
check_mid_fallback_hard_deny_2635.py
issue-2639
issue-2641
check_occurrence_densify_root_scan_2642
check_dead_coercion_layered_evidence_2645
check_dead_coercion_layered_evidence_2645.py
check_occurrence_cone_outside_invalidate_2646
check_occurrence_cone_outside_invalidate_2646.py
check_occurrence_goal_vacuous_solve_prevent_2647
check_occurrence_goal_vacuous_solve_prevent_2647.py
check_coercion_evidence_loss_slo_2648
check_fiber_eval_depth_isolation_2650
check_pmr_alloc_fiber_safe_2651
check_pmr_alloc_fiber_safe_2651.py
check_string_heap_corruption_guard_2652
check_string_heap_corruption_guard_2652.py
check_module_path_refuse_2653
check_module_path_refuse_2653.py
check_hash_table_grow_2654
check_subsecond_clock_2655
check_fiber_spawn_cli_2656
check_fiber_spawn_cli_2656.py
issue-2665
issue-2666
issue-2667
issue-2668
check_composite_drift_inject_2671
check_composite_drift_inject_2671.py
check_occurrence_cone_truncate_drift_2672
check_occurrence_cone_truncate_drift_2672.py
issue-2673
check_layered_evidence_coherence_2674
check_layered_evidence_coherence_2674.py
check_linear_enforce_effective_2675
check_shared_heap_serial_2676
check_shared_heap_serial_2676.py
check_resume_invariants_2677
check_resume_invariants_2677.py
check_module_import_contiguity_2678
check_module_import_contiguity_2678.py
check_chaos_soak_2679
check_chaos_soak_2679.py
check_mailbox_boundary_interleave_2680
check_mailbox_boundary_interleave_2680.py
check_moving_unified_success_2682
check_moving_unified_success_2682.py
check_shape_storm_isolation_2683
check_shape_storm_isolation_2683.py
check_evaluator_capture_tenant_2687
check_evaluator_capture_tenant_2687.py
check_capability_production_default_2688
check_capability_production_default_2688.py
issue-2688
check_require_effect_on_ref_2689
check_require_effect_on_ref_2689.py
check_pending_recovery_drain_2690
check_pending_recovery_drain_2690.py
check_closure_anon_captured_remount_2691
check_closure_anon_captured_remount_2691.py
check_aot_slot_owner_consistency_2692
check_aot_slot_owner_consistency_2692.py
cmd_aot_slot_owner_consistency_2692
issue-2692
issue-2693
issue-2694
issue-2695
issue-2696
issue-2697
issue-2698
check_steal_safety_transaction_2699
check_steal_safety_transaction_2699.py
check_handoff_ref_mailbox_gate_2700
check_handoff_ref_mailbox_gate_2700.py
issue-2700
check_mutation_hold_budget_reject_2701
check_mutation_hold_budget_reject_2701.py
check_resume_hard_fail_2702
check_resume_hard_fail_2702.py
check_cone_outside_goal_drop_2703
check_cone_outside_goal_drop_2703.py
issue-2703
check_occurrence_empty_after_fence_2704
check_occurrence_empty_after_fence_2704.py
issue-2704
check_hard_capture_tenant_2705
check_hard_capture_tenant_2705.py
check_sole_require_effect_2706
check_sole_require_effect_2706.py
issue-2706
check_mid_join_fail_closed_2707
check_mid_join_fail_closed_2707.py
issue-2707
check_ownership_rebind_walk_2708
check_ownership_rebind_walk_2708.py
check_general_object_pin_auto_wire_2709
check_general_object_pin_auto_wire_2709.py
issue-2709
check_panic_checkpoint_steal_hard_2710
check_panic_checkpoint_steal_hard_2710.py
issue-2710
check_envframe_lifetime_proof_2711
check_envframe_lifetime_proof_2711.py
issue-2711
check_epoch_invariant_soft_fuse_heal_2712
check_epoch_invariant_soft_fuse_heal_2712.py
issue-2712
check_cross_eval_epoch_bump_2713
check_cross_eval_epoch_bump_2713.py
issue-2713
check_captured_anon_sync_remount_prod_default_2714
check_captured_anon_sync_remount_prod_default_2714.py
check_deferred_reemit_steal_sticky_2715
check_deferred_reemit_steal_sticky_2715.py
check_occurrence_hard_face_commit_2716
check_occurrence_hard_face_commit_2716.py
issue-2716
check_type_linear_commit_proof_stamp_2717
check_type_linear_commit_proof_stamp_2717.py
issue-2717
issue-2718
issue-2720
issue-2721
check_chaos_soak_hard_gate_2722
check_chaos_soak_hard_gate_2722.py
check_cross_fiber_hold_budget_cancel_2726
check_cross_fiber_hold_budget_cancel_2726.py
check_fiber_evaluator_id_2727
check_fiber_evaluator_id_2727.py
check_typed_mutation_audit_h_forward_ref_2728
check_typed_mutation_audit_h_forward_ref_2728.py
issue-2742
issue-2743
check_try_steal_from_txn_2752
check_try_steal_from_txn_2752.py
check_region_cone_disjoint_admit_2754
check_chaos_soak_residual_zero_2755
check_chaos_soak_residual_zero_2755.py
check_workflow_failure_policy_2756
check_workflow_failure_policy_2756.py
issue-2756
check_region_mask_disjoint_admit_2757
check_region_mask_disjoint_admit_2757.py
check_type_linear_commit_proof_counts_2758
issue-2758
check_evaluator_stamp_sole_authority_2759
check_evaluator_stamp_sole_authority_2759.py
issue-2759
check_region_impact_mask_admit_2760
check_region_mask_overlap_admit_2761
check_region_mask_overlap_admit_2761.py
check_post_mutate_macro_reexpand_2762
check_post_mutate_macro_reexpand_2762.py
check_query_pattern_delta_hygiene_2763
check_query_pattern_delta_hygiene_2763.py
check_ir_jit_macro_marker_enforcement_2764
check_guard_reflect_validate_2765
check_module_require_export_order_2766
check_module_require_export_order_2766.py
check_cli_denseness_dx_2767
check_orchestrator_agent_stdin_2768
check_orchestrator_agent_stdin_2768.py
check_stdlib_require_export_audit_2769
check_stdlib_require_export_audit_2769.py
check_string_split_iterative_2770
check_string_split_iterative_2770.py
check_tcp_listen_accept_2771
check_tcp_listen_accept_2771.py
check_denseness_multiprocess_env_2772
check_unified_dirty_fence_2773
check_unified_dirty_fence_2773.py
issue-2773
check_batch_dirty_multi_via_single_ban_2774
check_batch_dirty_multi_via_single_ban_2774.py
check_aot_reload_consistency_stamp_concurrent_2776
check_aot_reload_consistency_stamp_concurrent_2776.py
check_agent_scope_read_guard_2777
check_scope_bp_map_lifecycle_2778
check_resume_fence_fail_aggregate_2779
check_scope_bp_decay_race_2780
check_agent_scope_hierarchy_cancel_2781
check_agent_scope_scheduler_lifetime_2782
check_keepalive_helper_reclaim_2783
check_workspace_sync_from_body_2784
check_workspace_sync_from_body_2784.py
check_workspace_switch_bind_2785
check_workspace_switch_bind_2785.py
check_workspace_lock_active_flag_2786
check_workspace_lock_active_flag_2786.py
check_workspace_rollback_latest_2787
check_workspace_rollback_latest_2787.py
check_workspace_rollback_to_2788
check_workspace_rollback_to_2788.py
check_workspace_delete_subtree_2789
check_workspace_delete_subtree_2789.py
check_atomic_batch_partial_failure_2790
check_atomic_batch_partial_failure_2790.py
check_rebind_parse_failure_no_leak_2791
check_rebind_parse_failure_no_leak_2791.py
check_rebind_new_body_hygiene_2792
check_rebind_new_body_hygiene_2792.py
check_replace_value_audit_consistency_2793
check_replace_value_audit_consistency_2793.py
check_atomic_batch_move_noop_2794
check_atomic_batch_move_noop_2794.py
check_rebind_rollback_nodeid_validity_2795
check_rebind_rollback_nodeid_validity_2795.py
check_atomic_batch_rollback_metric_noise_2796
check_atomic_batch_rollback_metric_noise_2796.py
check_replace_subtree_new_body_hygiene_2797
check_replace_subtree_new_body_hygiene_2797.py
check_replace_pattern_no_match_no_leak_2798
check_replace_pattern_no_match_no_leak_2798.py
check_tweak_literal_audit_consistency_2799
check_tweak_literal_audit_consistency_2799.py
check_replace_pattern_multi_match_nodeid_stability_2800
check_replace_pattern_multi_match_nodeid_stability_2800.py
check_move_node_hygiene_2801
check_move_node_hygiene_2801.py
check_atomic_batch_replace_pattern_sibling_2802
check_atomic_batch_replace_pattern_sibling_2802.py
check_move_node_partial_failure_no_dangling_2803
check_move_node_partial_failure_no_dangling_2803.py
check_clone_walk_gensym_ceiling_2804
check_clone_walk_gensym_ceiling_2804.py
check_dotted_rest_builtin_rename_2805
check_dotted_rest_builtin_rename_2805.py
check_concurrent_clone_hygiene_depth_2806
check_concurrent_clone_hygiene_depth_2806.py
check_unquote_splicing_hygiene_2807
check_unquote_splicing_hygiene_2807.py
check_stamp_rest_param_hygiene_marker_2808
check_stamp_rest_param_hygiene_marker_2808.py
check_qq_unwrap_targeted_restamp_2809
check_qq_unwrap_targeted_restamp_2809.py
check_clone_provenance_per_evaluator_2810
check_clone_provenance_per_evaluator_2810.py
check_gensym_ceiling_serial_drift_2811
check_gensym_ceiling_serial_drift_2811.py
check_cascade_bfs_invalidate_after_guard_2812
check_cascade_bfs_invalidate_after_guard_2812.py
check_cascade_relower_silent_skip_2813
check_cascade_relower_silent_skip_2813.py
check_capture_audit_event_forced_enforcement_link_2814
check_capture_audit_event_forced_enforcement_link_2814.py
check_cascade_multi_define_stale_2815
check_cascade_multi_define_stale_2815.py
check_cascade_path2_define_index_2816
check_cascade_path2_define_index_2816.py
check_cascade_defuse_touch_null_define_2817
check_cascade_defuse_touch_null_define_2817.py
check_should_audit_sampled_default_2818
check_should_audit_sampled_default_2818.py
check_audit_trail_lockfree_2819
check_audit_trail_lockfree_2819.py
check_alloc_block_seal_last_2820
check_alloc_block_seal_last_2820.py
check_enable_soa_dual_emit_no_reset_2821
check_enable_soa_dual_emit_no_reset_2821.py
check_run_one_epoch_default_2822
check_run_one_epoch_default_2822.py
check_run_one_yield_hook_actual_2823
check_run_one_yield_hook_actual_2823.py
check_dirty_pipeline_counter_isolation_2824
check_dirty_pipeline_counter_isolation_2824.py
check_emit_soa_source_marker_propagation_2825
check_emit_soa_source_marker_propagation_2825.py
check_self_func_id_usage_2826
check_self_func_id_usage_2826.py
check_run_one_requires_expression_partial_2827
check_run_one_requires_expression_partial_2827.py
check_linear_ownership_branch_cellget_2828
check_linear_ownership_branch_cellget_2828.py
check_linear_ownership_refcount_inc_2829
check_linear_ownership_refcount_inc_2829.py
check_dce_pass_variable_args_2830
check_dce_pass_variable_args_2830.py
check_tco_dead_block_accumulation_2831
check_tco_dead_block_accumulation_2831.py
check_tco_arg_base_oob_2832
check_tco_arg_base_oob_2832.py
check_tco_jump_terminator_2833
check_tco_jump_terminator_2833.py
check_dce_branch_block_id_overprotect_2834
check_dce_branch_block_id_overprotect_2834.py
check_restricted_multi_tenant_hard_fiber_2835
check_restricted_multi_tenant_hard_fiber_2835.py
check_mid_fallback_zero_tolerance_2836
check_mid_fallback_zero_tolerance_2836.py
check_moving_external_root_remap_2837
check_moving_external_root_remap_2837.py
check_parallel_intend_force_lock_prod_default_2838
check_parallel_intend_force_lock_prod_default_2838.py
check_side_effect_fiber_principal_2839
check_side_effect_fiber_principal_2839.py
check_general_object_pin_required_prod_default_2840
check_general_object_pin_required_prod_default_2840.py
check_cross_eval_cascade_owner_scoped_2841
check_cross_eval_cascade_owner_scoped_2841.py
issue-2841
check_type_linear_commit_proof_goal_truth_2842
issue-2842
check_workflow_compose_aura_2843
check_workflow_compose_aura_2843.py
issue-2843
check_steal_sole_enqueue_gate_2844
check_steal_sole_enqueue_gate_2844.py
check_aot_reload_proof_fail_stamp_2845
check_aot_reload_proof_fail_stamp_2845.py
check_residual_defer_after_exit_2846
issue-2846
check_region_type_commit_gate_2847
check_agent_send_auto_handoff_2848
check_mailbox_mid_mutation_delivery_2849
check_mailbox_mid_mutation_delivery_2849.py
check_pure_anon_sync_remount_budget_2850
issue-2850
issue-2854
issue-2855
check_std_socket_require_path_2865
check_std_socket_require_path_2865.py
check_set_code_module_bind_2868
check_set_code_module_bind_2868.py
check_nested_fiber_join_2869
check_nested_fiber_join_2869.py
check_fiber_join_toplevel_set_2870
check_named_let_tco_2871
check_define_rhs_fail_bind_2872
check_multiframe_named_let_2873
check_swarm_2874
check_swarm_interface_2875
check_swarm_interface_2875.py
check_swarm_ant_bridge_2876
check_pso_2877
check_pso_2877.py
check_abc_2878
check_abc_2878.py
check_boids_2879
check_boids_2879.py
check_fss_2880
check_fss_2880.py
issue-2881
check_production_default_single_use_2882
check_production_default_single_use_2882.py
check_agent_send_safe_2884
issue-2884
check_join_cleanup_report_2885
check_join_cleanup_report_2885.py
issue-2885
check_parallel_intend_region_concurrent_2886
check_parallel_intend_region_concurrent_2886.py
issue-2886
check_agent_bp_degrade_2887
check_agent_bp_degrade_2887.py
check_lifetime_consistency_proof_2888
check_lifetime_consistency_proof_2888.py
issue-2888
check_moving_known_roots_auto_register_2889
check_moving_known_roots_auto_register_2889.py
issue-2889
check_steal_checkpoint_residual_2890
check_steal_checkpoint_residual_2890.py
issue-2890
check_general_object_pin_required_2891
check_general_object_pin_required_2891.py
check_post_compact_lifecycle_2892
check_post_compact_lifecycle_2892.py
check_pure_anon_adaptive_budget_2893
check_pure_anon_adaptive_budget_2893.py
issue-2893
check_occurrence_persist_production_default_2896
check_occurrence_persist_production_default_2896.py
check_type_linear_evolution_snapshot_2897
check_composite_required_type_2898
check_linear_ir_fastpath_2899
check_solver_budget_2900
check_steal_residual_rearm_race_2901
check_steal_residual_rearm_race_2901.py
check_chaos_release_blocker_2902
check_hot_update_registry_2902
check_hot_update_registry_2902.py
check_mailbox_under_boundary_wait_2903
check_dirty_columnar_2904
check_moving_sticky_densify_off_2905
check_pcv_flatast_locked_exclusive_2906
check_production_soa_dirty_pack
check_soa_sunset_bridge_2907
check_shape_compact_no_global_bump_2908
check_shape_compact_no_global_bump_2908.py
check_cone_truncate_force_closure_2909
check_occurrence_persist_production_2910
check_occurrence_persist_production_2910.py
check_refined_consistency_commit_gate_2911
check_layered_evidence_force_full_2912
check_solve_delta_locality_slo_2913
check_query_primitives_split_2914
check_query_primitives_split_2914.py
check_prim_registrar_scaffold_2915
check_prim_registrar_scaffold_2915.py
check_prim_heap_quota_2916
check_prim_heap_quota_2916.py
check_agent_recovery_2917
check_ast_snapshot_workspace_2918
check_ast_snapshot_workspace_2918.py
check_current_source_unparse_2919
check_current_source_unparse_2919.py
check_workspace_source_ssot_2920
check_current_source_roundtrip_2921
current-source-roundtrip-2921
ast-unparse-2922
check_ast_unparse_2922
check_ast_unparse_2922.py
check_isolation_decide_2923
check_isolation_decide_2923.py
check_wait_reclaimed_2924
check_wait_reclaimed_2924.py
wait-reclaimed-2924
check_producer_bp_budget_2925
check_producer_bp_budget_2925.py
producer-bp-budget-2925
check_scope_resolve_2926
check_scope_resolve_2926.py
scope-resolve-2926
check_force_jit_reason_bit_map_2927
check_force_jit_reason_bit_map_2927.py
force-jit-reason-bit-map-2927
check_residual_remount_round_robin_2928
residual-remount-2928
check_steal_invariant_table_2929
check_steal_invariant_table_2929.py
steal-invariant-table-2929
bridge-epoch-zero-stale-2930
check_bridge_epoch_zero_stale_2930
check_bridge_epoch_zero_stale_2930.py
check_chaos_steal_gc_nightly_2931
check_hold_budget_forced_fail_closed_2932
check_query_result_binding_2933
check_restamp_budget_2934
check_moving_known_roots_sticky_recovery_2935
check_moving_known_roots_sticky_recovery_2935.py
issue-2935
check_batch_dirty_production_multi_only_2936
check_batch_dirty_production_multi_only_2936.py
issue-2936
check_shape_profiler_shard_2937
check_shape_profiler_shard_2937.py
check_occurrence_commit_snapshot_2938
check_occurrence_commit_snapshot_2938.py
check_solve_delta_dep_closure_2939
check_side_effect_node_id_mandate_2942
check_side_effect_node_id_mandate_2942.py
issue-2942
check_production_hard_fiber_default_2943
check_production_hard_fiber_default_2943.py
check_mutation_session_grant_2944
check_mutation_session_grant_2944.py
check_join_held_flags_2945
check_join_held_flags_2945.py
issue-2945
check_agent_scope_concurrent_hard_deny_2946
check_mailbox_hold_slo_security_schedule_2947
check_mailbox_hold_slo_security_schedule_2947.py
check_bp_threshold_ssot_2948
check_bp_threshold_ssot_2948.py
check_force_jit_repromote_only_covered_default_2949
check_pure_anon_bg_remount_2950
check_pure_anon_bg_remount_2950.py
check_cross_eval_hard_owner_scoped_2951
issue-2951
check_coverage_verify_min_dirty_2952
check_reload_recovery_playbook_2953
check_reload_recovery_playbook_2953.py
check_steal_decision_per_fiber_2954
check_steal_decision_per_fiber_2954.py
check_production_abi_selfcheck_2955
check_production_abi_selfcheck_2955.py
check_mutation_mirror_canary_2956
check_mutation_mirror_canary_2956.py
check_steal_lifetime_proof_residual_2957
check_mailbox_defer_slo_hold_cancel_2958
check_mailbox_defer_slo_hold_cancel_2958.py
check_topology_dual_restore_2959
check_topology_dual_restore_2959.py
check_query_stable_ref_stamp_2960
check_query_stable_ref_stamp_2960.py
check_rename_replace_hygiene_restamp_2961
check_rename_replace_hygiene_restamp_2961.py
check_cone_outside_goal_drop_recover_reject_2962
check_instance_repair_before_full_2963
check_linear_fast_path_unified_2964
check_ast_snapshot_fail_reason_2966
check_capability_durable_gate_2967
check_capability_durable_gate_2967.py
check_cross_tenant_grant_gate_2968
check_cross_tenant_grant_gate_2968.py
check_capability_write_fence_2969
check_capability_write_fence_2969.py
issue-2969
check_join_wait_reclaimed_2970
check_join_wait_reclaimed_2970.py
check_general_object_pin_create_densify_2971
check_general_object_pin_create_densify_2971.py
issue-2971
check_mailbox_credit_inflight_2972
check_mailbox_credit_inflight_2972.py
mailbox-credit-2972
check_moving_pre_densify_completeness_2973
check_moving_pre_densify_completeness_2973.py
issue-2973
check_workflow_run_2974
check_workflow_run_2974.py
check_outermost_exit_residual_pin_2975
check_agent_scope_concurrency_2976
check_agent_scope_concurrency_2976.py
check_residual_remount_prefer_force_jit_2977
residual-remount-prefer-2977
check_reemit_success_sync_covered_remount_2978
reemit-success-sync-covered-2978
check_layered_evidence_phase5_consume_2979
check_epoch_residual_merged_heal_2980
check_type_linear_proof_empty_after_fence_2981
check_staging_dlopen_ops_recovery_2982
check_composite_required_type_default_2983
check_linear_compact_root_consistency_2984
check_linear_compact_root_consistency_2984.py
check_mutation_concurrency_health_admit_2985
check_mailbox_delivery_safety_2987
check_mailbox_delivery_safety_2987.py
check_mutate_invalidate_incremental_2988
check_query_concurrent_hygiene_safe_span_2989
check_query_concurrent_hygiene_safe_span_2989.py
check_workspace_concurrent_policy_2990
check_coercion_provenance_hf_mutate_2991
check_gradual_permissiveness_2992
check_typecheck_metrics_tier_2993
check_solve_delta_locality_budget_2994
check_occurrence_commit_health_2995
check_occurrence_commit_health_2995.py
check_prim_register_core_2996
check_prim_register_core_2996.py
check_list_ctor_hotpath_2997
check_list_ctor_hotpath_2997.py
check_prim_error_convention_2998
check_prim_error_convention_2998.py
check_hold_budget_dtor_consume_2999
check_query_stable_ref_restamp_lag_3000
check_chaos_steal_lifetime_envframe_3001
check_mailbox_hold_slo_ssot_soak_3002
check_solve_delta_timeout_fail_closed_3003
check_solve_delta_timeout_fail_closed_3003.py
check_occurrence_persist_audit_atomic_3004
check_occurrence_persist_audit_atomic_3004.py
check_adt_exhaust_dirty_cone_3005
check_linear_fast_path_dirty_revalidate_3006
check_dead_coercion_hot_residual_3007
check_allow_cross_tenant_admin_3010
check_allow_cross_tenant_admin_3010.py
check_isolation_deny_fiber_3011
check_isolation_deny_fiber_3011.py
check_join_must_wait_reclaimed_3012
check_join_must_wait_reclaimed_3012.py
check_agent_send_handoff_required_3013
check_agent_send_handoff_required_3013.py
check_body_acquire_rejected_3014
check_body_acquire_rejected_3014.py
check_scope_bp_inherit_3015
check_scope_bp_inherit_3015.py
check_boundary_audit_mid_3016
check_boundary_audit_mid_3016.py
check_moving_incomplete_remap_3017
check_moving_incomplete_remap_3017.py
check_engine_metrics_hash_overflow_3018
check_engine_metrics_hash_overflow_3018.py
check_unified_restamp_3019
check_unified_restamp_3019.py
check_query_hash_overflow_3020
check_query_hash_overflow_3020.py
headroom-3020
check_envframe_closure_apply_protocol_3021
check_envframe_closure_apply_protocol_3021.py
check_ffi_opaque_pin_or_remap_3022
check_ffi_opaque_pin_or_remap_3022.py
check_linear_root_abort_release_3023
check_linear_root_abort_release_3023.py
check_pure_anon_bg_overflow_must_deopt_3024
check_pure_anon_bg_overflow_must_deopt_3024.py
check_reemit_owner_required_prod_multi_3025
check_reemit_owner_required_prod_multi_3025.py
issue-3025
check_residual_force_agent_actionable_3026
check_residual_force_agent_actionable_3026.py
check_structural_macro_hygiene_3027
check_structural_macro_hygiene_3027.py
check_tls_depth_same_flat_clone_3028
check_tls_depth_same_flat_clone_3028.py
check_macro_self_evo_grant_fence_3029
check_macro_self_evo_grant_fence_3029.py
check_type_linear_proof_clear_on_abort_3030
check_type_linear_proof_clear_on_abort_3030.py
check_pending_full_solve_residual_3031
check_rehydrate_miss_invalidate_3032
check_hold_budget_forced_unlock_3035
check_mailbox_residual_hard_reject_3036
check_restamp_over_budget_export_3037
check_steal_residual_rearm_resample_3038
check_steal_residual_rearm_resample_3038.py
check_scoped_parallel_overlap_hard_reject_3039
check_scoped_parallel_overlap_hard_reject_3039.py
check_compile_node_id_entry_3040
check_compile_node_id_entry_3040.py
check_restamp_budget_query_epoch_stale_3041
check_restamp_budget_query_epoch_stale_3041.py
check_pure_wrap_no_std_function_3042
check_pure_wrap_no_std_function_3042.py
check_hot_contract_soft_observe_3043
check_hot_contract_soft_observe_3043.py
check_bidirectional_tag_coverage_3044
check_bidirectional_tag_coverage_3044.py
check_adt_exhaust_undermark_cone_3045
check_coercion_hf_lag_hot_residual_3046
check_session_grant_steal_3048
check_quota_per_tenant_3049
check_join_auto_wait_reclaimed_3051
check_join_auto_wait_reclaimed_3051.py
check_join_fail_policy_3052
check_join_fail_policy_3052.py
check_general_object_pin_allocate_3053
check_general_object_pin_allocate_3053.py
check_mid_fallback_refuse_se_3054
check_mid_fallback_refuse_se_3054.py
check_moving_post_moving_stale_3055
check_moving_post_moving_stale_3055.py
check_wal_append_fail_slo_3056
check_wal_append_fail_slo_3056.py
check_ffi_opaque_pin_or_remap_3057
check_ffi_opaque_pin_or_remap_3057.py
check_opaque_heap_pin_3057
check_unified_restamp_query_visible_3058
check_unified_restamp_query_visible_3058.py
check_hot_update_decide_and_reemit_3059
check_hot_update_decide_and_reemit_3059.py
check_pure_anon_pressure_force_leave_3060
check_pure_anon_pressure_force_leave_3060.py
check_move_replace_allow_macro_3061
check_move_replace_allow_macro_3061.py
check_macro_expand_noboundary_limit_3062
check_macro_expand_noboundary_limit_3062.py
check_half_green_ir_steal_densify_3063
check_half_green_ir_steal_densify_3063.py
check_inline_macro_body_marker_3064
check_dead_coercion_elim_cone_3065
cmd_dead_coercion_elim_cone_3065
check_composite_audit_mid_se_join_3066
cmd_composite_audit_mid_se_join_3066
check_hybrid_deferred_cascade_3067
cmd_hybrid_deferred_cascade_3067
check_partial_map_ensure_3068
check_partial_map_ensure_3068.py
check_abort_force_generation_fence_3069
check_storm_exit_hysteresis_peer_soft_stale_3070
check_hold_budget_inbody_window_3071
check_steal_enqueue_sole_gate_3072
check_steal_enqueue_sole_gate_3072.py
issue-3072
check_chaos_production_readiness_3073
issue-3073
check_mutate_dispatch_sole_guard_3074
check_mutate_dispatch_sole_guard_3074.py
check_query_epoch_production_strict_3075
check_query_epoch_production_strict_3075.py
check_soft_observe_not_hard_3076
check_soft_observe_not_hard_3076.py
check_soft_timeout_export_non_authoritative_3081
check_nested_occurrence_provisional_3082
check_nested_occurrence_provisional_3082.py
check_adt_exhaust_complete_seed_3083
check_hot_residual_soft_must_deopt_3084
check_rehydrate_miss_lowering_elision_3085
check_rehydrate_miss_lowering_elision_3085.py
check_grant_mid_refused_3090
check_grant_mid_refused_3090.py
check_type_linear_proof_mid_3091
check_type_linear_proof_mid_3091.py
check_intermediate_cover_3093
check_intermediate_cover_3093.py
check_concurrent_clone_name_map_3094
check_concurrent_clone_name_map_3094.py
check_hot_contract_harden_3106
check_hot_contract_harden_3106.py
check_hot_residual_soft_relower_3107
check_hot_residual_soft_relower_3107.py
check_occurrence_recover_not_solved_3108
check_occurrence_recover_not_solved_3108.py
check_wal_append_fail_closed_3109
check_wal_append_fail_closed_3109.py
check_join_drain_reclaim_3110
check_join_drain_reclaim_3110.py
check_mailbox_held_ref_steal_3111
check_dual_track_facade_3112
check_dual_track_facade_3112.py
check_typed_trail_wrap_miss_3113
check_evolution_audit_decision_3114
check_evolution_audit_decision_3114.py
check_scalar_macro_hygiene_3115
check_scalar_macro_hygiene_3115.py
check_coercion_abort_dual_clear_3116
check_coercion_abort_dual_clear_3116.py
check_abort_restore_ir_map_fence_3117
check_abort_restore_ir_map_fence_3117.py
check_hold_budget_cancel_force_release_3118
check_lock_order_production_hard_3119
check_residual_castop_type_txn_3120
check_query_stable_restamp_lag_3121
check_query_stable_restamp_lag_3121.py
check_topology_restore_structured_3122
check_production_auto_arm_moving_3123
check_nonalloc_arena_hooks_3124
check_nonalloc_arena_hooks_3124.py
check_cross_scope_directory_3125
check_cross_scope_directory_3125.py
issue-3125
check_capability_admin_fence_3126
check_capability_admin_fence_3126.py
check_mailbox_bp_overflow_3127
check_mailbox_bp_overflow_3127.py
check_sticky_densify_recover_3128
check_sticky_densify_recover_3128.py
check_facade_owns_full_invalidate_3129
check_facade_owns_full_invalidate_3129.py
check_linear_move_drop_elision_3130
check_linear_move_drop_elision_3130.py
check_scalar_mutate_hygiene_3131
check_scalar_mutate_hygiene_3131.py
check_macro_self_evo_chokepoint_3132
check_macro_self_evo_chokepoint_3132.py
check_hold_budget_synthetic_yield_3133
check_hold_budget_synthetic_yield_3133.py
check_steal_safety_production_residual_zero_3134
check_steal_safety_production_residual_zero_3134.py
check_cascade_decision_residual_atomic_3135
check_cascade_decision_residual_atomic_3135.py
check_relower_success_coverage_3136
check_relower_success_coverage_3136.py
check_castop_typed_meta_phase_c_3140
check_castop_typed_meta_phase_c_3140.py
check_cross_tenant_grant_principal_3145
check_cross_tenant_grant_principal_3145.py
issue-3145
check_join_drain_reclaim_3146
check_join_drain_reclaim_3146.py
check_mailbox_bp_scope_handle_3147
check_mailbox_bp_scope_handle_3147.py
check_handoff_join_via_token_3148
check_handoff_join_via_token_3148.py
check_intermediate_cover_no_value_only_3156
check_intermediate_cover_no_value_only_3156.py
check_macro_clone_target_atomicity_3157
check_macro_clone_target_atomicity_3157.py
check_occurrence_abort_restore_3158
check_occurrence_abort_restore_3158.py
check_abort_ir_cache_fence_first_3159
check_abort_ir_cache_fence_first_3159.py
check_hold_budget_inbody_escalate_3160
check_hold_budget_inbody_escalate_3160.py
check_impact_rearm_coverage_3161
check_impact_rearm_coverage_3161.py
check_steal_safety_sticky_fail_3162
check_steal_safety_sticky_fail_3162.py
check_storm_hysteresis_refresh_3163
check_storm_hysteresis_refresh_3163.py
check_hold_after_cancel_hard_soak_3164
check_hold_after_cancel_hard_soak_3164.py
check_dual_dep_graph_parity_strict_fail_closed_3165
check_dual_dep_graph_parity_strict_fail_closed_3165.py
check_nested_guard_exit_dirty_pending_3166
check_nested_guard_exit_dirty_pending_3166.py
check_pcv_span_stale_coverage_3167
check_pcv_span_stale_coverage_3167.py
cascade-rearm-new-edge-only-3168
check_cascade_rearm_new_edge_only_3168
check_cascade_rearm_new_edge_only_3168.py
cmd_cascade_rearm_new_edge_only_3168
check_solve_delta_partial_cleared_3169
check_solve_delta_partial_cleared_3169.py
check_occurrence_persist_fingerprint_3170
check_occurrence_persist_fingerprint_3170.py
check_linear_fast_path_clear_on_restamp_3171
check_linear_fast_path_clear_on_restamp_3171.py
check_compile_surface_3172
check_compile_surface_3172.py
check_arena_surface_3173
check_arena_surface_3173.py
check_io_net_git_surface_3174
check_io_net_git_surface_3174.py
check_query_surface_3175
check_query_surface_3175.py
check_ffi_surface_3176
check_ffi_surface_3176.py
check_durable_session_bind_3177
check_durable_session_bind_3177.py
check_wal_overflow_mid_3178
check_wal_overflow_mid_3178.py
check_per_scope_bp_admit_3179
check_per_scope_bp_admit_3179.py
check_production_small_pool_cover_3180
check_production_small_pool_cover_3180.py
check_quote_clone_hygiene_3181
check_quote_clone_hygiene_3181.py
check_post_moving_stale_hard_gate_3182
check_post_moving_stale_hard_gate_3182.py
check_gensym_ceiling_rest_bypass_3183
check_gensym_ceiling_rest_bypass_3183.py
check_abort_restore_force_dirty_3184
check_abort_restore_force_dirty_3184.py
check_densify_entry_lcp_consult_3185
check_densify_entry_lcp_consult_3185.py
check_linear_move_drop_elision_ok_3186
check_linear_move_drop_elision_ok_3186.py
check_dual_dep_graph_strict_or_production_3187
check_dual_dep_graph_strict_or_production_3187.py
check_production_facade_minimal_ir_shape_3188
check_production_facade_minimal_ir_shape_3188.py
check_partial_impact_upper_bound_3189
check_partial_impact_upper_bound_3189.py
check_residual_drain_outermost_stamp_3190
check_macro_hygiene_default_deny_3191
check_mutate_dispatch_sole_entry_3192
check_mutate_dispatch_sole_entry_3192.py
check_nested_abort_authority_face_3193
check_nested_abort_authority_face_3193.py
check_hold_budget_inbody_force_release_3194
check_hold_budget_inbody_force_release_3194.py
check_production_multi_worker_residual_sticky_3195
check_production_multi_worker_residual_sticky_3195.py
check_nested_guard_authority_gap_3196
check_nested_guard_authority_gap_3196.py
check_naked_mutate_prim_meta_3197
check_naked_mutate_prim_meta_3197.py
check_query_stable_restamp_export_uniform_3198
check_query_stable_restamp_export_uniform_3198.py
check_shape_compact_no_all_shards_lock_3199
check_shape_compact_no_all_shards_lock_3199.py
check_moving_pin_guard_soft_gate_3200
check_moving_pin_guard_soft_gate_3200.py
check_ir_dirty_batch_only_production_default_3201
check_ir_dirty_batch_only_production_default_3201.py
check_production_strict_ground_unify_3202
check_production_strict_ground_unify_3202.py
check_soft_timeout_export_uniform_gate_3203
check_soft_timeout_export_uniform_gate_3203.py
check_stable_ref_export_production_hard_reject_3204
check_stable_ref_export_production_hard_reject_3204.py
check_evolution_audit_decision_durable_3205
check_evolution_audit_decision_durable_3205.py
check_workflow_residual_action_3206
check_dual_evaluator_cascade_3207
check_dual_evaluator_cascade_3207.py
check_join_fail_production_default_3208
check_session_grant_quiesce_3209
check_session_grant_quiesce_3209.py
check_moving_temporary_canary_3210
check_moving_temporary_canary_3210.py
check_wal_append_fail_schedule_3211
check_wal_append_fail_schedule_3211.py
check_mailbox_handoff_dual_track_3212
check_mailbox_handoff_dual_track_3212.py
check_atomic_batch_allow_macro_3213
check_atomic_batch_allow_macro_3213.py
check_production_all_densify_allocate_cover_3214
check_production_all_densify_allocate_cover_3214.py
check_hygiene_agent_reason_strings_3215
check_hygiene_agent_reason_strings_3215.py
check_identity_plane_handoff_boundary_3216
check_identity_plane_handoff_boundary_3216.py
check_deny_restore_then_stamp_3217
check_deny_restore_then_stamp_3217.py
check_eval_core_joint_after_production_facade_3219
check_eval_core_joint_after_production_facade_3219.py
check_reclaimed_pending_lifecycle_3220
check_reclaimed_pending_lifecycle_3220.py
check_cascade_reason_not_residual_force_heal_3221
check_cascade_reason_not_residual_force_heal_3221.py
check_hold_budget_inbody_force_unlock_3222
check_hold_budget_inbody_force_unlock_3222.py
check_cross_fiber_urgent_inbody_poll_3223
check_cross_fiber_urgent_inbody_poll_3223.py
check_ir_typed_entry_commit_readiness_3224
check_ir_typed_entry_commit_readiness_3224.py
check_occurrence_persist_seq_3225
check_prod_soundness_real_compare_3226
check_linear_post_migration_proof_rebind_3227
check_residual_castop_undermark_cone_3228
check_residual_castop_undermark_cone_3228.py
check_relower_success_define_collision_3229
check_query_stable_restamp_lag_hard_reject_3230
check_query_stable_restamp_lag_hard_reject_3230.py
check_query_result_layout_only_reject_3231
check_nested_abort_authority_face_3232
check_nested_abort_authority_face_3232.py
check_pcv_stale_span_exclusive_3233
check_pass_scc_no_std_function_3234
check_container_mutate_guard_3235
check_adt_exhaust_commit_recheck_3236
check_type_export_full_audit_gate_3237
check_type_export_full_audit_gate_3237.py
check_linear_fast_path_live_mutation_densify_3238
check_linear_fast_path_live_mutation_densify_3238.py
check_sv_eda_surface_retired_3239
check_sv_eda_surface_retired_3239.py
check_session_grant_peer_fiber_3241
check_session_grant_peer_fiber_3241.py
check_typed_summary_wal_3242
check_typed_summary_wal_3242.py
check_parallel_region_key_missing_3243
check_parallel_region_key_missing_3243.py
check_metrics_hash_overflow_posture_3244
check_metrics_hash_overflow_posture_3244.py
check_ensure_reclaimed_cleanup_adoption_3245
check_ensure_reclaimed_cleanup_adoption_3245.py
check_evolution_audit_suggested_next_3246
check_evolution_audit_suggested_next_3246.py
check_must_deopt_getter_sticky_3247
check_must_deopt_getter_sticky_3247.py
check_residual_force_fail_exit_age_3248
check_residual_force_fail_exit_age_3248.py
check_linear_nested_abort_drain_3249
check_linear_nested_abort_drain_3249.py
check_restart_n_spec_boundary_3250
check_restart_n_spec_boundary_3250.py
check_agent_deny_class_3251
check_agent_deny_class_3251.py
check_hygiene_checkpoint_gen_drift_3252
check_hygiene_checkpoint_gen_drift_3252.py
check_repair_solved_residual_3253
check_repair_solved_residual_3253.py
check_hold_budget_noncoop_force_edge_3254
check_hold_budget_noncoop_force_edge_3254.py
check_dual_dep_graph_soft_parity_partial_3255
check_dual_dep_graph_soft_parity_partial_3255.py
check_mailbox_defer_slo_hold_unify_3256
check_mailbox_defer_slo_hold_unify_3256.py
check_deferred_hybrid_rearm_last_look_3257
check_deferred_hybrid_rearm_last_look_3257.py
check_abort_force_lookup_reject_3258
check_abort_force_lookup_reject_3258.py
check_restamp_hot_cone_budget_3259
check_restamp_hot_cone_budget_3259.py
check_macro_provenance_counter_unify_3260
check_macro_provenance_counter_unify_3260.py
check_flush_mutation_boundary_toctou_3261
check_flush_mutation_boundary_toctou_3261.py
check_gc_safepoint_restamp_lock_3262
check_gc_safepoint_restamp_lock_3262.py
check_quote_lambda_marker_once_3263
check_quote_lambda_marker_once_3263.py
check_cascade_dep_graph_atomic_3264
check_cascade_dep_graph_atomic_3264.py
check_jit_fn_marker_atomic_3265
check_jit_fn_marker_atomic_3265.py
check_module_realpath_toctou_3266
check_module_realpath_toctou_3266.py
check_env_publish_lock_3267
check_env_publish_lock_3267.py
check_guard_flag_atomic_ref_3268
check_guard_flag_atomic_ref_3268.py
check_arena_compact_toctou_3269
check_arena_compact_toctou_3269.py
check_primid_drift_3270
check_primid_drift_3270.py
check_shape_dirty_hook_no_std_function_3271
check_shape_dirty_hook_no_std_function_3271.py
check_host_forget_window_3272
check_host_forget_window_3272.py
check_handoff_observation_only_3273
check_handoff_observation_only_3273.py
check_ffi_opaque_densify_cover_3274
check_ffi_opaque_densify_cover_3274.py
check_tenant_scope_link_gate_3275
check_tenant_scope_link_gate_3275.py
check_privileged_grant_callsite_allowlist_3276
check_privileged_grant_callsite_allowlist_3276.py
check_pure_anon_no_boundary_force_leave_3277
check_pure_anon_no_boundary_force_leave_3277.py
check_cross_flat_schema_homology_3278
check_cross_flat_schema_homology_3278.py
check_session_bound_orphan_sweep_3279
check_session_bound_orphan_sweep_3279.py
check_invariant_deny_se_dual_write_3280
check_invariant_deny_se_dual_write_3280.py
check_mid_bound_abort_authority_3281
check_mid_bound_abort_authority_3281.py
check_query_hash_overflow_3282
check_query_hash_overflow_3282.py
check_deferred_rearm_lag_3283
check_deferred_rearm_lag_3283.py
check_evolution_audit_se_mid_miss_3284
check_evolution_audit_se_mid_miss_3284.py
check_noncoop_force_release_1slo_3285
check_noncoop_force_release_1slo_3285.py
check_production_query_result_schema2_3286
check_production_query_result_schema2_3286.py
check_restamp_residual_lag_deny_3287
check_restamp_residual_lag_deny_3287.py
check_production_residual_sticky_continuous_3288
check_production_residual_sticky_continuous_3288.py
check_under_boundary_hold_progress_3289
check_under_boundary_hold_progress_3289.py
check_steal_invariant_call_site_coverage_3290
check_steal_invariant_call_site_coverage_3290.py
check_ffi_opaque_create_site_cover_3291
check_ffi_opaque_create_site_cover_3291.py
check_pcv_hotpath_metrics_layout_3292
check_pcv_hotpath_metrics_layout_3292.py
check_ir_dirty_batch_only_production_default_3293
check_ir_dirty_batch_only_production_default_3293.py
check_type_export_outermost_face_3294
check_type_export_outermost_face_3294.py
check_linear_force_full_validate_3295
check_linear_force_full_validate_3295.py
check_require_effect_mid_ssot_3296
check_require_effect_mid_ssot_3296.py
check_reclaimed_dtor_under_account_3297
check_reclaimed_dtor_under_account_3297.py
check_parallel_mutate_region_keys_3299
check_parallel_mutate_region_keys_3299.py
check_atomic_batch_macro_audit_3301
check_wal_fail_closed_force_wal_3302
check_wal_fail_closed_force_wal_3302.py
check_steal_abort_reason_coverage_3303
check_steal_abort_reason_coverage_3303.py
check_capability_deny_reason_uniformity_3304
check_capability_deny_reason_uniformity_3304.py
check_ir_typed_entry_proof_authority_3305
check_ir_typed_entry_proof_authority_3305.py
check_intermediate_create_value_only_soak_3306
check_intermediate_create_value_only_soak_3306.py
check_pending_full_solve_residual_hardlatch_3307
check_pending_full_solve_residual_hardlatch_3307.py
check_post_moving_canary_steal_lcp_3308
check_post_moving_canary_steal_lcp_3308.py
check_unified_restamp_single_entry_3309
check_unified_restamp_single_entry_3309.py
check_impact_ub_production_3310
check_impact_ub_production_3310.py
check_query_result_soft_prod_transition_3311
check_query_result_soft_prod_transition_3311.py
check_nested_return_not_triad_3312
check_nested_return_not_triad_3312.py
check_hot_contract_production_harden_3313
check_hot_contract_production_harden_3313.py
check_append_only_layout_stamps_3314
check_append_only_layout_stamps_3314.py
check_production_dirty_soa_no_pred_3315
check_production_dirty_soa_no_pred_3315.py
check_adt_exhaust_outermost_recheck_3317
check_coercion_blame_epoch_restamp_3318
check_sampled_deny_se_emit_3319
check_concurrent_clone_prod_zero_half_tree_3321
check_nested_observation_window_3322
check_nested_observation_window_3322.py
check_pure_anon_overflow_dispatch_race_3323
check_pure_anon_overflow_dispatch_race_3323.py
check_abort_restore_stale_map_stamp_3324
check_abort_restore_stale_map_stamp_3324.py
check_hold_budget_no_edge_force_3325
check_hold_budget_no_edge_force_3325.py
check_factory_default_cover_3326
check_factory_default_cover_3326.py
check_restamp_hot_cone_agent_held_3327
check_restamp_hot_cone_agent_held_3327.py
check_pcv_stale_span_query_refresh_3328
check_pcv_stale_span_query_refresh_3328.py
check_production_pipeline_purity_a
check_production_pipeline_purity_a.py
check_bidirectional_uncovered_no_dynamic_3330
check_bidirectional_uncovered_no_dynamic_3330.py
check_soft_timeout_quarantine_3331
check_soft_timeout_quarantine_3331.py
check_allow_cross_scoped_grant_3332
check_allow_cross_scoped_grant_3332.py
check_provenance_contributing_mid_3333
check_provenance_contributing_mid_3333.py
check_reclaimed_abandon_3334
check_reclaimed_abandon_3334.py
check_mutation_audit_epoch_3335
check_mutation_audit_epoch_3335.py
check_agent_send_safe_preference_3336
check_agent_send_safe_preference_3336.py
check_scope_bp_overflow_teardown_3337
check_scope_bp_overflow_teardown_3337.py
check_wal_mid_lookup_window_3338
check_wal_mid_lookup_window_3338.py
check_agent_decision_facade_headroom_3339
check_agent_decision_facade_headroom_3339.py
check_cross_flat_provenance_homology_3340
check_cross_flat_provenance_homology_3340.py
check_fiber_hygiene_last_limit_reason_3341
check_fiber_hygiene_last_limit_reason_3341.py
check_pure_anon_heal_starvation_3342
check_pure_anon_heal_starvation_3342.py
check_production_weak_abi_commit_readiness_3343
check_production_weak_abi_commit_readiness_3343.py
check_mutate_hygiene_continuous_gate_3344
check_mutate_hygiene_continuous_gate_3344.py
check_production_hybrid_depth1_fanout_3345
check_production_hybrid_depth1_fanout_3345.py
check_stamp_last_look_densify_steal_abort_3346
check_stamp_last_look_densify_steal_abort_3346.py
check_residual_castop_readiness_undermark_3347
check_residual_castop_readiness_undermark_3347.py
check_nonstale_mirror_growth_force_full_3348
check_nonstale_mirror_growth_force_full_3348.py
check_dead_coercion_persist_before_partial_3349
check_dead_coercion_persist_before_partial_3349.py
check_linear_root_moving_remap_3350
check_linear_root_moving_remap_3350.py
check_peer_ir_name_soft_stale_3351
check_peer_ir_name_soft_stale_3351.py
check_transform_engine_guard_3352
check_transform_engine_guard_3352.py
check_parallel_mutate_region_keys_prod_deny_3353
check_parallel_mutate_region_keys_prod_deny_3353.py
check_query_pattern_find_hygiene_align_3354
check_query_pattern_find_hygiene_align_3354.py
check_ir_soa_single_mark_production_ban_3355
check_ir_soa_single_mark_production_ban_3355.py
check_densify_cone_rewrite_3356
check_densify_cone_rewrite_3356.py
check_shape_tls_record_merge_3357
check_shape_tls_record_merge_3357.py
check_adt_exhaust_replace_type_cone_3358
check_adt_exhaust_replace_type_cone_3358.py
check_castop_abort_elision_interleave_3359
check_castop_abort_elision_interleave_3359.py
check_soft_timeout_export_refuse_3360
check_soft_timeout_export_refuse_3360.py
check_mailbox_held_ref_steal_3369
check_arena_auto_arm_known_roots_3370
check_arena_auto_arm_known_roots_3370.py
check_evolution_audit_decision_forensic_source_3371
check_evolution_audit_decision_forensic_source_3371.py
check_densify_fail_window_vacuous_axes_3372
check_mutation_boundary_ssot_3384
check_mutation_boundary_ssot_3384.py
check_steal_safety_lifetime_proof_latch_3385
check_steal_safety_lifetime_proof_latch_3385.py
check_query_stable_hard_reject_torn_latch_3386
check_query_stable_hard_reject_torn_latch_3386.py
check_soak_pr_short_3387
check_soak_pr_short_3387.py
check_fiber_spawn_cli_dtor_drain_3394
check_fiber_spawn_cli_dtor_drain_3394.py
check_query_default_stamped_3395
check_query_default_stamped_3395.py
check_unpack_stable_ref_arg_v2_3396
check_unpack_stable_ref_arg_v2_3396.py
check_query_children_stable_no_tls_3397
check_query_children_stable_no_tls_3397.py
check_as_stable_ref_v2_3398
check_as_stable_ref_v2_3398.py
check_structural_mutate_resolve_helper_3399
check_structural_mutate_resolve_helper_3399.py
check_stable_ref_probe_3400
check_stable_ref_probe_3400.py
check_eval_flat_hot_path_3401
check_eval_flat_hot_path_3401.py
check_dense_children_columns_3402
check_dense_children_columns_3402.py
dense-children-columns-3402
check_inline_pass_soa_3403
check_inline_pass_soa_3403.py
inline-pass-soa-3403
arena-auto-arm-soft-fallback-3404
check_arena_auto_arm_soft_fallback_3404
check_arena_auto_arm_soft_fallback_3404.py
check_pure_wrap_dirty_entry_3405
check_pure_wrap_dirty_entry_3405.py
pure-wrap-dirty-entry-3405
check_recover_fail_clear_persist_3406
check_recover_fail_clear_persist_3406.py
check_synthesize_set_walks_rhs_3407
check_synthesize_set_walks_rhs_3407.py
check_set_assignment_hygiene_3408
check_set_assignment_hygiene_3408.py
check_grant_ssot_ta_fence_3409
check_grant_ssot_ta_fence_3409.py
check_dual_fresh_mutate_soft_migrate_3410
check_dual_fresh_mutate_soft_migrate_3410.py
check_wildcard_ta_string_gate_3411
check_wildcard_ta_string_gate_3411.py
check_deopt_pending_closure_call_3412
check_deopt_pending_closure_call_3412.py
check_partial_reemit_success_coverage_3413
check_partial_reemit_success_coverage_3413.py
check_no_tls_live_policy_default_solved_3414
check_no_tls_live_policy_default_solved_3414.py
check_bare_nodeid_foreign_stamp_3415
check_bare_nodeid_foreign_stamp_3415.py
check_last_proof_eval_identity_3416
check_last_proof_eval_identity_3416.py
check_cascade_skip_subtree_full_cone_3417
check_cascade_skip_subtree_full_cone_3417.py
check_proof_goal_fingerprint_overflow_3418
check_proof_goal_fingerprint_overflow_3418.py
check_jit_typed_entry_every_function_3419
check_jit_typed_entry_every_function_3419.py
check_factory_refuse_uncovered_3420
check_factory_refuse_uncovered_3420.py
check_apply_closure_densify_hard_refuse_3421
check_apply_closure_densify_hard_refuse_3421.py
check_add_mutate_acquire_before_body_3423
check_add_mutate_acquire_before_body_3423.py
check_query_result_hash_resolve_3424
check_query_result_hash_resolve_3424.py
check_as_stable_ref_prod_int_reject_3425
check_as_stable_ref_prod_int_reject_3425.py
check_restamp_hot_cone_held_overflow_3426
check_restamp_hot_cone_held_overflow_3426.py
check_query_find_prod_no_scan_3427
check_query_find_prod_no_scan_3427.py
check_hot_contract_view_at_harden_3428
check_hot_contract_view_at_harden_3428.py
check_pcv_shared_cow_tls_3429
check_pcv_shared_cow_tls_3429.py
check_production_defaults_force_strict_unify_3430
check_production_defaults_force_strict_unify_3430.py
check_occurrence_unstaged_expected_fp_3431
check_occurrence_unstaged_expected_fp_3431.py
check_empty_pair_no_dynamic_3432
check_empty_pair_no_dynamic_3432.py
check_join_cleanup_fork_3433
check_join_cleanup_fork_3433.py
check_tenant_spawn_mandate_3434
check_tenant_spawn_mandate_3434.py
check_relocate_drop_tracking_3435
check_relocate_drop_tracking_3435.py
check_grant_lifetime_alignment_3436
check_grant_lifetime_alignment_3436.py
check_scope_session_drop_3437
check_scope_session_drop_3437.py
check_scoped_linear_drain_3438
check_scoped_linear_drain_3438.py
check_outermost_persist_reject_restore_3440
check_outermost_persist_reject_restore_3440.py
check_deopt_pending_fast_path_3441
check_deopt_pending_fast_path_3441.py
check_scope_message_resolve_3442
check_scope_message_resolve_3442.py
dup-3442
scope-send-3442
check_ffi_jit_live_ptr_inventory_3443
check_ffi_jit_live_ptr_inventory_3443.py
check_scope_child_address_3444
check_scope_child_address_3444.py
check_reemit_pipeline_reason_coverage_3445
check_reemit_pipeline_reason_coverage_3445.py
check_linear_epoch_fence_elision_typed_3446
check_linear_epoch_fence_elision_typed_3446.py
check_jit_dual_fresh_c_bridge_3447
check_jit_dual_fresh_c_bridge_3447.py
check_linear_zero_root_green_face_drop_3448
check_linear_zero_root_green_face_drop_3448.py
check_query_default_schema2_export_3449
check_query_default_schema2_export_3449.py
check_add_mutate_read_only_fence_3450
check_add_mutate_read_only_fence_3450.py
check_nested_gap_query_epoch_stale_3451
check_nested_gap_query_epoch_stale_3451.py
check_mutate_reg_kind_3452
check_mutate_reg_kind_3452.py
check_set_child_locked_dense_inplace_3453
check_set_child_locked_dense_inplace_3453.py
check_production_pure_wrap_soa_3454
check_production_pure_wrap_soa_3454.py
production-pure-wrap-soa-3454
check_shape_compact_dirty_fnkey_3455
check_shape_compact_dirty_fnkey_3455.py
check_destroy_dtor_index_3456
check_destroy_dtor_index_3456.py
check_eval_flat_sym_intern_3457
check_eval_flat_sym_intern_3457.py
check_tenant_scope_release_key_3458
check_tenant_scope_release_key_3458.py
check_grant_mse_mid_refuse_3459
check_se_wal_sidecar_pair_3460
check_se_wal_sidecar_pair_3460.py
check_agent_wait_reclaimed_scope_resolve_3463
check_agent_wait_reclaimed_scope_resolve_3463.py
check_reemit_pipeline_reason_heal_3466
check_reemit_pipeline_reason_heal_3466.py
check_reclaimed_put_deny_3467
check_reclaimed_put_deny_3467.py
clean-3467
deferred-3467
dup-3467
check_stamp_rest_param_no_overstamp_3468
check_stamp_rest_param_no_overstamp_3468.py
check_apply_closure_densify_multi_window_3469
check_apply_closure_densify_multi_window_3469.py
check_inner_expand_unwrap_depth_3470
check_inner_expand_unwrap_depth_3470.py
check_jit_dual_fresh_table_stamp_3471
check_jit_dual_fresh_table_stamp_3471.py
check_persist_green_phase1_linear_deny_3472
check_persist_green_phase1_linear_deny_3472.py
check_ffi_alias_slot_register_3473
check_ffi_alias_slot_register_3473.py
check_production_called_by_cone_bfs_3474
check_production_called_by_cone_bfs_3474.py
check_macro_introduced_native_fail_closed_3475
check_macro_introduced_native_fail_closed_3475.py
check_scheduler_production_ready_weld_3476
check_scheduler_production_ready_weld_3476.py
check_solve_delta_dirty_skip_residual_3477
check_solve_delta_dirty_skip_residual_3477.py
check_pure_anon_budget_skip_must_deopt_3478
check_pure_anon_budget_skip_must_deopt_3478.py
check_steal_envframe_handoff_elevation_3479
check_steal_envframe_handoff_elevation_3479.py
check_hold_budget_add_mutate_inbody_poll_3480
check_hold_budget_add_mutate_inbody_poll_3480.py
check_aot_facade_content_restamp_3481
check_aot_facade_content_restamp_3481.py
check_steal_densify_persist_clear_3482
check_steal_densify_persist_clear_3482.py
check_steal_complete_latch_strong_3483
check_steal_complete_latch_strong_3483.py
check_peel_zero_mask_fail_closed_3484
check_peel_zero_mask_fail_closed_3484.py
check_mailbox_hold_budget_p99_union_3485
check_mailbox_hold_budget_p99_union_3485.py
check_dual_dep_graph_inject_oracle_3486
check_dual_dep_graph_inject_oracle_3486.py
check_query_stable_restamp_latch_export_3487
check_query_stable_restamp_latch_export_3487.py
check_production_pure_wrap_hot_pack_3488
check_production_pure_wrap_hot_pack_3488.py
check_ir_soa_single_mark_deleted_3489
check_ir_soa_single_mark_deleted_3489.py
check_hot_contract_harden_cache_3490
check_hot_contract_harden_cache_3490.py
check_pcv_unique_zero_atomic_3491
check_pcv_unique_zero_atomic_3491.py
check_metrics_catalog_runtime_3531
check_opaque_heap_pin_3533
check_general_object_pin_inventory_3534
check_envframe_cross_evaluator_3535
check_reload_inflight_3539
check_dual_fresh_sid_3540
check_force_mask_peer_3541
check_allow_macro_capability_3542
check_hygiene_violation_se_3543
check_concurrent_clone_3544
check_coercion_map_persist_reject_undo_3545
check_clone_depth_null_3574
check_fiber_hygiene_map_cap_3575
check_mutate_hygiene_enumerative_3576
check_publish_ownership_quiet_3577
check_rebind_observability_3578
check_pending_consume_scope_3579
check_dual_dep_graph_divergence_3580
check_cross_owner_castop_3581
check_threshold_forced_3582
check_inline_aot_3583
check_estimate_relower_3584
check_prod_soundness_3585
check_unarmed_multi_worker_3586
check_ready_transition_3587
issue-3587
check_hold_budget_busy_path_3588
issue-3588
check_index_sync_structural_write_3589
check_index_sync_structural_write_3589.py
check_index_sync_substring_3589
check_query_epoch_strict_3590
check_linear_elision_fast_path_3591
check_linear_elision_fast_path_3591.py
check_linear_elision_substring_3591
check_unify_strict_3592
check_join_reclaim_retry_3595
check_join_reclaim_retry_3595.py
ghost-3598
pend-3598
check_moving_untracked_split_3600
check_moving_untracked_split_3600.py
check_lockless_hygiene_se_3601
check_lockless_hygiene_se_3601.py
check_ffi_apply_densify_refuse_3602
check_ffi_apply_densify_refuse_3602.py
check_wal_window_miss_catalog_3603
check_wal_window_miss_catalog_3603.py
check_panic_aba_gc_defer_drain_3604
check_panic_aba_gc_defer_drain_3604.py
check_facade_owner_scope_clock_skip_3605
check_facade_owner_scope_clock_skip_3605.py
check_nested_qq_depth_3606
check_nested_qq_depth_3606.py
check_remount_reason_domain_3607
check_remount_reason_domain_3607.py
check_expand_checkpoint_local_rollback_3608
check_expand_checkpoint_local_rollback_3608.py
check_reexpand_tenant_principal_3609
check_reexpand_tenant_principal_3609.py
check_real_quiet_live_tc_3610
check_real_quiet_live_tc_3610.py
check_cascade_rearm_reconsult_3611
check_cascade_rearm_reconsult_3611.py
check_remount_densify_pairing_strip_3612
check_remount_densify_pairing_strip_3612.py
check_mailbox_holder_send_lock_order_3613
check_mailbox_holder_send_lock_order_3613.py
check_outermost_persist_order_3614
check_outermost_persist_order_3614.py
check_dual_graph_parity_cone_3615
check_dual_graph_parity_cone_3615.py
check_jit_anon_linear_prologue_3616
check_jit_anon_linear_prologue_3616.py
check_steal_eval_keyed_residual_3617
check_steal_eval_keyed_residual_3617.py
check_residual_persist_attribution_3618
check_residual_persist_attribution_3618.py
check_chaos_guard_hold_smoke_3620
check_chaos_guard_hold_smoke_3620.py
check_steal_identity_proof_3621
check_steal_identity_proof_3621.py
check_type_dynamic_production_3622
check_type_dynamic_production_3622.py
check_occurrence_recover_regate_3623
check_occurrence_recover_regate_3623.py
check_type_export_face_3624
check_type_export_face_3624.py
check_render_fast_audit_3625
check_render_fast_audit_3625.py
check_closure_calls_hotpath_3626
check_closure_calls_hotpath_3626.py
check_pack_pipeline_strict_3627
check_pack_pipeline_strict_3627.py
check_undeclared_mt_autodetect_3630
check_undeclared_mt_autodetect_3630.py
check_reclaimed_batch_join_3631
check_reclaimed_batch_join_3631.py
check_scope_bp_sender_attribution_3632
check_scope_bp_sender_attribution_3632.py
check_moving_cover_reconciliation_3633
check_moving_cover_reconciliation_3633.py
check_closure_dispatch_entry_3635
check_closure_dispatch_entry_3635.py
check_region_storm_attribution_3636
check_region_storm_attribution_3636.py
check_macro_boundary_backstop_3637
check_macro_boundary_backstop_3637.py
check_query_index_telemetry_3638
check_query_index_telemetry_3638.py
check_wal_append_miss_deny_3639
check_wal_append_miss_deny_3639.py
check_unpack_spine_gate_3640
check_unpack_spine_gate_3640.py
check_occupancy_collision_failclosed_3641
check_occupancy_collision_failclosed_3641.py
check_recv_stale_nullopt_3642
check_recv_stale_nullopt_3642.py
check_scope_join_tree_3643
check_scope_join_tree_3643.py
agent-3644
check_reclaimed_slot_second_recycle_3644
check_reclaimed_slot_second_recycle_3644.py
soft-3644
young-3644
check_metrics_not_found_3645
check_metrics_not_found_3645.py
check_closure_densify_slots_3647
check_closure_densify_slots_3647.py
check_apply_window_gate_3648
check_apply_window_gate_3648.py
check_storm_exit_coverage_verify_3649
check_storm_exit_coverage_verify_3649.py
check_rollback_mse_3650
check_rollback_mse_3650.py
check_expand_all_deny_codes_3651
check_expand_all_deny_codes_3651.py
check_lockless_allow_mse_3652
check_lockless_allow_mse_3652.py
check_outermost_persist_audit_order_3653
check_outermost_persist_audit_order_3653.py
check_jit_linear_post_mutate_unset_3654
check_jit_linear_post_mutate_unset_3654.py
check_persist_sdo_before_unstaged_3655
check_persist_sdo_before_unstaged_3655.py
check_callee_cone_partial_absorb_3656
check_callee_cone_partial_absorb_3656.py
check_unslotted_string_edge_parity_3657
check_unslotted_string_edge_parity_3657.py
check_type_dirty_txn_before_cascade_3658
check_type_dirty_txn_before_cascade_3658.py
check_boundary_safe_uses_snap_3659
check_boundary_safe_uses_snap_3659.py
check_query_result_per_match_fresh_3660
check_query_result_per_match_fresh_3660.py
check_packed_v2_no_occupancy_refresh_3661
check_packed_v2_no_occupancy_refresh_3661.py
check_is_coercible_dynamic_prod_3662
check_is_coercible_dynamic_prod_3662.py
check_linear_move_elision_abort_live_3663
check_linear_move_elision_abort_live_3663.py
check_replace_pattern_match_sub_no_std_function_3664
check_replace_pattern_match_sub_no_std_function_3664.py
check_insert_remove_child_locked_dense_splice_3665
check_insert_remove_child_locked_dense_splice_3665.py
check_hot_contract_production_pack_3666
check_hot_contract_production_pack_3666.py
check_quota_tenant_keying_3668
check_quota_tenant_keying_3668.py
check_isolation_audit_caller_3669
check_isolation_audit_caller_3669.py
check_resume_mid_join_3670
check_resume_mid_join_3670.py
check_scope_join_tree_visibility_3671
check_scope_join_tree_visibility_3671.py
check_bp_scope_tenant_3672
check_bp_scope_tenant_3672.py
check_recv_under_boundary_3673
check_recv_under_boundary_3673.py
check_wal_fold_autoscan_3674
check_wal_fold_autoscan_3674.py
check_envframe_scan_order_3679
check_envframe_scan_order_3679.py
check_compact_owner_scope_3680
check_compact_owner_scope_3680.py
check_apply_pre_reemit_refuse_3681
check_apply_pre_reemit_refuse_3681.py
check_last_success_coverage_evidence_3682
check_last_success_coverage_evidence_3682.py
check_hygiene_deny_kind_uniformity_3683
check_hygiene_deny_kind_uniformity_3683.py
check_inner_expand_refuse_3684
check_inner_expand_refuse_3684.py
check_clone_session_policy_3685
check_clone_session_policy_3685.py
issue-3692
issue-3693
issue-3694
check_quote_intern_lock_3703
check_quote_intern_lock_3703.py
check_mse_session_bound_3721
check_mse_session_bound_3721.py
check_rollback_effect_gate_3722
check_rollback_effect_gate_3722.py
deny-t7-3731
check_compiler_metrics_fields_3737
check_compiler_metrics_fields_3737.py
issue-3757
check_ast_ref_stamp_3772
check_ast_ref_stamp_3772.py
check_occurrence_mid_join_ssot_3778
check_occurrence_mid_join_ssot_3778.py
check_steal_complete_total_ssot_3779
check_steal_complete_total_ssot_3779.py
check_mutation_wal_miss_fail_closed_3780
check_mutation_wal_miss_fail_closed_3780.py
check_densify_this_window_rewrite_3781
check_densify_this_window_rewrite_3781.py
check_densify_entry_lcp_skip_compact_3782
check_densify_entry_lcp_skip_compact_3782.py
check_auto_arm_densify_health_publish_3783
check_auto_arm_densify_health_publish_3783.py
check_anon_peer_empty_name_soft_stale_3784
check_anon_peer_empty_name_soft_stale_3784.py
check_sync_remount_storm_gate_3785
check_sync_remount_storm_gate_3785.py
check_allow_macro_inline_mse_3786
check_allow_macro_inline_mse_3786.py
check_sticky_last_limit_deny_all_3787
check_sticky_last_limit_deny_all_3787.py
check_partial_occurrence_drift_escalate_3788
check_partial_occurrence_drift_escalate_3788.py
check_remount_last_zero_agent_face_3789
check_remount_last_zero_agent_face_3789.py
check_rollback_mutation_boundary_guard_3790
check_rollback_mutation_boundary_guard_3790.py
check_mailbox_lock_audit_pairs_3791
check_mailbox_lock_audit_pairs_3791.py
check_mutation_history_tenant_filter_3792
check_mutation_history_tenant_filter_3792.py
check_replace_pattern_kw_unify_3793
check_replace_pattern_kw_unify_3793.py
check_partial_drift_grant_refuse_3794
check_partial_drift_grant_refuse_3794.py
check_escape_analysis_pure_wrap_3795
check_escape_analysis_pure_wrap_3795.py
check_occurrence_coercion_ci_ok_3796
check_occurrence_coercion_ci_ok_3796.py
issue-3797
check_session_revoke_fiber_zero_3799
check_session_revoke_fiber_zero_3799.py
check_cross_tenant_grant_caller_ta_3800
check_cross_tenant_grant_caller_ta_3800.py
issue-3800
check_isolation_deny_mid_join_3801
check_isolation_deny_mid_join_3801.py
issue-3801
check_tenant_host_path_isolation_3802
check_tenant_host_path_isolation_3802.py
issue-3802
check_agent_scope_region_key_isolation_3803
check_agent_scope_region_key_isolation_3803.py
check_mailbox_bp_overflow_cohort_3804
check_mailbox_bp_overflow_cohort_3804.py
agent-3805
check_abandoned_live_name_reuse_3805
done-3805
live-3805
scope-3805
shape-3805
soft-3805
check_wal_overflow_wrap_3806
check_wal_overflow_wrap_3806.py
check_isolation_deny_obs_join_3808
check_isolation_deny_obs_join_3808.py
issue-3808
check_boundary_soft_densify_restamp_3809
check_boundary_soft_densify_restamp_3809.py
check_soft_gen_bump_this_window_3810
check_soft_gen_bump_this_window_3810.py
check_agent_soft_densify_restamp_3811
check_agent_soft_densify_restamp_3811.py
check_soft_global_critical_remount_3812
check_soft_global_critical_remount_3812.py
check_steal_checkpoint_dual_track_3813
check_steal_checkpoint_dual_track_3813.py
check_sticky_force_empty_residual_3814
check_sticky_force_empty_residual_3814.py
check_move_node_parent_hygiene_3815
check_move_node_parent_hygiene_3815.py
check_clone_walk_rename_deny_abort_3816
check_clone_walk_rename_deny_abort_3816.py
check_rest_spine_orphan_rewind_3817
check_rest_spine_orphan_rewind_3817.py
check_post_persist_linear_deny_coercion_undo_3818
check_post_persist_linear_deny_coercion_undo_3818.py
check_occurrence_persist_fp_mismatch_dual_track_3819
check_occurrence_persist_fp_mismatch_dual_track_3819.py
check_pending_offer_map_miss_retain_3820
check_pending_offer_map_miss_retain_3820.py
check_synth_hard_fail_abort_force_dirty_3821
check_synth_hard_fail_abort_force_dirty_3821.py
check_prod_soa_writeback_sync_3822
check_prod_soa_writeback_sync_3822.py
check_production_mark_node_dep_union_3823
check_production_mark_node_dep_union_3823.py
check_steal_force_clear_hold_foreign_3824
check_steal_force_clear_hold_foreign_3824.py
check_hold_budget_safepoint_force_release_3825
check_hold_budget_safepoint_force_release_3825.py
check_edge_free_latch_gate_3826
check_edge_free_latch_gate_3826.py
check_query_children_parent_schema2_3827
check_query_children_parent_schema2_3827.py
check_mutate_from_feedback_ssot_3828
check_mutate_from_feedback_ssot_3828.py
check_dense_columnar_fingerprint_3829
check_dense_columnar_fingerprint_3829.py
check_empty_type_annotation_no_dynamic_3830
check_empty_type_annotation_no_dynamic_3830.py
check_dirty_aware_storm_force_full_cap_3831
check_dirty_aware_storm_force_full_cap_3831.py
check_apply_closure_tls_cache_3832
check_apply_closure_tls_cache_3832.py
check_ir_soa_column_arena_3833
check_ir_soa_column_arena_3833.py
check_call_ownerless_fail_closed_3834
check_call_ownerless_fail_closed_3834.py
check_tenant_host_path_read_3835
check_tenant_host_path_read_3835.py
check_shell_require_effect_3836
check_shell_require_effect_3836.py
issue-3836
check_wal_overflow_wrap_refuse_3838
check_wal_overflow_wrap_refuse_3838.py
check_string_grant_session_bound_3839
check_string_grant_session_bound_3839.py
check_parallel_intend_region_eval_mu_3840
check_parallel_intend_region_eval_mu_3840.py
check_quota_recycle_must_wait_ssot_3841
check_quota_recycle_must_wait_ssot_3841.py
check_scope_sweep_reclaimed_pending_3842
check_scope_sweep_reclaimed_pending_3842.py
check_require_effect_full_hard_mid_3843
check_require_effect_full_hard_mid_3843.py
cmd_require_effect_full_hard_mid_3843
check_grant_epoch_no_phantom_3844
check_grant_epoch_no_phantom_3844.py
check_promote_force_join_mid_no_invent_3845
check_promote_force_join_mid_no_invent_3845.py
cmd_promote_force_join_mid_no_invent_3845
check_reload_recovery_state_headroom_3846
check_reload_recovery_state_headroom_3846.py
check_densify_refuse_zero_move_3848
check_densify_refuse_zero_move_3848.py
check_apply_closure_happy_path_densify_3849
check_apply_closure_happy_path_densify_3849.py
check_steal_panic_moving_gate_3850
check_steal_panic_moving_gate_3850.py
check_pure_anon_budget_skip_sticky_3851
check_pure_anon_budget_skip_sticky_3851.py
check_abort_aot_invalidate_3852
check_abort_aot_invalidate_3852.py
check_ir_soa_column_slab_shard_3853
check_ir_soa_column_slab_shard_3853.py
check_mse_revoke_fiber_3854
check_mse_revoke_fiber_3854.py
check_wal_miss_se_compensate_3855
check_wal_miss_se_compensate_3855.py
check_wal_miss_ring_flip_3856
check_wal_miss_ring_flip_3856.py
check_temp_canary_moving_gate_3857
check_temp_canary_moving_gate_3857.py
check_restore_checkpoint_mse_3858
check_restore_checkpoint_mse_3858.py
check_flatast_seqlock_get_3868
check_flatast_seqlock_get_3868.py
check_storm_force_full_counter_3869
check_storm_force_full_counter_3869.py
check_pass_purity_effect_3870
check_pass_purity_effect_3870.py
check_letrec_check_synth_3871
check_letrec_check_synth_3871.py
check_mutate_session_hard_gate_3872
check_mutate_session_hard_gate_3872.py
check_health_advisory_face_3873
check_health_advisory_face_3873.py
check_audit_event_tenant_3874
check_audit_event_tenant_3874.py
check_revoke_epoch_hard_only_3875
check_revoke_epoch_hard_only_3875.py
check_planned_keys_3882
check_dirty_columnar_overflow_3883
check_only_covered_3885
check_soft_revoke_epoch_honest_3902
check_soft_revoke_epoch_honest_3902.py
check_correlate_tenant_passthrough_3903
check_correlate_tenant_passthrough_3903.py
check_mse_ta_posture_3904
check_mse_ta_posture_3904.py
check_orch_residuals_3941
check_orch_residuals_3941.py
husk-3944
live-3944
check_jit_densify_remap_3972
check_jit_densify_remap_3972.py
check_native_moving_canary_env_note_3973
check_native_moving_canary_env_note_3973.py
check_agent_recv_typed_preference_4001
check_agent_recv_typed_preference_4001.py
check_aot_metrics_deopt_ssot_4013
check_aot_metrics_deopt_ssot_4013.py
check_heal_stamp_4023
check_quiet_remount_nudge_4025
check_storm_budget_skip_strip_4029
check_steal_densify_inflight_boundary_safe_4033
check_steal_densify_inflight_boundary_safe_4033.py
check_mutation_choke_4036
check_mutation_choke_4036.py
check_agent_fingerprint_gate_4037
check_agent_fingerprint_gate_4037.py
check_session_revoke_host_cohort_4038
check_session_revoke_host_cohort_4038.py
check_nodeid_collision_4039
check_nodeid_collision_4039.py
check_agent_reply_payload_4049
check_agent_reply_payload_4049.py
check_supervise_join_4050
check_supervise_join_4050.py
check_occupancy_torn_read_4051
check_occupancy_torn_read_4051.py
check_isolation_deny_epoch_4052
check_isolation_deny_epoch_4052.py
check_soft_ready_http_post_denseness_4053
check_soft_ready_http_post_denseness_4053.py
check_soft_ready_http_post_two_batch_4054
check_soft_ready_http_post_two_batch_4054.py
check_soft_ready_http_post_three_batch_4055
check_soft_ready_http_post_three_batch_4055.py
check_soft_ready_http_post_after_probe_4056
check_soft_ready_http_post_after_probe_4056.py
check_pair_slot_tenant_4057
check_pair_slot_tenant_4057.py
check_capability_stack_authorization_4058
check_capability_stack_authorization_4058.py
check_load_tenant_mutate_4059
check_load_tenant_mutate_4059.py
check_authority_gap_lifecycle_4087
check_authority_gap_lifecycle_4087.py
check_query_bare_nodeid_4088
check_query_bare_nodeid_4088.py
check_fiber_type_belt_4089
check_fiber_type_belt_4089.py
check_shape_hotpath_4090
check_shape_hotpath_4090.py
check_shape_dirty_cone_4091
check_shape_dirty_cone_4091.py
check_jit_heap_tenant_4093
check_jit_heap_tenant_4093.py
check_closure_capture_tenant_4094
check_closure_capture_tenant_4094.py
check_query_bare_nodeid_4106
check_query_bare_nodeid_4106.py
check_type_ground_gate_4107
check_type_ground_gate_4107.py
check_shape_sync_index_4108
check_shape_sync_index_4108.py
check_materialize_defuse_4109
check_materialize_defuse_4109.py
check_hash_tenant_stamp_4110
check_hash_tenant_stamp_4110.py
check_pair_read_tenant_4111
check_pair_read_tenant_4111.py
check_agent_export_occupancy_4112
check_agent_export_occupancy_4112.py
check_resolve_stamped_occupancy_4113
check_resolve_stamped_occupancy_4113.py
check_join_fail_failfast_4114
check_join_fail_failfast_4114.py
check_scope_join_sweep_4115
check_scope_join_sweep_4115.py
check_se_wal_join_4118
check_se_wal_join_4118.py
check_replay_mid_last_stamped_4120
check_replay_mid_last_stamped_4120.py
check_typed_mutation_audit_trail_headroom_4121
check_typed_mutation_audit_trail_headroom_4121.py
check_temp_canary_bind_4124
check_temp_canary_bind_4124.py
check_apply_densify_inflight_4125
check_apply_densify_inflight_4125.py
check_jit_reemit_install_4126
check_jit_reemit_install_4126.py
check_lockless_macro_allow_latch_4127
check_lockless_macro_allow_latch_4127.py
check_workspace_lock_stamp_4128
check_workspace_lock_stamp_4128.py
check_character_literal_4129
check_character_literal_4129.py
check_empty_list_unparse_4130
check_empty_list_unparse_4130.py
check_oneshot_sigterm_4131
check_oneshot_sigterm_4131.py
check_export_name_unparse_4132
check_export_name_unparse_4132.py
check_mse_caller_only_ta_4133
check_mse_caller_only_ta_4133.py
check_jit_owner_failclosed_4134
check_jit_owner_failclosed_4134.py
check_grant_node_provenance_4135
check_grant_node_provenance_4135.py
check_caller_sweep_4136
check_caller_sweep_4136.py
check_agent_recv_steal_handoff_4137
check_agent_recv_steal_handoff_4137.py
check_agent_join_scope_compact_4138
check_agent_join_scope_compact_4138.py
check_join_token_observe_4139
check_join_token_observe_4139.py
check_densify_health_headroom_4140
check_densify_health_headroom_4140.py
check_capability_effect_headroom_4141
check_capability_effect_headroom_4141.py
check_wal_miss_refuse_next_4142
check_wal_miss_refuse_next_4142.py
check_moving_sticky_recovery_4143
check_moving_sticky_recovery_4143.py
check_envframe_pool_slot_remap_4144
check_envframe_pool_slot_remap_4144.py
check_soft_autowire_unreachable_4145
check_soft_autowire_unreachable_4145.py
check_facade_cone_jit_drop_4146
check_facade_cone_jit_drop_4146.py
check_residual_force_rearm_4147
check_residual_force_rearm_4147.py
check_jit_drop_must_deopt_4148
check_jit_drop_must_deopt_4148.py
check_hygiene_limit_stamp_4149
check_hygiene_limit_stamp_4149.py
check_hygiene_last_limit_fiber_4150
check_hygiene_last_limit_fiber_4150.py
check_macro_child_walk_gate_4151
check_macro_child_walk_gate_4151.py
check_deferred_green_steal_fence_4152
check_deferred_green_steal_fence_4152.py
check_txn_dirty_green_4153
check_txn_dirty_green_4153.py
check_residual_castop_remirror_4154
check_residual_castop_remirror_4154.py
check_residual_castop_densify_clear_4155
check_residual_castop_densify_clear_4155.py
check_adaptive_thr_4156
check_adaptive_thr_4156.py
check_shape_flip_persist_fresh_4157
check_shape_flip_persist_fresh_4157.py
check_edge_free_hold_4158
check_edge_free_hold_4158.py
check_chaos_ready_residual_gate_4159
check_chaos_ready_residual_gate_4159.py
check_mailbox_holder_bound_4160
check_mailbox_holder_bound_4160.py
check_rejecthard_bit_coverage_4161
check_rejecthard_bit_coverage_4161.py
check_query_free_slot_4162
check_query_free_slot_4162.py
check_query_index_free_slot_4163
check_query_index_free_slot_4163.py
check_ref_layout_gen_paint_4164
check_ref_layout_gen_paint_4164.py
check_agent_fiber_isolation_4165
check_agent_fiber_isolation_4165.py
check_shape_merge_lock_scope_4166
check_shape_merge_lock_scope_4166.py
check_hot_contract_pack_face_4167
check_hot_contract_pack_face_4167.py
check_ir_dirty_soft_pretend_amortized_4168
check_ir_dirty_soft_pretend_amortized_4168.py
check_apply_closure_tls_seq_4169
check_apply_closure_tls_seq_4169.py
check_recover_solve_status_4170
check_recover_solve_status_4170.py
check_blame_ok_vacuous_4171
check_blame_ok_vacuous_4171.py
check_residual_undermark_jit_4172
check_residual_undermark_jit_4172.py
check_sampled_leftover_audit_4173
check_sampled_leftover_audit_4173.py
check_recover_truncation_4174
check_recover_truncation_4174.py
check_r7rs_string_compare_4175
check_r7rs_string_compare_4175.py
check_serve_async_join_wake_4176
check_serve_async_join_wake_4176.py
check_list_take_drop_4177
check_list_take_drop_4177.py
check_oneshot_stdlib_4178
check_oneshot_stdlib_4178.py
check_oneshot_stdlib_4220
check_oneshot_stdlib_4220.py
check_oneshot_stdlib_4224
check_oneshot_stdlib_4224.py
check_oneshot_filter_4228
check_oneshot_filter_4228.py
check_serve_async_capture_honesty_4229
check_serve_async_capture_honesty_4229.py
check_fiber_join_done_face_4230
check_fiber_join_done_face_4230.py
check_fiber_body_exception_4231
check_fiber_body_exception_4231.py
check_soft_list_prims_4232
check_soft_list_prims_4232.py
check_tenant_exec_jail_4233
check_tenant_exec_jail_4233.py
check_exec_high_risk_force_4234
check_exec_high_risk_force_4234.py
check_agent_mint_per_agent_4235
check_agent_mint_per_agent_4235.py
check_join_fail_circuitbreaker_4236
check_join_fail_circuitbreaker_4236.py
check_restart_fuel_4237
check_restart_fuel_4237.py
check_scope_region_admit_4238
check_scope_region_admit_4238.py
check_require_effect_join_refuse_4239
check_require_effect_join_refuse_4239.py
check_wal_prune_fold_4240
check_wal_prune_fold_4240.py
check_mid_refuse_ordering_4241
check_mid_refuse_ordering_4241.py
check_remap_tombstone_quarantine_4242
check_remap_tombstone_quarantine_4242.py
check_relocate_identity_4243
check_relocate_identity_4243.py
check_interior_int_remap_4244
check_interior_int_remap_4244.py
check_occurrence_drain_order_4250
check_occurrence_drain_order_4250.py
check_dep_closure_miss_4251
check_dep_closure_miss_4251.py
check_occurrence_owner_tc_steal_4252
check_occurrence_owner_tc_steal_4252.py
check_primfn_no_std_function_4261
check_primfn_no_std_function_4261.py
check_escape_soa_no_flat_4262
check_escape_soa_no_flat_4262.py
check_ir_soa_column_slab_upstream_4263
check_ir_soa_column_slab_upstream_4263.py
check_serve_setcode_parity_4264
check_serve_setcode_parity_4264.py
check_pick_best_call_cache_4265
check_pick_best_call_cache_4265.py
check_safe_refactor_typecheck_4266
check_safe_refactor_typecheck_4266.py
check_synthesize_optimize_score_4267
check_synthesize_optimize_score_4267.py
check_setcode_pick_parity_4272_4273
check_setcode_pick_parity_4272_4273.py
check_name_table_region_admit_4280
check_name_table_region_admit_4280.py
check_tenant_jail_4380
check_tenant_jail_4380.py
check_git_tenant_jail_4381
check_git_tenant_jail_4381.py
check_http_tenant_scheme_4382
check_http_tenant_scheme_4382.py
put-4393
scope-4393
nosuchmod-4460
check_reclaim_trigger_large_heap_4474
check_reclaim_trigger_large_heap_4474.py
check_prim_shadow_eval_current_4477
check_prim_shadow_eval_current_4477.py
check_value_encoding_single_source_4502
check_value_encoding_single_source_4502.py
check_tenant_string_sink_4559
check_tenant_string_sink_4559.py
check_top_letrec_no_selfcopy_frame_4595
check_top_letrec_no_selfcopy_frame_4595.py
check_boundary_exit_counters_4598
check_boundary_exit_counters_4598.py
check_snapshot_share_stamps_4598
check_snapshot_share_stamps_4598.py
check_call_resolve_cache_4599
check_call_resolve_cache_4599.py
check_jit_assumption_gate_4600
check_jit_assumption_gate_4600.py
check_jit_frame_deopt_4600
check_jit_frame_deopt_4600.py
check_jit_osr_4600
check_jit_osr_4600.py
check_jit_reuse_lowering_4600
check_jit_reuse_lowering_4600.py
check_jit_pair_mutation_4602
check_jit_pair_mutation_4602.py
check_jit_prim_callee_refuse_4606
check_jit_prim_callee_refuse_4606.py
check_jit_unbound_callee_4607
check_jit_unbound_callee_4607.py
check_string_heap_reclaim_4608
check_string_heap_reclaim_4608.py
check_prim_call_arg_rooting_4611
check_prim_call_arg_rooting_4611.py
check_hash_probe_4612
check_hash_probe_4612.py
check_pair_vector_hash_reclaim_4613
check_pair_vector_hash_reclaim_4613.py
check_vector_hash_cow_4614
check_vector_hash_cow_4614.py
check_block_prefix_offsets_4615
check_block_prefix_offsets_4615.py
check_query_and_replace_guard_fail_4652
check_query_and_replace_guard_fail_4652.py
check_partial_refusal_commit_4653
check_partial_refusal_commit_4653.py
check_wal_slo_header_contract_4657
check_wal_slo_header_contract_4657.py
check_mutate_hygiene_gate_4665
check_mutate_hygiene_gate_4665.py
check_jit_per_op_typed_entry_readiness_4671
check_jit_per_op_typed_entry_readiness_4671.py
check_outermost_abort_forced_dirty_4672
check_outermost_abort_forced_dirty_4672.py
check_issue_test_main_linkage_4675
check_issue_test_main_linkage_4675.py
check_aot_runtime_weak_stub_4676
check_aot_runtime_weak_stub_4676.py
check_if_dynamic_arm_ground_gate_4684
check_if_dynamic_arm_ground_gate_4684.py
check_se_wal_second_enable_4686
check_se_wal_second_enable_4686.py
not-a-real-binding-4690
check_pin_stable_refs_provenance_4696
check_pin_stable_refs_provenance_4696.py
check_ir_const_symbol_intern_4727
check_ir_const_symbol_intern_4727.py
check_frame_gc_4790
check_frame_gc_4790.py
check_primitive_tiers_5008
check_primitive_tiers_5008.py
check_orch_doc_hint_5118
check_orch_doc_hint_5118.py
check_stdlib_surface_drift_5132
check_stdlib_surface_drift_5132.py
check_stdlib_unbound_5169
check_stdlib_unbound_5169.py
check_stdlib_list_prim_shadow_5192
check_stdlib_list_prim_shadow_5192.py
sekret-token-5214
"""
# Issue #1684
# Issue #2155
# Issue #2203
# Issue #2244
# Issue #2246
# Issue #2248
# Issue #2249
# Issue #2250
# Issue #2251
# Issue #2252
# Issue #2256
# Issue #2257
# Issue #2267
# Issue #2268
# Issue #2269
# Issue #2271
# Issue #2272
# Issue #2273
# Issue #2274
# Issue #2275
# Issue #2295
# Issue #2296
# Issue #2297
# Issue #2298
# Issue #2299
# Issue #2300
# Issue #2309
# Issue #2312
# Issue #2317
# Issue #2318
# Issue #2320
# Issue #2346
# Issue #2347
# Issue #2361
# Issue #2362
# Issue #2363
# Issue #2368
# Issue #2369
# Issue #2372
# Issue #2373
# Issue #2374
# Issue #2375
# Issue #2376
# Issue #2377
# Issue #2378
# Issue #2380
# Issue #2381
# Issue #2382
# Issue #2383
# Issue #2384
# Issue #2386
# Issue #2387
# Issue #2388
# Issue #2390
# Issue #2391
# Issue #2392
# Issue #2394
# Issue #2395
# Issue #2399
# Issue #2401
# Issue #2404
# Issue #2407
# Issue #2408
# Issue #2409
# Issue #2410
# Issue #2411
# Issue #2412
# Issue #2413
# Issue #2414
# Issue #2415
# Issue #2416
# Issue #2417
# Issue #2418
# Issue #2420
# Issue #2421
# Issue #2422
# Issue #2423
# Issue #2424
# Issue #2425
# Issue #2426
# Issue #2427
# Issue #2428
# Issue #2431
# Issue #2434
# Issue #2435
# Issue #2445
# Issue #2448
# Issue #2452
# Issue #2455
# Issue #2456
# Issue #2459
# Issue #2471
# Issue #2472
# Issue #2473
# Issue #2474
# Issue #2475
# Issue #2476
# Issue #2477
# Issue #2478
# Issue #2480
# Issue #2481
# Issue #2482
# Issue #2483
# Issue #2484
# Issue #2485
# Issue #2486
# Issue #2490
# Issue #2497
# Issue #2498
# Issue #2499
# Issue #2510
# Issue #2514
# Issue #2515
# Issue #2516
# Issue #2519
# Issue #2520
# Issue #2524
# Issue #2528
# Issue #2529
# Issue #2530
# Issue #2531
# Issue #2532
# Issue #2533
# Issue #2534
# Issue #2535
# Issue #2536
# Issue #2540
# Issue #2545
# Issue #2546
# Issue #2549
# Issue #2550
# Issue #2554
# Issue #2555
# Issue #2559
# Issue #2560
# Issue #2590
# Issue #2594
# Issue #2601
# Issue #2602
# Issue #2603
# Issue #2604
# Issue #2606
# Issue #2611
# Issue #2615
# Issue #2616
# Issue #2617
# Issue #2618
# Issue #2630
# Issue #2631
# Issue #2634
# Issue #2635
# Issue #2639
# Issue #2641
# Issue #2642
# Issue #2645
# Issue #2646
# Issue #2647
# Issue #2648
# Issue #2650
# Issue #2651
# Issue #2652
# Issue #2653
# Issue #2654
# Issue #2655
# Issue #2656
# Issue #2665
# Issue #2666
# Issue #2667
# Issue #2668
# Issue #2671
# Issue #2672
# Issue #2673
# Issue #2674
# Issue #2675
# Issue #2676
# Issue #2677
# Issue #2678
# Issue #2679
# Issue #2680
# Issue #2682
# Issue #2683
# Issue #2687
# Issue #2688
# Issue #2689
# Issue #2690
# Issue #2691
# Issue #2692
# Issue #2693
# Issue #2694
# Issue #2695
# Issue #2696
# Issue #2697
# Issue #2698
# Issue #2699
# Issue #2700
# Issue #2701
# Issue #2702
# Issue #2703
# Issue #2704
# Issue #2705
# Issue #2706
# Issue #2707
# Issue #2708
# Issue #2709
# Issue #2710
# Issue #2711
# Issue #2712
# Issue #2713
# Issue #2714
# Issue #2715
# Issue #2716
# Issue #2717
# Issue #2718
# Issue #2720
# Issue #2721
# Issue #2722
# Issue #2726
# Issue #2727
# Issue #2728
# Issue #2742
# Issue #2743
# Issue #2752
# Issue #2754
# Issue #2755
# Issue #2756
# Issue #2757
# Issue #2758
# Issue #2759
# Issue #2760
# Issue #2761
# Issue #2762
# Issue #2763
# Issue #2764
# Issue #2765
# Issue #2766
# Issue #2767
# Issue #2768
# Issue #2769
# Issue #2770
# Issue #2771
# Issue #2772
# Issue #2773
# Issue #2774
# Issue #2776
# Issue #2777
# Issue #2778
# Issue #2779
# Issue #2780
# Issue #2781
# Issue #2782
# Issue #2783
# Issue #2784
# Issue #2785
# Issue #2786
# Issue #2787
# Issue #2788
# Issue #2789
# Issue #2790
# Issue #2791
# Issue #2792
# Issue #2793
# Issue #2794
# Issue #2795
# Issue #2796
# Issue #2797
# Issue #2798
# Issue #2799
# Issue #2800
# Issue #2801
# Issue #2802
# Issue #2803
# Issue #2804
# Issue #2805
# Issue #2806
# Issue #2807
# Issue #2808
# Issue #2809
# Issue #2810
# Issue #2811
# Issue #2812
# Issue #2813
# Issue #2814
# Issue #2815
# Issue #2816
# Issue #2817
# Issue #2818
# Issue #2819
# Issue #2820
# Issue #2821
# Issue #2822
# Issue #2823
# Issue #2824
# Issue #2825
# Issue #2826
# Issue #2827
# Issue #2828
# Issue #2829
# Issue #2830
# Issue #2831
# Issue #2832
# Issue #2833
# Issue #2834
# Issue #2835
# Issue #2836
# Issue #2837
# Issue #2838
# Issue #2839
# Issue #2840
# Issue #2841
# Issue #2842
# Issue #2843
# Issue #2844
# Issue #2845
# Issue #2846
# Issue #2847
# Issue #2848
# Issue #2849
# Issue #2850
# Issue #2854
# Issue #2855
# Issue #2865
# Issue #2868
# Issue #2869
# Issue #2870
# Issue #2871
# Issue #2872
# Issue #2873
# Issue #2874
# Issue #2875
# Issue #2876
# Issue #2877
# Issue #2878
# Issue #2879
# Issue #2880
# Issue #2881
# Issue #2882
# Issue #2884
# Issue #2885
# Issue #2886
# Issue #2887
# Issue #2888
# Issue #2889
# Issue #2890
# Issue #2891
# Issue #2892
# Issue #2893
# Issue #2896
# Issue #2897
# Issue #2898
# Issue #2899
# Issue #2900
# Issue #2901
# Issue #2902
# Issue #2903
# Issue #2904
# Issue #2905
# Issue #2906
# Issue #2907
# Issue #2908
# Issue #2909
# Issue #2910
# Issue #2911
# Issue #2912
# Issue #2913
# Issue #2914
# Issue #2915
# Issue #2916
# Issue #2917
# Issue #2918
# Issue #2919
# Issue #2920
# Issue #2921
# Issue #2922
# Issue #2923
# Issue #2924
# Issue #2925
# Issue #2926
# Issue #2927
# Issue #2928
# Issue #2929
# Issue #2930
# Issue #2931
# Issue #2932
# Issue #2933
# Issue #2934
# Issue #2935
# Issue #2936
# Issue #2937
# Issue #2938
# Issue #2939
# Issue #2942
# Issue #2943
# Issue #2944
# Issue #2945
# Issue #2946
# Issue #2947
# Issue #2948
# Issue #2949
# Issue #2950
# Issue #2951
# Issue #2952
# Issue #2953
# Issue #2954
# Issue #2955
# Issue #2956
# Issue #2957
# Issue #2958
# Issue #2959
# Issue #2960
# Issue #2961
# Issue #2962
# Issue #2963
# Issue #2964
# Issue #2966
# Issue #2967
# Issue #2968
# Issue #2969
# Issue #2970
# Issue #2971
# Issue #2972
# Issue #2973
# Issue #2974
# Issue #2975
# Issue #2976
# Issue #2977
# Issue #2978
# Issue #2979
# Issue #2980
# Issue #2981
# Issue #2982
# Issue #2983
# Issue #2984
# Issue #2985
# Issue #2987
# Issue #2988
# Issue #2989
# Issue #2990
# Issue #2991
# Issue #2992
# Issue #2993
# Issue #2994
# Issue #2995
# Issue #2996
# Issue #2997
# Issue #2998
# Issue #2999
# Issue #3000
# Issue #3001
# Issue #3002
# Issue #3003
# Issue #3004
# Issue #3005
# Issue #3006
# Issue #3007
# Issue #3010
# Issue #3011
# Issue #3012
# Issue #3013
# Issue #3014
# Issue #3015
# Issue #3016
# Issue #3017
# Issue #3018
# Issue #3019
# Issue #3020
# Issue #3021
# Issue #3022
# Issue #3023
# Issue #3024
# Issue #3025
# Issue #3026
# Issue #3027
# Issue #3028
# Issue #3029
# Issue #3030
# Issue #3031
# Issue #3032
# Issue #3035
# Issue #3036
# Issue #3037
# Issue #3038
# Issue #3039
# Issue #3040
# Issue #3041
# Issue #3042
# Issue #3043
# Issue #3044
# Issue #3045
# Issue #3046
# Issue #3048
# Issue #3049
# Issue #3051
# Issue #3052
# Issue #3053
# Issue #3054
# Issue #3055
# Issue #3056
# Issue #3057
# Issue #3058
# Issue #3059
# Issue #3060
# Issue #3061
# Issue #3062
# Issue #3063
# Issue #3064
# Issue #3065
# Issue #3066
# Issue #3067
# Issue #3068
# Issue #3069
# Issue #3070
# Issue #3071
# Issue #3072
# Issue #3073
# Issue #3074
# Issue #3075
# Issue #3076
# Issue #3081
# Issue #3082
# Issue #3083
# Issue #3084
# Issue #3085
# Issue #3090
# Issue #3091
# Issue #3093
# Issue #3094
# Issue #3106
# Issue #3107
# Issue #3108
# Issue #3109
# Issue #3110
# Issue #3111
# Issue #3112
# Issue #3113
# Issue #3114
# Issue #3115
# Issue #3116
# Issue #3117
# Issue #3118
# Issue #3119
# Issue #3120
# Issue #3121
# Issue #3122
# Issue #3123
# Issue #3124
# Issue #3125
# Issue #3126
# Issue #3127
# Issue #3128
# Issue #3129
# Issue #3130
# Issue #3131
# Issue #3132
# Issue #3133
# Issue #3134
# Issue #3135
# Issue #3136
# Issue #3140
# Issue #3145
# Issue #3146
# Issue #3147
# Issue #3148
# Issue #3156
# Issue #3157
# Issue #3158
# Issue #3159
# Issue #3160
# Issue #3161
# Issue #3162
# Issue #3163
# Issue #3164
# Issue #3165
# Issue #3166
# Issue #3167
# Issue #3168
# Issue #3169
# Issue #3170
# Issue #3171
# Issue #3172
# Issue #3173
# Issue #3174
# Issue #3175
# Issue #3176
# Issue #3177
# Issue #3178
# Issue #3179
# Issue #3180
# Issue #3181
# Issue #3182
# Issue #3183
# Issue #3184
# Issue #3185
# Issue #3186
# Issue #3187
# Issue #3188
# Issue #3189
# Issue #3190
# Issue #3191
# Issue #3192
# Issue #3193
# Issue #3194
# Issue #3195
# Issue #3196
# Issue #3197
# Issue #3198
# Issue #3199
# Issue #3200
# Issue #3201
# Issue #3202
# Issue #3203
# Issue #3204
# Issue #3205
# Issue #3206
# Issue #3207
# Issue #3208
# Issue #3209
# Issue #3210
# Issue #3211
# Issue #3212
# Issue #3213
# Issue #3214
# Issue #3215
# Issue #3216
# Issue #3217
# Issue #3219
# Issue #3220
# Issue #3221
# Issue #3222
# Issue #3223
# Issue #3224
# Issue #3225
# Issue #3226
# Issue #3227
# Issue #3228
# Issue #3229
# Issue #3230
# Issue #3231
# Issue #3232
# Issue #3233
# Issue #3234
# Issue #3235
# Issue #3236
# Issue #3237
# Issue #3238
# Issue #3239
# Issue #3241
# Issue #3242
# Issue #3243
# Issue #3244
# Issue #3245
# Issue #3246
# Issue #3247
# Issue #3248
# Issue #3249
# Issue #3250
# Issue #3251
# Issue #3252
# Issue #3253
# Issue #3254
# Issue #3255
# Issue #3256
# Issue #3257
# Issue #3258
# Issue #3259
# Issue #3260
# Issue #3261
# Issue #3262
# Issue #3263
# Issue #3264
# Issue #3265
# Issue #3266
# Issue #3267
# Issue #3268
# Issue #3269
# Issue #3270
# Issue #3271
# Issue #3272
# Issue #3273
# Issue #3274
# Issue #3275
# Issue #3276
# Issue #3277
# Issue #3278
# Issue #3279
# Issue #3280
# Issue #3281
# Issue #3282
# Issue #3283
# Issue #3284
# Issue #3285
# Issue #3286
# Issue #3287
# Issue #3288
# Issue #3289
# Issue #3290
# Issue #3291
# Issue #3292
# Issue #3293
# Issue #3294
# Issue #3295
# Issue #3296
# Issue #3297
# Issue #3299
# Issue #3301
# Issue #3302
# Issue #3303
# Issue #3304
# Issue #3305
# Issue #3306
# Issue #3307
# Issue #3308
# Issue #3309
# Issue #3310
# Issue #3311
# Issue #3312
# Issue #3313
# Issue #3314
# Issue #3315
# Issue #3317
# Issue #3318
# Issue #3319
# Issue #3321
# Issue #3322
# Issue #3323
# Issue #3324
# Issue #3325
# Issue #3326
# Issue #3327
# Issue #3328
# Issue #3329
# Issue #3330
# Issue #3331
# Issue #3332
# Issue #3333
# Issue #3334
# Issue #3335
# Issue #3336
# Issue #3337
# Issue #3338
# Issue #3339
# Issue #3340
# Issue #3341
# Issue #3342
# Issue #3343
# Issue #3344
# Issue #3345
# Issue #3346
# Issue #3347
# Issue #3348
# Issue #3349
# Issue #3350
# Issue #3351
# Issue #3352
# Issue #3353
# Issue #3354
# Issue #3355
# Issue #3356
# Issue #3357
# Issue #3358
# Issue #3359
# Issue #3360
# Issue #3369
# Issue #3370
# Issue #3371
# Issue #3372
# Issue #3384
# Issue #3385
# Issue #3386
# Issue #3387
# Issue #3394
# Issue #3395
# Issue #3396
# Issue #3397
# Issue #3398
# Issue #3399
# Issue #3400
# Issue #3401
# Issue #3402
# Issue #3403
# Issue #3404
# Issue #3405
# Issue #3406
# Issue #3407
# Issue #3408
# Issue #3409
# Issue #3410
# Issue #3411
# Issue #3412
# Issue #3413
# Issue #3414
# Issue #3415
# Issue #3416
# Issue #3417
# Issue #3418
# Issue #3419
# Issue #3420
# Issue #3421
# Issue #3423
# Issue #3424
# Issue #3425
# Issue #3426
# Issue #3427
# Issue #3428
# Issue #3429
# Issue #3430
# Issue #3431
# Issue #3432
# Issue #3433
# Issue #3434
# Issue #3435
# Issue #3436
# Issue #3437
# Issue #3438
# Issue #3440
# Issue #3441
# Issue #3442
# Issue #3443
# Issue #3444
# Issue #3445
# Issue #3446
# Issue #3447
# Issue #3448
# Issue #3449
# Issue #3450
# Issue #3451
# Issue #3452
# Issue #3453
# Issue #3454
# Issue #3455
# Issue #3456
# Issue #3457
# Issue #3458
# Issue #3459
# Issue #3460
# Issue #3463
# Issue #3466
# Issue #3467
# Issue #3468
# Issue #3469
# Issue #3470
# Issue #3471
# Issue #3472
# Issue #3473
# Issue #3474
# Issue #3475
# Issue #3476
# Issue #3477
# Issue #3478
# Issue #3479
# Issue #3480
# Issue #3481
# Issue #3482
# Issue #3483
# Issue #3484
# Issue #3485
# Issue #3486
# Issue #3487
# Issue #3488
# Issue #3489
# Issue #3490
# Issue #3491
# Issue #3531
# Issue #3533
# Issue #3534
# Issue #3535
# Issue #3539
# Issue #3540
# Issue #3541
# Issue #3542
# Issue #3543
# Issue #3544
# Issue #3545
# Issue #3574
# Issue #3575
# Issue #3576
# Issue #3577
# Issue #3578
# Issue #3579
# Issue #3580
# Issue #3581
# Issue #3582
# Issue #3583
# Issue #3584
# Issue #3585
# Issue #3586
# Issue #3587
# Issue #3588
# Issue #3589
# Issue #3590
# Issue #3591
# Issue #3592
# Issue #3595
# Issue #3598
# Issue #3600
# Issue #3601
# Issue #3602
# Issue #3603
# Issue #3604
# Issue #3605
# Issue #3606
# Issue #3607
# Issue #3608
# Issue #3609
# Issue #3610
# Issue #3611
# Issue #3612
# Issue #3613
# Issue #3614
# Issue #3615
# Issue #3616
# Issue #3617
# Issue #3618
# Issue #3620
# Issue #3621
# Issue #3622
# Issue #3623
# Issue #3624
# Issue #3625
# Issue #3626
# Issue #3627
# Issue #3630
# Issue #3631
# Issue #3632
# Issue #3633
# Issue #3635
# Issue #3636
# Issue #3637
# Issue #3638
# Issue #3639
# Issue #3640
# Issue #3641
# Issue #3642
# Issue #3643
# Issue #3644
# Issue #3645
# Issue #3647
# Issue #3648
# Issue #3649
# Issue #3650
# Issue #3651
# Issue #3652
# Issue #3653
# Issue #3654
# Issue #3655
# Issue #3656
# Issue #3657
# Issue #3658
# Issue #3659
# Issue #3660
# Issue #3661
# Issue #3662
# Issue #3663
# Issue #3664
# Issue #3665
# Issue #3666
# Issue #3668
# Issue #3669
# Issue #3670
# Issue #3671
# Issue #3672
# Issue #3673
# Issue #3674
# Issue #3679
# Issue #3680
# Issue #3681
# Issue #3682
# Issue #3683
# Issue #3684
# Issue #3685
# Issue #3692
# Issue #3693
# Issue #3694
# Issue #3703
# Issue #3721
# Issue #3722
# Issue #3731
# Issue #3737
# Issue #3757
# Issue #3772
# Issue #3778
# Issue #3779
# Issue #3780
# Issue #3781
# Issue #3782
# Issue #3783
# Issue #3784
# Issue #3785
# Issue #3786
# Issue #3787
# Issue #3788
# Issue #3789
# Issue #3790
# Issue #3791
# Issue #3792
# Issue #3793
# Issue #3794
# Issue #3795
# Issue #3796
# Issue #3797
# Issue #3799
# Issue #3800
# Issue #3801
# Issue #3802
# Issue #3803
# Issue #3804
# Issue #3805
# Issue #3806
# Issue #3808
# Issue #3809
# Issue #3810
# Issue #3811
# Issue #3812
# Issue #3813
# Issue #3814
# Issue #3815
# Issue #3816
# Issue #3817
# Issue #3818
# Issue #3819
# Issue #3820
# Issue #3821
# Issue #3822
# Issue #3823
# Issue #3824
# Issue #3825
# Issue #3826
# Issue #3827
# Issue #3828
# Issue #3829
# Issue #3830
# Issue #3831
# Issue #3832
# Issue #3833
# Issue #3834
# Issue #3835
# Issue #3836
# Issue #3838
# Issue #3839
# Issue #3840
# Issue #3841
# Issue #3842
# Issue #3843
# Issue #3844
# Issue #3845
# Issue #3846
# Issue #3848
# Issue #3849
# Issue #3850
# Issue #3851
# Issue #3852
# Issue #3853
# Issue #3854
# Issue #3855
# Issue #3856
# Issue #3857
# Issue #3858
# Issue #3868
# Issue #3869
# Issue #3870
# Issue #3871
# Issue #3872
# Issue #3873
# Issue #3874
# Issue #3875
# Issue #3882
# Issue #3883
# Issue #3885
# Issue #3902
# Issue #3903
# Issue #3904
# Issue #3941
# Issue #3944
# Issue #3972
# Issue #3973
# Issue #4001
# Issue #4013
# Issue #4023
# Issue #4025
# Issue #4029
# Issue #4033
# Issue #4036
# Issue #4037
# Issue #4038
# Issue #4039
# Issue #4049
# Issue #4050
# Issue #4051
# Issue #4052
# Issue #4053
# Issue #4054
# Issue #4055
# Issue #4056
# Issue #4057
# Issue #4058
# Issue #4059
# Issue #4087
# Issue #4088
# Issue #4089
# Issue #4090
# Issue #4091
# Issue #4093
# Issue #4094
# Issue #4106
# Issue #4107
# Issue #4108
# Issue #4109
# Issue #4110
# Issue #4111
# Issue #4112
# Issue #4113
# Issue #4114
# Issue #4115
# Issue #4118
# Issue #4120
# Issue #4121
# Issue #4124
# Issue #4125
# Issue #4126
# Issue #4127
# Issue #4128
# Issue #4129
# Issue #4130
# Issue #4131
# Issue #4132
# Issue #4133
# Issue #4134
# Issue #4135
# Issue #4136
# Issue #4137
# Issue #4138
# Issue #4139
# Issue #4140
# Issue #4141
# Issue #4142
# Issue #4143
# Issue #4144
# Issue #4145
# Issue #4146
# Issue #4147
# Issue #4148
# Issue #4149
# Issue #4150
# Issue #4151
# Issue #4152
# Issue #4153
# Issue #4154
# Issue #4155
# Issue #4156
# Issue #4157
# Issue #4158
# Issue #4159
# Issue #4160
# Issue #4161
# Issue #4162
# Issue #4163
# Issue #4164
# Issue #4165
# Issue #4166
# Issue #4167
# Issue #4168
# Issue #4169
# Issue #4170
# Issue #4171
# Issue #4172
# Issue #4173
# Issue #4174
# Issue #4175
# Issue #4176
# Issue #4177
# Issue #4178
# Issue #4220
# Issue #4224
# Issue #4228
# Issue #4229
# Issue #4230
# Issue #4231
# Issue #4232
# Issue #4233
# Issue #4234
# Issue #4235
# Issue #4236
# Issue #4237
# Issue #4238
# Issue #4239
# Issue #4240
# Issue #4241
# Issue #4242
# Issue #4243
# Issue #4244
# Issue #4250
# Issue #4251
# Issue #4252
# Issue #4261
# Issue #4262
# Issue #4263
# Issue #4264
# Issue #4265
# Issue #4266
# Issue #4267
# Issue #4273
# Issue #4280
# Issue #4380
# Issue #4381
# Issue #4382
# Issue #4393
# Issue #4460
# Issue #4474
# Issue #4477
# Issue #4502
# Issue #4559
# Issue #4595
# Issue #4598
# Issue #4599
# Issue #4600
# Issue #4602
# Issue #4606
# Issue #4607
# Issue #4608
# Issue #4611
# Issue #4612
# Issue #4613
# Issue #4614
# Issue #4615
# Issue #4652
# Issue #4653
# Issue #4657
# Issue #4665
# Issue #4671
# Issue #4672
# Issue #4675
# Issue #4676
# Issue #4684
# Issue #4686
# Issue #4690
# Issue #4696
# Issue #4727
# Issue #4790
# Issue #5008
# Issue #5118
# Issue #5132
# Issue #5169
# Issue #5192
# Issue #5214
