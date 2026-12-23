"""Process checks for how package sources are fetched.

The case table is the runner contract. Issue numbers stay in the rows,
so this banner names no issue.
"""

from __future__ import annotations

import io
import os
import socket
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
sys.path.insert(0, str(Path(__file__).resolve().parent))

from _aura_harness import AURA_BIN  # noqa: E402
from test_package_fetch import (  # noqa: E402
    _DROP,
    canonical_tree_hash,
    commit_repo,
    file_url,
    force_rmtree,
    lock_package,
    write_project,
)

PROCESS_THEME = "package fetch guard"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 180
CASES = (
    (5816, "manifest refuses option-like git urls", "FetchGuard.test_manifest_refuses_dash_url"),
    (5816, "lockfile option-like source is refused before any child", "FetchGuard.test_lock_dash_source_refused"),
    (5816, "hung source times out with the limit and no leftover child", "FetchGuard.test_hung_source_times_out"),
    (5816, "unsafe source tarballs are refused before extraction", "FetchGuard.test_unsafe_tarballs_refused"),
    (5816, "plain http source is refused with the opt-in", "FetchGuard.test_plain_http_refused"),
    (5816, "fetch output never follows a pre-placed tmp symlink", "FetchGuard.test_tmp_symlink_not_followed"),
)

PROGRAM = '(require "dep/m" all:)\n(display (hello))\n(newline)\n'
ZERO = "0" * 40
FAKE_TREE = "sha256:" + "0" * 64


def processes_mentioning(needle: str) -> list[str]:
    found: list[str] = []
    for entry in Path("/proc").iterdir():
        if not entry.name.isdigit():
            continue
        try:
            cmdline = (entry / "cmdline").read_bytes().replace(b"\0", b" ").decode(errors="replace")
        except OSError:
            continue
        if needle in cmdline and str(os.getpid()) != entry.name:
            found.append(f"{entry.name}: {cmdline}")
    return found


class FetchGuard(unittest.TestCase):
    def setUp(self) -> None:
        self.root = Path(tempfile.mkdtemp(prefix="pkg-guard-"))
        self.home = self.root / "home"
        self.home.mkdir()
        self.marker = self.root / "pwned"

    def tearDown(self) -> None:
        force_rmtree(self.root)

    def invoke(self, cwd: Path, args: list[str], timeout: int = 60, **extra: str):
        env = dict(os.environ)
        for key in (*_DROP, "AURA_PKG_ALLOW_INSECURE", "AURA_PKG_TIMEOUT", "AURA_PKG_MAX_BYTES", "AURA_PKG_MAX_FILES"):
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
            timeout=timeout,
        )

    def project(self, name: str, git_url: str, source: str, tree: str = FAKE_TREE, commit: str = ZERO) -> Path:
        project = self.root / name
        deps = f'dep = {{ git = "{git_url}", version = "=1.0.0" }}\n'
        write_project(project, deps, PROGRAM, lock_package("dep", source, commit, tree))
        return project

    def good_repo(self) -> tuple[Path, str]:
        repo = self.root / "repos" / "dep"
        repo.mkdir(parents=True)
        (repo / "m.aura").write_text('(export hello)\n(define (hello) "hello-dep")\n')
        return repo, commit_repo(repo)

    def test_manifest_refuses_dash_url(self) -> None:
        for url in (f"--upload-pack=touch {self.marker}://y", f"--upload-pack=touch${{IFS}}{self.marker}://y"):
            project = self.project("app" + str(len(url)), url, "git+" + url)
            ran = self.invoke(project, ["run", "--quiet"])
            self.assertNotEqual(ran.returncode, 0, ran.stdout)
            self.assertIn("must not start with '-'", ran.stderr)
            self.assertFalse(self.marker.exists())

    def test_lock_dash_source_refused(self) -> None:
        repo, _sha = self.good_repo()
        evil = f"--upload-pack=touch${{IFS}}{self.marker}://y"
        project = self.project("app", file_url(repo), "git+" + evil)
        ran = self.invoke(project, ["run", "--quiet"])
        self.assertNotEqual(ran.returncode, 0, ran.stdout)
        self.assertNotIn("hello-dep", ran.stdout)
        self.assertFalse(self.marker.exists())
        self.assertRegex(ran.stderr, r"starts with '-'|does not match|lock")

    def test_hung_source_times_out(self) -> None:
        server = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        server.bind(("127.0.0.1", 0))
        server.listen(8)
        port = server.getsockname()[1]
        held: list[socket.socket] = []
        stop = threading.Event()

        def hold() -> None:
            server.settimeout(0.2)
            while not stop.is_set():
                try:
                    conn, _ = server.accept()
                    held.append(conn)
                except OSError:
                    continue

        thread = threading.Thread(target=hold, daemon=True)
        thread.start()
        try:
            url = f"https://127.0.0.1:{port}/hung/dep"
            project = self.project("app", url, "git+" + url)
            start = time.monotonic()
            ran = self.invoke(project, ["run", "--quiet"], AURA_PKG_TIMEOUT="2")
            elapsed = time.monotonic() - start
            self.assertNotEqual(ran.returncode, 0, ran.stdout)
            self.assertIn("timed out after 2s", ran.stderr)
            self.assertIn("AURA_PKG_TIMEOUT", ran.stderr)
            self.assertLess(elapsed, 20.0, ran.stderr)
            wait_utils.pause_for(0.3)
            self.assertEqual(processes_mentioning(f"127.0.0.1:{port}"), [])
        finally:
            stop.set()
            thread.join()
            for conn in held:
                conn.close()
            server.close()

    def make_tarball(self, name: str, members: list[tarfile.TarInfo], data: dict[str, bytes]) -> Path:
        path = self.root / "tarballs" / name
        path.parent.mkdir(parents=True, exist_ok=True)
        with tarfile.open(path, "w:gz", format=tarfile.GNU_FORMAT) as tar:
            for info in members:
                payload = data.get(info.name)
                tar.addfile(info, io.BytesIO(payload) if payload is not None else None)
        return path

    def file_member(self, name: str, payload: bytes, data: dict[str, bytes]) -> tarfile.TarInfo:
        info = tarfile.TarInfo(name)
        info.size = len(payload)
        data[name] = payload
        return info

    def test_unsafe_tarballs_refused(self) -> None:
        outside = self.root / "escaped.txt"
        absolute = self.root / "absolute.txt"
        data: dict[str, bytes] = {}
        ok_member = self.file_member("dep/m.aura", b'(export hello)\n(define (hello) "x")\n', data)
        link = tarfile.TarInfo("dep/link")
        link.type = tarfile.SYMTYPE
        link.linkname = "/etc/passwd"
        hard = tarfile.TarInfo("dep/hard")
        hard.type = tarfile.LNKTYPE
        hard.linkname = "dep/m.aura"
        cases = {
            "dotdot.tar.gz": ([ok_member, self.file_member("../escaped.txt", b"x", data)], "unsafe member name"),
            "absolute.tar.gz": ([ok_member, self.file_member(str(absolute), b"x", data)], "unsafe member name"),
            "symlink.tar.gz": ([ok_member, link], "symbolic link"),
            "hardlink.tar.gz": ([ok_member, hard], "hard link"),
            "bomb.tar.gz": ([ok_member, self.file_member("dep/big.bin", b"\0" * 200_000, data)], "AURA_PKG_MAX_BYTES"),
        }
        for name, (members, expect) in cases.items():
            with self.subTest(name=name):
                tarball = self.make_tarball(name, members, data)
                project = self.project("app-" + name.split(".")[0], file_url(tarball), "git+" + file_url(tarball))
                ran = self.invoke(project, ["run", "--quiet"], AURA_PKG_MAX_BYTES="100000")
                self.assertNotEqual(ran.returncode, 0, ran.stdout)
                self.assertIn(expect, ran.stderr)
                self.assertFalse(outside.exists())
                self.assertFalse(absolute.exists())
                cache = self.home / ".aura" / "pkg" / "dep"
                self.assertFalse(any(cache.rglob("big.bin")) if cache.exists() else False)

        many = [self.file_member(f"dep/f{i}.aura", b";\n", data) for i in range(30)]
        tarball = self.make_tarball("many.tar.gz", many, data)
        project = self.project("app-many", file_url(tarball), "git+" + file_url(tarball))
        ran = self.invoke(project, ["run", "--quiet"], AURA_PKG_MAX_FILES="10")
        self.assertNotEqual(ran.returncode, 0, ran.stdout)
        self.assertIn("AURA_PKG_MAX_FILES", ran.stderr)

    def test_plain_http_refused(self) -> None:
        url = "http://127.0.0.1:1/dep"
        project = self.project("app", url, "git+" + url)
        ran = self.invoke(project, ["run", "--quiet"])
        self.assertNotEqual(ran.returncode, 0, ran.stdout)
        self.assertIn("AURA_PKG_ALLOW_INSECURE=1", ran.stderr)

    def test_tmp_symlink_not_followed(self) -> None:
        repo, sha = self.good_repo()
        tmp = self.root / "tmp"
        tmp.mkdir()
        victim = self.root / "victim.txt"
        victim.write_text("untouched\n")
        for name in ("aura-pkg-out", "aura-pkg-err", "out", "err"):
            (tmp / name).symlink_to(victim)
        project = self.project("app", file_url(repo), "git+" + file_url(repo), canonical_tree_hash(repo), sha)
        ran = self.invoke(project, ["run", "--quiet"], TMPDIR=str(tmp))
        self.assertEqual(ran.returncode, 0, ran.stderr)
        self.assertIn("hello-dep", ran.stdout)
        self.assertEqual(victim.read_text(), "untouched\n")
        # The pre-placed links are still links to the victim, and no capture
        # directory (aura-pkg-XXXXXX) is left behind. Other runtime files in
        # TMPDIR (for example the audit log) are not the fetch's business.
        for name in ("aura-pkg-out", "aura-pkg-err", "out", "err"):
            self.assertTrue((tmp / name).is_symlink(), name)
        leftovers = sorted(p.name for p in tmp.iterdir() if p.name.startswith("aura-pkg-") and not p.is_symlink())
        self.assertEqual(leftovers, [])


def load_tests(loader, tests, pattern):
    del loader, tests, pattern
    suite = unittest.TestSuite()
    for _issue, _title, spec in CASES:
        class_name, method_name = spec.split(".")
        suite.addTest(getattr(sys.modules[__name__], class_name)(method_name))
    return suite


if __name__ == "__main__":
    unittest.main()
