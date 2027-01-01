"""Process checks: exclusive AURA_MOD_TIMING and [boot-timeline] accounting.

The case table is the runner contract. Issue numbers stay in the rows,
so this banner names no issue.
"""

from __future__ import annotations

import json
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

PROCESS_THEME = "module timing"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 180
CASES = (
    (
        6099,
        "AURA_MOD_TIMING splits exclusive eval_self and conserves total_wall within 5%",
        "BootTimingI1Test.test_exclusive_eval_self_and_timeline_conservation",
    ),
    (
        6099,
        "AURA_MOD_TIMING_JSON emits valid JSON lines and timing-off stays silent",
        "BootTimingI1Test.test_json_output_and_off_silence",
    ),
    (
        6099,
        "tcp-listen emits a [boot-timeline] phase=listen anchor",
        "BootTimingI1Test.test_tcp_listen_anchor",
    ),
)


def parse_kv(line: str) -> dict[str, str]:
    out: dict[str, str] = {}
    for tok in line.split():
        if "=" in tok:
            k, v = tok.split("=", 1)
            out[k] = v
    return out


class BootTimingI1Test(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.cache = self.root / "cache"
        self.cache.mkdir()
        (self.root / "leaf.aura").write_text(
            "(define (leaf-work n)\n"
            "  (let loop ((i 0) (s 0))\n"
            "    (if (>= i n) s (loop (+ i 1) (+ s i)))))\n"
            "(define leaf-val (leaf-work 2000))\n",
            encoding="utf-8",
        )
        (self.root / "mid.aura").write_text(
            '(require "leaf" all:)\n'
            "(define (mid-helper y) (* y 2))\n"
            "(define (mid-fn x) (+ (leaf-work 500) (mid-helper x) leaf-val))\n",
            encoding="utf-8",
        )
        (self.root / "main.aura").write_text(
            '(require "mid" all:)\n(display (mid-fn 7))\n(newline)\n',
            encoding="utf-8",
        )

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def _run(self, script: Path, extra_env: dict[str, str]) -> subprocess.CompletedProcess[str]:
        env = dict(os.environ, AURA_SANDBOX="off", XDG_CACHE_HOME=str(self.cache))
        env.pop("AURA_MOD_TIMING", None)
        env.pop("AURA_MOD_TIMING_JSON", None)
        env.update(extra_env)
        return subprocess.run(
            [str(AURA_BIN), "--quiet", "--preset", "ci", "--grant", "network", str(script)],
            cwd=self.root,
            capture_output=True,
            text=True,
            env=env,
            timeout=wait_utils.scaled_timeout(120),
        )

    def test_exclusive_eval_self_and_timeline_conservation(self) -> None:
        cold = self._run(self.root / "main.aura", {"AURA_MOD_TIMING": "1"})
        self.assertEqual(cold.returncode, 0, cold.stderr)
        warm = self._run(self.root / "main.aura", {"AURA_MOD_TIMING": "1"})
        self.assertEqual(warm.returncode, 0, warm.stderr)
        self.assertEqual(cold.stdout, warm.stdout)

        mod_lines = [line for line in warm.stderr.splitlines() if line.startswith("[mod-timing]")]
        inj_lines = [line for line in warm.stderr.splitlines() if line.startswith("[inj-timing]")]
        tl_lines = [line for line in warm.stderr.splitlines() if line.startswith("[boot-timeline]")]

        self.assertGreaterEqual(len(mod_lines), 2, warm.stderr)
        self.assertGreaterEqual(len(inj_lines), 2, warm.stderr)
        self.assertEqual(len(tl_lines), 1, warm.stderr)

        leaf_kv = None
        mid_kv = None
        for line in mod_lines:
            kv = parse_kv(line)
            self.assertIn("eval_incl", kv)
            self.assertIn("eval_self", kv)
            self.assertIn("nested", kv)
            self.assertIn("depth", kv)
            self.assertIn("cache", kv)
            if "leaf.aura" in line:
                leaf_kv = kv
            elif "mid.aura" in line:
                mid_kv = kv

        self.assertIsNotNone(leaf_kv)
        self.assertIsNotNone(mid_kv)
        assert leaf_kv is not None and mid_kv is not None
        self.assertEqual(leaf_kv["depth"], "1")
        self.assertEqual(mid_kv["depth"], "0")
        self.assertEqual(mid_kv["nested"], "1")
        self.assertEqual(leaf_kv["cache"], "hit")
        self.assertEqual(mid_kv["cache"], "hit")

        mid_incl = int(mid_kv["eval_incl"].removesuffix("us"))
        mid_self = int(mid_kv["eval_self"].removesuffix("us"))
        leaf_total = int(leaf_kv["total"].removesuffix("us"))
        self.assertLessEqual(mid_self, mid_incl)
        self.assertGreaterEqual(mid_incl - mid_self, leaf_total)

        for line in inj_lines:
            kv = parse_kv(line)
            self.assertIn("caller", kv)
            self.assertIn("mode", kv)
            self.assertIn(kv["mode"], {"all", "prefix"})

        tl = parse_kv(tl_lines[0])
        self.assertEqual(tl["phase"], "exit")
        err_pct = float(tl["error_pct"].removesuffix("%"))
        self.assertLess(err_pct, 5.0, tl_lines[0])
        self.assertGreaterEqual(int(tl["t_eval_ready"].removesuffix("us")), 0)
        self.assertGreaterEqual(int(tl["t_sandbox"].removesuffix("us")), 0)

    def test_json_output_and_off_silence(self) -> None:
        off = self._run(self.root / "main.aura", {})
        self.assertEqual(off.returncode, 0, off.stderr)
        self.assertNotIn("[mod-timing]", off.stderr)
        self.assertNotIn("[boot-timeline]", off.stderr)

        js = self._run(self.root / "main.aura", {"AURA_MOD_TIMING_JSON": "1"})
        self.assertEqual(js.returncode, 0, js.stderr)
        objs = [json.loads(line) for line in js.stderr.splitlines() if line.startswith("{")]
        types = {o["type"] for o in objs}
        self.assertEqual(types, {"mod-timing", "inj-timing", "boot-timeline"})
        tl = [o for o in objs if o["type"] == "boot-timeline"][0]
        self.assertLess(tl["error_pct"], 5.0)

    def test_tcp_listen_anchor(self) -> None:
        srv = self.root / "listen.aura"
        srv.write_text(
            '(require "std/net" all:)\n(define fd (tcp-listen 0))\n(display (if (integer? fd) 1 0))\n(newline)\n',
            encoding="utf-8",
        )
        res = self._run(srv, {"AURA_MOD_TIMING": "1"})
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertEqual(res.stdout.strip(), "1")
        tl_lines = [line for line in res.stderr.splitlines() if line.startswith("[boot-timeline]")]
        phases = [parse_kv(line)["phase"] for line in tl_lines]
        self.assertIn("listen", phases, res.stderr)
        self.assertIn("exit", phases, res.stderr)
        listen_tl = parse_kv([line for line in tl_lines if "phase=listen" in line][0])
        self.assertGreaterEqual(int(listen_tl["t_listen"].removesuffix("us")), 0)
        self.assertLess(float(listen_tl["error_pct"].removesuffix("%")), 5.0)


if __name__ == "__main__":
    unittest.main()
