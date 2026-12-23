"""Process checks for the package cache, vendor directory, and require map.

The case table is the runner contract. Issue numbers stay in the rows,
so this banner names no issue.
"""

from __future__ import annotations

import hashlib
import json
import os
import platform
import shutil
import signal
import stat
import subprocess
import sys
import tarfile
import tempfile
import threading
import time
import unittest
from pathlib import Path

import wait_utils

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tests" / "python"))

from _aura_harness import AURA_BIN  # noqa: E402
from lsp_protocol import Client  # noqa: E402

PROCESS_THEME = "package cache"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 360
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
    (
        5812,
        "eight concurrent adds keep a parseable lock",
        "PackageCacheAdmin.test_concurrent_adds_keep_a_parseable_lock",
    ),
    (
        5812,
        "two fetches of one package share a single cache entry",
        "PackageCacheAdmin.test_two_fetches_share_one_cache_entry",
    ),
    (
        5812,
        "prune removes a dead install dir and an old entry",
        "PackageCacheAdmin.test_prune_tmp_removes_a_dead_install_dir",
    ),
    (
        5812,
        "clean refetches and verify reports a tampered entry",
        "PackageCacheAdmin.test_clean_fetches_again_and_verify_sees_tampering",
    ),
    (
        5812,
        "a killed flock holder releases the project lock",
        "PackageCacheAdmin.test_killed_holder_releases_the_project_lock",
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
    # os.chmod follows symlinks: a fixture symlink (a PATH stand-in for sh, an
    # unsafe tarball member) would chmod its target outside the tree. Skip them.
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
            timeout=wait_utils.scaled_timeout(60),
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


_HOLDER = r"""
import fcntl, os, sys, time
path = sys.argv[1]
os.makedirs(os.path.dirname(path), exist_ok=True)
fd = os.open(path, os.O_RDWR | os.O_CREAT, 0o644)
try:
    fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
except BlockingIOError:
    print("busy", flush=True)
    sys.exit(1)
os.ftruncate(fd, 0)
os.write(fd, str(os.getpid()).encode() + b"\n")
print("ready", flush=True)
wait_utils.pause_for(120)
"""


def lock_parseable(text: str) -> bool:
    """A renamed aura.lock is complete: header, trailing newline, and full package rows."""
    if not text.startswith("version = 1\n") or not text.endswith("\n"):
        return False
    current: dict[str, str] | None = None
    blocks: list[dict[str, str]] = []
    for line in text.splitlines():
        if line == "[[package]]":
            if current is not None:
                blocks.append(current)
            current = {}
            continue
        if line.startswith("[["):
            if current is not None:
                blocks.append(current)
                current = None
            continue
        if current is None or "=" not in line:
            continue
        key, value = line.split("=", 1)
        current[key.strip()] = value.strip().strip('"')
    if current is not None:
        blocks.append(current)
    for block in blocks:
        for key in ("name", "version", "source", "tree-hash"):
            if not block.get(key):
                return False
    return True


def leftover_temps(root: Path) -> list[Path]:
    found: list[Path] = []
    for dirpath, dirnames, filenames in os.walk(root):
        for name in dirnames + filenames:
            if ".tmp-" in name:
                found.append(Path(dirpath) / name)
    return found


def pid_alive(pid: int) -> bool:
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    return True


class PackageCacheAdmin(unittest.TestCase):
    def setUp(self) -> None:
        self.root = Path(tempfile.mkdtemp(prefix="pkg-cache-admin-"))
        self.home = self.root / "home"
        self.home.mkdir()
        self.index = self.root / "index"
        self.index.mkdir()
        (self.index / "config.json").write_text('{"version":1,"dl-mirror":[],"keys":[]}\n')
        self.holder: subprocess.Popen[str] | None = None

    def tearDown(self) -> None:
        self.stop_holder()
        force_rmtree(self.root)

    def stop_holder(self) -> None:
        holder = self.holder
        self.holder = None
        if holder is None:
            return
        if holder.poll() is None:
            holder.kill()
            holder.wait(timeout=wait_utils.scaled_timeout(5))
        if holder.stdout is not None:
            holder.stdout.close()
        if holder.stderr is not None:
            holder.stderr.close()

    def aura(self, cwd: Path, *args: str, timeout: int = 90) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [str(AURA_BIN), *args],
            cwd=cwd,
            capture_output=True,
            text=True,
            env=self.env(),
            timeout=timeout,
        )

    def ok(self, cwd: Path, *args: str, timeout: int = 90) -> str:
        ran = self.aura(cwd, *args, timeout=timeout)
        self.assertEqual(ran.returncode, 0, f"aura {' '.join(args)}\n{ran.stdout}\n{ran.stderr}")
        return ran.stdout

    def env(self) -> dict[str, str]:
        env = dict(os.environ)
        for key in (*_DROP, "AURA_PKG_INDEX"):
            env.pop(key, None)
        env["HOME"] = str(self.home)
        env["AURA_RUNTIME_DIR"] = str(ROOT)
        env["AURA_PKG_INDEX"] = str(self.index)
        return env

    def release(self, name: str, version: str, word: str) -> None:
        repo = self.root / "repos" / name
        repo.mkdir(parents=True)
        (repo / "aura.toml").write_text(
            f'name = "{name}"\nentry = "hello.aura"\n\n[package]\nname = "{name}"\nversion = "{version}"\n'
        )
        (repo / "hello.aura").write_text(f'(export {name}-hello)\n(define ({name}-hello) "{word}")\n')
        git(repo, "init", "-q", "-b", "main")
        git(repo, "add", ".")
        git(repo, "commit", "-q", "-m", version)
        git(repo, "tag", f"v{version}")
        self.ok(repo, "publish", "--index", str(self.index))

    def app(self) -> Path:
        self.ok(self.root, "new", "app", "app")
        project = self.root / "app"
        (project / "main.aura").write_text('(display "ok")\n(newline)\n')
        return project

    def cache_entries(self) -> list[dict[str, object]]:
        payload = json.loads(self.ok(self.root, "cache", "ls", "--json"))
        self.assertEqual(payload["command"], "cache ls")
        self.assertTrue(payload["ok"])
        entries = payload["entries"]
        self.assertIsInstance(entries, list)
        return entries

    def test_concurrent_adds_keep_a_parseable_lock(self) -> None:
        for index in range(8):
            self.release(f"pkg{index}", "0.1.0", f"word-{index}")
        project = self.app()
        bad: list[str] = []
        stop = threading.Event()

        def sample() -> None:
            path = project / "aura.lock"
            while not stop.is_set():
                try:
                    text = path.read_text()
                except FileNotFoundError:
                    text = None
                if text is not None and not lock_parseable(text) and len(bad) < 3:
                    bad.append(text)
                stop.wait(0.01)

        thread = threading.Thread(target=sample, daemon=True)
        thread.start()
        procs = [
            subprocess.Popen(
                [str(AURA_BIN), "add", f"pkg{index}", "--json"],
                cwd=project,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                env=self.env(),
            )
            for index in range(8)
        ]
        finished: list[tuple[int, str, str, int]] = []
        try:
            for index, proc in enumerate(procs):
                stdout, stderr = proc.communicate(timeout=wait_utils.scaled_timeout(90))
                finished.append((index, stdout, stderr, proc.returncode))
        finally:
            stop.set()
            thread.join(timeout=wait_utils.scaled_timeout(2))
            for proc in procs:
                if proc.poll() is None:
                    proc.kill()
        self.assertEqual(bad, [], bad)
        succeeded: list[str] = []
        for index, stdout, stderr, code in finished:
            if code == 0:
                succeeded.append(f"pkg{index}")
                self.assertIn(f"pkg{index}", stdout)
            else:
                self.assertIn("lock busy", stderr, f"pkg{index}\n{stdout}\n{stderr}")
        self.assertTrue(succeeded, finished)
        text = (project / "aura.lock").read_text()
        self.assertTrue(lock_parseable(text), text)
        for name in succeeded:
            self.assertIn(f'name = "{name}"', text)
        self.assertEqual(leftover_temps(project), [])
        self.assertTrue((project / ".aura" / "pkg.flock").is_file())

    def test_two_fetches_share_one_cache_entry(self) -> None:
        self.release("greeter", "0.1.0", "hi")
        project = self.app()
        self.ok(project, "add", "greeter")
        self.ok(self.root, "cache", "clean")
        procs = [
            subprocess.Popen(
                [str(AURA_BIN), "fetch", "--json"],
                cwd=project,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                env=self.env(),
            )
            for _ in range(2)
        ]
        outputs: list[tuple[str, str, int]] = []
        for proc in procs:
            stdout, stderr = proc.communicate(timeout=wait_utils.scaled_timeout(90))
            outputs.append((stdout, stderr, proc.returncode))
        for stdout, stderr, code in outputs:
            self.assertEqual(code, 0, stdout + stderr)
            self.assertTrue(json.loads(stdout)["ok"])
        entries = self.cache_entries()
        self.assertEqual(len(entries), 1)
        self.assertEqual(entries[0]["name"], "greeter")
        self.assertEqual(leftover_temps(self.home / ".aura" / "pkg"), [])

    def test_prune_tmp_removes_a_dead_install_dir(self) -> None:
        self.release("greeter", "0.1.0", "hi")
        project = self.app()
        self.ok(project, "add", "greeter")
        entries = self.cache_entries()
        self.assertEqual(len(entries), 1)
        entry_dir = Path(str(entries[0]["path"]))
        self.assertTrue(entry_dir.is_dir())
        used = Path(str(entry_dir) + ".used")
        self.assertTrue(used.is_file())
        temp = self.home / ".aura" / "pkg" / ".tmp-99999-1"
        temp.mkdir()
        if pid_alive(99999):
            when = time.time() - 7200
            os.utime(temp, (when, when))
        preview = self.ok(self.root, "cache", "prune", "--tmp", "--dry-run")
        self.assertIn("would remove", preview)
        self.assertIn(".tmp-99999-1", preview)
        self.assertTrue(temp.is_dir())
        self.assertTrue(entry_dir.is_dir())
        removed = self.ok(self.root, "cache", "prune", "--tmp")
        self.assertIn("removed", removed)
        self.assertIn(".tmp-99999-1", removed)
        self.assertFalse(temp.exists())
        self.assertTrue(entry_dir.is_dir())
        when = time.time() - 10 * 86400
        os.utime(used, (when, when))
        aged = self.ok(self.root, "cache", "prune", "--older-than", "7", "--dry-run")
        self.assertIn("would remove", aged)
        self.assertIn(entry_dir.name, aged)
        self.assertTrue(entry_dir.is_dir())
        self.ok(self.root, "cache", "prune", "--older-than", "7")
        self.assertFalse(entry_dir.exists())
        self.assertFalse(used.exists())
        self.assertEqual(self.cache_entries(), [])

    def test_clean_fetches_again_and_verify_sees_tampering(self) -> None:
        self.release("greeter", "0.1.0", "hi")
        project = self.app()
        self.ok(project, "add", "greeter")
        entries = self.cache_entries()
        self.assertEqual(len(entries), 1)
        entry = entries[0]
        self.assertEqual(entry["name"], "greeter")
        self.assertEqual(entry["version"], "0.1.0")
        self.assertIsInstance(entry["hash"], str)
        self.assertTrue(str(entry["hash"]).startswith("sha256:"))
        self.assertGreater(int(str(entry["bytes"])), 0)
        self.assertRegex(str(entry["used"]), r"^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}Z$")
        self.assertIn(str(entry["hash"]), (project / "aura.lock").read_text())
        cleaned = json.loads(self.ok(self.root, "cache", "clean", "--json"))
        self.assertEqual(cleaned["command"], "cache clean")
        self.assertTrue(cleaned["removed"])
        self.assertEqual(self.cache_entries(), [])
        fetched = json.loads(self.ok(project, "fetch", "--json"))
        self.assertTrue(fetched["ok"])
        verified = json.loads(self.ok(self.root, "cache", "verify", "--json"))
        self.assertTrue(verified["ok"])
        self.assertEqual(len(verified["entries"]), 1)
        self.assertTrue(verified["entries"][0]["ok"])
        entry_dir = Path(str(verified["entries"][0]["path"]))
        hello = entry_dir / "hello.aura"
        os.chmod(hello, 0o644)
        data = bytearray(hello.read_bytes())
        self.assertGreater(len(data), 0)
        data[0] ^= 0x01
        hello.write_bytes(data)
        bad = self.aura(self.root, "cache", "verify", "--json")
        self.assertNotEqual(bad.returncode, 0)
        self.assertIn("tampered", bad.stderr)
        payload = json.loads(bad.stdout)
        self.assertFalse(payload["ok"])
        self.assertFalse(payload["entries"][0]["ok"])
        self.assertTrue(entry_dir.is_dir())
        self.assertTrue(hello.is_file())

    def test_killed_holder_releases_the_project_lock(self) -> None:
        self.release("greeter", "0.1.0", "hi")
        project = self.app()
        flock_path = project / ".aura" / "pkg.flock"
        self.holder = subprocess.Popen(
            [sys.executable, "-c", _HOLDER, str(flock_path)],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        assert self.holder.stdout is not None
        ready = self.holder.stdout.readline().strip()
        self.assertEqual(ready, "ready", self.holder.stderr.read() if self.holder.poll() else ready)
        busy = self.aura(project, "add", "greeter", timeout=wait_utils.scaled_timeout(40))
        self.assertNotEqual(busy.returncode, 0, busy.stdout + busy.stderr)
        self.assertIn("lock busy", busy.stderr)
        self.assertIn(str(self.holder.pid), busy.stderr)
        holder_pid = self.holder.pid
        os.kill(holder_pid, signal.SIGKILL)
        self.holder.wait(timeout=wait_utils.scaled_timeout(5))
        self.stop_holder()
        self.ok(project, "add", "greeter")
        text = (project / "aura.lock").read_text()
        self.assertTrue(lock_parseable(text), text)
        self.assertIn('name = "greeter"', text)


def load_tests(loader, tests, pattern):
    del loader, tests, pattern
    suite = unittest.TestSuite()
    for _issue, _title, spec in CASES:
        class_name, method_name = spec.split(".")
        suite.addTest(getattr(sys.modules[__name__], class_name)(method_name))
    return suite


if __name__ == "__main__":
    unittest.main()
