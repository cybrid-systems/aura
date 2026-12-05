"""Process checks for frozen packages and the pkg-trial upgrade gate.

The case table is the runner contract. Issue numbers stay in the rows,
so this banner names no issue.
"""

from __future__ import annotations

import hashlib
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

PROCESS_THEME = "package trial"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 300
CASES = (
    (
        5704,
        "mutate:rebind of a package define is refused and names the package",
        "PkgTrial.test_package_define_is_frozen",
    ),
    (5704, "rebinding the application's wrapper still works", "PkgTrial.test_package_define_is_frozen"),
    (
        5704,
        "a regressing upgrade is rejected and aura.lock is unchanged",
        "PkgTrial.test_trial_rejects_then_keeps",
    ),
    (
        5704,
        "a good upgrade is kept and the evo log holds both lock hashes",
        "PkgTrial.test_trial_rejects_then_keeps",
    ),
    (5704, "pkg-rollback switches back to the old lock", "PkgTrial.test_trial_rejects_then_keeps"),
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
    "AURA_EVO_LOG",
)

FROZEN = """
(define (show k v) (display k) (display " ") (display v) (newline))
(set-code "(require \\"mathx/core\\" all:) (define (wrap x) (inc x))")
(eval-current)
(show "PKG" (mutate:rebind "inc" "(lambda (x) (* x 100))" "t"))
(show "INC" (inc 1))
(show "WRAP" (mutate:rebind "wrap" "(lambda (x) (* x 7))" "t"))
(show "W" (wrap 1))
"""


def git(repo: Path, *args: str) -> str:
    ran = subprocess.run(
        ["git", "-C", str(repo), "-c", "user.email=test@aura.local", "-c", "user.name=Aura Test", *args],
        check=True,
        capture_output=True,
        text=True,
    )
    return ran.stdout.strip()


def sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


class PkgTrial(unittest.TestCase):
    def setUp(self) -> None:
        self.root = Path(tempfile.mkdtemp(prefix="pkg-trial-"))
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

    def aura(self, cwd: Path, *args: str) -> subprocess.CompletedProcess[str]:
        env = dict(os.environ)
        for key in _DROP:
            env.pop(key, None)
        env["HOME"] = str(self.home)
        env["AURA_RUNTIME_DIR"] = str(ROOT)
        env["AURA_PKG_INDEX"] = str(self.index)
        return subprocess.run([str(AURA_BIN), *args], cwd=cwd, capture_output=True, text=True, env=env, timeout=240)

    def ok(self, cwd: Path, *args: str) -> str:
        ran = self.aura(cwd, *args)
        self.assertEqual(ran.returncode, 0, f"aura {' '.join(args)}\n{ran.stdout}\n{ran.stderr}")
        return ran.stdout

    def release(self, version: str, body: str) -> None:
        repo = self.root / "repos" / "mathx"
        first = not repo.exists()
        repo.mkdir(parents=True, exist_ok=True)
        (repo / "aura.toml").write_text(
            f'name = "mathx"\nentry = "core.aura"\n\n[package]\nname = "mathx"\nversion = "{version}"\n'
        )
        (repo / "core.aura").write_text(f"(export inc)\n(define (inc x) {body})\n")
        if first:
            git(repo, "init", "-q", "-b", "main")
        git(repo, "add", ".")
        git(repo, "commit", "-q", "-m", version)
        git(repo, "tag", f"v{version}")
        self.ok(repo, "publish", "--index", str(self.index))

    def app(self) -> Path:
        self.ok(self.root, "new", "app", "app")
        project = self.root / "app"
        self.ok(project, "add", "mathx@^0.1")
        return project

    def upgraded_lock(self, project: Path, tag: str) -> Path:
        scratch = self.root / f"scratch-{tag}"
        shutil.copytree(project, scratch, ignore=shutil.ignore_patterns(".aura"))
        self.ok(scratch, "update")
        return scratch / "aura.lock"

    def test_package_define_is_frozen(self) -> None:
        self.release("0.1.0", "(+ x 1)")
        project = self.app()
        (project / "main.aura").write_text(FROZEN)
        out = self.ok(project, "run", "--quiet")
        lines = dict(line.split(" ", 1) for line in out.strip().splitlines())
        self.assertIn("frozen-package", lines["PKG"])
        self.assertIn("mathx", lines["PKG"])
        self.assertEqual(lines["INC"], "2")
        self.assertEqual(lines["WRAP"], "#t")
        self.assertEqual(lines["W"], "7")

    def test_trial_rejects_then_keeps(self) -> None:
        self.release("0.1.0", "(+ x 1)")
        project = self.app()
        tests = project / "tests"
        tests.mkdir(exist_ok=True)
        (tests / "inc.aura").write_text('(require "mathx/core" all:)\n(display (inc 1))\n')
        self.ok(project, "test", "--update")
        self.assertEqual((tests / "inc.golden").read_text(), "2")
        self.ok(project, "test")
        lock = project / "aura.lock"
        old_lock = lock.read_bytes()
        old_hash = sha256(lock)

        self.release("0.1.1", "(+ x 2)")  # the regression
        bad = self.upgraded_lock(project, "bad")
        self.assertIn('version = "0.1.1"', bad.read_text())
        ran = self.aura(project, "evo", "pkg-trial", str(bad), "--runs", "2", "--json")
        self.assertEqual(ran.returncode, 1, ran.stdout + ran.stderr)
        verdict = json.loads(ran.stdout)
        self.assertEqual(verdict["decision"], "ROLLBACK")
        self.assertEqual(verdict["evidence"]["baseline_passed"], 2)
        self.assertEqual(verdict["evidence"]["candidate_passed"], 0)
        self.assertEqual(lock.read_bytes(), old_lock)
        self.ok(project, "test", "--locked")

        self.release("0.1.2", "(+ 1 x)")
        good = self.upgraded_lock(project, "good")
        self.assertIn('version = "0.1.2"', good.read_text())
        new_hash = sha256(good)
        ran = self.aura(project, "evo", "pkg-trial", str(good), "--runs", "2", "--json")
        self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
        verdict = json.loads(ran.stdout)
        self.assertEqual(verdict["decision"], "KEEP")
        self.assertIn("mathx 0.1.0 -> 0.1.2", verdict["target"])
        self.assertEqual(lock.read_bytes(), good.read_bytes())
        self.ok(project, "test", "--locked")

        log = project / ".aura" / "evo" / "log.jsonl"
        rows = [json.loads(line) for line in log.read_text().splitlines() if line.strip()]
        trials = [r for r in rows if r["kind"] == "pkg-trial"]
        self.assertEqual([r["decision"] for r in trials], ["ROLLBACK", "KEEP"])
        self.assertEqual(trials[1]["evidence"]["old_lock"], "sha256:" + old_hash)
        self.assertEqual(trials[1]["evidence"]["new_lock"], "sha256:" + new_hash)
        self.assertEqual(trials[0]["evidence"]["old_lock"], "sha256:" + old_hash)

        out = self.ok(project, "evo", "pkg-rollback")
        self.assertIn("mathx 0.1.2 -> 0.1.0", out)
        self.assertEqual(lock.read_bytes(), old_lock)
        self.ok(project, "test", "--locked")


if __name__ == "__main__":
    unittest.main()
