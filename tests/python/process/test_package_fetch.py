"""Process checks for the package cache, vendor directory, and require map.

The case table is the runner contract. Issue numbers stay in the rows,
so this banner names no issue.
"""

from __future__ import annotations

import hashlib
import os
import platform
import shutil
import stat
import subprocess
import sys
import tarfile
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tests" / "python"))

from _aura_harness import AURA_BIN  # noqa: E402
from lsp_protocol import Client  # noqa: E402

PROCESS_THEME = "package cache"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 180
CASES = (
    (
        5696,
        "empty cache fetches two git packages and vendor runs offline",
        "PackageFetch.test_empty_cache_fetches_two_packages_and_vendor_runs_offline",
    ),
    (5696, "tampered cache is refused", "PackageFetch.test_tampered_cache_is_refused"),
    (
        5696,
        "lsp jumps to a definition inside a package",
        "PackageFetch.test_lsp_jumps_to_a_package_definition",
    ),
    (
        5696,
        "mirror rewrites a github source and vendors the native artifact",
        "PackageFetch.test_mirror_rewrites_github_and_vendors_native",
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
)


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


def host_target() -> str:
    mach = platform.machine().lower()
    if mach == "arm64":
        mach = "aarch64"
    if mach == "amd64":
        mach = "x86_64"
    return f"{platform.system().lower()}-{mach}-gnu"


def file_url(path: Path) -> str:
    return "file://" + path.resolve().as_posix()


def force_rmtree(path: Path) -> None:
    if not path.exists():
        return
    for dirpath, dirnames, filenames in os.walk(path):
        os.chmod(dirpath, 0o755)
        for name in dirnames:
            os.chmod(Path(dirpath) / name, 0o755)
        for name in filenames:
            mode = 0o755 if os.path.isdir(Path(dirpath) / name) else 0o644
            os.chmod(Path(dirpath) / name, mode)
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


def commit_repo(repo: Path) -> str:
    git(repo, "init", "-b", "main")
    git(repo, "add", ".")
    git(repo, "commit", "-m", "init")
    git(repo, "tag", "v1.0.0")
    return git(repo, "rev-parse", "HEAD")


def lock_package(
    name: str,
    source: str,
    commit: str,
    tree_hash: str,
    native: tuple[str, str, str] | None = None,
) -> str:
    text = (
        "[[package]]\n"
        f'name = "{name}"\n'
        'version = "1.0.0"\n'
        f'source = "{source}"\n'
        f'commit = "{commit}"\n'
        f'tree-hash = "{tree_hash}"\n'
    )
    if native is not None:
        target, url, digest = native
        text += f'[[package.native]]\ntarget = "{target}"\nurl = "{url}"\nsha256 = "{digest}"\n'
    return text


def write_project(project: Path, deps: str, program: str, lock: str) -> None:
    project.mkdir(parents=True)
    (project / "aura.toml").write_text('name = "app"\nentry = "main.aura"\npreset = "dev"\n\n[dependencies]\n' + deps)
    (project / "main.aura").write_text(program)
    (project / "aura.lock").write_text("version = 1\n\n" + lock)


class PackageFetch(unittest.TestCase):
    def setUp(self) -> None:
        self.root = Path(tempfile.mkdtemp(prefix="pkg-fetch-"))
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
            timeout=60,
        )

    def test_empty_cache_fetches_two_packages_and_vendor_runs_offline(self) -> None:
        left = self.root / "repos" / "left"
        right = self.root / "repos" / "right"
        (left / "std").mkdir(parents=True)
        (left / "greet.aura").write_text('(export greet)\n(define (greet) "hello-left")\n')
        (left / "std" / "list.aura").write_text('(display "FAKE-STD")\n(define (foldr) "fake")\n')
        right.mkdir()
        (right / "side.aura").write_text('(export side)\n(define (side) "hello-right")\n')
        left_sha = commit_repo(left)
        right_sha = commit_repo(right)
        project = self.root / "app"
        program = (
            '(require "std/list" all:)\n'
            '(require "left/greet" all:)\n'
            '(require "right/side" all:)\n'
            "(display (procedure? foldr))\n"
            "(display (greet))\n"
            "(display (side))\n"
            "(newline)\n"
        )
        deps = (
            f'left = {{ git = "{file_url(left)}", version = "=1.0.0" }}\n'
            f'right = {{ git = "{file_url(right)}", version = "=1.0.0" }}\n'
        )
        write_project(
            project,
            deps,
            program,
            lock_package("left", "git+" + file_url(left), left_sha, canonical_tree_hash(left))
            + "\n"
            + lock_package("right", "git+" + file_url(right), right_sha, canonical_tree_hash(right)),
        )

        first = self.invoke(project, ["run", "--quiet"])
        self.assertEqual(first.returncode, 0, first.stderr)
        self.assertIn("#t", first.stdout)
        self.assertIn("hello-left", first.stdout)
        self.assertIn("hello-right", first.stdout)
        self.assertNotIn("FAKE-STD", first.stdout)
        self.assertTrue((self.home / ".aura" / "pkg" / "left").is_dir())
        self.assertTrue((self.home / ".aura" / "pkg" / "right").is_dir())

        force_rmtree(self.home / ".aura")
        missed = self.invoke(project, ["run", "--quiet"], AURA_PKG_OFFLINE="1")
        self.assertNotEqual(missed.returncode, 0, missed.stdout)
        self.assertIn("not in the vendor directory or the cache (offline)", missed.stderr)
        self.assertNotIn("hello-left", missed.stdout)

        again = self.invoke(project, ["run", "--quiet"])
        self.assertEqual(again.returncode, 0, again.stderr)
        self.assertIn("hello-left", again.stdout)

        vendored = self.invoke(project, ["vendor"])
        self.assertEqual(vendored.returncode, 0, vendored.stderr)
        manifest = (project / "vendor" / "MANIFEST").read_text()
        self.assertIn('name = "left"', manifest)
        self.assertIn('name = "right"', manifest)

        force_rmtree(self.home / ".aura")
        force_rmtree(self.root / "repos")
        offline = self.invoke(project, ["run", "--quiet"], AURA_PKG_OFFLINE="1")
        self.assertEqual(offline.returncode, 0, offline.stderr)
        self.assertIn("#t", offline.stdout)
        self.assertIn("hello-left", offline.stdout)
        self.assertIn("hello-right", offline.stdout)
        self.assertNotIn("FAKE-STD", offline.stdout)

    def test_tampered_cache_is_refused(self) -> None:
        repo = self.root / "repos" / "left"
        repo.mkdir(parents=True)
        (repo / "greet.aura").write_text('(export greet)\n(define (greet) "hello-left")\n')
        sha = commit_repo(repo)
        project = self.root / "app"
        program = '(require "left/greet" all:)\n(display (greet))\n(newline)\n'
        write_project(
            project,
            f'left = {{ git = "{file_url(repo)}", version = "=1.0.0" }}\n',
            program,
            lock_package("left", "git+" + file_url(repo), sha, canonical_tree_hash(repo)),
        )
        first = self.invoke(project, ["run", "--quiet"])
        self.assertEqual(first.returncode, 0, first.stderr)
        self.assertIn("hello-left", first.stdout)
        cached = next((self.home / ".aura" / "pkg" / "left").glob("1.0.0-*/greet.aura"))
        os.chmod(cached, 0o644)
        cached.write_text("TAMPERED\n")
        lock_bytes = (project / "aura.lock").read_bytes()

        refused = self.invoke(project, ["run", "--quiet"])
        self.assertNotEqual(refused.returncode, 0)
        self.assertIn('tree-hash mismatch for "left"', refused.stderr)
        self.assertIn("expected sha256:", refused.stderr)
        self.assertIn("actual sha256:", refused.stderr)
        self.assertNotIn("hello-left", refused.stdout)
        self.assertEqual((project / "aura.lock").read_bytes(), lock_bytes)
        self.assertEqual(cached.read_text(), "TAMPERED\n")

    def test_lsp_jumps_to_a_package_definition(self) -> None:
        repo = self.root / "repos" / "left"
        repo.mkdir(parents=True)
        (repo / "greet.aura").write_text('(export greet)\n(define (greet) "hello-left")\n')
        sha = commit_repo(repo)
        project = self.root / "app"
        program = '(require "left/greet" all:)\n(display (greet))\n(newline)\n'
        write_project(
            project,
            f'left = {{ git = "{file_url(repo)}", version = "=1.0.0" }}\n',
            program,
            lock_package("left", "git+" + file_url(repo), sha, canonical_tree_hash(repo)),
        )
        vendored = self.invoke(project, ["vendor"])
        self.assertEqual(vendored.returncode, 0, vendored.stderr)
        force_rmtree(self.home / ".aura")
        force_rmtree(self.root / "repos")

        saved = {key: os.environ.get(key) for key in (*_DROP, "HOME")}
        for key in _DROP:
            os.environ.pop(key, None)
        os.environ["HOME"] = str(self.home)
        os.environ["AURA_PKG_OFFLINE"] = "1"
        os.environ["AURA_PKG_PROJECT"] = str(project)
        uri = (project / "main.aura").as_uri()
        line = program.splitlines()[1]
        try:
            client = Client()
            client.initialize(root=project.as_uri())
            client.did_open(uri, program)
            target = client.definition(uri, 1, line.index("greet"))
            code, err = client.close()
        finally:
            for key, value in saved.items():
                if value is None:
                    os.environ.pop(key, None)
                else:
                    os.environ[key] = value
        self.assertEqual(code, 0, err)
        self.assertIsInstance(target, dict, (target, err))
        self.assertIn("vendor", target["uri"])
        self.assertIn("greet.aura", target["uri"])

    def test_mirror_rewrites_github_and_vendors_native(self) -> None:
        repo = self.root / "mirror" / "acme" / "leftpkg"
        (repo).mkdir(parents=True)
        (repo / "greet.aura").write_text('(export greet)\n(define (greet) "hello-mirror")\n')
        sha = commit_repo(repo)
        blob = b"pkg-native-blob"
        artifact = self.root / "blob.bin"
        artifact.write_bytes(blob)
        digest = hashlib.sha256(blob).hexdigest()
        target = host_target()
        project = self.root / "app"
        source = "https://github.com/acme/leftpkg"
        write_project(
            project,
            f'leftpkg = {{ git = "{source}", version = "=1.0.0" }}\n',
            '(require "leftpkg/greet" all:)\n(display (greet))\n(newline)\n',
            lock_package(
                "leftpkg",
                "git+" + source,
                sha,
                canonical_tree_hash(repo),
                (target, file_url(artifact), digest),
            ),
        )
        ran = self.invoke(project, ["run", "--quiet"], AURA_PKG_MIRROR=str(self.root / "mirror"))
        self.assertEqual(ran.returncode, 0, ran.stderr)
        self.assertIn("hello-mirror", ran.stdout)
        vendored = self.invoke(project, ["vendor"], AURA_PKG_MIRROR=str(self.root / "mirror"))
        self.assertEqual(vendored.returncode, 0, vendored.stderr)
        copied = project / "vendor" / "leftpkg.native" / target
        self.assertTrue(copied.is_file(), vendored.stderr)
        self.assertEqual(copied.read_bytes(), blob)
        manifest = (project / "vendor" / "MANIFEST").read_text()
        self.assertIn(f'target = "{target}"', manifest)
        self.assertIn(f'sha256 = "{digest}"', manifest)


def load_tests(loader, tests, pattern):
    del loader, tests, pattern
    suite = unittest.TestSuite()
    for _issue, _title, spec in CASES:
        class_name, method_name = spec.split(".")
        suite.addTest(getattr(sys.modules[__name__], class_name)(method_name))
    return suite


if __name__ == "__main__":
    unittest.main()
