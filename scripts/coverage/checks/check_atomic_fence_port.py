#!/usr/bin/env python3
"""Issue #6353 / #2931: every fence must go through aura::util::thread_fence.

GCC 16 / libstdc++ 16 rejects std::atomic_thread_fence under
-fsanitize=thread (-Werror=tsan), so production code may not call it
directly. Only the port implementation (src/core/atomic_fence_port.h) is
allowed to name it.
"""

from __future__ import annotations

import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
ALLOWED = {"src/core/atomic_fence_port.h"}
TEXT_SUFFIXES = {
    ".h",
    ".hh",
    ".hpp",
    ".hxx",
    ".c",
    ".cc",
    ".cpp",
    ".cxx",
    ".inc",
    ".ixx",
    ".cppm",
    ".inl",
}


def find_violations(root: Path) -> list[str]:
    src = root / "src"
    violations: list[str] = []
    if not src.is_dir():
        return violations
    for path in sorted(src.rglob("*")):
        if not path.is_file() or path.suffix not in TEXT_SUFFIXES:
            continue
        rel = path.relative_to(root).as_posix()
        if rel in ALLOWED:
            continue
        try:
            text = path.read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        for lineno, line in enumerate(text.splitlines(), 1):
            code = line.split("//", 1)[0]
            if "std::atomic_thread_fence" in code:
                violations.append(f"{rel}:{lineno}: directly calls std::atomic_thread_fence")
    return violations


def self_test() -> list[str]:
    fails: list[str] = []
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        (root / "src" / "core").mkdir(parents=True)
        (root / "src" / "core" / "atomic_fence_port.h").write_text(
            "std::atomic_thread_fence(std::memory_order_seq_cst);\n", encoding="utf-8"
        )
        if find_violations(root):
            fails.append("self-test: allowed port path was flagged")
        (root / "src" / "bad.cpp").write_text(
            "void f() { std::atomic_thread_fence(std::memory_order_acquire); }\n",
            encoding="utf-8",
        )
        v = find_violations(root)
        if not any("src/bad.cpp:1" in item for item in v):
            fails.append("self-test: direct call in src/ was not rejected")
    return fails


def main() -> int:
    fails = self_test()
    violations = find_violations(ROOT)
    fails.extend(violations)
    if fails:
        print("FAIL atomic fence port:", file=sys.stderr)
        for item in fails:
            print(f"  {item}", file=sys.stderr)
        return 1
    print("OK: all fences go through aura::util::thread_fence")
    return 0


if __name__ == "__main__":
    sys.exit(main())
