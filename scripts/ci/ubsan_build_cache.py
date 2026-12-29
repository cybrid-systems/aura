#!/usr/bin/env python3
"""Safe cross-run reuse of CI Ninja build directories (ubsan + critical-path jobs).

ccache cannot cache GCC compilations that pass -fmodules-ts, and almost every
Aura C++ translation unit is a module TU. Restoring the Ninja build directory
lets Ninja rebuild only what changed, including module BMIs, because the
objects, depfiles, dyndep files and BMI files are restored together.

actions/checkout refreshes source mtimes, so a restored tree would otherwise
look older than every source and rebuild from scratch. This helper records a
content manifest after a successful build. On the next run it sets unchanged
inputs back to a fixed old mtime and leaves changed or new inputs at the
checkout mtime. Ninja then uses its normal dependency graph, including module
dyndep, so changed interfaces still rebuild their dependents.

A restored tree is discarded when the recorded source path differs, build.ninja
is missing, or a BMI symlink is dangling. That falls back to a cold build
instead of linking a mismatched module cache.

Each CI job/lane builds only its own targets, so a tree saved by one lane can
hold stale BMIs for targets only another lane builds, while its manifest
already records the newer sources. prepare would then mark those sources
unchanged and Ninja would import the stale BMI. record therefore stamps the
lane (--lane / AURA_BUILD_CACHE_LANE / AURA_UBSAN_LANE) into the tree, and
prepare discards a tree stamped by a different lane or carrying no stamp.

prune deletes superseded GitHub Actions caches matching a lane prefix so the
repository stays well within the 10 GiB Actions cache quota.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import sys
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path

MANIFEST_NAME = ".aura-ci-source-manifest"
LANE_NAME = ".aura-ci-build-lane"
LEGACY_LANE_NAME = ".aura-ci-ubsan-lane"
OLD_MTIME = 1577836800  # 2020-01-01 UTC
SKIP_DIR_NAMES = {".git", ".aura-compiler", ".issue-farm-objects", "dist"}


def repo_root() -> Path:
    return Path(__file__).resolve().parents[2]


def build_dir(root: Path, rel_dir: str = "build_ubsan") -> Path:
    return root / rel_dir


def iter_source_files(root: Path):
    for dirpath, dirnames, filenames in os.walk(root):
        # Only top-level build* directories are CMake outputs. tools/build is source.
        if Path(dirpath).resolve() == root.resolve():
            dirnames[:] = [name for name in dirnames if name not in SKIP_DIR_NAMES and not name.startswith("build")]
        else:
            dirnames[:] = [name for name in dirnames if name != ".git"]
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


def current_lane(cli_lane: str = "") -> str:
    if cli_lane.strip():
        return cli_lane.strip()
    return os.environ.get("AURA_BUILD_CACHE_LANE", "").strip() or os.environ.get("AURA_UBSAN_LANE", "").strip()


def write_manifest(root: Path, bdir: Path, lane: str) -> None:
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
    if lane:
        (bdir / LANE_NAME).write_text(lane + "\n", encoding="utf-8")
        if bdir.name == "build_ubsan":
            (bdir / LEGACY_LANE_NAME).write_text(lane + "\n", encoding="utf-8")
        print(f"recorded build cache lane {lane}")


def cache_is_usable(root: Path, bdir: Path) -> bool:
    cache = bdir / "CMakeCache.txt"
    ninja = bdir / "build.ninja"
    if not cache.is_file() or not ninja.is_file():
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


def read_saved_lane(bdir: Path) -> str:
    for name in (LANE_NAME, LEGACY_LANE_NAME):
        path = bdir / name
        if path.is_file():
            return path.read_text(encoding="utf-8").strip()
    return ""


def prepare(root: Path, bdir: Path, lane: str) -> None:
    manifest_path = bdir / MANIFEST_NAME
    if not bdir.exists():
        print(f"no restored {bdir.name}; cold build")
        return
    if not manifest_path.is_file() or not cache_is_usable(root, bdir):
        print(f"restored {bdir.name} is unusable; removing it for a cold build")
        shutil.rmtree(bdir)
        return
    if lane:
        saved = read_saved_lane(bdir)
        if saved != lane:
            print(
                f"restored {bdir.name} was saved by lane {saved or '<unknown>'!r}, "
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
        f"normalized mtimes ({bdir.name}, lane={lane or 'default'}): "
        f"{unchanged} unchanged inputs set to 2020-01-01, "
        f"{changed} changed or new inputs left at checkout time"
    )


def prune_caches(prefix: str, keep_key: str) -> None:
    token = os.environ.get("GITHUB_TOKEN", "").strip() or os.environ.get("GH_TOKEN", "").strip()
    repo = os.environ.get("GITHUB_REPOSITORY", "").strip()
    if not token or not repo or not prefix:
        print("skip cache prune: missing GITHUB_TOKEN, GITHUB_REPOSITORY, or prefix")
        return

    api_root = os.environ.get("GITHUB_API_URL", "https://api.github.com").rstrip("/")
    query = urllib.parse.urlencode({"key": prefix, "per_page": 100})
    url = f"{api_root}/repos/{repo}/actions/caches?{query}"
    headers = {
        "Accept": "application/vnd.github+json",
        "Authorization": f"Bearer {token}",
        "X-GitHub-Api-Version": "2022-11-28",
        "User-Agent": "aura-ci-build-cache",
    }

    try:
        req = urllib.request.Request(url, headers=headers, method="GET")
        with urllib.request.urlopen(req, timeout=30) as resp:
            payload = json.loads(resp.read().decode("utf-8"))
    except (urllib.error.URLError, OSError, json.JSONDecodeError) as exc:
        print(f"warning: failed to list Actions caches for {prefix!r}: {exc}")
        return

    matches = [c for c in payload.get("actions_caches", []) if str(c.get("key", "")).startswith(prefix)]
    if len(matches) <= 1:
        print(f"cache prune ({prefix}): {len(matches)} entry present, nothing to delete")
        return

    has_keep = bool(keep_key) and any(c.get("key") == keep_key for c in matches)
    if has_keep:
        to_delete = [c for c in matches if c.get("key") != keep_key]
    else:
        # Eventual consistency: keep the newest entry until keep_key appears.
        ordered = sorted(matches, key=lambda c: str(c.get("created_at", "")), reverse=True)
        to_delete = ordered[1:]

    deleted = 0
    freed_bytes = 0
    for entry in to_delete:
        cid = entry.get("id")
        if cid is None:
            continue
        del_url = f"{api_root}/repos/{repo}/actions/caches/{cid}"
        try:
            del_req = urllib.request.Request(del_url, headers=headers, method="DELETE")
            with urllib.request.urlopen(del_req, timeout=30):
                deleted += 1
                freed_bytes += int(entry.get("size_in_bytes", 0))
        except (urllib.error.URLError, OSError) as exc:
            print(f"warning: failed to delete cache {cid} ({entry.get('key')}): {exc}")
    print(f"cache prune ({prefix}): deleted {deleted} stale entries ({freed_bytes / 1048576:.1f} MiB freed)")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("action", choices=("prepare", "record", "prune"))
    parser.add_argument("--build-dir", default="build_ubsan", help="Build directory relative to repo root")
    parser.add_argument("--lane", default="", help="Cache lane identifier")
    parser.add_argument("--prefix", default="", help="Cache key prefix to prune")
    parser.add_argument("--keep-key", default="", help="Exact cache key to retain when pruning")
    args = parser.parse_args()
    root = repo_root()
    if args.action == "prune":
        prune_caches(args.prefix, args.keep_key)
        return 0
    bdir = build_dir(root, args.build_dir)
    lane = current_lane(args.lane)
    if args.action == "prepare":
        prepare(root, bdir, lane)
    else:
        write_manifest(root, bdir, lane)
    return 0


if __name__ == "__main__":
    sys.exit(main())
