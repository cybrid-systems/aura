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
        timeout=120,
        check=False,
    )


class TypeMatrix(unittest.TestCase):
    def test_5933_typed_boundaries(self) -> None:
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

    def test_5933_legal_casts_agree(self) -> None:
        """Issue #5933: legal casts produce one result on every face."""
        expected = "12\n1\n1.5\n2\n3\n"
        for face, args in EXEC_FACES:
            done = run_face("cast_legal.aura", args)
            blob = done.stdout + done.stderr
            self.assertEqual(done.returncode, 0, f"cast_legal {face}: {blob}")
            self.assertEqual(done.stdout, expected, f"cast_legal {face}: {blob}")

    def test_5934_match_fallthrough(self) -> None:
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

    def test_5935_runtime_ownership(self) -> None:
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
