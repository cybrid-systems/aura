"""Process checks for requiring a package's modules by its own name.

The case table is the runner contract. Issue numbers stay in the rows,
so this banner names no issue.
"""

from __future__ import annotations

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

PROCESS_THEME = "package modules"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 120
CASES = (
    (5823, "a package requires its own module by package name", "SelfRequire.test_own_tree_file"),
    (5823, "aura run in the package project resolves its own name", "SelfRequire.test_own_tree_run"),
    (
        5823,
        "a path dependency's module requires a sibling by package name",
        "SelfRequire.test_path_dependency_inner_require",
    ),
    (5823, "another name is still not the package", "SelfRequire.test_other_name_still_fails"),
    (5840, "--jit inlines a self-require from the package root", "SelfRequire.test_jit_own_tree_file"),
    (5840, "--jit inlines a self-require from a subdirectory", "SelfRequire.test_jit_own_tree_subdir"),
    (5840, "--jit inlines a path dependency's inner require", "SelfRequire.test_jit_path_dependency"),
)

_DROP = (
    "AURA_SANDBOX",
    "AURA_PRESET",
    "AURA_KEEP_GOING",
    "AURA_PATH",
    "AURA_PKG_CATALOG",
    "AURA_PKG_OFFLINE",
    "AURA_PKG_FROZEN",
    "AURA_PKG_MIRROR",
    "AURA_PKG_PROJECT",
    "AURA_PKG_INDEX",
)

MANIFEST = """name = "demo-pkg"
entry = "use-by-pkg.aura"
preset = "dev"

[package]
name = "demo-pkg"
version = "0.0.1"
aura = ">=0.3.9"
license = "Apache-2.0"
exports = ["demo-pkg/util", "demo-pkg/wrap"]
"""


class SelfRequire(unittest.TestCase):
    def setUp(self) -> None:
        self.root = Path(tempfile.mkdtemp(prefix="self-require-"))
        self.home = self.root / "home"
        self.home.mkdir()
        self.pkg = self.root / "demo-pkg"
        self.pkg.mkdir()
        (self.pkg / "aura.toml").write_text(MANIFEST)
        (self.pkg / "util.aura").write_text("(export util-id)\n(define (util-id x) x)\n")
        # A module that reaches its sibling by package name.
        (self.pkg / "wrap.aura").write_text(
            '(require "demo-pkg/util" all:)\n(export wrap-id)\n(define (wrap-id x) (+ 1 (util-id x)))\n'
        )
        (self.pkg / "use-by-pkg.aura").write_text('(require "demo-pkg/util" all:)\n(display (util-id 7))\n(newline)\n')

    def tearDown(self) -> None:
        shutil.rmtree(self.root, ignore_errors=True)

    def aura(self, cwd: Path, *args: str) -> subprocess.CompletedProcess[str]:
        env = dict(os.environ)
        for key in _DROP:
            env.pop(key, None)
        env["HOME"] = str(self.home)
        # An empty local index: nothing here may reach the network.
        index = self.root / "no-index"
        index.mkdir(exist_ok=True)
        env["AURA_PKG_INDEX"] = str(index)
        return subprocess.run(
            [str(AURA_BIN), *args],
            cwd=cwd,
            capture_output=True,
            text=True,
            env=env,
            timeout=wait_utils.scaled_timeout(60),
        )

    def test_own_tree_file(self) -> None:
        ran = self.aura(self.pkg, "--quiet", "use-by-pkg.aura")
        self.assertEqual(ran.returncode, 0, ran.stderr)
        self.assertEqual(ran.stdout.strip(), "7")
        # Without all: the prefixed names come from the module's last path part.
        (self.pkg / "prefixed.aura").write_text('(require "demo-pkg/util")\n(display (util:util-id 5))\n')
        ran = self.aura(self.pkg, "--quiet", "prefixed.aura")
        self.assertEqual(ran.returncode, 0, ran.stderr)
        self.assertEqual(ran.stdout.strip(), "5")

    def test_own_tree_run(self) -> None:
        ran = self.aura(self.pkg, "run")
        self.assertEqual(ran.returncode, 0, ran.stderr)
        self.assertIn("7", ran.stdout)

    def test_path_dependency_inner_require(self) -> None:
        app = self.root / "consumer"
        app.mkdir()
        (app / "aura.toml").write_text(
            'name = "consumer"\nentry = "main.aura"\n\n[dependencies]\ndemo-pkg = { path = "../demo-pkg" }\n'
        )
        (app / "main.aura").write_text('(require "demo-pkg/wrap" all:)\n(display (wrap-id 8))\n(newline)\n')
        ran = self.aura(app, "run")
        self.assertEqual(ran.returncode, 0, ran.stderr)
        self.assertIn("9", ran.stdout)

    def assert_jit_inlined(self, ran: subprocess.CompletedProcess[str], want: str) -> None:
        self.assertEqual(ran.returncode, 0, ran.stderr)
        self.assertNotIn("cannot open module", ran.stderr)
        self.assertIn(want, ran.stdout)

    def test_jit_own_tree_file(self) -> None:
        ran = self.aura(self.pkg, "--quiet", "--jit", "use-by-pkg.aura")
        self.assert_jit_inlined(ran, "7")

    def test_jit_own_tree_subdir(self) -> None:
        tests_dir = self.pkg / "tests"
        tests_dir.mkdir()
        (tests_dir / "t.aura").write_text('(require "demo-pkg/wrap" all:)\n(display (wrap-id 3))\n(newline)\n')
        ran = self.aura(self.pkg, "--quiet", "--jit", "tests/t.aura")
        self.assert_jit_inlined(ran, "4")

    def test_jit_path_dependency(self) -> None:
        app = self.root / "consumer"
        app.mkdir()
        (app / "aura.toml").write_text(
            'name = "consumer"\nentry = "main.aura"\n\n[dependencies]\ndemo-pkg = { path = "../demo-pkg" }\n'
        )
        (app / "main.aura").write_text('(require "demo-pkg/wrap" all:)\n(display (wrap-id 8))\n(newline)\n')
        # aura run writes aura.lock (the path pin) for the inliner to read.
        self.assertEqual(self.aura(app, "run").returncode, 0)
        ran = self.aura(app, "--quiet", "--jit", "main.aura")
        self.assert_jit_inlined(ran, "9")

    def test_other_name_still_fails(self) -> None:
        (self.pkg / "other.aura").write_text('(require "other-pkg/util" all:)\n(display (util-id 1))\n')
        ran = self.aura(self.pkg, "--quiet", "other.aura")
        self.assertNotEqual(ran.returncode, 0, ran.stdout)
        self.assertIn("cannot resolve 'other-pkg/util'", ran.stderr)


def load_tests(loader, tests, pattern):
    del loader, tests, pattern
    suite = unittest.TestSuite()
    for _issue, _title, spec in CASES:
        class_name, method_name = spec.split(".")
        suite.addTest(getattr(sys.modules[__name__], class_name)(method_name))
    return suite


if __name__ == "__main__":
    unittest.main()
