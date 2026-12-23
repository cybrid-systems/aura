"""Process checks for aura publish opening the index pull request.

A local fake GitHub API (http.server on 127.0.0.1) plays fork, branch,
contents and pulls. The case table is the runner contract. Issue numbers
stay in the rows, so this banner names no issue.
"""

from __future__ import annotations

import base64
import json
import os
import shutil
import subprocess
import sys
import tempfile
import threading
import unittest
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlsplit

import wait_utils

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tests" / "python"))

from _aura_harness import AURA_BIN  # noqa: E402

PROCESS_THEME = "package publish pull request"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 180
CASES = (
    (5821, "GITHUB_TOKEN publish forks, branches and opens the PR", "PublishPr.test_opens_pull_request"),
    (5821, "running publish again reuses the branch and the PR", "PublishPr.test_rerun_is_idempotent"),
    (5821, "no credentials prints the line and manual steps offline", "PublishPr.test_no_credentials_manual"),
    (5821, "--no-pr skips the network even with a token", "PublishPr.test_no_pr_flag"),
    (5821, "rejected token is reported without echoing it", "PublishPr.test_bad_token"),
)

TOKEN = "dummy-token-5821-do-not-print"
UPSTREAM = "cybrid-systems/aura-index"
LOGIN = "pkgauthor"
FORK = f"{LOGIN}/aura-index"

_DROP = (
    "AURA_SANDBOX",
    "AURA_PRESET",
    "AURA_PATH",
    "AURA_PKG_OFFLINE",
    "AURA_PKG_FROZEN",
    "AURA_PKG_MIRROR",
    "AURA_PKG_PROJECT",
    "AURA_PKG_INDEX",
    "AURA_PKG_INDEX_REPO",
    "AURA_GITHUB_API",
    "GITHUB_TOKEN",
    "GH_TOKEN",
    "GH_CONFIG_DIR",
)


class FakeGitHub:
    """The handful of REST endpoints aura publish uses, kept in memory."""

    def __init__(self) -> None:
        self.requests: list[tuple[str, str, str]] = []
        self.bodies: list[str] = []
        self.forked = False
        # branch name -> {path: bytes}
        self.branches: dict[str, dict[str, bytes]] = {"main": {}}
        self.pulls: list[dict[str, object]] = []
        self.lock = threading.Lock()

    def handle(self, method: str, raw_path: str, auth: str, body: bytes) -> tuple[int, object]:
        with self.lock:
            self.requests.append((method, raw_path, auth))
            self.bodies.append(body.decode("utf-8", "replace"))
            if auth != f"Bearer {TOKEN}":
                return 401, {"message": "Bad credentials"}
            url = urlsplit(raw_path)
            path = url.path
            query = parse_qs(url.query)
            if method == "GET" and path == "/user":
                return 200, {"login": LOGIN}
            if method == "GET" and path == f"/repos/{UPSTREAM}":
                return 200, {"full_name": UPSTREAM, "default_branch": "main"}
            if method == "POST" and path == f"/repos/{UPSTREAM}/forks":
                self.forked = True
                return 202, {"full_name": FORK}
            if not self.forked and path.startswith(f"/repos/{FORK}"):
                return 404, {"message": "Not Found"}
            if method == "POST" and path == f"/repos/{FORK}/merge-upstream":
                return 200, {"merge_type": "none"}
            prefix = f"/repos/{FORK}/git/ref/heads/"
            if method == "GET" and path.startswith(prefix):
                name = path[len(prefix) :]
                if name not in self.branches:
                    return 404, {"message": "Not Found"}
                return 200, {"object": {"sha": "a" * 40}}
            if method == "POST" and path == f"/repos/{FORK}/git/refs":
                ref = json.loads(body)["ref"].removeprefix("refs/heads/")
                if ref in self.branches:
                    return 422, {"message": "Reference already exists"}
                self.branches[ref] = dict(self.branches["main"])
                return 201, {"ref": "refs/heads/" + ref}
            prefix = f"/repos/{FORK}/contents/"
            if path.startswith(prefix):
                rel = path[len(prefix) :]
                if method == "GET":
                    files = self.branches.get(query.get("ref", ["main"])[0], {})
                    if rel not in files:
                        return 404, {"message": "Not Found"}
                    data = base64.encodebytes(files[rel]).decode()
                    return 200, {"content": data, "encoding": "base64", "sha": f"blob-{len(files[rel])}"}
                if method == "PUT":
                    req = json.loads(body)
                    files = self.branches[req["branch"]]
                    if rel in files and req.get("sha") != f"blob-{len(files[rel])}":
                        return 409, {"message": "sha mismatch"}
                    files[rel] = base64.b64decode(req["content"])
                    return 200 if "sha" in req else 201, {"content": {"path": rel}}
            if path == f"/repos/{UPSTREAM}/pulls":
                if method == "GET":
                    head = query.get("head", [""])[0]
                    return 200, [p for p in self.pulls if p["head"] == head and p["state"] == "open"]
                if method == "POST":
                    req = json.loads(body)
                    number = len(self.pulls) + 1
                    pull = {
                        "number": number,
                        "html_url": f"https://github.com/{UPSTREAM}/pull/{number}",
                        "head": req["head"],
                        "state": "open",
                        "title": req["title"],
                        "body": req["body"],
                    }
                    self.pulls.append(pull)
                    return 201, pull
            return 404, {"message": f"no fake for {method} {path}"}


def serve(fake: FakeGitHub) -> ThreadingHTTPServer:
    class Handler(BaseHTTPRequestHandler):
        def _any(self) -> None:
            length = int(self.headers.get("Content-Length") or 0)
            body = self.rfile.read(length) if length else b""
            code, payload = fake.handle(self.command, self.path, self.headers.get("Authorization", ""), body)
            data = json.dumps(payload).encode()
            self.send_response(code)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

        do_GET = do_POST = do_PUT = do_PATCH = _any

        def log_message(self, format: str, *args: object) -> None:  # noqa: A002
            del format, args

    server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server


def git(repo: Path, *args: str) -> str:
    ran = subprocess.run(
        ["git", "-C", str(repo), "-c", "user.email=test@aura.local", "-c", "user.name=Aura Test", *args],
        check=True,
        capture_output=True,
        text=True,
    )
    return ran.stdout.strip()


class PublishPr(unittest.TestCase):
    def setUp(self) -> None:
        self.root = Path(tempfile.mkdtemp(prefix="pkg-publish-pr-"))
        self.home = self.root / "home"
        self.home.mkdir()
        self.tmp = self.root / "tmp"
        self.tmp.mkdir()
        # PATH with git and curl only: a gh login on the host must not count.
        self.bin = self.root / "bin"
        self.bin.mkdir()
        for tool in ("git", "curl"):
            found = shutil.which(tool)
            self.assertIsNotNone(found, tool)
            (self.bin / tool).symlink_to(found)
        self.fake = FakeGitHub()
        self.server = serve(self.fake)
        self.api = f"http://127.0.0.1:{self.server.server_address[1]}"
        self.repo = self.root / "greetpkg"
        self.repo.mkdir()
        (self.repo / "aura.toml").write_text(
            'name = "app"\nentry = "main.aura"\npreset = "dev"\n\n[package]\nname = "greetpkg"\nversion = "1.2.0"\n'
        )
        (self.repo / "greet.aura").write_text('(export greet)\n(define (greet) "hi")\n')
        git(self.repo, "init", "-b", "main")
        git(self.repo, "add", ".")
        git(self.repo, "commit", "-m", "v1.2.0")
        git(self.repo, "tag", "v1.2.0")

    def tearDown(self) -> None:
        self.server.shutdown()
        self.server.server_close()
        shutil.rmtree(self.root, ignore_errors=True)

    def publish(self, *args: str, token: str | None = TOKEN) -> subprocess.CompletedProcess[str]:
        env = dict(os.environ)
        for key in _DROP:
            env.pop(key, None)
        env["HOME"] = str(self.home)
        env["TMPDIR"] = str(self.tmp)
        env["PATH"] = str(self.bin)
        env["GH_CONFIG_DIR"] = str(self.root / "no-gh")
        env["AURA_RUNTIME_DIR"] = str(ROOT)
        env["AURA_GITHUB_API"] = self.api
        if token is not None:
            env["GITHUB_TOKEN"] = token
        return subprocess.run(
            [str(AURA_BIN), "publish", *args],
            cwd=self.repo,
            capture_output=True,
            text=True,
            env=env,
            timeout=wait_utils.scaled_timeout(60),
        )

    def assert_token_hidden(self, ran: subprocess.CompletedProcess[str]) -> None:
        self.assertNotIn(TOKEN, ran.stdout)
        self.assertNotIn(TOKEN, ran.stderr)
        # The request bodies (PR text, file content) never carry it either,
        # and nothing with the token is left under TMPDIR.
        for body in self.fake.bodies:
            self.assertNotIn(TOKEN, body)
        for dirpath, _dirs, files in os.walk(self.tmp):
            for name in files:
                self.assertNotIn(TOKEN.encode(), (Path(dirpath) / name).read_bytes())
        self.assertEqual(list(self.tmp.iterdir()), [], "scratch files left behind")

    def branch_file(self) -> bytes:
        return self.fake.branches["publish/greetpkg-1.2.0"]["gr/ee/greetpkg"]

    def test_opens_pull_request(self) -> None:
        ran = self.publish()
        self.assertEqual(ran.returncode, 0, ran.stderr)
        lines = ran.stdout.splitlines()
        line = json.loads(lines[0])
        self.assertEqual((line["name"], line["vers"]), ("greetpkg", "1.2.0"))
        self.assertEqual(lines[1], f"pull request (created): https://github.com/{UPSTREAM}/pull/1")
        # Every request carried the token in the header.
        self.assertTrue(self.fake.requests)
        for _method, _path, auth in self.fake.requests:
            self.assertEqual(auth, f"Bearer {TOKEN}")
        self.assertEqual(self.branch_file().decode().splitlines(), [lines[0]])
        pull = self.fake.pulls[0]
        self.assertEqual(pull["head"], f"{LOGIN}:publish/greetpkg-1.2.0")
        self.assertEqual(pull["title"], "greetpkg 1.2.0")
        self.assertIn(line["tree"], pull["body"])
        self.assert_token_hidden(ran)

    def test_rerun_is_idempotent(self) -> None:
        first = self.publish()
        self.assertEqual(first.returncode, 0, first.stderr)
        again = self.publish("--json")
        self.assertEqual(again.returncode, 0, again.stderr)
        report = json.loads(again.stdout)
        self.assertEqual(report["pr"]["state"], "unchanged")
        self.assertEqual(report["pr"]["number"], 1)
        self.assertEqual(report["pr"]["branch"], "publish/greetpkg-1.2.0")
        self.assertEqual(report["pr"]["fork"], FORK)
        self.assertEqual(report["pr"]["credentials"], "GITHUB_TOKEN")
        self.assertEqual(len(self.fake.pulls), 1)
        self.assertEqual(len(self.branch_file().decode().splitlines()), 1)
        # The branch lost the line (say, a reset): the same PR is updated.
        del self.fake.branches["publish/greetpkg-1.2.0"]["gr/ee/greetpkg"]
        third = self.publish("--json")
        self.assertEqual(third.returncode, 0, third.stderr)
        self.assertEqual(json.loads(third.stdout)["pr"]["state"], "updated")
        self.assertEqual(len(self.fake.pulls), 1)
        self.assertEqual(json.loads(self.branch_file().decode()), report["line"])
        self.assert_token_hidden(third)

    def test_no_credentials_manual(self) -> None:
        ran = self.publish(token=None)
        self.assertEqual(ran.returncode, 0, ran.stderr)
        self.assertEqual(json.loads(ran.stdout)["name"], "greetpkg")
        self.assertIn("no GitHub credentials", ran.stderr)
        self.assertIn(f"fork https://github.com/{UPSTREAM}", ran.stderr)
        self.assertIn("aura publish --index <fork checkout>", ran.stderr)
        self.assertIn("gr/ee/greetpkg", ran.stderr)
        report = self.publish("--json", token=None)
        self.assertEqual(report.returncode, 0, report.stderr)
        obj = json.loads(report.stdout)
        self.assertIsNone(obj["pr"])
        self.assertEqual(len(obj["manual"]), 4)
        self.assertEqual(self.fake.requests, [])

    def test_no_pr_flag(self) -> None:
        ran = self.publish("--no-pr")
        self.assertEqual(ran.returncode, 0, ran.stderr)
        self.assertIn("--no-pr", ran.stderr)
        self.assertEqual(self.fake.requests, [])
        self.assert_token_hidden(ran)

    def test_bad_token(self) -> None:
        wrong = "wrong-token-5821-also-secret"
        ran = self.publish(token=wrong)
        self.assertEqual(ran.returncode, 1)
        self.assertIn("credentials are invalid (HTTP 401", ran.stderr)
        self.assertNotIn(wrong, ran.stdout + ran.stderr)
        self.assertEqual(self.fake.pulls, [])


def load_tests(loader, tests, pattern):
    del loader, tests, pattern
    suite = unittest.TestSuite()
    for _issue, _title, spec in CASES:
        class_name, method_name = spec.split(".")
        suite.addTest(getattr(sys.modules[__name__], class_name)(method_name))
    return suite


if __name__ == "__main__":
    unittest.main()
