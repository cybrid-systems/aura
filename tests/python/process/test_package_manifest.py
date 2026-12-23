"""Process checks for the aura.toml package manifest.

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

PROCESS_THEME = "package-manifest"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 180
CASES = (
    (5694, "app example dumps", "PackageManifest.test_app_example_dumps"),
    (5694, "package example dumps", "PackageManifest.test_package_example_dumps"),
    (5694, "channel pin still runs", "PackageManifest.test_channel_pin_still_runs"),
    (5694, "empty and live-tune dump", "PackageManifest.test_empty_and_live_tune_dump"),
    (5694, "app name is not a package name", "PackageManifest.test_app_name_is_not_a_package_name"),
    (5694, "illegal constraints", "PackageManifest.test_illegal_constraints"),
    (5694, "reserved names", "PackageManifest.test_reserved_names"),
    (5694, "unknown field and table", "PackageManifest.test_unknown_field_and_table"),
    (5694, "native missing abi", "PackageManifest.test_native_missing_abi"),
    (5694, "branch and git hash rejected", "PackageManifest.test_branch_and_git_hash_rejected"),
    (5694, "single file ignores manifest", "PackageManifest.test_single_file_ignores_manifest"),
    (5694, "dump does not run", "PackageManifest.test_dump_does_not_run"),
)

APP = """\
name = "svc"
entry = "main.aura"

[dependencies]
aura = "0.3.9"                       # existing pin
aura-pg = { git = "https://github.com/cybrid-systems/aura-pg", version = "^0.1" }
mylib = { path = "../mylib" }
aura-kafka = { version = "^0.1" }

[allow-native]
aura-kafka = true
"""

APP_DUMP = """\
ok
app.name=svc
app.entry=main.aura
app.preset=
app.out=
aura=0.3.9
dep aura-pg git=https://github.com/cybrid-systems/aura-pg version=^0.1 official=1
dep mylib path=../mylib
dep aura-kafka version=^0.1 official=1
allow aura-kafka=true
"""

PACKAGE = """\
[package]
name = "aura-pg"
version = "0.1.0"
aura = ">=0.3.9"
license = "Apache-2.0"
capabilities = ["network"]
exports = ["aura-pg", "aura-pg/pool"]

[native]
abi = 1
targets = ["linux-x86_64-gnu", "linux-arm64-gnu"]
"""

PACKAGE_DUMP = """\
ok
app.name=
app.entry=
app.preset=
app.out=
aura=
package.name=aura-pg
package.version=0.1.0
package.aura=>=0.3.9
package.license=Apache-2.0
package.capabilities=network
package.exports=aura-pg,aura-pg/pool
native.abi=1
native.targets=linux-x86_64-gnu,linux-arm64-gnu
"""

HELLO = '(display "hello-manifest")\n(newline)\n'
RAN = '(display "RAN")\n(newline)\n'


def invoke(cwd: Path, args: list[str], extra: dict[str, str] | None = None) -> subprocess.CompletedProcess[str]:
    env = dict(os.environ)
    for key in ("AURA_SANDBOX", "AURA_PRESET", "AURA_KEEP_GOING", "AURA_PATH", "AURA_MANIFEST_DUMP"):
        env.pop(key, None)
    if extra:
        env.update(extra)
    return subprocess.run(
        [str(AURA_BIN), *args],
        cwd=cwd,
        capture_output=True,
        text=True,
        env=env,
        timeout=wait_utils.scaled_timeout(30),
    )


class PackageManifest(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def project(self, toml: str, program: str | None = None) -> Path:
        dest = self.root / "proj"
        if dest.exists():
            dest = self.root / f"proj-{len(list(self.root.iterdir()))}"
        dest.mkdir()
        (dest / "aura.toml").write_text(toml)
        if program is not None:
            (dest / "main.aura").write_text(program)
        return dest

    def dump(self, toml: str) -> subprocess.CompletedProcess[str]:
        dest = self.project(toml)
        return invoke(dest, ["run"], {"AURA_MANIFEST_DUMP": "1"})

    def assert_dump(self, toml: str, expected: str) -> None:
        result = self.dump(toml)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, expected)

    def assert_located(self, toml: str, line: int, needle: str, args: list[str] | None = None) -> None:
        dest = self.project(toml, RAN)
        result = invoke(dest, args or ["run"])
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn(f"aura.toml:{line}:", result.stderr)
        self.assertIn(needle, result.stderr)
        self.assertNotIn("RAN", result.stdout)

    def test_app_example_dumps(self) -> None:
        self.assert_dump(APP, APP_DUMP)
        extra = (
            "[dependencies]\n"
            'aura-pg = { git = "git@github.com:cybrid-systems/aura-pg.git", version = "^0.1" }\n'
            'sample = { version = "=1" }\n'
            'quoted = { path = "../a\\"b" }\n'
        )
        result = self.dump(extra)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(
            "dep aura-pg git=git@github.com:cybrid-systems/aura-pg.git version=^0.1 official=1",
            result.stdout,
        )
        self.assertIn("dep sample version==1\n", result.stdout)
        self.assertIn('dep quoted path=../a"b\n', result.stdout)

    def test_package_example_dumps(self) -> None:
        self.assert_dump(PACKAGE, PACKAGE_DUMP)
        both = 'name = "svc"\nentry = "main.aura"\n' + PACKAGE
        result = self.dump(both)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("app.name=svc\napp.entry=main.aura\n", result.stdout)
        self.assertIn("package.name=aura-pg\n", result.stdout)
        spanned = '[package]\nname = "aura-pg"\nversion = "0.1.0"\ncapabilities = [\n  "network",\n  "fs",\n]\n'
        result = self.dump(spanned)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("package.capabilities=network,fs\n", result.stdout)

    def test_channel_pin_still_runs(self) -> None:
        toml = """\
name = "svc"
entry = "main.aura"
preset = "dev"
out = "out"

# The aura release this project was made with.
[dependencies]
aura = "nightly"
#   aura-pg = { git = "https://github.com/cybrid-systems/aura-pg", version = "^0.1" }
#   mylib = { path = "../mylib" }
#   aura-kafka = { version = "^0.1" }
"""
        dest = self.project(toml, HELLO)
        ran = invoke(dest, ["run"])
        self.assertEqual(ran.returncode, 0, ran.stderr)
        self.assertIn("hello-manifest", ran.stdout)
        self.assertIn("entry=main.aura", ran.stderr)
        tested = invoke(dest, ["test"])
        self.assertEqual(tested.returncode, 0, tested.stdout + tested.stderr)
        self.assertIn("no tests", tested.stdout)

    def test_empty_and_live_tune_dump(self) -> None:
        self.assert_dump(
            "",
            "ok\napp.name=\napp.entry=\napp.preset=\napp.out=\naura=\n",
        )
        live = invoke(ROOT / "examples" / "live-tune", ["run"], {"AURA_MANIFEST_DUMP": "1"})
        self.assertEqual(live.returncode, 0, live.stderr)
        self.assertEqual(
            live.stdout,
            "ok\napp.name=live-tune\napp.entry=server.aura\napp.preset=dev\napp.out=out\naura=nightly\n",
        )

    def test_app_name_is_not_a_package_name(self) -> None:
        for name in ("aura-project", "aura-mine", "Aura Project"):
            result = self.dump(f'name = "{name}"\n')
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn(f"app.name={name}\n", result.stdout)
            self.assertNotIn("reserved", result.stderr)

    def test_illegal_constraints(self) -> None:
        needle = "version constraint needs ^, ~, =, or >="
        self.assert_located('[dependencies]\nmylib = { version = "1.2.3" }\n', 2, needle)
        self.assert_located('[dependencies]\nmylib = { version = "*" }\n', 2, needle)
        self.assert_located('[dependencies]\nmylib = { version = "v0.1.0" }\n', 2, needle)
        self.assert_located(
            '[dependencies]\nmylib = "0.1.0"\n',
            2,
            'dependency "mylib" needs a table; aura is the only string pin',
        )

    def test_reserved_names(self) -> None:
        self.assert_located(
            '[package]\nname = "aura-mine"\nversion = "0.1.0"\n',
            2,
            'name "aura-mine" is reserved for an official package',
        )
        self.assert_located(
            '[package]\nname = "aura"\nversion = "0.1.0"\n',
            2,
            'name "aura" is reserved',
        )
        self.assert_located(
            '[dependencies]\naura = { git = "https://github.com/cybrid-systems/aura-pg", version = "^0.1" }\n',
            2,
            'name "aura" is reserved',
        )
        self.assert_located(
            "[allow-native]\naura-mine = true\n",
            2,
            'name "aura-mine" is reserved for an official package',
        )
        self.assert_located(
            '[dependencies]\naura-mine = { path = "../mylib" }\n',
            2,
            'name "aura-mine" is reserved for an official package',
        )
        self.assert_located(
            '[package]\nname = "Aura-Pg"\nversion = "0.1.0"\n',
            2,
            'package name "Aura-Pg" must be lowercase letters, digits, and hyphens',
        )

    def test_unknown_field_and_table(self) -> None:
        self.assert_located("foo = 1\n", 1, 'unknown field "foo"')
        self.assert_located('[project]\nname = "p"\n', 1, 'unknown table "project"', ["test"])
        self.assert_located("preset = dev\n", 1, "expected a string")
        self.assert_located('name = "svc"\nname = "other"\n', 2, 'duplicate key "name"')

    def test_native_missing_abi(self) -> None:
        self.assert_located(
            'name = "svc"\nentry = "main.aura"\n\n[native]\ntargets = ["linux-x86_64-gnu"]\n',
            4,
            "native needs an integer abi",
        )
        self.assert_located('[native]\nabi = "1"\n', 2, "native abi must be an integer")
        self.assert_located("[native]\nabi = 0\n", 2, "native abi must be an integer >= 1")

    def test_branch_and_git_hash_rejected(self) -> None:
        self.assert_located(
            '[dependencies]\nmylib = { path = "../mylib", branch = "main" }\n',
            2,
            'unknown field "branch"',
        )
        self.assert_located(
            '[dependencies]\naura-pg = { git = "https://github.com/cybrid-systems/aura-pg#main", version = "^0.1" }\n',
            2,
            "git url must not contain '#'",
        )
        self.assert_located(
            '[dependencies]\naura-pg = { git = "https://github.com/cybrid-systems/aura-pg" }\n',
            2,
            'dependency "aura-pg" git needs a version',
        )
        self.assert_located(
            '[dependencies]\nmylib = { path = "../mylib", version = "^0.1" }\n',
            2,
            'dependency "mylib" path cannot carry a version',
        )

    def test_single_file_ignores_manifest(self) -> None:
        dest = self.project('[project]\nname = "p"\n', HELLO)
        result = invoke(dest, ["main.aura"])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("hello-manifest", result.stdout)
        self.assertNotIn("unknown table", result.stderr)

    def test_dump_does_not_run(self) -> None:
        dest = self.project('name = "svc"\nentry = "main.aura"\n', RAN)
        dumped = invoke(dest, ["run"], {"AURA_MANIFEST_DUMP": "1"})
        self.assertEqual(dumped.returncode, 0, dumped.stderr)
        self.assertIn("app.name=svc\n", dumped.stdout)
        self.assertNotIn("RAN", dumped.stdout)
        self.assertNotIn("RAN", dumped.stderr)


def load_tests(loader, tests, pattern):
    suite = unittest.TestSuite()
    for _issue, _title, spec in CASES:
        class_name, method_name = spec.split(".")
        suite.addTest(getattr(sys.modules[__name__], class_name)(method_name))
    return suite


if __name__ == "__main__":
    unittest.main()
