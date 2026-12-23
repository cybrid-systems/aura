"""Process checks for the package-capability table and call-depth limits.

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

PROCESS_THEME = "package capability"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 240
CASES = (
    (
        5819,
        "100 named packages load and the capability check still names the package",
        "PackageLimits.test_hundred_packages_load",
    ),
    (
        5819,
        "alternating app/package callbacks recurse to depth 500",
        "PackageLimits.test_alternating_callbacks_depth",
    ),
    (
        5819,
        "a lowered depth limit fails with package-depth-exceeded",
        "PackageLimits.test_depth_limit_is_configurable",
    ),
    (
        5819,
        "a full package table fails with package-table-full before the module runs",
        "PackageLimits.test_table_full_names_the_package",
    ),
    (
        5819,
        "four fibers recurse across the package boundary at once",
        "PackageLimits.test_four_fibers_recurse_independently",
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
    "AURA_PACKAGE_DEPTH_LIMIT",
)

URL = "http://127.0.0.1:1"

# walk calls back into the application closure; the callback calls walk
# again. Not in tail position, so every boundary crossing holds a frame.
WALKER = """(export walk)
(define (walk n f)
  (if (= n 0)
      0
      (+ 1 (f (- n 1)))))
"""

RECURSE = """(require "walker/mod")
(define (again n) (walk n again))
"""


def invoke(cwd: Path, args: list[str], extra_env: dict[str, str] | None = None) -> subprocess.CompletedProcess[str]:
    env = dict(os.environ)
    for key in _DROP:
        env.pop(key, None)
    if extra_env:
        env.update(extra_env)
    return subprocess.run(
        [str(AURA_BIN), *args],
        cwd=cwd,
        capture_output=True,
        text=True,
        env=env,
        timeout=wait_utils.scaled_timeout(180),
    )


def blob(proc: subprocess.CompletedProcess[str]) -> str:
    return proc.stdout + proc.stderr


def package_toml(name: str, capabilities: str = "") -> str:
    caps = f"capabilities = [{capabilities}]\n" if capabilities else ""
    return f'[package]\nname = "{name}"\nversion = "0.1.0"\n{caps}'


def write_project(root: Path, main: str, packages: dict[str, tuple[str, str]]) -> None:
    """packages: name -> (aura.toml text, mod.aura text)."""
    root.mkdir(parents=True, exist_ok=True)
    deps = "".join(f'{name} = {{ path = "vendor/{name}" }}\n' for name in packages)
    (root / "aura.toml").write_text(f'name = "app"\nentry = "main.aura"\n\n[dependencies]\n{deps}', encoding="utf-8")
    (root / "main.aura").write_text(main, encoding="utf-8")
    for name, (toml, mod) in packages.items():
        dest = root / "vendor" / name
        dest.mkdir(parents=True, exist_ok=True)
        (dest / "aura.toml").write_text(toml, encoding="utf-8")
        (dest / "mod.aura").write_text(mod, encoding="utf-8")


def numbered(count: int) -> dict[str, tuple[str, str]]:
    return {f"p{i}": (package_toml(f"p{i}"), f"(export v{i})\n(define (v{i}) {i})\n") for i in range(count)}


class PackageLimits(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def test_hundred_packages_load(self) -> None:
        project = self.root / "hundred"
        packages = numbered(100)
        packages["quiet"] = (
            package_toml("quiet", '"fs"'),
            f'(export poke)\n(require "std/net")\n(define (poke)\n  (http-get "{URL}" 1))\n',
        )
        requires = "".join(f'(require "p{i}/mod")\n' for i in range(100))
        total = " ".join(f"(v{i})" for i in range(100))
        main = requires + f'(display (+ {total}))\n(newline)\n(require "quiet/mod")\n(poke)\n'
        write_project(project, main, packages)
        ran = invoke(project, ["run", "--quiet", "--grant", "network"])
        text = blob(ran)
        self.assertIn(str(sum(range(100))), ran.stdout, text)
        self.assertNotEqual(ran.returncode, 0, text)
        self.assertIn("not declared by package quiet", text)
        self.assertNotIn("package-table-full", text)
        self.assertNotIn("too many packages", text)

    def test_alternating_callbacks_depth(self) -> None:
        project = self.root / "deep"
        write_project(
            project, RECURSE + "(display (again 500))\n(newline)\n", {"walker": (package_toml("walker"), WALKER)}
        )
        ran = invoke(project, ["run", "--quiet"])
        self.assertEqual(ran.returncode, 0, blob(ran))
        self.assertEqual(ran.stdout, "500\n")

    def test_depth_limit_is_configurable(self) -> None:
        project = self.root / "limited"
        write_project(
            project, RECURSE + "(display (again 200))\n(newline)\n", {"walker": (package_toml("walker"), WALKER)}
        )
        ran = invoke(project, ["run", "--quiet"], {"AURA_PACKAGE_DEPTH_LIMIT": "100"})
        text = blob(ran)
        self.assertNotEqual(ran.returncode, 0, text)
        self.assertIn("package-depth-exceeded", text)
        self.assertIn("(limit 100)", text)
        self.assertNotIn("too many packages", text)
        fits = invoke(project, ["run", "--quiet"], {"AURA_PACKAGE_DEPTH_LIMIT": "1000"})
        self.assertEqual(fits.returncode, 0, blob(fits))
        self.assertEqual(fits.stdout, "200\n")

    def test_table_full_names_the_package(self) -> None:
        # 1022 named packages fill the table (slots 0/1 are root and std).
        project = self.root / "full"
        packages = numbered(1022)
        packages["overflow"] = (
            package_toml("overflow"),
            '(export late)\n(display "overflow-body-ran")\n(newline)\n(define (late) 1)\n',
        )
        requires = "".join(f'(require "p{i}/mod")\n' for i in range(1022))
        write_project(project, requires + '(require "overflow/mod")\n(display (late))\n', packages)
        ran = invoke(project, ["run", "--quiet"])
        text = blob(ran)
        self.assertNotEqual(ran.returncode, 0, text)
        self.assertIn("package-table-full: package overflow", text)
        self.assertIn("limit 1022", text)
        self.assertNotIn("overflow-body-ran", text)

    def test_four_fibers_recurse_independently(self) -> None:
        project = self.root / "fibers"
        main = (
            RECURSE
            + "(define fs (map (lambda (k) (fiber:spawn (lambda () (+ k (again 100))))) (list 1 2 3 4)))\n"
            + "(display (map fiber:join fs))\n(newline)\n"
        )
        write_project(project, main, {"walker": (package_toml("walker"), WALKER)})
        ran = invoke(project, ["run", "--quiet"])
        self.assertEqual(ran.returncode, 0, blob(ran))
        self.assertEqual(ran.stdout, "(101 102 103 104)\n")


if __name__ == "__main__":
    unittest.main()
