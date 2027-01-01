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
    "jit_prim_value",
    "jit_replay",
    "jit_variadic_rest",
    "jit_native_list",
    "jit_std_inline",
    "jit_foldl",
)
CASES = (
    (
        5173,
        "test_recursive_shapes_match_the_interpreter",
        "jit_recursion.TestJitRecursion.test_recursive_shapes_match_the_interpreter",
    ),
    (
        5173,
        "test_l1_off_still_matches",
        "jit_recursion.TestJitRecursion.test_l1_off_still_matches",
    ),
    (
        5174,
        "test_named_let_100000_matches_interpreter",
        "jit_tail.TestJitTailLoop.test_named_let_100000_matches_interpreter",
    ),
    (
        5174,
        "test_deep_nontail_refuses",
        "jit_tail.TestJitTailLoop.test_deep_nontail_refuses",
    ),
    (
        5174,
        "test_deep_mutual_refuses",
        "jit_tail.TestJitTailLoop.test_deep_mutual_refuses",
    ),
    (
        5851,
        "test_tail_call_void_matches_interpreter",
        "jit_tail.TestJitTailLoop.test_tail_call_void_matches_interpreter",
    ),
    (
        5175,
        "test_jit_values_match_interpreter",
        "jit_let.TestJitLetBinding.test_jit_values_match_interpreter",
    ),
    (
        6013,
        "test_jit_string_pool_memory_is_bounded",
        "jit_let.TestJitLetBinding.test_jit_string_pool_memory_is_bounded",
    ),
    (
        6109,
        "test_jit_string_trim_concurrent_gc_roots",
        "jit_let.TestJitLetBinding.test_jit_string_trim_concurrent_gc_roots",
    ),
    (
        5176,
        "test_jit_display_matches_interpreter",
        "jit_compound.TestJitCompoundDisplay.test_jit_display_matches_interpreter",
    ),
    (
        5176,
        "test_write_file_matches_interpreter",
        "jit_compound.TestJitCompoundDisplay.test_write_file_matches_interpreter",
    ),
    (
        5568,
        "test_static_slots_specialize_and_match_interpreter",
        "jit_static_specialization.TestStaticJitSpecialization.test_static_slots_specialize_and_match_interpreter",
    ),
    (
        5568,
        "test_force_generic_keeps_the_generic_body",
        "jit_static_specialization.TestStaticJitSpecialization.test_force_generic_keeps_the_generic_body",
    ),
    (
        5568,
        "test_force_specialize_is_explicit_and_sound",
        "jit_static_specialization.TestStaticJitSpecialization.test_force_specialize_is_explicit_and_sound",
    ),
    (
        5568,
        "test_forced_guard_deopt_returns_the_interpreter_value",
        "jit_static_specialization.TestStaticJitSpecialization.test_forced_guard_deopt_returns_the_interpreter_value",
    ),
    (
        5685,
        "test_jit_does_not_replay_earlier_forms",
        "jit_prim_value.TestPrimValueNoReplay.test_jit_does_not_replay_earlier_forms",
    ),
    (
        5686,
        "test_refused_primitive_value_runs_ir_once",
        "jit_replay.TestNoReplayAfterLeaveNative.test_refused_primitive_value_runs_ir_once",
    ),
    (
        5717,
        "test_ffi_proc_value_vector_closure_and_no_replay",
        "jit_replay.TestNoReplayAfterLeaveNative.test_ffi_proc_value_vector_closure_and_no_replay",
    ),
    (
        5717,
        "test_ffi_hot_loop_jit_stays_native",
        "jit_replay.TestNoReplayAfterLeaveNative.test_ffi_hot_loop_jit_stays_native",
    ),
    (
        2578,
        "test_ir_and_jit_match_interpreter",
        "jit_variadic_rest.TestDottedRestBinding.test_ir_and_jit_match_interpreter",
    ),
    (
        5687,
        "test_jit_matches_interpreter",
        "jit_native_list.TestJitListPrimitives.test_jit_matches_interpreter",
    ),
    (
        5687,
        "test_std_sort_compiles_and_matches",
        "jit_std_inline.TestJitStdInlining.test_std_sort_compiles_and_matches",
    ),
    (
        5687,
        "test_std_sort_is_native",
        "jit_std_inline.TestJitStdInlining.test_std_sort_is_native",
    ),
    (
        6369,
        "test_diamond_require_preserves_mutable_state",
        "jit_std_inline.TestJitStdInlining.test_diamond_require_preserves_mutable_state",
    ),
    (
        6369,
        "test_diamond_require_relative_subdir_path",
        "jit_std_inline.TestJitStdInlining.test_diamond_require_relative_subdir_path",
    ),
    (
        5724,
        "test_foldl_matches_interpreter",
        "jit_foldl.TestJitNativeFoldl.test_foldl_matches_interpreter",
    ),
    (
        5724,
        "test_foldl_is_not_refused",
        "jit_foldl.TestJitNativeFoldl.test_foldl_is_not_refused",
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
