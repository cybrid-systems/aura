"""Issue #5410-#5412: M4 live-fork / hot-state / source-fidelity checks."""

from __future__ import annotations

import unittest

PROCESS_THEME = "m4-fork-state"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 300
PARTS = ("m4_snapshot_fork", "m4_hot_rebind", "m4_source_fidelity")
CASES = (
    (5410, "test_snapshot_contract", "m4_snapshot_fork.Fork.test_snapshot_contract"),
    (5410, "test_overlay_is_the_fork_api", "m4_snapshot_fork.Fork.test_overlay_is_the_fork_api"),
    (5411, "test_rebind_preserves_state", "m4_hot_rebind.HotState.test_rebind_preserves_state"),
    (
        5412,
        "test_untouched_comments_and_layout_survive",
        "m4_source_fidelity.SourceFidelity.test_untouched_comments_and_layout_survive",
    ),
    (
        5438,
        "test_second_rebind_after_a_line_count_change",
        "m4_source_fidelity.RebindSourcePatchTests.test_second_rebind_after_a_line_count_change",
    ),
    (
        5438,
        "test_body_ending_in_a_line_comment_reads_back",
        "m4_source_fidelity.RebindSourcePatchTests.test_body_ending_in_a_line_comment_reads_back",
    ),
)


def load_tests(loader, tests, pattern):
    import importlib
    import sys

    suite = unittest.TestSuite()
    for _issue, _title, spec in CASES:
        bits = spec.split(".")
        if len(bits) == 3:
            mod = importlib.import_module(bits[0])
            suite.addTest(getattr(mod, bits[1])(bits[2]))
        else:
            suite.addTest(getattr(sys.modules[__name__], bits[0])(bits[1]))
    return suite


if __name__ == "__main__":
    unittest.main()
