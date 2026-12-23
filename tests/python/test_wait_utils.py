#!/usr/bin/env python3
"""Self-test for shared Python wait helpers (#6152)."""

from __future__ import annotations

import unittest

import wait_utils


class TestWaitUtils(unittest.TestCase):
    def test_scaled_timeout_default_preserves_int_and_float(self) -> None:
        self.assertEqual(wait_utils.scaled_timeout(7), 7)
        self.assertEqual(wait_utils.scaled_timeout(2.5), 2.5)

    def test_wait_until_immediate_and_timeout(self) -> None:
        self.assertTrue(wait_utils.wait_until(lambda: True, timeout=0.01))
        self.assertFalse(wait_utils.wait_until(lambda: False, timeout=0.01, interval=0.002))

    def test_wait_until_observes_late_condition(self) -> None:
        state = {"ready": False}

        def flip() -> None:
            state["ready"] = True

        import threading

        timer = threading.Timer(0.01, flip)
        timer.start()
        try:
            self.assertTrue(wait_utils.wait_until(lambda: state["ready"], timeout=1.0, interval=0.002))
        finally:
            timer.cancel()


if __name__ == "__main__":
    unittest.main()
