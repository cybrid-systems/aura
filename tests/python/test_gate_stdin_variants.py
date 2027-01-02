#!/usr/bin/env python3
"""Stdin-shape matrix for gate/ci-smoke checks (#6377).

The wrapper must reproduce CI's readable-pipe and closed-socket stdin
shapes (Scheduler epoll stdin broadcast), not only /dev/null.
"""

from __future__ import annotations

import contextlib
import io
import sys
import tempfile
import textwrap
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))

from tools.build.core import STDIN_VARIANTS, run_with_stdin_variants  # noqa: E402

_CHILD = textwrap.dedent(
    """
    import os
    import stat
    import sys

    mode = os.fstat(0).st_mode
    if stat.S_ISSOCK(mode):
        assert os.read(0, 1) == b"x", "socket stdin should carry one byte"
        assert os.read(0, 1) == b"", "closed socket peer should yield EOF"
    elif stat.S_ISFIFO(mode):
        assert os.read(0, 1) == b"x", "readable pipe should carry one byte"
        os.set_blocking(0, False)
        try:
            more = os.read(0, 1)
        except BlockingIOError:
            more = None
        assert more is None, f"readable pipe writer must stay open, got {more!r}"
    elif stat.S_ISCHR(mode):
        assert os.read(0, 4) == b"", "devnull should read empty"
    else:
        raise SystemExit("unexpected stdin type")
    if "readable_pipe" in sys.argv:
        if stat.S_ISFIFO(mode):
            raise SystemExit(1)
    """
)


class StdinVariantRunnerTest(unittest.TestCase):
    def setUp(self) -> None:
        self._td = tempfile.TemporaryDirectory()
        self.addCleanup(self._td.cleanup)
        self.child = Path(self._td.name) / "child.py"
        self.child.write_text(_CHILD)

    def _run(self, *args: str, variants: tuple[str, ...] = STDIN_VARIANTS, timeout_s: float = 20) -> int:
        with contextlib.redirect_stdout(io.StringIO()):
            return run_with_stdin_variants(
                [sys.executable, str(self.child), *args],
                env={},
                timeout_s=timeout_s,
                variants=variants,
            )

    def test_all_variants_pass(self) -> None:
        self.assertEqual(self._run(), 0)

    def test_readable_pipe_only_failure_is_intercepted(self) -> None:
        self.assertEqual(STDIN_VARIANTS, ("devnull", "readable_pipe", "closed_socket"))
        self.assertEqual(self._run("readable_pipe", variants=("devnull",)), 0)
        self.assertEqual(self._run("readable_pipe", variants=("readable_pipe",)), 1)

    def test_nonzero_exit_propagates(self) -> None:
        with contextlib.redirect_stdout(io.StringIO()):
            rc = run_with_stdin_variants(
                [sys.executable, "-c", "raise SystemExit(7)"],
                env={},
                timeout_s=20,
                variants=("devnull",),
            )
        self.assertEqual(rc, 7)

    def test_unknown_variant_rejected(self) -> None:
        with contextlib.redirect_stdout(io.StringIO()):
            rc = run_with_stdin_variants(
                [sys.executable, "-c", "pass"],
                env={},
                timeout_s=20,
                variants=("bogus",),
            )
        self.assertEqual(rc, 2)

    def test_timeout_exits_after_deadline(self) -> None:
        with contextlib.redirect_stdout(io.StringIO()):
            rc = run_with_stdin_variants(
                [sys.executable, "-c", "import time; time.sleep(10)"],
                env={},
                timeout_s=0.2,
                variants=("devnull",),
            )
        self.assertEqual(rc, 124)


if __name__ == "__main__":
    unittest.main()
