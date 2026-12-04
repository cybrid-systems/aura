"""Issue #5662: full evo:trial leaves no steady-state live C++ heap."""

from __future__ import annotations

import unittest

PROCESS_THEME = "evo-trial-live-heap"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 900
PROCESS_GATE = "memory"  # Issue #5760: build.py gate runs this theme
PARTS = ("evo_trial_live_heap",)
CASES = (
    (
        5662,
        "structural counters stay bounded",
        "evo_trial_live_heap.EvoTrialLiveHeap.test_structural_counters_bounded",
    ),
    (
        5662,
        "steady-state heap growth is noise",
        "evo_trial_live_heap.EvoTrialLiveHeap.test_steady_state_heap_growth_is_noise",
    ),
)


def load_tests(loader, tests, pattern):
    import importlib

    suite = unittest.TestSuite()
    for _issue, _title, spec in CASES:
        bits = spec.split(".")
        mod = importlib.import_module(bits[0])
        suite.addTest(getattr(mod, bits[1])(bits[2]))
    return suite


if __name__ == "__main__":
    unittest.main()
