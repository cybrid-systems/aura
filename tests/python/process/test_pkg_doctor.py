"""Process checks for external tool requirements and aura pkg doctor.

The case table is the runner contract. Issue numbers stay in the rows,
so this banner names no issue.
"""

from __future__ import annotations

import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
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

PROCESS_THEME = "package doctor"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 180
CASES = (
    (5818, "missing git is named with a doctor hint", "PkgDoctor.test_missing_git_is_named"),
    (5818, "missing libzstd names the library and how to install it", "PkgDoctor.test_missing_libzstd_is_named"),
    (5818, "doctor json is all ok with every tool present", "PkgDoctor.test_doctor_all_ok"),
    (5818, "doctor fails when the project needs a missing tool", "PkgDoctor.test_doctor_fails_on_needed_tool"),
    (5818, "vendored project runs frozen with an empty PATH", "PkgDoctor.test_vendor_needs_nothing"),
    (5818, "tool table matches the code's tools and child sites", "PkgDoctor.test_tool_table_matches_code"),
)

PROGRAM = '(require "dep/m" all:)\n(display (hello))\n(newline)\n'
GUIDE = ROOT / "docs" / "pkg" / "guide.md"
GUARD_HH = ROOT / "src" / "compiler" / "package_fetch_guard.hh"
GUARD_CPP = ROOT / "src" / "compiler" / "package_fetch_guard.cpp"


class PkgDoctor(unittest.TestCase):
    def setUp(self) -> None:
        self.root = Path(tempfile.mkdtemp(prefix="pkg-doctor-"))
        self.home = self.root / "home"
        self.home.mkdir()
        self.bare = self.root / "bin-bare"
        self.bare.mkdir()
        (self.bare / "sh").symlink_to(shutil.which("sh") or "/bin/sh")

    def tearDown(self) -> None:
        force_rmtree(self.root)

    def invoke(self, cwd: Path, args: list[str], **extra: str):
        env = dict(os.environ)
        for key in (*_DROP, "AURA_PKG_LIBZSTD", "AURA_PKG_ALLOW_INSECURE", "AURA_PKG_INDEX"):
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
            timeout=wait_utils.scaled_timeout(90),
        )

    def git_project(self) -> Path:
        repo = self.root / "repos" / "dep"
        repo.mkdir(parents=True)
        (repo / "m.aura").write_text('(export hello)\n(define (hello) "hello-dep")\n')
        sha = commit_repo(repo)
        project = self.root / "app"
        deps = f'dep = {{ git = "{file_url(repo)}", version = "=1.0.0" }}\n'
        write_project(
            project, deps, PROGRAM, lock_package("dep", "git+" + file_url(repo), sha, canonical_tree_hash(repo))
        )
        return project

    def full_path(self) -> Path:
        full = self.root / "bin-full"
        full.mkdir()
        for tool in ("sh", "git", "curl", "tar"):
            found = shutil.which(tool)
            self.assertIsNotNone(found, tool)
            (full / tool).symlink_to(found)
        zstd = shutil.which("zstd")
        if zstd:
            (full / "zstd").symlink_to(zstd)
        else:
            fake = full / "zstd"
            fake.write_text("#!/bin/sh\necho '*** Zstandard CLI (test stand-in) ***'\n")
            fake.chmod(0o755)
        return full

    def doctor(self, cwd: Path, **extra: str) -> tuple[subprocess.CompletedProcess[str], dict]:
        ran = self.invoke(cwd, ["pkg", "doctor", "--json"], **extra)
        return ran, json.loads(ran.stdout)

    def test_missing_git_is_named(self) -> None:
        project = self.git_project()
        ran = self.invoke(project, ["fetch"], PATH=str(self.bare))
        self.assertNotEqual(ran.returncode, 0, ran.stdout)
        text = ran.stdout + ran.stderr
        self.assertIn("required program `git` not found on PATH", text)
        self.assertIn("aura pkg doctor", text)

    def test_missing_libzstd_is_named(self) -> None:
        repo = self.root / "nat"
        repo.mkdir()
        (repo / "aura.toml").write_text(
            'name = "app"\nentry = "greet.aura"\npreset = "dev"\n\n[package]\nname = "natpkg"\nversion = "1.0.0"\n'
        )
        (repo / "greet.aura").write_text('(export greet)\n(define (greet) "hi")\n')
        (repo / "native").mkdir()
        (repo / "native" / "ext.c").write_text("int natpkg_probe(void) { return 1; }\n")
        (repo / "native" / "MANIFEST.json").write_text(
            '{"abi":1,"value_abi":4,"link":"dynamic","probe":"natpkg_probe",'
            '"exports":[{"name":"natpkg_probe","sig":"i"}],"libs":[{"soname":"libc.so.6","min":"2.34"}]}\n'
        )
        subprocess.run(["git", "init", "-q", "-b", "main"], cwd=repo, check=True)
        missing = str(self.root / "nowhere" / "libzstd.so.1")
        ran = self.invoke(
            repo, ["pkg", "build", "--dest", str(self.root / "out")], AURA_PKG_LIBZSTD=missing, LD_LIBRARY_PATH=""
        )
        self.assertNotEqual(ran.returncode, 0, ran.stdout)
        self.assertIn("libzstd.so.1", ran.stderr)
        self.assertIn("libzstd1", ran.stderr)
        self.assertNotIn("zstd is not available", ran.stderr)
        _ran, report = self.doctor(repo, AURA_PKG_LIBZSTD=missing)
        row = next(c for c in report["checks"] if c["name"] == "lib:libzstd")
        self.assertNotEqual(row["status"], "ok")
        self.assertIn("libzstd", row["hint"])
        # A bare name would go through the loader path the override exists to avoid.
        _ran, report = self.doctor(repo, AURA_PKG_LIBZSTD="libzstd.so.1")
        row = next(c for c in report["checks"] if c["name"] == "lib:libzstd")
        self.assertNotEqual(row["status"], "ok")
        self.assertIn("must be an absolute path", row["detail"])

    def test_doctor_all_ok(self) -> None:
        plain = self.root / "plain"
        plain.mkdir()
        ran, report = self.doctor(plain, PATH=str(self.full_path()))
        self.assertEqual(ran.returncode, 0, ran.stdout)
        self.assertTrue(report["ok"])
        self.assertIsNone(report["project"])
        bad = [c for c in report["checks"] if c["status"] != "ok"]
        self.assertEqual(bad, [])
        names = {c["name"] for c in report["checks"]}
        for name in (
            "tool:git",
            "tool:curl",
            "tool:tar",
            "tool:zstd",
            "lib:libzstd",
            "env:AURA_PKG_INDEX",
            "env:AURA_PKG_MIRROR",
            "env:AURA_PKG_OFFLINE",
            "cache",
        ):
            self.assertIn(name, names)
        for row in report["checks"]:
            self.assertEqual(set(row), {"name", "status", "detail", "hint"})

    def test_doctor_fails_on_needed_tool(self) -> None:
        project = self.git_project()
        ran, report = self.doctor(project, PATH=str(self.bare))
        self.assertEqual(ran.returncode, 1, ran.stdout)
        self.assertFalse(report["ok"])
        status = {c["name"]: c["status"] for c in report["checks"]}
        self.assertEqual(status["tool:git"], "fail")
        self.assertEqual(status["tool:zstd"], "warn")
        self.assertIn("git", {n["tool"] for n in report["needs"]})

    def test_vendor_needs_nothing(self) -> None:
        project = self.git_project()
        vendored = self.invoke(project, ["vendor"])
        self.assertEqual(vendored.returncode, 0, vendored.stderr)
        force_rmtree(self.home / ".aura")
        ran = self.invoke(project, ["run", "--frozen", "--quiet"], PATH=str(self.bare))
        self.assertEqual(ran.returncode, 0, ran.stderr)
        self.assertIn("hello-dep", ran.stdout)
        doc, report = self.doctor(project, PATH=str(self.bare))
        self.assertEqual(report["needs"], [])
        self.assertEqual(report["summary"], "no external tools needed")
        status = {c["name"]: c["status"] for c in report["checks"]}
        self.assertEqual(status["tool:git"], "warn")
        self.assertEqual(doc.returncode, 0, doc.stdout)

    def test_tool_table_matches_code(self) -> None:
        header = GUARD_HH.read_text()
        enum = re.search(r"enum class Tool\s*:\s*std::uint8_t\s*\{([^}]*)\}", header)
        self.assertIsNotNone(enum)
        members = [m.strip() for m in enum.group(1).split(",") if m.strip()]
        source = GUARD_CPP.read_text()
        programs = dict(re.findall(r'case Tool::(\w+):\s*return "([^"]+)";', source.split("tool_purpose")[0]))
        self.assertEqual(sorted(programs), sorted(members))
        guide = GUIDE.read_text()
        section = guide.split("## External tools", 1)[1].split("\n## ", 1)[0]
        # The tool table is the first table of the section (header "| Tool |");
        # the --json field table below it is not a list of tools.
        table = section.split("| Tool |", 1)[1].split("\n\n", 1)[0]
        rows = re.findall(r"^\| `([^`]+)`", table, re.M)
        documented = {row.split()[0] for row in rows}
        for program in programs.values():
            self.assertIn(program, documented, f"tool {program} missing from docs/pkg/guide.md")
        extra = documented - set(programs.values())
        self.assertEqual(extra, {"libzstd.so.1", "cc"}, "documented tools without a Tool enum member")
        # Every child process the package manager starts goes through run_tool,
        # except the two documented ones: cc for `aura pkg build` and the
        # replay of aura itself in the package trial.
        allowed = {
            "src/compiler/package_fetch_guard.cpp": "run_tool",
            "src/compiler/package_native.cpp": "run_compiler",
            "src/cli/package_trial.cpp": "run_child",
        }
        files = sorted((ROOT / "src" / "compiler").glob("package_*.cpp")) + sorted(
            (ROOT / "src" / "cli").glob("package_*.cpp")
        )
        for path in files:
            rel = path.relative_to(ROOT).as_posix()
            text = path.read_text()
            hits = re.findall(r"::(?:execvp?|execve|posix_spawnp?|popen|system)\s*\(", text)
            if rel in allowed:
                self.assertLessEqual(len(hits), 1, rel)
                if hits:
                    self.assertIn(allowed[rel], text)
            else:
                self.assertEqual(hits, [], f"{rel} starts a child outside run_tool; register a Tool")


def load_tests(loader, tests, pattern):
    del loader, tests, pattern
    suite = unittest.TestSuite()
    for _issue, _title, spec in CASES:
        class_name, method_name = spec.split(".")
        suite.addTest(getattr(sys.modules[__name__], class_name)(method_name))
    return suite


if __name__ == "__main__":
    unittest.main()
