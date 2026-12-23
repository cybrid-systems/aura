"""Process checks for package commands, including tree, why, and outdated.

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

import wait_utils

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tests" / "python"))

from _aura_harness import AURA_BIN  # noqa: E402

PROCESS_THEME = "package commands"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 360
CASES = (
    (5703, "new, add two, run, update, vendor, offline run, verify", "PkgCommands.test_end_to_end"),
    (5703, "a failed add leaves aura.toml and aura.lock unchanged", "PkgCommands.test_failed_add_restores"),
    (5703, "publish --dry-run writes nothing and the line passes the checker", "PkgCommands.test_publish_dry_run"),
    (5703, "help usage lines match docs/pkg/guide.md", "PkgCommands.test_help_matches_docs"),
    (5703, "--locked/--frozen refuse lock edits; fetch/verify honour them", "PkgCommands.test_locked_and_frozen"),
    (5703, "run reports a written or missing lock with a hint", "PkgCommands.test_run_lock_hints"),
    (5813, "tree, why, and outdated explain a diamond and a yanked lock", "PkgCommands.test_dependency_observability"),
    (
        5828,
        "aura test uses the project preset; CLI --preset / AURA_PRESET override it",
        "PkgCommands.test_test_uses_project_preset",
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
COMMANDS = (
    "add",
    "remove",
    "update",
    "fetch",
    "verify",
    "publish",
    "index",
    "cache",
    "tree",
    "why",
    "outdated",
)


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

    def aura(self, cwd: Path, *args: str, index: bool = True, **extra: str) -> subprocess.CompletedProcess[str]:
        env = dict(os.environ)
        for key in _DROP:
            env.pop(key, None)
        env["HOME"] = str(self.home)
        env["AURA_RUNTIME_DIR"] = str(ROOT)
        if index:
            env["AURA_PKG_INDEX"] = str(self.index)
        env.update(extra)
        if not index:
            env.pop("AURA_PKG_INDEX", None)
        return subprocess.run(
            [str(AURA_BIN), *args],
            cwd=cwd,
            capture_output=True,
            text=True,
            env=env,
            timeout=wait_utils.scaled_timeout(120),
        )

    def ok(self, cwd: Path, *args: str, **extra: str) -> str:
        ran = self.aura(cwd, *args, **extra)
        self.assertEqual(ran.returncode, 0, f"aura {' '.join(args)}\n{ran.stdout}\n{ran.stderr}")
        return ran.stdout

    def release(self, name: str, version: str, word: str, deps: str = "", caps: str = "") -> None:
        repo = self.root / "repos" / name
        first = not repo.exists()
        repo.mkdir(parents=True, exist_ok=True)
        cap_line = f"capabilities = [{caps}]\n" if caps else ""
        dep_block = f"\n[dependencies]\n{deps}\n" if deps else ""
        (repo / "aura.toml").write_text(
            f'name = "{name}"\nentry = "hello.aura"\n\n[package]\nname = "{name}"\n'
            f'version = "{version}"\n{cap_line}{dep_block}'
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
            [sys.executable, str(CHECKER), str(self.index)],
            capture_output=True,
            text=True,
            timeout=wait_utils.scaled_timeout(120),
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

    def test_dependency_observability(self) -> None:
        for version in ("0.1.0", "0.1.5", "0.1.8", "2.0.0"):
            self.release("shared", version, f"shared-{version}", caps='"io-read"')
        self.release("left", "0.1.0", "left", deps='shared = { version = "^0.1" }')
        self.release("right", "0.1.0", "right", deps='shared = { version = "^0.1.5" }')
        project = self.app()
        (project / "main.aura").write_text('(display "ok")\n(newline)\n')
        self.ok(project, "add", "left@^0.1")
        self.ok(project, "add", "right@^0.1")
        lock = (project / "aura.lock").read_bytes()

        outdated = json.loads(self.ok(project, "outdated", "--json"))
        self.assertEqual(outdated["command"], "outdated")
        self.assertTrue(outdated["ok"])
        self.assertTrue(outdated["index_known"])
        by_name = {row["name"]: row for row in outdated["packages"]}
        self.assertEqual(by_name["shared"]["locked"], "0.1.5")
        self.assertEqual(by_name["shared"]["newest_allowed"], "0.1.8")
        self.assertEqual(by_name["shared"]["newest"], "2.0.0")
        self.assertTrue(by_name["shared"]["index_known"])
        self.assertEqual(by_name["left"]["locked"], "0.1.0")
        self.assertEqual(by_name["left"]["newest_allowed"], "0.1.0")
        self.assertEqual(by_name["left"]["newest"], "0.1.0")
        self.assertEqual((project / "aura.lock").read_bytes(), lock)

        tree = json.loads(self.ok(project, "tree", "--json"))
        self.assertEqual(tree["command"], "tree")
        self.assertTrue(tree["ok"])
        self.assertIsNone(tree["depth"])
        self.assertEqual(tree["root"], "app")
        self.assertTrue(tree["index_known"])
        nodes = tree["nodes"]
        self.assertEqual([n["name"] for n in nodes], ["left", "shared", "right", "shared"])
        self.assertEqual(nodes[0]["depth"], 1)
        self.assertEqual(nodes[0]["from"], "app")
        self.assertFalse(nodes[0]["duplicate"])
        self.assertEqual(nodes[0]["origin"], "index")
        shared = nodes[1]
        self.assertEqual(shared["version"], "0.1.5")
        self.assertEqual(shared["depth"], 2)
        self.assertEqual(shared["from"], "left")
        self.assertFalse(shared["duplicate"])
        self.assertEqual(shared["origin"], "index")
        self.assertEqual(shared["capabilities"], ["io-read"])
        self.assertFalse(shared["native"])
        self.assertFalse(shared["yanked"])
        self.assertEqual(nodes[2]["name"], "right")
        self.assertEqual(nodes[2]["depth"], 1)
        self.assertEqual(nodes[3]["from"], "right")
        self.assertTrue(nodes[3]["duplicate"])
        self.assertEqual(nodes[3]["version"], "0.1.5")
        shallow = json.loads(self.ok(project, "tree", "--depth", "1", "--json"))
        self.assertEqual(shallow["depth"], 1)
        self.assertEqual([n["name"] for n in shallow["nodes"]], ["left", "right"])
        human = self.ok(project, "tree")
        self.assertIn("duplicate", human)
        self.assertNotIn("shared", self.ok(project, "tree", "--depth", "1"))

        why = json.loads(self.ok(project, "why", "shared", "--json"))
        self.assertEqual(why["command"], "why")
        self.assertTrue(why["ok"])
        self.assertEqual(why["package"], "shared")
        self.assertEqual(why["version"], "0.1.5")
        self.assertEqual(why["origin"], "index")
        self.assertFalse(why["yanked"])
        self.assertTrue(why["index_known"])
        self.assertIn(["app", "left", "shared"], why["paths"])
        self.assertIn(["app", "right", "shared"], why["paths"])
        self.assertEqual(why["bounds"], [{"from": "right", "req": "^0.1.5"}])
        self.assertEqual((project / "aura.lock").read_bytes(), lock)
        missing = self.aura(project, "why", "absent")
        self.assertEqual(missing.returncode, 1)
        self.assertIn("is not in aura.lock", missing.stderr)

        index_file = self.index / "sh" / "ar" / "shared"
        lines = index_file.read_text().splitlines()
        flipped = False
        rewritten = []
        for line in lines:
            if '"vers":"0.1.5"' in line and not flipped:
                self.assertIn('"yanked":false', line)
                line = line.replace('"yanked":false', '"yanked":true', 1)
                flipped = True
            rewritten.append(line)
        self.assertTrue(flipped)
        index_file.write_text("\n".join(rewritten) + "\n")

        checked = self.aura(project, "verify")
        self.assertEqual(checked.returncode, 0, checked.stdout + checked.stderr)
        self.assertIn("shared", checked.stderr)
        self.assertIn("0.1.5", checked.stderr)
        self.assertIn("aura update shared", checked.stderr)
        denied = self.aura(project, "verify", "--deny-yanked")
        self.assertNotEqual(denied.returncode, 0)
        self.assertIn("aura update shared", denied.stderr)
        audited = self.aura(project, "pkg", "audit")
        self.assertEqual(audited.returncode, 0, audited.stdout + audited.stderr)
        self.assertIn("shared", audited.stderr)
        self.assertIn("0.1.5", audited.stderr)
        self.assertIn("aura update shared", audited.stderr)
        audit_denied = self.aura(project, "pkg", "audit", "--deny-yanked")
        self.assertNotEqual(audit_denied.returncode, 0)
        ran = self.aura(project, "run", "--quiet")
        self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
        self.assertIn("note:", ran.stderr)
        self.assertIn("shared", ran.stderr)
        self.assertIn("0.1.5", ran.stderr)
        self.assertEqual((project / "aura.lock").read_bytes(), lock)

        for args in (("tree",), ("why", "shared"), ("outdated",)):
            plain = self.aura(project, *args, index=False)
            self.assertEqual(plain.returncode, 0, f"{args}\n{plain.stdout}\n{plain.stderr}")
            self.assertIn("无索引，无法判断", plain.stdout)
        unknown = json.loads(self.ok(project, "tree", "--json", index=False))
        self.assertFalse(unknown["index_known"])
        self.assertTrue(unknown["nodes"])
        self.assertIsNone(unknown["nodes"][0]["yanked"])
        stale = json.loads(self.ok(project, "outdated", "--json", index=False))
        self.assertFalse(stale["index_known"])
        self.assertIsNone(stale["packages"][0]["newest_allowed"])
        self.assertIsNone(stale["packages"][0]["newest"])
        self.assertEqual((project / "aura.lock").read_bytes(), lock)

    def test_test_uses_project_preset(self) -> None:
        # Issue #5828: each aura test child is a plain single-file run, so the
        # harness must hand over the project preset with the aura run
        # precedence (CLI --preset > AURA_PRESET > aura.toml).
        project = self.root / "tg"
        project.mkdir()
        (project / "aura.toml").write_text('name = "tg"\npreset = "dev"\n')
        (project / "tests").mkdir()
        target = self.root / "tg-write.txt"
        (project / "tests" / "w.aura").write_text(f'(write-file "{target}" "y")\n(display "wrote")\n(newline)\n')
        got = self.ok(project, "test", index=False)
        self.assertIn("1 passed, 0 failed", got)
        self.assertEqual(target.read_text(), "y")
        # --preset dev on the command line is the same soft preset.
        target.unlink()
        got = self.ok(project, "test", "--preset", "dev", index=False)
        self.assertIn("1 passed, 0 failed", got)
        self.assertEqual(target.read_text(), "y")
        # AURA_PRESET wins over aura.toml when no CLI flag is given.
        target.unlink()
        got = self.ok(project, "test", index=False, AURA_PRESET="dev")
        self.assertIn("1 passed, 0 failed", got)
        self.assertEqual(target.read_text(), "y")
        # --grant layers on top of the project preset (dev write + exec).
        target.unlink()
        got = self.ok(project, "test", "--grant", "exec", index=False)
        self.assertIn("1 passed, 0 failed", got)
        self.assertEqual(target.read_text(), "y")
        # prod is the Restricted default: the write is refused, so the test fails.
        target.unlink()
        denied = self.aura(project, "test", "--preset", "prod", index=False)
        self.assertEqual(denied.returncode, 1)
        self.assertIn("1 failed", denied.stdout)
        self.assertIn("effect-denied", denied.stdout)
        self.assertFalse(target.exists())
        denied = self.aura(project, "test", index=False, AURA_PRESET="prod")
        self.assertEqual(denied.returncode, 1)
        self.assertIn("1 failed", denied.stdout)
        self.assertFalse(target.exists())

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
