#!/usr/bin/env python3
"""Reference checker for a sparse package index.

The index layout, the canonical tree hash, and the ed25519 payload are
docs/pkg/index.md. This script does not publish and does not open a pull
request. Artifact URLs are file paths or one http(s) GET. A native sig, when
present, is ed25519 over the raw SHA-256 of those bytes.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import stat
import subprocess
import sys
import tarfile
import tempfile
import urllib.error
import urllib.request
from pathlib import Path

from cryptography.exceptions import InvalidSignature
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PublicKey

_NAME = re.compile(r"^[a-z0-9]+(-[a-z0-9]+)*$")
_COMMIT = re.compile(r"^[0-9a-f]{40}$")
_TREE = re.compile(r"^sha256:[0-9a-f]{64}$")
_SIG = re.compile(r"^ed25519:[0-9a-f]{128}$")
_KEY = re.compile(r"^ed25519:[0-9a-f]{64}$")
_SHA = re.compile(r"^[0-9a-f]{64}$")
_FIELDS = {
    "name",
    "vers",
    "git",
    "commit",
    "tree",
    "deps",
    "aura",
    "caps",
    "native",
    "sig",
    "yanked",
}
_CAPS = {"network", "io-read", "io-write", "exec", "ffi", "mutate", "self-evo"}


def fail(message: str) -> None:
    print(message, file=sys.stderr)
    raise SystemExit(1)


def index_rel(name: str) -> str:
    """Crates.io sparse path. aura-pg is au/ra/aura-pg."""
    if len(name) == 1:
        return f"1/{name}"
    if len(name) == 2:
        return f"2/{name}"
    if len(name) == 3:
        return f"3/{name[0]}/{name}"
    return f"{name[0:2]}/{name[2:4]}/{name}"


def canonical_bytes(payload: object) -> bytes:
    return json.dumps(payload, ensure_ascii=False, separators=(",", ":"), sort_keys=True).encode("utf-8")


def canonical_tree_hash(root: Path) -> str:
    """POSIX ustar, matching src/compiler/package_tree.hh."""
    files: list[tuple[str, Path]] = []
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames[:] = sorted(name for name in dirnames if name != ".git")
        for name in filenames:
            path = Path(dirpath) / name
            files.append((path.relative_to(root).as_posix(), path))
    files.sort()
    blob = bytearray()
    for rel, path in files:
        data = path.read_bytes()
        mode = 0o755 if stat.S_IMODE(path.stat().st_mode) & 0o111 else 0o644
        info = tarfile.TarInfo(name=rel)
        info.size = len(data)
        info.mtime = 0
        info.uid = 0
        info.gid = 0
        info.uname = ""
        info.gname = ""
        info.mode = mode
        info.type = tarfile.REGTYPE
        blob += info.tobuf(format=tarfile.USTAR_FORMAT, encoding="utf-8", errors="strict")
        blob += data
        if len(data) % 512:
            blob += b"\0" * (512 - (len(data) % 512))
    blob += b"\0" * 1024
    return "sha256:" + hashlib.sha256(blob).hexdigest()


def object_pairs(pairs: list[tuple[str, object]]) -> dict[str, object]:
    out: dict[str, object] = {}
    for key, value in pairs:
        if key in out:
            fail(f'error: duplicate json key "{key}"')
        out[key] = value
    return out


def parse_exact(text: str) -> tuple[int, int, int] | None:
    parts = text.split(".")
    if len(parts) != 3:
        return None
    numbers: list[int] = []
    for part in parts:
        if not part.isdigit() or (len(part) > 1 and part.startswith("0")):
            return None
        numbers.append(int(part))
    return numbers[0], numbers[1], numbers[2]


def parse_constraint(text: str) -> tuple[str, int, tuple[int, int, int]] | None:
    if text.startswith(">="):
        op, rest = ">=", text[2:]
    elif text.startswith("^"):
        op, rest = "^", text[1:]
    elif text.startswith("~"):
        op, rest = "~", text[1:]
    elif text.startswith("="):
        op, rest = "=", text[1:]
    else:
        return None
    parts = rest.split(".")
    if not 1 <= len(parts) <= 3:
        return None
    numbers: list[int] = []
    for part in parts:
        if not part.isdigit() or (len(part) > 1 and part.startswith("0")):
            return None
        numbers.append(int(part))
    components = len(numbers)
    major = numbers[0]
    minor = numbers[1] if components > 1 else 0
    patch = numbers[2] if components > 2 else 0
    return op, components, (major, minor, patch)


def satisfies(ver: tuple[int, int, int], constraint: tuple[str, int, tuple[int, int, int]]) -> bool:
    op, components, raw = constraint
    floor = (raw[0], raw[1], raw[2])
    if ver < floor:
        return False
    if op == ">=":
        return True
    if op == "=":
        return ver == floor
    if op == "~":
        upper = (floor[0] + 1, 0, 0) if components <= 1 else (floor[0], floor[1] + 1, 0)
    elif floor[0] > 0 or components <= 1:
        upper = (floor[0] + 1, 0, 0)
    elif floor[1] > 0 or components == 2:
        upper = (floor[0], floor[1] + 1, 0)
    else:
        upper = (floor[0], floor[1], floor[2] + 1)
    return ver < upper


def good_git(url: str) -> bool:
    if not url or any(char in url for char in " \t\r\n"):
        return False
    return url.startswith("git@") or "://" in url


def check_package(obj: object, rel: str) -> dict[str, object]:
    if not isinstance(obj, dict):
        fail("error: schema: index line must be an object")
    extra = set(obj) - _FIELDS
    if extra:
        fail("error: schema: unknown field")
    name = obj.get("name")
    if not isinstance(name, str) or _NAME.fullmatch(name) is None or name == "aura":
        fail("error: schema: name")
    if rel != index_rel(name) or Path(rel).name != name:
        fail(f"error: index path {rel}")
    vers = obj.get("vers")
    if not isinstance(vers, str) or parse_exact(vers) is None:
        fail("error: schema: vers")
    git = obj.get("git")
    if not isinstance(git, str) or not good_git(git):
        fail("error: schema: git")
    commit = obj.get("commit")
    if not isinstance(commit, str) or _COMMIT.fullmatch(commit) is None:
        fail("error: schema: commit")
    tree = obj.get("tree")
    if not isinstance(tree, str) or _TREE.fullmatch(tree) is None:
        fail("error: schema: tree")
    if not isinstance(obj.get("yanked"), bool):
        fail("error: schema: yanked")
    aura = obj.get("aura")
    if aura is not None and (not isinstance(aura, str) or parse_constraint(aura) is None):
        fail("error: schema: aura")
    sig = obj.get("sig")
    if sig is not None and (not isinstance(sig, str) or _SIG.fullmatch(sig) is None):
        fail("error: schema: sig")
    caps = obj.get("caps", [])
    if caps is None or not isinstance(caps, list) or not all(isinstance(item, str) and item in _CAPS for item in caps):
        fail("error: schema: caps")
    deps = obj.get("deps", [])
    if not isinstance(deps, list):
        fail("error: schema: deps")
    for dep in deps:
        if not isinstance(dep, dict) or set(dep) - {"name", "req", "optional"}:
            fail("error: schema: dep")
        dep_name = dep.get("name")
        req = dep.get("req")
        if (
            not isinstance(dep_name, str)
            or _NAME.fullmatch(dep_name) is None
            or dep_name == "aura"
            or not isinstance(req, str)
            or parse_constraint(req) is None
        ):
            fail("error: schema: dep")
        optional = dep.get("optional", False)
        if not isinstance(optional, bool):
            fail("error: schema: optional")
    native = obj.get("native", [])
    if not isinstance(native, list):
        fail("error: schema: native")
    for art in native:
        if not isinstance(art, dict) or set(art) - {"target", "url", "sha256", "sig", "key"}:
            fail("error: schema: native")
        target = art.get("target")
        url = art.get("url")
        digest = art.get("sha256")
        if (
            not isinstance(target, str)
            or not target
            or not isinstance(url, str)
            or not url
            or not isinstance(digest, str)
            or _SHA.fullmatch(digest) is None
        ):
            fail("error: schema: native")
        has_sig = "sig" in art
        has_key = "key" in art
        if has_sig != has_key:
            fail("error: native signature")
        if has_sig:
            sig = art.get("sig")
            key = art.get("key")
            if not isinstance(sig, str) or _SIG.fullmatch(sig) is None:
                fail("error: schema: native")
            if not isinstance(key, str) or _KEY.fullmatch(key) is None:
                fail("error: schema: native")
    return obj


def iter_files(root: Path) -> list[Path]:
    found: list[Path] = []
    for dirpath, dirnames, filenames in os.walk(root):
        current = Path(dirpath)
        kept: list[str] = []
        for name in dirnames:
            if name.startswith("."):
                continue
            if current == root and name == "schema":
                continue
            kept.append(name)
        dirnames[:] = kept
        for name in filenames:
            if name.startswith("."):
                continue
            if current == root and name == "config.json":
                continue
            path = current / name
            # #5861: package files always sit in a subdirectory, so a plain
            # file at the root (README.md, LICENSE, ...) is never one.
            if current == root and path.is_file() and not path.is_symlink():
                continue
            rel = path.relative_to(root).as_posix()
            if path.is_symlink():
                fail(f'error: symlink "{rel}" is not an index file')
            if path.is_file():
                found.append(path)
    found.sort()
    return found


def load_config(root: Path) -> dict[str, object]:
    path = root / "config.json"
    if not path.exists():
        return {"version": 1, "dl-mirror": [], "keys": []}
    if path.is_symlink() or not path.is_file():
        fail("error: config.json is not a file")
    try:
        obj = json.loads(path.read_text(encoding="utf-8"), object_pairs_hook=object_pairs)
    except json.JSONDecodeError:
        fail("error: schema: config.json")
    if not isinstance(obj, dict):
        fail("error: schema: config.json")
    if set(obj) - {"version", "dl-mirror", "keys", "packages"}:
        fail("error: schema: config field")
    if obj.get("version") != 1:
        fail("error: schema: config version")
    mirrors = obj.get("dl-mirror", [])
    keys = obj.get("keys", [])
    if not isinstance(mirrors, list) or not all(isinstance(item, str) for item in mirrors):
        fail("error: schema: dl-mirror")
    if not isinstance(keys, list) or not all(isinstance(item, str) and _KEY.fullmatch(item) for item in keys):
        fail("error: schema: key")
    if "packages" in obj:
        packages = obj["packages"]
        if not isinstance(packages, list) or not all(
            isinstance(item, str) and _NAME.fullmatch(item) is not None and item != "aura" for item in packages
        ):
            fail("error: schema: packages")
    obj["dl-mirror"] = mirrors
    obj["keys"] = keys
    return obj


def load_index(root: Path) -> tuple[dict[str, object], list[dict[str, object]]]:
    if not root.is_dir():
        fail(f"error: local index {root} does not exist")
    config = load_config(root)
    rows: list[dict[str, object]] = []
    seen: set[tuple[str, str]] = set()
    for path in iter_files(root):
        rel = path.relative_to(root).as_posix()
        for line_no, raw in enumerate(path.read_text(encoding="utf-8").splitlines(), start=1):
            if not raw.strip():
                continue
            try:
                parsed = json.loads(raw, object_pairs_hook=object_pairs)
            except json.JSONDecodeError:
                fail(f"error: schema: {rel}:{line_no}")
            obj = check_package(parsed, rel)
            name = obj["name"]
            vers = obj["vers"]
            if not isinstance(name, str) or not isinstance(vers, str):
                fail("error: schema: name")
            key = (name, vers)
            if key in seen:
                fail("error: version overwrite")
            seen.add(key)
            rows.append(obj)
    return config, rows


def decode_keys(config: dict[str, object]) -> list[bytes]:
    keys = config.get("keys", [])
    if not isinstance(keys, list):
        fail("error: schema: keys")
    out: list[bytes] = []
    for item in keys:
        if not isinstance(item, str) or _KEY.fullmatch(item) is None:
            fail("error: schema: key")
        out.append(bytes.fromhex(item[len("ed25519:") :]))
    return out


def signature_ok(obj: dict[str, object], keys: list[bytes]) -> bool:
    sig = obj.get("sig")
    if not isinstance(sig, str) or _SIG.fullmatch(sig) is None:
        return False
    raw_sig = bytes.fromhex(sig[len("ed25519:") :])
    payload = {key: value for key, value in obj.items() if key != "sig"}
    digest = hashlib.sha256(canonical_bytes(payload)).digest()
    for pub in keys:
        try:
            Ed25519PublicKey.from_public_bytes(pub).verify(raw_sig, digest)
        except (InvalidSignature, ValueError):
            continue
        return True
    return False


def check_signatures(rows: list[dict[str, object]], keys: list[bytes], official: set[str] | None = None) -> None:
    for obj in rows:
        name = obj.get("name")
        if not isinstance(name, str):
            fail("error: schema: name")
        if name.startswith("aura-"):
            if official is not None and name not in official:
                fail("error: reserved name")
            if not signature_ok(obj, keys):
                fail("error: reserved name")
        elif "sig" in obj and not signature_ok(obj, keys):
            fail("error: bad signature")


def check_dependencies(rows: list[dict[str, object]]) -> None:
    available: dict[str, list[tuple[int, int, int]]] = {}
    for obj in rows:
        if obj.get("yanked") is True:
            continue
        name = obj.get("name")
        vers = obj.get("vers")
        if not isinstance(name, str) or not isinstance(vers, str):
            fail("error: schema: name")
        ver = parse_exact(vers)
        if ver is None:
            fail("error: schema: vers")
        available.setdefault(name, []).append(ver)
    for obj in rows:
        deps = obj.get("deps", [])
        if not isinstance(deps, list):
            fail("error: schema: deps")
        for dep in deps:
            if not isinstance(dep, dict):
                fail("error: schema: dep")
            if dep.get("optional") is True:
                continue
            dep_name = dep.get("name")
            req = dep.get("req")
            if not isinstance(dep_name, str) or not isinstance(req, str):
                fail("error: schema: dep")
            constraint = parse_constraint(req)
            if constraint is None:
                fail("error: schema: req")
            versions = available.get(dep_name, [])
            if not any(satisfies(ver, constraint) for ver in versions):
                fail("error: missing dependency")


def check_source(obj: dict[str, object], work: Path) -> None:
    name = str(obj["name"])
    vers = str(obj["vers"])
    git = str(obj["git"])
    dest = work / f"{name}-{vers}"
    proc = subprocess.run(
        [
            "git",
            "-c",
            "core.autocrlf=false",
            "-c",
            "advice.detachedHead=false",
            "clone",
            "--depth",
            "1",
            "--branch",
            f"v{vers}",
            git,
            str(dest),
        ],
        capture_output=True,
        text=True,
        timeout=30,
        check=False,
    )
    if proc.returncode != 0:
        fail("error: cannot clone")
    head = subprocess.run(
        ["git", "-C", str(dest), "rev-parse", "HEAD"],
        capture_output=True,
        text=True,
        timeout=15,
        check=False,
    )
    if head.returncode != 0 or head.stdout.strip() != obj["commit"]:
        fail("error: commit mismatch")
    if canonical_tree_hash(dest) != obj["tree"]:
        fail("error: tree-hash mismatch")


def artifact_bytes(url: str) -> bytes:
    if url.startswith("file://"):
        return Path(url[len("file://") :]).read_bytes()
    if url.startswith("/"):
        return Path(url).read_bytes()
    if url.startswith("http://") or url.startswith("https://"):
        with urllib.request.urlopen(url, timeout=10) as response:  # noqa: S310
            data = response.read()
        if not isinstance(data, bytes):
            fail("error: cannot read artifact")
        return data
    fail("error: cannot read artifact")
    return b""


def artifact_sig_ok(digest_hex: str, sig: str, key: str) -> bool:
    if _SIG.fullmatch(sig) is None or _KEY.fullmatch(key) is None:
        return False
    try:
        Ed25519PublicKey.from_public_bytes(bytes.fromhex(key[len("ed25519:") :])).verify(
            bytes.fromhex(sig[len("ed25519:") :]),
            bytes.fromhex(digest_hex),
        )
    except (InvalidSignature, ValueError):
        return False
    return True


def check_natives(obj: dict[str, object], keys: list[bytes]) -> None:
    native = obj.get("native", [])
    if not isinstance(native, list):
        fail("error: schema: native")
    name = obj.get("name")
    official = isinstance(name, str) and name.startswith("aura-")
    for art in native:
        if not isinstance(art, dict):
            fail("error: schema: native")
        url = art.get("url")
        expect = art.get("sha256")
        if not isinstance(url, str) or not isinstance(expect, str):
            fail("error: schema: native")
        try:
            data = artifact_bytes(url)
        except (OSError, urllib.error.URLError):
            fail("error: cannot read artifact")
        if hashlib.sha256(data).hexdigest() != expect:
            fail("error: artifact sha256 mismatch")
        sig = art.get("sig")
        key = art.get("key")
        if isinstance(sig, str) or isinstance(key, str):
            if not isinstance(sig, str) or not isinstance(key, str) or not artifact_sig_ok(expect, sig, key):
                fail("error: bad signature")
            if official and bytes.fromhex(key[len("ed25519:") :]) not in keys:
                fail("error: reserved name")
        elif official:
            fail("error: native signature")


def body_bytes(obj: dict[str, object]) -> bytes:
    payload = {key: value for key, value in obj.items() if key != "yanked"}
    return canonical_bytes(payload)


def check(root: Path, base: Path | None) -> None:
    config, rows = load_index(root)
    if base is not None:
        _, previous = load_index(base)
        current = {}
        for obj in rows:
            current[(str(obj["name"]), str(obj["vers"]))] = obj
        for obj in previous:
            key = (str(obj["name"]), str(obj["vers"]))
            nxt = current.get(key)
            if nxt is None or body_bytes(obj) != body_bytes(nxt):
                fail("error: version overwrite")
    keys = decode_keys(config)
    listed = config.get("packages")
    official = set(listed) if isinstance(listed, list) else None
    check_signatures(rows, keys, official)
    check_dependencies(rows)
    with tempfile.TemporaryDirectory(prefix="aura-index-") as tmp:
        work = Path(tmp)
        for obj in rows:
            check_source(obj, work)
            check_natives(obj, keys)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(prog="check_index.py")
    parser.add_argument("index")
    parser.add_argument("--base")
    args = parser.parse_args(argv)
    base = Path(args.base) if isinstance(args.base, str) else None
    check(Path(args.index), base)
    return 0


if __name__ == "__main__":
    sys.exit(main())
