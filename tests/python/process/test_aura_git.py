"""Process checks for the aura-git package and its libgit2 backend.

The case table is the runner contract. Issue numbers stay in the rows,
so this banner names no issue.
"""

from __future__ import annotations

import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import wait_utils

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tests" / "python"))

from _aura_harness import AURA_BIN  # noqa: E402

PROCESS_THEME = "aura ext"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 240
CASES = (
    (5709, "the libgit2 backend is built beside aura", "AuraGit.test_backend_is_built"),
    (
        5709,
        "status, stage, commit, log, rev-parse, branch and diff agree with git",
        "AuraGit.test_faces_agree_with_git",
    ),
    (5709, "std/git forwards to aura-git and warns once", "AuraGit.test_std_git_forwards"),
    (5709, "aura-git loads as a path dependency", "AuraGit.test_path_dependency"),
    (5709, "BLOCKING git calls on a scheduler fiber", "AuraGit.test_fiber_calls"),
    (5709, "git-jail answers passthrough outside a jail", "AuraGit.test_jail_passthrough"),
)

CONTRIB_GIT = ROOT / "lib" / "contrib" / "aura-git"
BACKEND = ROOT / os.environ.get("AURA_BUILD_DIR", "build") / "ext" / "libaura_git.so"


def _git(repo: Path, *args: str) -> str:
    out = subprocess.run(
        ["git", *args], cwd=repo, capture_output=True, text=True, timeout=wait_utils.scaled_timeout(60), check=True
    )
    return out.stdout


def _repo(root: Path) -> Path:
    repo = root / "repo"
    repo.mkdir()
    _git(repo, "init", "-q", "-b", "trunk")
    _git(repo, "config", "user.email", "t@example.invalid")
    _git(repo, "config", "user.name", "t")
    (repo / "one.txt").write_text("one\n")
    _git(repo, "add", "one.txt")
    _git(repo, "commit", "-q", "-m", "init")
    return repo


def _run(cwd: Path, src: str, args: list[str] | None = None) -> subprocess.CompletedProcess[str]:
    path = cwd / "case.aura"
    path.write_text(src, encoding="utf-8")
    env = dict(os.environ)
    env["AURA_SANDBOX"] = "off"
    env["AURA_PATH"] = str(ROOT / "lib" / "contrib")
    env.pop("AURA_PKG_INDEX", None)
    cmd = [str(AURA_BIN), "--quiet", "--grant", "exec,write,network", *(args or []), str(path)]
    try:
        return subprocess.run(
            cmd, cwd=cwd, env=env, capture_output=True, text=True, timeout=wait_utils.scaled_timeout(120)
        )
    finally:
        path.unlink()


def _vals(stdout: str) -> dict[str, str]:
    out: dict[str, str] = {}
    key = None
    for line in stdout.splitlines():
        if line.startswith("=@="):
            key = line[3:]
            out[key] = ""
        elif key is not None:
            out[key] += line + "\n"
    return {k: v.rstrip("\n") for k, v in out.items()}


FACES = """
(display "=@=branch\\n") (display (git-branch-current)) (newline)
(display "=@=rev\\n") (display (git-rev-parse)) (newline)
(display "=@=status0\\n") (display (git-status)) (newline)
(display "=@=diff\\n") (display (git-diff)) (newline)
(display "=@=stage\\n") (display (git-stage "two.txt")) (newline)
(display "=@=staged\\n") (display (git-diff "staged")) (newline)
(display "=@=commit\\n") (display (git-commit "second")) (newline)
(display "=@=log\\n") (display (git-log 2)) (newline)
(display "=@=status1\\n") (display (git-status)) (newline)
"""


class AuraGit(unittest.TestCase):
    def test_backend_is_built(self) -> None:
        self.assertTrue(BACKEND.is_file(), f"missing {BACKEND}")

    def test_faces_agree_with_git(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            repo = _repo(Path(td))
            (repo / "one.txt").write_text("one\nmore\n")
            (repo / "two.txt").write_text("two\n")
            head = _git(repo, "rev-parse", "--short=7", "HEAD").strip()
            expect_diff = _git(repo, "diff")
            proc = _run(repo, '(require "aura-git/git" all:)\n' + FACES)
            self.assertEqual(proc.returncode, 0, proc.stderr[-1500:])
            vals = _vals(proc.stdout)
            self.assertEqual(vals["branch"], "trunk")
            self.assertEqual(vals["rev"], head)
            self.assertIn("one.txt", vals["status0"])
            self.assertIn("two.txt", vals["status0"])
            self.assertEqual(vals["diff"], expect_diff.rstrip("\n"))
            self.assertEqual(vals["stage"], "0")
            self.assertIn("+two", vals["staged"])
            self.assertEqual(vals["commit"], "0")
            log = vals["log"].splitlines()
            self.assertEqual(len(log), 2, vals["log"])
            self.assertTrue(log[0].endswith(" second"), log)
            self.assertTrue(log[1].endswith(" init"), log)
            self.assertEqual(_git(repo, "log", "-1", "--format=%s").strip(), "second")
            self.assertIn("two.txt", _git(repo, "show", "--name-only", "--format=", "HEAD"))
            self.assertNotIn("two.txt", vals["status1"])

    def test_std_git_forwards(self) -> None:
        self.assertFalse((ROOT / "lib" / "std" / "git.aura").exists())
        self.assertTrue((CONTRIB_GIT / "git.aura").is_file())
        with tempfile.TemporaryDirectory() as td:
            repo = _repo(Path(td))
            src = '(require "std/git" all:)\n(require "std/git" all:)\n(display (git-branch-current))\n'
            proc = _run(repo, src)
            self.assertEqual(proc.returncode, 0, proc.stderr[-800:])
            self.assertEqual(proc.stdout.strip(), "trunk")
            lines = [ln for ln in proc.stderr.splitlines() if "is leaving" in ln]
            self.assertEqual(
                lines,
                ["warning: std/git is leaving the standard library for the aura-git package (#5709)"],
            )

    def test_path_dependency(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            repo = _repo(Path(td))
            (repo / "aura.toml").write_text(
                f'name = "gapp"\nentry = "main.aura"\n\n[dependencies]\naura-git = {{ path = "{CONTRIB_GIT}" }}\n',
                encoding="utf-8",
            )
            (repo / "main.aura").write_text(
                '(require "aura-git/git" all:)\n(display (git-branch-current))\n', encoding="utf-8"
            )
            env = dict(os.environ)
            env["AURA_SANDBOX"] = "off"
            env["AURA_PATH"] = str(ROOT / "lib" / "contrib")
            env.pop("AURA_PKG_INDEX", None)
            proc = subprocess.run(
                [str(AURA_BIN), "run", "--quiet", "--grant", "exec,write,network"],
                cwd=repo,
                env=env,
                capture_output=True,
                text=True,
                timeout=wait_utils.scaled_timeout(120),
            )
            self.assertEqual(proc.returncode, 0, proc.stderr[-800:])
            self.assertTrue(proc.stdout.strip().endswith("trunk"), proc.stdout)
            self.assertNotIn("is leaving", proc.stderr)
            lock = (repo / "aura.lock").read_text(encoding="utf-8")
            self.assertIn('capabilities = ["exec", "io-write", "network"]', lock)

    def test_fiber_calls(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            repo = _repo(Path(td))
            (repo / "three.txt").write_text("three\n")
            src = (
                '(require "aura-git/git" all:)\n'
                "(define fs (map (lambda (i) (fiber:spawn (lambda () (git-status)))) (list 1 2 3 4)))\n"
                "(for-each (lambda (f) (display (fiber:join f)) (newline)) fs)\n"
                "(display (fiber:join (fiber:spawn (lambda () (git-log 1))))) (newline)\n"
            )
            env_args = ["--serve-async-bench"]
            path = repo / "f.aura"
            path.write_text(src, encoding="utf-8")
            env = dict(os.environ)
            env["AURA_SANDBOX"] = "off"
            env["AURA_PATH"] = str(ROOT / "lib" / "contrib")
            env["AURA_PIPELINE_STRICT"] = "0"
            proc = subprocess.run(
                [str(AURA_BIN), *env_args, str(path), "--worker-threads=1", "--quiet", "--grant", "exec,write,network"],
                cwd=repo,
                env=env,
                capture_output=True,
                text=True,
                timeout=wait_utils.scaled_timeout(120),
            )
            self.assertEqual(proc.returncode, 0, proc.stderr[-1500:])
            lines = proc.stdout.splitlines()
            self.assertEqual(sum(1 for ln in lines if "three.txt" in ln), 4, proc.stdout)
            self.assertTrue(any(ln.endswith(" init") for ln in lines), proc.stdout)

    def test_jail_passthrough(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            repo = _repo(Path(td))
            src = (
                '(require "aura-git/git" all:)\n'
                '(display (git-jail "status")) (newline)\n'
                '(display (git-jail "commit" "m")) (newline)\n'
                '(display (git-jail "nope")) (newline)\n'
                '(display (procedure? (git-native "status"))) (newline)\n'
            )
            proc = _run(repo, src)
            self.assertEqual(proc.returncode, 0, proc.stderr[-800:])
            self.assertEqual(proc.stdout.splitlines()[:2], ["passthrough", "passthrough"])
            self.assertEqual(proc.stdout.splitlines()[-1], "#t")


if __name__ == "__main__":
    unittest.main()
