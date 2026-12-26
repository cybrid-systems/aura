#!/usr/bin/env python3
"""Pack/restore shared issue-farm libraries so shards skip rebuilding them.

Producer builds aura_test_objects (+ aura_jit_test_objects and their SHARED
deps), packs the outputs, and uploads the archive. Each shard configures with
the same flags, restores the archive into build/, ages unchanged sources so
Ninja treats the restored objects as fresh, then compiles only its slice.

Same mtime idea as ubsan_build_cache.py: checkout refreshes source timestamps,
so without aging, Ninja would rebuild the restored tree from scratch.

cmake/aura_module_launcher.sh links per-target .gcm files to the absolute path
$BUILD_DIR/module_cache/<producer>/<name>.gcm. Absolute links only resolve at
the producer's path, and Python 3.14 extracts with the "data" filter, which
rejects them (tarfile.AbsoluteLinkError). Pack stores such links relative to
the link's own directory; restore does the same for archives packed earlier,
then checks that every restored link resolves.
"""

from __future__ import annotations

import argparse
import os
import posixpath
import tarfile
from pathlib import Path

OLD_MTIME = 1577836800  # 2020-01-01 UTC
ARCHIVE_NAME = "issue-farm-objects.tar"
STAMP_NAME = ".aura-issue-objects-stamp"
# Exact st_mtime_ns of every packed file. tar pax mtimes are decimal floats,
# and Python stores them as doubles, which only resolve ~0.25 us around the
# current epoch. Ninja treats a gcc-deps entry as stale when the output is
# even 1 ns newer than the mtime recorded in .ninja_deps, so a rounded-up
# restore would rescan and rebuild restored objects.
MTIMES_NAME = ".aura-issue-objects-mtimes"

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
    # Ninja's gcc-style deps log. Without it every restored object that uses
    # `deps = gcc` has missing deps, so Ninja rescans and rebuilds it. Worse,
    # a later dyndep load (the chaos gate builds
    # test_chaos_mutate_steal_gc_mailbox after the shard) revisits those
    # edges and Ninja 1.13 aborts with
    # "Assertion `edge && !edge->outputs_ready()' failed"
    # (ninja-build/ninja issue about missing deps + dyndep revisit).
    ".ninja_deps",
)

# CMake 4.5 module BMI files live outside the producer .dir trees, in
# CMakeFiles/<producer>@synth_<n>.dir (imported modules such as aura modules)
# and CMakeFiles/@cmake_cxx_std@synth_<n>.dir (`import std`). Restored dyndep
# files name these .bmi files as inputs, so leaving them out makes every
# consumer rebuild them and then rebuild itself. Pack whichever exist.
SYNTH_DIR_GLOB = "CMakeFiles/*@synth_*.dir"


def repo_root() -> Path:
    return Path(__file__).resolve().parents[2]


def build_dir(root: Path) -> Path:
    return root / "build"


def _inside(rel: str) -> bool:
    """True when a build-relative POSIX path stays within the build dir."""
    norm = posixpath.normpath(rel)
    return norm != ".." and not norm.startswith("../") and not posixpath.isabs(norm)


def _check_link_stays_inside(member: tarfile.TarInfo) -> None:
    target = member.linkname if member.islnk() else posixpath.join(posixpath.dirname(member.name), member.linkname)
    if not _inside(target):
        raise SystemExit(f"{member.name}: link target {member.linkname!r} escapes the build dir")


def _relative_linkname(member: tarfile.TarInfo, build_rel_target: str) -> str:
    if member.islnk():
        # Hard-link targets are archive member names, relative to the root.
        return build_rel_target
    return posixpath.relpath(build_rel_target, posixpath.dirname(member.name) or ".")


def _relativize_links_for_pack(bdir: Path, members: list[tarfile.TarInfo]) -> None:
    root = bdir.resolve()
    packed = {m.name.rstrip("/") for m in members}
    for m in members:
        if not (m.issym() or m.islnk()):
            continue
        if os.path.isabs(m.linkname):
            target = Path(os.path.normpath(m.linkname))
            try:
                rel = target.relative_to(root).as_posix()
            except ValueError:
                try:
                    rel = target.resolve().relative_to(root).as_posix()
                except (ValueError, OSError):
                    raise SystemExit(f"{m.name}: absolute link to {m.linkname!r} points outside {root}") from None
            if rel not in packed:
                raise SystemExit(f"{m.name}: link target {m.linkname!r} is not packed")
            m.linkname = _relative_linkname(m, rel)
        _check_link_stays_inside(m)


def _relativize_links_for_restore(members: list[tarfile.TarInfo]) -> None:
    packed = {m.name.rstrip("/") for m in members}
    for m in members:
        if not (m.issym() or m.islnk()):
            continue
        if os.path.isabs(m.linkname):
            parts = posixpath.normpath(m.linkname).split("/")
            rel = None
            # Longest suffix first; the producer's build dir is the path
            # component right before the build-relative target.
            for i in range(len(parts) - 1, 0, -1):
                suffix = "/".join(parts[i:])
                if parts[i - 1] == "build" and suffix in packed:
                    rel = suffix
                    break
            if rel is None:
                raise SystemExit(f"{m.name}: absolute link to {m.linkname!r} does not point into the packed build dir")
            m.linkname = _relative_linkname(m, rel)
        _check_link_stays_inside(m)


def _extract(tar: tarfile.TarFile, bdir: Path, members: list[tarfile.TarInfo]) -> None:
    # Python 3.12+ adds filter=. "data" keeps rejecting path traversal, device
    # nodes and links that escape the destination. Older interpreters have no
    # filter argument.
    try:
        tar.extractall(bdir, members=members, filter="data")
    except TypeError:
        tar.extractall(bdir, members=members)


def _verify_restored_links(bdir: Path, members: list[tarfile.TarInfo]) -> None:
    dangling = [
        f"{m.name} -> {m.linkname}" for m in members if (m.issym() or m.islnk()) and not (bdir / m.name).exists()
    ]
    if dangling:
        raise SystemExit("restored links do not resolve:\n  " + "\n  ".join(dangling))


def pack(root: Path, dest: Path) -> None:
    bdir = build_dir(root)
    if not (bdir / "libaura_test_objects.so").is_file():
        raise SystemExit(f"missing {bdir / 'libaura_test_objects.so'}; build aura_test_objects first")
    dest.parent.mkdir(parents=True, exist_ok=True)
    if dest.exists():
        dest.unlink()
    entries: list[tuple[Path, str]] = []
    for rel in PACK_PATHS:
        path = bdir / rel
        if not path.exists():
            # aura_jit_test_objects is optional when LLVM is off; .ninja_deps
            # is absent when no edge uses deps = gcc.
            if rel in {"libaura_jit_test_objects.so", "CMakeFiles/aura_jit_test_objects.dir", ".ninja_deps"}:
                continue
            raise SystemExit(f"missing required pack path {path}")
        if rel == ".ninja_deps" and not path.is_file():
            continue
        entries.append((path, rel))
        if path.is_dir() and not path.is_symlink():
            for child in sorted(path.rglob("*")):
                entries.append((child, child.relative_to(bdir).as_posix()))
    for path in sorted(bdir.glob(SYNTH_DIR_GLOB)):
        if not path.is_dir() or path.is_symlink():
            continue
        entries.append((path, path.relative_to(bdir).as_posix()))
        for child in sorted(path.rglob("*")):
            entries.append((child, child.relative_to(bdir).as_posix()))
    with tarfile.open(dest, "w") as tar:
        members: list[tuple[Path, tarfile.TarInfo]] = []
        for path, arc in entries:
            members.append((path, tar.gettarinfo(path, arcname=arc)))
        _relativize_links_for_pack(bdir, [info for _, info in members])
        for path, info in members:
            if info.isreg():
                with open(path, "rb") as fh:
                    tar.addfile(info, fh)
            else:
                tar.addfile(info)
        lines = []
        for path, info in members:
            if info.isreg() or info.issym():
                ns = os.stat(path, follow_symlinks=False).st_mtime_ns
                lines.append(f"{ns} {info.name}")
        mtimes = ("\n".join(lines) + "\n").encode()
        info = tarfile.TarInfo(MTIMES_NAME)
        info.size = len(mtimes)
        tar.addfile(info, fileobj=__import__("io").BytesIO(mtimes))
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
        members = tar.getmembers()
        _relativize_links_for_restore(members)
        _extract(tar, bdir, members)
    stamp = bdir / STAMP_NAME
    if not stamp.is_file():
        raise SystemExit(f"restore missing stamp {stamp}")
    _verify_restored_links(bdir, members)
    _restore_exact_mtimes(bdir)
    links = sum(1 for m in members if m.issym() or m.islnk())
    print(f"restored issue-farm objects into {bdir} ({links} links, all resolve)", flush=True)


def _restore_exact_mtimes(bdir: Path) -> None:
    """Reapply nanosecond mtimes recorded at pack time, if the archive has them."""
    manifest = bdir / MTIMES_NAME
    if not manifest.is_file():
        return  # archive packed before exact mtimes were recorded
    fixed = 0
    for line in manifest.read_text().splitlines():
        ns_text, _, name = line.partition(" ")
        if not ns_text or not name or not _inside(name):
            raise SystemExit(f"bad mtime manifest line: {line!r}")
        target = bdir / name
        if not target.exists() and not target.is_symlink():
            continue
        os.utime(target, ns=(int(ns_text), int(ns_text)), follow_symlinks=False)
        fixed += 1
    print(f"restored exact mtimes for {fixed} files", flush=True)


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
