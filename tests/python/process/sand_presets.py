#!/usr/bin/env python3
"""Regression for #4912: capability presets, --grant/--deny, a caps banner and --quiet.

Before: a self-evolving program (mutate :rebind + write-file) needed
`aura soft --allow write` or AURA_SANDBOX=off, and nothing said which
capabilities a run had. Now `--preset dev|ci|prod` (or AURA_PRESET, or
`preset = "dev"` in aura.toml) picks a named set, --grant/--deny adjust it,
one stderr line names the effective caps, and --quiet suppresses it.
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

EVO = (
    '(set-code "(define params (quote ((fast . 2))))")\n(eval-current)\n'
    '(display (list "rb" (mutate :rebind "params" "(quote ((fast . 3)))" "x"))) (newline)\n'
    '(eval-current)\n(display (list "v" params)) (newline)\n'
    '(display (list "w" (write-file "out.txt" "hi"))) (newline)\n'
)


class Presets(unittest.TestCase):
    def setUp(self) -> None:
        self.dir = tempfile.TemporaryDirectory()
        self.cwd = Path(self.dir.name)
        (self.cwd / "evo.aura").write_text(EVO)

    def tearDown(self) -> None:
        self.dir.cleanup()

    def run_aura(self, *args: str, **extra: str) -> subprocess.CompletedProcess[str]:
        env = dict(os.environ)
        for k in ("AURA_SANDBOX", "AURA_PRESET", "AURA_KEEP_GOING"):
            env.pop(k, None)
        env.update(extra)
        return subprocess.run(
            [str(AURA_BIN), *args, "evo.aura"],
            cwd=self.cwd,
            capture_output=True,
            text=True,
            env=env,
            timeout=wait_utils.scaled_timeout(120),
        )

    def test_default_denies_with_hint(self) -> None:
        r = self.run_aura()
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("mutate not granted", r.stderr)
        self.assertIn("--preset dev", r.stderr)

    def test_dev_runs_self_evolving_program(self) -> None:
        r = self.run_aura("--preset", "dev")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("(v ((fast . 3)))", r.stdout)
        self.assertIn("(w 1)", r.stdout)
        self.assertEqual((self.cwd / "out.txt").read_text(), "hi")
        self.assertIn("preset=dev", r.stderr)
        self.assertIn("caps=mutate,read,write", r.stderr)

    def test_quiet_drops_banner(self) -> None:
        r = self.run_aura("--preset=dev", "--quiet")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertNotIn("caps=", r.stderr)

    def test_env_and_toml(self) -> None:
        r = self.run_aura(AURA_PRESET="dev")
        self.assertEqual(r.returncode, 0, r.stderr)
        # Issue #5501: an aura.toml sitting next to the file is NOT a
        # capability grant. Only the trusted project face (aura run) reads
        # its preset; a single-file run stays on the Restricted default.
        (self.cwd / "aura.toml").write_text('preset = "dev"\n')
        r = self.run_aura()
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("mutate not granted", r.stderr)
        self.assertNotIn("preset=dev", r.stderr)

    def test_grant_and_deny(self) -> None:
        r = self.run_aura("--grant", "mutate")
        self.assertIn("(v ((fast . 3)))", r.stdout, r.stderr)
        self.assertIn("write not granted", r.stdout + r.stderr)
        self.assertIn("caps=mutate,read ", r.stderr)
        r = self.run_aura("--preset", "dev", "--deny", "write")
        self.assertNotEqual(r.returncode, 0)
        self.assertFalse((self.cwd / "out.txt").exists())
        r = self.run_aura("--grant", "mutate,write")
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_prod_is_default_and_rejects_grant(self) -> None:
        r = self.run_aura("--preset", "prod")
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("preset=prod", r.stderr)
        self.assertIn("caps=read", r.stderr)
        r = self.run_aura("--preset", "prod", "--grant", "write")
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("--preset prod", r.stderr)
        self.assertIn("takes no --grant", r.stderr)
        r = self.run_aura("--preset", "prod", "--grant", "mutate")
        self.assertIn("takes no --grant", r.stderr)
        r = self.run_aura("--preset", "prod", "--grant", "mutate:rebind,write")
        self.assertIn("takes no --grant", r.stderr)
        r = self.run_aura("--preset", "prod", "--grant", "ffi,write")
        self.assertIn("takes no --grant", r.stderr)
        r = self.run_aura("--preset", "prod", "--grant", "ffi,mutate")
        self.assertIn("takes no --grant", r.stderr)
        r = self.run_aura("--preset", "prod", "--grant", "ffi,exec")
        self.assertIn("takes no --grant", r.stderr)

    def test_prod_grant_ffi_does_not_open_mutate_or_write(self) -> None:
        # Issue #5904: prod accepts ffi beside mutate:rebind and network.
        # It admits std/ffi only; set-code and write-file stay denied.
        probe = (
            '(display (try (begin (require "std/ffi" all:) (quote ok)) '
            "(catch (e) (quote denied)))) (newline)\n"
            '(display (try (set-code "(define x 1)") '
            '(catch (e) (format "~a" e)))) (newline)\n'
            '(display (try (write-file "out.txt" "hi") '
            '(catch (e) (format "~a" e)))) (newline)\n'
        )
        r = self.run_file("ffi.aura", probe, "--preset", "prod", "--grant", "ffi")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        lines = [ln.strip() for ln in r.stdout.splitlines() if ln.strip()]
        self.assertEqual(lines[0], "ok")
        self.assertIn("op=set-code", lines[1])
        self.assertIn("write not granted", lines[2])
        caps = [ln for ln in r.stderr.splitlines() if "caps=" in ln]
        self.assertTrue(caps, r.stderr)
        self.assertIn("read,ffi", caps[0])
        self.assertNotIn("write", caps[0])
        self.assertNotIn("mutate", caps[0])
        self.assertFalse((self.cwd / "out.txt").exists())
        r = self.run_file("ffi.aura", probe, "--preset", "prod", "--grant", "mutate:rebind,network,ffi")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("op=set-code", r.stdout)
        self.assertIn("write not granted", r.stdout)
        caps = [ln for ln in r.stderr.splitlines() if "caps=" in ln]
        self.assertTrue(caps, r.stderr)
        self.assertIn("read,ffi,network,mutate:rebind", caps[0])
        self.assertNotIn("write", caps[0])

    def run_file(self, name: str, source: str, *args: str, **extra: str) -> subprocess.CompletedProcess[str]:
        (self.cwd / name).write_text(source)
        env = dict(os.environ)
        for k in ("AURA_SANDBOX", "AURA_PRESET", "AURA_KEEP_GOING", "AURA_MULTI_TENANT"):
            env.pop(k, None)
        env.update(extra)
        return subprocess.run(
            [str(AURA_BIN), *args, name],
            cwd=self.cwd,
            capture_output=True,
            text=True,
            env=env,
            timeout=wait_utils.scaled_timeout(120),
        )

    def test_prod_grant_mutate_rebind_is_narrow(self) -> None:
        # Multi-tenant turns off the single-tenant mutate:* exemption, so
        # rebind is admitted only by the narrow grant. set-code, set-body,
        # and write stay denied. Issue #5894: a file source is the audited
        # rebind workspace now, so the granted rebind really runs (#t) and
        # the new define takes effect; the probe file carries the target.
        probe = (
            "(define (probe-target) 1)\n"
            '(display (try (mutate :set-body "nope" "(define nope 1)") '
            '(catch (e) (format "~a" e)))) (newline)\n'
            '(display (try (set-code "(define x 1)") '
            '(catch (e) (format "~a" e)))) (newline)\n'
            '(display (try (mutate :rebind "probe-target" '
            '"(define (probe-target) 2)" "hot") '
            '(catch (e) (format "~a" e)))) (newline)\n'
            '(display (try (write-file "out.txt" "hi") '
            '(catch (e) (format "~a" e)))) (newline)\n'
            "(display (probe-target)) (newline)\n"
        )
        denied = self.run_file("probe.aura", probe, "--preset", "prod", AURA_MULTI_TENANT="1")
        self.assertIn("op=mutate:rebind", denied.stdout + denied.stderr)
        granted = self.run_file(
            "probe.aura",
            probe,
            "--preset",
            "prod",
            "--grant",
            "mutate:rebind",
            AURA_MULTI_TENANT="1",
        )
        self.assertEqual(granted.returncode, 0, granted.stdout + granted.stderr)
        lines = [ln.strip() for ln in granted.stdout.splitlines() if ln.strip()]
        self.assertGreaterEqual(len(lines), 5, granted.stdout)
        self.assertIn("op=mutate:set-body", lines[0])
        self.assertIn("op=set-code", lines[1])
        self.assertEqual(lines[2], "#t", "the narrow grant admits the rebind")
        self.assertNotIn("effect-denied", lines[2])
        self.assertIn("write not granted", lines[3])
        self.assertEqual(lines[4], "2", "the rebound define is live")
        self.assertIn("caps=read,mutate:rebind", granted.stderr)
        self.assertNotIn("write", granted.stderr)
        self.assertFalse((self.cwd / "out.txt").exists())

    def test_prod_grant_network_does_not_open_mutate(self) -> None:
        net = (
            '(require "std/socket" all:)\n'
            '(define l (tcp-listen 0 "127.0.0.1"))\n'
            "(define p (tcp-local-port l))\n"
            "(tcp-close l)\n"
            "(display (> p 0)) (newline)\n"
            '(display (try (set-code "(define x 1)") (catch (e) (format "~a" e)))) (newline)\n'
            '(display (try (write-file "out.txt" "hi") (catch (e) (format "~a" e)))) (newline)\n'
        )
        r = self.run_file("net.aura", net, "--preset", "prod", "--grant", "mutate:rebind,network")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("#t", r.stdout)
        self.assertIn("op=set-code", r.stdout)
        self.assertIn("write not granted", r.stdout)
        caps = [ln for ln in r.stderr.splitlines() if "caps=" in ln]
        self.assertTrue(caps, r.stderr)
        self.assertIn("read,network,mutate:rebind", caps[0])
        self.assertNotIn("write", caps[0])
        self.assertNotIn("mutate,", caps[0])
        self.assertFalse((self.cwd / "out.txt").exists())

    def test_bad_values(self) -> None:
        r = self.run_aura("--preset", "bogus")
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("dev | ci | prod", r.stderr)
        r = self.run_aura("--grant", "macro-self-evo")
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("never granted from the command line", r.stderr)

    def test_preset_under_sandbox_off(self) -> None:
        r = self.run_aura("--preset", "dev", AURA_SANDBOX="off")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("sandbox=off", r.stderr)


if __name__ == "__main__":
    unittest.main()
