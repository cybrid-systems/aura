"""Process checks for the sparse package index and aura publish.

The case table is the runner contract. Issue numbers stay in the rows,
so this banner names no issue.
"""

from __future__ import annotations

import hashlib
import json
import os
import shutil
import stat
import subprocess
import sys
import tarfile
import tempfile
import unittest
from pathlib import Path

from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey
from cryptography.hazmat.primitives.serialization import Encoding, PublicFormat

import wait_utils

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tests" / "python"))

from _aura_harness import AURA_BIN  # noqa: E402

PROCESS_THEME = "package index"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 180
CASES = (
    (
        5697,
        "local index resolves the lowest matching version",
        "PackageIndex.test_local_index_resolves_the_lowest_match",
    ),
    (
        5697,
        "publish appends one line and the checker accepts it",
        "PackageIndex.test_publish_appends_one_line",
    ),
    (
        5697,
        "checker rejects a tampered index",
        "PackageIndex.test_checker_rejects_a_tampered_index",
    ),
    (
        5861,
        "an index checkout with README and LICENSE at the root still resolves",
        "PackageIndex.test_root_files_are_not_package_files",
    ),
    (
        5866,
        "publish hashes the tag tree, not ignored worktree files",
        "PackageIndex.test_publish_ignores_ignored_files",
    ),
)

_DROP = (
    "AURA_SANDBOX",
    "AURA_PRESET",
    "AURA_KEEP_GOING",
    "AURA_PATH",
    "AURA_MANIFEST_DUMP",
    "AURA_PKG_CATALOG",
    "AURA_PKG_OFFLINE",
    "AURA_PKG_FROZEN",
    "AURA_PKG_MIRROR",
    "AURA_PKG_PROJECT",
    "AURA_PKG_INDEX",
)
CHECKER = ROOT / "tools" / "pkg" / "check_index.py"


def canonical_tree_hash(root: Path) -> str:
    """POSIX ustar, matching the cache: sorted paths, normalized mode, mtime 0."""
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


def file_url(path: Path) -> str:
    return "file://" + path.resolve().as_posix()


def force_rmtree(path: Path) -> None:
    if not path.exists():
        return
    # os.chmod follows symlinks; never chmod a target outside the tree.
    for dirpath, dirnames, filenames in os.walk(path):
        os.chmod(dirpath, 0o755)
        for name in (*dirnames, *filenames):
            entry = Path(dirpath) / name
            if entry.is_symlink():
                continue
            os.chmod(entry, 0o755 if entry.is_dir() else 0o644)
    shutil.rmtree(path)


def git(repo: Path, *args: str) -> str:
    ran = subprocess.run(
        [
            "git",
            "-C",
            str(repo),
            "-c",
            "user.email=test@aura.local",
            "-c",
            "user.name=Aura Test",
            *args,
        ],
        check=True,
        capture_output=True,
        text=True,
    )
    return ran.stdout.strip()


def snap(repo: Path, tag: str) -> tuple[str, str]:
    git(repo, "add", ".")
    git(repo, "commit", "-m", tag)
    git(repo, "tag", tag)
    return git(repo, "rev-parse", "HEAD"), canonical_tree_hash(repo)


def line_for(
    name: str,
    vers: str,
    repo: Path,
    commit: str,
    tree: str,
    deps: list[dict[str, object]] | None = None,
    yanked: bool = False,
) -> dict[str, object]:
    obj: dict[str, object] = {
        "name": name,
        "vers": vers,
        "git": file_url(repo),
        "commit": commit,
        "tree": tree,
        "aura": ">=0.3.9",
        "yanked": yanked,
    }
    if deps:
        obj["deps"] = deps
    return obj


def write_ndjson(path: Path, rows: list[dict[str, object]]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    text = "".join(json.dumps(row, ensure_ascii=False, separators=(",", ":")) + "\n" for row in rows)
    path.write_text(text)


def write_config(index: Path, keys: list[str] | None = None) -> None:
    index.mkdir(parents=True, exist_ok=True)
    (index / "config.json").write_text(json.dumps({"version": 1, "dl-mirror": [], "keys": keys or []}) + "\n")


def public_key(private: Ed25519PrivateKey) -> str:
    raw = private.public_key().public_bytes(Encoding.Raw, PublicFormat.Raw)
    return "ed25519:" + raw.hex()


def sign(obj: dict[str, object], private: Ed25519PrivateKey) -> dict[str, object]:
    payload = {key: value for key, value in obj.items() if key != "sig"}
    digest = hashlib.sha256(
        json.dumps(payload, ensure_ascii=False, separators=(",", ":"), sort_keys=True).encode()
    ).digest()
    signed = dict(obj)
    signed["sig"] = "ed25519:" + private.sign(digest).hex()
    return signed


def placeholder(name: str, vers: str, deps: list[dict[str, object]] | None = None) -> dict[str, object]:
    obj: dict[str, object] = {
        "name": name,
        "vers": vers,
        "git": "file:///tmp/not-cloned",
        "commit": "a" * 40,
        "tree": "sha256:" + ("b" * 64),
        "yanked": False,
    }
    if deps:
        obj["deps"] = deps
    return obj


class PackageIndex(unittest.TestCase):
    def setUp(self) -> None:
        self.root = Path(tempfile.mkdtemp(prefix="pkg-index-"))
        self.home = self.root / "home"
        self.home.mkdir()

    def tearDown(self) -> None:
        force_rmtree(self.root)

    def invoke(self, cwd: Path, args: list[str], **extra: str) -> subprocess.CompletedProcess[str]:
        env = dict(os.environ)
        for key in _DROP:
            env.pop(key, None)
        env["HOME"] = str(self.home)
        env["AURA_RUNTIME_DIR"] = str(ROOT)
        env.update(extra)
        return subprocess.run(
            [str(AURA_BIN), *args],
            cwd=cwd,
            capture_output=True,
            text=True,
            env=env,
            timeout=wait_utils.scaled_timeout(60),
        )

    def check(self, index: Path, base: Path | None = None) -> subprocess.CompletedProcess[str]:
        cmd = [sys.executable, str(CHECKER), str(index)]
        if base is not None:
            cmd.extend(["--base", str(base)])
        return subprocess.run(cmd, capture_output=True, text=True, timeout=wait_utils.scaled_timeout(60))

    def test_local_index_resolves_the_lowest_match(self) -> None:
        base = self.root / "repos" / "basepkg"
        left = self.root / "repos" / "leftpkg"
        base.mkdir(parents=True)
        left.mkdir(parents=True)
        (base / "greet.aura").write_text('(export greet)\n(define (greet) "hello-base")\n')
        (left / "greet.aura").write_text('(export greet)\n(define (greet) "hello-low")\n')
        git(base, "init", "-b", "main")
        git(left, "init", "-b", "main")
        base_commit, base_tree = snap(base, "v1.0.0")
        low_commit, low_tree = snap(left, "v1.0.0")
        (left / "greet.aura").write_text('(export greet)\n(define (greet) "hello-mid")\n')
        mid_commit, mid_tree = snap(left, "v1.5.0")
        (left / "greet.aura").write_text('(export greet)\n(define (greet) "hello-high")\n')
        high_commit, high_tree = snap(left, "v2.0.0")

        index = self.root / "index"
        write_config(index)
        write_ndjson(
            index / "ba" / "se" / "basepkg",
            [line_for("basepkg", "1.0.0", base, base_commit, base_tree)],
        )
        write_ndjson(
            index / "le" / "ft" / "leftpkg",
            [
                line_for(
                    "leftpkg",
                    "1.0.0",
                    left,
                    low_commit,
                    low_tree,
                    deps=[
                        {"name": "basepkg", "req": "^1.0", "optional": False},
                        {"name": "missingpkg", "req": "^1.0", "optional": True},
                    ],
                ),
                line_for("leftpkg", "1.1.0", left, mid_commit, mid_tree, yanked=True),
                line_for("leftpkg", "1.5.0", left, mid_commit, mid_tree),
                line_for("leftpkg", "2.0.0", left, high_commit, high_tree),
            ],
        )
        project = self.root / "app"
        project.mkdir()
        (project / "aura.toml").write_text(
            'name = "app"\nentry = "main.aura"\npreset = "dev"\n\n[dependencies]\nleftpkg = { version = "^1.0" }\n'
        )
        (project / "main.aura").write_text('(require "leftpkg/greet" all:)\n(display (greet))\n(newline)\n')

        missing = self.invoke(project, ["run", "--quiet"], AURA_PKG_INDEX=str(self.root / "missing-index"))
        self.assertNotEqual(missing.returncode, 0, missing.stdout)
        self.assertIn("does not exist", missing.stderr)

        ran = self.invoke(project, ["run", "--quiet"], AURA_PKG_INDEX=str(index))
        self.assertEqual(ran.returncode, 0, ran.stderr)
        self.assertIn("hello-low", ran.stdout)
        self.assertNotIn("hello-mid", ran.stdout)
        self.assertNotIn("hello-high", ran.stdout)
        lock = (project / "aura.lock").read_text()
        self.assertLess(lock.index('name = "basepkg"'), lock.index('name = "leftpkg"'))
        self.assertEqual(lock.count('version = "1.0.0"'), 2)
        self.assertNotIn("1.5.0", lock)
        self.assertNotIn("2.0.0", lock)
        self.assertNotIn("1.1.0", lock)
        self.assertNotIn("index+", lock)
        self.assertIn("git+" + file_url(left), lock)
        self.assertIn("git+" + file_url(base), lock)
        self.assertIn(low_commit, lock)
        self.assertIn(low_tree, lock)
        self.assertIn(base_commit, lock)
        self.assertIn(base_tree, lock)

    def test_root_files_are_not_package_files(self) -> None:
        pkg = self.root / "repos" / "rootpkg"
        pkg.mkdir(parents=True)
        (pkg / "greet.aura").write_text('(export greet)\n(define (greet) "hello-root")\n')
        git(pkg, "init", "-b", "main")
        commit, tree = snap(pkg, "v1.0.0")
        index = self.root / "index"
        write_config(index)
        write_ndjson(index / "ro" / "ot" / "rootpkg", [line_for("rootpkg", "1.0.0", pkg, commit, tree)])
        (index / "README.md").write_text("# index\n")
        (index / "LICENSE").write_text("Apache-2.0\n")
        (index / "CONTRIBUTING.md").write_text("publish with aura publish\n")
        project = self.root / "app"
        project.mkdir()
        (project / "aura.toml").write_text(
            'name = "app"\nentry = "main.aura"\npreset = "dev"\n\n[dependencies]\nrootpkg = { version = "^1.0" }\n'
        )
        (project / "main.aura").write_text('(require "rootpkg/greet" all:)\n(display (greet))\n(newline)\n')
        ran = self.invoke(project, ["run", "--quiet"], AURA_PKG_INDEX=str(index))
        self.assertEqual(ran.returncode, 0, ran.stderr)
        self.assertIn("hello-root", ran.stdout)
        checked = self.check(index)
        self.assertEqual(checked.returncode, 0, checked.stdout + checked.stderr)
        # below the root every file is still a package file
        (index / "ro" / "NOTES.md").write_text("not json\n")
        stray = self.check(index)
        self.assertNotEqual(stray.returncode, 0, stray.stdout)
        (project / "aura.lock").unlink(missing_ok=True)
        bad = self.invoke(project, ["run", "--quiet"], AURA_PKG_INDEX=str(index))
        self.assertNotEqual(bad.returncode, 0, bad.stdout)

    def test_publish_ignores_ignored_files(self) -> None:
        repo = self.root / "repos" / "ignoredpkg"
        repo.mkdir(parents=True)
        (repo / "aura.toml").write_text(
            'name = "app"\nentry = "main.aura"\npreset = "dev"\n\n[package]\nname = "ignoredpkg"\nversion = "1.0.0"\n'
        )
        (repo / "greet.aura").write_text('(export greet)\n(define (greet) "hello-ignored")\n')
        (repo / ".gitignore").write_text("native/\n")
        (repo / "native").mkdir()
        (repo / "native" / "libignored.so").write_bytes(b"ignored build artifact")
        git(repo, "init", "-b", "main")
        head, worktree_tree = snap(repo, "v1.0.0")
        clone = self.root / "tag-clone"
        cloned = subprocess.run(
            ["git", "clone", "--quiet", "--branch", "v1.0.0", str(repo), str(clone)],
            capture_output=True,
            text=True,
            timeout=wait_utils.scaled_timeout(60),
        )
        self.assertEqual(cloned.returncode, 0, cloned.stderr)
        clone_tree = canonical_tree_hash(clone)
        # The ignored artifact is in the worktree but not in the tag.
        self.assertNotEqual(worktree_tree, clone_tree)

        index = self.root / "index"
        write_config(index)
        published = self.invoke(repo, ["publish", "--index", str(index)])
        self.assertEqual(published.returncode, 0, published.stderr)
        obj = json.loads(published.stdout)
        self.assertEqual(obj["commit"], head)
        self.assertEqual(obj["tree"], clone_tree)
        checked = self.check(index)
        self.assertEqual(checked.returncode, 0, checked.stdout + checked.stderr)

    def test_publish_appends_one_line(self) -> None:
        repo = self.root / "leftpkg"
        repo.mkdir()
        (repo / "aura.toml").write_text(
            'name = "app"\nentry = "main.aura"\npreset = "dev"\n\n[package]\nname = "leftpkg"\nversion = "1.0.0"\n'
        )
        (repo / "greet.aura").write_text('(export greet)\n(define (greet) "hello-pub")\n')
        git(repo, "init", "-b", "main")
        head, tree = snap(repo, "v1.0.0")
        index = self.root / "index"
        first = self.invoke(repo, ["publish", "--index", str(index)])
        self.assertEqual(first.returncode, 0, first.stderr)
        obj = json.loads(first.stdout)
        self.assertEqual(obj["name"], "leftpkg")
        self.assertEqual(obj["vers"], "1.0.0")
        self.assertEqual(obj["commit"], head)
        self.assertEqual(obj["tree"], tree)
        self.assertEqual(obj["git"], file_url(repo))
        self.assertFalse(obj["yanked"])
        path = index / "le" / "ft" / "leftpkg"
        self.assertTrue(path.is_file())
        self.assertEqual(json.loads(path.read_text()), obj)
        accepted = self.check(index)
        self.assertEqual(accepted.returncode, 0, accepted.stderr)

        second = self.invoke(repo, ["publish", "--index", str(index)])
        self.assertEqual(second.returncode, 0, second.stderr)
        self.assertEqual(json.loads(second.stdout), obj)
        self.assertEqual(path.read_text().count("\n"), 1)

        blob = self.root / "native.bin"
        blob.write_bytes(b"native-bytes")
        obj["native"] = [
            {
                "target": "linux-aarch64-gnu",
                "url": file_url(blob),
                "sha256": hashlib.sha256(b"native-bytes").hexdigest(),
            }
        ]
        path.write_text(json.dumps(obj, separators=(",", ":")) + "\n")
        with_native = self.check(index)
        self.assertEqual(with_native.returncode, 0, with_native.stderr)

        (repo / "notes.txt").write_text("dirty\n")
        dirty = self.invoke(repo, ["publish", "--index", str(index)])
        self.assertNotEqual(dirty.returncode, 0)
        self.assertIn("worktree is not clean", dirty.stderr)
        self.assertEqual(path.read_text().count("\n"), 1)

    def test_checker_rejects_a_tampered_index(self) -> None:
        repo = self.root / "repos" / "leftpkg"
        repo.mkdir(parents=True)
        (repo / "greet.aura").write_text('(export greet)\n(define (greet) "hello-low")\n')
        git(repo, "init", "-b", "main")
        commit, tree = snap(repo, "v1.0.0")
        good = self.root / "good"
        write_config(good)
        write_ndjson(good / "le" / "ft" / "leftpkg", [line_for("leftpkg", "1.0.0", repo, commit, tree)])
        self.assertEqual(self.check(good).returncode, 0)

        tampered = self.root / "tampered"
        shutil.copytree(good, tampered)
        row = json.loads((tampered / "le" / "ft" / "leftpkg").read_text())
        row["tree"] = "sha256:" + ("c" * 64)
        (tampered / "le" / "ft" / "leftpkg").write_text(json.dumps(row) + "\n")
        refused = self.check(tampered)
        self.assertNotEqual(refused.returncode, 0)
        self.assertIn("error: tree-hash mismatch", refused.stderr)

        duplicate = self.root / "duplicate"
        shutil.copytree(good, duplicate)
        target = duplicate / "le" / "ft" / "leftpkg"
        extra = json.loads(target.read_text())
        extra["commit"] = "d" * 40
        target.write_text(target.read_text() + json.dumps(extra) + "\n")
        overwritten = self.check(duplicate)
        self.assertNotEqual(overwritten.returncode, 0)
        self.assertIn("error: version overwrite", overwritten.stderr)

        changed = self.root / "changed"
        shutil.copytree(good, changed)
        body = json.loads((changed / "le" / "ft" / "leftpkg").read_text())
        body["commit"] = "e" * 40
        (changed / "le" / "ft" / "leftpkg").write_text(json.dumps(body) + "\n")
        base_change = self.check(changed, good)
        self.assertNotEqual(base_change.returncode, 0)
        self.assertIn("error: version overwrite", base_change.stderr)

        yanked = self.root / "yanked"
        shutil.copytree(good, yanked)
        flipped = json.loads((yanked / "le" / "ft" / "leftpkg").read_text())
        flipped["yanked"] = True
        (yanked / "le" / "ft" / "leftpkg").write_text(json.dumps(flipped) + "\n")
        allowed = self.check(yanked, good)
        self.assertEqual(allowed.returncode, 0, allowed.stderr)

        attacker = Ed25519PrivateKey.generate()
        official = Ed25519PrivateKey.generate()
        reserved = self.root / "reserved"
        write_config(reserved, [public_key(official)])
        write_ndjson(
            reserved / "au" / "ra" / "aura-pg",
            [sign(placeholder("aura-pg", "0.1.0"), attacker)],
        )
        impersonated = self.check(reserved)
        self.assertNotEqual(impersonated.returncode, 0)
        self.assertIn("error: reserved name", impersonated.stderr)

        missing = self.root / "missing"
        write_config(missing)
        write_ndjson(
            missing / "le" / "ft" / "leftpkg",
            [placeholder("leftpkg", "1.0.0", deps=[{"name": "basepkg", "req": "^1.0", "optional": False}])],
        )
        absent = self.check(missing)
        self.assertNotEqual(absent.returncode, 0)
        self.assertIn("error: missing dependency", absent.stderr)

        bad = self.root / "bad-sig"
        write_config(bad, [public_key(official)])
        forged = placeholder("leftpkg", "1.0.0")
        forged["sig"] = "ed25519:" + ("ab" * 64)
        write_ndjson(bad / "le" / "ft" / "leftpkg", [forged])
        unsigned = self.check(bad)
        self.assertNotEqual(unsigned.returncode, 0)
        self.assertIn("error: bad signature", unsigned.stderr)


def load_tests(loader, tests, pattern):
    del loader, tests, pattern
    suite = unittest.TestSuite()
    for _issue, _title, spec in CASES:
        class_name, method_name = spec.split(".")
        suite.addTest(getattr(sys.modules[__name__], class_name)(method_name))
    return suite


if __name__ == "__main__":
    unittest.main()
