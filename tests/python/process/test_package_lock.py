"""Process checks for minimal version selection and aura.lock.

The case table is the runner contract. Issue numbers stay in the rows,
so this banner names no issue.
"""

from __future__ import annotations

import hashlib
import os
import stat
import subprocess
import sys
import tarfile
import tempfile
import unittest
from pathlib import Path

import wait_utils

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tests" / "python"))

from _aura_harness import AURA_BIN  # noqa: E402

PROCESS_THEME = "package-lock"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 180
CASES = (
    (5695, "diamond selects the shared minimum", "PackageLock.test_diamond_selects_shared_minimum"),
    (5695, "transitive dependency keeps its minimum", "PackageLock.test_transitive_minimum"),
    (5695, "two majors conflict", "PackageLock.test_two_majors_conflict"),
    (5695, "moved tag is an error", "PackageLock.test_moved_tag_is_an_error"),
    (5695, "tampered hash is rejected", "PackageLock.test_tampered_hash_is_rejected"),
    (5695, "lock bytes match across directories", "PackageLock.test_lock_bytes_match"),
    (5695, "locked and frozen flags", "PackageLock.test_locked_and_frozen_flags"),
    (5695, "no catalog keeps the channel pin running", "PackageLock.test_no_catalog_still_runs"),
)

HELLO = '(display "hello-lock")\n(newline)\n'


def commit(number: int) -> str:
    return f"{number:040x}"


def invoke(cwd: Path, args: list[str], catalog: Path | None = None) -> subprocess.CompletedProcess[str]:
    env = dict(os.environ)
    for key in (
        "AURA_SANDBOX",
        "AURA_PRESET",
        "AURA_KEEP_GOING",
        "AURA_PATH",
        "AURA_MANIFEST_DUMP",
        "AURA_PKG_CATALOG",
    ):
        env.pop(key, None)
    if catalog is not None:
        env["AURA_PKG_CATALOG"] = str(catalog)
    return subprocess.run(
        [str(AURA_BIN), *args],
        cwd=cwd,
        capture_output=True,
        text=True,
        env=env,
        timeout=wait_utils.scaled_timeout(60),
    )


def canonical_tree_hash(root: Path) -> str:
    """POSIX ustar, matching the resolver: sorted paths, normalized mode, mtime 0."""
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


def package_toml(name: str, version: str, deps: str = "", capabilities: str = "") -> str:
    caps = f"capabilities = [{capabilities}]\n" if capabilities else ""
    body = f'[package]\nname = "{name}"\nversion = "{version}"\n{caps}'
    if deps:
        body += "\n[dependencies]\n" + deps
    return body


def app_toml(deps: str) -> str:
    return f'name = "app"\nentry = "main.aura"\npreset = "dev"\n\n[dependencies]\n{deps}'


def git_dep(name: str, version: str) -> str:
    return f'{name} = {{ git = "https://example.test/{name}", version = "{version}" }}\n'


class PackageLock(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def write_release(
        self,
        catalog: Path,
        name: str,
        version: str,
        commit_hex: str,
        toml: str,
        *,
        signer: str | None = None,
        native: tuple[str, str, bytes] | None = None,
        extra: dict[str, str] | None = None,
    ) -> None:
        dest = catalog / name / version
        tree = dest / "tree"
        tree.mkdir(parents=True)
        (tree / "aura.toml").write_text(toml)
        (tree / "src.aura").write_text(f";; {name} {version}\n")
        if extra:
            for rel, text in extra.items():
                path = tree / rel
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(text)
        (dest / "COMMIT").write_text(commit_hex + "\n")
        (dest / "SOURCE").write_text(f"git+https://example.test/{name}\n")
        if signer is not None:
            (dest / "SIGNER").write_text(signer + "\n")
        if native is not None:
            target, url, blob = native
            native_dir = dest / "native"
            native_dir.mkdir()
            (native_dir / f"{target}.url").write_text(url + "\n")
            (native_dir / f"{target}.bin").write_bytes(blob)

    def write_project(self, project: Path, toml: str) -> None:
        project.mkdir(parents=True, exist_ok=True)
        (project / "aura.toml").write_text(toml)
        (project / "main.aura").write_text(HELLO)

    def test_diamond_selects_shared_minimum(self) -> None:
        catalog = self.root / "catalog"
        artifact = b"base-artifact-v1\n"
        for version, commit_hex, deps in (
            ("1.0.0", commit(1), git_dep("base", "^1.0")),
            ("1.1.0", commit(2), git_dep("base", "^1.0")),
        ):
            self.write_release(catalog, "left", version, commit_hex, package_toml("left", version, deps))
        for version, commit_hex, deps in (
            ("1.0.0", commit(3), git_dep("base", "^1.5")),
            ("1.2.0", commit(4), git_dep("base", "^1.9")),
        ):
            self.write_release(catalog, "right", version, commit_hex, package_toml("right", version, deps))
        for version, commit_hex in (("1.0.0", commit(5)), ("1.5.0", commit(6)), ("1.9.0", commit(7))):
            signer = "ed25519:aabbccddeeff0011" if version == "1.5.0" else None
            native = (
                (
                    "linux-x86_64-gnu",
                    "https://example.test/base/releases/download/v1.5.0/base.tar.zst",
                    artifact,
                )
                if version == "1.5.0"
                else None
            )
            caps = '"network"' if version == "1.5.0" else ""
            self.write_release(
                catalog,
                "base",
                version,
                commit_hex,
                package_toml("base", version, capabilities=caps),
                signer=signer,
                native=native,
            )
        project = self.root / "app"
        self.write_project(project, app_toml(git_dep("left", "^1.0") + git_dep("right", "^1.0")))
        ran = invoke(project, ["run"], catalog)
        self.assertEqual(ran.returncode, 0, ran.stderr)
        self.assertIn("hello-lock", ran.stdout)
        text = (project / "aura.lock").read_text()
        self.assertTrue(text.startswith("version = 1\n"))
        self.assertLess(text.index('name = "base"'), text.index('name = "left"'))
        self.assertLess(text.index('name = "left"'), text.index('name = "right"'))
        self.assertIn('name = "base"\nversion = "1.5.0"\n', text)
        self.assertIn('name = "left"\nversion = "1.0.0"\n', text)
        self.assertIn('name = "right"\nversion = "1.0.0"\n', text)
        self.assertNotIn('version = "1.1.0"', text)
        self.assertNotIn('version = "1.2.0"', text)
        self.assertNotIn('version = "1.9.0"', text)
        self.assertNotIn('version = "1.0.0"\nsource = "git+https://example.test/base"', text)
        self.assertIn('source = "git+https://example.test/base"\n', text)
        self.assertIn(f'commit = "{commit(6)}"\n', text)
        self.assertIn('signer = "ed25519:aabbccddeeff0011"\n', text)
        self.assertEqual(text.count("signer = "), 1)
        self.assertIn('capabilities = ["network"]\n', text)
        self.assertEqual(text.count("[[package.native]]"), 1)
        self.assertIn('target = "linux-x86_64-gnu"\n', text)
        self.assertIn(hashlib.sha256(artifact).hexdigest(), text)
        for name, version in (("base", "1.5.0"), ("left", "1.0.0"), ("right", "1.0.0")):
            digest = canonical_tree_hash(catalog / name / version / "tree")
            self.assertIn(f'tree-hash = "{digest}"\n', text)
        again = invoke(project, ["run"], catalog)
        self.assertEqual(again.returncode, 0, again.stderr)
        self.assertEqual((project / "aura.lock").read_bytes(), text.encode())
        tested = invoke(project, ["test"], catalog)
        self.assertEqual(tested.returncode, 0, tested.stderr)
        self.assertIn("no tests", tested.stdout)
        self.assertEqual((project / "aura.lock").read_text(), text)

    def test_transitive_minimum(self) -> None:
        catalog = self.root / "catalog"
        self.write_release(
            catalog,
            "mid",
            "1.0.0",
            commit(10),
            package_toml("mid", "1.0.0", 'leaf = { git = "https://example.test/leaf", version = ">=1.2.0" }\n'),
        )
        self.write_release(
            catalog,
            "mid",
            "1.5.0",
            commit(11),
            package_toml("mid", "1.5.0", 'leaf = { git = "https://example.test/leaf", version = ">=1.2.0" }\n'),
        )
        for version, commit_hex in (("1.0.0", commit(12)), ("1.2.0", commit(13)), ("1.8.0", commit(14))):
            self.write_release(catalog, "leaf", version, commit_hex, package_toml("leaf", version))
        project = self.root / "app"
        self.write_project(project, app_toml(git_dep("mid", "^1.0")))
        ran = invoke(project, ["run"], catalog)
        self.assertEqual(ran.returncode, 0, ran.stderr)
        text = (project / "aura.lock").read_text()
        self.assertIn('name = "mid"\nversion = "1.0.0"\n', text)
        self.assertIn('name = "leaf"\nversion = "1.2.0"\n', text)
        self.assertNotIn('version = "1.5.0"', text)
        self.assertNotIn('version = "1.8.0"', text)
        self.assertNotIn('name = "leaf"\nversion = "1.0.0"\n', text)

        raised = self.root / "raised-catalog"
        self.write_release(
            raised,
            "top",
            "1.0.0",
            commit(20),
            package_toml("top", "1.0.0", git_dep("mid", "^1.0")),
        )
        self.write_release(
            raised,
            "top",
            "1.2.0",
            commit(21),
            package_toml("top", "1.2.0", git_dep("mid", "^1.0")),
        )
        self.write_release(
            raised,
            "top",
            "1.3.0",
            commit(22),
            package_toml("top", "1.3.0", git_dep("mid", "^1.0")),
        )
        self.write_release(
            raised,
            "mid",
            "1.0.0",
            commit(23),
            package_toml("mid", "1.0.0", git_dep("top", "^1.2")),
        )
        self.write_release(
            raised,
            "mid",
            "1.4.0",
            commit(24),
            package_toml("mid", "1.4.0", git_dep("top", "^1.2")),
        )
        raised_app = self.root / "raised"
        self.write_project(raised_app, app_toml(git_dep("top", "^1.0")))
        raised_run = invoke(raised_app, ["run"], raised)
        self.assertEqual(raised_run.returncode, 0, raised_run.stderr)
        raised_text = (raised_app / "aura.lock").read_text()
        self.assertIn('name = "top"\nversion = "1.2.0"\n', raised_text)
        self.assertIn('name = "mid"\nversion = "1.0.0"\n', raised_text)
        self.assertNotIn('version = "1.3.0"', raised_text)
        self.assertNotIn('version = "1.4.0"', raised_text)

    def test_two_majors_conflict(self) -> None:
        catalog = self.root / "catalog"
        self.write_release(catalog, "shared", "1.0.0", commit(30), package_toml("shared", "1.0.0"))
        self.write_release(catalog, "shared", "2.0.0", commit(31), package_toml("shared", "2.0.0"))
        self.write_release(
            catalog,
            "bridge",
            "1.0.0",
            commit(32),
            package_toml("bridge", "1.0.0", git_dep("shared", "^2.0")),
        )
        project = self.root / "app"
        self.write_project(project, app_toml(git_dep("shared", "^1.0") + git_dep("bridge", "=1.0.0")))
        ran = invoke(project, ["run"], catalog)
        self.assertNotEqual(ran.returncode, 0)
        self.assertIn('two major versions of "shared": 1 and 2', ran.stderr)
        self.assertNotIn("hello-lock", ran.stdout)
        self.assertFalse((project / "aura.lock").exists())

        bound_catalog = self.root / "bound"
        self.write_release(bound_catalog, "bound", "1.3.0", commit(33), package_toml("bound", "1.3.0"))
        bound_app = self.root / "bound-app"
        self.write_project(bound_app, app_toml(git_dep("bound", "~1.2")))
        missed = invoke(bound_app, ["run"], bound_catalog)
        self.assertNotEqual(missed.returncode, 0)
        self.assertIn('no published version of "bound"', missed.stderr)
        self.assertFalse((bound_app / "aura.lock").exists())

    def test_moved_tag_is_an_error(self) -> None:
        catalog = self.root / "catalog"
        self.write_release(catalog, "base", "1.5.0", commit(40), package_toml("base", "1.5.0"))
        project = self.root / "app"
        self.write_project(project, app_toml(git_dep("base", "=1.5.0")))
        ran = invoke(project, ["run"], catalog)
        self.assertEqual(ran.returncode, 0, ran.stderr)
        before = (project / "aura.lock").read_bytes()
        (catalog / "base" / "1.5.0" / "COMMIT").write_text(commit(41) + "\n")
        moved = invoke(project, ["run"], catalog)
        self.assertNotEqual(moved.returncode, 0)
        self.assertIn('tag 1.5.0 of "base" moved', moved.stderr)
        self.assertIn(f"expected commit {commit(40)}", moved.stderr)
        self.assertIn(f"actual commit {commit(41)}", moved.stderr)
        self.assertNotIn("hello-lock", moved.stdout)
        self.assertEqual((project / "aura.lock").read_bytes(), before)

    def test_tampered_hash_is_rejected(self) -> None:
        catalog = self.root / "catalog"
        artifact = b"base-artifact-v1\n"
        self.write_release(
            catalog,
            "base",
            "1.5.0",
            commit(50),
            package_toml("base", "1.5.0"),
            native=("linux-x86_64-gnu", "https://example.test/base.tar.zst", artifact),
        )
        project = self.root / "app"
        self.write_project(project, app_toml(git_dep("base", "=1.5.0")))
        ran = invoke(project, ["run"], catalog)
        self.assertEqual(ran.returncode, 0, ran.stderr)
        lock_path = project / "aura.lock"
        before = lock_path.read_text()
        real = canonical_tree_hash(catalog / "base" / "1.5.0" / "tree")
        self.assertIn(real, before)
        fake = "sha256:" + ("ab" * 32)
        lock_path.write_text(before.replace(real, fake))
        tampered = invoke(project, ["run"], catalog)
        self.assertNotEqual(tampered.returncode, 0)
        self.assertIn('tree-hash mismatch for "base" 1.5.0', tampered.stderr)
        self.assertIn(f"expected {fake}", tampered.stderr)
        self.assertIn(f"actual {real}", tampered.stderr)
        self.assertNotIn("hello-lock", tampered.stdout)
        self.assertEqual(lock_path.read_text(), before.replace(real, fake))

        art_catalog = self.root / "art-catalog"
        self.write_release(
            art_catalog,
            "base",
            "1.5.0",
            commit(51),
            package_toml("base", "1.5.0"),
            native=("linux-x86_64-gnu", "https://example.test/base.tar.zst", artifact),
        )
        art_app = self.root / "art-app"
        self.write_project(art_app, app_toml(git_dep("base", "=1.5.0")))
        art_run = invoke(art_app, ["run"], art_catalog)
        self.assertEqual(art_run.returncode, 0, art_run.stderr)
        art_before = (art_app / "aura.lock").read_bytes()
        published = hashlib.sha256(artifact).hexdigest()
        self.assertIn(published, art_before.decode())
        (art_catalog / "base" / "1.5.0" / "native" / "linux-x86_64-gnu.bin").write_bytes(b"tampered\n")
        art_bad = invoke(art_app, ["run"], art_catalog)
        self.assertNotEqual(art_bad.returncode, 0)
        self.assertIn('artifact sha256 mismatch for "base" 1.5.0 linux-x86_64-gnu', art_bad.stderr)
        self.assertIn(f"expected {published}", art_bad.stderr)
        actual = hashlib.sha256(b"tampered\n").hexdigest()
        self.assertIn(f"actual {actual}", art_bad.stderr)
        self.assertNotIn("hello-lock", art_bad.stdout)
        self.assertEqual((art_app / "aura.lock").read_bytes(), art_before)

    def test_lock_bytes_match(self) -> None:
        def build(dest: Path) -> tuple[Path, Path]:
            catalog = dest / "catalog"
            self.write_release(
                catalog,
                "base",
                "1.5.0",
                commit(60),
                package_toml("base", "1.5.0", capabilities='"network"'),
                signer="ed25519:aabbccddeeff0011",
                native=("linux-x86_64-gnu", "https://example.test/base.tar.zst", b"same-bytes\n"),
                extra={"nested/note.txt": "same\n"},
            )
            project = dest / "app"
            self.write_project(project, app_toml(git_dep("base", "^1.0")))
            return catalog, project

        left_catalog, left_project = build(self.root / "machine-a")
        right_catalog, right_project = build(self.root / "machine-b")
        sample = left_catalog / "base" / "1.5.0" / "tree" / "src.aura"
        other = right_catalog / "base" / "1.5.0" / "tree" / "src.aura"
        os.chmod(sample, 0o600)
        os.chmod(other, 0o644)
        os.utime(sample, (10, 20))
        os.utime(other, (3000, 4000))
        os.utime(left_catalog / "base" / "1.5.0" / "tree" / "nested" / "note.txt", (1, 2))
        os.utime(right_catalog / "base" / "1.5.0" / "tree" / "nested" / "note.txt", (8, 9))
        left = invoke(left_project, ["run"], left_catalog)
        right = invoke(right_project, ["run"], right_catalog)
        self.assertEqual(left.returncode, 0, left.stderr)
        self.assertEqual(right.returncode, 0, right.stderr)
        left_bytes = (left_project / "aura.lock").read_bytes()
        right_bytes = (right_project / "aura.lock").read_bytes()
        self.assertEqual(left_bytes, right_bytes)
        digest = canonical_tree_hash(left_catalog / "base" / "1.5.0" / "tree")
        self.assertIn(digest.encode(), left_bytes)
        second = invoke(left_project, ["run"], left_catalog)
        self.assertEqual(second.returncode, 0, second.stderr)
        self.assertEqual((left_project / "aura.lock").read_bytes(), left_bytes)

    def test_locked_and_frozen_flags(self) -> None:
        catalog = self.root / "catalog"
        self.write_release(catalog, "only", "1.0.0", commit(70), package_toml("only", "1.0.0"))
        self.write_release(catalog, "only", "1.1.0", commit(71), package_toml("only", "1.1.0"))
        project = self.root / "app"
        self.write_project(project, app_toml(git_dep("only", "^1.0")))
        ran = invoke(project, ["run"], catalog)
        self.assertEqual(ran.returncode, 0, ran.stderr)
        self.assertIn('version = "1.0.0"\n', (project / "aura.lock").read_text())
        locked = invoke(project, ["run", "--locked"], catalog)
        self.assertEqual(locked.returncode, 0, locked.stderr)
        self.assertIn("hello-lock", locked.stdout)
        frozen = invoke(project, ["run", "--frozen"], catalog)
        self.assertEqual(frozen.returncode, 0, frozen.stderr)
        before = (project / "aura.lock").read_bytes()
        (project / "aura.toml").write_text(app_toml(git_dep("only", "=1.1.0")))
        denied = invoke(project, ["run", "--locked"], catalog)
        self.assertNotEqual(denied.returncode, 0)
        self.assertIn("does not match the manifest (--locked)", denied.stderr)
        self.assertNotIn("hello-lock", denied.stdout)
        self.assertEqual((project / "aura.lock").read_bytes(), before)
        held = invoke(project, ["run", "--frozen"], catalog)
        self.assertNotEqual(held.returncode, 0)
        self.assertIn("does not match the manifest (--frozen", held.stderr)
        self.assertEqual((project / "aura.lock").read_bytes(), before)
        (project / "aura.lock").unlink()
        missing_frozen = invoke(project, ["run", "--frozen"], catalog)
        self.assertNotEqual(missing_frozen.returncode, 0)
        self.assertIn("aura.lock is required by --frozen", missing_frozen.stderr)
        self.assertFalse((project / "aura.lock").exists())
        missing_locked = invoke(project, ["run", "--locked"], catalog)
        self.assertNotEqual(missing_locked.returncode, 0)
        self.assertIn("aura.lock is required by --locked", missing_locked.stderr)
        self.assertFalse((project / "aura.lock").exists())
        updated = invoke(project, ["run"], catalog)
        self.assertEqual(updated.returncode, 0, updated.stderr)
        self.assertIn('version = "1.1.0"\n', (project / "aura.lock").read_text())
        help_run = invoke(project, ["help", "run"])
        self.assertEqual(help_run.returncode, 0, help_run.stderr)
        self.assertIn("--locked", help_run.stdout)
        self.assertIn("--frozen", help_run.stdout)

    def test_no_catalog_still_runs(self) -> None:
        project = self.root / "git-app"
        self.write_project(project, app_toml(git_dep("base", "^1.0")))
        ran = invoke(project, ["run"])
        self.assertEqual(ran.returncode, 0, ran.stderr)
        self.assertIn("hello-lock", ran.stdout)
        self.assertFalse((project / "aura.lock").exists())

        pin = self.root / "pin"
        self.write_project(
            pin, 'name = "svc"\nentry = "main.aura"\npreset = "dev"\n\n[dependencies]\naura = "nightly"\n'
        )
        pinned = invoke(pin, ["run"])
        self.assertEqual(pinned.returncode, 0, pinned.stderr)
        self.assertIn("hello-lock", pinned.stdout)
        self.assertFalse((pin / "aura.lock").exists())

        lib = self.root / "vendor" / "mylib"
        lib.mkdir(parents=True)
        (lib / "aura.toml").write_text(package_toml("mylib", "0.1.0"))
        (lib / "lib.aura").write_text(";; mylib\n")
        os.chmod(lib / "lib.aura", 0o640)
        path_app = self.root / "path-app"
        self.write_project(
            path_app,
            'name = "app"\nentry = "main.aura"\npreset = "dev"\n\n[dependencies]\n'
            'mylib = { path = "../vendor/mylib" }\n',
        )
        path_run = invoke(path_app, ["run"])
        self.assertEqual(path_run.returncode, 0, path_run.stderr)
        path_text = (path_app / "aura.lock").read_text()
        self.assertIn('name = "mylib"\nversion = "0.1.0"\n', path_text)
        self.assertIn('source = "path+../vendor/mylib"\n', path_text)
        digest = canonical_tree_hash(lib)
        self.assertIn(f'tree-hash = "{digest}"\n', path_text)
        before = path_text.encode()
        (lib / "lib.aura").write_text(";; changed\n")
        path_bad = invoke(path_app, ["run"])
        self.assertNotEqual(path_bad.returncode, 0)
        self.assertIn('tree-hash mismatch for "mylib" 0.1.0', path_bad.stderr)
        self.assertIn("expected sha256:", path_bad.stderr)
        self.assertIn("actual sha256:", path_bad.stderr)
        self.assertNotIn("hello-lock", path_bad.stdout)
        self.assertEqual((path_app / "aura.lock").read_bytes(), before)

        single = self.root / "single"
        self.write_project(single, app_toml(git_dep("base", "^1.0")))
        (single / "aura.lock").write_text("this is not a lock\n")
        ignored = invoke(single, ["main.aura"])
        self.assertEqual(ignored.returncode, 0, ignored.stderr)
        self.assertIn("hello-lock", ignored.stdout)
        rejected = invoke(single, ["run"])
        self.assertNotEqual(rejected.returncode, 0)
        self.assertIn("aura.lock", rejected.stderr)
        self.assertNotIn("hello-lock", rejected.stdout)


def load_tests(loader, tests, pattern):
    del loader, tests, pattern
    suite = unittest.TestSuite()
    for _issue, _title, spec in CASES:
        class_name, method_name = spec.split(".")
        suite.addTest(getattr(sys.modules[__name__], class_name)(method_name))
    return suite


if __name__ == "__main__":
    unittest.main()
