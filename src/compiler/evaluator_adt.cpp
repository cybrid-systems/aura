// evaluator_adt.cpp — P1-q: ADT ctor registration + make_merr helper
// aura.compiler.evaluator module partition.

module;
#include "core/scale_constants.hh"

#include <cstring>

module aura.compiler.evaluator;

import std;
import aura.compiler.value;

namespace aura::compiler {

using types::EvalValue;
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

EvalValue Evaluator::make_merr(const std::string& k, const std::string& m) {
    // Issue #1397: merr construction interleaves 2x string_heap_ + 2x
    // pairs_ push_backs; the two-pair construction (mp / kp) must
    // see consistent indices across fiber:spawn workers.
    std::scoped_lock lock(alloc_storage_lock_);
    auto mi = string_heap_.mint(m);
    auto ki = string_heap_.mint(k);
    auto mp = make_pair(pairs_.size());
    pairs_.push_back({make_string(mi), EvalValue(0)});
    auto kp = make_pair(pairs_.size());
    pairs_.push_back({make_string(ki), mp});
    return kp;
}

void Evaluator::sync_workspace_adt_registry() {
    if (auto* svc = compiler_service_.load(std::memory_order_relaxed);
        workspace_adt_sync_fn_ && svc)
        workspace_adt_sync_fn_(svc);
}

void Evaluator::register_adt_ctor(const std::string& ctor_name, types::EvalValue tag_str,
                                  int field_count, std::vector<std::uint8_t> field_tags) {
    const auto slot = primitives_.slot_count();
    auto body = [this, tag_str, ctor_name,
                 tags = std::move(field_tags)](const auto& args) -> EvalValue {
        // Issue #5933: a define-type field is a typed slot. Check it at
        // construction (all faces share this primitive body). Float widens
        // an Int; every other tag mismatch is a TypeError value.
        const auto tag_name = [](std::uint8_t tag) -> const char* {
            switch (tag) {
                case 0:
                    return "Int";
                case 1:
                    return "String";
                case 2:
                    return "Bool";
                case 4:
                    return "Float";
                default:
                    return "Value";
            }
        };
        const auto value_tag = [](const EvalValue& v) -> std::uint8_t {
            if (is_int(v))
                return 0;
            if (is_string(v))
                return 1;
            if (is_bool(v))
                return 2;
            if (is_float(v))
                return 4;
            return 3;
        };
        const auto check_count = std::min(tags.size(), args.size());
        for (std::size_t i = 0; i < check_count; ++i) {
            const auto code = tags[i];
            if (code == ::aura::scale::kMaskFF || code == 3)
                continue;
            const auto actual = value_tag(args[i]);
            if (actual == code || (code == 4 && actual == 0))
                continue;
            std::string msg = std::string("runtime type mismatch: expected ") + tag_name(code) +
                              ", got " + tag_name(actual) + " (field " + std::to_string(i) +
                              " of " + ctor_name + ")";
            return make_typed_error(msg, aura::diag::ErrorKind::TypeError);
        }
        // Issue #1397: per-arg list construction (push_back loop + tail)
        // must be atomic so the resulting ADT instance has a stable
        // pair index across concurrent fiber:spawn workers.
        std::scoped_lock lock(alloc_storage_lock_);
        types::EvalValue rest = make_void();
        for (auto it = args.rbegin(); it != args.rend(); ++it) {
            auto pid = static_cast<std::uint64_t>(pairs_.size());
            pairs_.push_back({*it, rest});
            rest = make_pair(pid);
        }
        auto pid = static_cast<std::uint64_t>(pairs_.size());
        pairs_.push_back({tag_str, rest});
        return make_pair(pid);
    };
    adt_runtime_.register_dynamic_ctor(prim_registrar(), ctor_name, std::move(body), field_count,
                                       slot);
}

types::EvalValue Evaluator::make_adt_zero_arg_ctor(types::EvalValue tag_str) {
    // Issue #1397: zero-arg ADT ctor pairs_ push_back atomic for
    // stable pair index across fiber:spawn workers.
    std::scoped_lock lock(alloc_storage_lock_);
    types::EvalValue rest = make_void();
    auto cid = static_cast<std::uint64_t>(pairs_.size());
    pairs_.push_back({tag_str, rest});
    return make_pair(cid);
}

} // namespace aura::compiler
