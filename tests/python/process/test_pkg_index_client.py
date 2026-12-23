"""Remote package index client.

The case table is the runner contract. Issue numbers stay in the rows,
so this banner names no issue. The happy path serves the index with
``python3 -m http.server``. Status 304, a truncated body, and a dropped
connection use a stdlib ``http.server`` subclass because the stock handler
has no ETag.
"""

from __future__ import annotations

import hashlib
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import unquote

import wait_utils

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tests" / "python"))

from _aura_harness import AURA_BIN  # noqa: E402

PROCESS_THEME = "package index client"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 240
CASES = (
    (5811, "stock http.server: index update then add greeter", "IndexClient.test_stock_server_update_and_add"),
    (5811, "304 does not rewrite a cached index file", "IndexClient.test_not_modified_keeps_cached_bytes"),
    (
        5811,
        "offline reads the cache and names aura index update when it is missing",
        "IndexClient.test_offline_uses_only_the_cache",
    ),
    (
        5811,
        "a changed trust root is refused until index update --accept-keys",
        "IndexClient.test_key_change_needs_accept_keys",
    ),
    (
        5811,
        "a truncated or dropped body leaves the previous cache",
        "IndexClient.test_truncated_response_leaves_the_cache",
    ),
    (
        5811,
        "AURA_PKG_MIRROR rewrites the default GitHub index URL",
        "IndexClient.test_mirror_rewrites_the_github_index",
    ),
    (5811, "aura run does not contact the index", "IndexClient.test_run_does_not_contact_the_index"),
    (
        5811,
        "config.json packages replaces the compiled official list",
        "IndexClient.test_official_names_come_from_the_index",
    ),
)

KEY_A = "ed25519:" + ("ab" * 32)
KEY_B = "ed25519:" + ("cd" * 32)
GITHUB_INDEX = "https://github.com/cybrid-systems/aura-index"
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


def git(repo: Path, *args: str) -> None:
    subprocess.run(
        ["git", "-C", str(repo), "-c", "user.email=test@aura.local", "-c", "user.name=Aura Test", *args],
        check=True,
        capture_output=True,
        text=True,
    )


def write_config(root: Path, keys: list[str], packages: list[str] | None = None) -> None:
    obj: dict[str, object] = {"version": 1, "dl-mirror": [], "keys": keys}
    if packages is not None:
        obj["packages"] = packages
    (root / "config.json").write_text(json.dumps(obj) + "\n", encoding="utf-8")


def chmod_tree(root: Path) -> None:
    if not root.exists():
        return
    for dirpath, dirnames, _filenames in os.walk(root):
        os.chmod(dirpath, 0o755)
        for name in dirnames:
            os.chmod(Path(dirpath) / name, 0o755)


class IndexHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.0"

    def log_message(self, fmt: str, *args: object) -> None:
        del fmt, args

    def do_GET(self) -> None:  # noqa: N802
        server: IndexHTTPServer = self.server  # type: ignore[assignment]
        raw = unquote(self.path.split("?", 1)[0])
        rel = raw[1:] if raw.startswith("/") else raw
        path = Path(rel)
        if path.is_absolute() or ".." in path.parts:
            self._record(400, 0, rel)
            self._send(400, b"", None)
            return
        leaf = path.as_posix()
        if server.mode == "truncate" and leaf.endswith("config.json"):
            body = b'{"version":1'
            self._record(200, len(body), leaf)
            self._send(200, body, None)
            return
        if server.mode == "disconnect" and leaf.endswith("config.json"):
            self._record(200, 11, leaf)
            self.close_connection = True
            self.send_response(200)
            self.send_header("Content-Length", "8000")
            self.send_header("Connection", "close")
            self.end_headers()
            try:
                self.wfile.write(b'{"version":1')
                self.wfile.flush()
                self.connection.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            return
        target = server.root / path
        if not target.is_file():
            self._record(404, 0, leaf)
            self._send(404, b"", None)
            return
        data = target.read_bytes()
        etag = '"' + hashlib.sha256(data).hexdigest() + '"'
        inm = self.headers.get("If-None-Match")
        if isinstance(inm, str):
            inm = inm.strip()
        if inm == etag:
            self._record(304, 0, leaf, inm)
            self.send_response(304)
            self.send_header("ETag", etag)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        self._record(200, len(data), leaf, inm)
        self._send(200, data, etag)

    def _record(self, status: int, length: int, path: str, inm: str | None = None) -> None:
        server: IndexHTTPServer = self.server  # type: ignore[assignment]
        with server.lock:
            server.events.append({"status": status, "length": length, "path": path, "inm": inm})

    def _send(self, status: int, body: bytes, etag: str | None) -> None:
        self.send_response(status)
        if etag is not None:
            self.send_header("ETag", etag)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        self.end_headers()
        if body:
            self.wfile.write(body)


class IndexHTTPServer(ThreadingHTTPServer):
    allow_reuse_address = True
    daemon_threads = True

    def __init__(self, root: Path) -> None:
        self.root = root
        self.mode = "ok"
        self.events: list[dict[str, object]] = []
        self.lock = threading.Lock()
        super().__init__(("127.0.0.1", 0), IndexHandler)
        self.thread = threading.Thread(target=self.serve_forever, daemon=True)

    @property
    def url(self) -> str:
        return f"http://127.0.0.1:{self.server_address[1]}"


class IndexClient(unittest.TestCase):
    root: Path
    home: Path
    index: Path
    seq = 0

    @classmethod
    def setUpClass(cls) -> None:
        cls.root = Path(tempfile.mkdtemp(prefix="pkg-index-client-"))
        cls.home = cls.root / "home"
        cls.home.mkdir()
        cls.index = cls.root / "index"
        cls.index.mkdir()
        write_config(cls.index, [KEY_A])
        cls._publish(cls.index, "greeter", "0.1.0")

    @classmethod
    def tearDownClass(cls) -> None:
        chmod_tree(cls.root)
        shutil.rmtree(cls.root, ignore_errors=True)

    def setUp(self) -> None:
        cache = self.home / ".aura"
        if cache.exists():
            chmod_tree(cache)
            shutil.rmtree(cache)

    @classmethod
    def _publish(cls, index: Path, name: str, version: str) -> subprocess.CompletedProcess[str]:
        repo = cls.root / "repos" / name
        first = not repo.exists()
        repo.mkdir(parents=True, exist_ok=True)
        (repo / "aura.toml").write_text(
            f'name = "app"\nentry = "hello.aura"\n\n[package]\nname = "{name}"\nversion = "{version}"\n',
            encoding="utf-8",
        )
        (repo / "hello.aura").write_text(f'(export {name}-hello)\n(define ({name}-hello) "hi")\n', encoding="utf-8")
        if first:
            git(repo, "init", "-q", "-b", "main")
        git(repo, "add", ".")
        dirty = subprocess.run(
            ["git", "-C", str(repo), "status", "--porcelain"], check=True, capture_output=True, text=True
        )
        if dirty.stdout.strip():
            git(repo, "commit", "-q", "-m", version)
        git(repo, "tag", "-f", f"v{version}")
        return cls._run(repo, "publish", "--index", str(index))

    @classmethod
    def _run(cls, cwd: Path, *args: str, **extra: str) -> subprocess.CompletedProcess[str]:
        env = dict(os.environ)
        for key in _DROP:
            env.pop(key, None)
        env["HOME"] = str(cls.home)
        env["AURA_RUNTIME_DIR"] = str(ROOT)
        env.update(extra)
        return subprocess.run(
            [str(AURA_BIN), *args],
            cwd=cwd,
            capture_output=True,
            text=True,
            env=env,
            timeout=wait_utils.scaled_timeout(120),
        )

    def aura(self, cwd: Path, *args: str, **extra: str) -> subprocess.CompletedProcess[str]:
        return self._run(cwd, *args, **extra)

    def ok(self, cwd: Path, *args: str, **extra: str) -> subprocess.CompletedProcess[str]:
        ran = self.aura(cwd, *args, **extra)
        self.assertEqual(ran.returncode, 0, f"aura {' '.join(args)}\n{ran.stdout}\n{ran.stderr}")
        return ran

    def cache_for(self, source: str) -> Path:
        digest = hashlib.sha256(source.encode()).hexdigest()
        return self.home / ".aura" / "index" / digest

    def project(self, name: str, dependency: str | None = None) -> Path:
        IndexClient.seq += 1
        dest = self.root / "apps" / f"{name}-{IndexClient.seq}"
        dest.mkdir(parents=True)
        deps = 'aura = "dev"\n'
        if dependency is not None:
            deps += dependency + "\n"
        (dest / "aura.toml").write_text(
            f'name = "app"\nentry = "main.aura"\npreset = "dev"\n\n[dependencies]\n{deps}',
            encoding="utf-8",
        )
        (dest / "main.aura").write_text('(display "ok")\n(newline)\n', encoding="utf-8")
        return dest

    def copied_index(self) -> Path:
        IndexClient.seq += 1
        dest = self.root / "copies" / str(IndexClient.seq)
        shutil.copytree(self.index, dest)
        return dest

    def assert_no_scratch(self, cache: Path) -> None:
        if not cache.exists():
            return
        for path in cache.rglob("*"):
            self.assertNotIn(".partial", path.parts, path)
            self.assertFalse(path.name.endswith(".tmp"), path)
            self.assertFalse(path.name.endswith(".hdr"), path)

    def serve(self, root: Path) -> IndexHTTPServer:
        server = IndexHTTPServer(root)
        server.thread.start()
        deadline = time.time() + 5
        while time.time() < deadline:
            try:
                with socket.create_connection(("127.0.0.1", server.server_address[1]), 0.2):
                    return server
            except OSError:
                wait_utils.pause_for(0.05)
        self.stop(server)
        self.fail(f"{server.url} did not accept a connection")
        return server

    def stop(self, server: IndexHTTPServer) -> None:
        server.shutdown()
        server.server_close()
        server.thread.join(timeout=wait_utils.scaled_timeout(5))

    def stock(self, root: Path) -> tuple[subprocess.Popen[str], str]:
        last = "server did not start"
        for _ in range(5):
            with socket.socket() as sock:
                sock.bind(("127.0.0.1", 0))
                port = sock.getsockname()[1]
            proc = subprocess.Popen(
                [
                    sys.executable,
                    "-m",
                    "http.server",
                    str(port),
                    "--bind",
                    "127.0.0.1",
                    "--directory",
                    str(root),
                ],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.PIPE,
                text=True,
            )
            deadline = time.time() + 5
            up = False
            while time.time() < deadline:
                if proc.poll() is not None:
                    break
                try:
                    with socket.create_connection(("127.0.0.1", port), 0.2):
                        up = True
                        break
                except OSError:
                    wait_utils.pause_for(0.05)
            if up:
                return proc, f"http://127.0.0.1:{port}"
            err = ""
            if proc.stderr is not None:
                try:
                    err = proc.stderr.read()
                except Exception:
                    err = ""
            proc.kill()
            proc.wait(timeout=wait_utils.scaled_timeout(3))
            last = err or last
        self.fail(last)
        raise AssertionError(last)

    def stop_stock(self, proc: subprocess.Popen[str]) -> str:
        if proc.poll() is None:
            proc.terminate()
        try:
            _out, err = proc.communicate(timeout=wait_utils.scaled_timeout(3))
        except subprocess.TimeoutExpired:
            proc.kill()
            _out, err = proc.communicate()
        return err or ""

    def test_stock_server_update_and_add(self) -> None:
        index = self.copied_index()
        write_config(index, [KEY_A], ["aura-extra"])
        checked = subprocess.run(
            [sys.executable, str(CHECKER), str(index)],
            capture_output=True,
            text=True,
            timeout=wait_utils.scaled_timeout(120),
        )
        self.assertEqual(checked.returncode, 0, checked.stdout + checked.stderr)
        proc, url = self.stock(index)
        try:
            updated = self.ok(self.root, "index", "update", "--json", AURA_PKG_INDEX=url)
            report = json.loads(updated.stdout)
            self.assertEqual(list(report), ["command", "ok", "source", "cache", "files"])
            self.assertEqual(report["command"], "index update")
            self.assertIs(report["ok"], True)
            self.assertEqual(report["source"], url)
            self.assertEqual(Path(report["cache"]), self.cache_for(url))
            self.assertEqual(report["files"], [{"path": "config.json", "status": "fetched"}])
            self.assertIn("warning: index official packages differ from the built-in list", updated.stderr)
            self.assertIn("index: aura-extra", updated.stderr)
            self.assertIn("aura-pg", updated.stderr)
            self.assertEqual((self.cache_for(url) / "config.json").read_bytes(), (index / "config.json").read_bytes())
            project = self.project("stock")
            added = self.ok(project, "add", "greeter", AURA_PKG_INDEX=url)
            self.assertIn('name = "greeter"', (project / "aura.lock").read_text(encoding="utf-8"))
            self.assertIn("0.1.0", (project / "aura.lock").read_text(encoding="utf-8"))
            self.assertIn("added greeter", added.stdout)
        finally:
            log = self.stop_stock(proc)
        self.assertIn("GET /config.json", log)
        self.assertIn("GET /gr/ee/greeter", log)
        self.assertIn(" 200 ", log)

    def test_not_modified_keeps_cached_bytes(self) -> None:
        index = self.copied_index()
        server = self.serve(index)
        try:
            first = self.ok(self.root, "index", "update", AURA_PKG_INDEX=server.url)
            self.assertIn("fetched config.json", first.stdout)
            cache = self.cache_for(server.url) / "config.json"
            body = cache.read_bytes()
            second = self.ok(self.root, "index", "update", AURA_PKG_INDEX=server.url)
            self.assertIn("not-modified config.json", second.stdout)
            self.assertEqual(cache.read_bytes(), body)
            self.assertEqual(
                server.events,
                [
                    {"status": 200, "length": len(body), "path": "config.json", "inm": None},
                    {
                        "status": 304,
                        "length": 0,
                        "path": "config.json",
                        "inm": '"' + hashlib.sha256(body).hexdigest() + '"',
                    },
                ],
            )
            self.assert_no_scratch(self.cache_for(server.url))
        finally:
            self.stop(server)

    def test_offline_uses_only_the_cache(self) -> None:
        index = self.copied_index()
        server = self.serve(index)
        project = self.project("offline")
        try:
            missing = self.aura(project, "add", "greeter", "--offline", AURA_PKG_INDEX=server.url)
            self.assertNotEqual(missing.returncode, 0, missing.stdout + missing.stderr)
            self.assertIn("aura index update", missing.stderr)
            self.assertFalse((project / "aura.lock").exists())
            self.assertEqual(server.events, [])
            self.ok(self.root, "index", "update", AURA_PKG_INDEX=server.url)
            self.ok(project, "add", "greeter", AURA_PKG_INDEX=server.url)
            seen = len(server.events)
            cached = self.ok(self.root, "index", "update", "--offline", AURA_PKG_INDEX=server.url)
            self.assertIn("cached config.json", cached.stdout)
            self.assertEqual(len(server.events), seen)
            url = server.url
        finally:
            self.stop(server)
        other = self.project("offline-cached")
        added = self.ok(other, "add", "greeter", "--offline", AURA_PKG_INDEX=url)
        self.assertIn('name = "greeter"', (other / "aura.lock").read_text(encoding="utf-8"))
        self.assertIn("added greeter", added.stdout)

    def test_key_change_needs_accept_keys(self) -> None:
        index = self.copied_index()
        server = self.serve(index)
        project = self.project("keys")
        try:
            self.ok(self.root, "index", "update", AURA_PKG_INDEX=server.url)
            cache = self.cache_for(server.url) / "config.json"
            before = cache.read_bytes()
            self.assertIn(KEY_A, before.decode())
            write_config(index, [KEY_B])
            refused = self.aura(project, "add", "greeter", AURA_PKG_INDEX=server.url)
            self.assertNotEqual(refused.returncode, 0, refused.stdout + refused.stderr)
            self.assertIn("old fingerprint: " + KEY_A, refused.stderr)
            self.assertIn("new fingerprint: " + KEY_B, refused.stderr)
            self.assertIn("aura index update --accept-keys", refused.stderr)
            self.assertEqual(cache.read_bytes(), before)
            self.assertNotIn(KEY_B, cache.read_bytes().decode())
            self.assert_no_scratch(cache.parent)
            flagged = self.aura(project, "add", "greeter", "--accept-keys", AURA_PKG_INDEX=server.url)
            self.assertEqual(flagged.returncode, 2, flagged.stderr)
            self.assertEqual(cache.read_bytes(), before)
            accepted = self.ok(self.root, "index", "update", "--accept-keys", AURA_PKG_INDEX=server.url)
            self.assertIn("fetched config.json", accepted.stdout)
            self.assertIn(KEY_B, cache.read_text(encoding="utf-8"))
            self.assertNotIn(KEY_A, cache.read_text(encoding="utf-8"))
            self.ok(project, "add", "greeter", AURA_PKG_INDEX=server.url)
            self.assertIn('name = "greeter"', (project / "aura.lock").read_text(encoding="utf-8"))
        finally:
            self.stop(server)

    def test_truncated_response_leaves_the_cache(self) -> None:
        index = self.copied_index()
        server = self.serve(index)
        try:
            self.ok(self.root, "index", "update", AURA_PKG_INDEX=server.url)
            cache = self.cache_for(server.url) / "config.json"
            before = cache.read_bytes()
            server.mode = "truncate"
            truncated = self.aura(self.root, "index", "update", AURA_PKG_INDEX=server.url)
            self.assertNotEqual(truncated.returncode, 0, truncated.stdout)
            self.assertIn("truncated or not JSON", truncated.stderr)
            self.assertEqual(cache.read_bytes(), before)
            self.assert_no_scratch(cache.parent)
            seen = len(server.events)
            offline = self.ok(self.root, "index", "update", "--offline", AURA_PKG_INDEX=server.url)
            self.assertIn("cached config.json", offline.stdout)
            self.assertEqual(len(server.events), seen)
            self.assertEqual(cache.read_bytes(), before)
            server.mode = "disconnect"
            dropped = self.aura(self.root, "index", "update", AURA_PKG_INDEX=server.url)
            self.assertNotEqual(dropped.returncode, 0, dropped.stdout)
            self.assertIn("index download failed", dropped.stderr)
            self.assertEqual(cache.read_bytes(), before)
            self.assert_no_scratch(cache.parent)
            again = self.ok(self.root, "index", "update", "--offline", AURA_PKG_INDEX=server.url)
            self.assertIn("cached config.json", again.stdout)
            self.assertEqual(cache.read_bytes(), before)
        finally:
            self.stop(server)

    def test_mirror_rewrites_the_github_index(self) -> None:
        root = self.root / "mirror-root"
        nested = root / "cybrid-systems" / "aura-index" / "raw" / "HEAD"
        nested.mkdir(parents=True)
        write_config(nested, [KEY_A])
        server = self.serve(root)
        try:
            updated = self.ok(
                self.root,
                "index",
                "update",
                "--json",
                AURA_PKG_INDEX=GITHUB_INDEX,
                AURA_PKG_MIRROR=server.url,
            )
            report = json.loads(updated.stdout)
            self.assertEqual(report["source"], GITHUB_INDEX)
            self.assertEqual(Path(report["cache"]), self.cache_for(GITHUB_INDEX))
            self.assertEqual(server.events[0]["path"], "cybrid-systems/aura-index/raw/HEAD/config.json")
            self.assertEqual(server.events[0]["status"], 200)
            self.assertEqual(
                (self.cache_for(GITHUB_INDEX) / "config.json").read_bytes(),
                (nested / "config.json").read_bytes(),
            )
        finally:
            self.stop(server)

    def test_run_does_not_contact_the_index(self) -> None:
        server = self.serve(self.index)
        project = self.project("run", 'greeter = { version = "^0.1" }')
        try:
            ran = self.aura(project, "run", "--quiet", AURA_PKG_INDEX=server.url)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
            self.assertEqual(ran.stdout, "ok\n")
            self.assertIn("aura index update", ran.stderr)
            self.assertEqual(server.events, [])
            self.assertFalse((self.cache_for(server.url) / "config.json").exists())
            self.assertFalse((self.cache_for(GITHUB_INDEX) / "config.json").exists())
        finally:
            self.stop(server)

    def test_official_names_come_from_the_index(self) -> None:
        plain = self.root / "official-plain"
        plain.mkdir()
        write_config(plain, [])
        builtin = self._publish(plain, "aura-pg", "0.1.0")
        self.assertEqual(builtin.returncode, 0, builtin.stdout + builtin.stderr)
        self.assertNotIn("warning: index official packages differ", builtin.stderr)
        self.assertTrue((plain / "au" / "ra" / "aura-pg").is_file())

        listed = self.root / "official-listed"
        listed.mkdir()
        write_config(listed, [], ["aura-extra"])
        extra = self._publish(listed, "aura-extra", "0.1.0")
        self.assertEqual(extra.returncode, 0, extra.stdout + extra.stderr)
        self.assertIn("warning: index official packages differ from the built-in list", extra.stderr)
        self.assertIn("index: aura-extra", extra.stderr)
        self.assertIn("built-in:", extra.stderr)
        self.assertIn("aura-pg", extra.stderr)
        self.assertIn("aura-git", extra.stderr)
        self.assertTrue((listed / "au" / "ra" / "aura-extra").is_file())
        rejected = self._publish(listed, "aura-pg", "0.1.0")
        self.assertNotEqual(rejected.returncode, 0, rejected.stdout)
        self.assertIn("reserved", rejected.stderr)


def load_tests(loader, tests, pattern):
    del loader, tests, pattern
    suite = unittest.TestSuite()
    for _issue, _title, spec in CASES:
        class_name, method_name = spec.split(".")
        suite.addTest(getattr(sys.modules[__name__], class_name)(method_name))
    return suite


if __name__ == "__main__":
    unittest.main()
