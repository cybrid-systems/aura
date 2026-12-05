"""Process checks for aura add / remove / update / fetch / verify.

The case table is the runner contract. Issue numbers stay in the rows,
so this banner names no issue.
"""

from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tests" / "python"))

from _aura_harness import AURA_BIN  # noqa: E402

PROCESS_THEME = "package commands"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 240
CASES = (
    (5703, "new, add two, run, update, vendor, offline run, verify", "PkgCommands.test_end_to_end"),
    (5703, "a failed add leaves aura.toml and aura.lock unchanged", "PkgCommands.test_failed_add_restores"),
    (5703, "publish --dry-run writes nothing and the line passes the checker", "PkgCommands.test_publish_dry_run"),
    (5703, "help usage lines match docs/pkg/guide.md", "PkgCommands.test_help_matches_docs"),
    (5703, "--locked/--frozen refuse lock edits; fetch/verify honour them", "PkgCommands.test_locked_and_frozen"),
    (5703, "run reports a written or missing lock with a hint", "PkgCommands.test_run_lock_hints"),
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
COMMANDS = ("add", "remove", "update", "fetch", "verify", "publish", "index", "cache")


def git(repo: Path, *args: str) -> str:
    ran = subprocess.run(
        ["git", "-C", str(repo), "-c", "user.email=test@aura.local", "-c", "user.name=Aura Test", *args],
        check=True,
        capture_output=True,
        text=True,
    )
    return ran.stdout.strip()


class PkgCommands(unittest.TestCase):
    def setUp(self) -> None:
        self.root = Path(tempfile.mkdtemp(prefix="pkg-commands-"))
        self.home = self.root / "home"
        self.home.mkdir()
        self.index = self.root / "index"
        self.index.mkdir()
        (self.index / "config.json").write_text('{"version":1,"dl-mirror":[],"keys":[]}\n')

    def tearDown(self) -> None:
        for dirpath, dirnames, _ in os.walk(self.root):
            os.chmod(dirpath, 0o755)
            for name in dirnames:
                os.chmod(Path(dirpath) / name, 0o755)
        shutil.rmtree(self.root, ignore_errors=True)

    def aura(self, cwd: Path, *args: str, **extra: str) -> subprocess.CompletedProcess[str]:
        env = dict(os.environ)
        for key in _DROP:
            env.pop(key, None)
        env["HOME"] = str(self.home)
        env["AURA_RUNTIME_DIR"] = str(ROOT)
        env["AURA_PKG_INDEX"] = str(self.index)
        env.update(extra)
        return subprocess.run([str(AURA_BIN), *args], cwd=cwd, capture_output=True, text=True, env=env, timeout=120)

    def ok(self, cwd: Path, *args: str, **extra: str) -> str:
        ran = self.aura(cwd, *args, **extra)
        self.assertEqual(ran.returncode, 0, f"aura {' '.join(args)}\n{ran.stdout}\n{ran.stderr}")
        return ran.stdout

    def release(self, name: str, version: str, word: str) -> None:
        repo = self.root / "repos" / name
        first = not repo.exists()
        repo.mkdir(parents=True, exist_ok=True)
        (repo / "aura.toml").write_text(
            f'name = "{name}"\nentry = "hello.aura"\n\n[package]\nname = "{name}"\nversion = "{version}"\n'
        )
        (repo / "hello.aura").write_text(f'(export {name}-hello)\n(define ({name}-hello) "{word}")\n')
        if first:
            git(repo, "init", "-q", "-b", "main")
        git(repo, "add", ".")
        git(repo, "commit", "-q", "-m", version)
        git(repo, "tag", f"v{version}")
        self.ok(repo, "publish", "--index", str(self.index))

    def app(self) -> Path:
        self.ok(self.root, "new", "app", "app")
        project = self.root / "app"
        (project / "main.aura").write_text(
            '(require "alpha/hello" all:)\n'
            '(require "beta/hello" all:)\n'
            "(display (alpha-hello))\n(newline)\n(display (beta-hello))\n(newline)\n"
        )
        return project

    def test_end_to_end(self) -> None:
        self.release("alpha", "0.1.0", "alpha-0.1.0")
        self.release("alpha", "0.2.0", "alpha-0.2.0")
        self.release("beta", "1.0.0", "beta-1.0.0")
        project = self.app()

        out = self.ok(project, "add", "alpha@^0.1")
        self.assertIn('added alpha = { version = "^0.1" }', out)
        self.assertIn("+ alpha 0.1.0", out)
        added = json.loads(self.ok(project, "add", "beta", "--json"))
        self.assertEqual(added, {"command": "add", "changes": [{"name": "beta", "from": None, "to": "1.0.0"}]})
        self.assertIn('beta = { version = "^1.0.0" }', (project / "aura.toml").read_text())
        self.assertEqual(self.ok(project, "run", "--quiet"), "alpha-0.1.0\nbeta-1.0.0\n")

        self.release("alpha", "0.1.5", "alpha-0.1.5")
        out = self.ok(project, "update")
        self.assertIn("~ alpha 0.1.0 -> 0.1.5", out)
        self.assertNotIn("0.2.0", out)
        self.assertIn('alpha = { version = "^0.1.5" }', (project / "aura.toml").read_text())
        self.assertEqual(self.ok(project, "update", "--json"), '{"command":"update","changes":[]}\n')

        self.ok(project, "vendor")
        self.assertEqual(self.ok(project, "run", "--quiet", AURA_PKG_OFFLINE="1"), "alpha-0.1.5\nbeta-1.0.0\n")
        report = json.loads(self.ok(project, "verify", "--json"))
        self.assertTrue(report["ok"])
        self.assertEqual([p["name"] for p in report["packages"]], ["alpha", "beta"])
        fetched = json.loads(self.ok(project, "fetch", "--locked", "--json", "--offline"))
        self.assertTrue(fetched["ok"])

        hello = project / "vendor" / "beta" / "hello.aura"
        os.chmod(hello, 0o644)
        hello.write_text('(export beta-hello)\n(define (beta-hello) "tampered")\n')
        bad = self.aura(project, "verify")
        self.assertNotEqual(bad.returncode, 0)
        self.assertIn("FAIL beta 1.0.0", bad.stdout)
        self.assertIn("tree-hash mismatch", bad.stdout)

        shutil.rmtree(project / "vendor")
        out = self.ok(project, "remove", "beta")
        self.assertIn("- beta 1.0.0", out)
        self.assertNotIn("beta", (project / "aura.toml").read_text())
        self.assertNotIn('name = "beta"', (project / "aura.lock").read_text())

    def test_failed_add_restores(self) -> None:
        self.release("alpha", "0.1.0", "alpha-0.1.0")
        project = self.app()
        self.ok(project, "add", "alpha")
        manifest = (project / "aura.toml").read_bytes()
        lock = (project / "aura.lock").read_bytes()
        missing = self.aura(project, "add", "nopkg")
        self.assertNotEqual(missing.returncode, 0)
        self.assertIn('no published version of "nopkg"', missing.stderr)
        unsat = self.aura(project, "add", "alpha@^9.0")
        self.assertNotEqual(unsat.returncode, 0)
        self.assertIn("left unchanged", unsat.stderr)
        self.assertEqual((project / "aura.toml").read_bytes(), manifest)
        self.assertEqual((project / "aura.lock").read_bytes(), lock)
        self.assertNotEqual(self.aura(project, "remove", "nopkg").returncode, 0)
        self.assertEqual(self.aura(project, "add").returncode, 2)

    def test_publish_dry_run(self) -> None:
        repo = self.root / "repos" / "gamma"
        repo.mkdir(parents=True)
        (repo / "aura.toml").write_text(
            'name = "gamma"\nentry = "g.aura"\n\n[package]\nname = "gamma"\nversion = "0.3.0"\n'
        )
        (repo / "g.aura").write_text("(export g)\n(define (g) 1)\n")
        git(repo, "init", "-q", "-b", "main")
        git(repo, "add", ".")
        git(repo, "commit", "-q", "-m", "g")
        git(repo, "tag", "v0.3.0")
        line = self.ok(repo, "publish", "--dry-run", "--index", str(self.index))
        path = self.index / "ga" / "mm" / "gamma"
        self.assertFalse(path.exists())
        path.parent.mkdir(parents=True)
        path.write_text(line)
        ran = subprocess.run(
            [sys.executable, str(CHECKER), str(self.index)], capture_output=True, text=True, timeout=120
        )
        self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)

    def test_locked_and_frozen(self) -> None:
        self.release("alpha", "0.1.0", "alpha-0.1.0")
        project = self.app()
        self.ok(project, "add", "alpha")
        manifest = (project / "aura.toml").read_bytes()
        lock = (project / "aura.lock").read_bytes()
        for flag in ("--locked", "--frozen"):
            for args in (("add", "beta"), ("remove", "alpha"), ("update",)):
                ran = self.aura(project, *args, flag)
                self.assertEqual(ran.returncode, 1, (args, flag, ran.stderr))
                self.assertIn(f"rewrites aura.lock, which {flag} forbids", ran.stderr)
                self.assertIn("hint: ", ran.stderr)
        self.assertEqual((project / "aura.toml").read_bytes(), manifest)
        self.assertEqual((project / "aura.lock").read_bytes(), lock)
        self.assertTrue(json.loads(self.ok(project, "fetch", "--frozen", "--json"))["ok"])
        self.assertTrue(json.loads(self.ok(project, "verify", "--locked", "--json", "--offline"))["ok"])
        (project / "aura.toml").write_text(manifest.decode().replace('alpha = { version = "^0.1.0" }\n', ""))
        ran = self.aura(project, "verify", "--frozen")
        self.assertEqual(ran.returncode, 1, ran.stdout + ran.stderr)
        self.assertIn("does not match the manifest", ran.stderr)

    def test_run_lock_hints(self) -> None:
        self.release("alpha", "0.1.0", "alpha-0.1.0")
        self.release("beta", "1.0.0", "beta-1.0.0")
        project = self.app()
        self.ok(project, "add", "alpha")
        self.ok(project, "add", "beta")
        (project / "aura.lock").unlink()
        ran = self.aura(project, "run", "--quiet")
        self.assertEqual(ran.returncode, 0, ran.stderr)
        self.assertIn("note: aura.lock was missing", ran.stderr)
        self.assertIn("hint: commit aura.lock", ran.stderr)
        quiet = self.aura(project, "run", "--quiet")
        self.assertNotIn("note:", quiet.stderr)
        (project / "aura.lock").unlink()
        ran = self.aura(project, "run", "--locked")
        self.assertEqual(ran.returncode, 1)
        self.assertIn("aura.lock is required by --locked", ran.stderr)
        self.assertIn("hint: 'aura update'", ran.stderr)

    def test_help_matches_docs(self) -> None:
        guide = (ROOT / "docs" / "pkg" / "guide.md").read_text() + (ROOT / "docs" / "pkg" / "authoring.md").read_text()
        for command in COMMANDS:
            usage = self.ok(self.root, "help", command).splitlines()[0]
            self.assertTrue(usage.startswith("usage: aura "), usage)
            self.assertIn(usage.removeprefix("usage: "), guide, command)


def load_tests(loader, tests, pattern):
    del loader, tests, pattern
    suite = unittest.TestSuite()
    for _issue, _title, spec in CASES:
        class_name, method_name = spec.split(".")
        suite.addTest(getattr(sys.modules[__name__], class_name)(method_name))
    return suite


if __name__ == "__main__":
    unittest.main()
