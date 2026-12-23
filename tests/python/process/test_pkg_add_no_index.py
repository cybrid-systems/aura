"""Process checks for aura add / update with remote dependencies and no index.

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

PROCESS_THEME = "package management"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 120
CASES = (
    (5843, "add --git with no index fails and leaves aura.toml", "AddNoIndex.test_add_git_fails_and_rolls_back"),
    (5843, "add of a path dependency still works with no index", "AddNoIndex.test_add_path_still_works"),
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

MANIFEST = '[package]\nname = "no-index-app"\nversion = "0.0.1"\n'


class AddNoIndex(unittest.TestCase):
    def setUp(self) -> None:
        self.root = Path(tempfile.mkdtemp(prefix="aura-add-no-index-"))
        self.home = self.root / "home"
        self.home.mkdir()
        self.project = self.root / "app"
        self.project.mkdir()
        (self.project / "aura.toml").write_text(MANIFEST, encoding="utf-8")

    def tearDown(self) -> None:
        shutil.rmtree(self.root, ignore_errors=True)

    def aura(self, *args: str) -> subprocess.CompletedProcess[str]:
        env = dict(os.environ)
        for key in _DROP:
            env.pop(key, None)
        env["HOME"] = str(self.home)
        env["AURA_RUNTIME_DIR"] = str(ROOT)
        return subprocess.run(
            [str(AURA_BIN), *args],
            cwd=self.project,
            capture_output=True,
            text=True,
            env=env,
            timeout=wait_utils.scaled_timeout(60),
        )

    def test_add_git_fails_and_rolls_back(self) -> None:
        # A well-formed git url (aura.toml validation only takes :// or git@
        # forms), so the run reaches the missing-index path under test. The
        # repository is never contacted: without an index nothing resolves.
        url = (self.root / "no-such-repo").as_uri()
        ran = self.aura("add", "remote-pkg@^0.1.0", "--git", url)
        self.assertNotEqual(ran.returncode, 0, ran.stdout)
        self.assertNotIn("added", ran.stdout)
        self.assertIn("aura index update", ran.stderr)
        self.assertEqual((self.project / "aura.toml").read_text(encoding="utf-8"), MANIFEST)
        self.assertFalse((self.project / "aura.lock").exists())

    def test_add_path_still_works(self) -> None:
        dep = self.root / "dep"
        dep.mkdir()
        (dep / "aura.toml").write_text('[package]\nname = "local-dep"\nversion = "0.1.0"\n', encoding="utf-8")
        ran = self.aura("add", "local-dep", "--path", str(dep))
        self.assertEqual(ran.returncode, 0, ran.stderr)
        self.assertIn("added", ran.stdout)


def load_tests(loader, tests, pattern):
    del loader, tests, pattern
    suite = unittest.TestSuite()
    for _issue, _title, spec in CASES:
        class_name, method_name = spec.split(".")
        suite.addTest(getattr(sys.modules[__name__], class_name)(method_name))
    return suite


if __name__ == "__main__":
    unittest.main()
