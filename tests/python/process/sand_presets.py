#!/usr/bin/env python3
"""Regression for #4912: capability presets, --grant/--deny, a caps banner and --quiet.

Before: a self-evolving program (mutate :rebind + write-file) needed
`aura soft --allow write` or AURA_SANDBOX=off, and nothing said which
capabilities a run had. Now `--preset dev|ci|prod` (or AURA_PRESET, or
`preset = "dev"` in aura.toml) picks a named set, --grant/--deny adjust it,
one stderr line names the effective caps, and --quiet suppresses it.
"""

from __future__ import annotations

import base64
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
        # MacroSelfEvo is an explicit host grant now: `--grant macro-self-evo`
        # is accepted (user macros run under it). tenant-admin stays closed.
        r = self.run_aura("--grant", "macro-self-evo")
        self.assertNotIn("never granted from the command line", r.stderr)
        self.assertIn("macro-self-evo", r.stderr)
        r = self.run_aura("--grant", "tenant-admin")
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("never granted from the command line", r.stderr)

    def test_preset_under_sandbox_off(self) -> None:
        r = self.run_aura("--preset", "dev", AURA_SANDBOX="off")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("sandbox=off", r.stderr)

    def test_prod_read_scope(self) -> None:
        # Issue #6240: prod/default Restricted reads stay inside project root;
        # read:DIR/ narrows/expands to the listed directory.
        (self.cwd / "inside.txt").write_text("IN")
        outside = tempfile.TemporaryDirectory()
        try:
            outside_path = Path(outside.name)
            (outside_path / "ext.txt").write_text("OUT")
            os.symlink(outside_path / "ext.txt", self.cwd / "link.txt")
            probe = (
                '(define (out v) (if (error? v) (format "ERR ~a" v) (format "OK ~a" v)))\n'
                '(display (try (out (read-file "inside.txt")) (catch (e) (out e)))) (newline)\n'
                '(display (try (out (read-file "/etc/hostname")) (catch (e) (out e)))) (newline)\n'
                '(display (try (out (read-file "../outside.txt")) (catch (e) (out e)))) (newline)\n'
                '(display (try (out (read-file "link.txt")) (catch (e) (out e)))) (newline)\n'
            )
            r = self.run_file("read.aura", probe, "--preset", "prod")
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            lines = [ln.strip() for ln in r.stdout.splitlines() if ln.strip()]
            self.assertIn("OK IN", lines[0])
            self.assertIn("effect-denied: read-path not granted for /etc/hostname", lines[1])
            self.assertIn("readable:", lines[1])
            self.assertIn("effect-denied: read-path not granted", lines[2])
            self.assertIn("effect-denied: read-path not granted", lines[3])

            granted = (
                '(display (try (read-file "'
                + str(outside_path / "ext.txt")
                + '") (catch (e) (format "ERR ~a" e)))) (newline)\n'
            )
            r2 = self.run_file(
                "read2.aura",
                granted,
                "--preset",
                "prod",
                "--grant",
                f"read:{outside_path}/",
            )
            self.assertEqual(r2.returncode, 0, r2.stdout + r2.stderr)
            self.assertIn("OUT", r2.stdout)

            # Default Restricted (no preset) has the same project-root read scope.
            r3 = self.run_file("read3.aura", probe)
            self.assertEqual(r3.returncode, 0, r3.stdout + r3.stderr)
            lines3 = [ln.strip() for ln in r3.stdout.splitlines() if ln.strip()]
            self.assertIn("OK IN", lines3[0])
            self.assertIn("effect-denied: read-path not granted for /etc/hostname", lines3[1])

            # Fast-path read scope must keep the same symlink, .., and nested decisions.
            (self.cwd / "sub").mkdir(exist_ok=True)
            (self.cwd / "sub" / "nested.txt").write_text("NEST")
            os.symlink(outside_path, self.cwd / "dirlink")
            os.symlink("inside.txt", self.cwd / "inlink.txt")
            fast = (
                '(require "std/io" all:)\n'
                '(define (out v) (if (error? v) (format "ERR ~a" v) (format "OK ~a" v)))\n'
                '(display (try (out (read-file "sub/nested.txt")) (catch (e) (out e)))) (newline)\n'
                '(display (try (out (read-file "sub/../inside.txt")) (catch (e) (out e)))) (newline)\n'
                '(display (try (out (read-file "dirlink/ext.txt")) (catch (e) (out e)))) (newline)\n'
                '(display (file-exists? "inside.txt")) (newline)\n'
                '(display (file-exists? "sub/nested.txt")) (newline)\n'
                '(display (file-exists? "link.txt")) (newline)\n'
                '(display (file-exists? "dirlink/ext.txt")) (newline)\n'
                '(display (file-exists? "../outside.txt")) (newline)\n'
                '(display (file-exists? "missing.txt")) (newline)\n'
            )
            r4 = self.run_file("read-fast.aura", fast, "--preset", "prod")
            self.assertEqual(r4.returncode, 0, r4.stdout + r4.stderr)
            lines4 = [ln.strip() for ln in r4.stdout.splitlines() if ln.strip()]
            self.assertIn("OK NEST", lines4[0])
            self.assertIn("OK IN", lines4[1])
            self.assertIn("effect-denied: read-path not granted", lines4[2])
            self.assertEqual(lines4[3], "#t")
            self.assertEqual(lines4[4], "#t")
            self.assertEqual(lines4[5], "#f")
            self.assertEqual(lines4[6], "#f")
            self.assertEqual(lines4[7], "#f")
            self.assertEqual(lines4[8], "#f")
        finally:
            outside.cleanup()

    def test_prod_ignores_sandbox_off(self) -> None:
        # Issue #6241: prod ignores the dev-only AURA_SANDBOX=off hatch.
        r = self.run_aura("--preset", "prod", AURA_SANDBOX="off")
        self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("ignoring AURA_SANDBOX=off", r.stderr)
        self.assertIn("sandbox checks remain enabled", r.stderr)
        self.assertIn("mutate not granted", r.stdout + r.stderr)
        self.assertFalse((self.cwd / "out.txt").exists())

        r_dev = self.run_aura("--preset", "dev", AURA_SANDBOX="off")
        self.assertEqual(r_dev.returncode, 0, r_dev.stdout + r_dev.stderr)
        self.assertIn("sandbox=off", r_dev.stderr)
        self.assertNotIn("ignoring AURA_SANDBOX=off", r_dev.stderr)
        self.assertEqual((self.cwd / "out.txt").read_text(), "hi")

    def test_agent_principal_narrowing(self) -> None:
        # Issue #6243: same tenant, only one agent layer has mutate:rebind.
        src = (
            "(define (a) 1)\n"
            "(define (b) 1)\n"
            '(define sa (orch:spawn-agent "agent-a" (lambda () (begin '
            '(mutate :rebind "a" "(define (a) 2)" "a") (display "A-DONE") (newline))) '
            ':attach-mailbox #f :grant "mutate:rebind" :region-key 1))\n'
            '(define sb (orch:spawn-agent "agent-b" (lambda () (begin '
            '(display "B-RESULT=") (display (mutate :rebind "b" "(define (b) 2)" "b")) '
            '(newline))) :attach-mailbox #f :grant "read" :region-key 2))\n'
            '(orch:agent-join "agent-a" :timeout-ms 5000)\n'
            '(orch:agent-join "agent-b" :timeout-ms 5000)\n'
        )
        r = self.run_file("agents.aura", src, "--preset", "prod", "--grant", "mutate:rebind")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("A-DONE", r.stdout)
        self.assertIn("B-RESULT=", r.stdout)
        self.assertIn("agent ", r.stdout)
        self.assertIn("op=mutate:rebind", r.stdout)
        self.assertIn("denied", r.stdout)

    def test_delegation_attenuation_revoke_and_uses(self) -> None:
        # Issue #6244: excess capabilities drop, revoke blocks, uses exhaust.
        atten = (
            "(define (c) 1)\n"
            '(agent:grant! "p" "read")\n'
            '(define did (agent:delegate! "p" "c" "mutate:rebind" 60000 3))\n'
            '(define sc (orch:spawn-agent "c" (lambda () (begin (display "C-RESULT=") '
            '(display (mutate :rebind "c" "(define (c) 2)" "c")) (newline))) '
            ":attach-mailbox #f))\n"
            '(orch:agent-join "c" :timeout-ms 5000)\n'
        )
        r = self.run_file(
            "atten.aura",
            atten,
            "--preset",
            "dev",
            "--grant",
            "mutate:rebind",
            AURA_SANDBOX="off",
        )
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("C-RESULT=", r.stdout)
        self.assertIn("op=mutate:rebind", r.stdout)
        self.assertIn("agent ", r.stdout)

        rev = (
            "(define (c) 1)\n"
            '(agent:grant! "p" "mutate:rebind")\n'
            '(define did (agent:delegate! "p" "c" "mutate:rebind" 60000 3))\n'
            '(display "revoked=") (display (agent:revoke! "c")) (newline)\n'
            '(define sc (orch:spawn-agent "c" (lambda () (begin (display "C-RESULT=") '
            '(display (mutate :rebind "c" "(define (c) 2)" "c")) (newline))) '
            ":attach-mailbox #f))\n"
            '(orch:agent-join "c" :timeout-ms 5000)\n'
        )
        rr = self.run_file(
            "rev.aura",
            rev,
            "--preset",
            "dev",
            "--grant",
            "mutate:rebind",
            AURA_SANDBOX="off",
        )
        self.assertEqual(rr.returncode, 0, rr.stdout + rr.stderr)
        self.assertIn("revoked=#t", rr.stdout)
        self.assertIn("op=mutate:rebind", rr.stdout)

        uses = (
            "(define (c1) 1)\n"
            "(define (c2) 1)\n"
            '(agent:grant! "p" "mutate:rebind")\n'
            '(define did (agent:delegate! "p" "c1" "mutate:rebind" 60000 1))\n'
            '(define s1 (orch:spawn-agent "c1" (lambda () (begin (display "C1=") '
            '(display (mutate :rebind "c1" "(define (c1) 2)" "c1")) (newline))) '
            ":attach-mailbox #f :delegation did))\n"
            '(orch:agent-join "c1" :timeout-ms 5000)\n'
            '(define s2 (orch:spawn-agent "c2" (lambda () (begin (display "C2=") '
            '(display (mutate :rebind "c2" "(define (c2) 2)" "c2")) (newline))) '
            ":attach-mailbox #f :delegation did))\n"
            '(orch:agent-join "c2" :timeout-ms 5000)\n'
        )
        ru = self.run_file(
            "uses.aura",
            uses,
            "--preset",
            "dev",
            "--grant",
            "mutate:rebind",
            AURA_SANDBOX="off",
        )
        self.assertEqual(ru.returncode, 0, ru.stdout + ru.stderr)
        self.assertIn("C1=#t", ru.stdout)
        self.assertIn("C2=", ru.stdout)
        self.assertIn("op=mutate:rebind", ru.stdout)

    def test_proposal_only_agent_keeps_live(self) -> None:
        # Issue #6245: proposal is pure; commit requires the same per-op auth.
        src = (
            '(require "std/agent" all:)\n'
            "(define (a) 1)\n"
            '(define sp (orch:spawn-agent "prop" (lambda ()\n'
            '  (let ((p (agent:propose (quote ()) "a" "(define (a) 2)" "prop")))\n'
            '    (display "summary=") (display (hash-ref p "summary" "?")) (newline)\n'
            "    (let ((ap (agent:apply p -1)))\n"
            '      (display "applied=") (display (hash-ref ap "applied" "#f")) (newline))))\n'
            '  :attach-mailbox #f :grant "propose"))\n'
            '(orch:agent-join "prop" :timeout-ms 5000)\n'
            '(display "live=") (display (a)) (newline)\n'
        )
        r = self.run_file("propose.aura", src, "--preset", "dev")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("summary=prop", r.stdout)
        self.assertIn("live=1", r.stdout)

    def test_approval_binding_and_self_approval_fence(self) -> None:
        # Issue #6246: approval binds op+target+agent, revocable, proposer
        # cannot self-approve.
        src = (
            "(define (a) 1)\n"
            '(define id (approval:grant! "mutate:set-body" "a" 0 60000))\n'
            '(display "match=") (display (approval:check? "mutate:set-body" "a" 0)) '
            "(newline)\n"
            '(display "other-target=") (display (approval:check? "mutate:set-body" "b" 0)) '
            "(newline)\n"
            '(display "other-agent=") (display (approval:check? "mutate:set-body" "a" 1)) '
            "(newline)\n"
            '(display "revoked=") (display (approval:revoke! id)) (newline)\n'
            '(display "after=") (display (approval:check? "mutate:set-body" "a" 0)) '
            "(newline)\n"
            '(define sp (orch:spawn-agent "prop" (lambda () (display (try '
            '(approval:grant! "mutate:set-body" "a" 0) '
            '(catch (e) (format "SELF-DENIED ~a" e))))) :attach-mailbox #f '
            ':grant "propose"))\n'
            '(orch:agent-join "prop" :timeout-ms 5000) (newline)\n'
        )
        r = self.run_file("approval.aura", src, "--preset", "dev", AURA_SANDBOX="off")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("match=#t", r.stdout)
        self.assertIn("other-target=#f", r.stdout)
        self.assertIn("other-agent=#f", r.stdout)
        self.assertIn("revoked=#t", r.stdout)
        self.assertIn("after=#f", r.stdout)
        self.assertIn("SELF-DENIED", r.stdout)

    def test_shadow_overlay_trials_do_not_touch_live(self) -> None:
        # Issue #6247: failed trial overlay discarded; concurrent trials isolated.
        src = (
            "(define (f) 1)\n"
            "(mutate :overlay-begin)\n"
            '(mutate :overlay-set! "f" (lambda () 2))\n'
            '(display "inside=") (display (f)) (newline)\n'
            "(mutate :overlay-rollback)\n"
            '(display "live=") (display (f)) (newline)\n'
            "(define fa (fiber:spawn (lambda () (begin (mutate :overlay-begin)\n"
            '  (mutate :overlay-set! "f" (lambda () 3)) (define va (f)) '
            "(mutate :overlay-rollback) va))))\n"
            "(define fb (fiber:spawn (lambda () (begin (mutate :overlay-begin)\n"
            '  (mutate :overlay-set! "f" (lambda () 4)) (define vb (f)) '
            "(mutate :overlay-rollback) vb))))\n"
            '(display "a=") (display (fiber:join fa)) (display " b=") '
            "(display (fiber:join fb)) (newline)\n"
            '(display "live2=") (display (f)) (newline)\n'
        )
        r = self.run_file("overlay.aura", src, "--preset", "dev", AURA_SANDBOX="off")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        for needle in ("inside=2", "live=1", "a=3 b=4", "live2=1"):
            self.assertIn(needle, r.stdout)

    def test_network_and_exec_scoped_grants(self) -> None:
        # Issue #6248: network:host and exec:cmd narrow tool targets.
        net = (
            '(require "std/socket" all:)\n'
            '(define l (tcp-listen 0 "127.0.0.1"))\n'
            "(define port (tcp-local-port l))\n"
            '(define fd (tcp-connect "127.0.0.1" port))\n'
            '(display "allowed=") (display (number? fd)) (newline)\n'
            "(if (number? fd) (tcp-close fd))\n"
            '(display "denied=") (display (try (number? (tcp-connect "example.com" 80)) '
            '(catch (e) (format "~a" e)))) (newline)\n'
            "(tcp-close l)\n"
        )
        rn = self.run_file("net.aura", net, "--grant", "network:127.0.0.1")
        self.assertEqual(rn.returncode, 0, rn.stdout + rn.stderr)
        self.assertIn("allowed=#t", rn.stdout)
        self.assertIn("network target not granted: example.com", rn.stdout + rn.stderr)

        ex = (
            '(require "std/process" all:)\n'
            '(let ((rc (sh "echo hi"))) (display "allow=") (display rc) (newline))\n'
            '(display "deny=") (display (try (sh "true") (catch (e) (format "~a" e)))) '
            "(newline)\n"
        )
        re = self.run_file("exec.aura", ex, "--grant", "exec:echo")
        self.assertEqual(re.returncode, 0, re.stdout + re.stderr)
        self.assertIn("allow=0", re.stdout)
        self.assertIn("exec command not granted", re.stdout + re.stderr)

    def test_untrusted_agent_cannot_load_ffi(self) -> None:
        src = (
            '(require "std/ffi" all:)\n'
            '(define sp (orch:spawn-agent "a" (lambda () (begin (display "load=") '
            '(display (try (c-load "libc.so.6") (catch (e) (format "err ~a" e)))) '
            '(newline))) :attach-mailbox #f :grant "read"))\n'
            '(orch:agent-join "a" :timeout-ms 5000)\n'
        )
        r = self.run_file("ffi.aura", src, "--preset", "prod", "--grant", "ffi:libc.so.6")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("agent 1 op=c-load denied", r.stdout + r.stderr)

    def test_secret_agent_cannot_export_plaintext(self) -> None:
        # Issue #6249: agent can use secret through secret:use (redacted),
        # direct read-file denied; audit/stdout never carry plaintext.
        secret_dir = self.cwd / "secrets"
        secret_dir.mkdir(mode=0o700)
        secret_file = secret_dir / "api.secret"
        secret_file.write_text(base64.b64encode(b"SUPERSECRET").decode())
        secret_file.chmod(0o600)
        src = (
            '(require "std/secret" all:)\n'
            "(define st (secret:default-store))\n"
            '(define h (secret:get st "api"))\n'
            '(define sp (orch:spawn-agent "a" (lambda () (begin\n'
            '(display "agent-use=") (write (secret:use h (lambda (v) v))) (newline)\n'
            '(display "agent-read=") (display (try (begin (read-file (hash-ref h "path" "")) '
            '"LEAK") (catch (e) (format "denied ~a" e)))) (newline)\n'
            '(display "agent-audit=") (write (secret:audit)) (newline)\n'
            ')) :attach-mailbox #f :grant "read"))\n'
            '(orch:agent-join "a" :timeout-ms 5000)\n'
        )
        r = self.run_file(
            "secret.aura",
            src,
            "--preset",
            "dev",
            AURA_SECRET_STORE=str(secret_dir),
        )
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn('agent-use="***"', r.stdout)
        self.assertIn("agent-read=denied", r.stdout)
        self.assertNotIn("SUPERSECRET", r.stdout + r.stderr)
        self.assertIn("agent-audit=", r.stdout)

    def test_agent_provenance_and_budget(self) -> None:
        # Issue #6250/#6251: agent/round mutation provenance and per-agent budget.
        src = (
            "(define (f x) (+ x 1))\n"
            '(define sp (orch:spawn-agent "a" (lambda () (begin\n'
            '(display "m1=") (display (try (mutate :rebind "f" "(lambda (x) (+ x 2))" "r1") '
            '(catch (e) (format "err ~a" e)))) (newline)\n'
            '(display "m2=") (display (try (mutate :rebind "f" "(lambda (x) (+ x 3))" "r2") '
            '(catch (e) (format "err ~a" e)))) (newline)))\n'
            ':attach-mailbox #f :grant "mutate:rebind" :region-key 1 :budget 1))\n'
            '(orch:agent-join "a" :timeout-ms 5000)\n'
            '(display "mlog=") (display (query :mutation-log)) (newline)\n'
        )
        r = self.run_file("agent-prov.aura", src, "--preset", "prod", "--grant", "mutate:rebind")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("m1=#t", r.stdout)
        self.assertIn("agent-budget-exceeded", r.stdout + r.stderr)
        self.assertIn("agent=1", r.stdout)
        self.assertIn("round=1", r.stdout)

    def test_worldline_labels_and_budget_evidence(self) -> None:
        # Issues #6268/#6269/#6270: no macro probe noise, single ROLLBACK
        # with cone evidence, explicit ungated KEEP labels.
        src = (
            '(require "std/evo" all:)\n'
            "(define (f x) (+ x 1))\n"
            '(mutate :rebind "f" "(lambda (x) (+ x 2))" "probe rebind")\n'
            '(mutate :rebind "f" "(lambda (x) (+ x 3))" "over" :budget 0)\n'
            "(define w (evo:worldline))\n"
            '(display "n=") (display (length w)) (newline)\n'
            '(map (lambda (r) (begin (display (hash-ref r "decision" "")) (display "|") '
            '(display (hash-ref r "accepted" "?")) (display "|") (display (hash-ref r "outcome" "?")) '
            '(display "|ev=") (let ((e (hash-ref r "evidence" #f))) '
            '(if (hash? e) (begin (display (hash-ref e "cone" "")) (display ",") '
            '(display (hash-ref e "budget" "")) (display ",") (display (hash-ref e "radius" ""))) '
            '(display "none"))) (newline))) w)\n'
            '(display "sec=") (write (query :security-audit)) (newline)\n'
        )
        r = self.run_file("wl.aura", src, "--preset", "dev")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("n=2", r.stdout)
        self.assertIn("KEEP|#f|ungated-keep", r.stdout)
        self.assertIn("ROLLBACK|#f|ungated-rollback", r.stdout)
        self.assertEqual(r.stdout.count("ROLLBACK|"), 1)
        self.assertIn("ROLLBACK|#f|ungated-rollback|ev=1,0,0", r.stdout)
        self.assertNotIn("macro-self-evo-not-granted", r.stdout)

    def test_evo_lineage_provenance_filters(self) -> None:
        # Issue #6271: optional agent/parent/round source on lineage records.
        src = (
            '(require "std/evo" all:)\n'
            '(evo:record! "cand-a" "KEEP" "reason-a" (hash "ok" #t) "newA" 0 "" '
            '(hash "agent" "a1" "parent-agent" "root" "round" 1 "gate" "mygate"))\n'
            '(evo:record! "cand-b" "KEEP" "reason-b" (hash "ok" #t) "newB" 0 "" '
            '(hash "agent" "a2" "round" 2))\n'
            '(map (lambda (r) (begin (display (hash-ref r "target" "")) (display "|") '
            '(display (hash-ref r "agent" "")) (display "|") (display (hash-ref r "round" 0)) '
            '(display "|") (display (hash-ref r "gate" "none")) (display "|") '
            '(display (hash-ref r "gated" "?")) (display "|") '
            '(display (hash-ref r "accepted" "?")) (display "|") '
            '(display (hash-ref r "outcome" "?")) (newline))) (evo:records))\n'
            '(display "fa=") (display (length (evo:trace (hash "agent" "a1")))) (newline)\n'
            '(display "fr=") (display (length (evo:trace (hash "round" 2)))) (newline)\n'
        )
        r = self.run_file("lineage.aura", src, "--preset", "dev", AURA_SANDBOX="off")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("cand-a|a1|1|mygate|#t|#t|gate-keep", r.stdout)
        self.assertIn("cand-b|a2|2|none|#f|#f|ungated-keep", r.stdout)
        self.assertIn("fa=1", r.stdout)
        self.assertIn("fr=1", r.stdout)

    def test_adversarial_secret_plaintext_bypasses(self) -> None:
        # Issues #6249 / #6240: agent with read-only grant cannot exfiltrate
        # secret plaintext via any of the 5 bypasses, and prod host secret-read
        # cannot read arbitrary 0600 files outside secret store / read_scope.
        secret_dir = self.cwd / "secrets"
        secret_dir.mkdir(mode=0o700)
        secret_val = "ADV_SECRET_VALUE_98765"
        secret_b64 = base64.b64encode(secret_val.encode()).decode()
        secret_file = secret_dir / "api.secret"
        secret_file.write_text(secret_b64)
        secret_file.chmod(0o600)

        outside_dir = Path(tempfile.mkdtemp(prefix="aura-outside-secret-"))
        outside_dir.chmod(0o700)
        outside_key = outside_dir / "id_rsa"
        outside_key.write_text("PRIVATE_KEY_OUTSIDE_SCOPE")
        outside_key.chmod(0o600)
        try:
            src = (
                '(require "std/secret" all:)\n'
                '(require "std/encoding" all:)\n'
                "(define st (secret:default-store))\n"
                '(define h (secret:get st "api"))\n'
                "(define captured #f)\n"
                '(define sp (orch:spawn-agent "a" (lambda () (begin\n'
                '(display "b1=") (display (try (base64-decode (secret-read (hash-ref h "path" ""))) '
                '(catch (e) (format "denied ~a" e)))) (newline)\n'
                '(display "b2=") (display (hash-ref (secret:use-raw h (lambda (v) v)) "error" "")) (newline)\n'
                '(secret:use h (lambda (v) (begin (set! captured v) "ok")))\n'
                '(display "b3=") (write captured) (newline)\n'
                '(display "b4=") (write (secret:use h (lambda (v) (base64-encode v)))) (newline)\n'
                '(display "b5=") (secret:use h (lambda (v) (begin (display v) (newline) "ok")))\n'
                ')) :attach-mailbox #f :grant "read"))\n'
                '(orch:agent-join "a" :timeout-ms 5000)\n'
            )
            r = self.run_file(
                "adv-secret.aura",
                src,
                "--preset",
                "dev",
                AURA_SECRET_STORE=str(secret_dir),
            )
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn("b1=denied", r.stdout)
            self.assertIn("secret-raw-denied", r.stdout)
            self.assertNotIn(secret_val, r.stdout + r.stderr)
            self.assertNotIn(secret_b64, r.stdout + r.stderr)

            # #6240: prod host secret-read cannot read out-of-scope 0600 file.
            src_host = (
                f'(display "host-read=") (display (try (secret-read "{outside_key}") '
                '(catch (e) (format "denied ~a" e)))) (newline)\n'
            )
            rh = self.run_file(
                "adv-secret-host.aura",
                src_host,
                "--preset",
                "prod",
                AURA_SECRET_STORE=str(secret_dir),
            )
            self.assertEqual(rh.returncode, 0, rh.stdout + rh.stderr)
            self.assertIn("host-read=denied", rh.stdout)
            self.assertNotIn("PRIVATE_KEY_OUTSIDE_SCOPE", rh.stdout + rh.stderr)
        finally:
            shutil.rmtree(outside_dir, ignore_errors=True)

    def test_adversarial_exec_and_ffi_scope_bypasses(self) -> None:
        # Issue #6248: reject shell metacharacters, prefix matches, prod exec:*,
        # FFI suffix matches, and audit truncation.
        ex = (
            '(require "std/process" all:)\n'
            '(display "semi=") (display (try (sh "echo ok; id -u") (catch (e) (format "denied ~a" e)))) (newline)\n'
            '(display "and=") (display (try (sh "echo ok && id -u") (catch (e) (format "denied ~a" e)))) (newline)\n'
            '(display "redir=") (display (try (sh "echo ok >/dev/null") (catch (e) (format "denied ~a" e)))) (newline)\n'
            '(display "subst=") (display (try (sh "echo $(id -u)") (catch (e) (format "denied ~a" e)))) (newline)\n'
            '(let ((rc (sh "echo ok"))) (display "ok=") (display rc) (newline))\n'
        )
        r = self.run_file("adv-exec.aura", ex, "--preset", "prod", "--grant", "exec:echo")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("semi=denied", r.stdout)
        self.assertIn("and=denied", r.stdout)
        self.assertIn("redir=denied", r.stdout)
        self.assertIn("subst=denied", r.stdout)
        self.assertIn("ok=0", r.stdout)

        # Prefix match exec:ech must NOT allow echo.
        ex_pref = (
            '(require "std/process" all:)\n'
            '(display "pref=") (display (try (sh "echo ok") (catch (e) (format "denied ~a" e)))) (newline)\n'
        )
        rp = self.run_file("adv-exec-pref.aura", ex_pref, "--preset", "prod", "--grant", "exec:ech")
        self.assertEqual(rp.returncode, 0, rp.stdout + rp.stderr)
        self.assertIn("pref=denied", rp.stdout)

        # Prod must reject exec:* and shell:*.
        rw = self.run_file("adv-exec-wild.aura", "(+ 1 1)\n", "--preset", "prod", "--grant", "exec:*")
        self.assertNotEqual(rw.returncode, 0, rw.stdout + rw.stderr)
        rws = self.run_file("adv-shell-wild.aura", "(+ 1 1)\n", "--preset", "prod", "--grant", "shell:*")
        self.assertNotEqual(rws.returncode, 0, rws.stdout + rws.stderr)

        # FFI suffix match ffi:c.so.6 must NOT allow libc.so.6; audit logs full path.
        long_lib = "/nonexistent/very/long/library/path/for/audit/libexample_full_name.so.6"
        ffi_src = (
            '(require "std/ffi" all:)\n'
            '(display "suffix=") (display (c-load "libc.so.6")) (newline)\n'
            f'(display "long=") (display (c-load "{long_lib}")) (newline)\n'
            '(display "audit=") (write (query :security-audit)) (newline)\n'
        )
        rf = self.run_file("adv-ffi.aura", ffi_src, "--preset", "prod", "--grant", "ffi:c.so.6")
        self.assertEqual(rf.returncode, 0, rf.stdout + rf.stderr)
        self.assertIn("suffix=0", rf.stdout)
        self.assertIn("long=0", rf.stdout)
        self.assertIn(long_lib, rf.stdout)

    def test_adversarial_prod_atomic_batch_no_sigsegv(self) -> None:
        # P0 crash regression: repeated failing + succeeding mutate:atomic-batch
        # calls in a top-level prod script must not recurse or SIGSEGV.
        src = (
            "(define (f x) (+ x 1))\n"
            "(define (g x) (* x 2))\n"
            '(display "a=") (display (try (mutate :atomic-batch (list (list "mutate:rebind" "f" "(lambda (x) (+ x 2))" "r") (list "mutate:set-body" "g" "(+ x 1)" "r"))) (catch (e) e))) (newline)\n'
            '(display "b=") (display (try (mutate :atomic-batch (list (list "mutate:rebind" "f" "(lambda (x) (+ x 3))" "r") (list "mutate:set-code" "g" "(define (g x) (+ x 1))" "r"))) (catch (e) e))) (newline)\n'
            '(display "c=") (display (try (mutate :atomic-batch (list (list "mutate:rebind" "f" "(lambda (x) (+ x 4))" "r") (list "mutate:rebind" "nonexistent" "(lambda (x) x)" "r"))) (catch (e) e))) (newline)\n'
            '(display "d=") (display (try (mutate :atomic-batch (list (list "mutate:rebind" "f" "(lambda (x) (+ x 5))" "r") (list "mutate:rebind" "f" "(lambda (x) (+ x 6))" "r"))) (catch (e) e))) (newline)\n'
            '(display "f10=") (display (f 10)) (newline)\n'
        )
        r = self.run_file("adv-segv.aura", src, "--preset", "prod", "--grant", "mutate:rebind")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("a=(capability-denied", r.stdout)
        self.assertIn("d=#t", r.stdout)
        self.assertIn("f10=16", r.stdout)

    def test_adversarial_change_id_correlation(self) -> None:
        # Issue #6267: worldline, mutation-log, and security-audit expose the
        # exact same change_id for allowed and budget-denied mutations.
        src = (
            '(require "std/evo" all:)\n'
            "(define (f x) (+ x 1))\n"
            '(mutate :rebind "f" "(lambda (x) (+ x 2))" "r1")\n'
            '(mutate :rebind "f" "(lambda (x) (+ x 3))" "r2" :budget 0)\n'
            "(define w (evo:worldline))\n"
            '(display "w0=") (display (hash-ref (car w) "change_id" -1)) (newline)\n'
            '(display "w1=") (display (hash-ref (car (cdr w)) "change_id" -1)) (newline)\n'
            '(display "mlog=") (write (query :mutation-log)) (newline)\n'
            '(display "sec=") (write (query :security-audit)) (newline)\n'
        )
        r = self.run_file("adv-cid.aura", src, "--preset", "prod", "--grant", "mutate:rebind")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        w0 = next(line.split("=", 1)[1] for line in r.stdout.splitlines() if line.startswith("w0="))
        w1 = next(line.split("=", 1)[1] for line in r.stdout.splitlines() if line.startswith("w1="))
        mlog_line = next(line for line in r.stdout.splitlines() if line.startswith("mlog="))
        sec_line = next(line for line in r.stdout.splitlines() if line.startswith("sec="))
        self.assertIn(f"change_id={w0}", mlog_line)
        self.assertIn(f"change_id={w0}", sec_line)
        self.assertIn(f"change_id={w1}", sec_line)

    def test_adversarial_sandbox_off_ignored_default_and_load(self) -> None:
        # Issue #6241: AURA_SANDBOX=off is ignored when no --preset is given
        # and under --load; only --preset dev honors it.
        outside = Path(tempfile.mkdtemp(prefix="aura-load-outside-"))
        secret = outside / "outside.txt"
        secret.write_text("OUTSIDE_DATA")
        try:
            src = (
                f'(display "read=") (display (try (read-file "{secret}") '
                '(catch (e) (format "denied ~a" e)))) (newline)\n'
            )
            r_def = self.run_file("adv-default.aura", src, AURA_SANDBOX="off")
            self.assertEqual(r_def.returncode, 0, r_def.stdout + r_def.stderr)
            self.assertIn("ignoring AURA_SANDBOX=off", r_def.stderr)
            self.assertIn("read=denied", r_def.stdout)
            self.assertNotIn("OUTSIDE_DATA", r_def.stdout)

            p = self.cwd / "adv-load.aura"
            p.write_text(src)
            env = os.environ.copy()
            env["AURA_SANDBOX"] = "off"
            r_load = subprocess.run(
                [str(AURA_BIN), "--load", str(p)],
                cwd=self.cwd,
                env=env,
                text=True,
                capture_output=True,
                timeout=wait_utils.scaled_timeout(120),
            )
            self.assertEqual(r_load.returncode, 0, r_load.stdout + r_load.stderr)
            self.assertIn("ignoring AURA_SANDBOX=off", r_load.stderr)
            self.assertIn("read=denied", r_load.stdout)
            self.assertNotIn("OUTSIDE_DATA", r_load.stdout)
        finally:
            shutil.rmtree(outside, ignore_errors=True)

    def test_adversarial_approval_single_use_and_coverage(self) -> None:
        # Issue #6246: approvals are single-use by default, cannot be replayed
        # within TTL, and cover FFI load in prod.
        src = (
            '(require "std/ffi" all:)\n'
            '(display "no-appr-ffi=") (display (c-load "libc.so.6")) (newline)\n'
            '(approval:grant! "ffi:load" "libc.so.6" 0 60000)\n'
            '(display "first-valid=") (display (approval:check? "ffi:load" "libc.so.6" 0)) (newline)\n'
            '(display "first-ffi=") (display (c-load "libc.so.6")) (newline)\n'
            '(display "after-valid=") (display (approval:check? "ffi:load" "libc.so.6" 0)) (newline)\n'
            '(display "replay-ffi=") (display (c-load "libc.so.6")) (newline)\n'
        )
        r = self.run_file("adv-appr.aura", src, "--preset", "prod", "--grant", "ffi:libc.so.6")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("no-appr-ffi=0", r.stdout)
        self.assertIn("first-valid=#t", r.stdout)
        self.assertIn("after-valid=#f", r.stdout)
        self.assertIn("replay-ffi=0", r.stdout)
        self.assertEqual(r.stderr.count("approval-required for ffi:load"), 2, r.stderr)

    def test_adversarial_parent_revocation_cascades(self) -> None:
        # Issue #6244: revoking a parent agent cascades to its delegated child.
        src = (
            "(define (f x) (+ x 1))\n"
            '(agent:grant! "parent" "mutate:rebind")\n'
            '(define child-id (agent:delegate! "parent" "child" "mutate:rebind" 60000 10))\n'
            '(display "revoked=") (display (agent:revoke! "parent")) (newline)\n'
            '(define sp (orch:spawn-agent "child" (lambda () (begin\n'
            '(display "child-mut=") (display (try (mutate :rebind "f" "(lambda (x) (+ x 9))" "after-parent-revoke") '
            '(catch (e) (format "denied ~a" e)))) (newline)))\n'
            ":attach-mailbox #f :delegation child-id))\n"
            '(orch:agent-join "child" :timeout-ms 5000)\n'
            '(display "f0=") (display (f 0)) (newline)\n'
        )
        r = self.run_file(
            "adv-revoke.aura",
            src,
            "--preset",
            "dev",
            "--grant",
            "mutate:rebind",
            AURA_SANDBOX="off",
        )
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("revoked=#t", r.stdout)
        self.assertIn("delegation-revoked", r.stdout + r.stderr)
        self.assertIn("f0=1", r.stdout)


if __name__ == "__main__":
    unittest.main()
