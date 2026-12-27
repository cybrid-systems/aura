#!/usr/bin/env python3
"""Safe cross-run reuse of the ubsan-smoke Ninja build directory.

ccache cannot cache GCC compilations that pass -fmodules-ts, and almost every
Aura C++ translation unit is a module TU. Restoring build_ubsan lets Ninja
rebuild only what changed, including module BMIs, because the objects, depfiles,
dyndep files and BMI files are restored together.

actions/checkout refreshes source mtimes, so a restored tree would otherwise
look older than every source and rebuild from scratch. This helper records a
content manifest after a successful build. On the next run it sets unchanged
inputs back to a fixed old mtime and leaves changed or new inputs at the
checkout mtime. Ninja then uses its normal dependency graph, including module
dyndep, so changed interfaces still rebuild their dependents.

A restored tree is discarded when the recorded source path differs or a BMI
symlink is dangling. That falls back to a cold build instead of linking a
mismatched module cache.

Each ubsan-compile lane builds only its own targets, so a tree saved by one
lane can hold stale BMIs for targets only the other lane builds, while its
manifest already records the newer sources. prepare would then mark those
sources unchanged and Ninja would import the stale BMI. record therefore
stamps the lane (AURA_UBSAN_LANE) into the tree, and prepare discards a tree
stamped by a different lane or carrying no stamp.
"""

from __future__ import annotations

import argparse
import hashlib
import os
import shutil
import sys
from pathlib import Path

MANIFEST_NAME = ".aura-ci-source-manifest"
LANE_NAME = ".aura-ci-ubsan-lane"
OLD_MTIME = 1577836800  # 2020-01-01 UTC
SKIP_DIR_NAMES = {".git"}


def repo_root() -> Path:
    return Path(__file__).resolve().parents[2]


def build_dir(root: Path) -> Path:
    return root / "build_ubsan"


def iter_source_files(root: Path):
    for dirpath, dirnames, filenames in os.walk(root):
        # Only top-level build* directories are CMake outputs. tools/build is source.
        if Path(dirpath).resolve() == root.resolve():
            dirnames[:] = [name for name in dirnames if name not in SKIP_DIR_NAMES and not name.startswith("build")]
        else:
            dirnames[:] = [name for name in dirnames if name not in SKIP_DIR_NAMES]
        for name in filenames:
            path = Path(dirpath) / name
            if path.is_symlink() or not path.is_file():
                continue
            yield path


def file_hash(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def current_lane() -> str:
    return os.environ.get("AURA_UBSAN_LANE", "").strip()


def write_manifest(root: Path) -> None:
    bdir = build_dir(root)
    if not bdir.is_dir():
        raise SystemExit(f"missing {bdir}")
    lines = []
    for path in iter_source_files(root):
        rel = path.relative_to(root).as_posix()
        lines.append(f"{file_hash(path)}  {rel}")
    lines.sort()
    target = bdir / MANIFEST_NAME
    tmp = bdir / f"{MANIFEST_NAME}.tmp"
    tmp.write_text("\n".join(lines) + "\n", encoding="utf-8")
    tmp.replace(target)
    print(f"recorded {len(lines)} source hashes in {target}")
    lane = current_lane()
    if lane:
        (bdir / LANE_NAME).write_text(lane + chr(10), encoding="utf-8")
        print(f"recorded ubsan lane {lane}")


def cache_is_usable(root: Path) -> bool:
    bdir = build_dir(root)
    cache = bdir / "CMakeCache.txt"
    if not cache.is_file():
        return False
    home = None
    for line in cache.read_text(encoding="utf-8", errors="replace").splitlines():
        if line.startswith("CMAKE_HOME_DIRECTORY:"):
            home = line.split("=", 1)[1].strip()
            break
    if home is None or Path(home).resolve() != root.resolve():
        print(f"discarding restored build: source path {home!r} != {root}")
        return False
    for dirpath, _dirnames, filenames in os.walk(bdir):
        for name in filenames:
            path = Path(dirpath) / name
            if path.is_symlink() and not path.exists():
                print(f"discarding restored build: dangling symlink {path}")
                return False
    return True


def prepare(root: Path) -> None:
    bdir = build_dir(root)
    manifest_path = bdir / MANIFEST_NAME
    if not bdir.exists():
        print("no restored build_ubsan; cold build")
        return
    if not manifest_path.is_file() or not cache_is_usable(root):
        print("restored build_ubsan is unusable; removing it for a cold build")
        shutil.rmtree(bdir)
        return
    lane = current_lane()
    if lane:
        lane_path = bdir / LANE_NAME
        saved = lane_path.read_text(encoding="utf-8").strip() if lane_path.is_file() else ""
        if saved != lane:
            print(
                f"restored build_ubsan was saved by lane {saved or '<unknown>'!r}, "
                f"not {lane!r}; removing it for a cold build"
            )
            shutil.rmtree(bdir)
            return

    manifest: dict[str, str] = {}
    for line in manifest_path.read_text(encoding="utf-8").splitlines():
        if not line.strip():
            continue
        digest, rel = line.split("  ", 1)
        manifest[rel] = digest

    unchanged = 0
    changed = 0
    for path in iter_source_files(root):
        rel = path.relative_to(root).as_posix()
        if manifest.get(rel) == file_hash(path):
            os.utime(path, (OLD_MTIME, OLD_MTIME))
            unchanged += 1
        else:
            changed += 1
    print(
        f"normalized mtimes: {unchanged} unchanged inputs set to 2020-01-01, "
        f"{changed} changed or new inputs left at checkout time"
    )


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("action", choices=("prepare", "record"))
    args = parser.parse_args()
    root = repo_root()
    if args.action == "prepare":
        prepare(root)
    else:
        write_manifest(root)
    return 0


if __name__ == "__main__":
    sys.exit(main())
