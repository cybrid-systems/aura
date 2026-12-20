"""Process checks for one face.

The case table is the runner contract. Issue numbers stay in the part
files, so this banner names no issue.
"""

from __future__ import annotations

import unittest

PROCESS_THEME = "jit-match"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 180
PARTS = (
    "jit_recursion",
    "jit_tail",
    "jit_let",
    "jit_compound",
    "jit_static_specialization",
    "jit_prim_value_5685",
    "jit_replay_5686",
    "jit_variadic_rest",
    "jit_native_list_5687",
    "jit_std_inline_5687",
    "jit_foldl_5724",
)
CASES = (
    (
        5173,
        "test_recursive_shapes_match_the_interpreter",
        "jit_recursion.TestIssue5173JitRecursion.test_recursive_shapes_match_the_interpreter",
    ),
    (
        5173,
        "test_l1_off_still_matches",
        "jit_recursion.TestIssue5173JitRecursion.test_l1_off_still_matches",
    ),
    (
        5174,
        "test_named_let_100000_matches_interpreter",
        "jit_tail.TestIssue5174JitTailLoop.test_named_let_100000_matches_interpreter",
    ),
    (
        5174,
        "test_deep_nontail_refuses",
        "jit_tail.TestIssue5174JitTailLoop.test_deep_nontail_refuses",
    ),
    (
        5174,
        "test_deep_mutual_refuses",
        "jit_tail.TestIssue5174JitTailLoop.test_deep_mutual_refuses",
    ),
    (
        5851,
        "test_tail_call_void_matches_interpreter",
        "jit_tail.TestIssue5174JitTailLoop.test_tail_call_void_matches_interpreter",
    ),
    (
        5175,
        "test_jit_values_match_interpreter",
        "jit_let.TestIssue5175JitLetBinding.test_jit_values_match_interpreter",
    ),
    (
        6013,
        "test_jit_string_pool_memory_is_bounded",
        "jit_let.TestIssue5175JitLetBinding.test_jit_string_pool_memory_is_bounded",
    ),
    (
        6109,
        "test_jit_string_trim_concurrent_gc_roots",
        "jit_let.TestIssue5175JitLetBinding.test_jit_string_trim_concurrent_gc_roots",
    ),
    (
        5176,
        "test_jit_display_matches_interpreter",
        "jit_compound.TestIssue5176JitCompoundDisplay.test_jit_display_matches_interpreter",
    ),
    (
        5176,
        "test_write_file_matches_interpreter",
        "jit_compound.TestIssue5176JitCompoundDisplay.test_write_file_matches_interpreter",
    ),
    (
        5568,
        "test_static_slots_specialize_and_match_interpreter",
        "jit_static_specialization.TestIssue5568StaticJitSpecialization.test_static_slots_specialize_and_match_interpreter",
    ),
    (
        5568,
        "test_force_generic_keeps_the_generic_body",
        "jit_static_specialization.TestIssue5568StaticJitSpecialization.test_force_generic_keeps_the_generic_body",
    ),
    (
        5568,
        "test_force_specialize_is_explicit_and_sound",
        "jit_static_specialization.TestIssue5568StaticJitSpecialization.test_force_specialize_is_explicit_and_sound",
    ),
    (
        5568,
        "test_forced_guard_deopt_returns_the_interpreter_value",
        "jit_static_specialization.TestIssue5568StaticJitSpecialization.test_forced_guard_deopt_returns_the_interpreter_value",
    ),
    (
        5685,
        "test_jit_does_not_replay_earlier_forms",
        "jit_prim_value_5685.TestIssue5685PrimValueNoReplay.test_jit_does_not_replay_earlier_forms",
    ),
    (
        5686,
        "test_refused_primitive_value_runs_ir_once",
        "jit_replay_5686.TestIssue5686NoReplayAfterLeaveNative.test_refused_primitive_value_runs_ir_once",
    ),
    (
        5717,
        "test_ffi_proc_value_vector_closure_and_no_replay",
        "jit_replay_5686.TestIssue5686NoReplayAfterLeaveNative.test_ffi_proc_value_vector_closure_and_no_replay",
    ),
    (
        5717,
        "test_ffi_hot_loop_jit_stays_native",
        "jit_replay_5686.TestIssue5686NoReplayAfterLeaveNative.test_ffi_hot_loop_jit_stays_native",
    ),
    (
        2578,
        "test_ir_and_jit_match_interpreter",
        "jit_variadic_rest.TestDottedRestBinding.test_ir_and_jit_match_interpreter",
    ),
    (
        5687,
        "test_jit_matches_interpreter",
        "jit_native_list_5687.TestJitListPrimitives.test_jit_matches_interpreter",
    ),
    (
        5687,
        "test_std_sort_compiles_and_matches",
        "jit_std_inline_5687.TestJitStdInlining.test_std_sort_compiles_and_matches",
    ),
    (
        5687,
        "test_std_sort_is_native",
        "jit_std_inline_5687.TestJitStdInlining.test_std_sort_is_native",
    ),
    (
        5724,
        "test_foldl_matches_interpreter",
        "jit_foldl_5724.TestJitNativeFoldl.test_foldl_matches_interpreter",
    ),
    (
        5724,
        "test_foldl_is_not_refused",
        "jit_foldl_5724.TestJitNativeFoldl.test_foldl_is_not_refused",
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
