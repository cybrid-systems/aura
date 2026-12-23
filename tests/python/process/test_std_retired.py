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

import wait_utils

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
    (5814, "forward expires at removed_in", "StdRetired.test_forward_expires_at_removed_in"),
    (5814, "deny std leaving", "StdRetired.test_deny_std_leaving"),
    (5814, "migrate std", "StdRetired.test_migrate_std"),
    (5814, "layering expiry", "StdRetired.test_layering_expiry"),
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

    def run_file(
        self,
        name: str,
        text: str,
        cwd: Path | None = None,
        extra_env: dict[str, str] | None = None,
    ) -> subprocess.CompletedProcess[str]:
        path = self.root / name
        path.write_text(text, encoding="utf-8")
        env = dict(os.environ)
        env["AURA_SANDBOX"] = "off"
        env.pop("AURA_STD_AS_OF", None)
        env.pop("AURA_STD_LEAVING", None)
        if extra_env:
            env.update(extra_env)
        return subprocess.run(
            [str(AURA_BIN), str(path)],
            cwd=str(cwd or self.root),
            env=env,
            capture_output=True,
            text=True,
            timeout=wait_utils.scaled_timeout(60),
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
        r = subprocess.run(
            [str(AURA_BIN), "run"],
            cwd=str(proj),
            env=env,
            capture_output=True,
            text=True,
            timeout=wait_utils.scaled_timeout(60),
        )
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
        r = subprocess.run(
            [str(AURA_BIN), "run"],
            cwd=str(proj),
            env=env,
            capture_output=True,
            text=True,
            timeout=wait_utils.scaled_timeout(60),
        )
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
        r = subprocess.run(
            [str(AURA_BIN), "run"],
            cwd=str(proj),
            env=env,
            capture_output=True,
            text=True,
            timeout=wait_utils.scaled_timeout(60),
        )
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertTrue(r.stdout.strip().endswith("mcp-client"), r.stdout)
        self.assertIn('capabilities = ["exec", "io-write"]', (proj / "aura.lock").read_text(encoding="utf-8"))

    def test_forward_expires_at_removed_in(self) -> None:
        src = '(require "std/pso" all:)\n(require "std/pso" all:)\n(display (procedure? pso:init))\n'
        live = self.run_file("live.aura", src)
        self.assertEqual(live.returncode, 0, live.stderr)
        self.assertEqual(live.stdout.strip(), "#t")
        lines = [ln for ln in live.stderr.splitlines() if "is leaving" in ln]
        self.assertEqual(lines, [leaving("pso", "aura-evo-algos", "#5707")])

        expired = self.run_file(
            "due.aura",
            '(require "std/pso" all:)\n(display "after")\n',
            extra_env={"AURA_STD_AS_OF": "0.3.14"},
        )
        self.assertNotEqual(expired.returncode, 0, expired.stderr)
        self.assertNotIn("after", expired.stdout)
        text = expired.stdout + expired.stderr
        self.assertIn("aura-evo-algos", text)
        self.assertIn("aura --migrate-std", text)
        self.assertIn("std/pso", text)

        merged = self.run_file(
            "pipe.aura",
            '(require "std/pipeline" all:)\n(display "after")\n',
            extra_env={"AURA_STD_AS_OF": "0.3.14"},
        )
        self.assertNotEqual(merged.returncode, 0, merged.stderr)
        self.assertNotIn("after", merged.stdout)
        merged_text = merged.stdout + merged.stderr
        self.assertIn("std/synthesize", merged_text)
        self.assertIn("aura --migrate-std", merged_text)

    def test_deny_std_leaving(self) -> None:
        src = '(require "std/pso" all:)\n(display "after")\n'
        denied = self.run_file("d.aura", src, extra_env={"AURA_STD_LEAVING": "deny"})
        self.assertNotEqual(denied.returncode, 0, denied.stderr)
        self.assertNotIn("after", denied.stdout)
        text = denied.stdout + denied.stderr
        self.assertIn("is leaving the standard library for the aura-evo-algos package", text)
        self.assertNotIn("warning: std/pso is leaving", text)

        flag_env = dict(os.environ)
        flag_env["AURA_SANDBOX"] = "off"
        flag_env.pop("AURA_STD_AS_OF", None)
        flag_env.pop("AURA_STD_LEAVING", None)
        flagged = subprocess.run(
            [str(AURA_BIN), "--deny-std-leaving", str(self.root / "d.aura")],
            cwd=str(self.root),
            env=flag_env,
            capture_output=True,
            text=True,
            timeout=wait_utils.scaled_timeout(60),
        )
        self.assertNotEqual(flagged.returncode, 0, flagged.stderr)
        self.assertIn("is leaving", flagged.stdout + flagged.stderr)

        merged = self.run_file(
            "m.aura",
            '(require "std/pipeline" all:)\n(display "after")\n',
            extra_env={"AURA_STD_LEAVING": "deny"},
        )
        self.assertNotEqual(merged.returncode, 0, merged.stderr)
        self.assertIn("was merged into", merged.stdout + merged.stderr)
        self.assertNotIn("warning: std/pipeline was merged into", merged.stdout + merged.stderr)

    def test_migrate_std(self) -> None:
        proj = self.root / "app"
        nested = proj / "sub"
        nested.mkdir(parents=True)
        (proj / "aura.toml").write_text('name = "app"\nentry = "main.aura"\n', encoding="utf-8")
        source = (
            '; (require "std/pso" all:)\n'
            '#| (require "std/pso") |#\n'
            '(display "std/pso")\n'
            "(display '|std/pso|)\n"
            '\'(require "std/pso")\n'
            '(require "std/pso" all:)\n'
            '(require "std/swarm" all:)\n'
            "(display (procedure? pso:init))\n"
            "(display (procedure? swarm:init))\n"
        )
        (proj / "main.aura").write_text(source, encoding="utf-8")
        (nested / "nested.aura").write_text('(require "std/qd" all:)\n', encoding="utf-8")
        empty_index = self.root / "empty-index"
        empty_index.mkdir()
        env = dict(os.environ)
        env["AURA_SANDBOX"] = "off"
        env["AURA_PKG_INDEX"] = str(empty_index)
        env.pop("AURA_STD_AS_OF", None)
        env.pop("AURA_STD_LEAVING", None)

        report = subprocess.run(
            [str(AURA_BIN), "--migrate-std", "."],
            cwd=str(proj),
            env=env,
            capture_output=True,
            text=True,
            timeout=wait_utils.scaled_timeout(60),
        )
        self.assertEqual(report.returncode, 1, report.stderr)
        self.assertRegex(report.stdout, r"main\.aura:\d+:\d+: std/pso -> aura-evo-algos/pso")
        self.assertRegex(report.stdout, r"main\.aura:\d+:\d+: std/swarm -> aura-evo-algos/swarm")
        self.assertRegex(report.stdout, r"sub/nested\.aura:\d+:\d+: std/qd -> aura-evo-algos/qd")
        self.assertEqual((proj / "main.aura").read_text(encoding="utf-8"), source)

        wrote = subprocess.run(
            [str(AURA_BIN), "--migrate-std", "--write", "."],
            cwd=str(proj),
            env=env,
            capture_output=True,
            text=True,
            timeout=wait_utils.scaled_timeout(60),
        )
        self.assertEqual(wrote.returncode, 0, wrote.stderr)
        text = (proj / "main.aura").read_text(encoding="utf-8")
        self.assertIn('; (require "std/pso" all:)', text)
        self.assertIn('#| (require "std/pso") |#', text)
        self.assertIn('(display "std/pso")', text)
        self.assertIn("|std/pso|", text)
        self.assertIn('\'(require "std/pso")', text)
        self.assertIn('(require "aura-evo-algos/pso" all:)', text)
        self.assertIn('(require "aura-evo-algos/swarm" all:)', text)
        self.assertNotIn('\n(require "std/pso"', "\n" + text)
        self.assertEqual((nested / "nested.aura").read_text(encoding="utf-8"), '(require "aura-evo-algos/qd" all:)\n')
        toml = (proj / "aura.toml").read_text(encoding="utf-8")
        self.assertIn("aura-evo-algos = { path = ", toml)
        self.assertIn("/lib/contrib/aura-evo-algos", toml.replace("\\", "/"))
        self.assertNotIn("version = ", toml)

        ran = subprocess.run(
            [str(AURA_BIN), "run"],
            cwd=str(proj),
            env=env,
            capture_output=True,
            text=True,
            timeout=wait_utils.scaled_timeout(90),
        )
        self.assertEqual(ran.returncode, 0, ran.stderr)
        self.assertTrue(ran.stdout.strip().endswith("#t#t"), ran.stdout)
        self.assertNotIn("is leaving", ran.stderr)
        self.assertNotIn("was merged into", ran.stderr)

        before = {p.relative_to(proj): p.read_bytes() for p in proj.rglob("*") if p.is_file()}
        again = subprocess.run(
            [str(AURA_BIN), "--migrate-std", "--write", "."],
            cwd=str(proj),
            env=env,
            capture_output=True,
            text=True,
            timeout=wait_utils.scaled_timeout(60),
        )
        self.assertEqual(again.returncode, 0, again.stderr)
        self.assertNotIn("std/pso ->", again.stdout)
        after = {p.relative_to(proj): p.read_bytes() for p in proj.rglob("*") if p.is_file()}
        self.assertEqual(before, after)

        kept = self.root / "kept"
        kept.mkdir()
        original_toml = (
            'name = "kept"\nentry = "main.aura"\n\n[dependencies]\naura-evo-algos = { path = "/tmp/keep-me" }\n'
        )
        (kept / "aura.toml").write_text(original_toml, encoding="utf-8")
        (kept / "main.aura").write_text('(require "std/pso" all:)\n', encoding="utf-8")
        keep_env = dict(env)
        keep_env["AURA_PKG_INDEX"] = str(empty_index)
        kept_write = subprocess.run(
            [str(AURA_BIN), "--migrate-std", "--write", "."],
            cwd=str(kept),
            env=keep_env,
            capture_output=True,
            text=True,
            timeout=wait_utils.scaled_timeout(60),
        )
        self.assertEqual(kept_write.returncode, 0, kept_write.stderr)
        self.assertEqual((kept / "aura.toml").read_text(encoding="utf-8"), original_toml)
        self.assertIn("already depends on aura-evo-algos", kept_write.stderr)
        self.assertIn('(require "aura-evo-algos/pso" all:)', (kept / "main.aura").read_text(encoding="utf-8"))

        indexed = self.root / "indexed"
        indexed.mkdir()
        index = self.root / "index"
        (index / "au" / "ra").mkdir(parents=True)
        (index / "au" / "ra" / "aura-evo-algos").write_text(
            '{"name":"aura-evo-algos","vers":"0.1.0",'
            '"git":"https://example.com/aura-evo-algos.git",'
            '"commit":"0123456789abcdef0123456789abcdef01234567",'
            '"tree":"sha256:' + ("ab" * 32) + '",'
            '"yanked":false}\n',
            encoding="utf-8",
        )
        (indexed / "aura.toml").write_text('name = "indexed"\nentry = "main.aura"\n', encoding="utf-8")
        (indexed / "main.aura").write_text('(require "std/pso" all:)\n', encoding="utf-8")
        index_env = dict(env)
        index_env["AURA_PKG_INDEX"] = str(index)
        indexed_write = subprocess.run(
            [str(AURA_BIN), "--migrate-std", "--write", "."],
            cwd=str(indexed),
            env=index_env,
            capture_output=True,
            text=True,
            timeout=wait_utils.scaled_timeout(60),
        )
        self.assertEqual(indexed_write.returncode, 0, indexed_write.stderr)
        indexed_toml = (indexed / "aura.toml").read_text(encoding="utf-8")
        self.assertIn('aura-evo-algos = { version = "^0.1.0" }', indexed_toml)
        self.assertNotIn("path = ", indexed_toml)

    def test_layering_expiry(self) -> None:
        doc = (ROOT / "docs" / "stdlib" / "layering.md").read_text(encoding="utf-8")
        self.assertIn("removed_in", doc)
        self.assertIn("aura --migrate-std", doc)
        self.assertIn("AURA_STD_LEAVING=deny", doc)
        self.assertIn("--deny-std-leaving", doc)
        script = ROOT / "scripts" / "coverage" / "checks" / "check_domain_misc.py"
        clean = subprocess.run(
            [sys.executable, str(script)], capture_output=True, text=True, timeout=wait_utils.scaled_timeout(30)
        )
        self.assertEqual(clean.returncode, 0, clean.stderr)

        hh_src = (ROOT / "src" / "compiler" / "std_retired.hh").read_text(encoding="utf-8")
        hh_old = '{"pso", "aura-evo-algos", "#5707", true, "0.3.9", "0.3.14"}'
        hh_new = '{"pso", "aura-evo-algos", "#5707", true, "0.3.9", "0.3.9"}'
        self.assertIn(hh_old, hh_src)
        doc_old = "| `pso` | package | 0.3.9 | 0.3.14 |"
        doc_new = "| `pso` | package | 0.3.9 | 0.3.9 |"
        self.assertIn(doc_old, doc)
        fixture_hh = self.root / "std_retired.hh"
        fixture_doc = self.root / "layering.md"
        fixture_hh.write_text(hh_src.replace(hh_old, hh_new, 1), encoding="utf-8")
        fixture_doc.write_text(doc.replace(doc_old, doc_new, 1), encoding="utf-8")
        due = subprocess.run(
            [sys.executable, str(script), "--hh", str(fixture_hh), "--doc", str(fixture_doc)],
            capture_output=True,
            text=True,
            timeout=wait_utils.scaled_timeout(30),
        )
        self.assertNotEqual(due.returncode, 0, due.stdout)
        self.assertIn("std/pso removed_in 0.3.9 is due (current 0.3.13); delete the forward", due.stderr)


if __name__ == "__main__":
    unittest.main()
