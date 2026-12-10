#!/usr/bin/env python3
"""Issue #5881: memory-aware build/link job defaults.

Pure-function coverage for tools/build/core.py plus a live probe when the
host exposes /proc/meminfo or a cgroup limit.
"""

from __future__ import annotations

import unittest

from tools.build.core import auto_jobs, memory_limit_gb


class AutoJobsTest(unittest.TestCase):
    def test_roomy_host_keeps_all_cores(self) -> None:
        self.assertEqual(auto_jobs(14, 43), 14)

    def test_15g_host_halves(self) -> None:
        self.assertEqual(auto_jobs(14, 15), 6)

    def test_8g_host(self) -> None:
        self.assertEqual(auto_jobs(8, 8), 3)

    def test_small_cgroup_floors_to_one(self) -> None:
        self.assertEqual(auto_jobs(32, 4), 1)

    def test_unknown_memory_keeps_cores(self) -> None:
        self.assertEqual(auto_jobs(4, 0), 4)

    def test_link_budget_is_three_gib(self) -> None:
        self.assertEqual(auto_jobs(14, 15, per_job_gb=3), 4)


class LiveProbeTest(unittest.TestCase):
    def test_probe_returns_nonzero_on_linux(self) -> None:
        mem_gb, source = memory_limit_gb()
        if mem_gb == 0:
            self.skipTest("no /proc/meminfo or cgroup limit on this host")
        self.assertGreater(mem_gb, 0)
        self.assertIn(source, ("meminfo", "cgroup"))
        self.assertGreaterEqual(auto_jobs(64, mem_gb), 1)


if __name__ == "__main__":
    unittest.main()
