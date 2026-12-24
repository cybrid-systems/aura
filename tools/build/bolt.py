"""LLVM BOLT post-link layout optimisation (#6177)."""

from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
PGO_DIR = ROOT / ".aura-pgo"
BOLT_FLAGS = [
    "--reorder-blocks=ext-tsp",
    "--reorder-functions=hfsort",
    "--split-functions",
    "--split-eh",
    "--icf=1",
]


def find_llvm_bolt() -> str | None:
    for name in ("llvm-bolt", "llvm-bolt-23", "llvm-bolt-20", "llvm-bolt-19"):
        found = shutil.which(name)
        if found:
            return found
    return None


def _bolt_argv(tool: str, binary: Path, output: Path, profile: Path | None) -> list[str]:
    cmd = [tool, str(binary), "-o", str(output), *BOLT_FLAGS]
    if profile is not None and profile.exists():
        cmd.append(f"-data={profile}")
    return cmd


def bolt_command(binary: Path, output: Path, profile: Path | None = None) -> list[str] | None:
    bolt = find_llvm_bolt()
    if bolt is None:
        return None
    return _bolt_argv(bolt, binary, output, profile)


def run_bolt(binary: Path, output: Path, profile: Path | None = None) -> int:
    if not binary.exists():
        print(f"bolts: binary not found: {binary}")
        return 1
    cmd = bolt_command(binary, output, profile)
    if cmd is None:
        print("bolts: llvm-bolt not found on PATH")
        return 1
    output.parent.mkdir(parents=True, exist_ok=True)
    result = subprocess.run(cmd, capture_output=True, text=True, timeout=900)
    if result.returncode != 0:
        print(result.stderr[-1600:])
        print("bolts: BOLT failed (link the binary with -Wl,--emit-relocs for function reordering)")
        return result.returncode
    if not output.exists():
        print(f"bolts: BOLT produced no output at {output}")
        return 1
    print(f"bolts: wrote {output} ({output.stat().st_size} bytes)")
    return 0


def self_test() -> int:
    """Compile a tiny binary, optimize it with BOLT, and verify its output."""
    bolt = find_llvm_bolt()
    compiler = shutil.which("clang++") or shutil.which("clang")
    if bolt is None or compiler is None:
        print("BOLT self-test skipped (llvm-bolt or clang not installed)")
        return 0
    with tempfile.TemporaryDirectory(prefix="aura-bolt-self-") as td:
        source = Path(td) / "tiny.cpp"
        binary = Path(td) / "tiny"
        optimized = Path(td) / "tiny.bolt"
        source.write_text(
            "#include <cstdio>\n"
            "volatile int sink = 0;\n"
            "int f(int x) { return x * 3 + 1; }\n"
            "int main() { for (int i = 0; i < 1000; ++i) sink += f(i);"
            ' std::printf("%d\\n", sink); }\n',
            encoding="utf-8",
        )
        build = subprocess.run(
            [compiler, "-O2", "-g", "-Wl,--emit-relocs", str(source), "-o", str(binary)],
            capture_output=True,
            text=True,
            timeout=120,
        )
        if build.returncode != 0:
            print(build.stderr[-800:])
            return build.returncode
        before = subprocess.run([str(binary)], capture_output=True, text=True, timeout=30)
        cmd = [bolt, str(binary), "-o", str(optimized), *BOLT_FLAGS]
        result = subprocess.run(cmd, capture_output=True, text=True, timeout=180)
        if result.returncode != 0:
            print(result.stderr[-1200:])
            return result.returncode
        after = subprocess.run([str(optimized)], capture_output=True, text=True, timeout=30)
        if before.returncode != 0 or after.returncode != 0 or before.stdout != after.stdout:
            print("bolts: self-test output mismatch")
            return 1
    print("bolts: self-test passed (LLVM BOLT optimized and ran a test binary)")
    return 0


def cmd_pgo_bolt() -> int:
    """Post-link optimize the Aura binary with LLVM BOLT."""
    args = sys.argv[2:]
    binary = Path(os.environ.get("AURA_BIN", str(ROOT / "build" / "aura")))
    output = PGO_DIR / "aura.bolt"
    profile: Path | None = None
    dry_run = False
    index = 0
    while index < len(args):
        arg = args[index]
        if arg == "--self-test":
            return self_test()
        if arg == "--dry-run":
            dry_run = True
            index += 1
        elif arg in ("--binary", "--output", "--profile") and index + 1 < len(args):
            value = args[index + 1]
            if arg == "--binary":
                binary = Path(value)
            elif arg == "--output":
                output = Path(value)
            else:
                profile = Path(value)
            index += 2
        elif arg.startswith("--binary="):
            binary = Path(arg.split("=", 1)[1])
            index += 1
        elif arg.startswith("--output="):
            output = Path(arg.split("=", 1)[1])
            index += 1
        elif arg.startswith("--profile="):
            profile = Path(arg.split("=", 1)[1])
            index += 1
        else:
            index += 1
    if profile is None:
        for candidate in (PGO_DIR / "perf.data", PGO_DIR / "aura.fdata"):
            if candidate.exists():
                profile = candidate
                break
    if dry_run:
        tool = find_llvm_bolt() or "llvm-bolt"
        print(" ".join(_bolt_argv(tool, binary, output, profile)))
        return 0
    cmd = bolt_command(binary, output, profile)
    if cmd is None:
        print("bolts: llvm-bolt not found on PATH")
        return 1
    return run_bolt(binary, output, profile)
