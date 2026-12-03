// evaluator_primitives_control.cpp — P0 step 29: while primitive
// aura.compiler.evaluator module partition; registered via evaluator_primitives_registry.cpp.
//
// Issue #2571 (language note — while + define):
//   Expression form: (while cond body) re-evaluates cond/body each iteration
//   (tree-walker special form). Closure form: (while (lambda () cond)
//   (lambda () body)) is the EDSL / first-class primitive.
//
//   (define x 0) inside the body is NOT a fresh per-iteration lexical
//   like Python/JS for-loop vars. It binds (or reassigns an existing
//   cell) in the enclosing env. Preferred AI-native pattern (outer-define
//   + set! x 0 each outer iter) for nested loops:
//
//     (define z 0)
//     (define x 0)
//     (while (< z n)
//       (begin
//         (set! x 0)            ; re-init each outer iter
//         (while (< x m) …)
//         (set! z (+ z 1))))
//
//   Avoid relying on inner (define x 0) as "loop init" — agents often
//   copy that from other languages; see education warning on the
//   special-form path and tests/compiler/test_while_define_oneshot.cpp.

module;

#include "runtime_shared.h"
#include "value_tags.h"

module aura.compiler.evaluator;

import std;
import aura.compiler.value;

namespace aura::compiler::primitives_detail {

using EvalValue = types::EvalValue;
using PrimRegistrar = std::function_ref<void(std::string, PrimFn)>;

// Issue #918 Phase 1: explicit using-declarations (no `using namespace`).
using types::as_bool;
using types::as_cell_id;
using types::as_closure_id;
using types::as_float;
using types::as_hash_idx;
using types::as_int;
using types::as_pair_idx;
using types::as_primitive_slot;
using types::as_string_idx;
using types::as_vector_idx;
using types::EvalValue;
using types::is_bool;
using types::is_cell;
using types::is_closure;
using types::is_error;
using types::is_float;
using types::is_hash;
using types::is_int;
using types::is_pair;
using types::is_primitive;
using types::is_string;
using types::is_vector;
using types::is_void;
using types::make_bool;
using types::make_cell;
using types::make_closure;
using types::make_error;
using types::make_float;
using types::make_hash;
using types::make_int;
using types::make_pair;
using types::make_primitive;
using types::make_string;
using types::make_vector;
using types::make_void;

void register_control_primitives(PrimRegistrar add, Evaluator& ev) {

    // Issue #4466: (while pred b1 b2 ...) applies every body closure
    // each iteration. One body closure stays the stdlib shape.
    add("while", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.size() < 2 || !types::is_closure(a[0]) || !types::is_closure(a[1]))
            return make_void();
        // Issue #5731: (while pred b1 b2 ...) applies every later closure as
        // a body form. A non-closure argument — the shape a misplaced paren
        // produces, e.g. (while pred (lambda () ...) (length out)) — was
        // evaluated once by the call and then silently ignored here, so the
        // loop ran and the enclosing form returned the pre-loop value.
        // Reject it instead of running a silently wrong program.
        for (std::size_t bi = 2; bi < a.size(); ++bi) {
            if (!types::is_closure(a[bi])) {
                return make_primitive_error(ev.string_heap_, ev.error_values_,
                                            "while: argument " + std::to_string(bi + 1) +
                                                " is not a body closure",
                                            ev.primitive_error_counter_ptr());
            }
        }
        auto pred_cid = types::as_closure_id(a[0]);
        for (;;) {
            auto pred_result = ev.apply_closure(pred_cid, {});
            // Issue #4690: nullopt is a failed apply. The diagnostic is
            // parked for the caller. Breaking would iterate, and the next
            // apply_closure would clear it — the loop then accepts again
            // with an empty stderr.
            if (!pred_result)
                return make_void();
            auto& val = *pred_result;
            // Issue #4619: an error value as the test is not a truth value.
            // Treating it as true ran the loop forever; it propagates the
            // way an IfExpr test does (Issue #4493).
            if (types::is_error(val))
                return val;
            // Issue #4491: same truthiness as if/cond (only #f stops).
            bool cont = ::aura::compiler::types::raw_is_truthy(val.val);
            if (!cont)
                break;
            for (std::size_t i = 1; i < a.size(); ++i) {
                if (!types::is_closure(a[i]))
                    continue;
                auto body_result = ev.apply_closure(types::as_closure_id(a[i]), {});
                // Issue #4690: a failed body is not "this form returned
                // nothing". Stop. Do not run a later body or the next test.
                if (!body_result)
                    return make_void();
                // Issue #4619: an error value in a body form leaves the loop
                // the way begin lets an error leave (#2570) — it is not a
                // value the loop may drop.
                if (types::is_error(*body_result))
                    return *body_result;
            }
        }
        return make_void();
    });
}

} // namespace aura::compiler::primitives_detail
