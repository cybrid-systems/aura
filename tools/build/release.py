"""Reproducible build / SBOM / security commands (#5246).

The release-facing commands: dual-build bit-identity, SBOM emit and the
security posture summary. They only need the shared paths, colours and
process runner plus the toolchain helpers in core.
"""

from __future__ import annotations

import hashlib
import os
import shutil
import sys
from pathlib import Path

from tools.build.core import (
    ROOT,
    TOOLS,
    B,
    N,
    _build_jobs,
    _select_fast_linker,
    fail,
    ok,
    run,
)

REPRO_SOURCE_DATE_EPOCH = "1704067200"  # 2024-01-01T00:00:00Z

SBOM_SCRIPT = TOOLS / "gen_sbom.py"


def _repro_cmake_flags(build_dir: Path) -> tuple[str, str, str]:
    """Compiler/linker flags for bit-reproducible Release builds (#675).

    Maps both source and build trees so dual-dir or relocated builds do
    not embed absolute paths via __FILE__ / DWARF / module BMI paths.
    """
    src = str(ROOT.resolve())
    bld = str(build_dir.resolve())
    # file + debug + macro prefix maps: cover __FILE__, assert paths, DWARF
    # and C++20 module mapper strings that otherwise leak the build dir
    # (CI dual-dir verify failed with distinct sha256 for a vs b).
    flags = (
        f"-ffile-prefix-map={src}=. "
        f"-fdebug-prefix-map={src}=. "
        f"-fmacro-prefix-map={src}=. "
        f"-ffile-prefix-map={bld}=build "
        f"-fdebug-prefix-map={bld}=build "
        f"-fmacro-prefix-map={bld}=build "
        f"-frandom-seed=aura-repro-675 "
        f"-fno-ident "
        f"-g0"
    )
    ldflags = ["-Wl,--build-id=none"]
    # Prefer the same fast linker as cmd_build when available, so the
    # shipped Release binary matches the mold/lld CI path. Always pin
    # fuse-ld explicitly so dual builds cannot pick different linkers.
    fast_ld = _select_fast_linker()
    if fast_ld:
        ldflags.append(f"-fuse-ld={fast_ld}")
    return flags, flags, " ".join(ldflags)


def _repro_env() -> dict[str, str]:
    """Stable env for reproducible configure/build."""
    env = {
        **os.environ,
        "SOURCE_DATE_EPOCH": os.environ.get("SOURCE_DATE_EPOCH", REPRO_SOURCE_DATE_EPOCH),
        "CCACHE_DISABLE": "1",
        "AURA_BUILD_TYPE": "Release",
        # Locale / timezone can leak into asctime-style strings and sort order.
        "LC_ALL": "C",
        "TZ": "UTC",
    }
    return env


def _repro_configure_and_build(build_dir: Path, *, label: str = "repro", jobs: int | None = None) -> int:
    """Configure + link `aura` under SOURCE_DATE_EPOCH / prefix-map flags.

    Honors AURA_LINK_JOBS (same as cmd_build) so CI can serialize link and
    avoid the arena.ixx.o rebuild deadlock noted in #2636.
    """
    build_dir.mkdir(parents=True, exist_ok=True)
    nproc = jobs if (jobs is not None and jobs > 0) else _build_jobs()
    cflags, cxxflags, ldflags = _repro_cmake_flags(build_dir)
    # Issue #2636: explicit compiler paths — /usr/bin/c++ can be a dangling
    # symlink on some local dev boxes; CMake auto-detect then fails.
    c_compiler = shutil.which("gcc") or shutil.which("cc") or "gcc"
    cxx_compiler = shutil.which("g++") or shutil.which("c++") or "g++"
    env = _repro_env()
    # Deterministic static archives (lib@cmake_cxx_std.a etc.): 'D' forces
    # zero UIDs/GIDs/timestamps so two sequential ar runs match.
    ar_create = "<CMAKE_AR> qcD <TARGET> <LINK_FLAGS> <OBJECTS>"
    ar_finish = "<CMAKE_RANLIB> -D <TARGET>"
    cmake_args = [
        "cmake",
        "-B",
        str(build_dir),
        "-G",
        "Ninja",
        "-Wno-author",  # was -Wno-dev (CMake 4.x deprecated it)
        "-DCMAKE_BUILD_TYPE=Release",
        # Issue #5203: the repro preset emits CMake's native SPDX 3.0.1 for
        # the aura-targets export. This path configures without presets, so
        # carry the same knob or the release install has no SBOM document.
        "-DCMAKE_INSTALL_SBOM_FORMATS=spdx",
        f"-DCMAKE_C_COMPILER={c_compiler}",
        f"-DCMAKE_CXX_COMPILER={cxx_compiler}",
        f"-DCMAKE_C_FLAGS={cflags}",
        f"-DCMAKE_CXX_FLAGS={cxxflags}",
        f"-DCMAKE_EXE_LINKER_FLAGS={ldflags}",
        f"-DCMAKE_SHARED_LINKER_FLAGS={ldflags}",
        f"-DCMAKE_C_ARCHIVE_CREATE={ar_create}",
        f"-DCMAKE_CXX_ARCHIVE_CREATE={ar_create}",
        f"-DCMAKE_C_ARCHIVE_FINISH={ar_finish}",
        f"-DCMAKE_CXX_ARCHIVE_FINISH={ar_finish}",
        # CMakeLists.txt sets CMAKE_BUILD_RPATH=${CMAKE_BINARY_DIR}, which embeds
        # the absolute build directory into DT_RUNPATH and made build_repro_a vs
        # build_repro_b differ by 1 byte. Use $ORIGIN only so dual-dir builds are
        # bit-identical and the shipped binary leaks no build path.
        "-DCMAKE_BUILD_WITH_INSTALL_RPATH=ON",
        "-DCMAKE_INSTALL_RPATH=$ORIGIN",
    ]
    link_jobs = os.environ.get("AURA_LINK_JOBS", "").strip()
    if link_jobs.isdigit() and int(link_jobs) > 0:
        cmake_args.append(f"-DAURA_LINK_JOBS={link_jobs}")
    r = run(cmake_args, cwd=ROOT, env=env)
    if r != 0:
        return r
    r = run(
        ["cmake", "--build", str(build_dir), "--target", "aura", "-j", str(nproc)],
        cwd=ROOT,
        env=env,
    )
    if r != 0:
        fail(f"{label} build failed → {build_dir}")
        return r
    aura = build_dir / "aura"
    if not aura.is_file():
        fail(f"{label}: missing binary {aura}")
        return 1
    h = hashlib.sha256(aura.read_bytes()).hexdigest()
    ok(f"{label} build OK → {aura}  sha256={h[:16]}…")
    return 0


def cmd_repro():
    """Reproducible Release build (#675).

    Default: one SOURCE_DATE_EPOCH Release build of `aura` in build_repro/.

    `--verify`: dual-build bit-identity check (Issue #675 / CI job
    `reproducible-build`). Runs two clean builds in distinct directories
    (`build_repro_a/` and `build_repro_b/`), in parallel when >=2 jobs are
    available, and requires their outputs to be bit-identical (proving both
    determinism and build-path independence).
    """
    verify = "--verify" in sys.argv[2:]
    global BUILD, AURA, TEST_BIN

    if verify:
        dir_a = ROOT / "build_repro_a"
        dir_b = ROOT / "build_repro_b"
        build_dir = ROOT / "build_repro"
        for tree in (dir_a, dir_b, build_dir):
            if tree.exists():
                shutil.rmtree(tree)

        # Split the machine's total _build_jobs() budget across both parallel
        # repro builds so dual Release GCC compiles do not exceed RAM and OOM
        # (exit 137) on 16 GiB CI runners.
        total_jobs = _build_jobs()
        if total_jobs >= 2:
            per_build = total_jobs // 2
            print(f"{B}═══ Reproducible build verify (dual parallel, jobs={per_build}x2 / total={total_jobs}) ═══{N}")
            from concurrent.futures import ThreadPoolExecutor

            with ThreadPoolExecutor(max_workers=2) as pool:
                fut_a = pool.submit(_repro_configure_and_build, dir_a, label="repro-a", jobs=per_build)
                fut_b = pool.submit(_repro_configure_and_build, dir_b, label="repro-b", jobs=per_build)
                ra = fut_a.result()
                rb = fut_b.result()
        else:
            print(f"{B}═══ Reproducible build verify (dual sequential, jobs={total_jobs}) ═══{N}")
            ra = _repro_configure_and_build(dir_a, label="repro-a", jobs=total_jobs)
            rb = 0 if ra != 0 else _repro_configure_and_build(dir_b, label="repro-b", jobs=total_jobs)
        if ra != 0:
            return ra
        if rb != 0:
            return rb
        bin_a = dir_a / "aura"
        bin_b = dir_b / "aura"
        ha = hashlib.sha256(bin_a.read_bytes()).hexdigest()
        hb = hashlib.sha256(bin_b.read_bytes()).hexdigest()
        if ha != hb:
            fail(f"dual-dir repro binaries differ\n  a={ha} ({bin_a})\n  b={hb} ({bin_b})")
            return 1
        ok(f"repro verify OK — dual-dir builds match sha256={ha[:16]}…")
        if build_dir.exists():
            shutil.rmtree(build_dir)
        shutil.move(str(dir_a), str(build_dir))
        shutil.rmtree(dir_b, ignore_errors=True)
        BUILD = build_dir
        AURA = build_dir / "aura"
        TEST_BIN = AURA
        return 0

    print(f"{B}═══ Reproducible build ═══{N}")
    BUILD = ROOT / "build_repro"
    AURA = BUILD / "aura"
    TEST_BIN = BUILD / "aura"
    return _repro_configure_and_build(BUILD, label="repro")


def cmd_sbom():
    """Generate CycloneDX SBOM (Issue #675)."""
    print(f"{B}═══ SBOM ═══{N}")
    if not SBOM_SCRIPT.exists():
        fail(f"missing {SBOM_SCRIPT}")
        return 1
    version = os.environ.get("AURA_VERSION", "dev")
    output = ROOT / "dist" / "aura-sbom.json"
    i = 2
    while i < len(sys.argv):
        a = sys.argv[i]
        if a.startswith("--version="):
            version = a.split("=", 1)[1]
        elif a == "--version" and i + 1 < len(sys.argv):
            version = sys.argv[i + 1]
            i += 1
        elif a.startswith("--output="):
            output = ROOT / a.split("=", 1)[1]
        i += 1
    r = run(
        [sys.executable, str(SBOM_SCRIPT), "--version", version, "--output", str(output)],
        cwd=ROOT,
    )
    if r == 0:
        ok(f"SBOM → {output}")
    else:
        fail("SBOM generation failed")
    return r


def cmd_security():
    """Filesystem / dependency vulnerability scan (Issue #675) removed per
    Anqi 2026-07-19 directive (scripts/security_scan.sh deleted). The
    security-scan entry point is dropped; deeper safety comes from the
    ASan / UBSan / TSan sanitizer matrix in build.py + CI."""


# ═══════════════════════════════════════════════════════════════
# LLM Benchmark
# ═══════════════════════════════════════════════════════════════


# ═══════════════════════════════════════════════════════════════
# Main
# ═══════════════════════════════════════════════════════════════
