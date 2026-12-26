#!/usr/bin/env python3
"""Pack/restore shared issue-farm libraries so shards skip rebuilding them.

Producer builds aura_test_objects (+ aura_jit_test_objects and their SHARED
deps), packs the outputs, and uploads the archive. Each shard configures with
the same flags, restores the archive into build/, ages unchanged sources so
Ninja treats the restored objects as fresh, then compiles only its slice.

Same mtime idea as ubsan_build_cache.py: checkout refreshes source timestamps,
so without aging, Ninja would rebuild the restored tree from scratch.
"""

from __future__ import annotations

import argparse
import os
import shutil
import sys
import tarfile
from pathlib import Path

OLD_MTIME = 1577836800  # 2020-01-01 UTC
ARCHIVE_NAME = "issue-farm-objects.tar"
STAMP_NAME = ".aura-issue-objects-stamp"

# SHARED libs + their CMake object trees + module BMI cache the launcher keys
# by producer. Keep this list in sync with CMakeLists aura_test_objects graph.
PACK_PATHS = (
    "libaura_test_objects.so",
    "libaura_jit_test_objects.so",
    "libaura-reflect.so",
    "libaura_tl_arena.so",
    "CMakeFiles/aura_test_objects.dir",
    "CMakeFiles/aura_jit_test_objects.dir",
    "CMakeFiles/aura-reflect.dir",
    "CMakeFiles/aura_tl_arena.dir",
    "module_cache",
    ".ninja_log",
)


def repo_root() -> Path:
    return Path(__file__).resolve().parents[2]


def build_dir(root: Path) -> Path:
    return root / "build"


def pack(root: Path, dest: Path) -> None:
    bdir = build_dir(root)
    if not (bdir / "libaura_test_objects.so").is_file():
        raise SystemExit(f"missing {bdir / 'libaura_test_objects.so'}; build aura_test_objects first")
    dest.parent.mkdir(parents=True, exist_ok=True)
    if dest.exists():
        dest.unlink()
    with tarfile.open(dest, "w") as tar:
        for rel in PACK_PATHS:
            path = bdir / rel
            if not path.exists():
                # aura_jit_test_objects is optional when LLVM is off.
                if rel in {"libaura_jit_test_objects.so", "CMakeFiles/aura_jit_test_objects.dir"}:
                    continue
                raise SystemExit(f"missing required pack path {path}")
            tar.add(path, arcname=rel)
        stamp = STAMP_NAME
        info = tarfile.TarInfo(stamp)
        payload = b"issue-farm-objects-v1\n"
        info.size = len(payload)
        tar.addfile(info, fileobj=__import__("io").BytesIO(payload))
    print(f"packed {dest} ({dest.stat().st_size} bytes)", flush=True)


def restore(root: Path, archive: Path) -> None:
    bdir = build_dir(root)
    if not archive.is_file():
        raise SystemExit(f"missing archive {archive}")
    bdir.mkdir(parents=True, exist_ok=True)
    with tarfile.open(archive, "r") as tar:
        # Python 3.12+ adds filter=; keep compatible extract.
        tar.extractall(bdir)
    stamp = bdir / STAMP_NAME
    if not stamp.is_file():
        raise SystemExit(f"restore missing stamp {stamp}")
    print(f"restored issue-farm objects into {bdir}", flush=True)


def age_sources(root: Path) -> None:
    """Make checkout sources older than restored objects so Ninja keeps them."""
    skipped = 0
    aged = 0
    for dirpath, dirnames, filenames in os.walk(root):
        rel_dir = Path(dirpath).relative_to(root)
        top = rel_dir.parts[0] if rel_dir.parts else ""
        if top.startswith("build") or top in {".git"}:
            dirnames[:] = []
            continue
        if top == "tools" and len(rel_dir.parts) > 1 and rel_dir.parts[1] == "build":
            pass  # tools/build is source
        for name in filenames:
            path = Path(dirpath) / name
            if path.is_symlink() or not path.is_file():
                skipped += 1
                continue
            os.utime(path, (OLD_MTIME, OLD_MTIME), follow_symlinks=False)
            aged += 1
    print(f"aged {aged} source files to mtime {OLD_MTIME} (skipped {skipped})", flush=True)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("pack", "restore", "prepare"))
    parser.add_argument("--archive", type=Path, default=None)
    parser.add_argument("--root", type=Path, default=None)
    args = parser.parse_args()
    root = (args.root or repo_root()).resolve()
    archive = (args.archive or (root / ARCHIVE_NAME)).resolve()
    if args.action == "pack":
        pack(root, archive)
    elif args.action == "restore":
        restore(root, archive)
        age_sources(root)
    else:  # prepare: age only (archive already extracted by actions/download)
        if not (build_dir(root) / STAMP_NAME).is_file():
            raise SystemExit("prepare: missing restored stamp; download/restore first")
        age_sources(root)


if __name__ == "__main__":
    main()
