#!/usr/bin/env python3
"""Cross-mode type-system matrix.

Issue #5933 starts the four-face regression net that later type-system
issues extend: plain (default tree/IR file run), --typecheck, --ir and
--jit. A case declares whether every executing face must agree on a
success result or on a located type error.

The matrix lives in tests/cross_mode/type_matrix/*.aura so a case can be
run by hand with any face.
"""

from __future__ import annotations

import os
import subprocess
import sys
import unittest
from pathlib import Path

import wait_utils

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tests" / "python"))

from _aura_harness import AURA_BIN  # noqa: E402

CASES = ROOT / "tests" / "cross_mode" / "type_matrix"
EXEC_FACES = (("plain", ()), ("ir", ("--ir",)), ("jit", ("--jit",)))

ERROR_CASES = (
    "typed_param_via_dynamic.aura",
    "adt_field_string.aura",
    "adt_field_then_arith.aura",
    "cast_define_invalid.aura",
    "cast_let_invalid.aura",
    "typed_param_calls.aura",
)


def _env() -> dict[str, str]:
    env = os.environ.copy()
    for key in ("AURA_PRESET", "AURA_KEEP_GOING", "AURA_PIPELINE_STRICT"):
        env.pop(key, None)
    env["AURA_RUNTIME_DIR"] = str(ROOT)
    return env


def run_face(case: str, args: tuple[str, ...]) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [str(AURA_BIN), *args, str(CASES / case)],
        cwd=CASES,
        env=_env(),
        capture_output=True,
        text=True,
        timeout=wait_utils.scaled_timeout(120),
        check=False,
    )


class TypeMatrix(unittest.TestCase):
    def test_typed_boundaries(self) -> None:
        """Issue #5933: typed slots / explicit casts never invent a value."""
        for case in ERROR_CASES:
            seen = []
            for face, args in EXEC_FACES:
                done = run_face(case, args)
                blob = done.stdout + done.stderr
                self.assertNotEqual(done.returncode, 0, f"{case} {face}: {blob}")
                self.assertIn("type error", blob, f"{case} {face}: {blob}")
                self.assertNotIn("internal error", blob, f"{case} {face}: {blob}")
                seen.append(done.stdout)
            self.assertEqual(seen[0], seen[1], f"{case}: plain/ir stdout differ: {seen}")
            self.assertEqual(seen[0], seen[2], f"{case}: plain/jit stdout differ: {seen}")

    def test_legal_casts_agree(self) -> None:
        """Issue #5933: legal casts produce one result on every face."""
        expected = "12\n1\n1.5\n2.0\n3\n"
        for face, args in EXEC_FACES:
            done = run_face("cast_legal.aura", args)
            blob = done.stdout + done.stderr
            self.assertEqual(done.returncode, 0, f"cast_legal {face}: {blob}")
            self.assertEqual(done.stdout, expected, f"cast_legal {face}: {blob}")

    def test_match_fallthrough(self) -> None:
        """Issue #5934: no silent last arm; else is the ADT fallback."""
        for case in ("match_nonexhaustive_adt.aura", "match_list_fallthrough.aura"):
            for face, args in EXEC_FACES:
                done = run_face(case, args)
                blob = done.stdout + done.stderr
                self.assertNotEqual(done.returncode, 0, f"{case} {face}: {blob}")
                self.assertIn("match: no clause matched", blob, f"{case} {face}: {blob}")
                self.assertNotIn("9", done.stdout, f"{case} {face}: {blob}")
        for face, args in EXEC_FACES:
            else_case = run_face("match_adt_else.aura", args)
            blob = else_case.stdout + else_case.stderr
            self.assertEqual(else_case.returncode, 0, f"adt-else {face}: {blob}")
            self.assertEqual(else_case.stdout, "-1\n9\n", f"adt-else {face}: {blob}")
            legal = run_face("match_legal.aura", args)
            legal_blob = legal.stdout + legal.stderr
            self.assertEqual(legal.returncode, 0, f"legal {face}: {legal_blob}")
            self.assertEqual(legal.stdout, "other other\n4 9", f"legal {face}: {legal_blob}")

    def test_runtime_ownership(self) -> None:
        """Issue #5935: every face rejects the same ownership violations."""
        cases = (
            "ownership_use_after_move.aura",
            "ownership_double_move.aura",
            "ownership_borrow_then_move.aura",
            "ownership_mutborrow_twice.aura",
            "ownership_closure_moved.aura",
            "ownership_move_then_borrow.aura",
        )
        for case in cases:
            for face, args in EXEC_FACES:
                done = run_face(case, args)
                blob = done.stdout + done.stderr
                self.assertNotEqual(done.returncode, 0, f"{case} {face}: {blob}")
                self.assertIn("type error", blob, f"{case} {face}: {blob}")
                self.assertNotIn("unbound variable", blob, f"{case} {face}: {blob}")
        expected = "42\n7\n9\n5\n"
        for face, args in EXEC_FACES:
            done = run_face("ownership_legal.aura", args)
            blob = done.stdout + done.stderr
            self.assertEqual(done.returncode, 0, f"ownership_legal {face}: {blob}")
            self.assertEqual(done.stdout, expected, f"ownership_legal {face}: {blob}")
            caught = run_face("ownership_catchable.aura", args)
            caught_blob = caught.stdout + caught.stderr
            self.assertEqual(caught.returncode, 0, f"ownership_catchable {face}: {caught_blob}")
            self.assertEqual(caught.stdout, "caught", f"ownership_catchable {face}: {caught_blob}")

    def test_ninety_three_cases_four_faces(self) -> None:
        """Issue #5936: >=93 cases on plain/typecheck/ir/jit.

        Executing faces must agree on (success?, stdout). The static face
        must never leak the old `unbound variable: Int/check` or an
        internal error. Differences print every face's result.
        """
        import tempfile

        cases: list[tuple[str, str | None]] = []
        for path in sorted(CASES.glob("*.aura")):
            cases.append((path.name, None))
        cases.extend(GENERATED)
        self.assertGreaterEqual(len(cases), 93, f"matrix cases={len(cases)}")
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            for name, src in GENERATED:
                (work / f"{name}.aura").write_text(src, encoding="utf-8")
            for name, src in cases:
                path = work / name if src is not None else CASES / name
                seen: dict[str, tuple[int, bool, str]] = {}
                for face, args in EXEC_FACES:
                    done = subprocess.run(
                        [str(AURA_BIN), *args, str(path)],
                        cwd=path.parent,
                        env=_env(),
                        capture_output=True,
                        text=True,
                        timeout=wait_utils.scaled_timeout(120),
                        check=False,
                    )
                    blob = done.stdout + done.stderr
                    self.assertNotIn("internal error", blob, f"{name} {face}: {blob}")
                    self.assertNotIn("unbound variable: Int", blob, f"{name} {face}: {blob}")
                    self.assertNotIn("unbound variable: check", blob, f"{name} {face}: {blob}")
                    seen[face] = (done.returncode, done.returncode == 0, done.stdout)
                ref = seen["plain"]
                for face in ("ir", "jit"):
                    self.assertEqual(
                        (seen[face][1], seen[face][2]),
                        (ref[1], ref[2]),
                        f"{name}: plain={ref} {face}={seen[face]}",
                    )
                tc = subprocess.run(
                    [str(AURA_BIN), "--typecheck", str(path)],
                    cwd=path.parent,
                    env=_env(),
                    capture_output=True,
                    text=True,
                    timeout=wait_utils.scaled_timeout(120),
                    check=False,
                )
                tc_blob = tc.stdout + tc.stderr
                self.assertIn(tc.returncode, (0, 1), f"{name} typecheck: {tc_blob}")
                self.assertNotIn("internal error", tc_blob, f"{name} typecheck: {tc_blob}")
                self.assertNotIn("unbound variable: Int", tc_blob, f"{name} typecheck: {tc_blob}")
                self.assertNotIn("unbound variable: check", tc_blob, f"{name} typecheck: {tc_blob}")

    def test_top_level_poly_and_forward(self) -> None:
        """Issue #5937: generalize syntactic defines; pre-bind recursion."""
        good = (
            "poly_ident.aura",
            "poly_twice.aura",
            "forward_ref.aura",
            "mutual_rec.aura",
            "mutual_rec_inner.aura",
        )
        for name in good:
            done = subprocess.run(
                [str(AURA_BIN), "--typecheck", str(CASES / name)],
                cwd=CASES,
                env=_env(),
                capture_output=True,
                text=True,
                timeout=wait_utils.scaled_timeout(120),
                check=False,
            )
            blob = done.stdout + done.stderr
            self.assertEqual(done.returncode, 0, f"{name}: {blob}")
            self.assertIn("no errors", blob, f"{name}: {blob}")
            self.assertNotIn("unbound variable", blob, f"{name}: {blob}")
        bad = subprocess.run(
            [str(AURA_BIN), "--typecheck", str(CASES / "mutual_rec_bad.aura")],
            cwd=CASES,
            env=_env(),
            capture_output=True,
            text=True,
            timeout=wait_utils.scaled_timeout(120),
            check=False,
        )
        bad_blob = bad.stdout + bad.stderr
        self.assertEqual(bad.returncode, 1, bad_blob)
        self.assertIn("type error", bad_blob, bad_blob)
        self.assertNotIn("unbound variable", bad_blob, bad_blob)
        undef = subprocess.run(
            [str(AURA_BIN), "--typecheck", str(CASES / "unbound_name.aura")],
            cwd=CASES,
            env=_env(),
            capture_output=True,
            text=True,
            timeout=wait_utils.scaled_timeout(120),
            check=False,
        )
        self.assertIn("unbound variable: undefined-thing", undef.stdout + undef.stderr)
        mono = subprocess.run(
            [str(AURA_BIN), "--typecheck", str(CASES / "value_restriction.aura")],
            cwd=CASES,
            env=_env(),
            capture_output=True,
            text=True,
            timeout=wait_utils.scaled_timeout(120),
            check=False,
        )
        self.assertEqual(mono.returncode, 1, mono.stdout + mono.stderr)
        self.assertIn("type error", mono.stdout + mono.stderr)

    def test_adt_ctor_arity_and_match(self) -> None:
        """Issue #5938: n-ary constructors and Variant field extraction."""

        def typecheck(name: str) -> subprocess.CompletedProcess[str]:
            return subprocess.run(
                [str(AURA_BIN), "--typecheck", str(CASES / name)],
                cwd=CASES,
                env=_env(),
                capture_output=True,
                text=True,
                timeout=wait_utils.scaled_timeout(120),
                check=False,
            )

        arity = typecheck("adt_ctor_arity.aura")
        arity_blob = arity.stdout + arity.stderr
        self.assertEqual(arity.returncode, 1, arity_blob)
        self.assertIn("constructor 'MkP': expected 2 fields, got 1", arity_blob)
        self.assertNotIn("? -> ?", arity_blob)

        for name in ("adt_multi_field_match.aura", "adt_poly_field_ok.aura"):
            ok = typecheck(name)
            blob = ok.stdout + ok.stderr
            self.assertEqual(ok.returncode, 0, f"{name}: {blob}")
            self.assertIn("no errors", blob, f"{name}: {blob}")
            self.assertNotIn("? -> ?", blob, f"{name}: {blob}")
            self.assertNotIn("exhaustiveness unproven", blob, f"{name}: {blob}")

        bad = typecheck("adt_poly_field_bad.aura")
        bad_blob = bad.stdout + bad.stderr
        self.assertEqual(bad.returncode, 1, bad_blob)
        self.assertIn("expected String, got Int", bad_blob)
        self.assertNotIn("? -> ?", bad_blob)

        expected = {
            "adt_ctor_arity.aura": "(MkP 1)\n",
            "adt_multi_field_match.aura": "6\n6 9\n",
            "adt_poly_field_bad.aura": "0\n",
            "adt_poly_field_ok.aura": "1\n",
        }
        for name, want in expected.items():
            for face, args in EXEC_FACES:
                done = run_face(name, args)
                blob = done.stdout + done.stderr
                self.assertEqual(done.returncode, 0, f"{name} {face}: {blob}")
                self.assertEqual(done.stdout, want, f"{name} {face}: {blob}")
                self.assertNotIn("? -> ?", blob, f"{name} {face}: {blob}")

    def test_builtins_and_containers(self) -> None:
        """Issue #5939: raise is known; element types reach refs and setters."""

        def typecheck(name: str) -> subprocess.CompletedProcess[str]:
            return subprocess.run(
                [str(AURA_BIN), "--typecheck", str(CASES / name)],
                cwd=CASES,
                env=_env(),
                capture_output=True,
                text=True,
                timeout=wait_utils.scaled_timeout(120),
                check=False,
            )

        for name in ("builtin_raise.aura", "named_let_ok.aura", "container_poly_ok.aura"):
            done = typecheck(name)
            blob = done.stdout + done.stderr
            self.assertEqual(done.returncode, 0, f"{name}: {blob}")
            self.assertIn("no errors", blob, f"{name}: {blob}")
            self.assertNotIn("unbound variable", blob, f"{name}: {blob}")

        for name in (
            "named_let_bad.aura",
            "foldl_bad.aura",
            "letrec_bad.aura",
            "hash_ref_int.aura",
            "list_car_int.aura",
            "hash_set_mixed.aura",
        ):
            done = typecheck(name)
            blob = done.stdout + done.stderr
            self.assertEqual(done.returncode, 1, f"{name}: {blob}")
            self.assertIn("type error", blob, f"{name}: {blob}")

        # Runtime primitives the type environment has no signature for
        # must be gradual (Dynamic), never UnboundVariable. The only
        # whitelisted names are the std/test + std/diagnose helpers that
        # those modules bind at require time.
        import json

        inventory = json.loads((ROOT / "docs" / "generated" / "primitive-inventory.json").read_text(encoding="utf-8"))
        names = inventory["names"]
        self.assertGreater(len(names), 400)
        import tempfile

        with tempfile.TemporaryDirectory() as td:
            probe = Path(td) / "primitives.aura"
            probe.write_text("(display (list " + " ".join(names) + "))\n", encoding="utf-8")
            done = subprocess.run(
                [str(AURA_BIN), "--typecheck", str(probe)],
                cwd=td,
                env=_env(),
                capture_output=True,
                text=True,
                timeout=wait_utils.scaled_timeout(300),
                check=False,
            )
        missing = {
            line.split("unbound variable: ", 1)[1].strip()
            for line in (done.stdout + done.stderr).splitlines()
            if "unbound variable: " in line
        }
        self.assertEqual(missing, {"check-success", "diagnose"}, done.stdout + done.stderr)
        self.assertNotIn("raise", missing)

    def test_diagnostics_and_exit_code(self) -> None:
        """Issue #5940: JIT keeps expected/got; no solver names; exit code."""
        import re

        def run(args: list[str], name: str) -> subprocess.CompletedProcess[str]:
            return subprocess.run(
                [str(AURA_BIN), *args, str(CASES / name)],
                cwd=CASES,
                env=_env(),
                capture_output=True,
                text=True,
                timeout=wait_utils.scaled_timeout(120),
                check=False,
            )

        for name in ("named_let_bad.aura", "letrec_bad.aura", "cast_define_invalid.aura"):
            done = run(["--jit"], name)
            blob = done.stdout + done.stderr
            self.assertEqual(done.returncode, 1, f"{name}: {blob}")
            self.assertIn("expected Int", blob, f"{name}: {blob}")
            self.assertIn("got String", blob, f"{name}: {blob}")
            self.assertNotIn("runtime error", blob, f"{name}: {blob}")

        # No user-facing diagnostic leaks a solver variable name or `?`.
        leak = re.compile(r"\bexpected [a-z_?]|\bgot \?")
        for path in sorted(CASES.glob("*.aura")):
            for args in (["--typecheck"], ["--ir"]):
                done = run(args, path.name)
                blob = done.stdout + done.stderr
                self.assertIsNone(leak.search(blob), f"{path.name} {args}: {blob}")

        bad = run(["--typecheck"], "named_let_bad.aura")
        self.assertEqual(bad.returncode, 1, bad.stdout + bad.stderr)
        help_done = subprocess.run(
            [str(AURA_BIN), "--help"],
            cwd=CASES,
            env=_env(),
            capture_output=True,
            text=True,
            timeout=wait_utils.scaled_timeout(60),
            check=False,
        )
        help_blob = help_done.stdout + help_done.stderr
        self.assertIn("--typecheck: 0 clean / 1 diagnostics", help_blob)
        doc = (ROOT / "docs" / "diagnostics.md").read_text(encoding="utf-8")
        self.assertIn("`--typecheck` is a static-analysis tool", doc)
        self.assertIn("Uncalled function bodies", doc)

        # T-20: an unbound name in a never-called body is static-only.
        for face, args in EXEC_FACES:
            done = run(args, "uncalled_unbound.aura")
            blob = done.stdout + done.stderr
            self.assertEqual(done.returncode, 0, f"uncalled {face}: {blob}")
            self.assertEqual(done.stdout, "ok\n", f"uncalled {face}: {blob}")
        tc = run(["--typecheck"], "uncalled_unbound.aura")
        self.assertEqual(tc.returncode, 1, tc.stdout + tc.stderr)
        self.assertIn("unbound variable: undefined-thing", tc.stdout + tc.stderr)

    def test_compound_annotations_and_cast_registry(self) -> None:
        """Issue #5941: type expressions, signatures, and known cast names."""
        import tempfile

        def typecheck(path: Path) -> subprocess.CompletedProcess[str]:
            return subprocess.run(
                [str(AURA_BIN), "--typecheck", str(path)],
                cwd=path.parent,
                env=_env(),
                capture_output=True,
                text=True,
                timeout=wait_utils.scaled_timeout(120),
                check=False,
            )

        ok = typecheck(CASES / "compound_annot.aura")
        blob = ok.stdout + ok.stderr
        self.assertEqual(ok.returncode, 0, blob)
        self.assertIn("no errors", blob)
        self.assertNotIn("parse error", blob)
        for face, args in EXEC_FACES:
            done = run_face("compound_annot.aura", args)
            self.assertEqual(done.returncode, 0, f"{face}: {done.stdout}{done.stderr}")
            self.assertEqual(done.stdout, "(1 2)\n", f"{face}: {done.stdout}{done.stderr}")

        # g01: (-> Int Int) signature then (f "a") is an argument error.
        with tempfile.TemporaryDirectory() as td:
            sig = Path(td) / "sig_param_bad.aura"
            sig.write_text(
                '(: f (-> Int Int))\n(define (f x) (+ x 1))\n(display (f "a"))\n',
                encoding="utf-8",
            )
            done = typecheck(sig)
            sblob = done.stdout + done.stderr
            self.assertEqual(done.returncode, 1, sblob)
            self.assertIn("expected Int, got String", sblob)
            self.assertNotIn("parse error", sblob)
            self.assertNotIn("unbound variable", sblob)

        # g03: (-> Int String) return contract rejects (+ n 1).
        ret = typecheck(CASES / "sig_return_bad.aura")
        rblob = ret.stdout + ret.stderr
        self.assertEqual(ret.returncode, 1, rblob)
        self.assertIn("expected String, got Int", rblob)
        self.assertNotIn("unbound variable", rblob)

        # Unknown cast names error; Float is recognized and castable.
        unknown = typecheck(CASES / "cast_unknown.aura")
        ublob = unknown.stdout + unknown.stderr
        self.assertEqual(unknown.returncode, 1, ublob)
        self.assertIn("unknown type name", ublob)
        flt = typecheck(CASES / "cast_float.aura")
        fblob = flt.stdout + flt.stderr
        self.assertEqual(flt.returncode, 0, fblob)
        self.assertIn("no errors", fblob)
        for face, args in EXEC_FACES:
            done = run_face("cast_float.aura", args)
            self.assertEqual(done.returncode, 0, f"{face}: {done.stdout}{done.stderr}")
            self.assertEqual(done.stdout, "1.5\n", f"{face}: {done.stdout}{done.stderr}")

        doc = (ROOT / "docs" / "diagnostics.md").read_text(encoding="utf-8")
        for needle in ("(List T)", "(-> A B R)", "(Hash K V)", "declare-type"):
            self.assertIn(needle, doc)

    def test_runtime_boundary_contracts(self) -> None:
        """Issue #5942: strict boundaries blame; legal calls stay unchanged."""
        strict_env = _env()
        strict_env["AURA_GRADUAL_PERMISSIVENESS"] = "strict"

        def run(args: tuple[str, ...], name: str, env: dict[str, str]):
            return subprocess.run(
                [str(AURA_BIN), *args, str(CASES / name)],
                cwd=CASES,
                env=env,
                capture_output=True,
                text=True,
                timeout=wait_utils.scaled_timeout(120),
                check=False,
            )

        for name in ("boundary_blame.aura", "boundary_hof.aura", "cast_define_invalid.aura"):
            for face, args in EXEC_FACES:
                done = run(args, name, strict_env)
                blob = done.stdout + done.stderr
                self.assertNotEqual(done.returncode, 0, f"{name} {face}: {blob}")
                self.assertIn("type error", blob, f"{name} {face}: {blob}")
                self.assertIn("blame: caller", blob, f"{name} {face}: {blob}")

        for env_name, env in (("default", _env()), ("strict", strict_env)):
            for face, args in EXEC_FACES:
                done = run(args, "boundary_legal.aura", env)
                blob = done.stdout + done.stderr
                self.assertEqual(done.returncode, 0, f"legal {env_name} {face}: {blob}")
                self.assertEqual(done.stdout, "5\n", f"legal {env_name} {face}: {blob}")

        # string-length keeps the documented 0 default; strict raises.
        for face, args in EXEC_FACES:
            done = run(args, "string_length_nonstr.aura", _env())
            blob = done.stdout + done.stderr
            self.assertEqual(done.returncode, 0, f"strlen default {face}: {blob}")
            self.assertEqual(done.stdout, "0\n", f"strlen default {face}: {blob}")
            strict = run(args, "string_length_nonstr.aura", strict_env)
            sblob = strict.stdout + strict.stderr
            self.assertNotEqual(strict.returncode, 0, f"strlen strict {face}: {sblob}")
            self.assertIn("type error", sblob, f"strlen strict {face}: {sblob}")
        plain_strict = run((), "string_length_nonstr.aura", strict_env)
        pblob = plain_strict.stdout + plain_strict.stderr
        self.assertIn("string-length: expected String, got Int", pblob)
        self.assertIn("blame: caller", pblob)

        doc = (ROOT / "docs" / "diagnostics.md").read_text(encoding="utf-8")
        for needle in ("Gradual boundary contracts", "string-length", "--strict-types"):
            self.assertIn(needle, doc)

    def test_strict_execution_and_permissiveness(self) -> None:
        """Issue #5943: --strict-types gate, prod policy, permissiveness knob."""
        import tempfile

        env = _env()
        env["AURA_SANDBOX"] = "off"
        env["AURA_PIPELINE_STRICT"] = "0"

        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            bad = work / "g02.aura"
            bad.write_text('(define (g y) (+ y "s"))\n(display "loaded")\n', encoding="utf-8")
            good = work / "ok.aura"
            good.write_text("(display (+ 1 2))\n(newline)\n", encoding="utf-8")

            def run(args: list[str], path: Path, extra_env: dict[str, str] | None = None):
                e = env.copy()
                if extra_env:
                    e.update(extra_env)
                return subprocess.run(
                    [str(AURA_BIN), *args, str(path)],
                    cwd=work,
                    env=e,
                    capture_output=True,
                    text=True,
                    timeout=wait_utils.scaled_timeout(120),
                    check=False,
                )

            strict = run(["--strict-types"], bad)
            sblob = strict.stdout + strict.stderr
            self.assertEqual(strict.returncode, 4, sblob)
            self.assertIn("type error", sblob)
            self.assertNotIn("loaded", strict.stdout)

            for args in ([], ["--strict-types"]):
                done = run(args, good)
                self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
                self.assertEqual(done.stdout, "3\n", done.stdout + done.stderr)

            # --preset prod alone keeps executing; strict must be explicit.
            prod = run(["--preset", "prod", "--quiet"], bad)
            self.assertEqual(prod.returncode, 0, prod.stdout + prod.stderr)
            self.assertIn("loaded", prod.stdout)
            prod_strict = run(["--strict-types", "--preset", "prod", "--quiet"], bad)
            self.assertEqual(prod_strict.returncode, 4, prod_strict.stdout + prod_strict.stderr)
            self.assertNotIn("loaded", prod_strict.stdout)

            # a12-style mismatch: permissive silent, balanced warning, strict error.
            mute = work / "a12.aura"
            mute.write_text('(define (f x) (+ x 1))\n(display (f "s"))\n', encoding="utf-8")
            permissive = run(["--typecheck"], mute, {"AURA_GRADUAL_PERMISSIVENESS": "permissive"})
            pblob = permissive.stdout + permissive.stderr
            self.assertEqual(permissive.returncode, 0, pblob)
            self.assertIn("no errors", pblob)
            balanced = run(["--typecheck"], mute, {"AURA_GRADUAL_PERMISSIVENESS": "balanced"})
            bblob = balanced.stdout + balanced.stderr
            self.assertEqual(balanced.returncode, 1, bblob)
            self.assertIn("warning:", bblob)
            self.assertIn("expected Int, got String", bblob)
            self.assertIn("set AURA_GRADUAL_PERMISSIVENESS=permissive to silence", bblob)
            hard = run(["--typecheck"], mute, {"AURA_GRADUAL_PERMISSIVENESS": "strict"})
            hblob = hard.stdout + hard.stderr
            self.assertEqual(hard.returncode, 1, hblob)
            self.assertIn("type error:", hblob)
            self.assertIn("expected Int, got String", hblob)

            # Runtime boundary contract is active under --strict-types even
            # when the static face passed (higher-order dynamic callback).
            hof = run(["--strict-types"], CASES / "boundary_hof.aura")
            hof_blob = hof.stdout + hof.stderr
            self.assertEqual(hof.returncode, 1, hof_blob)
            self.assertIn("blame: caller", hof_blob)

        doc = (ROOT / "docs" / "diagnostics.md").read_text(encoding="utf-8")
        for needle in (
            "--strict-types",
            "--preset prod",
            "AURA_GRADUAL_PERMISSIVENESS",
            "permissive",
            "balanced",
        ):
            self.assertIn(needle, doc)

    def test_same_file_redefinition_rechecks_dependents(self) -> None:
        """Issue #5944: redefine/set! changing a global type rechecks callers."""

        def typecheck(path: Path, args: tuple[str, ...] = ("--typecheck",)):
            return subprocess.run(
                [str(AURA_BIN), *args, str(path)],
                cwd=path.parent,
                env=_env(),
                capture_output=True,
                text=True,
                timeout=wait_utils.scaled_timeout(120),
                check=False,
            )

        for name in ("redef_callers_bad.aura", "set_redef_callers_bad.aura"):
            done = typecheck(CASES / name)
            blob = done.stdout + done.stderr
            self.assertEqual(done.returncode, 1, f"{name}: {blob}")
            self.assertIn("type error", blob, f"{name}: {blob}")
            self.assertIn("rechecked 1 dependent definition(s) after redefinition of 'g'", blob)
            self.assertIn("4:2:", blob, f"{name}: {blob}")
            self.assertIn("2:24:", blob, f"{name}: {blob}")

        same = typecheck(CASES / "redef_same_type.aura")
        sblob = same.stdout + same.stderr
        self.assertEqual(same.returncode, 0, sblob)
        self.assertIn("no errors", sblob)
        self.assertNotIn("rechecked", sblob)

        doc = (ROOT / "docs" / "diagnostics.md").read_text(encoding="utf-8")
        self.assertIn("Same-file redefinition", doc)

        # Existing mutate:rebind gate code path is untouched by this change.

    def test_cross_module_signatures(self) -> None:
        """Issue #5945: full .aura-type signatures and cross-module propagation."""
        import os
        import tempfile

        env = {k: v for k, v in os.environ.items() if not k.startswith("AURA")}
        env["PATH"] = os.environ.get("PATH", "")

        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            lib = work / "lib.aura"
            lib.write_text("(define (f x) (+ x 1))\n(export f)\n", encoding="utf-8")
            main = work / "main.aura"
            main.write_text(
                '(require "lib")\n(display (string-length (f 1)))\n(newline)\n',
                encoding="utf-8",
            )
            done = subprocess.run(
                [str(AURA_BIN), "--typecheck", str(main)],
                cwd=work,
                env=env,
                capture_output=True,
                text=True,
                timeout=wait_utils.scaled_timeout(120),
                check=False,
            )
            blob = done.stdout + done.stderr
            self.assertEqual(done.returncode, 1, blob)
            self.assertIn("expected String, got Int", blob)
            self.assertNotIn("got ?", blob)

            lib.write_text('(define (f x) "s")\n(export f)\n', encoding="utf-8")
            main2 = work / "main2.aura"
            main2.write_text('(require "lib")\n(display (+ 1 (f 1)))\n(newline)\n', encoding="utf-8")
            done2 = subprocess.run(
                [str(AURA_BIN), "--typecheck", str(main2)],
                cwd=work,
                env=env,
                capture_output=True,
                text=True,
                timeout=wait_utils.scaled_timeout(120),
                check=False,
            )
            blob2 = done2.stdout + done2.stderr
            self.assertEqual(done2.returncode, 1, blob2)
            self.assertIn("arithmetic operands Int and String", blob2)

            mod = work / "mod.aura"
            mod.write_text(
                "(define (mk x) (list x x))\n(export mk)\n"
                "(define-type (Box a) (MkBox a))\n"
                "(define (box x) (MkBox x))\n(export box)\n"
                "(define (id x) x)\n(export id)\n",
                encoding="utf-8",
            )
            gen = work / "gen.aura"
            gen.write_text(f'(display (generate-type-sigs "{mod}"))\n', encoding="utf-8")
            run_env = env.copy()
            run_env["AURA_SANDBOX"] = "off"
            run_env["AURA_PIPELINE_STRICT"] = "0"
            done = subprocess.run(
                [str(AURA_BIN), "--preset", "dev", "--quiet", str(gen)],
                cwd=work,
                env=run_env,
                capture_output=True,
                text=True,
                timeout=wait_utils.scaled_timeout(120),
                check=False,
            )
            self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
            sig = work / "mod.aura-type"
            self.assertTrue(sig.exists(), done.stdout + done.stderr)
            text = sig.read_text(encoding="utf-8")
            lines = text.splitlines()
            self.assertEqual(lines[0], ";; aura-type-format 2")
            by_name = {
                line.split(":", 1)[0]: line.split(":", 1)[1].strip()
                for line in lines
                if ":" in line and not line.startswith(";;")
            }
            self.assertIn("(List x)", by_name["mk"])
            self.assertIn("(Variant (MkBox x))", by_name["box"])
            self.assertIn("(forall x", by_name["id"])
            for name in ("mk", "box", "id"):
                self.assertNotIn("Any", by_name[name], f"{name}: {by_name[name]}")

            chk = work / "chk.aura"
            chk.write_text(f'(display (check-module-signature "{mod}"))\n', encoding="utf-8")
            done = subprocess.run(
                [str(AURA_BIN), "--preset", "dev", "--quiet", str(chk)],
                cwd=work,
                env=run_env,
                capture_output=True,
                text=True,
                timeout=wait_utils.scaled_timeout(120),
                check=False,
            )
            cblob = done.stdout + done.stderr
            self.assertIn("3/0/0", cblob)
            self.assertIn("#t", done.stdout)

            mod.write_text(
                "(define (mk x) x)\n(export mk)\n"
                "(define-type (Box a) (MkBox a))\n"
                "(define (box x) (MkBox x))\n(export box)\n"
                "(define (id x) x)\n(export id)\n",
                encoding="utf-8",
            )
            done = subprocess.run(
                [str(AURA_BIN), "--preset", "dev", "--quiet", str(chk)],
                cwd=work,
                env=run_env,
                capture_output=True,
                text=True,
                timeout=wait_utils.scaled_timeout(120),
                check=False,
            )
            cblob2 = done.stdout + done.stderr
            self.assertIn("MISMATCH 'mk'", cblob2)

        doc = (ROOT / "docs" / "diagnostics.md").read_text(encoding="utf-8")
        for needle in ("aura-type-format 2", "Cross-module signatures"):
            self.assertIn(needle, doc)

    def test_ownership_control_flow(self) -> None:
        """Issue #5946: loop/closure/interprocedural/leak/set! ownership checks."""

        def typecheck(name: str) -> subprocess.CompletedProcess[str]:
            return subprocess.run(
                [str(AURA_BIN), "--typecheck", str(CASES / name)],
                cwd=CASES,
                env=_env(),
                capture_output=True,
                text=True,
                timeout=wait_utils.scaled_timeout(120),
                check=False,
            )

        loop = typecheck("ownership_loop_move.aura")
        lblob = loop.stdout + loop.stderr
        self.assertEqual(loop.returncode, 1, lblob)
        self.assertIn("moved more than once across loop iterations", lblob)

        closure = typecheck("ownership_closure_moved.aura")
        cblob = closure.stdout + closure.stderr
        self.assertEqual(closure.returncode, 1, cblob)
        self.assertIn("use-after-move", cblob)

        via_fn = typecheck("ownership_move_via_fn.aura")
        vblob = via_fn.stdout + via_fn.stderr
        self.assertEqual(via_fn.returncode, 1, vblob)
        self.assertIn("use-after-move", vblob)

        leak = typecheck("ownership_leak.aura")
        kb = leak.stdout + leak.stderr
        self.assertEqual(leak.returncode, 1, kb)
        self.assertIn("leaked", kb)

        setm = typecheck("ownership_set_after_move.aura")
        sb = setm.stdout + setm.stderr
        self.assertEqual(setm.returncode, 1, sb)
        self.assertIn("cannot set!", sb)

        # Existing violations still report; legal ownership stays clean.
        for name in (
            "ownership_double_move.aura",
            "ownership_borrow_then_move.aura",
            "ownership_move_then_borrow.aura",
            "ownership_mutborrow_twice.aura",
            "ownership_use_after_move.aura",
        ):
            done = typecheck(name)
            self.assertEqual(done.returncode, 1, f"{name}: {done.stdout}{done.stderr}")
        legal = typecheck("ownership_legal.aura")
        self.assertEqual(legal.returncode, 0, legal.stdout + legal.stderr)
        self.assertIn("no errors", legal.stdout + legal.stderr)

        doc = (ROOT / "docs" / "diagnostics.md").read_text(encoding="utf-8")
        for needle in ("Ownership (Linear) control flow", "leaked-linear", "moved value cannot"):
            self.assertIn(needle, doc)

    def test_linear_drop_syntax_and_fiber_design(self) -> None:
        """Issue #5947: linear-drop release, m4 cleanup, fiber ownership design."""

        def typecheck(name: str) -> subprocess.CompletedProcess[str]:
            return subprocess.run(
                [str(AURA_BIN), "--typecheck", str(CASES / name)],
                cwd=CASES,
                env=_env(),
                capture_output=True,
                text=True,
                timeout=wait_utils.scaled_timeout(120),
                check=False,
            )

        ok = typecheck("linear_drop_ok.aura")
        self.assertEqual(ok.returncode, 0, ok.stdout + ok.stderr)
        self.assertIn("no errors", ok.stdout + ok.stderr)
        for name, needle in (
            ("linear_drop_twice.aura", "cannot drop"),
            ("linear_use_after_drop.aura", "use-after-move"),
            ("linear_drop_moved.aura", "cannot drop"),
        ):
            tc = typecheck(name)
            self.assertEqual(tc.returncode, 1, f"{name}: {tc.stdout}{tc.stderr}")
            self.assertIn(needle, tc.stdout + tc.stderr, f"{name}: {tc.stdout}{tc.stderr}")
            for face, args in EXEC_FACES:
                done = run_face(name, args)
                blob = done.stdout + done.stderr
                self.assertNotEqual(done.returncode, 0, f"{name} {face}: {blob}")
                self.assertIn("type error", blob, f"{name} {face}: {blob}")
                self.assertEqual(done.stdout, "", f"{name} {face}: {blob}")

        # Python list drop primitive unchanged on every face.
        for face, args in EXEC_FACES:
            done = run_face("list_drop_unchanged.aura", args)
            blob = done.stdout + done.stderr
            self.assertEqual(done.returncode, 0, f"{face}: {blob}")
            self.assertEqual(done.stdout, "(2 3)\n", f"{face}: {blob}")

        # m4 suite: no tautological catch-all assertions.
        m4 = (ROOT / "tests" / "suite" / "m4.aura").read_text(encoding="utf-8")
        self.assertNotIn("(catch (e) #t)", m4)
        self.assertIn("linear-drop", m4)
        suite_env = _env()
        suite_env["AURA_SANDBOX"] = "off"
        suite_env["AURA_PIPELINE_STRICT"] = "0"
        ran = subprocess.run(
            [str(AURA_BIN), "--load", str(ROOT / "tests" / "suite" / "m4.aura")],
            cwd=ROOT,
            env=suite_env,
            capture_output=True,
            text=True,
            timeout=wait_utils.scaled_timeout(120),
            check=False,
        )
        self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)

        design = ROOT / "docs" / "type-system-fiber-ownership.md"
        self.assertTrue(design.exists())
        dtext = design.read_text(encoding="utf-8")
        for needle in ("o11", "fiber:spawn", "Linear", "channel", "AURA_SANDBOX=off"):
            self.assertIn(needle, dtext)
        doc = (ROOT / "docs" / "diagnostics.md").read_text(encoding="utf-8")
        self.assertIn("(linear-drop x)", doc)

    def test_linear_no_cross_call_leak(self) -> None:
        """Issue #6061: local Linear state never leaks across calls/loops/recursion."""
        import tempfile

        pass_cases = {
            "repeat_call": (
                '(define (run) (let ((t (Linear "a"))) (display (move t)) (newline)))\n(run) (run) (run)\n',
                "a\na\na\n",
            ),
            "repeat_borrow": (
                "(define (run n)\n"
                "  (let ((t (Linear n)))\n"
                '    (let ((v (borrow t))) (display v) (display " "))\n'
                "    (display (move t)) (newline)))\n"
                "(run 1) (run 2)\n",
                "1 1\n2 2\n",
            ),
            "repeat_mut_borrow": (
                "(define (run n)\n"
                "  (let ((t (Linear n)))\n"
                '    (let ((v (mut-borrow t))) (display v) (display " "))\n'
                "    (display (move t)) (newline)))\n"
                "(run 1) (run 2)\n",
                "1 1\n2 2\n",
            ),
            "repeat_drop": (
                "(define (run)\n"
                '  (let ((t (Linear "a")))\n'
                "    (linear-drop t)\n"
                '    (display "dropped") (newline)))\n'
                "(run) (run)\n",
                "dropped\ndropped\n",
            ),
            "loop_let": (
                "(let loop ((i 0))\n"
                "  (if (< i 3)\n"
                "    (begin\n"
                '      (let ((t (Linear i))) (display (move t)) (display " "))\n'
                "      (loop (+ i 1)))\n"
                "    (newline)))\n",
                "0 1 2 \n",
            ),
            "recursion": (
                "(define (rec n)\n"
                "  (let ((t (Linear n)))\n"
                "    (if (> n 0)\n"
                "      (let ((sub (rec (- n 1)))) (+ sub (move t)))\n"
                "      (move t))))\n"
                "(display (rec 4)) (newline)\n",
                "10\n",
            ),
            "shadowing": (
                "(define (shadow)\n"
                "  (let ((t (Linear 10)))\n"
                "    (let ((inner (let ((t (Linear 20))) (move t))))\n"
                "      (+ inner (move t)))))\n"
                "(display (shadow)) (newline)\n",
                "30\n",
            ),
            "try_catch_recover": (
                '(define (bad) (let ((t (Linear "x"))) (move t) (move t)))\n'
                '(define (good) (let ((t (Linear "ok"))) (move t)))\n'
                '(display (try (bad) (catch (e) "caught"))) (display " ")\n'
                "(display (good)) (newline)\n",
                "caught ok\n",
            ),
            "same_fiber_loop": (
                "(define (run n) (let ((t (Linear n))) (move t)))\n"
                "(define res (fiber:join (fiber:spawn (lambda ()\n"
                "  (let loop ((i 0) (acc 0))\n"
                "    (if (< i 5) (loop (+ i 1) (+ acc (run i))) acc))))))\n"
                "(display res) (newline)\n",
                "10\n",
            ),
            "fresh_fiber": (
                '(define (run) (let ((t (Linear "a"))) (move t)))\n'
                "(define (in-fiber thunk) (fiber:join (fiber:spawn thunk)))\n"
                "(display (in-fiber (lambda () (run))))\n"
                "(display (in-fiber (lambda () (run))))\n"
                "(display (in-fiber (lambda () (run)))) (newline)\n",
                "aaa\n",
            ),
        }
        fail_cases = {
            "same_activation_double_move": ('(define (run) (let ((t (Linear "a"))) (move t) (move t)))\n(run)\n'),
            "same_activation_move_then_borrow": (
                '(define (run) (let ((t (Linear "a"))) (move t) (borrow t)))\n(run)\n'
            ),
            "same_activation_double_drop": (
                '(define (run) (let ((t (Linear "a"))) (linear-drop t) (linear-drop t)))\n(run)\n'
            ),
            "same_activation_drop_then_move": (
                '(define (run) (let ((t (Linear "a"))) (linear-drop t) (move t)))\n(run)\n'
            ),
        }

        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            for name, (src, expected) in pass_cases.items():
                path = work / f"{name}.aura"
                path.write_text(src, encoding="utf-8")
                for face, args in EXEC_FACES:
                    done = subprocess.run(
                        [str(AURA_BIN), *args, str(path)],
                        cwd=work,
                        env=_env(),
                        capture_output=True,
                        text=True,
                        timeout=wait_utils.scaled_timeout(120),
                        check=False,
                    )
                    blob = done.stdout + done.stderr
                    self.assertEqual(done.returncode, 0, f"{name} {face}: {blob}")
                    self.assertEqual(done.stdout, expected, f"{name} {face}: {blob}")
            for name, src in fail_cases.items():
                path = work / f"{name}.aura"
                path.write_text(src, encoding="utf-8")
                for face, args in EXEC_FACES:
                    done = subprocess.run(
                        [str(AURA_BIN), *args, str(path)],
                        cwd=work,
                        env=_env(),
                        capture_output=True,
                        text=True,
                        timeout=wait_utils.scaled_timeout(120),
                        check=False,
                    )
                    blob = done.stdout + done.stderr
                    self.assertNotEqual(done.returncode, 0, f"{name} {face}: {blob}")
                    self.assertIn("type error", blob, f"{name} {face}: {blob}")

    def test_linear_set_closure_param(self) -> None:
        """Issue #6062: set! Linear, closure captures, and params enforce ownership."""
        import tempfile

        fail_cases = {
            "set_double_move": ('(define slot #f)\n(set! slot (Linear "x"))\n(move slot)\n(move slot)\n'),
            "set_move_then_borrow": ('(define slot #f)\n(set! slot (Linear "x"))\n(move slot)\n(borrow slot)\n'),
            "set_move_then_drop": ('(define slot #f)\n(set! slot (Linear "x"))\n(move slot)\n(linear-drop slot)\n'),
            "closure_double_move": (
                '(define (make-consumer) (let ((t (Linear "secret"))) (lambda () (move t))))\n'
                "(define c (make-consumer))\n(c)\n(c)\n"
            ),
            "param_double_move_lit": ('(define (double-consume p) (move p) (move p))\n(double-consume (Linear "a"))\n'),
            "param_double_move_var": (
                '(define (double-consume p) (move p) (move p))\n(let ((t (Linear "a"))) (double-consume t))\n'
            ),
            "param_use_after_move": ('(define (uam p) (move p) p)\n(uam (Linear "a"))\n'),
            "param_double_drop": ('(define (dd p) (linear-drop p) (linear-drop p))\n(dd (Linear "a"))\n'),
        }
        pass_cases = {
            "set_rearm_legal": (
                "(define slot #f)\n"
                '(set! slot (Linear "x"))\n'
                '(display (move slot)) (display " ")\n'
                '(set! slot (Linear "y"))\n'
                "(display (move slot)) (newline)\n",
                "x y\n",
            ),
            "closure_factory_independent": (
                "(define (make-consumer v) (let ((t (Linear v))) (lambda () (move t))))\n"
                '(define c1 (make-consumer "a"))\n'
                '(define c2 (make-consumer "b"))\n'
                '(display (c1)) (display " ") (display (c2)) (newline)\n',
                "a b\n",
            ),
            "param_repeated_single_consume": (
                "(define (consume p) (move p))\n"
                '(display (consume (Linear "a"))) (display " ")\n'
                '(display (consume (Linear "b"))) (newline)\n',
                "a b\n",
            ),
            "catchable_6062": (
                "(define (double-consume p) (move p) (move p))\n"
                '(display (try (double-consume (Linear "a")) (catch (e) "caught"))) (newline)\n',
                "caught\n",
            ),
        }

        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            for name, src in fail_cases.items():
                path = work / f"{name}.aura"
                path.write_text(src, encoding="utf-8")
                for face, args in EXEC_FACES:
                    done = subprocess.run(
                        [str(AURA_BIN), *args, str(path)],
                        cwd=work,
                        env=_env(),
                        capture_output=True,
                        text=True,
                        timeout=wait_utils.scaled_timeout(120),
                        check=False,
                    )
                    blob = done.stdout + done.stderr
                    self.assertNotEqual(done.returncode, 0, f"{name} {face}: {blob}")
                    self.assertIn("type error", blob, f"{name} {face}: {blob}")
            for name, (src, expected) in pass_cases.items():
                path = work / f"{name}.aura"
                path.write_text(src, encoding="utf-8")
                for face, args in EXEC_FACES:
                    done = subprocess.run(
                        [str(AURA_BIN), *args, str(path)],
                        cwd=work,
                        env=_env(),
                        capture_output=True,
                        text=True,
                        timeout=wait_utils.scaled_timeout(120),
                        check=False,
                    )
                    blob = done.stdout + done.stderr
                    self.assertEqual(done.returncode, 0, f"{name} {face}: {blob}")
                    self.assertEqual(done.stdout, expected, f"{name} {face}: {blob}")


# ── Issue #5936: 93-case four-face corpus ─────────────────────────────
# 19 checked-in files + 74 generated snippets (the modulo keeps the file
# table and generated table disjoint).


def _generated_snippets() -> list[tuple[str, str]]:
    out: list[tuple[str, str]] = []
    types = ("Int", "String", "Bool", "Float", "Any")
    literals = (("42", "Int"), ('"s"', "String"), ("#t", "Bool"), ("1.5", "Float"))
    for li, (lit, _unused) in enumerate(literals):
        for ti, ty in enumerate(types):
            out.append((f"gen-check-{li}-{ti}", f"(display (check {lit} {ty}))\n"))
    for li, (lit, type_name) in enumerate(literals):
        out.append((f"gen-param-{li}", f"(define (f (: x {type_name})) x) (display (f {lit}))\n"))
        out.append(
            (
                f"gen-param-bad-{li}",
                f'(define (f (: x {type_name})) x) (display (f "zz"))\n',
            )
        )
        out.append((f"gen-cast-{li}", f"(display (cast {lit} {type_name}))\n"))
        out.append((f"gen-annot-{li}", f"(: x {type_name} {lit})\n"))
    out += [
        ("gen-cast-bad-int", '(display (cast "notint" Int))\n'),
        ("gen-cast-bad-float", '(display (cast "x" Float))\n'),
        ("gen-cast-numeric", '(display (cast "12" Int))\n'),
        ("gen-annot-numeric", '(: x Int "42")\n'),
        ("gen-add-bad", '(display (+ 1 "s"))\n'),
        ("gen-length-bad", "(display (string-length 42))\n"),
        ("gen-list-order", "(define n 0) (define (f) (set! n (+ n 1)) n) (display (list (f) (f)))\n"),
        ("gen-match-ok", "(display (match (list 1 2) ((list a b) (+ a b)) (else 0)))\n"),
        ("gen-match-len", "(display (match (list 1 2 3) ((list a b) 1) (else 2)))\n"),
        ("gen-match-adt", "(define-type (P) (A Int) (B Int)) (display (match (A 7) ((A x) x) (else 0)))\n"),
        ("gen-match-none", "(define-type (P) (A Int) (B Int)) (display (match (B 7) ((A x) x)))\n"),
        ("gen-match-else", "(define-type (P) (A Int) (B Int)) (display (match (B 7) ((A x) x) (else -1)))\n"),
        ("gen-linear-borrow", "(display (borrow (Linear 3)))\n"),
        ("gen-linear-mut", "(let ((x (Linear 4))) (display (mut-borrow x)))\n"),
        ("gen-linear-move", "(let ((x (Linear 5))) (display (move x)))\n"),
        ("gen-linear-use", "(let ((x (Linear 5))) (move x) (display (+ x 1)))\n"),
        ("gen-linear-double", "(let ((x (Linear 5))) (move x) (move x) 0)\n"),
        ("gen-linear-borrow-move", "(let ((x (Linear 5))) (let ((r (borrow x))) (move x)) 0)\n"),
        ("gen-linear-mut-twice", "(let ((x (Linear 5))) (mut-borrow x) (mut-borrow x) 0)\n"),
        ("gen-adt-field", '(define-type (P) (MkP Int)) (display (MkP "s"))\n'),
        ("gen-adt-field-ok", "(define-type (P) (MkP Int)) (display (match (MkP 3) ((MkP n) n)))\n"),
        ("gen-catch-linear", '(display (try (let ((x (Linear 6))) (move x) (move x) 0) (catch (e) "caught")))\n'),
        ("gen-check-bad-int", '(display (check "s" Int))\n'),
        ("gen-check-ok-string", '(display (check "s" String))\n'),
        ("gen-check-ok-int", "(display (check 42 Int))\n"),
        ("gen-try-check", '(display (try (check "s" Int) (catch (e) "caught")))\n'),
        ("gen-check-numeric-string", '(display (check "12" Int))\n'),
        ("gen-check-bool-string", "(display (check #t String))\n"),
        ("gen-check-float-int", "(display (check 2 Float))\n"),
        ("gen-cast-int-float", "(display (cast 2 Float))\n"),
        ("gen-param-float-int", "(define (f (: x Float)) x) (display (f 2))\n"),
        ("gen-param-int-float", "(define (f (: x Int)) x) (display (f 2.5))\n"),
        ("gen-match-empty", "(display (match (list) ((list a b) 1) (else 2)))\n"),
        ("gen-match-wild", "(display (match 9 ((A x) 0) (_ 3)))\n"),
        ("gen-linear-global", "(define g (Linear 8)) (move g) (display (borrow g))\n"),
        ("gen-linear-closure", "(define h (let ((x (Linear 9))) (move x) (lambda () x))) (display (h))\n"),
        ("gen-annot-bad", "(: x Int 1.5)\n"),
        ("gen-check-any", "(display (check (list 1) Any))\n"),
    ]
    return out


GENERATED = _generated_snippets()
assert len(GENERATED) >= 74, len(GENERATED)
