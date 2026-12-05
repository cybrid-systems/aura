"""Process checks for the lib/std modules retired from std.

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

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tests" / "python"))

from _aura_harness import AURA_BIN  # noqa: E402

PROCESS_THEME = "std-retired"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 180
CASES = (
    (5710, "synthesize holds the merged surface", "StdRetired.test_synthesize_holds_the_merged_surface"),
    (5710, "forwarded names load and warn once", "StdRetired.test_forwarded_names_load_and_warn_once"),
    (5710, "removed names say where they went", "StdRetired.test_removed_names_say_where_they_went"),
    (5710, "moved files load by path", "StdRetired.test_moved_files_load_by_path"),
    (5707, "std name loads the moved module and warns", "StdRetired.test_std_name_loads_the_moved_module_and_warns"),
    (5707, "contrib package loads as a path dependency", "StdRetired.test_contrib_package_loads_as_a_path_dependency"),
    (5707, "evo algos left lib std", "StdRetired.test_evo_algos_left_lib_std"),
    (5708, "kir loads from contrib", "StdRetired.test_kir_loads_from_contrib"),
    (5709, "mcp loads from contrib", "StdRetired.test_mcp_loads_from_contrib"),
)

EVO_ALGOS = (
    "abc",
    "algo-select",
    "ant",
    "boids",
    "fss",
    "hyper-heuristic",
    "moead",
    "negative",
    "pareto",
    "portfolio",
    "pso",
    "qd",
    "surrogate",
    "swarm",
)
CONTRIB_EVO = ROOT / "lib" / "contrib" / "aura-evo-algos"
KIR = ("cgen", "kir", "kir-build", "kir-gpu", "kir-sched")
CONTRIB_KIR = ROOT / "lib" / "contrib" / "aura-kir"
CONTRIB_MCP = ROOT / "lib" / "contrib" / "aura-mcp"


def leaving(stem: str, package: str, issue: str) -> str:
    return f"warning: std/{stem} is leaving the standard library for the {package} package ({issue})"


SYNTHESIZE_NAMES = (
    "synthesize:test-driven",
    "synthesize:debug",
    "synthesize:project",
    "synthesize:compose",
    "synthesize:run-tests",
    "synthesize:eval-test",
    "synthesize:list-templates",
    "synthesize:list-help",
    "synthesize:pipeline",
)

REMOVED = (
    ("compat", "(query :children (query :parent n))"),
    ("edsl-test-harness", "std/test"),
    ("ast-viz", "tools/ast-viz.aura"),
    ("bench", "tests/bench/bench.aura"),
)


class StdRetired(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def run_file(self, name: str, text: str, cwd: Path | None = None) -> subprocess.CompletedProcess[str]:
        path = self.root / name
        path.write_text(text, encoding="utf-8")
        env = dict(os.environ)
        env["AURA_SANDBOX"] = "off"
        return subprocess.run(
            [str(AURA_BIN), str(path)],
            cwd=str(cwd or self.root),
            env=env,
            capture_output=True,
            text=True,
            timeout=60,
        )

    def test_synthesize_holds_the_merged_surface(self) -> None:
        body = "".join(f"(display (procedure? {n}))" for n in SYNTHESIZE_NAMES)
        r = self.run_file("s.aura", f'(require "std/synthesize" all:)\n{body}\n(newline)\n')
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(r.stdout.strip(), "#t" * len(SYNTHESIZE_NAMES))
        self.assertNotIn("merged into", r.stderr)
        r = self.run_file("l.aura", '(require "std/synthesize" all:)\n(display (synthesize:list-templates))\n')
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(r.stdout.strip(), "()")

    def test_forwarded_names_load_and_warn_once(self) -> None:
        src = (
            '(require "std/pipeline" all:)\n'
            '(require "std/synthesize-v2" all:)\n'
            '(require "std/pipeline" all:)\n'
            "(display (procedure? synthesize:pipeline))\n"
            "(display (procedure? synthesize:run-tests))\n"
        )
        r = self.run_file("f.aura", src)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(r.stdout.strip(), "#t#t")
        lines = [ln for ln in r.stderr.splitlines() if "merged into" in ln]
        self.assertEqual(
            lines,
            [
                'warning: std/pipeline was merged into std/synthesize (#5710); use (require "std/synthesize" all:)',
                'warning: std/synthesize-v2 was merged into std/synthesize (#5710); use (require "std/synthesize" all:)',
            ],
        )

    def test_removed_names_say_where_they_went(self) -> None:
        for stem, hint in REMOVED:
            with self.subTest(stem=stem):
                r = self.run_file(f"{stem}.aura", f'(require "std/{stem}" all:)\n(display "after")\n')
                self.assertNotEqual(r.returncode, 0)
                self.assertNotIn("after", r.stdout)
                out = r.stdout + r.stderr
                self.assertIn(f"std/{stem} was removed from the standard library (#5710)", out)
                self.assertIn(hint, out)

    def test_moved_files_load_by_path(self) -> None:
        src = (
            '(require "tools/ast-viz" all:)\n'
            "(display (procedure? ast:to-dot))\n"
            '(require "tests/bench/bench" all:)\n'
            "(display (> (task-count) 0))\n"
        )
        r = self.run_file("m.aura", src, cwd=ROOT)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(r.stdout.strip(), "#t#t")
        for stem in ("compat", "edsl-test-harness", "pipeline", "synthesize-v2", "ast-viz", "bench"):
            self.assertFalse((ROOT / "lib" / "std" / f"{stem}.aura").exists(), stem)

    def test_std_name_loads_the_moved_module_and_warns(self) -> None:
        src = (
            '(require "std/swarm" all:)\n'
            '(require "std/pareto" all:)\n'
            '(require "std/swarm" all:)\n'
            "(display (procedure? swarm:init))\n"
            "(display (procedure? pareto:archive))\n"
        )
        r = self.run_file("w.aura", src)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(r.stdout.strip(), "#t#t")
        lines = [ln for ln in r.stderr.splitlines() if "is leaving" in ln]
        self.assertEqual(
            lines,
            [leaving("swarm", "aura-evo-algos", "#5707"), leaving("pareto", "aura-evo-algos", "#5707")],
        )

    def test_contrib_package_loads_as_a_path_dependency(self) -> None:
        proj = self.root / "app"
        proj.mkdir()
        (proj / "aura.toml").write_text(
            f'name = "app"\nentry = "main.aura"\n\n[dependencies]\naura-evo-algos = {{ path = "{CONTRIB_EVO}" }}\n',
            encoding="utf-8",
        )
        (proj / "main.aura").write_text(
            '(require "aura-evo-algos/moead" all:)\n'
            '(require "aura-evo-algos/swarm" all:)\n'
            "(display (procedure? moead:make))\n"
            "(display (procedure? swarm:init))\n",
            encoding="utf-8",
        )
        env = dict(os.environ)
        env["AURA_SANDBOX"] = "off"
        r = subprocess.run([str(AURA_BIN), "run"], cwd=str(proj), env=env, capture_output=True, text=True, timeout=60)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertTrue(r.stdout.strip().endswith("#t#t"), r.stdout)
        self.assertNotIn("is leaving", r.stderr)
        lock = (proj / "aura.lock").read_text(encoding="utf-8")
        self.assertIn('name = "aura-evo-algos"', lock)

    def test_evo_algos_left_lib_std(self) -> None:
        self.assertTrue((CONTRIB_EVO / "aura.toml").is_file())
        for stem in EVO_ALGOS:
            with self.subTest(stem=stem):
                self.assertFalse((ROOT / "lib" / "std" / f"{stem}.aura").exists())
                self.assertTrue((CONTRIB_EVO / f"{stem}.aura").is_file())

    def test_kir_loads_from_contrib(self) -> None:
        for stem in KIR:
            with self.subTest(stem=stem):
                self.assertFalse((ROOT / "lib" / "std" / f"{stem}.aura").exists())
                self.assertTrue((CONTRIB_KIR / f"{stem}.aura").is_file())
        self.assertTrue((ROOT / "lib" / "std" / "cbuild.aura").is_file())
        r = self.run_file("k.aura", '(require "std/kir-gpu" all:)\n(display "ok")\n')
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(r.stdout.strip(), "ok")
        lines = [ln for ln in r.stderr.splitlines() if "is leaving" in ln]
        self.assertEqual(lines, [leaving("kir-gpu", "aura-kir", "#5708")])
        proj = self.root / "kapp"
        proj.mkdir()
        (proj / "aura.toml").write_text(
            f'name = "kapp"\nentry = "main.aura"\n\n[dependencies]\naura-kir = {{ path = "{CONTRIB_KIR}" }}\n',
            encoding="utf-8",
        )
        (proj / "main.aura").write_text('(require "aura-kir/kir-sched" all:)\n(display "kir-ok")\n', encoding="utf-8")
        env = dict(os.environ)
        env["AURA_SANDBOX"] = "off"
        r = subprocess.run([str(AURA_BIN), "run"], cwd=str(proj), env=env, capture_output=True, text=True, timeout=60)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertTrue(r.stdout.strip().endswith("kir-ok"), r.stdout)
        self.assertNotIn("is leaving", r.stderr)

    def test_mcp_loads_from_contrib(self) -> None:
        self.assertFalse((ROOT / "lib" / "std" / "mcp.aura").exists())
        self.assertTrue((CONTRIB_MCP / "mcp.aura").is_file())
        r = self.run_file("mc.aura", '(require "std/mcp" all:)\n(display (procedure? mcp:list-tools))\n')
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(r.stdout.strip(), "#t")
        lines = [ln for ln in r.stderr.splitlines() if "is leaving" in ln]
        self.assertEqual(lines, [leaving("mcp", "aura-mcp", "#5709")])
        proj = self.root / "mapp"
        proj.mkdir()
        (proj / "aura.toml").write_text(
            f'name = "mapp"\nentry = "main.aura"\n\n[dependencies]\naura-mcp = {{ path = "{CONTRIB_MCP}" }}\n',
            encoding="utf-8",
        )
        (proj / "main.aura").write_text(
            '(require "aura-mcp/mcp" all:)\n(display (hash-ref (mcp:client "true") "kind"))\n', encoding="utf-8"
        )
        env = dict(os.environ)
        env["AURA_SANDBOX"] = "off"
        r = subprocess.run([str(AURA_BIN), "run"], cwd=str(proj), env=env, capture_output=True, text=True, timeout=60)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertTrue(r.stdout.strip().endswith("mcp-client"), r.stdout)
        self.assertIn(
            'capabilities = ["exec", "io-read", "io-write"]', (proj / "aura.lock").read_text(encoding="utf-8")
        )


if __name__ == "__main__":
    unittest.main()
