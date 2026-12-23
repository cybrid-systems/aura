"""Process checks for the package templates and the commands in docs/pkg.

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

PROCESS_THEME = "package templates"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 240
CASES = (
    (5712, "package template tests, publishes, resolves, vendors, yanks", "PkgTemplates.test_package_flow"),
    (5712, "native-package template builds and calls under allow-native", "PkgTemplates.test_native_flow"),
    (5712, "--template matches the positional template", "PkgTemplates.test_template_flag"),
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
    # A host token or gh login would make plain `aura publish` open a real PR.
    "GITHUB_TOKEN",
    "GH_TOKEN",
)
CHECKER = ROOT / "tools" / "pkg" / "check_index.py"


def git(repo: Path, *args: str) -> str:
    ran = subprocess.run(
        ["git", "-C", str(repo), "-c", "user.email=test@aura.local", "-c", "user.name=Aura Test", *args],
        check=True,
        capture_output=True,
        text=True,
    )
    return ran.stdout.strip()


def release(repo: Path, tag: str) -> None:
    git(repo, "init", "-q", "-b", "main")
    git(repo, "add", ".")
    git(repo, "commit", "-q", "-m", tag)
    git(repo, "tag", tag)


def index_path(index: Path, name: str) -> Path:
    return index / name[0:2] / name[2:4] / name


class PkgTemplates(unittest.TestCase):
    def setUp(self) -> None:
        self.root = Path(tempfile.mkdtemp(prefix="pkg-templates-"))
        self.home = self.root / "home"
        self.home.mkdir()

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
        env.update(extra)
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

    def check(self, index: Path, base: Path | None = None) -> None:
        cmd = [sys.executable, str(CHECKER), str(index)]
        if base is not None:
            cmd += ["--base", str(base)]
        ran = subprocess.run(cmd, capture_output=True, text=True, timeout=wait_utils.scaled_timeout(120))
        self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)

    def app(self, name: str, dep: str, allow: bool = False) -> Path:
        project = self.root / name
        project.mkdir()
        extra = f"\n[allow-native]\n{dep.split(' ')[0]} = true\n" if allow else ""
        (project / "aura.toml").write_text(
            f'name = "{name}"\nentry = "main.aura"\npreset = "dev"\n\n[dependencies]\n{dep}\n{extra}'
        )
        return project

    def test_package_flow(self) -> None:
        self.ok(self.root, "new", "package", "greeter")
        pkg = self.root / "greeter"
        for rel in ("aura.toml", "greet.aura", "main.aura", "tests/greet_test.aura", ".github/workflows/ci.yml"):
            self.assertTrue((pkg / rel).is_file(), rel)
        self.assertIn("ok   tests/greet_test.aura", self.ok(pkg, "test"))
        self.assertEqual(self.ok(pkg, "run", "--quiet"), "hello, aura\n")

        local = self.app("local", f'greeter = {{ path = "{pkg}" }}')
        (local / "main.aura").write_text('(require "greeter/greet" all:)\n(display (greet "path"))\n(newline)\n')
        self.assertEqual(self.ok(local, "run", "--quiet"), "hello, path\n")

        release(pkg, "v0.1.0")
        line = json.loads(self.ok(pkg, "publish", "--no-pr"))
        self.assertEqual((line["name"], line["vers"], line["yanked"]), ("greeter", "0.1.0", False))
        index = self.root / "index"
        index.mkdir()
        (index / "config.json").write_text('{"version":1,"dl-mirror":[],"keys":[]}\n')
        self.ok(pkg, "publish", "--index", str(index))
        self.ok(pkg, "publish", "--index", str(index))
        self.assertEqual(len(index_path(index, "greeter").read_text().splitlines()), 1)
        self.check(index)

        user = self.app("user", 'greeter = { version = "^0.1" }')
        (user / "main.aura").write_text('(require "greeter/greet" all:)\n(display (greet "index"))\n(newline)\n')
        self.assertEqual(self.ok(user, "run", "--quiet", AURA_PKG_INDEX=str(index)), "hello, index\n")
        lock = (user / "aura.lock").read_text()
        self.assertIn('name = "greeter"', lock)
        self.assertIn(line["commit"], lock)
        self.assertIn(line["tree"], lock)
        self.ok(user, "run", "--quiet", "--locked", AURA_PKG_INDEX=str(index))
        self.ok(user, "vendor", AURA_PKG_INDEX=str(index))
        self.assertTrue((user / "vendor" / "MANIFEST").is_file())
        self.assertEqual(self.ok(user, "run", "--quiet", AURA_PKG_OFFLINE="1"), "hello, index\n")
        self.assertEqual(self.ok(user, "run", "--quiet", "--frozen"), "hello, index\n")
        self.assertIn("greeter", self.ok(user, "pkg", "audit"))

        base = self.root / "index-base"
        shutil.copytree(index, base)
        path = index_path(index, "greeter")
        path.write_text(path.read_text().replace('"yanked":false', '"yanked":true'))
        self.check(index, base)

    def test_native_flow(self) -> None:
        self.ok(self.root, "new", "native-package", "fastsum")
        pkg = self.root / "fastsum"
        self.assertIn("fastsum_probe", (pkg / "native" / "ext.c").read_text())
        self.assertEqual(json.loads((pkg / "native" / "MANIFEST.json").read_text())["probe"], "fastsum_probe")
        self.ok(pkg, "test")
        release(pkg, "v0.1.0")
        line = json.loads(self.ok(pkg, "publish", "--no-pr"))
        built = json.loads(self.ok(pkg, "pkg", "build", "--dest", str(self.root / "dist")))
        self.assertEqual(set(built), {"target", "url", "sha256"})
        line["native"] = [built]
        index = self.root / "index"
        index.mkdir()
        (index / "config.json").write_text('{"version":1,"dl-mirror":[],"keys":[]}\n')
        out = index_path(index, "fastsum")
        out.parent.mkdir(parents=True)
        out.write_text(json.dumps(line, separators=(",", ":")) + "\n")
        self.check(index)

        main = '(require "fastsum/greet" all:)\n(display (greet "native"))\n(newline)\n'
        refused = self.app("refused", 'fastsum = { version = "^0.1" }')
        (refused / "main.aura").write_text(main)
        ran = self.aura(refused, "run", "--quiet", AURA_PKG_INDEX=str(index))
        self.assertNotEqual(ran.returncode, 0, ran.stdout)
        self.assertIn("fastsum", ran.stderr)

        user = self.app("user", 'fastsum = { version = "^0.1" }', allow=True)
        (user / "main.aura").write_text(main)
        self.assertEqual(self.ok(user, "run", "--quiet", AURA_PKG_INDEX=str(index)), "hello, native\n")
        self.assertEqual(self.ok(user, "pkg", "call", "fastsum", "fastsum_probe", AURA_PKG_INDEX=str(index)), "42\n")

    def test_template_flag(self) -> None:
        self.ok(self.root, "new", "package", "pkgfirst")
        self.ok(self.root, "new", "--template", "package", "pkgsecond")
        self.ok(self.root, "new", "pkgthird", "--template", "package")

        def files(d: Path) -> dict[str, str]:
            return {
                p.relative_to(d).as_posix(): p.read_text().replace(d.name, "N") for p in d.rglob("*") if p.is_file()
            }

        self.assertEqual(files(self.root / "pkgfirst"), files(self.root / "pkgsecond"))
        self.assertEqual(files(self.root / "pkgfirst"), files(self.root / "pkgthird"))
        bad = self.aura(self.root, "new", "--template", "nope", "d")
        self.assertNotEqual(bad.returncode, 0)
        self.assertIn("unknown template 'nope'", bad.stderr)


def load_tests(loader, tests, pattern):
    del loader, tests, pattern
    suite = unittest.TestSuite()
    for _issue, _title, spec in CASES:
        class_name, method_name = spec.split(".")
        suite.addTest(getattr(sys.modules[__name__], class_name)(method_name))
    return suite


if __name__ == "__main__":
    unittest.main()
