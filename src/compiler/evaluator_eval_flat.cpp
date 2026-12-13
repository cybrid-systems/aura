// evaluator_eval_flat.cpp — P1-b: apply_closure, eval_flat, macro expansion
// aura.compiler.evaluator module partition.

module;
#include "compiler/locked_string_heap.hh" // Issue #4543
#include <malloc.h>                       // Issue #5733: malloc_trim after a freeing sweep
#include <ctime>                          // Issue #5732: CPU time for the pause budget
#include <cerrno>
#include <new>
#include <utility>
#include <poll.h>                   // Issue #5791: 20 ms sleep that can sit inside a park
#include <sys/wait.h>               // Issue #5791: WNOHANG reap between park slices
#include <unistd.h>                 // Issue #5791: read() between poll slices
#include "compiler/tw_plain_park.h" // Issue #5791: certify the plain segment across the wait
#include "../../include/aura_ext.h" // Issue #5702: AURA_EXT_BLOCKING

#include "runtime_shared.h"
#include "core/atomic_fence_port.h"
#include "observability_metrics.h"
#include "core/heap_budget.hh"         // Issue #5742: small-machine heap budget
#include "reflect/hygiene_validate.hh" // Issue #1611: MutationReflectHealth
#include "core/transparent_string_hash.hh" // C++20 heterogeneous-lookup hash for std::unordered_map<std::string, V>
#include "compiler/value_tags.h"       // Issue #2259: pure tag hot path + metrics
#include "core/cpp26_contract_stats.h" // Issue #2259: AURA_HOT_RECORD on apply_closure
#include "serve/fiber.h"               // Issue #2650: aura_eval_c_stack_depth_slot (fiber-local)
#include "compiler/eval_budget.h"      // Issue #5042: REPL proposal budget
#include "compiler/mutation_hold_budget.h" // Issue #3693: reject_enabled gate for eval_flat poll
#include "typed_mutation_audit.h"          // Issue #3066: pin composite/batch join mid
#include "core/capability_model.hh"        // Issue #3132: check_macro_self_evo
#include "security_capabilities.h"       // Issue #3652: kEffectMacroSelfEvo (allow-arm MSE mirror)
#include "core/security_event.hh"        // Issue #3652: allow-arm MSE mirror (#3542 face)
#include "core/security_event_wal.hh"    // Issue #3652: macro-mutate-needs-macro-self-evo
#include "core/sandbox.hh"               // Issue #3132: is_sandbox_active
#include "core/moving_densify_health.hh" // Issue #3421: g_last_objects_moved
#include "core/lifetime_consistency_proof.hh" // Issue #3421: last_lifetime_consistency_would_allow
#include "core/address_bits.hh"               // Issue #4936: address bits and moving slots
#include "core/densify_consistency_report.h"  // Issue #4125: densify_in_flight_for (eval-keyed)
#include "compiler/mark_all_owner_clear.hh"   // Issue #4360: snapshot restore clears IR owners
#include "compiler/user_arity.hh"             // Issue #4467: call-site procedure arity
#include "compiler/define_source.hh"          // Issue #5438: canonical define source
#include "compiler/type_feedback.h"           // Issue #4568: tree-walker lattices
#include "compiler/env_frame_arena.hh"        // Issue #5057: catchable arena exhaustion
#include "compiler/cct_probe.hh"              // Issue #5122: live calling-context samples
#include "compiler/ir_inflight_roots.hh"      // Issue #4617: IR in-flight roots for the TW sweep

#include "core/gc_pause_trace.hh"     // Issue #5713: runtime STW pause trace
#include "codec_inflight_roots.hh"    // Issue #5294: defer marks during a codec decode
#include "core/ownership.hh"          // #4936 immortal<T>
#include "compiler/aot_host_abi.h"    // Issue #5561: host-slot dispatch
#include "compiler/aura_jit_bridge.h" // Issue #5561: probe / stable id
#include "compiler/hash_meta.h"       // #5307: same FNV probe as hash-ref


#include "core/runtime_config.hh"
module aura.compiler.evaluator;

import std;
import aura.core.ast;
import aura.core.arena; // Issue #3210: TemporaryMovingLivePtrCanary
import aura.core.type;
import aura.core.lifetime_pin; // Issue #2363: GeneralObjectPin adopt on intermediate create
import aura.compiler.value;
import aura.compiler.type_checker;
import aura.compiler.coercion_map;
import aura.compiler.evaluator_pure;
import aura.compiler.macro_expansion;
import aura.diag;
import aura.parser.parser;
import aura.compiler.soa_view;

// Issue #5699: tagged aura_ext call. Defined in ffi_primitives_impl.cpp.
extern "C" int aura_ext_invoke(void* fn, const std::int64_t* args, std::size_t nargs, int mode,
                               std::int64_t* out, char* err, std::size_t err_cap);
// Issue #5702: BLOCKING aura_ext call on the offload pool (ffi_primitives_impl.cpp).
extern "C" int aura_ext_invoke_blocking(void* fn, const std::int64_t* args, std::size_t nargs,
                                        std::int64_t* out, char* err, std::size_t err_cap);
extern "C" int aura_fiber_cancel_take_current() noexcept;

// Issue #4747: bodies inside an IR drain on other threads (see the definition
// in runtime_ssot.cpp). Their IR frame set is published only through the
// thread-local ir_inflight provider stack, which this thread cannot read.
extern "C" int aura_ir_active_drains_total() noexcept;
// Issue #4768: the process-wide skip probe for the control-arm knob.
extern "C" void aura_gc_reclaim_off_note_tw_skip() noexcept;
// Issue #4915: 0 outside a fiber body (src/serve/fiber.cpp).
extern "C" std::uint64_t aura_fiber_current_id();
extern "C" int aura_scheduler_fibers_pinned() noexcept;
// #5064: CLI thread-backend bodies do not set g_current_fiber.
extern "C" int aura_fiber_body_active() noexcept;
// Issue #4768: publish the closure-id cursor at the stand-down check (see
// aura_gc_sweep_publish_closure_hi).
extern "C" void aura_gc_sweep_publish_closure_hi(std::uint64_t v) noexcept;
// Issue #4768: the sweep gate + body-liveness counter (runtime_ssot.cpp).
extern "C" bool aura_gc_sweep_try_begin() noexcept;
extern "C" void aura_gc_sweep_end() noexcept;
extern "C" int aura_fiber_bodies_running_other() noexcept;
// Issue #4758: spawner has created (or is creating) a CLI thread body that
// has not reached aura_fiber_body_enter yet. Sweeps stand down for it.
extern "C" int aura_fiber_spawn_starting() noexcept;
extern "C" int aura_fiber_bodies_uncertified_other() noexcept; // #5761
extern "C" void aura_fiber_body_walk_certify(int on) noexcept; // #5761
// Issue #5274: park half of the body counter + the sweep fence a parked
// walker resumes under (runtime_ssot.cpp; tw_plain_park.h).
extern "C" int aura_fiber_body_park() noexcept;
extern "C" void aura_fiber_body_unpark() noexcept;
extern "C" void aura_gc_sweep_wait_parked_walker() noexcept;
// Issue #5729: the process-global pending-reclaim request. A sweep that stands
// down because a sibling body/walker is not certifiable leaves this set; the
// next walker that finds itself alone retries without allocation pressure.
extern "C" void aura_gc_note_pending_reclaim() noexcept;
extern "C" bool aura_gc_pending_reclaim() noexcept;
extern "C" void aura_gc_clear_pending_reclaim() noexcept;
// Issue #4078: production expand deny must not eval the require import form.
extern "C" int aura_hygiene_expand_deny_blocks_eval(void) noexcept;
extern "C" const char* aura_macro_hygiene_last_limit_reason_string(void) noexcept;

namespace aura::compiler {

using aura::compiler::macro_exp::inner_expand_production_limit_deny;
using aura::compiler::macro_exp::stamp_rest_param_hygiene;

namespace primitives_detail {

    void bump_prim_error_unified_total() noexcept {
        if (auto* qev = Evaluator::get_query_evaluator()) {
            if (auto* m = static_cast<CompilerMetrics*>(qev->compiler_metrics()))
                m->prim_error_unified_total.fetch_add(1, std::memory_order_relaxed);
        }
    }

} // namespace primitives_detail

using macro_exp::clone_macro_body;
using macro_exp::expand_inner_macros;
using macro_exp::g_macro_clone_last_reject_reason;
using macro_exp::g_macro_self_evo_denied_total;
using macro_exp::kHygieneLimitReasonMacroIntroduced;
using macro_exp::MacroExpansionDef;
using macro_exp::note_hygiene_last_limit_reason;

static std::unordered_map<std::string, MacroExpansionDef, aura::core::TransparentStringHash,
                          std::equal_to<>>
as_expansion_registry(
    const std::unordered_map<std::string, MacroDef, aura::core::TransparentStringHash,
                             std::equal_to<>>& macros) {
    std::unordered_map<std::string, MacroExpansionDef, aura::core::TransparentStringHash,
                       std::equal_to<>>
        out;
    out.reserve(macros.size());
    for (const auto& [name, md] : macros) {
        out.emplace(name, MacroExpansionDef{md.params, md.dotted, md.flat, md.pool, md.body_id});
    }
    return out;
}

using aura::compiler::pure::is_truthy;

// Issue #4649: truncate_to is not the only undo for a child slot BELOW
// the clone floor. truncate_to(clone_ckpt) drops the tail; a slot the
// CALLER owns (below the floor) that the expand rewrote keeps an id
// from the dropped tail — a dead id in the caller's tree. The expand
// rolls its own edges back, but the caller-owned slot is restored
// here: the entry root goes back into its slot.
// Called BEFORE the truncate: the slot still holds a live id from the
// tail the truncate drops, not yet a dead one.
static void restore_caller_slot_before_truncate(aura::ast::FlatAST& flat,
                                                aura::ast::NodeId entry_root, std::size_t floor) {
    using aura::ast::NodeId;
    if (entry_root == aura::ast::NULL_NODE || entry_root >= flat.size())
        return;
    if (static_cast<std::size_t>(entry_root) >= floor)
        return; // the entry root goes with the dropped tail
    const auto pid = flat.parent_of(entry_root);
    if (pid == aura::ast::NULL_NODE || pid >= flat.size())
        return;
    auto pv = flat.get(pid);
    std::vector<NodeId> kids(pv.children.begin(), pv.children.end());
    for (std::uint32_t ci = 0; ci < kids.size(); ++ci) {
        if (kids[ci] == entry_root)
            return; // the caller slot still holds the entry root
        if (kids[ci] != aura::ast::NULL_NODE && static_cast<std::size_t>(kids[ci]) >= floor) {
            // The expand spliced over the caller's slot with a node
            // from the tail the truncate drops — put the entry root
            // back (the caller's edge survives the deny).
            flat.set_child(pid, ci, entry_root);
            flat.restore_parent_link(entry_root, pid);
            return;
        }
    }
}

using types::EvalValue;
// Issue #918 Phase 1: explicit using-declarations (no `using namespace`).
using types::as_bool;
using types::as_cell_id;
using types::as_closure_id;
using types::as_float;
using types::as_hash_idx;
using types::as_int;
using types::as_keyword_idx;
using types::as_pair_idx;
using types::as_primitive_slot;
using types::as_string_idx;
using types::as_symbol_idx;
using types::as_vector_idx;
using types::EvalValue;
using types::is_bool;
using types::is_cell;
using types::is_closure;
using types::is_error;
using types::is_float;
using types::is_hash;
using types::is_int;
using types::is_keyword;
using types::is_pair;
using types::is_primitive;
using types::is_string;
using types::is_symbol;
using types::is_vector;
using types::is_void;
using types::make_bool;
using types::make_cell;
using types::make_closure;
using types::make_error;
using types::make_float;
using types::make_hash;
using types::make_int;
using types::make_int_or_promote;
using types::make_keyword;
using types::make_pair;
using types::make_primitive;
using types::make_string;
using types::make_vector;
using types::make_void;
// Issue #918: use aura::diag:: prefix
using aura::diag::Diagnostic;
using aura::diag::ErrorKind;

static std::string closest_match(std::string_view name, std::span<const std::string> candidates,
                                 std::size_t max_dist = 3) {
    return aura::compiler::pure::closest_match_pure(name, candidates, max_dist);
}

// Issue #4916: the file a node of `flat` came from (0 = entry program).
// Only called on error paths: a short locked scan of the module table.
static std::uint32_t diag_fid_4916(const aura::ast::FlatAST* flat) {
    return aura::diag::source_file_for_flat(flat);
}

// Issue #4796: names that exist only as std/json defines (not engine
// primitives). Without (require "std/json") they are unbound; point the
// caller at the builtin or the module instead of an unrelated
// edit-distance neighbour.
static std::string_view stdlib_only_unbound_hint(std::string_view name) {
    if (name == "json-stringify" || name == "json-value")
        return "did you mean the builtin 'json-encode'? (or (require \"std/json\" all:) for "
               "json-stringify / json-value)";
    // Issue #4836: R7RS define-syntax / syntax-rules are not implemented and
    // lib/std/INDEX.aura used to advertise syntax-rules. Point at the macro
    // forms that do exist instead of leaving a bare unbound variable.
    if (name == "define-syntax" || name == "syntax-rules")
        return "not supported: use (define-hygienic-macro (name args...) body) for a hygienic "
               "macro or (defmacro (name args...) body) for a legacy one (see lib/std/INDEX.aura)";
    if (name == "json-escape" || name == "json-arr-items" || name == "json-obj-items")
        return "defined in std/json: add (require \"std/json\" all:)";
    // Issue #4801: channels live under the channel: prefix. Names from other
    // Schemes / Go / Racket otherwise get an unrelated edit-distance
    // neighbour (or none), so point at the real primitive.
    if (name == "make-channel" || name == "channel-create" || name == "channel:make" ||
        name == "channel:new" || name == "make-chan" || name == "chan" || name == "channel")
        return "did you mean 'channel:create'? ((channel:create N) makes a channel with buffer N; "
               "see channel:send / channel:recv / channel:try-recv / channel:close)";
    if (name == "channel-send" || name == "channel-put" || name == "channel-put!" ||
        name == "channel:put" || name == "send!")
        return "did you mean 'channel:send'?";
    if (name == "channel-recv" || name == "channel-receive" || name == "channel-get" ||
        name == "channel:receive" || name == "channel:get")
        return "did you mean 'channel:recv'? (non-blocking: channel:try-recv)";
    if (name == "channel-close" || name == "close-channel" || name == "channel-close!")
        return "did you mean 'channel:close'?";
    // Issue #4909: common Scheme names Aura spells differently.
    if (name == "memq" || name == "memv")
        return "did you mean 'member'? (Aura's member compares with equal?; memq/memv are not "
               "provided)";
    if (name == "assq" || name == "assv")
        return "did you mean 'assoc'? (Aura's assoc compares with equal?; assq/assv are not "
               "provided)";
    return {};
}

#define EVAL_CACHE_RETURN(expr)                                                                    \
    do {                                                                                           \
        auto _er_ = (expr);                                                                        \
        if (_er_) {                                                                                \
            f->set_cached_value(current_id, _er_->val);                                            \
        }                                                                                          \
        return _er_;                                                                               \
    } while (0)

#define EVAL_CACHE_RETURN_VAL(expr)                                                                \
    do {                                                                                           \
        auto _ev_ = (expr);                                                                        \
        f->set_cached_value(current_id, _ev_.val);                                                 \
        return _ev_;                                                                               \
    } while (0)

// Issue #3693: production hold-budget consume on the holder thread
// during eval_flat / lockless mutate bodies. Soft/Off: peek-only.
// After consume, callers must not keep writing — return the Diagnostic.
// Issue #4032: expand to the #3988 host/native poll edge — honor
// is_force_safepoint_requested + cancel + urgent inbody the same way
// JIT Jump / IR opcode stride / native dispatch do (via
// aura_jit_poll_hold_budget_safepoint → Fiber::check_gc_safepoint() →
// force_release_hold_budget_inbody). Soft/Off: helper returns 0.
// Issue #3988 / #4032: fiber.h nests the poll ABI in aura::serve;
// keep the global extern "C" the same way ir_executor / jit_runtime do.
extern "C" int aura_jit_poll_hold_budget_safepoint() noexcept;

[[nodiscard]] static std::optional<Diagnostic> eval_flat_hold_budget_safepoint_poll() noexcept {
    // Shared #3988 ABI (force-safepoint / cancel / urgent). Soft/Off: 0.
    if (aura_jit_poll_hold_budget_safepoint() != 0) {
        return Diagnostic{ErrorKind::InternalError, "hold-budget-cancel: outermost force-released"};
    }
    return std::nullopt;
}

#define EVAL_FLAT_HOLD_BUDGET_POLL()                                                               \
    do {                                                                                           \
        /* Issue #5042: a REPL proposal arms a step budget and an interrupt flag. */               \
        if (aura::compiler::eval_budget::consume_or_interrupted()) {                               \
            return std::unexpected(Diagnostic{                                                     \
                ErrorKind::InternalError,                                                          \
                aura::compiler::eval_budget::g_interrupt.load(std::memory_order_relaxed)           \
                    ? "eval-budget: interrupted"                                                   \
                    : "eval-budget: fuel exhausted"});                                             \
        }                                                                                          \
        if (aura::serve::g_current_fiber != nullptr ||                                             \
            aura::compiler::mutation_hold_cancel_targets_tls()) {                                  \
            if (auto _hb3693 = eval_flat_hold_budget_safepoint_poll())                             \
                return std::unexpected(*_hb3693);                                                  \
        }                                                                                          \
    } while (0)

// Issue #739: acquire fence before epoch load so invalidate_function's
// release bump is visible to fibers executing stolen closure work.
std::uint64_t Evaluator::current_bridge_epoch() const noexcept {
    aura::util::thread_fence(std::memory_order_acquire);
    if (compiler_metrics_) {
        auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
        m->closure_epoch_fence_enforced_total.fetch_add(1, std::memory_order_relaxed);
    }
    if (bridge_epoch_fn_ && compiler_service_) {
        return bridge_epoch_fn_(compiler_service_);
    }
    return 0;
}

static void record_epoch_stale_steal_caught(CompilerMetrics* m) {
    if (!m)
        return;
    m->epoch_stale_steal_caught.fetch_add(1, std::memory_order_relaxed);
    m->linear_violation_prevented_epoch_total.fetch_add(1, std::memory_order_relaxed);
}

// Issue #1655: file-local single-source-of-truth predicate for the
// "is this closure epoch-or-env stale?" check that gates the
// closure_epoch_mismatch_fallback metric. Mirrors the logic of
// Evaluator::closure_is_epoch_or_env_stale but lives next to both call
// sites (closure_needs_safe_fallback + the inline race-window path in
// apply_closure) so the predicate is co-located with the metric it
// guards. Excludes linear-only stale by design — that path bumps
// linear_ownership_violation_prevented instead (Issue #1478 / #1626 /
// #1660 invariant: epoch-vs-env-vs-linear metrics stay cleanly split).
//
// Issue #1485 C1 originally had closure_needs_safe_fallback track
// `bool epoch_or_env_stale` inline + a late
// `ev.closure_is_epoch_or_env_stale(cl)` invariant check. The inline
// race-window path in apply_closure (#1485 C1, #1558, #1632) inlined
// the same bridge/env checks but accidentally bumped
// closure_epoch_mismatch_fallback UNCONDITIONALLY — any future
// broadening of the race-window predicate (e.g. adding a linear arm)
// would silently inflate the metric. Extracting this helper makes the
// gate the single source of truth and prevents future drift.
static bool closure_is_epoch_stale(const Evaluator& ev, const Closure& cl) noexcept {
    if (ev.is_bridge_stale(cl.bridge_epoch, ev.current_bridge_epoch()))
        return true;
    if (cl.env_id != NULL_ENV_ID &&
        (ev.is_env_frame_invalid(cl.env_id) || ev.is_env_frame_stale(cl.env_id)))
        return true;
    return false;
}

// Issue #681 / #1287 / #1491 / #1632 / #1660: pre-call epoch/version
// enforcement for live closures held across mutate:rebind /
// invalidate_function. Dual-path apply_closure (map + bridge) MUST treat
// bridge_epoch / EnvFrame version (defuse) mismatch as mandatory safe
// fallback (no dangling flat*/pool* use after mutation).
//
// #1655: closure_is_epoch_stale (defined above) is the single source of
// truth for the closure_epoch_mismatch_fallback gate. Replaces the
// previous inline `bool epoch_or_env_stale` tracking + late
// `ev.closure_is_epoch_or_env_stale(cl)` invariant check (#1660
// redundant after #1655 extraction — the new helper is the canonical
// predicate).
static bool closure_needs_safe_fallback(const Evaluator& ev, const Closure& cl,
                                        CompilerMetrics* m) {
    bool stale = false;
    const auto cur_epoch = ev.current_bridge_epoch();
    // Bridge half — #1365 strict is_bridge_stale.
    if (ev.is_bridge_stale(cl.bridge_epoch, cur_epoch)) {
        stale = true;
        if (m) {
            m->compiler_closure_epoch_mismatch_hits.fetch_add(1, std::memory_order_relaxed);
            m->closure_bridge_epoch_safety_enforced.fetch_add(1, std::memory_order_relaxed);
            record_epoch_stale_steal_caught(m);
            // Issue #1509: concurrent steal/mutate race surface.
            m->closure_race_caught_count_total.fetch_add(1, std::memory_order_relaxed);
            // Issue #1525: multi-fiber mutate↔eval race counter.
            m->multifiber_mutate_races_detected_total.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (cl.env_id != NULL_ENV_ID) {
        // EnvFrame SoA half — version_ / invalid (parent_id_ walk uses same frames).
        // Issue #1890: distinguish invalid_id / INVALID_VERSION vs version-stale
        // so metrics and fallbacks do not conflate OOB/truncated with refreshable stale.
        const bool invalid_id = ev.is_env_frame_invalid_id(cl.env_id);
        const bool terminal_invalid = !invalid_id && ev.is_env_frame_invalid(cl.env_id);
        const bool version_stale =
            !invalid_id && !terminal_invalid && ev.is_env_frame_stale(cl.env_id);
        if (invalid_id || terminal_invalid || version_stale) {
            stale = true;
            if (m) {
                m->compiler_closure_epoch_mismatch_hits.fetch_add(1, std::memory_order_relaxed);
                m->compiler_closure_envframe_stale_total.fetch_add(1, std::memory_order_relaxed);
                m->closure_bridge_epoch_safety_enforced.fetch_add(1, std::memory_order_relaxed);
                m->envframe_invalid_vs_stale_distinguished_total.fetch_add(
                    1, std::memory_order_relaxed);
                // Issue #1916 AC: dangling EnvFrame prevented at apply gate.
                // invalid_id / terminal_invalid are hard dangling; version_stale
                // is also treated as prevented-use-of-stale-env (safe fallback).
                m->dangling_env_prevented.fetch_add(1, std::memory_order_relaxed);
                m->dangling_env_prevented_apply.fetch_add(1, std::memory_order_relaxed);
            }
        }
        // Issue #1478 / #1626 / #1660 / #1916: linear post-mutate third arm
        // (distinct metric from epoch/env — linear-stale-total).
        if (!ev.linear_post_mutate_enforce(cl.env_id)) {
            stale = true;
            if (m) {
                m->linear_ownership_violation_prevented.fetch_add(1, std::memory_order_relaxed);
                m->linear_ownership_safe_fallback_total.fetch_add(1, std::memory_order_relaxed);
                m->compiler_closure_epoch_mismatch_hits.fetch_add(1, std::memory_order_relaxed);
                m->closure_bridge_epoch_safety_enforced.fetch_add(1, std::memory_order_relaxed);
                m->dangling_env_prevented.fetch_add(1, std::memory_order_relaxed);
                m->dangling_env_prevented_apply.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    if (stale) {
        ev.bump_compiler_root_stale_closure_detected();
        // Issue #1509: every apply_closure that observes a stale closure.
        if (m)
            m->closure_stale_apply_count_total.fetch_add(1, std::memory_order_relaxed);
        // Issue #1485 C1: top-level "we caught a stale closure before
        // dispatch" signal. Distinct from closure_stale_apply_count_total
        // (which counts every stale observation, including nested helper
        // calls); this one is bumped at apply_closure entry AFTER the
        // helper returns true, marking "this entry was stale".
        ev.bump_stale_closure_prevented();
        // Issue #1632 AC3: live_closure_stale_prevented on apply path
        // (parity with JIT walk / invalidate active-closure metrics).
        ev.bump_compiler_live_closure_stale_prevented();
        // Issue #1485 C1 / #1632 / #1655 / #1660: lifetime count of
        // safe-fallback paths after bridge_epoch / EnvFrame version_
        // mismatch. Gate on the single-source-of-truth predicate
        // (#1655) so linear-only stale fallbacks don't bleed into
        // the epoch-mismatch metric.
        // Issue #1655: gate on closure_is_epoch_stale (helper above) —
        // single source of truth for the metric. Replaces the previous
        // inline boolean tracking (a false init + three assignments
        // across the bridge / env / late-invariant branches) and the
        // now-redundant late Evaluator unified-helper invariant check
        // from the prior #1660 mandate.
        if (closure_is_epoch_stale(ev, cl))
            ev.bump_closure_epoch_mismatch_fallback();
    }
    return stale;
}

// Issue #3421: production apply_closure hard-refuses densify-stale closures.
// #2569 restamp is not a remap — it does not rewrite EnvFrame / capture
// cells via last_object_remap_, and must not eval_flat a densify-old
// flat*/pool*. Soft / Off never take this refuse (production gate).
// Issue #3848: do NOT early-return on g_last_objects_moved==0 — zero-move
// publishes (vacuous Phase-5, LCP-blocked sticky recovery, pin-guard
// soft-gate) leave densify-old tombstones in last_object_remap_; skipping
// refuse → UAF if MustDeopt / safe-fallback / FFI arms eval densify-old
// flat*/pool*. Order: production → window_would_allow_mutate → (empty
// remap + window green fast-path) → LCP → resolve_object_remap(flat|pool).
// Issue #3849: happy-path (bridge-epoch green) must consult the same
// helper before eval_flat — MustDeopt / safe_fallback / race arms alone
// left the green path ungated.
// Issue #3469: last_object_remap_ folds previous-window keys, so
// resolve_object_remap(A) still hits after A→B then B→C. This helper
// predicate is unchanged (resolve hit ⇒ refuse).
inline constexpr int kApplyClosureDensifyHardRefuseIssue = 3421;

// Issue #4006: TLS seq sampled on last full window consult. Happy path
// (local_seq == published_seq && quiet && remap empty) skips the five
// process-wide window atomics and the remap walk. Seq mismatch (Moving
// publish / test inject) reconsults window + LCP + remap. Soft never
// reaches this — production gate is the caller's first load.
struct ApplyDensifySeqTls {
    std::uint64_t sampled_seq = ~std::uint64_t{0};
    bool window_green = false;
    bool quiet = false; // green && !moved at sample
};

static ApplyDensifySeqTls& apply_densify_seq_tls() noexcept {
    thread_local ApplyDensifySeqTls t{};
    return t;
}

enum class DensifySeqSkip : std::int8_t { Miss = 0, Allow = 1, Refuse = 2 };

static DensifySeqSkip densify_refuse_seq_skip(ast::ASTArena* ar) noexcept {
    const auto pub =
        aura::core::moving_densify_health::g_last_window_seq.load(std::memory_order_relaxed);
    auto& t = apply_densify_seq_tls();
    if (t.sampled_seq != pub)
        return DensifySeqSkip::Miss;
    if (!t.window_green)
        return DensifySeqSkip::Refuse;
    if (t.quiet && (!ar || ar->object_remap_size() == 0))
        return DensifySeqSkip::Allow;
    return DensifySeqSkip::Miss;
}

static void densify_refuse_seq_note(bool window_green, bool quiet) noexcept {
    auto& t = apply_densify_seq_tls();
    t.sampled_seq =
        aura::core::moving_densify_health::g_last_window_seq.load(std::memory_order_relaxed);
    t.window_green = window_green;
    t.quiet = quiet;
}

static bool production_apply_closure_densify_hard_refuse(ast::ASTArena* arena, const Closure& cl,
                                                         const void* eval_id) noexcept {
    if (!aura::compiler::typed_audit::production_defaults_active())
        return false;
    // Issue #4125: an outermost densify in flight (Phase-5 Moving arm /
    // sticky-recovery arm, #3894/#3955) must refuse apply and JIT native
    // dispatch on the SAME Evaluator. Post-relocate the #3210 canary
    // inventory mutex is released (release_workspace_then_drain_after_densify_)
    // before the post-moving stale scan / RootRemap / remap pairing, so a
    // peer fiber entering here notes densify-old stack copies and can miss
    // the late canary drain. Steal is BoundarySafe-blocked (#4033); an
    // already-running peer apply / native dispatch was not. Eval-keyed slot
    // probe (#3894) reusing THIS refuse face (#3421/#3948) — no new query
    // key, no second model. Sits before the #4006 seq-skip: in-flight has
    // no published seq and must refuse even when the last consult noted
    // green+quiet. Soft/Off never reaches this probe (gate above).
    if (aura::core::densify_consistency::densify_in_flight_for(eval_id))
        return true;
    ast::ASTArena* ar = arena ? arena : cl.owner_arena;
    // Issue #4006: seq-match quiet skip — no extra window atomics / remap walk.
    switch (densify_refuse_seq_skip(ar)) {
        case DensifySeqSkip::Allow:
            return false;
        case DensifySeqSkip::Refuse:
            return true;
        case DensifySeqSkip::Miss:
            break;
    }
    aura::core::moving_densify_health::g_apply_densify_window_consult_total.fetch_add(
        1, std::memory_order_relaxed);
    // Issue #3648: apply must also consult the densify window gate — the
    // same predicate as Phase-5 / #2682. LCP stamp points are outermost
    // densify SUCCESS and steal-complete, so an incomplete window
    // (untracked kept) can leave a still-green LCP, and an untracked stale
    // flat* misses last_object_remap_ — neither #3421 half-guard (LCP red,
    // remap key) fires. Refuse on the window itself; green windows fall
    // through to the #3421 checks unchanged.
    // Issue #3848: window consult runs even when last publish had
    // objects_moved==0 (tombstones may still be present).
    // Issue #4928: a red window published by a relocation REFUSED before it
    // moved anything (window_relocate_refused_clean) is no stale-ref
    // evidence — fall through to the LCP + remap tombstone checks instead of
    // refusing every apply until the next green window.
    if (!aura::core::moving_densify_health::window_would_allow_mutate(
            aura::core::moving_densify_health::g_last_had_moving_densify.load(
                std::memory_order_relaxed) != 0,
            aura::core::moving_densify_health::g_last_pin_contract_held.load(
                std::memory_order_relaxed) != 0,
            aura::core::moving_densify_health::g_last_moving_incomplete_remap.load(
                std::memory_order_relaxed) != 0,
            aura::core::moving_densify_health::g_last_untracked_kept.load(
                std::memory_order_relaxed),
            aura::core::moving_densify_health::g_last_root_remap_fail_total.load(
                std::memory_order_relaxed)) &&
        !aura::core::moving_densify_health::window_relocate_refused_clean() &&
        !aura::ast::moving_incomplete_remap_sticky_densify_off()) {
        densify_refuse_seq_note(/*window_green=*/false, /*quiet=*/false);
        return true;
    }
    // Issue #3848 optional fast-path: window green + empty remap table +
    // NOT a densify-old publish → no densify-old tombstone to refuse on.
    // A densify-old publish (#3421 soak / #3602 AC-b / #3634 AC2:
    // moved>0, helper read) skips this and reaches the LCP gate below
    // even with an empty remap table.
    if (ar && ar->object_remap_size() == 0 &&
        !aura::core::moving_densify_health::last_publish_moved_objects()) {
        densify_refuse_seq_note(/*window_green=*/true, /*quiet=*/true);
        return false;
    }
    densify_refuse_seq_note(/*window_green=*/true, /*quiet=*/false);
    // Issue #3634: per-eval first (#3617 slots), process-wide fallback.
    // A foreign evaluator's Reject poisons the process-wide bit; an
    // evaluator with a slot of its own consults its own last-window
    // verdict instead. No slot keeps today's semantics (process-wide read
    // — still fail-closed for evaluators that never stamped).
    const bool lcp_ok =
        aura::core::lifetime_consistency_proof::last_lifetime_consistency_proof_present_for(eval_id)
            ? aura::core::lifetime_consistency_proof::last_lifetime_consistency_would_allow_for(
                  eval_id)
            : aura::core::lifetime_consistency_proof::last_lifetime_consistency_would_allow();
    if (!lcp_ok)
        return true;
    if (!ar)
        return false;
    if (cl.flat && ar->resolve_object_remap(static_cast<void*>(cl.flat)))
        return true;
    if (cl.pool && ar->resolve_object_remap(static_cast<void*>(cl.pool)))
        return true;
    return false;
}

// Issue #4928: see primitives_detail.h. Thread-local so a fiber's refuse is
// only read by the callback caller on the same thread.
namespace {
    thread_local bool t_apply_densify_refused = false;
}
extern "C" void aura_clear_apply_densify_refuse() noexcept {
    t_apply_densify_refused = false;
}
extern "C" bool aura_take_apply_densify_refuse() noexcept {
    const bool r = t_apply_densify_refused;
    t_apply_densify_refused = false;
    return r;
}

static void note_apply_closure_densify_hard_refuse(CompilerMetrics* metrics,
                                                   Evaluator& ev) noexcept {
    t_apply_densify_refused = true;
    if (metrics)
        metrics->closure_stale_returns.fetch_add(1, std::memory_order_relaxed);
    ev.bump_compiler_root_dangling_prevented();
}

// Issue #3948: native dispatch consults the same refuse helper as
// apply_closure (no second densify model; not keyed on JIT table epoch).
// Empty Closure: window + LCP still fire; remap of null flat/pool is a
// no-op (native has no TW cl.flat). Production gate is the helper's
// first load — Soft/Off returns 0 with no window/remap.
extern "C" int aura_production_densify_stale_refuse(void* eval_id) noexcept {
    Closure cl{};
    return production_apply_closure_densify_hard_refuse(nullptr, cl, eval_id) ? 1 : 0;
}

// Issue #3946: C ABI for the #3210 / #3857 temp-canary inventory so JIT
// native (non-module TU) can hold Moving while mid-call. Soft / !Moving:
// note_temporary_moving_live_ptr is one atomic load.
extern "C" void aura_note_temporary_moving_live_ptr(void* p) noexcept {
    aura::ast::note_temporary_moving_live_ptr(p);
}
extern "C" void aura_unnote_temporary_moving_live_ptr(void* p) noexcept {
    aura::ast::unnote_temporary_moving_live_ptr(p);
}

// Issue #3688: Production/Full apply_closure / eval_flat of workspace
// Apply/Call must refuse when IR/JIT typed-entry would refuse at the
// same depth (persist-reject / mid-boundary Reject / would_allow==0).
// Soft/Off: production_hard_face_active is false — no commit_readiness
// load on the apply hot path. query:* / engine:metrics at depth==0 stay
// on the existing #3568 quiet allow (helper, not a second proof model).
inline constexpr int kEvalFlatCommitReadinessIssue = 3688;

static bool production_eval_flat_commit_readiness_refuse(CompilerMetrics* metrics) noexcept {
    if (!aura::compiler::typed_audit::production_hard_face_active())
        return false;
    if (aura::compiler::typed_audit::ir_typed_entry_commit_readiness_ok())
        return false;
    if (metrics)
        metrics->linear_post_mutate_force_rollback_total.fetch_add(1, std::memory_order_relaxed);
    return true;
}

static EvalResult eval_flat_commit_readiness_refused() {
    return std::unexpected(Diagnostic{ErrorKind::TypeError, "commit-readiness-refused"});
}

// Issue #3602: the FFI return path shares the #3421 predicate. The TW/IR
// arms hard-refuse densify-stale closures; this arm marshaled + called
// native without consulting last_object_remap_. Opaque args resolve through
// opaque_heap_ slots (rewritten by #3057 windows), so a resolve hit means
// the live value is a densify-OLD address that escaped slot rewrite (EXEMPT
// alias, observed-only, pre-rewrite copy). fn_ptr: a remap hit means the
// pointer aliases an arena object that moved - native libc addrs are never
// remap keys, so no false positive. Same shape as #3421/#3848: production
// → window → empty-remap fast-path → LCP → remap (no objects_moved==0
// disarm). Counters reused via the shared note helper (closure_stale_returns
// + compiler_root_dangling). No remap inside ffi_marshal_args_pure - it
// stays pure (#3602 non-goal). Marshalled is a template parameter:
// FFIMarshalled is reachable-but-not namable through the module import
// (non-exported in evaluator_pure.ixx).
template <typename Marshalled>
static bool production_ffi_apply_densify_hard_refuse(ast::ASTArena* arena, const void* fn_ptr,
                                                     std::span<const int> arg_types,
                                                     const Marshalled& marshalled,
                                                     const void* eval_id) noexcept {
    if (!aura::compiler::typed_audit::production_defaults_active())
        return false;
    // Issue #4304: same first probe as the closure arm (#4125), before
    // seq-skip. Phase-5 holds in-flight through publish, so a warm Allow
    // TLS must not enter native on the previous green window.
    if (aura::core::densify_consistency::densify_in_flight_for(eval_id))
        return true;
    // Issue #4006: same seq-match skip as the closure arm.
    switch (densify_refuse_seq_skip(arena)) {
        case DensifySeqSkip::Allow:
            return false;
        case DensifySeqSkip::Refuse:
            return true;
        case DensifySeqSkip::Miss:
            break;
    }
    aura::core::moving_densify_health::g_apply_densify_window_consult_total.fetch_add(
        1, std::memory_order_relaxed);
    // Issue #3648: same window-gate consult as the #3421 closure arm —
    // the FFI return path must refuse an incomplete window too (untracked
    // opaque args are exactly the escapes the remap table cannot name).
    // Issue #3848: no objects_moved==0 early return (tombstones may remain).
    if (!aura::core::moving_densify_health::window_would_allow_mutate(
            aura::core::moving_densify_health::g_last_had_moving_densify.load(
                std::memory_order_relaxed) != 0,
            aura::core::moving_densify_health::g_last_pin_contract_held.load(
                std::memory_order_relaxed) != 0,
            aura::core::moving_densify_health::g_last_moving_incomplete_remap.load(
                std::memory_order_relaxed) != 0,
            aura::core::moving_densify_health::g_last_untracked_kept.load(
                std::memory_order_relaxed),
            aura::core::moving_densify_health::g_last_root_remap_fail_total.load(
                std::memory_order_relaxed)) &&
        !aura::core::moving_densify_health::window_relocate_refused_clean() &&
        !aura::ast::moving_incomplete_remap_sticky_densify_off()) {
        densify_refuse_seq_note(/*window_green=*/false, /*quiet=*/false);
        return true;
    }
    // Issue #3848 optional fast-path: window green + empty remap + NOT a
    // densify-old publish (#3602 AC-b / #3634 AC2: moved>0, helper read
    // skips this and reaches the LCP gate below even when empty) → no
    // refuse.
    if (arena && arena->object_remap_size() == 0 &&
        !aura::core::moving_densify_health::last_publish_moved_objects()) {
        densify_refuse_seq_note(/*window_green=*/true, /*quiet=*/true);
        return false;
    }
    densify_refuse_seq_note(/*window_green=*/true, /*quiet=*/false);
    // Issue #3634: per-eval first (#3617 slots), process-wide fallback —
    // same shape as the #3421 closure arm above.
    const bool lcp_ok =
        aura::core::lifetime_consistency_proof::last_lifetime_consistency_proof_present_for(eval_id)
            ? aura::core::lifetime_consistency_proof::last_lifetime_consistency_would_allow_for(
                  eval_id)
            : aura::core::lifetime_consistency_proof::last_lifetime_consistency_would_allow();
    if (!lcp_ok)
        return true;
    if (arena && fn_ptr && arena->resolve_object_remap(const_cast<void*>(fn_ptr)))
        return true;
    const auto n =
        arg_types.size() < marshalled.i_vals.size() ? arg_types.size() : marshalled.i_vals.size();
    for (std::size_t i = 0; i < n; ++i) {
        // Issue #3678: every pointer-class register joins the refuse — not
        // only the Opaque arm. The Int arm (default / unknown codes) passes
        // raw values through, so a JIT / escaped native addr stashed as an
        // int rides into the call unchecked. Float is numeric truncation and
        // String's i_val points at the string's own malloc'd buffer (zero-copy,
        // #4555) or the marshal SSO slot — neither can name an arena address.
        if (arg_types[i] == 2 || arg_types[i] == 3)
            continue; // Float (numeric) / String (heap std::string bytes or SSO slot)
        auto live = aura::core::pointer_from_address_bits<void*>(
            static_cast<std::uintptr_t>(static_cast<std::intptr_t>(marshalled.i_vals[i])));
        if (live && arena && arena->resolve_object_remap(live))
            return true;
    }
    return false;
}

// Issue #5561: a reloaded host slot. The noted arity is what the .so was
// frozen with; a mismatch falls through so the interpreter still reports
// the arity error. A stale or missing slot falls through too, which is the
// post-rebind path. Does not bump the func-table epoch.
static std::optional<EvalValue> try_aot_host_slot(void* ev, const char* name,
                                                  std::span<const EvalValue> args) {
    if (name == nullptr || name[0] == '\0' || args.size() > 64 || !aura_host_any_arity_noted())
        return std::nullopt;
    if (aura_jit_is_deopt_pending(name) != 0)
        return std::nullopt;
    std::uint32_t fid = aura_lookup_stable_func_id_for_eval(ev, name);
    if (fid == 0)
        fid = aura_lookup_stable_func_id(name);
    if (fid == 0 || aura_aot_slot_is_stale(static_cast<std::int64_t>(fid)) != 0)
        return std::nullopt;
    const int arity = aura_host_arity(fid);
    if (arity < 0 || static_cast<std::size_t>(arity) != args.size())
        return std::nullopt;
    const auto ptr = aura_aot_probe_fn_ptr(static_cast<std::int64_t>(fid));
    if (ptr == 0)
        return std::nullopt;
    std::int64_t words[64];
    for (std::size_t i = 0; i < args.size(); ++i)
        words[i] = args[i].val;
    aura_host_bind_eval(ev);
    const auto native = reinterpret_cast<std::int64_t (*)(std::int64_t*, std::uint32_t)>(ptr);
    const std::int64_t result = native(words, static_cast<std::uint32_t>(args.size()));
    aura_host_unbind_eval();
    aura_host_note_dispatch();
    return EvalValue(result);
}

// Issue #1511: dual-check gate for every closure_bridge_ dispatch.
// Covers (1) local-map stale recovery and (2) local-miss IR bridge.
// When provenance is available (local Closure copy), enforces the same
// bridge_epoch + EnvFrame version_ contract as the tree-walker path.
// On stale: re-stamp EnvFrame version_ (so materialize won't walk a
// poisoned frame), bump metrics, then still invoke the bridge as the
// recovery path (IR re-dispatch / re-parse) — never eval dangling
// flat*/pool* via the stale local Closure.
static std::optional<EvalValue>
invoke_closure_bridge_checked(Evaluator& ev, Evaluator::ClosureBridgeFn& bridge, ClosureId cid,
                              std::span<const EvalValue> args, CompilerMetrics* metrics,
                              const Closure* provenance) {
    if (!bridge)
        return std::nullopt;
    if (metrics)
        metrics->closure_bridge_calls.fetch_add(1, std::memory_order_relaxed);

    bool stale = false;
    if (provenance) {
        // Issue #1511 / #1626: forced dual-check + linear arm —
        // same contract as closure_needs_safe_fallback.
        if (Evaluator::is_bridge_stale(provenance->bridge_epoch, ev.current_bridge_epoch()))
            stale = true;
        if (provenance->env_id != NULL_ENV_ID) {
            if (ev.is_env_frame_invalid(provenance->env_id) ||
                ev.is_env_frame_stale(provenance->env_id)) {
                stale = true;
                if (metrics)
                    metrics->compiler_closure_envframe_stale_total.fetch_add(
                        1, std::memory_order_relaxed);
            }
            // #1626: linear third arm at bridge entry (parity with map path).
            if (!ev.linear_post_mutate_enforce(provenance->env_id)) {
                stale = true;
                if (metrics)
                    metrics->linear_ownership_violation_prevented.fetch_add(
                        1, std::memory_order_relaxed);
            }
        }
    }

    if (stale) {
        if (metrics) {
            metrics->closure_bridge_fallback_stale_total.fetch_add(1, std::memory_order_relaxed);
            metrics->compiler_closure_epoch_mismatch_hits.fetch_add(1, std::memory_order_relaxed);
        }
        // EnvFrame re-stamp under the dual-check contract so a subsequent
        // materialize on a recovered path does not walk a pre-mutation frame.
        if (provenance && provenance->env_id != NULL_ENV_ID &&
            ev.is_valid_env_id(provenance->env_id)) {
            ev.refresh_stale_frame_in_walk(provenance->env_id, "closure_bridge");
        }
    }

    auto result = bridge(cid, args);

    if (stale && metrics) {
        // Safe recovery completed (bridge returned a value or nullopt —
        // either way we did not eval the stale local Closure body).
        // Only the #1511 bridge-specific counters here — the local-map
        // path already bumps compiler_closure_safe_fallbacks before
        // entering this helper (avoid double-count).
        metrics->closure_bridge_safe_fallbacks_total.fetch_add(1, std::memory_order_relaxed);
    }
    return result;
}

// Issue #3021: apply/use-site lifetime protocol. Freed/tombstone →
// reject (same skip as scan_skip_freed). Soft extra cost is one
// lifetime_version load — no Guard, no live-closure walk.
bool Evaluator::closure_apply_use_site_ok(const Closure& cl) noexcept {
    if (cl.lifetime_valid_for_views())
        return true;
    g_closure_apply_use_site_reject_total.fetch_add(1, std::memory_order_relaxed);
    return false;
}

// Issue #3832: epoch-local TLS cache of last-N Closure copies for the
// apply_closure happy path. Multi-fiber high-rate apply skips the
// process-wide closures_mtx_ shared_lock on hit. Invalidated when
// closures_apply_epoch_ bumps (unique-write / erase); a densify publish
// re-stamps the resident slot's window_seq instead of dropping it
// (#4169 seq-stable hits survive). Tombstone + densify-stale refuse
// still run on the copied Closure.
inline constexpr int kApplyClosureTlsCacheIssue = 3832;
// Issue #4169: a TLS slot survives a densify g_last_window_seq bump
// (re-stamp, no drop) — the closures-shard shared_lock is taken only on
// a genuine content miss (epoch mismatch / empty slot), so Moving
// publishes under densify windows no longer amplify multi-fiber apply
// with a shard shared_lock + densify refuse-consult storm.
inline constexpr int kApplyClosureTlsSeqSurviveIssue = 4169;
inline constexpr std::size_t kApplyClosureTlsCacheSlots = 8;

struct ApplyClosureTlsSlot {
    std::uint64_t instance_id = 0;
    ClosureId cid = 0;
    std::uint64_t apply_epoch = 0;
    std::uint64_t densify_window_seq = 0;
    Closure cl{};
    bool occupied = false;
};

struct ApplyClosureTlsCache {
    ApplyClosureTlsSlot slots[kApplyClosureTlsCacheSlots]{};
    std::size_t clock = 0;
};

static ApplyClosureTlsCache& apply_closure_tls_cache() noexcept {
    thread_local ApplyClosureTlsCache cache{};
    return cache;
}

static std::uint64_t densify_window_seq_relaxed() noexcept {
    return aura::core::moving_densify_health::g_last_window_seq.load(std::memory_order_relaxed);
}

// Returns true on usable cache hit (cl_out filled). tombstoned_out set when
// a matching slot fails use-site OK (treated as refuse; slot dropped).
// Issue #4169: a densify window_seq bump no longer drops the slot. The
// epoch owns content validity (every shard-map unique-write / erase bumps
// closures_apply_epoch_), the #4066/#4124 bind_temporary_moving_live_ptr
// step below rewrites densify-old flat/pool through last_object_remap_ on
// the copied Closure hit or miss, and the #3421/#4006 refuse consult still
// runs downstream on cl_copy. Exact g_last_window_seq slot keying turned
// every Moving publish under densify windows into a TLS flush →
// closures-shard shared_lock miss storm on hot ClosureIds (multi-fiber
// apply amplification). Flush TLS only: re-stamp the surviving slot to the
// published seq ("seq-stable hits survive"); no new scheduler, no second
// densify model.
// Issue #5520: apply_closure used to bump three SoA counters and one TLS-hit
// counter per callback. All four are process-wide RMWs, so every worker
// bounced the same cache lines. Batch them on this thread and publish in
// one shot (threshold below + the #5066 flush at the outermost eval exit).
namespace {
    struct ApplyMeter5520 {
        Evaluator* ev = nullptr;
        std::uint32_t soa = 0;
        std::uint32_t hits = 0;
    };
    thread_local ApplyMeter5520 tls_apply_meter_5520;

    void flush_apply_meter_5520() noexcept {
        auto& t = tls_apply_meter_5520;
        if (t.hits != 0 && t.ev != nullptr)
            t.ev->note_apply_closure_tls_hit_n(t.hits);
        if (t.soa != 0)
            soa_view::record_edsl_apply_soa_path_batch(t.soa);
        t.hits = 0;
        t.soa = 0;
    }

    void note_apply_hit_5520(Evaluator& ev) noexcept {
        auto& t = tls_apply_meter_5520;
        t.ev = &ev;
        ++t.hits;
        if (t.hits + t.soa >= 256)
            flush_apply_meter_5520();
    }

    void note_soa_apply_5520(Evaluator& ev) noexcept {
        auto& t = tls_apply_meter_5520;
        t.ev = &ev;
        ++t.soa;
        if (t.hits + t.soa >= 256)
            flush_apply_meter_5520();
    }
} // namespace

static bool try_apply_closure_tls_lookup(Evaluator& ev, ClosureId cid, Closure& cl_out,
                                         bool& tombstoned_out) {
    tombstoned_out = false;
    const auto iid = ev.instance_id();
    const auto epoch = ev.closures_apply_epoch();
    const auto dseq = densify_window_seq_relaxed();
    auto& cache = apply_closure_tls_cache();
    for (auto& s : cache.slots) {
        if (!s.occupied)
            continue;
        if (s.instance_id != iid || s.cid != cid)
            continue;
        if (s.apply_epoch != epoch) { // #3832: unique-write / erase drop (content).
            s.occupied = false;
            // Issue #4859: drop the cached Closure copy too — it holds the
            // (eval ...) program owner (Closure::program), and a stale slot
            // would keep a reclaimed program alive until the slot is reused.
            s.cl = Closure{};
            continue;
        }
        // Issue #4169 (kApplyClosureTlsSeqSurviveIssue): seq bump re-stamps
        // the resident slot instead of dropping it — densify window churn
        // keeps the TLS hit path lock-free; the shard mtx miss storm is
        // gone. The stamp stays the SSOT window_seq snapshot for
        // observability.
        s.densify_window_seq = dseq;
        if (!Evaluator::closure_apply_use_site_ok(s.cl)) {
            s.occupied = false;
            // Issue #4859: release the cached program owner with the slot.
            s.cl = Closure{};
            tombstoned_out = true;
            return false;
        }
        cl_out = s.cl;
        note_apply_hit_5520(ev);
        return true;
    }
    return false;
}

static void store_apply_closure_tls(Evaluator& ev, ClosureId cid, const Closure& cl) {
    auto& cache = apply_closure_tls_cache();
    auto& s = cache.slots[cache.clock++ % kApplyClosureTlsCacheSlots];
    s.instance_id = ev.instance_id();
    s.cid = cid;
    s.apply_epoch = ev.closures_apply_epoch();
    s.densify_window_seq = densify_window_seq_relaxed();
    s.cl = cl;
    s.occupied = true;
}

// 2026-12-09 review: the name-resolution memo cap scales with the process
// heap budget (budget/16 clamped to [8 MiB, 32 MiB]). Defined here rather
// than in the interface: reading the budget needs core/heap_budget.hh, and
// including that header in evaluator.ixx would add its diagnostics to the
// clang-tidy module scan (the gate keys are per source file).
void Evaluator::sample_name_res_cap_once() const noexcept {
    const std::uint64_t limit = aura::heap_budget::limit_bytes();
    std::size_t cap = static_cast<std::size_t>(limit / 16);
    if (cap < kNameResMinBytes)
        cap = kNameResMinBytes;
    if (cap > kNameResMaxBytesCeiling)
        cap = kNameResMaxBytesCeiling;
    name_res_max_bytes_ = cap;
}

void Evaluator::drop_apply_closure_tls() noexcept {
    auto& cache = apply_closure_tls_cache();
    const auto iid = instance_id();
    for (auto& s : cache.slots) {
        if (s.instance_id == iid) {
            s.occupied = false;
            // Issue #4859: release the cached (eval ...) program owner.
            s.cl = Closure{};
        }
    }
}

// Issue #4459: tree-walker safepoint roots. Every eval_flat_body
// pushes its env (the go loop is nested under display's arg eval).
// Value pins cover closures that live only in an argument temporary
// while a nested eval hits the safepoint — those are not in any env
// yet, and freeing them would hand the caller a dead closure id.
struct TwFrame {
    const Env** current = nullptr;
    std::optional<Env>* tail = nullptr;
    std::vector<std::unique_ptr<Env>>* pinned = nullptr;
};
// ── Issue #4713: per-fiber root segments in a process registry ─────────
//
// #4459/#4599 pinned the tree-walker's roots (env frames, pinned results,
// pinned vectors, pinned spans) in thread_locals. #4706 moved a fiber's
// slice of those stacks into the fiber (Issue #4706) at yield and back on
// fixed the stranded-const-Env** SIGSEGV, but the segment still lived in
// TLS: a reclaim on another thread could not see a RUNNING fiber's roots,
// so it had to stay off whenever two threads walked at once (#2738's
// multi-walker-thread early return).
//
// The segment is now per-fiber and stable for the fiber's whole life:
// created on spawn (aura_tw_roots_new), registered process-wide, dropped on
// finish (aura_tw_roots_free). A thread's thread_locals only cache a POINTER
// to the segment it currently runs, swapped at attach/detach, so a push/pop
// pair can never straddle two threads and no stack content moves.
//
// Marking a foreign segment needs it to be quiescent. The owner publishes
// that from one atomic, parked_epoch:
//   * kTwQuiescent (all-ones) — the owner is not executing this segment
//     (yielded, or blocked in a join / channel wait); any epoch may read it.
//   * E — the owner certified the segment stable at epoch E and is spinning
//     until the collector releases E. Published at a safepoint: the walker's
//     opcode back-edge, fiber yield, or the resume/attach handshake.
// The collector bumps g_tw_stw_epoch to E, waits (bounded) for every
// registered fiber segment to publish parked_epoch >= E, marks, sweeps and
// releases g_tw_stw_release to E. On timeout it releases WITHOUT sweeping,
// so a body stuck in one long primitive costs a skipped reclaim, never
// correctness.
constexpr std::uint64_t kTwQuiescent = ~static_cast<std::uint64_t>(0);

struct TwSpanRoot {
    const types::EvalValue* data = nullptr;
    // Issue #4611: a live count lets a partially filled buffer stay a
    // root. n_live points at the caller's counter; the reclaim reads the
    // CURRENT value, so an argument that is already evaluated is rooted
    // even while a later argument is still being evaluated. n_fixed is the
    // fallback for a fixed-size pin.
    const std::size_t* n_live = nullptr;
    std::size_t n_fixed = 0;
    [[nodiscard]] std::size_t count() const noexcept {
        return n_live != nullptr ? *n_live : n_fixed;
    }
};

struct TwRootSet {
    std::vector<TwFrame> frames;
    std::vector<const EvalResult*> results;
    std::vector<const std::vector<types::EvalValue>*> vecs;
    std::vector<TwSpanRoot> spans;
    // Issue #4713: ownership/quiescence publication (see the note above).
    std::atomic<std::uint64_t> parked_epoch{kTwQuiescent};
    // Issue #4713: set by aura_tw_roots_free before the owning fiber's stack
    // is unmapped, so a collector that already snapshotted this segment does
    // not dereference frame pointers into gone memory.
    std::atomic<bool> dead{false};
    bool fiber_owned = false;
    // Issue #5274: a PLAIN segment (no fiber attached) whose owner is blocked
    // in a primitive wait has certified its contents stable (tw_plain_park.h).
    // A collector cross-marks it exactly like a parked fiber segment; the
    // owner clears the marker only after waiting out any sweep that could
    // still be reading it.
    std::atomic<bool> plain_parked{false};
    // Issue #5754: a PLAIN segment whose owner is inside the tree-walker
    // (TwFrameReg depth > 0). While set, the owner parks this segment on the
    // #4713 STW epoch at every node-entry safepoint exactly like a fiber
    // segment, so a collector on another thread can certify it instead of
    // standing the whole sweep down.
    std::atomic<bool> plain_walking{false};
    // Issue #5739: set on every fiber resume (aura_tw_roots_attach) and cleared
    // on quiescent segments after the initial root snapshot so Final Remark only
    // re-scans fibers that actually ran during the GC cycle (skipping thousands
    // of idle parked fibers).
    std::atomic<bool> dirty_since_mark{true};

    [[nodiscard]] bool empty() const noexcept {
        return frames.empty() && results.empty() && vecs.empty() && spans.empty();
    }
};

// Issue #5274: may a collector read and mark this segment right now? A fiber
// segment certifies through the STW epoch (parked_epoch); a PLAIN segment has
// no park hook of its own and certifies only through a bracketed park
// (tw_plain_park.h), so it is markable exactly while plain_parked is set.
[[nodiscard]] inline bool tw_segment_markable(const TwRootSet* set) noexcept {
    return set->fiber_owned || set->plain_parked.load(std::memory_order_acquire);
}

// Issue #5754: markability inside one STW epoch. On top of tw_segment_markable
// a walking PLAIN segment is markable when its owner parked on exactly this
// epoch: the owner spins at the node-entry safepoint (or in the walk-entry
// handshake) until the collector releases `epoch`, so its frames and pins are
// stable for the whole collect. A running owner never shows `epoch` here — it
// only gets past a park once release >= its parked epoch.
[[nodiscard]] inline bool tw_segment_markable_at(const TwRootSet* set,
                                                 std::uint64_t epoch) noexcept {
    if (tw_segment_markable(set))
        return true;
    return set->plain_walking.load(std::memory_order_acquire) &&
           set->parked_epoch.load(std::memory_order_acquire) == epoch;
}

namespace {

    constexpr auto kTwStwWaitBudget = std::chrono::milliseconds(60);
    // Issue #5761: the safepoint wait of a full collect. The safepoint is
    // polled at every node, so a thread that is not parked after a few
    // milliseconds has been descheduled, and every thread that did park stays
    // stopped for the whole wait: in multi4 such waits ran to the full 60 ms
    // budget and the collect then stood down anyway. A full collect waits
    // kTwStwWaitBudgetShort; only after kTwStwShortTimeouts of those ran out
    // in a row does it wait the full budget, so a loaded machine still
    // collects. A collect that parks every thread resets the count.
    constexpr auto kTwStwWaitBudgetShort = std::chrono::milliseconds(8);
    constexpr std::uint32_t kTwStwShortTimeouts = 3;
    std::atomic<std::uint32_t> g_tw_stw_timeouts_in_row{0};

    [[nodiscard]] std::chrono::milliseconds tw_stw_wait_budget() noexcept {
        return g_tw_stw_timeouts_in_row.load(std::memory_order_relaxed) >= kTwStwShortTimeouts
                   ? kTwStwWaitBudget
                   : kTwStwWaitBudgetShort;
    }

    void tw_stw_wait_budget_note(bool timed_out) noexcept {
        if (timed_out)
            g_tw_stw_timeouts_in_row.fetch_add(1, std::memory_order_relaxed);
        else
            g_tw_stw_timeouts_in_row.store(0, std::memory_order_relaxed);
    }
    constexpr auto kTwStwInflightBudget = std::chrono::milliseconds(250);

    std::mutex g_tw_reg_mu;
    std::vector<std::shared_ptr<TwRootSet>> g_tw_registry;
    // Issue #5739: incremental root-scan chunk state (guarded by g_tw_collect_mu)
    // so scanning 10k+ parked fibers is bounded to O(kRootScanChunk) per slice.
    std::vector<std::shared_ptr<TwRootSet>> g_inc_root_scan_segs;
    std::size_t g_inc_root_scan_cursor = 0;
    constexpr std::size_t kIncRootScanChunk = 1024;
    std::atomic<std::uint64_t> g_tw_stw_epoch{0};
    std::atomic<std::uint64_t> g_tw_stw_release{0};
    std::mutex g_tw_collect_mu;
    // Issue #5722 soak probe: true while a collector owns g_tw_collect_mu.
    // A collector that never reaches tw_stw_end leaves this set, which is
    // what freezes every later slice.
    std::atomic<bool> g_tw_collect_held{false};
    // Issue #4713: plain (non-fiber) threads inside the walker. The IR-side
    // sweep still keeps the #2738 conservative skip on this count; the
    // tree-walker sweeps certify walking plain segments through the STW epoch
    // instead (#5754, TwRootSet::plain_walking).
    std::atomic<int> g_tw_plain_walkers{0};
    // Issue #5274: certified plain parks. `parks` is the lifetime probe (it
    // only moves when a blocked walker actually published its segment), the
    // gauge is how many plain segments are markable right now.
    std::atomic<std::uint64_t> g_tw_plain_parks{0};
    std::atomic<int> g_tw_plain_parked_now{0};
    std::atomic<std::uint64_t> g_tw_registry_reclaims{0};
    std::atomic<std::uint64_t> g_tw_registry_cross_marks{0};

    // Issue #4713: this thread's plain segment. Registered lazily on the
    // first walk and dropped at thread exit so the registry never keeps a
    // pointer into a dead thread's storage.
    struct TwThreadDefaultSeg : ::aura::core::NoCopy {
        TwRootSet* seg = nullptr;
        bool walking = false;
        ~TwThreadDefaultSeg() {
            if (!seg)
                return;
            // Issue #5274: a plain segment is now cross-marked while its owner
            // is parked, so it needs the same "frames point into a stack that
            // is gone" fence aura_tw_roots_free sets for a fiber segment.
            seg->dead.store(true, std::memory_order_release);
            std::scoped_lock<std::mutex> lk(g_tw_reg_mu);
            std::erase_if(g_tw_registry, [s = seg](const std::shared_ptr<TwRootSet>& sp) {
                return sp.get() == s;
            });
        }
    };

    thread_local TwRootSet* t_tw_cur = nullptr;
    thread_local TwThreadDefaultSeg t_tw_default;
    thread_local std::vector<TwRootSet*> t_tw_prev;
    thread_local bool t_tw_stw_owner = false;
    // Issue #5274: certified plain park state of this thread (park depth so a
    // nested blocking primitive collapses onto the outermost bracket).
    thread_local int t_tw_plain_park_depth = 0;
    thread_local bool t_tw_plain_parked = false;
    thread_local bool t_tw_plain_body_parked = false;
    // Issue #5729: poll the process-global pending-reclaim flag once per this
    // many node visits. The allocation trigger still checks every node; this
    // is only the fallback path for a sibling that allocates nothing.
    constexpr std::uint32_t kTwPendingPollStride = 1024;
    thread_local std::uint32_t t_tw_pending_poll = 0;
    // Issue #5740: the heap-budget sample is per-thread. A shared atomic
    // fetch_add per node visit was 37% of the 8-fiber pure-loop profile
    // (one cache line bounced between every worker). Each thread samples
    // every 1024 of its own visits instead.
    thread_local std::uint64_t t_gc_budget_poll_tick = 0;
    // Issue #5922: the forced full cycle below can hit the same visit
    // back-edge; do not recurse into it.
    thread_local bool t_budget_force_reclaim = false;
    // Issue #5927: test-only injection; a bad_alloc escaping the forced
    // reclaim must leave the flag reset (the RAII guard below).
    thread_local bool t_inject_badalloc_on_reclaim = false;
    thread_local std::uint64_t t_gc_budget_force_sample_us = 0;

    // Issue #5927: F5. The forced reclaim throws std::bad_alloc near OOM, so
    // a plain `flag = true; call; flag = false` leaves the thread permanently
    // unable to force a reclaim. The destructor resets even on unwind.
    struct BudgetForceReclaimGuard {
        BudgetForceReclaimGuard() noexcept
            : previous(t_budget_force_reclaim) {
            t_budget_force_reclaim = true;
        }
        ~BudgetForceReclaimGuard() noexcept { t_budget_force_reclaim = previous; }
        BudgetForceReclaimGuard(const BudgetForceReclaimGuard&) = delete;
        BudgetForceReclaimGuard& operator=(const BudgetForceReclaimGuard&) = delete;
        BudgetForceReclaimGuard(BudgetForceReclaimGuard&&) = delete;
        BudgetForceReclaimGuard& operator=(BudgetForceReclaimGuard&&) = delete;

    private:
        const bool previous;
    };

    TwRootSet& tw_new_segment(bool fiber_owned) {
        auto sp = std::make_shared<TwRootSet>();
        sp->fiber_owned = fiber_owned;
        TwRootSet* raw = sp.get();
        std::scoped_lock<std::mutex> lk(g_tw_reg_mu);
        g_tw_registry.push_back(std::move(sp));
        return *raw;
    }

    TwRootSet& tw_default_roots() {
        if (!t_tw_default.seg)
            t_tw_default.seg = &tw_new_segment(false);
        return *t_tw_default.seg;
    }

    // Issue #5754: walk-entry handshake for a plain segment. The walking flag
    // is published (seq_cst) before the epoch is read (seq_cst), and a
    // collector bumps the epoch (seq_cst) before it snapshots the registry and
    // reads the flag (seq_cst): either the collector sees this segment
    // walking and waits for it to park, or this thread reads the collector's
    // epoch here and blocks until it is released. No walk can start unseen
    // under an in-flight collect.
    void tw_plain_walk_handshake(TwRootSet& seg) noexcept {
        if (t_tw_stw_owner)
            return; // the collector itself: never wait on its own epoch
        for (;;) {
            const std::uint64_t e = g_tw_stw_epoch.load(std::memory_order_seq_cst);
            seg.parked_epoch.store(e, std::memory_order_seq_cst);
            if (g_tw_stw_epoch.load(std::memory_order_seq_cst) != e)
                continue;
            // A collector that bumps the epoch after that second load waits
            // for this segment at its newer epoch while we wait for a release
            // it never owes: republish at the newer epoch instead of
            // burning its STW budget and retrying the same race.
            bool newer = false;
            while (g_tw_stw_release.load(std::memory_order_acquire) < e) {
                if (g_tw_stw_epoch.load(std::memory_order_acquire) != e) {
                    newer = true;
                    break;
                }
                std::this_thread::yield();
            }
            if (!newer)
                return;
        }
    }

    void tw_mark_plain_walking(bool walking) {
        if (t_tw_default.walking == walking)
            return;
        t_tw_default.walking = walking;
        g_tw_plain_walkers.fetch_add(walking ? 1 : -1, std::memory_order_acq_rel);
        TwRootSet& seg = tw_default_roots();
        if (walking) {
            seg.plain_walking.store(true, std::memory_order_seq_cst);
            tw_plain_walk_handshake(seg);
            // Issue #5761 / #4768: the main thread certifies here. A CLI
            // fiber body does not (aura_fiber_body_walk_certify): its JIT
            // frames are not in this segment, so it stays in the stand-down
            // count until aura_fiber_body_park.
            aura_fiber_body_walk_certify(1);
        } else {
            // Issue #5761: a certified body becomes uncertified BEFORE the
            // segment stops being a walking one (see aura_fiber_body_walk_certify).
            aura_fiber_body_walk_certify(0);
            // Frames are empty again: a collector that has not yet read this
            // segment skips it; one that is reading it is serving an epoch
            // this thread already waited out (see tw_segment_markable_at).
            seg.plain_walking.store(false, std::memory_order_release);
        }
    }

} // namespace

// Issue #4713: the segment this thread's pushes/pops land in — the fiber
// segment while a fiber body runs, the thread's plain segment otherwise.
TwRootSet& tw_current_roots() {
    if (t_tw_cur)
        return *t_tw_cur;
    return tw_default_roots();
}

std::vector<TwFrame>& tw_frames() {
    return tw_current_roots().frames;
}
std::vector<const EvalResult*>& tw_results() {
    return tw_current_roots().results;
}
std::vector<const std::vector<types::EvalValue>*>& tw_vecs() {
    return tw_current_roots().vecs;
}
std::vector<TwSpanRoot>& tw_spans() {
    return tw_current_roots().spans;
}

struct TwPinResult {
    explicit TwPinResult(const EvalResult& r) { tw_results().push_back(&r); }
    ~TwPinResult() {
        if (!tw_results().empty())
            tw_results().pop_back();
    }
    TwPinResult(const TwPinResult&) = delete;
    TwPinResult& operator=(const TwPinResult&) = delete;
    TwPinResult(TwPinResult&&) = delete;
    TwPinResult& operator=(TwPinResult&&) = delete;
};

struct TwPinMany {
    explicit TwPinMany(const std::vector<types::EvalValue>& v) { tw_vecs().push_back(&v); }
    ~TwPinMany() {
        if (!tw_vecs().empty())
            tw_vecs().pop_back();
    }
    TwPinMany(const TwPinMany&) = delete;
    TwPinMany& operator=(const TwPinMany&) = delete;
    TwPinMany(TwPinMany&&) = delete;
    TwPinMany& operator=(TwPinMany&&) = delete;
};
// Issue #4599: a stack argument buffer is not a std::vector, so the
// reclaim mark would miss it. Pin the span for the duration of the prim.


struct TwPinSpan {
    explicit TwPinSpan(const types::EvalValue* data, std::size_t n) {
        tw_spans().push_back(TwSpanRoot{data, nullptr, n});
    }
    // Live-count pin: the rooted prefix follows the caller's counter.
    struct Live {};
    TwPinSpan(Live, const types::EvalValue* data, const std::size_t* n_live) {
        tw_spans().push_back(TwSpanRoot{data, n_live, 0});
    }
    ~TwPinSpan() {
        if (!tw_spans().empty())
            tw_spans().pop_back();
    }
    TwPinSpan(const TwPinSpan&) = delete;
    TwPinSpan& operator=(const TwPinSpan&) = delete;
    TwPinSpan(TwPinSpan&&) = delete;
    TwPinSpan& operator=(TwPinSpan&&) = delete;
};
// Issue #4599 follow-up: tree-walker call arguments used to go through
// three std::vector<EvalValue> allocations per call (provided / cargs /
// rest). Calls with at most 8 arguments now use a stack buffer; the
// live-count pin roots the filled prefix while later arguments evaluate.
// A spill to a vector keeps the same pin contract for wider calls.
struct TwSmallArgs {
    static constexpr std::size_t kInline = 8;
    std::array<types::EvalValue, kInline> in{};
    std::vector<types::EvalValue> over;
    std::size_t n_in = 0;
    bool spilled = false;
    // Lazy: an empty argument list (the common rest_args) must not touch
    // the thread-local pin stacks at all.
    std::optional<TwPinSpan> pin_in;
    std::optional<TwPinMany> pin_over;

    TwSmallArgs() = default;
    ~TwSmallArgs() = default;
    TwSmallArgs(const TwSmallArgs&) = delete;
    TwSmallArgs& operator=(const TwSmallArgs&) = delete;
    TwSmallArgs(TwSmallArgs&&) = delete;
    TwSmallArgs& operator=(TwSmallArgs&&) = delete;

    [[nodiscard]] std::size_t size() const noexcept { return spilled ? over.size() : n_in; }
    [[nodiscard]] bool empty() const noexcept { return size() == 0; }
    [[nodiscard]] types::EvalValue* data() noexcept { return spilled ? over.data() : in.data(); }
    [[nodiscard]] const types::EvalValue* data() const noexcept {
        return spilled ? over.data() : in.data();
    }
    types::EvalValue& operator[](std::size_t i) noexcept { return spilled ? over[i] : in[i]; }
    const types::EvalValue& operator[](std::size_t i) const noexcept {
        return spilled ? over[i] : in[i];
    }
    void reserve(std::size_t n) {
        if (n > kInline && !spilled)
            over.reserve(n);
    }
    void push_back(types::EvalValue v) {
        if (!pin_in)
            pin_in.emplace(TwPinSpan::Live{}, in.data(), &n_in);
        if (!spilled) {
            if (n_in < kInline) {
                in[n_in++] = std::move(v);
                return;
            }
            over.reserve(kInline * 2);
            for (std::size_t i = 0; i < n_in; ++i)
                over.push_back(std::move(in[i]));
            n_in = 0;
            pin_over.emplace(over);
            spilled = true;
        }
        over.push_back(std::move(v));
    }
};
// Issue #4599 follow-up: the tree-walker closure call copied the whole
// Closure out of the shard map (params vector allocation) once per call.
// Only scalars and up to 8 parameters are needed after the lock drops.
struct TwCallMeta {
    std::array<aura::ast::SymId, 8> inline_params{};
    std::vector<aura::ast::SymId> heap_params;
    std::span<const aura::ast::SymId> params;
    std::string name;
    ast::FlatAST* flat = nullptr;
    ast::StringPool* pool = nullptr;
    ast::NodeId body_id = ast::NULL_NODE;
    bool dotted = false;
    std::uint64_t bridge_epoch = 0;
    std::uint64_t lifetime_version = 0;
    EnvId env_id = NULL_ENV_ID;
    std::uint8_t linear_state = 0;
    bool must_deopt_before_next_call = false;
    std::uint64_t workspace_epoch = Closure::kNoWorkspaceEpoch;
    // Issue #5700: package that defined the closure. The inline call does
    // not go through apply_closure, so the continued body reads this.
    std::uint16_t package_frame = 0;
    // Issue #4758: the (eval ...) program that owns flat / pool. The
    // inline call walks that flat after the caller's closure pin drops,
    // and a sweep erases an unreferenced closure. Copying the owner here
    // keeps the flat alive for the stack copy of this meta.
    std::shared_ptr<EvalProgram> program;

    [[nodiscard]] Closure to_closure() const {
        Closure c;
        c.name = name;
        c.params.assign(params.begin(), params.end());
        c.flat = flat;
        c.pool = pool;
        c.body_id = body_id;
        c.env_id = env_id;
        c.dotted = dotted;
        c.bridge_epoch = bridge_epoch;
        c.lifetime_version = lifetime_version;
        c.linear_state = linear_state;
        c.must_deopt_before_next_call = must_deopt_before_next_call;
        c.workspace_epoch = workspace_epoch;
        c.package_frame = package_frame;
        c.program = program;
        return c;
    }

    // Issue #5838: materialize_call_env reads env_id, pool, flat, body_id,
    // bridge_epoch and linear_state only. The per-call Closure skips the
    // params vector (a malloc), the name copy and the program refcount; this
    // meta keeps the program alive for the call.
    [[nodiscard]] Closure call_env_view() const {
        Closure c;
        c.flat = flat;
        c.pool = pool;
        c.body_id = body_id;
        c.env_id = env_id;
        c.dotted = dotted;
        c.bridge_epoch = bridge_epoch;
        c.lifetime_version = lifetime_version;
        c.linear_state = linear_state;
        c.must_deopt_before_next_call = must_deopt_before_next_call;
        c.workspace_epoch = workspace_epoch;
        c.package_frame = package_frame;
        return c;
    }

    void assign(const Closure& c) {
        name = c.name;
        flat = c.flat;
        pool = c.pool;
        body_id = c.body_id;
        dotted = c.dotted;
        bridge_epoch = c.bridge_epoch;
        lifetime_version = c.lifetime_version;
        env_id = c.env_id;
        linear_state = c.linear_state;
        must_deopt_before_next_call = c.must_deopt_before_next_call;
        workspace_epoch = c.workspace_epoch;
        package_frame = c.package_frame;
        program = c.program;
        if (c.params.size() <= inline_params.size()) {
            for (std::size_t i = 0; i < c.params.size(); ++i)
                inline_params[i] = c.params[i];
            params = std::span<const aura::ast::SymId>(inline_params.data(), c.params.size());
        } else {
            heap_params = c.params;
            params = std::span<const aura::ast::SymId>(heap_params.data(), heap_params.size());
        }
    }
};

// #5066: the tree-walker self-call used to shared_lock the closure shard
// and fetch_add two process-wide counters on every named-let iteration.
// All fibers then bounced those lines and the curve flattened near 2×.
// The meta copy is thread-local and dropped when closures_apply_epoch_
// moves (erase / unique-write). The counters accumulate on this thread
// and publish in batches, and again when the outermost eval returns.
namespace {

    struct TwMeter5066 {
        CompilerMetrics* m = nullptr;
        std::uint32_t calls = 0;
        std::uint32_t tw = 0;
    };
    thread_local TwMeter5066 tls_tw_meter_5066;

    void flush_tw_meter_5066() noexcept {
        flush_apply_meter_5520();
        auto& t = tls_tw_meter_5066;
        if (t.m != nullptr) {
            if (t.calls != 0)
                t.m->closure_calls_total.fetch_add(t.calls, std::memory_order_relaxed);
            if (t.tw != 0)
                t.m->closure_tw_calls.fetch_add(t.tw, std::memory_order_relaxed);
        }
        t.calls = 0;
        t.tw = 0;
    }

    void note_tw_closure_call_5066(CompilerMetrics* m) noexcept {
        if (m == nullptr)
            return;
        auto& t = tls_tw_meter_5066;
        if (t.m != nullptr && t.m != m)
            flush_tw_meter_5066();
        t.m = m;
        ++t.calls;
        ++t.tw;
        if (t.calls >= 128)
            flush_tw_meter_5066();
    }

    // Issue #5532: one slot misses on every alternating pair (f, map, f, map).
    // Eight slots, same shape as the #3832 apply cache. A fresh closure
    // insert does not bump closures_apply_epoch_, so these slots stay valid
    // until an erase or a unique write of a cid they hold.
    inline constexpr std::size_t kTwMetaCacheSlots5066 = 8;

    struct TwMetaSlot5066 {
        std::uint64_t instance_id = 0;
        std::uint64_t cid = 0;
        std::uint64_t epoch = 0;
        std::uint64_t fb_cooled_epoch = 0;
        bool ok = false;
        bool tier_ineligible = false;
        TwCallMeta cl;
    };

    struct TwMetaCache5066 {
        TwMetaSlot5066 slots[kTwMetaCacheSlots5066]{};
        std::uint32_t clock = 0;
        std::uint32_t hits = 0;
        std::uint32_t lookups = 0;
    };
    thread_local TwMetaCache5066 tls_tw_meta_5066;

    TwMetaSlot5066* tw_meta_lookup_5066(std::uint64_t instance, std::uint64_t cid,
                                        std::uint64_t epoch) noexcept {
        for (auto& s : tls_tw_meta_5066.slots) {
            if (!s.ok || s.instance_id != instance || s.cid != cid)
                continue;
            if (s.epoch != epoch) {
                s.ok = false;
                s.tier_ineligible = false;
                s.fb_cooled_epoch = 0;
                // A stale slot must not keep a reclaimed (eval ...) program.
                s.cl.program.reset();
                continue;
            }
            return &s;
        }
        return nullptr;
    }

    void tw_meta_drop_cid_5066(std::uint64_t instance, std::uint64_t cid) noexcept {
        for (auto& s : tls_tw_meta_5066.slots) {
            if (s.instance_id == instance && s.cid == cid) {
                s.ok = false;
                s.tier_ineligible = false;
                s.fb_cooled_epoch = 0;
                s.cl.program.reset();
            }
        }
    }

    void tw_meta_store_5066(std::uint64_t instance, std::uint64_t cid, std::uint64_t epoch,
                            const Closure& src) {
        auto& cache = tls_tw_meta_5066;
        for (auto& s : cache.slots) {
            if (s.ok && s.instance_id == instance && s.cid == cid) {
                s.cl.assign(src);
                s.epoch = epoch;
                s.tier_ineligible = false;
                s.fb_cooled_epoch = 0;
                return;
            }
        }
        TwMetaSlot5066* slot = nullptr;
        for (auto& s : cache.slots) {
            if (!s.ok) {
                slot = &s;
                break;
            }
        }
        if (slot == nullptr) {
            slot = &cache.slots[cache.clock % kTwMetaCacheSlots5066];
            ++cache.clock;
        }
        slot->cl.assign(src);
        slot->instance_id = instance;
        slot->cid = cid;
        slot->epoch = epoch;
        slot->tier_ineligible = false;
        slot->fb_cooled_epoch = 0;
        slot->ok = true;
    }

    // Publish the thread-local burst. The probe flushes at 256 so a long
    // run does not sit on a uint32. The depth-0 cache clear does not call
    // this: the measured eval's counts have to survive until the caller
    // flushes after the eval returns.
    void note_tw_meta_probe_5066(Evaluator& ev, bool hit) noexcept {
        auto& c = tls_tw_meta_5066;
        ++c.lookups;
        if (hit)
            ++c.hits;
        if (c.lookups < 256)
            return;
        if (c.hits != 0)
            ev.note_tw_meta_5066_hit_n(c.hits);
        ev.note_tw_meta_5066_lookup_n(c.lookups);
        c.hits = 0;
        c.lookups = 0;
    }

    // The cache owns its param span. A nested call on this thread assigns
    // into the same slot, so the caller must take a stack copy (span
    // re-seated) before evaluating arguments.
    // Issue #5700: the inline closure body is a tail continuation of this
    // eval_flat_body, so a stack guard there cannot cover it. The call
    // arms the id; the body's loop pushes once and a later tail call
    // replaces that same slot. A separate flag is required because 0 is
    // a real root id.
    thread_local bool tls_inline_package_arm = false;
    thread_local std::uint16_t tls_inline_package_id = 0;

    void arm_inline_package(std::uint16_t frame_id) noexcept {
        tls_inline_package_arm = true;
        tls_inline_package_id = frame_id;
    }

    void copy_tw_meta_5066(TwCallMeta& dst, const TwCallMeta& src) {
        dst.name = src.name;
        dst.flat = src.flat;
        dst.pool = src.pool;
        dst.body_id = src.body_id;
        dst.dotted = src.dotted;
        dst.bridge_epoch = src.bridge_epoch;
        dst.lifetime_version = src.lifetime_version;
        dst.env_id = src.env_id;
        dst.linear_state = src.linear_state;
        dst.must_deopt_before_next_call = src.must_deopt_before_next_call;
        dst.workspace_epoch = src.workspace_epoch;
        dst.package_frame = src.package_frame;
        dst.program = src.program;
        if (src.params.size() <= dst.inline_params.size()) {
            for (std::size_t i = 0; i < src.params.size(); ++i)
                dst.inline_params[i] = src.params[i];
            dst.params =
                std::span<const aura::ast::SymId>(dst.inline_params.data(), src.params.size());
            dst.heap_params.clear();
        } else {
            dst.heap_params.assign(src.params.begin(), src.params.end());
            dst.params =
                std::span<const aura::ast::SymId>(dst.heap_params.data(), dst.heap_params.size());
        }
    }

} // namespace

void Evaluator::flush_tw_meta_5066_counts() noexcept {
    auto& c = tls_tw_meta_5066;
    if (c.hits != 0)
        note_tw_meta_5066_hit_n(c.hits);
    if (c.lookups != 0)
        note_tw_meta_5066_lookup_n(c.lookups);
    c.hits = 0;
    c.lookups = 0;
}

void Evaluator::note_tw_tier_ineligible_5838(std::uint64_t closure_id) noexcept {
    const auto inst = instance_id();
    for (auto& slot : tls_tw_meta_5066.slots) {
        if (slot.ok && slot.instance_id == inst && slot.cid == closure_id)
            slot.tier_ineligible = true;
    }
}

// Issue #4480: public root for primitive-local EvalValue vectors (map's
// accumulator). Erases the matching entry so an unbalanced pop cannot
// drop a foreign pin when nesting ever goes out of LIFO order.
Evaluator::TwVecPin::TwVecPin(const std::vector<types::EvalValue>& v)
    : v_(&v) {
    tw_vecs().push_back(&v);
}
Evaluator::TwVecPin::~TwVecPin() {
    if (!v_)
        return;
    for (auto it = tw_vecs().rbegin(); it != tw_vecs().rend(); ++it) {
        if (*it == v_) {
            tw_vecs().erase(std::next(it).base());
            break;
        }
    }
}

namespace {

    // Mark roots of one segment: env pointers for the reclaim, values for the
    // pinned results / vectors / spans.
    template <class Frames, class Results, class Vecs, class Spans>
    void collect_tw_root_segment(const Frames& frames, const Results& results, const Vecs& vecs,
                                 const Spans& spans, std::vector<const Env*>& envs,
                                 std::vector<types::EvalValue>& held) {
        for (const auto& fr : frames) {
            if (fr.current && *fr.current)
                envs.push_back(*fr.current);
            if (fr.tail) {
                if (const auto& tail = *fr.tail) // #4936: checked optional
                    envs.push_back(&*tail);
            }
            if (!fr.pinned)
                continue;
            for (const auto& p : *fr.pinned) {
                if (p)
                    envs.push_back(p.get());
            }
        }
        for (const EvalResult* r : results) {
            if (r && *r)
                held.push_back(**r);
        }
        for (const auto* many : vecs) {
            if (!many)
                continue;
            for (const auto& v : *many)
                held.push_back(v);
        }
        for (const auto& sp : spans) {
            if (!sp.data)
                continue;
            const auto n = sp.count();
            for (std::size_t i = 0; i < n; ++i)
                held.push_back(sp.data[i]);
        }
    }

    // Flattened form for the IR-side sweep (#4481): envs expanded to bindings.
    template <class Frames, class Results, class Vecs, class Spans>
    void collect_tw_root_values(const Frames& frames, const Results& results, const Vecs& vecs,
                                const Spans& spans, std::vector<types::EvalValue>& out) {
        const auto add_env = [&out](const Env* e) {
            if (!e)
                return;
            for (const auto& b : e->bindings())
                out.push_back(b.second);
            for (const auto& b : e->bindings_symid())
                out.push_back(b.second);
        };
        for (const auto& fr : frames) {
            if (fr.current && *fr.current)
                add_env(*fr.current);
            if (fr.tail) {
                if (const auto& tail = *fr.tail) // #4936: checked optional
                    add_env(&*tail);
            }
            if (!fr.pinned)
                continue;
            for (const auto& p : *fr.pinned)
                add_env(p.get());
        }
        for (const EvalResult* r : results) {
            if (r && *r)
                out.push_back(**r);
        }
        for (const auto* many : vecs) {
            if (!many)
                continue;
            for (const auto& v : *many)
                out.push_back(v);
        }
        for (const auto& sp : spans) {
            if (!sp.data)
                continue;
            const auto n = sp.count();
            for (std::size_t i = 0; i < n; ++i)
                out.push_back(sp.data[i]);
        }
    }

    // Issue #4713: park this thread's fiber segment for a collector that
    // requested a newer epoch. Fast path (no epoch in flight): one atomic
    // load + compare; the fiber's own segment is the only one that parks.
    void tw_stw_safepoint() noexcept {
        if (t_tw_stw_owner)
            return;
        TwRootSet* set = t_tw_cur;
        if (!set) {
            // Issue #5754: a walking plain segment parks on the epoch too.
            if (!t_tw_default.walking || t_tw_default.seg == nullptr)
                return;
            set = t_tw_default.seg;
        }
        // A collector can start between the epoch load and the park store.
        // It then waits for this set at its newer epoch while we wait for a
        // release it does not owe (it releases only the newer epoch), which
        // deadlocks until the collector's STW budget expires. If the epoch
        // moves while we wait, republish at the new epoch and wait for that
        // release instead; collectors are serialized, so its release also
        // covers the earlier epoch.
        for (;;) {
            const std::uint64_t e = g_tw_stw_epoch.load(std::memory_order_acquire);
            if (e <= set->parked_epoch.load(std::memory_order_relaxed))
                return;
            set->parked_epoch.store(e, std::memory_order_release);
            bool newer = false;
            while (g_tw_stw_release.load(std::memory_order_acquire) < e) {
                if (g_tw_stw_epoch.load(std::memory_order_acquire) != e) {
                    newer = true;
                    break;
                }
                std::this_thread::yield();
            }
            if (!newer)
                return;
        }
    }

    // Issue #4713: one collector at a time. A concurrent collector would wait
    // on this one for an epoch the first can never release, so the second
    // skips instead (reclaim is opportunistic).
    struct TwStwHandle {
        std::vector<std::shared_ptr<TwRootSet>> snapshot;
        std::uint64_t epoch = 0;
        bool ok = false;
        bool requested = false;
        // Issue #5761: the wait ran out of budget (not a stand-down).
        bool timed_out = false;
        // Issue #5761: tw_stw_release ran; the collect mutex is still held.
        bool released = false;
    };

    void tw_stw_end(TwStwHandle& h);

    // Snapshot modes for tw_stw_begin (#5739):
    //   0 = active-only (Marking/Sweeping slices: skip cloning quiescent segments)
    //   1 = full snapshot (Idle root snapshot: all markable segments)
    //   2 = dirty-only snapshot (Remark: active + fibers resumed since Idle)
    bool tw_stw_begin(TwStwHandle& h, std::chrono::milliseconds budget, int snap_mode = 1) {
        if (!g_tw_collect_mu.try_lock())
            return false;
        g_tw_collect_held.store(true, std::memory_order_release);
        TwRootSet* self_cur = t_tw_cur;
        TwRootSet* self_def = t_tw_default.seg;
        h.epoch = g_tw_stw_epoch.fetch_add(1, std::memory_order_seq_cst) + 1;
        h.requested = true;
        // This thread must never park on its own epoch.
        t_tw_stw_owner = true;
        // Issue #5754: snapshot AFTER the seq_cst epoch bump so any walking
        // plain segment that read an older epoch in tw_plain_walk_handshake is
        // guaranteed to appear in g_tw_registry.
        {
            std::scoped_lock<std::mutex> lk(g_tw_reg_mu);
            if (snap_mode == 1) {
                h.snapshot = g_tw_registry;
            } else {
                h.snapshot.clear();
                for (const auto& sp : g_tw_registry) {
                    TwRootSet* set = sp.get();
                    if (set == self_cur || set == self_def)
                        continue;
                    if (set->dead.load(std::memory_order_acquire))
                        continue;
                    const bool plain_walk =
                        !set->fiber_owned && set->plain_walking.load(std::memory_order_seq_cst);
                    if (!tw_segment_markable(set) && !plain_walk)
                        continue;
                    const bool active_now =
                        plain_walk || (set->parked_epoch.load(std::memory_order_acquire) < h.epoch);
                    if (snap_mode == 0) {
                        if (active_now)
                            h.snapshot.push_back(sp);
                    } else {
                        // snap_mode == 2 (Remark): include active segments
                        // (including walking plain segments, #5754), plain
                        // parked segments, and any parked fiber that resumed
                        // since the initial root snapshot.
                        if (active_now || !set->fiber_owned ||
                            set->dirty_since_mark.load(std::memory_order_acquire))
                            h.snapshot.push_back(sp);
                    }
                }
            }
        }
        const auto t0 = std::chrono::steady_clock::now();
        bool ready = true;
        // A fiber that already passed the parked-parent stand-down can still
        // watch the parent enter fiber:join during this wait. Sweeping that
        // transition frees nodes the parent resumes on (#4758). A plain
        // collector marks the certified park (#5274). The busy-loop case
        // never parks: it reaches the safepoint and stays sweepable (#5754).
        const bool fiber_collector = aura_fiber_body_active() != 0;
        for (const auto& sp : h.snapshot) {
            TwRootSet* set = sp.get();
            if (set == self_cur || set == self_def)
                continue;
            if (set->dead.load(std::memory_order_acquire))
                continue;
            const bool plain = !set->fiber_owned;
            if (plain && !set->plain_walking.load(std::memory_order_seq_cst))
                continue; // outside the walker: nothing to certify
            // A plain segment parked in a primitive is already certified
            // (#5274) for a plain collector. A fiber collector stands down:
            // sweeping across the parent's fiber:join park frees nodes the
            // parent resumes on (#4758).
            if (plain && set->plain_parked.load(std::memory_order_acquire)) {
                if (fiber_collector) {
                    ready = false;
                    break;
                }
                continue; // #5274: already certified
            }
            while (set->parked_epoch.load(std::memory_order_acquire) < h.epoch) {
                // A segment whose owner finished while we wait can never
                // reach the epoch; drop it instead of burning the budget.
                if (set->dead.load(std::memory_order_acquire))
                    break;
                if (plain && !set->plain_walking.load(std::memory_order_acquire))
                    break; // left the walker; the segment holds nothing
                if (plain && set->plain_parked.load(std::memory_order_acquire)) {
                    if (fiber_collector)
                        ready = false;
                    break;
                }
                if (std::chrono::steady_clock::now() - t0 > budget) {
                    ready = false;
                    h.timed_out = true;
                    break;
                }
                std::this_thread::yield();
            }
            if (!ready)
                break;
        }
        h.ok = ready;
        if (!ready)
            tw_stw_end(h);
        return h.ok;
    }

    // Issue #5761: let the parked threads run again but keep the collect
    // mutex, so no other collector starts an epoch while this one still
    // finishes work outside the stop (the closure sweep). tw_stw_end then
    // only drops the mutex.
    void tw_stw_release(TwStwHandle& h) {
        if (h.epoch == 0 || h.released)
            return;
        t_tw_stw_owner = false;
        g_tw_stw_release.store(h.epoch, std::memory_order_release);
        h.released = true;
    }

    void tw_stw_end(TwStwHandle& h) {
        if (h.epoch == 0)
            return;
        tw_stw_release(h);
        h.epoch = 0;
        g_tw_collect_mu.unlock();
        g_tw_collect_held.store(false, std::memory_order_release);
    }

} // namespace

// Issue #5722 soak probe: the collect mutex is process-wide; true means a
// collector is inside a stop-the-world epoch right now.
extern "C" bool aura_tw_collect_held_probe() noexcept {
    return g_tw_collect_held.load(std::memory_order_acquire);
}

// Issue #4713: a fiber's root segment, registered on spawn so a reclaim on
// any thread can see it. The handle is stable for the fiber's whole life.
extern "C" void* aura_tw_roots_new() noexcept {
    // A fiber with no segment simply has no registered roots; the reclaim
    // then treats it exactly as before #4713 (nothing to mark). Only the
    // registry allocation can fail here.
    try {
        return &tw_new_segment(true);
    } catch (const std::bad_alloc&) {
        return nullptr;
    }
}

// Issue #4713: install the fiber's segment on the thread that is about to run
// it. The handshake publishes quiescence at the CURRENT epoch, re-reads to
// make sure no request raced the publish, and waits for the release before
// the body mutates the segment again — so a collector that observed this
// segment markable cannot still be reading it while we run.
extern "C" void aura_tw_roots_attach(void* state) noexcept {
    t_tw_prev.push_back(t_tw_cur);
    auto* set = static_cast<TwRootSet*>(state);
    if (!set) {
        t_tw_cur = nullptr;
        return;
    }
    for (;;) {
        const std::uint64_t e = g_tw_stw_epoch.load(std::memory_order_acquire);
        set->parked_epoch.store(e, std::memory_order_release);
        if (g_tw_stw_epoch.load(std::memory_order_acquire) != e)
            continue;
        // Same race as tw_stw_safepoint: a collector that started after
        // our epoch read waits at a newer epoch while we wait here for a
        // release it never owes. Republish at the newer epoch on a change.
        bool newer = false;
        while (g_tw_stw_release.load(std::memory_order_acquire) < e) {
            if (g_tw_stw_epoch.load(std::memory_order_acquire) != e) {
                newer = true;
                break;
            }
            std::this_thread::yield();
        }
        if (!newer)
            break;
    }
    set->dirty_since_mark.store(true, std::memory_order_release);
    t_tw_cur = set;
}

// Issue #4713: the fiber is parked (yield / join / channel wait). Its segment
// stays where it is — only the cached thread pointer moves back — so nothing
// can be stranded on the yielding thread. kTwQuiescent makes the segment
// markable at any epoch.
extern "C" void* aura_tw_roots_detach() noexcept {
    TwRootSet* set = t_tw_cur;
    if (!t_tw_prev.empty()) {
        t_tw_cur = t_tw_prev.back();
        t_tw_prev.pop_back();
    } else {
        t_tw_cur = nullptr;
    }
    if (!set)
        return nullptr;
    set->parked_epoch.store(kTwQuiescent, std::memory_order_release);
    return set->fiber_owned ? set : nullptr;
}

// Issue #4713: drop the segment of a fiber that is finishing or was destroyed
// while parked, so the registry never points into a stack that is gone.
extern "C" void aura_tw_roots_free(void* state) noexcept {
    if (!state)
        return;
    auto* set = static_cast<TwRootSet*>(state);
    if (t_tw_cur == set)
        t_tw_cur = nullptr;
    // Before the registry drop: a collector that already holds a snapshot
    // must not walk frame pointers into a stack that is about to be unmapped.
    set->dead.store(true, std::memory_order_release);
    std::scoped_lock<std::mutex> lk(g_tw_reg_mu);
    std::erase_if(g_tw_registry,
                  [set](const std::shared_ptr<TwRootSet>& sp) { return sp.get() == set; });
}

// Issue #4713: safepoint face for the walker back-edge / fiber yield /
// join-wait loops (C linkage so serve/ can poll without the module).
extern "C" void aura_tw_safepoint() noexcept {
    tw_stw_safepoint();
}

// Issue #4747: how many OTHER threads are inside the tree walker without a
// certified fiber segment. This thread's own plain share is excluded, so a
// single-threaded program reads 0.
//
// A plain walker's roots live in its thread's default segment, which the
// registry deliberately does not cross-mark: it is not fiber-owned, so there
// is no park hook that can certify it quiescent. BOTH destructive sweeps
// must therefore stand down while one runs. The tree-walker sweep has done
// so since #2738 (this is that same count, extracted). The IR-side sweep
// (IRInterpreter::maybe_reclaim_unreachable) did not: it collected only THIS
// thread's roots plus registered fiber segments, so a tree-walking FIBER BODY
// on the CLI thread backend — thread backend bodies attach no segment, they
// walk in their worker thread's plain segment — had its live env frames and
// pair chains freed underneath it. The 4-guard probe then read a top-level
// define back as Void ("expected Int, got Void") or spun forever on spliced
// cells. Same rule, one count, both sweeps.
extern "C" int aura_tw_plain_walkers_other() noexcept {
    // Issue #5274: a plain walker inside a certified park already left the
    // counter, so it must not be subtracted a second time.
    const int self_plain =
        (t_tw_cur == nullptr && t_tw_default.walking && !t_tw_plain_parked) ? 1 : 0;
    return g_tw_plain_walkers.load(std::memory_order_acquire) - self_plain;
}

// Issue #5274: how many plain segments were certified parked so far, and how
// many are markable right now (query:tw-plain-parks / the park gauge).
extern "C" std::uint64_t aura_tw_plain_park_total() noexcept {
    return g_tw_plain_parks.load(std::memory_order_relaxed);
}

extern "C" int aura_tw_plain_parked_now() noexcept {
    return g_tw_plain_parked_now.load(std::memory_order_relaxed);
}

// Issue #5274: the control arm for this certification. With it set the park is
// a no-op — the pre-fix behaviour, where a parked body keeps both stand-down
// counters — so one binary can show that the park (and not some other change)
// is what lets the sweeps run. Read once, like AURA_GC_RECLAIM_OFF.
static bool tw_plain_park_disabled() noexcept {
    static const bool off = [] {
        const char* e = ::aura::config::raw(::aura::config::Key::AURA_TW_PLAIN_PARK_OFF);
        return e != nullptr && *e != 0 && *e != '0';
    }();
    return off;
}

// Issue #5274: certify this thread's plain segment for the span of a blocking
// primitive. See tw_plain_park.h for why only a blocked walker may call this.
extern "C" int aura_tw_plain_park_begin() noexcept {
    if (tw_plain_park_disabled())
        return 0;
    if (t_tw_plain_park_depth++ > 0)
        return 1; // nested wait: the outermost bracket already parked us
    // A fiber segment parks through the STW epoch, and a thread with no live
    // frame has nothing a sweep could free. Both are "nothing to certify".
    if (t_tw_cur != nullptr || !t_tw_default.walking || t_tw_default.seg == nullptr) {
        t_tw_plain_park_depth = 0;
        return 0;
    }
    TwRootSet* set = t_tw_default.seg;
    // Order matters: publish the marker BEFORE leaving the counters. A
    // collector that reads the counters as "all parked" must also read this
    // marker (release store / seq_cst decrement), so it cross-marks the
    // segment instead of skipping it, and the release below waits that sweep
    // out before the owner touches the segment again.
    set->plain_parked.store(true, std::memory_order_release);
    g_tw_plain_walkers.fetch_sub(1, std::memory_order_seq_cst);
    t_tw_plain_parked = true;
    t_tw_plain_body_parked = aura_fiber_body_park() != 0;
    g_tw_plain_parked_now.fetch_add(1, std::memory_order_relaxed);
    g_tw_plain_parks.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

extern "C" void aura_tw_plain_park_end(int parked) noexcept {
    if (parked == 0)
        return;
    if (--t_tw_plain_park_depth > 0)
        return;
    // Become visible as an uncertified walker again BEFORE the fence: a sweep
    // that starts from here stands down on the counter, and one that had
    // already decided to mark this segment is waited out by the body/unpark
    // half (gate_wait_held_sweep) before the marker is cleared.
    g_tw_plain_walkers.fetch_add(1, std::memory_order_seq_cst);
    if (t_tw_plain_body_parked) {
        t_tw_plain_body_parked = false;
        aura_fiber_body_unpark();
    } else {
        aura_gc_sweep_wait_parked_walker();
    }
    if (t_tw_default.seg != nullptr)
        t_tw_default.seg->plain_parked.store(false, std::memory_order_release);
    t_tw_plain_parked = false;
    g_tw_plain_parked_now.fetch_sub(1, std::memory_order_relaxed);
}

// Issue #4713: observability — reclaims that ran with registered fiber
// segments, and foreign segments marked by one (proves the cross-thread mark
// path actually executes; used by the issue's AC probe).
extern "C" std::uint64_t aura_tw_registry_reclaim_total() noexcept {
    return g_tw_registry_reclaims.load(std::memory_order_relaxed);
}

extern "C" std::uint64_t aura_tw_registry_cross_marks_total() noexcept {
    return g_tw_registry_cross_marks.load(std::memory_order_relaxed);
}

namespace {
    // Issue #5732: the next periodic mark may start after this many of the
    // last mark's durations (a 12.5% GC duty cycle on the periodic path).
    constexpr std::uint32_t kTwPauseBudgetFactor = 8;
    // The budget is for a large live set: that is where the mark is the
    // reported multi-ms pause. A small heap (a step loop, a test fixture)
    // keeps the old cadence; throttling it only delays freeing a step's
    // garbage and regressed reg_soa_leak's closure bound.
    constexpr std::uint64_t kTwPauseBudgetMinLive = 10000;

    // Issue #5732: per-thread CPU time (excludes scheduler preemption).
    std::uint64_t thread_cpu_us_5732() noexcept {
        timespec ts{};
        (void)::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
        return static_cast<std::uint64_t>(ts.tv_sec) * 1000000ull +
               static_cast<std::uint64_t>(ts.tv_nsec) / 1000ull;
    }

    // Issue #5715 / #5739: incremental slice pacing & Go-style adaptive GC pacer.
    constexpr std::uint64_t kIncSliceAllocStride = 4096;
    constexpr std::uint64_t kIncSliceClosureStride = 64;
    // Issue #5926: an active cycle must advance on bytes too. 4096 objects
    // is fine for small values, but a workload of 512 KiB strings reaches
    // the slice threshold after gigabytes. Step once per byte stride, kept
    // at least the reclaim window's floor and at most 1 MiB so a live set
    // with a large byte trigger still progresses in bounded increments.
    constexpr std::uint64_t kIncSliceByteStrideMin = 256ull * 1024ull;
    constexpr std::uint64_t kIncSliceByteStrideMax = 1ull << 20U;
    constexpr std::uint64_t kIncSliceByteStrideOf(std::uint64_t trigger) noexcept {
        return std::min(kIncSliceByteStrideMax, std::max(kIncSliceByteStrideMin, trigger / 4));
    }
    // Issue #5930: a pending request served one slice per safepoint can be
    // starved by a continuously running sibling body. After this many
    // consecutive attempts, or on byte pressure, take a bounded burst.
    constexpr std::uint32_t kPendingEscalateAfter = 4;
    constexpr int kPendingSliceBurst = 16;
    constexpr std::uint64_t kPendingEscalateBytes = 8ull << 20U;
    constexpr std::uint64_t kPacerMinStride = 1024;
    constexpr std::uint64_t kPacerMaxStride = 4096;
    constexpr std::uint64_t kPacerMinCycleUsForCooldown = 150;

    struct GcPaceConfig5739 {
        bool enabled = true;
        std::uint32_t target_cpu_pct = 5;     // default <5% GC CPU share (#5739)
        std::uint64_t target_pause_us = 8000; // #5923: finish remark/mark under offload load
    };

    [[nodiscard]] bool inc_gc_enabled_5715() noexcept {
        const char* raw = ::aura::config::raw(::aura::config::Key::AURA_GC_INCREMENTAL);
        if (!raw || raw[0] == '\0')
            return true;
        const std::string_view v(raw);
        return v != "0" && v != "false" && v != "FALSE" && v != "off" && v != "OFF";
    }

    [[nodiscard]] GcPaceConfig5739 gc_pace_config_5739() noexcept {
        GcPaceConfig5739 cfg;
        const char* raw_slice = ::aura::config::raw(::aura::config::Key::AURA_GC_SLICE_US);
        bool explicit_slice = false;
        if (raw_slice && raw_slice[0] != '\0') {
            char* end = nullptr;
            const unsigned long long parsed = std::strtoull(raw_slice, &end, 10);
            if (end != raw_slice && parsed > 0) {
                cfg.target_pause_us =
                    std::clamp<std::uint64_t>(static_cast<std::uint64_t>(parsed), 200, 10000);
                explicit_slice = true;
            }
        }
        const char* raw_pace = ::aura::config::raw(::aura::config::Key::AURA_GC_PACE);
        if (!raw_pace || raw_pace[0] == '\0')
            return cfg;
        const std::string_view v(raw_pace);
        if (v == "0" || v == "off" || v == "OFF" || v == "false" || v == "FALSE") {
            cfg.enabled = false;
            return cfg;
        }
        // Parse comma-separated key=value pairs: e.g. "cpu=5,pause=1500"
        std::size_t pos = 0;
        while (pos < v.size()) {
            const std::size_t comma = v.find(',', pos);
            const std::string_view tok =
                v.substr(pos, comma == std::string_view::npos ? v.size() - pos : comma - pos);
            const std::size_t eq = tok.find('=');
            if (eq != std::string_view::npos) {
                const std::string_view key = tok.substr(0, eq);
                const std::string_view val = tok.substr(eq + 1);
                char buf[32]{};
                const std::size_t n = std::min(val.size(), sizeof(buf) - 1);
                std::memcpy(buf, val.data(), n);
                char* end = nullptr;
                const unsigned long long num = std::strtoull(buf, &end, 10);
                if (end != buf && num > 0) {
                    if (key == "cpu" || key == "cpu_pct") {
                        cfg.target_cpu_pct =
                            static_cast<std::uint32_t>(std::clamp<unsigned long long>(num, 1, 50));
                    } else if ((key == "pause" || key == "pause_us" || key == "slice_us") &&
                               !explicit_slice) {
                        cfg.target_pause_us =
                            std::clamp<std::uint64_t>(static_cast<std::uint64_t>(num), 200, 10000);
                    }
                }
            }
            if (comma == std::string_view::npos)
                break;
            pos = comma + 1;
        }
        return cfg;
    }

    [[nodiscard]] std::uint64_t inc_gc_slice_budget_us_5715() noexcept {
        return gc_pace_config_5739().target_pause_us;
    }
} // namespace

bool Evaluator::gc_pacer_enabled() const noexcept {
    return gc_pace_config_5739().enabled;
}

std::uint32_t Evaluator::gc_pacer_target_cpu_pct() const noexcept {
    return gc_pace_config_5739().target_cpu_pct;
}

std::uint64_t Evaluator::gc_pacer_target_pause_us() const noexcept {
    return gc_pace_config_5739().target_pause_us;
}

// Issue #5761: the accept-slice collector. A running CLI body stays
// uncertified so a busy mutator (the #4768 cons spin) does not sweep under
// JIT frames the segment does not root. This waiter is idle and holds the
// STW for the whole mark and free, which is the collection those bodies
// defer. The flag lets that one sweep proceed; spawn-starting threads and
// foreign IR drains still stand it down.
thread_local bool t_tw_blocked_wait_collect = false;

struct BlockedWaitCollectGuard {
    BlockedWaitCollectGuard() noexcept { t_tw_blocked_wait_collect = true; }
    ~BlockedWaitCollectGuard() noexcept { t_tw_blocked_wait_collect = false; }
    BlockedWaitCollectGuard(const BlockedWaitCollectGuard&) = delete;
    BlockedWaitCollectGuard& operator=(const BlockedWaitCollectGuard&) = delete;
};

// Issue #5761: the collection a plain thread takes while it waits in a
// blocking primitive (script-mode tcp-accept between poll slices): a full
// cycle when the shared window is due or a stood-down body left it pending. Only a
// walking tree-walker segment with no IR drive of its own on the stack: the
// tree-walker collection marks exactly that thread's walker roots, and IR
// registers live outside them.
bool Evaluator::tw_blocked_wait_reclaim_due() const noexcept {
    return tw_reclaim_due() || aura_gc_pending_reclaim();
}

void Evaluator::reclaim_tw_at_blocked_wait() {
    if (t_tw_cur != nullptr || !t_tw_default.walking || t_tw_default.seg == nullptr)
        return;
    if (ir_inflight::distinct_drivers() > 0)
        return;
    if (!tw_blocked_wait_reclaim_due())
        return;
    const BlockedWaitCollectGuard blocked_wait_collect;
    // Issue #5920: a due cycle used to run to completion here. At a 1.2 GB
    // live set that full mark is a 20-70 ms STW, and a server's accept /
    // sleep / join loop takes it every blocked-wait slice. Advance a bounded
    // run of incremental slices instead: each slice keeps its own
    // AURA_GC_SLICE_US STW window and mutators run between them.
    // The blocked-wait guard certifies the parked bodies for this collector
    // (see its use in reclaim_tw_step_incremental), so the slice may mark
    // their segments exactly as the old full cycle did.
    if (inc_gc_enabled_5715()) {
        // One blocked wait may advance several slices. Each slice keeps its
        // own 1.5 ms STW window (mutators run between them), but the idle
        // waiter keeps the cycle moving instead of depending on the next
        // 20 ms park: one slice per park could not keep up with a server
        // allocating per request, and RSS grew (#5761 regression). The cap
        // bounds how long the accept loop is away from its fd.
        constexpr int kBlockedWaitSliceCap = 16;
        for (int i = 0; i < kBlockedWaitSliceCap; ++i) {
            if (!reclaim_tw_step_incremental(/*sched_mode=*/-1, /*budget_override_us=*/0))
                break;
            if (!inc_gc_active_.load(std::memory_order_relaxed))
                break;
        }
        return;
    }
    (void)reclaim_tw_unreachable_now();
}

// Issue #5099/#5920: a finished thread-backend fiber body used to take a
// full STW here to free its capture frames. While the parent sits in a
// blocked wait (join/sleep/accept/shell), that full mark bypassed the
// incremental slice budget and showed up as tw_reclaim in the trace. Advance
// a bounded run of slices instead; the stand-down checks in
// reclaim_tw_step_incremental still keep it off a parked plain parent. A
// collector with incremental disabled keeps the old full reclaim.
bool Evaluator::reclaim_tw_fiber_exit_slices() {
    if (!inc_gc_enabled_5715())
        return reclaim_tw_unreachable_now();
    if (!inc_gc_active_.load(std::memory_order_relaxed) && !tw_reclaim_due() &&
        !aura_gc_pending_reclaim())
        return false;
    constexpr int kFiberExitSliceCap = 16;
    bool any = false;
    for (int i = 0; i < kFiberExitSliceCap; ++i) {
        if (!reclaim_tw_step_incremental(/*sched_mode=*/-1, /*budget_override_us=*/0))
            break;
        any = true;
        if (!inc_gc_active_.load(std::memory_order_relaxed))
            break;
    }
    return any;
}

// Issue #5791: 20 ms matches fiber:join's wait slice. Shorter burns the
// wakeups; longer leaves a stood-down body unreclaimed for that long.
constexpr int kBlockedWaitSliceMs = 20;

int Evaluator::waitpid_reclaiming(int child_pid, int& exit_status) {
    if (child_pid <= 0)
        return -1;
    for (;;) {
        int waited = -1;
        {
            TwPlainPark park_5791;
            waited = ::waitpid(child_pid, &exit_status, WNOHANG);
        }
        if (waited != 0) {
            if (waited < 0 && errno == EINTR)
                continue;
            return waited;
        }
        if (tw_blocked_wait_reclaim_due())
            reclaim_tw_at_blocked_wait();
        TwPlainPark park_5791;
        const int polled = ::poll(nullptr, 0, kBlockedWaitSliceMs);
        if (polled < 0 && errno == EINTR)
            continue;
    }
}

void Evaluator::read_fd_reclaiming(int source_fd, std::string& captured) {
    if (source_fd < 0)
        return;
    std::array<char, 4096> buffer{};
    for (;;) {
        int polled = 0;
        pollfd ready{};
        ready.fd = source_fd;
        ready.events = POLLIN;
        {
            TwPlainPark park_5791;
            polled = ::poll(&ready, 1, kBlockedWaitSliceMs);
        }
        if (polled < 0) {
            if (errno == EINTR)
                continue;
            return;
        }
        if (polled == 0) {
            if (tw_blocked_wait_reclaim_due())
                reclaim_tw_at_blocked_wait();
            continue;
        }
        const ssize_t got = ::read(source_fd, buffer.data(), buffer.size());
        if (got > 0) {
            captured.append(buffer.data(), static_cast<std::size_t>(got));
            continue;
        }
        if (got == 0)
            return;
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
            continue;
        return;
    }
}

void Evaluator::arm_tw_pacer_cooldown_for_test(std::uint32_t trigger,
                                               std::uint64_t hold_us) noexcept {
    if (trigger < kReclaimTriggerFloor)
        trigger = kReclaimTriggerFloor;
    file_heap_allocs_trigger_.store(trigger, std::memory_order_relaxed);
    tw_closure_allocs_trigger_.store(trigger, std::memory_order_relaxed);
    file_heap_allocs_since_reclaim_.store(trigger, std::memory_order_relaxed);
    file_heap_bytes_since_reclaim_.store(0, std::memory_order_relaxed);
    tw_closure_allocs_.store(0, std::memory_order_relaxed);
    // Above kPacerMinCycleUsForCooldown so the pacer cooldown applies.
    tw_last_mark_us_.store(1000, std::memory_order_relaxed);
    tw_last_live_.store(0, std::memory_order_relaxed);
    tw_cooldown_alloc_cap_.store(0, std::memory_order_relaxed);
    tw_cooldown_bytes_cap_.store(0, std::memory_order_relaxed);
    aura_gc_clear_pending_reclaim();
    const auto now = aura::gc_trace::now_steady_us();
    tw_next_mark_ok_us_.store(now + hold_us, std::memory_order_relaxed);
}

void Evaluator::maybe_reclaim_tw_unreachable() {
    // Issue #5743: the LBO baseline allocates without ever collecting.
    if (gc_alloc_only()) [[unlikely]]
        return;
    // Issue #5761: a full fiber-private window graduates first, so the
    // collection below sees its objects as ordinary shared-heap objects.
    maybe_graduate_fiber_private_heap();
    // #4474 / #5917: the empty-freelist case must not snooze. A pacer
    // cooldown used to skip the due mark, so a 5000-cons loop grew pairs_ by
    // 5000. The old answer finished the whole cycle in this one safepoint
    // (up to 256 x the slice budget = 384 ms at the default 1.5 ms), which
    // bypassed the pause target and is the "next pump after a big spec
    // install" spike. Skipping the snooze and taking one bounded slice keeps
    // the anti-growth intent: the assist stride schedules the next slice, so
    // the cycle drains across safepoints instead of one long pause.
    // Issue #5715 / #5739: if an incremental mark/sweep cycle is already in
    // progress, advance one bounded mark-assist time-slice once the pacer
    // stride elapses.
    // Issue #4617: that slice's bitmap was snapshotted before a suspended IR
    // frame built its pair chain. A later sweep then frees the inner cons
    // (cadr reads the junk cell the next list reused) while the head stays.
    // The precise full mark walks the live frame. Use it while an IR driver
    // is on this thread; a fiber drain still stands down inside that mark.
    if (inc_gc_active_.load(std::memory_order_relaxed)) [[unlikely]] {
        // Issue #5922: an active incremental cycle advances one bounded
        // slice per sample. At >=90% of the process budget that is too slow:
        // the mutator can double the resident set before the cycle drains.
        // Finish the cycle now (the full path still respects the STW/park
        // discipline) instead of stepping it.
        const bool budget_pressure =
            gc_budget_pressure_pending_.exchange(false, std::memory_order_relaxed);
        const bool budget_idle =
            gc_budget_idle_reclaim_pending_.exchange(false, std::memory_order_relaxed);
        // Issue #5928: a sample consumed above must survive every stand-down
        // return. Before this, a codec/eval gate dropped the pressure signal
        // and no later sample could see it (lost wake-up).
        const auto restore_pressure = [&]() noexcept {
            if (budget_pressure)
                gc_budget_pressure_pending_.store(true, std::memory_order_relaxed);
            if (budget_idle)
                gc_budget_idle_reclaim_pending_.store(true, std::memory_order_relaxed);
        };
        // Issue #5920 keeps a blocked wait on bounded incremental slices;
        // a full cycle there is the regression that test polices. A pressure
        // sample taken inside that wait still advances slices.
        // Issue #5923: incremental mark leaves newborn slots above the
        // mark at the tail, so trim_pair_tail_after_reclaim can never drop
        // the dead prefix while the workload keeps allocating. Once the
        // high-water outgrows the live set, take one full STW cycle: it
        // marks without a concurrent mutator and trims the tail back.
        // Issue #5923 safety valve: if the incremental heap still climbs
        // past 4 GiB resident, stop slicing and run full STW cycles until
        // it is back under control. Full cycles trim the dead tail.
        if (aura::heap_budget::aura_rss_now() > (4ull << 30) && reclaim_tw_unreachable_now()) {
            return;
        }
        const std::size_t live_pairs = tw_last_live_.load(std::memory_order_relaxed);
        if (pairs_.size() > std::max<std::size_t>(1uz << 20, live_pairs * 8) &&
            reclaim_tw_unreachable_now()) {
            return;
        }
        if (!t_tw_blocked_wait_collect && (budget_pressure || budget_idle) &&
            reclaim_tw_unreachable_now()) {
            return;
        }
        // Issue #5920/#5922: a stood-down collector leaves a process-global
        // pending request. While an incremental cycle is active, serve it
        // with one bounded slice now instead of resetting the cycle to a
        // full mark: the full path is the pause the blocked-wait contract
        // and the slice budget exclude, and it times out under a running
        // sibling body.
        if (aura_gc_pending_reclaim()) {
            // Issue #5930: one slice per safepoint is the pause the
            // blocked-wait contract wants, but a sibling body that keeps
            // running can make every slice stand down or leave the cycle
            // open forever. After a few consecutive attempts (or when the
            // allocation window is also due / pressure is armed from this
            // sample), run a bounded burst of slices in this safepoint. Each
            // slice still owns its own STW budget; this is still not a full
            // tw_reclaim, so the blocked-wait test keeps its bound.
            const auto cur_bytes = file_heap_bytes_since_reclaim_.load(std::memory_order_relaxed);
            const auto streak = inc_pending_slice_streak_.fetch_add(1) + 1;
            if (streak == 1)
                inc_pending_bytes_origin_.store(cur_bytes, std::memory_order_relaxed);
            const auto origin = inc_pending_bytes_origin_.load(std::memory_order_relaxed);
            const bool grew = cur_bytes >= origin && cur_bytes - origin >= kPendingEscalateBytes;
            const bool escalate =
                budget_pressure || budget_idle || streak >= kPendingEscalateAfter || grew;
            const int cap = escalate ? kPendingSliceBurst : 1;
            int stepped = 0;
            for (int i = 0; i < cap; ++i) {
                if (!reclaim_tw_step_incremental(/*sched_mode=*/-1, /*budget_override_us=*/0))
                    break;
                ++stepped;
                gc_pacer_assists_total_.fetch_add(1, std::memory_order_relaxed);
                if (!inc_gc_active_.load(std::memory_order_relaxed))
                    break;
            }
            if (stepped == 0)
                restore_pressure();
            if (!inc_gc_active_.load(std::memory_order_relaxed)) {
                inc_pending_slice_streak_.store(0, std::memory_order_relaxed);
                inc_pending_bytes_origin_.store(0, std::memory_order_relaxed);
            }
            return;
        }
        if (file_heap_allocs_since_reclaim_.load(std::memory_order_relaxed) <
                inc_next_slice_alloc_.load(std::memory_order_relaxed) &&
            tw_closure_allocs_.load(std::memory_order_relaxed) <
                inc_next_slice_closure_.load(std::memory_order_relaxed) &&
            file_heap_bytes_since_reclaim_.load(std::memory_order_relaxed) <
                inc_next_slice_bytes_.load(std::memory_order_relaxed)) {
            restore_pressure();
            return;
        }
        if (codec_inflight_roots::collection_blocked()) {
            restore_pressure();
            return;
        }
        if (ir_inflight::distinct_drivers() > 0) {
            if (!reclaim_tw_unreachable_now())
                restore_pressure();
            return;
        }
        if (reclaim_tw_step_incremental(/*sched_mode=*/-1, /*budget_override_us=*/0))
            gc_pacer_assists_total_.fetch_add(1, std::memory_order_relaxed);
        else
            restore_pressure();
        return;
    }
    const bool due =
        tw_closure_allocs_.load(std::memory_order_relaxed) >= tw_closure_allocs_trigger_ ||
        file_heap_allocs_since_reclaim_.load(std::memory_order_relaxed) >=
            file_heap_allocs_trigger_ ||
        file_heap_bytes_since_reclaim_.load(std::memory_order_relaxed) >=
            file_heap_bytes_trigger_.load(std::memory_order_relaxed);
    const bool pending_reclaim = aura_gc_pending_reclaim();
    // Issue #5742: the sample itself runs on the visit back-edge (one /proc
    // read per 1024 node visits); here we only consume the pressure flag.
    bool budget_pressure = gc_budget_pressure_pending_.exchange(false, std::memory_order_relaxed);
    const bool budget_idle =
        gc_budget_idle_reclaim_pending_.exchange(false, std::memory_order_relaxed);
    // Issue #5928: keep a consumed pressure sample across a stand-down return.
    const auto restore_pressure = [&]() noexcept {
        if (budget_pressure)
            gc_budget_pressure_pending_.store(true, std::memory_order_relaxed);
        if (budget_idle)
            gc_budget_idle_reclaim_pending_.store(true, std::memory_order_relaxed);
    };
    if (!due && !pending_reclaim && !budget_pressure && !budget_idle)
        return;
    // Issue #5742: >=50% of the budget with no allocation window to serve is
    // the idle "reclaim first, then return pages" path. The full cycle is
    // bounded by the STW budget and publishes the post-reclaim watermark.
    // Only an idle-shaped sample takes this path: when an allocation window
    // is due, the normal incremental cycle owns the collection (the idle
    // flag is still consumed, so the next quiet sample re-arms it).
    if (budget_idle && !due) {
        const auto before = aura::heap_budget::aura_rss_now();
        if (reclaim_tw_unreachable_now()) {
            gc_budget_idle_reclaims_.fetch_add(1, std::memory_order_relaxed);
            const auto after = aura::heap_budget::aura_rss_now();
            // Publish the watermark only when the cycle actually returned a
            // meaningful share of RSS. A cycle run while the load is still
            // live must not suppress the post-load one, but a genuinely
            // large live set should not pay a full mark every 5 s: back the
            // next idle check off by 10 s on a no-return cycle.
            if (after + after / 10 < before) {
                gc_idle_post_reclaim_rss_.store(after, std::memory_order_relaxed);
            } else {
                gc_budget_idle_last_us_.store(aura::gc_trace::now_steady_us() + 5'000'000,
                                              std::memory_order_relaxed);
            }
        } else {
            gc_budget_idle_standdowns_.fetch_add(1, std::memory_order_relaxed);
        }
        return;
    }
    // #5729: a sweep that stood down still has to run when the mutator is not
    // filling a window (the arithmetic sibling allocates nothing). Once allocs
    // or bytes have passed the floor, the ordinary trigger collects them. A
    // cycle here is an extra pause in the request window (#5714).
    if (!due && pending_reclaim) {
        const auto since = file_heap_allocs_since_reclaim_.load(std::memory_order_relaxed);
        const auto nbytes = file_heap_bytes_since_reclaim_.load(std::memory_order_relaxed);
        if (since >= kReclaimTriggerFloor || nbytes >= (kReclaimBytesFloor / 2)) {
            restore_pressure();
            return;
        }
    }
    if (codec_inflight_roots::collection_blocked()) {
        restore_pressure();
        return;
    }

    // Issue #5732 / #5739: Go-style adaptive CPU-budget pacer.
    // Prevents high-allocation ticks from thrashing into per-tick full GCs while
    // overriding cooldown under genuine hard memory pressure (10x burst / closure flood)
    // or a process-global #5729 pending reclaim request.
    const auto pace = gc_pace_config_5739();
    const auto last_mark_us = tw_last_mark_us_.load(std::memory_order_relaxed);
    const std::uint64_t live_after_mark = tw_last_live_.load(std::memory_order_relaxed);
    const bool pacer_cooldown_applies =
        !pending_reclaim && !budget_pressure &&
        (pace.enabled ? (last_mark_us >= kPacerMinCycleUsForCooldown)
                      : (last_mark_us != 0 && live_after_mark >= kTwPauseBudgetMinLive));
    if (pacer_cooldown_applies) {
        const auto cur_allocs = file_heap_allocs_since_reclaim_.load(std::memory_order_relaxed);
        const auto cur_cl = tw_closure_allocs_.load(std::memory_order_relaxed);
        const auto cur_bytes = file_heap_bytes_since_reclaim_.load(std::memory_order_relaxed);
        const auto trig_allocs = file_heap_allocs_trigger_.load(std::memory_order_relaxed);
        const auto trig_cl = tw_closure_allocs_trigger_.load(std::memory_order_relaxed);
        const auto trig_bytes = file_heap_bytes_trigger_.load(std::memory_order_relaxed);
        // Issue #5789: freeze the cap from the trigger the last mark
        // installed. Recomputing max(32768, trigger*4) after the snooze
        // below has stored cur+128 makes the cap follow the mutator, so a
        // fiber (freelist check skipped) never collects during the cooldown.
        // One slow cycle then holds a 2–3× heap for the rest of the run.
        std::uint64_t hard_allocs_cap = tw_cooldown_alloc_cap_.load(std::memory_order_relaxed);
        std::uint64_t hard_bytes_cap = tw_cooldown_bytes_cap_.load(std::memory_order_relaxed);
        if (hard_allocs_cap == 0) {
            hard_allocs_cap =
                std::max<std::uint64_t>(static_cast<std::uint64_t>(kReclaimTriggerCeiling),
                                        static_cast<std::uint64_t>(trig_allocs) * 4);
            tw_cooldown_alloc_cap_.store(hard_allocs_cap, std::memory_order_relaxed);
        }
        if (hard_bytes_cap == 0) {
            hard_bytes_cap = std::max<std::uint64_t>(2ull * 1024ull * 1024ull, trig_bytes * 4);
            tw_cooldown_bytes_cap_.store(hard_bytes_cap, std::memory_order_relaxed);
        }
        const bool hard_pressure = cur_bytes >= hard_bytes_cap || cur_allocs >= hard_allocs_cap ||
                                   cur_cl >= static_cast<std::uint64_t>(trig_cl) * 4;
        if (!hard_pressure) {
            const auto now_us = aura::gc_trace::now_steady_us();
            if (now_us < tw_next_mark_ok_us_.load(std::memory_order_relaxed)) {
                // #4474: snooze only while a free pair slot can absorb the next
                // mints. An empty freelist plus a snooze grows pairs_ by every
                // cons in the loop. Finish the cycle so those slots come back.
                // A fiber body is not a place to finish a cycle early (#4758).
                // #5714: a sweep just reset the alloc counter, and the live
                // set is holding every slot. Another cycle here does not
                // refill the freelist; it is a pause in the serving window.
                const auto since_sweep =
                    file_heap_allocs_since_reclaim_.load(std::memory_order_relaxed);
                const bool fiber_busy = aura_fiber_body_active() != 0 ||
                                        aura_fiber_bodies_running_other() > 0 ||
                                        aura_fiber_spawn_starting() > 0;
                bool pair_freelist_empty = false;
                if (since_sweep >= kReclaimTriggerFloor && !fiber_busy) {
                    std::scoped_lock lock(alloc_storage_lock_);
                    pair_freelist_empty = pair_reuse_freelist_.empty();
                }
                if (!pair_freelist_empty) {
                    // Signal idle workers that opportunistic GC work is ready
                    // without stealing mutator CPU time (#5739).
                    const auto next_window = cur_allocs + kReclaimTriggerFloor;
                    const auto next_bytes = cur_bytes + kReclaimBytesFloor;
                    // Issue #5789: do not step the trigger past the frozen
                    // cap. The next safepoint collects instead.
                    if (next_window < hard_allocs_cap && next_bytes < hard_bytes_cap) {
                        aura_gc_set_scheduler_work_pending(true);
                        tw_closure_allocs_trigger_.store(next_window, std::memory_order_relaxed);
                        file_heap_allocs_trigger_.store(next_window, std::memory_order_relaxed);
                        file_heap_bytes_trigger_.store(next_bytes, std::memory_order_relaxed);
                        return;
                    }
                }
                // Issue #5917: an empty freelist only suppresses the snooze;
                // the bounded slice below advances the cycle.
            }
        }
    }
    if (inc_gc_enabled_5715() && ir_inflight::distinct_drivers() == 0) {
        // One bounded slice. A cycle that does not finish here is continued at
        // the next safepoint by the assist stride (also for a short SATB
        // budget, so the barrier sees the mutator writes).
        (void)reclaim_tw_step_incremental(/*sched_mode=*/-1, /*budget_override_us=*/0);
    } else {
        // #4617: same precise mark when the cycle starts under a live IR frame.
        (void)reclaim_tw_unreachable_now();
    }
}

bool Evaluator::reclaim_tw_step_incremental(int sched_mode, std::uint64_t budget_override_us) {
    // Issue #5743: the LBO baseline never runs collector work, including the
    // scheduler-cooperative slices.
    if (gc_alloc_only()) [[unlikely]]
        return false;
    // Issue #5927: the M:N scheduler's yield/idle slices are a safepoint on
    // a path that may never enter the tree walker. Sample (throttled to one
    // /proc read per 5 ms) so budget pressure still reaches the collector.
    if (sched_mode >= 0)
        sample_heap_budget(/*force=*/true);
    if (sched_mode >= 0)
        gc_sched_step_calls_total_.fetch_add(1, std::memory_order_relaxed);
    struct SweepGate4768 {
        bool held;
        SweepGate4768()
            : held(aura_gc_sweep_try_begin()) {}
        ~SweepGate4768() {
            if (held)
                aura_gc_sweep_end();
        }
        SweepGate4768(const SweepGate4768&) = delete;
        SweepGate4768& operator=(const SweepGate4768&) = delete;
        SweepGate4768(SweepGate4768&&) = delete;
        SweepGate4768& operator=(SweepGate4768&&) = delete;
    } sweep_gate_4768;
    if (!sweep_gate_4768.held)
        return false;
    // #4758/#5294: (eval ...) and a codec decode hold a FlatAST/closure that
    // the walker roots cannot name yet; a slice here recycled a live node and
    // the caller saw StaleWorkspace / "unsupported node type". Stand down.
    if (codec_inflight_roots::collection_blocked())
        return false;
    // Scheduler idle/yield entry: only run if an incremental cycle is active or
    // sufficient pending work has accumulated; never churn an empty heap.
    if (sched_mode >= 0 && !inc_gc_active_.load(std::memory_order_relaxed)) {
        const bool any_due = file_heap_allocs_since_reclaim_.load(std::memory_order_relaxed) >=
                                 kReclaimTriggerFloor ||
                             file_heap_bytes_since_reclaim_.load(std::memory_order_relaxed) >=
                                 (kReclaimBytesFloor / 2) ||
                             aura_gc_pending_reclaim();
        if (!any_due) {
            gc_sched_step_not_due_total_.fetch_add(1, std::memory_order_relaxed);
            aura_gc_set_scheduler_work_pending(false);
            return false;
        }
    }
    if (!inc_gc_active_.load(std::memory_order_relaxed))
        aura_gc_sweep_publish_closure_hi(closure_id_watermark());
    const int local_ir_drivers = ir_inflight::distinct_drivers();
    const int foreign_ir_drains = aura_ir_active_drains_total() - local_ir_drivers;
    // Issue #4758: the parent's map/join frame is a parked PLAIN segment.
    // A child body that sweeps here cross-marks that segment and has been
    // freeing nodes the parent is still walking (unsupported tag,
    // StaleWorkspace, malloc SIGSEGV). The parent runs the sweep after it
    // unparks, with its own segment as the root set. The other direction
    // stays open: a plain thread may sweep while a body is parked (#5274).
    // Issue #5754: a walking (not parked) plain segment certifies through
    // the STW epoch, so this sweep no longer stands down for every other
    // plain walker. Issue #5761: a walking sibling fiber body certifies the
    // same way; only uncertified bodies stand this slice down.
    // Issue #5920: a blocked-wait collector is an idle plain waiter that
    // holds the STW across the slice, so it may sweep under the bodies that
    // are parked for it — the same exception reclaim_tw_unreachable_now
    // takes (#5761). Without it every blocked wait fell back to a full mark
    // as soon as a server had a running body.
    const bool uncertified_blocks =
        !t_tw_blocked_wait_collect && aura_fiber_bodies_uncertified_other() > 0;
    // Issue #5925: every local IR driver is on THIS thread's provider stack
    // and collect() below absorbs its roots, even when the driver belongs to
    // a suspended parent fiber on the same worker (the M:N script face pins
    // its fibers to one worker). The old `local_ir_drivers > 0 && current
    // fiber` stand-down was therefore over-conservative and froze every body
    // sweep while the root program sat in IR: the 32-fiber scheduler peak
    // stayed at 245 MiB until the joins. A drain on another thread is still
    // foreign and still stands this sweep down.
    if (foreign_ir_drains > 0 ||
        (local_ir_drivers > 0 && aura_fiber_current_id() != 0 &&
         aura_scheduler_fibers_pinned() == 0) ||
        uncertified_blocks || aura_fiber_spawn_starting() > 0 ||
        (aura_fiber_body_active() != 0 && aura_tw_plain_parked_now() > 0))
        return false;
    if (::aura::config::raw(::aura::config::Key::AURA_GC_RECLAIM_OFF) != nullptr) {
        inc_gc_abort();
        tw_closure_allocs_.store(0, std::memory_order_relaxed);
        reset_file_heap_allocs_since_reclaim();
        aura_gc_reclaim_off_note_tw_skip();
        return false;
    }
    const std::uint64_t trace_total_start_us = aura::gc_trace::now_steady_us();
    const std::int64_t trace_total_wall_start_ms = aura::gc_trace::now_wall_ms();
    const bool in_root_scan = inc_gc_in_root_scan();
    const bool needs_roots = inc_gc_needs_roots();
    const bool is_remark =
        needs_roots && !in_root_scan && inc_gc_active_.load(std::memory_order_relaxed);
    // snap_mode: 0 = active-only (Marking/Sweeping/RootScan continuation),
    //            1 = full snapshot (Idle start), 2 = dirty-only (Remark).
    const int snap_mode = (!needs_roots || in_root_scan) ? 0 : (is_remark ? 2 : 1);
    TwStwHandle stw;
    const auto stw_wait = (sched_mode >= 0) ? std::chrono::milliseconds(1) : tw_stw_wait_budget();
    const bool stw_ok = tw_stw_begin(stw, stw_wait, snap_mode);
    if (sched_mode < 0 && stw.requested)
        tw_stw_wait_budget_note(stw.timed_out);
    if (stw.timed_out) {
        // Issue #5761: every parked thread was stopped for this wait too.
        aura::gc_trace::record_stw_phase("safepoint_timeout", "tw_inc_gc", trace_total_start_us,
                                         aura::gc_trace::now_steady_us(), trace_total_wall_start_ms,
                                         aura::gc_trace::now_wall_ms());
    }
    if (!stw_ok) {
        if (stw.requested && sched_mode < 0) {
            if (inc_gc_active_.load(std::memory_order_relaxed)) {
                const auto cur_allocs =
                    file_heap_allocs_since_reclaim_.load(std::memory_order_relaxed);
                inc_next_slice_alloc_.store(
                    cur_allocs + gc_pacer_assist_stride_.load(std::memory_order_relaxed),
                    std::memory_order_relaxed);
            } else {
                file_heap_allocs_since_reclaim_.store(0, std::memory_order_relaxed);
            }
        }
        return false;
    }
    aura::gc_trace::record_stw_phase("safepoint", "tw_inc_gc", trace_total_start_us,
                                     aura::gc_trace::now_steady_us(), trace_total_wall_start_ms,
                                     aura::gc_trace::now_wall_ms());
    std::vector<const Env*> envs;
    std::vector<types::EvalValue> held;
    bool more_root_chunks = false;
    if (needs_roots) {
        TwRootSet* self_cur = t_tw_cur;
        TwRootSet* self_def = t_tw_default.seg;
        if (!in_root_scan && !is_remark) {
            // Phase::Idle — start root scan. If there are > kIncRootScanChunk
            // segments (e.g. 10k idle fibers), stash the snapshot and scan in
            // bounded chunks across cooperative slices (#5739).
            g_inc_root_scan_segs.clear();
            g_inc_root_scan_cursor = 0;
            if (self_cur) {
                collect_tw_root_segment(self_cur->frames, self_cur->results, self_cur->vecs,
                                        self_cur->spans, envs, held);
            }
            if (self_def && self_def != self_cur)
                collect_tw_root_segment(self_def->frames, self_def->results, self_def->vecs,
                                        self_def->spans, envs, held);
            if (stw.snapshot.size() > kIncRootScanChunk) {
                g_inc_root_scan_segs = std::move(stw.snapshot);
                const std::size_t end = std::min(g_inc_root_scan_segs.size(), kIncRootScanChunk);
                envs.reserve(end * 2 + 16);
                for (std::size_t idx = 0; idx < end; ++idx) {
                    TwRootSet* set = g_inc_root_scan_segs[idx].get();
                    if (set == self_cur || set == self_def ||
                        !tw_segment_markable_at(set, stw.epoch))
                        continue;
                    if (set->dead.load(std::memory_order_acquire))
                        continue;
                    collect_tw_root_segment(set->frames, set->results, set->vecs, set->spans, envs,
                                            held);
                    if (set->fiber_owned &&
                        set->parked_epoch.load(std::memory_order_acquire) == kTwQuiescent) {
                        set->dirty_since_mark.store(false, std::memory_order_release);
                    }
                    g_tw_registry_cross_marks.fetch_add(1, std::memory_order_relaxed);
                }
                g_inc_root_scan_cursor = end;
                more_root_chunks = (g_inc_root_scan_cursor < g_inc_root_scan_segs.size());
                if (!more_root_chunks)
                    g_inc_root_scan_segs.clear();
            } else {
                envs.reserve(stw.snapshot.size() * 2 + 16);
                for (const auto& sp : stw.snapshot) {
                    TwRootSet* set = sp.get();
                    if (set == self_cur || set == self_def ||
                        !tw_segment_markable_at(set, stw.epoch))
                        continue;
                    if (set->dead.load(std::memory_order_acquire))
                        continue;
                    collect_tw_root_segment(set->frames, set->results, set->vecs, set->spans, envs,
                                            held);
                    if (set->fiber_owned &&
                        set->parked_epoch.load(std::memory_order_acquire) == kTwQuiescent) {
                        set->dirty_since_mark.store(false, std::memory_order_release);
                    }
                    g_tw_registry_cross_marks.fetch_add(1, std::memory_order_relaxed);
                }
            }
            std::vector<std::int64_t> ir_roots;
            if (local_ir_drivers > 0)
                (void)ir_inflight::collect_closure_envs(ir_roots);
            if (ir_inflight::collect(ir_roots) > 0 || !ir_roots.empty()) {
                held.reserve(held.size() + ir_roots.size());
                for (const auto raw : ir_roots)
                    held.push_back(types::EvalValue(raw));
            }
        } else if (in_root_scan) {
            // Phase::RootScan continuation — scan the next chunk of parked fibers.
            const std::size_t end =
                std::min(g_inc_root_scan_segs.size(), g_inc_root_scan_cursor + kIncRootScanChunk);
            envs.reserve((end - g_inc_root_scan_cursor) * 2 + 16);
            for (std::size_t idx = g_inc_root_scan_cursor; idx < end; ++idx) {
                TwRootSet* set = g_inc_root_scan_segs[idx].get();
                if (set == self_cur || set == self_def || !tw_segment_markable_at(set, stw.epoch))
                    continue;
                if (set->dead.load(std::memory_order_acquire))
                    continue;
                collect_tw_root_segment(set->frames, set->results, set->vecs, set->spans, envs,
                                        held);
                if (set->fiber_owned &&
                    set->parked_epoch.load(std::memory_order_acquire) == kTwQuiescent) {
                    set->dirty_since_mark.store(false, std::memory_order_release);
                }
                g_tw_registry_cross_marks.fetch_add(1, std::memory_order_relaxed);
            }
            g_inc_root_scan_cursor = end;
            more_root_chunks = (g_inc_root_scan_cursor < g_inc_root_scan_segs.size());
            if (!more_root_chunks) {
                g_inc_root_scan_segs.clear();
                g_inc_root_scan_cursor = 0;
            }
        } else {
            // Phase::Remark — dirty-only snapshot (only fibers that ran since Idle
            // plus any walking/parked plain segments, #5739/#5754).
            envs.reserve(stw.snapshot.size() * 2 + 16);
            if (self_cur) {
                collect_tw_root_segment(self_cur->frames, self_cur->results, self_cur->vecs,
                                        self_cur->spans, envs, held);
            }
            if (self_def && self_def != self_cur)
                collect_tw_root_segment(self_def->frames, self_def->results, self_def->vecs,
                                        self_def->spans, envs, held);
            for (const auto& sp : stw.snapshot) {
                TwRootSet* set = sp.get();
                if (set == self_cur || set == self_def || !tw_segment_markable_at(set, stw.epoch))
                    continue;
                if (set->dead.load(std::memory_order_acquire))
                    continue;
                collect_tw_root_segment(set->frames, set->results, set->vecs, set->spans, envs,
                                        held);
                g_tw_registry_cross_marks.fetch_add(1, std::memory_order_relaxed);
            }
            std::vector<std::int64_t> ir_roots;
            if (local_ir_drivers > 0)
                (void)ir_inflight::collect_closure_envs(ir_roots);
            if (ir_inflight::collect(ir_roots) > 0 || !ir_roots.empty()) {
                held.reserve(held.size() + ir_roots.size());
                for (const auto raw : ir_roots)
                    held.push_back(types::EvalValue(raw));
            }
        }
    } else if (inc_gc_active_.load(std::memory_order_relaxed)) {
        // Issue #5784: Marking and Sweeping leave needs_roots false, so the
        // block above does not run. Remark has already disarmed SATB. A
        // string a frame started holding after remark stays unmarked until
        // the sweep cursor clears it. Collect only this thread's active
        // roots (snap_mode 0 already limited the snapshot). Do not touch
        // g_inc_root_scan_segs — that belongs to the Idle chunked scan.
        // The step shades these only while Sweeping; the Marking walk is
        // unused and stays off the 10k-fiber path.
        TwRootSet* self_cur = t_tw_cur;
        TwRootSet* self_def = t_tw_default.seg;
        if (self_cur) {
            collect_tw_root_segment(self_cur->frames, self_cur->results, self_cur->vecs,
                                    self_cur->spans, envs, held);
        }
        if (self_def && self_def != self_cur)
            collect_tw_root_segment(self_def->frames, self_def->results, self_def->vecs,
                                    self_def->spans, envs, held);
        envs.reserve(stw.snapshot.size() * 2 + 16);
        for (const auto& sp : stw.snapshot) {
            TwRootSet* set = sp.get();
            if (set == self_cur || set == self_def || !tw_segment_markable_at(set, stw.epoch))
                continue;
            if (set->dead.load(std::memory_order_acquire))
                continue;
            collect_tw_root_segment(set->frames, set->results, set->vecs, set->spans, envs, held);
        }
        std::vector<std::int64_t> ir_roots;
        if (local_ir_drivers > 0)
            (void)ir_inflight::collect_closure_envs(ir_roots);
        if (ir_inflight::collect(ir_roots) > 0 || !ir_roots.empty()) {
            held.reserve(held.size() + ir_roots.size());
            for (const auto raw : ir_roots)
                held.push_back(types::EvalValue(raw));
        }
    }
    bool cycle_done = false;
    std::uint64_t cycle_gc_us = 0;
    const auto pace = gc_pace_config_5739();
    const std::uint64_t target_pause_us = inc_gc_slice_budget_us_5715();
    const std::uint64_t budget_us =
        (budget_override_us > 0) ? std::min(budget_override_us, target_pause_us) : target_pause_us;
    // Issue #5729: the incremental path is now the one that serves a
    // process-global request. Clear before the slice so a request arriving
    // during the mark survives; if the slice stands down, leave the request
    // for the next walker.
    const bool had_pending = aura_gc_pending_reclaim();
    if (had_pending)
        aura_gc_clear_pending_reclaim();
    // Issue #5761: a finished incremental cycle unlinks closures after the
    // parked threads are released. The freelist was settled inside the slice.
    TwSweepDeferred deferred_frees;
    const bool stepped = reclaim_tw_incremental_step(
        envs, held, trace_total_start_us, trace_total_wall_start_ms, budget_us, needs_roots,
        more_root_chunks, cycle_done, cycle_gc_us, &deferred_frees);
    if (had_pending && !stepped)
        aura_gc_note_pending_reclaim();
    const std::uint64_t slice_end_us = aura::gc_trace::now_steady_us();
    if (cycle_done)
        g_tw_registry_reclaims.fetch_add(1, std::memory_order_relaxed);
    const bool owe_deferred_trim = deferred_frees.closure_sweep.armed ||
                                   deferred_frees.frame_sweep.armed ||
                                   !deferred_frees.snap_ids.empty();
    if (stepped && tw_trim_pending_.exchange(false, std::memory_order_relaxed)) {
        // Issue #5761: the trim the previous cycle owed. Skip it when this
        // slice still has deferred frees; those pages are not free yet.
        if (owe_deferred_trim)
            tw_trim_pending_.store(true, std::memory_order_relaxed);
        else
            ::malloc_trim(0);
    } else if (stepped && cycle_done) {
        // Issue #5733: return glibc free pages. malloc_trim is not safe
        // against a concurrent malloc, so it stays inside the STW.
        // Releasing the safepoint first let fiber threads re-enter malloc
        // and corrupted the heap (#4758).
        const std::uint64_t trim_now_us = aura::gc_trace::now_steady_us();
        const std::uint64_t freed = tw_last_freed_.load(std::memory_order_relaxed);
        if (freed >= 512 &&
            trim_now_us - tw_last_trim_us_.load(std::memory_order_relaxed) >= 2000000) {
            tw_last_trim_us_.store(trim_now_us, std::memory_order_relaxed);
            if (owe_deferred_trim)
                tw_trim_pending_.store(true, std::memory_order_relaxed);
            else
                ::malloc_trim(0);
        }
    }
    // Issue #5761: lock the shards while the epoch still holds, then let
    // parked threads run and sweep one shard at a time.
    const bool closure_sweep_armed = deferred_frees.closure_sweep.armed;
    const bool frame_sweep_armed =
        deferred_frees.frame_sweep.armed || !deferred_frees.snap_ids.empty();
    const std::size_t frame_dead_count = deferred_frees.frame_sweep.dead.size();
    const std::uint64_t closure_sweep_start_us = aura::gc_trace::now_steady_us();
    const std::int64_t closure_sweep_wall_start_ms = aura::gc_trace::now_wall_ms();
    tw_closure_sweep_lock(deferred_frees);
    tw_frame_sweep_lock(deferred_frees);
    tw_stw_release(stw);
    tw_closure_sweep_run(deferred_frees);
    const std::uint64_t frame_sweep_start_us = aura::gc_trace::now_steady_us();
    const std::int64_t frame_sweep_wall_start_ms = aura::gc_trace::now_wall_ms();
    tw_frame_sweep_run(deferred_frees);
    tw_cap_snap_sweep_run(deferred_frees);
    // Issue #5819: run the fallback closure-stamp prune only after the env
    // shard locks are gone; while they were held it took closure shards in
    // the opposite order of the closure -> env acquisition above.
    (void)prune_closure_tenant_stamps();
    const std::uint64_t frame_sweep_end_us = aura::gc_trace::now_steady_us();
    tw_stw_end(stw);
    if (closure_sweep_armed) {
        aura::gc_trace::record_stw_phase("closures_after_stw", "tw_inc_gc", closure_sweep_start_us,
                                         aura::gc_trace::now_steady_us(),
                                         closure_sweep_wall_start_ms, aura::gc_trace::now_wall_ms(),
                                         0, deferred_frees.closures.size());
    }
    if (frame_sweep_armed) {
        aura::gc_trace::record_stw_phase("envframes_after_stw", "tw_inc_gc", frame_sweep_start_us,
                                         frame_sweep_end_us, frame_sweep_wall_start_ms,
                                         aura::gc_trace::now_wall_ms(), frame_dead_count,
                                         deferred_frees.snaps.size());
    }
    deferred_frees.snaps.clear();
    deferred_frees.closures.clear();
    if (stepped) {
        if (sched_mode == 0)
            gc_sched_yield_slices_total_.fetch_add(1, std::memory_order_relaxed);
        else if (sched_mode == 1)
            gc_sched_idle_slices_total_.fetch_add(1, std::memory_order_relaxed);
        const std::uint64_t live_rec =
            cycle_done ? tw_last_live_.load(std::memory_order_relaxed) : 0;
        const std::uint64_t freed_rec =
            cycle_done ? tw_last_freed_.load(std::memory_order_relaxed) : 0;
        aura::gc_trace::record_stw_phase("total", "tw_inc_gc", trace_total_start_us, slice_end_us,
                                         trace_total_wall_start_ms, aura::gc_trace::now_wall_ms(),
                                         live_rec, freed_rec);
        if (cycle_done) {
            aura_gc_set_scheduler_work_pending(false);
            if (sched_mode == 1 && freed_rec > 0)
                gc_sched_idle_reclaimed_total_.fetch_add(freed_rec, std::memory_order_relaxed);
            // malloc_trim already ran inside the STW window above.
            const std::uint64_t freed = freed_rec;
            const std::uint64_t total_cycle_us =
                cycle_gc_us > 0 ? cycle_gc_us : (slice_end_us - trace_total_start_us);
            // Issue #5744: pacer distinguishes sticky minor cycles from full
            // cycles so fast minor cycles keep their own EWMA and do not
            // skew full-cycle duty budgeting.
            if (gc_sticky_last_cycle_minor_.load(std::memory_order_relaxed)) {
                const std::uint64_t prev_m =
                    gc_pacer_ewma_minor_us_.load(std::memory_order_relaxed);
                const std::uint64_t next_m =
                    (prev_m == 0) ? total_cycle_us : ((prev_m * 3 + total_cycle_us) / 4);
                gc_pacer_ewma_minor_us_.store(next_m, std::memory_order_relaxed);
            } else {
                const std::uint64_t prev_ewma =
                    gc_pacer_ewma_cycle_us_.load(std::memory_order_relaxed);
                const std::uint64_t next_ewma =
                    (prev_ewma == 0) ? total_cycle_us : ((prev_ewma * 3 + total_cycle_us) / 4);
                gc_pacer_ewma_cycle_us_.store(next_ewma, std::memory_order_relaxed);
            }
            tw_last_mark_us_.store(
                static_cast<std::uint32_t>(std::min<std::uint64_t>(total_cycle_us, 0xFFFFFFFFu)),
                std::memory_order_relaxed);
            const std::uint64_t duty_factor =
                pace.enabled
                    ? static_cast<std::uint64_t>((100u - pace.target_cpu_pct) /
                                                 std::max<std::uint32_t>(1u, pace.target_cpu_pct))
                    : static_cast<std::uint64_t>(kTwPauseBudgetFactor);
            tw_next_mark_ok_us_.store(slice_end_us + total_cycle_us * duty_factor,
                                      std::memory_order_relaxed);
            // Adapt mark-assist stride smoothly: tighten under high-churn bursts,
            // relax back to kPacerMaxStride in steady state (#5739).
            std::uint64_t next_stride = kPacerMaxStride;
            if (pace.enabled && freed > live_rec && freed > 16384)
                next_stride = kPacerMinStride;
            else if (pace.enabled && freed * 2 > live_rec && freed > 8192)
                next_stride = 2048;
            gc_pacer_assist_stride_.store(next_stride, std::memory_order_relaxed);
        } else {
            aura_gc_set_scheduler_work_pending(true);
            const auto cur_allocs = file_heap_allocs_since_reclaim_.load(std::memory_order_relaxed);
            const auto cur_cl = tw_closure_allocs_.load(std::memory_order_relaxed);
            const std::uint64_t stride =
                pace.enabled ? gc_pacer_assist_stride_.load(std::memory_order_relaxed)
                             : kIncSliceAllocStride;
            inc_next_slice_alloc_.store(cur_allocs + stride, std::memory_order_relaxed);
            inc_next_slice_closure_.store(cur_cl + kIncSliceClosureStride,
                                          std::memory_order_relaxed);
            // Issue #5926: the next slice is due on the first of allocs,
            // closures or bytes. Base the byte stride on the reclaim window
            // the pacer installed; a large live set keeps a bounded step.
            const auto cur_bytes = file_heap_bytes_since_reclaim_.load(std::memory_order_relaxed);
            const auto byte_stride =
                kIncSliceByteStrideOf(file_heap_bytes_trigger_.load(std::memory_order_relaxed));
            inc_next_slice_bytes_.store(cur_bytes + byte_stride, std::memory_order_relaxed);
        }
    }
    if (sched_mode >= 0) {
        if (stepped)
            gc_sched_step_ran_total_.fetch_add(1, std::memory_order_relaxed);
        else
            gc_sched_step_stood_down_total_.fetch_add(1, std::memory_order_relaxed);
    }
    return stepped;
}

// Issue #4816: the tree-walker sweep without the allocation trigger, shared
// by the trigger above and an explicit (gc-heap) under --load. True = the
// mark/sweep ran; false = it stood down (gate held, uncertified body, knob).
bool Evaluator::reclaim_tw_unreachable_now() {
    // Issue #5927: test-only injection to prove the forced-reclaim flag is
    // reset by RAII when this call unwinds with std::bad_alloc.
    if (std::exchange(t_inject_badalloc_on_reclaim, false))
        throw std::bad_alloc();
    // Issue #4713: fiber segments certify through the process registry
    // (parked_epoch / kTwQuiescent), so reclaim runs with more than one
    // RUNNING fiber thread.
    // Issue #5754: PLAIN threads inside the walker certify the same way now
    // (TwRootSet::plain_walking, parked at the node-entry safepoint), so the
    // #2738 plain-walker stand-down is gone from both tree-walker sweeps: a
    // fiber churning garbage while the main thread runs a busy loop used to
    // never reclaim anything. A plain walker that does not reach a safepoint
    // inside the budget makes tw_stw_begin time out, as a fiber body does.
    // Issue #4747: a body running IR on another thread is the sibling hole:
    // its live IR frames are thread-local roots this collector cannot mark,
    // so it stands down for that body class.
    // Issue #4768: assert the sweep gate BEFORE the stand-down read (see
    // aura_gc_sweep_try_begin): a body that starts now is either visible to
    // the read below or waits in aura_fiber_body_enter until the sweep ends.
    struct SweepGate4768 {
        bool held;
        SweepGate4768()
            : held(aura_gc_sweep_try_begin()) {}
        ~SweepGate4768() {
            if (held)
                aura_gc_sweep_end();
        }
        SweepGate4768(const SweepGate4768&) = delete;
        SweepGate4768& operator=(const SweepGate4768&) = delete;
        SweepGate4768(SweepGate4768&&) = delete;
        SweepGate4768& operator=(SweepGate4768&&) = delete;
    } sweep_gate_4768;
    if (!sweep_gate_4768.held)
        return false;
    // #4758/#5294: an in-flight (eval ...) / codec decode has not published
    // its FlatAST or closure to the walker roots; stand down and leave the
    // request pending for the next walker.
    if (codec_inflight_roots::collection_blocked()) {
        aura_gc_note_pending_reclaim();
        return false;
    }
    // Issue #4768: snapshot BEFORE the stand-down read; a sibling body that
    // starts walking after this point mints newborn ids the release must keep.
    aura_gc_sweep_publish_closure_hi(closure_id_watermark());
    // Issue #4915: only FOREIGN IR drains stand this sweep down. A drain on
    // this thread's own stack (force-soa runs (define x (f ...)) through the
    // IR bridge, so a whole tree-walked program can sit under one suspended
    // IR caller) publishes its frames, cells and closure envs through the
    // thread-local ir_inflight providers collected below. #4747 used the
    // plain count, so under force-soa this sweep never ran: closures and
    // cells grew by thousands per step (the IR driver's own sweep roots every
    // env frame, #4790, so it cannot recycle them) and every mutate:rebind
    // scanned all of them. Bodies inside a fiber keep the #4747 rule: a
    // fiber can yield inside IR and resume on another worker, so its
    // provider entry does not prove the drain is still here.
    const int local_ir_drivers = ir_inflight::distinct_drivers();
    const int foreign_ir_drains = aura_ir_active_drains_total() - local_ir_drivers;
    // #4758: a fiber body does not sweep while a plain parent is parked in
    // fiber:join. #5754 keeps a sweep running against a walking plain
    // segment, and #5274 still lets a plain thread sweep a parked body.
    // #4768: a running CLI body stays uncertified, so a busy mutator stands
    // down. #5761: the idle accept-slice collector (t_tw_blocked_wait_collect)
    // is the exception — it holds STW across the free.
    const bool uncertified_blocks =
        !t_tw_blocked_wait_collect && aura_fiber_bodies_uncertified_other() > 0;
    // Issue #5925: local IR drivers are collectable on this thread (see the
    // incremental gate); only a foreign drain stands the full sweep down.
    if (foreign_ir_drains > 0 ||
        (local_ir_drivers > 0 && aura_fiber_current_id() != 0 &&
         aura_scheduler_fibers_pinned() == 0) ||
        uncertified_blocks || aura_fiber_spawn_starting() > 0 ||
        (aura_fiber_body_active() != 0 && aura_tw_plain_parked_now() > 0)) {
        aura_gc_note_pending_reclaim();
        return false;
    }
    // Issue #4768: same knob, same point as the IR-side sweep: after the
    // trigger and after the stand-down checks. Both halves now mean what the
    // knob says they mean; the skip counters are the probe that BOTH were
    // disarmed (query:reclaim-off-skips).
    if (::aura::config::raw(::aura::config::Key::AURA_GC_RECLAIM_OFF) != nullptr) {
        tw_closure_allocs_.store(0, std::memory_order_relaxed);
        reset_file_heap_allocs_since_reclaim();
        // A disarmed collector cannot serve the process-global request; do
        // not leave every walker retrying it.
        aura_gc_clear_pending_reclaim();
        aura_gc_reclaim_off_note_tw_skip();
        return false;
    }
    const std::uint64_t trace_total_start_us = aura::gc_trace::now_steady_us();
    const std::int64_t trace_total_wall_start_ms = aura::gc_trace::now_wall_ms();
    TwStwHandle stw;
    const bool stw_ok = tw_stw_begin(stw, tw_stw_wait_budget());
    if (stw.requested)
        tw_stw_wait_budget_note(stw.timed_out);
    if (stw.timed_out) {
        // Issue #5761: every parked thread was stopped for this wait too.
        aura::gc_trace::record_stw_phase("safepoint_timeout", "tw_reclaim", trace_total_start_us,
                                         aura::gc_trace::now_steady_us(), trace_total_wall_start_ms,
                                         aura::gc_trace::now_wall_ms());
    }
    if (!stw_ok) {
        // Issue #4713: a running body did not park inside the budget (or
        // another collector owns the epoch). Do not retry at the very next
        // opcode — that would stall every back-edge behind the same body for
        // a full budget each time. Postpone by one trigger interval instead.
        if (stw.requested)
            file_heap_allocs_since_reclaim_.store(0, std::memory_order_relaxed);
        return false;
    }
    // This sweep is the one the process-global request waited for. Clear at
    // the commit point (after the gate and stand-down checks): a request that
    // arrives while the mark runs sets the flag again and survives for the
    // next walker.
    aura_gc_clear_pending_reclaim();
    aura::gc_trace::record_stw_phase("safepoint", "tw_reclaim", trace_total_start_us,
                                     aura::gc_trace::now_steady_us(), trace_total_wall_start_ms,
                                     aura::gc_trace::now_wall_ms());
    // Issue #5732: bill the pause budget the mark+sweep CPU only. The
    // safepoint wait above spins with other threads under load, so counting
    // it made a 30 us mark look like 10 ms and skipped sweeps a step needed.
    const std::uint64_t cpu_mark_start_us = thread_cpu_us_5732();
    std::vector<const Env*> envs;
    std::vector<types::EvalValue> held;
    TwRootSet* self_cur = t_tw_cur;
    TwRootSet* self_def = t_tw_default.seg;
    if (self_cur) {
        envs.reserve(self_cur->frames.size() * 2 + 4);
        collect_tw_root_segment(self_cur->frames, self_cur->results, self_cur->vecs,
                                self_cur->spans, envs, held);
    }
    if (self_def && self_def != self_cur)
        collect_tw_root_segment(self_def->frames, self_def->results, self_def->vecs,
                                self_def->spans, envs, held);
    // Issue #4713: every registered fiber segment is parked at a safepoint (or
    // quiescent) for the length of this epoch, so marking it here cannot race
    // the owner's push/pop. This replaces #4706's parked-only set — a RUNNING
    // fiber is covered too.
    for (const auto& sp : stw.snapshot) {
        TwRootSet* set = sp.get();
        if (set == self_cur || set == self_def || !tw_segment_markable_at(set, stw.epoch))
            continue;
        if (set->dead.load(std::memory_order_acquire))
            continue;
        collect_tw_root_segment(set->frames, set->results, set->vecs, set->spans, envs, held);
        g_tw_registry_cross_marks.fetch_add(1, std::memory_order_relaxed);
    }
    // Issue #4617: the symmetric direction of #4481. IR code that calls a
    // tree-walked file-level procedure by name is suspended mid-frame while
    // this sweep runs (the callee's eval loop reaches this point). The
    // caller's IR locals/args, linear slots, cell contents and const
    // string/keyword caches are live but are not in g_tw_*: without them the
    // sweep freed the caller's vectors and pairs, so a local vector read
    // length 0 and a local list's cells read (). The provider is installed
    // by IRInterpreter::drain_call_stack; a plain tree-walked program has
    // none on the stack and pays one empty vector.
    std::vector<std::int64_t> ir_roots;
    if (local_ir_drivers > 0)
        (void)ir_inflight::collect_closure_envs(ir_roots);
    if (ir_inflight::collect(ir_roots) > 0 || !ir_roots.empty()) {
        held.reserve(held.size() + ir_roots.size());
        for (const auto raw : ir_roots)
            held.push_back(types::EvalValue(raw));
    }
    // Issue #5923: the full reclaim aborts the incremental cycle only after
    // its own stand-down guards commit (inside reclaim_tw_unreachable).
    // Aborting here discarded a viable cycle when the full mark refused.
    // Issue #5761: dead snapshots and closures are unlinked under the epoch
    // and freed below, after tw_stw_end, so the parked threads do not wait
    // on those frees.
    TwSweepDeferred deferred_frees;
    const bool swept = reclaim_tw_unreachable(envs, held, &deferred_frees);
    const std::uint64_t mark_end_us = aura::gc_trace::now_steady_us();
    g_tw_registry_reclaims.fetch_add(1, std::memory_order_relaxed);
    if (tw_trim_pending_.exchange(false, std::memory_order_relaxed)) {
        // Issue #5761: the trim an earlier epoch owed; its deferred frees
        // have run since, so this trim returns their pages.
        ::malloc_trim(0);
    } else if (swept) {
        // Issue #5733: the objects are free, but a long-running server still
        // pays the glibc high-water in RSS (measured: a 60 s live-core run
        // returns 28 MB on the first malloc_trim). Trim at most every 2 s and
        // only after a sweep that freed at least 512 objects, so a small
        // collection does not pay a full heap walk. Stay inside the STW:
        // malloc_trim races any thread already back in malloc (#4758).
        const std::uint64_t trim_now_us = aura::gc_trace::now_steady_us();
        const std::uint64_t freed = tw_last_freed_.load(std::memory_order_relaxed);
        if (freed >= 512 &&
            trim_now_us - tw_last_trim_us_.load(std::memory_order_relaxed) >= 2000000) {
            tw_last_trim_us_.store(trim_now_us, std::memory_order_relaxed);
            // Issue #5761: a trim now would run before the deferred frees
            // below and miss their pages; owe it to the next epoch instead.
            if (deferred_frees.snaps.empty() && deferred_frees.snap_ids.empty() &&
                !deferred_frees.closure_sweep.armed && !deferred_frees.frame_sweep.armed)
                ::malloc_trim(0);
            else
                tw_trim_pending_.store(true, std::memory_order_relaxed);
        }
    }
    // Issue #5761: the closure shards are locked inside the epoch, the
    // parked fibers released, then the registry is swept shard by shard
    // while they run. The collect mutex is held until that sweep is done.
    tw_closure_sweep_lock(deferred_frees);
    // Issue #5761: the env-frame clear follows the same pattern (shards
    // locked inside the epoch, swept after the release).
    tw_frame_sweep_lock(deferred_frees);
    // Issue #4713: release every parked fiber only after the sweep.
    tw_stw_release(stw);
    const std::uint64_t cl_sweep_start_us = aura::gc_trace::now_steady_us();
    const std::int64_t cl_sweep_wall_start_ms = aura::gc_trace::now_wall_ms();
    const bool cl_sweep = deferred_frees.closure_sweep.armed;
    tw_closure_sweep_run(deferred_frees);
    const std::uint64_t ef_sweep_start_us = aura::gc_trace::now_steady_us();
    const std::int64_t ef_sweep_wall_start_ms = aura::gc_trace::now_wall_ms();
    const bool ef_sweep = deferred_frees.frame_sweep.armed || !deferred_frees.snap_ids.empty();
    const std::size_t ef_dead = deferred_frees.frame_sweep.dead.size();
    tw_frame_sweep_run(deferred_frees);
    tw_cap_snap_sweep_run(deferred_frees);
    // Issue #5819: no env shard is held here; the prune's closure shard
    // locks must not nest under env -> closure.
    (void)prune_closure_tenant_stamps();
    const std::uint64_t ef_sweep_end_us = aura::gc_trace::now_steady_us();
    tw_stw_end(stw);
    if (cl_sweep) {
        // Issue #5761: not a stop — only threads that touch a locked shard
        // waited — but kept visible next to the pause it came out of.
        aura::gc_trace::record_stw_phase("closures_after_stw", "tw_reclaim", cl_sweep_start_us,
                                         aura::gc_trace::now_steady_us(), cl_sweep_wall_start_ms,
                                         aura::gc_trace::now_wall_ms(), 0,
                                         deferred_frees.closures.size());
    }
    if (ef_sweep) {
        // Issue #5761: not a stop either; live = frames cleared, freed =
        // capture snapshots unlinked.
        aura::gc_trace::record_stw_phase("envframes_after_stw", "tw_reclaim", ef_sweep_start_us,
                                         ef_sweep_end_us, ef_sweep_wall_start_ms,
                                         aura::gc_trace::now_wall_ms(), ef_dead,
                                         deferred_frees.snaps.size());
    }
    if (swept) {
        // Issue #5732: feed the pause budget and report the live/freed
        // counts the mark actually saw (the trace used to say 0/0).
        const std::uint64_t mark_us = thread_cpu_us_5732() - cpu_mark_start_us;
        tw_last_mark_us_.store(
            static_cast<std::uint32_t>(std::min<std::uint64_t>(mark_us, 0xFFFFFFFFu)),
            std::memory_order_relaxed);
        tw_next_mark_ok_us_.store(mark_end_us + mark_us * kTwPauseBudgetFactor,
                                  std::memory_order_relaxed);
        aura::gc_trace::record_stw_phase("total", "tw_reclaim", trace_total_start_us, mark_end_us,
                                         trace_total_wall_start_ms, aura::gc_trace::now_wall_ms(),
                                         tw_last_live_.load(std::memory_order_relaxed),
                                         tw_last_freed_.load(std::memory_order_relaxed));
    }
    // Issue #5761: the deferred frees run here, after the pause was billed
    // above, so the pause budget sees the stop-the-world cost only.
    deferred_frees.snaps.clear();
    deferred_frees.closures.clear();
    return swept;
}

void Evaluator::collect_tw_inflight_roots(std::vector<types::EvalValue>& out) {
    // Issue #4481: TW-side in-flight roots for reclaim_file_mode_unreachable.
    // The IR-loop sweep runs at instruction boundaries that can be nested
    // inside a live TW evaluation (e.g. aot:reload / c-load under
    // hot-strategy:register!), and its extra_roots covered only IR
    // call_stack_ locals/args — TW call envs and pinned arg vectors were
    // invisible, so runtime-created closures referenced only from a TW pair
    // chain were treated as unreachable and erased ("cannot call: value",
    // #4481 reopen). Same-thread roots only, mirroring
    // maybe_reclaim_tw_unreachable's collection.
    for (const auto& fr : tw_frames()) {
        if (fr.current && *fr.current) {
            for (const auto& b : (*fr.current)->bindings())
                out.push_back(b.second);
            for (const auto& b : (*fr.current)->bindings_symid())
                out.push_back(b.second);
        }
        if (fr.tail) {
            if (const auto& tail = *fr.tail) { // #4936: checked optional
                for (const auto& b : tail->bindings())
                    out.push_back(b.second);
                for (const auto& b : tail->bindings_symid())
                    out.push_back(b.second);
            }
        }
        if (!fr.pinned)
            continue;
        for (const auto& p : *fr.pinned) {
            if (!p)
                continue;
            for (const auto& b : p->bindings())
                out.push_back(b.second);
            for (const auto& b : p->bindings_symid())
                out.push_back(b.second);
        }
    }
    for (const EvalResult* r : tw_results()) {
        if (r && *r)
            out.push_back(**r);
    }
    for (const auto* many : tw_vecs()) {
        if (!many)
            continue;
        for (const auto& v : *many)
            out.push_back(v);
    }
    for (const auto& sp : tw_spans()) {
        if (!sp.data)
            continue;
        const auto n = sp.count();
        for (std::size_t i = 0; i < n; ++i)
            out.push_back(sp.data[i]);
    }
    // Issue #4713: same for another fiber's segment — its envs and pins are
    // live for an IR-side sweep too. Segments are parked for the length of
    // the epoch, so the read cannot race the owner's push/pop; a body that
    // does not park inside the (longer) budget is skipped rather than raced.
    {
        TwStwHandle stw;
        if (tw_stw_begin(stw, kTwStwInflightBudget)) {
            TwRootSet* self_cur = t_tw_cur;
            TwRootSet* self_def = t_tw_default.seg;
            for (const auto& sp : stw.snapshot) {
                TwRootSet* set = sp.get();
                if (set == self_cur || set == self_def || !tw_segment_markable_at(set, stw.epoch))
                    continue;
                if (set->dead.load(std::memory_order_acquire))
                    continue;
                collect_tw_root_values(set->frames, set->results, set->vecs, set->spans, out);
            }
            tw_stw_end(stw);
        }
    }
}

// Issue #5057: the EnvId side of collect_tw_inflight_roots. Same segment
// set the value collector walks -- this thread's current segment, its
// default segment, and every registered fiber segment parked for the STW
// epoch -- but the Env objects themselves, so the file-mode sweep can root
// their parent_id and cap-snapshot source frames. A fiber parked between
// yields still holds Envs whose frames are live; missing them let the
// frame sweep freelist a live capture frame and alias the binding (CI face:
// "cannot call: loop" in the 32-fiber churn).
void Evaluator::collect_tw_inflight_envs(std::vector<const Env*>& out) {
    std::vector<types::EvalValue> ignored;
    TwRootSet* self_cur = t_tw_cur;
    TwRootSet* self_def = t_tw_default.seg;
    if (self_cur)
        collect_tw_root_segment(self_cur->frames, self_cur->results, self_cur->vecs,
                                self_cur->spans, out, ignored);
    if (self_def && self_def != self_cur)
        collect_tw_root_segment(self_def->frames, self_def->results, self_def->vecs,
                                self_def->spans, out, ignored);
    TwStwHandle stw;
    if (tw_stw_begin(stw, kTwStwInflightBudget)) {
        for (const auto& sp : stw.snapshot) {
            TwRootSet* set = sp.get();
            if (set == self_cur || set == self_def || !tw_segment_markable_at(set, stw.epoch))
                continue;
            if (set->dead.load(std::memory_order_acquire))
                continue;
            collect_tw_root_segment(set->frames, set->results, set->vecs, set->spans, out, ignored);
        }
        tw_stw_end(stw);
    }
}

// Issue #4568: file and stdin eval never enter IRInterpreter::run_function.
// Record before the body runs. TLS keeps the row after this returns, so
// the TCO `continue` below can still note while-edges on the callee.
static void feedback_enter_call(std::uint64_t cid, std::string_view name, const EvalValue* args,
                                std::uint32_t nargs) {
    const auto* key =
        aura::core::pointer_from_address_bits<const void*>(static_cast<std::uintptr_t>(cid) + 1u);
    feedback::note_call_current(static_cast<std::uint32_t>(cid));
    auto argc = nargs;
    if (argc > feedback::kMaxUserArgs)
        argc = feedback::kMaxUserArgs;
    auto fb = feedback::enter_named(key, name, argc);
    if (!fb.on || !fb.row || !args)
        return;
    for (std::uint32_t i = 0; i < argc; ++i) {
        const EvalValue& v = args[i];
        std::uint8_t lat = feedback::kOther;
        if (is_int(v))
            lat = feedback::kFixnum;
        else if (is_float(v))
            lat = feedback::kFloat;
        feedback::note_arg(fb.row, 0, i, 0, lat);
    }
}

// Issue #5838 + #4568: fast epoch-gated feedback check for hot closures.
// Once both caller and callee rows have cooled (after the 64-entry warmup),
// hot calls skip feedback_enter_call with one epoch load + TLS pointer check.
static inline void feedback_enter_call_hot_5838(std::uint64_t cid, std::string_view name,
                                                const EvalValue* args, std::uint32_t nargs,
                                                std::uint64_t& fb_cooled_epoch) {
    const std::uint64_t ep = feedback::detail::table().epoch.load(std::memory_order_acquire);
    const auto* cur = feedback::detail::tls_slot().cur;
    if (fb_cooled_epoch == ep && (cur == nullptr || cur->known_off)) [[likely]]
        return;
    feedback_enter_call(cid, name, args, nargs);
    const auto* key =
        aura::core::pointer_from_address_bits<const void*>(static_cast<std::uintptr_t>(cid) + 1u);
    if (feedback::known_off(key))
        fb_cooled_epoch = ep;
}

namespace {

    struct FfiApplyHandleProbe {
        FFIRuntime* rt = nullptr;
        const std::vector<void*>* oh = nullptr;
    };

    bool ffi_apply_handle_probe(void* ctx, std::uint64_t packed, std::string_view tag, void*& ptr) {
        auto* c = static_cast<FfiApplyHandleProbe*>(ctx);
        return c->rt->live_tagged_handle(*c->oh, packed, tag, ptr);
    }

    // Issue #4551 / #4597. Sentences stay exact: arity, stale opaque, Handle:<tag>.
    std::string ffi_marshal_reject_message(std::string_view name, const auto& marshalled,
                                           std::span<const int> arg_types,
                                           std::span<const EvalValue> args) {
        if (marshalled.arity_mismatch) {
            return std::format("c-func {}: expected {} argument{}, got {}", name, arg_types.size(),
                               arg_types.size() == 1 ? "" : "s", args.size());
        }
        const auto bi = static_cast<std::size_t>(marshalled.bad_arg);
        if (marshalled.bad_stale) {
            return std::format("c-func {}: argument {}: stale opaque (the slot was recycled)", name,
                               bi + 1);
        }
        if (marshalled.bad_kind == 5) {
            return std::format(
                "c-func {}: argument {}: This argument must be an `{}` handle, got {}", name,
                bi + 1, marshalled.bad_tag, aura::compiler::pure::ffi_value_kind_name(args[bi]));
        }
        return std::format("c-func {}: argument {}: expected {}, got {}", name, bi + 1,
                           aura::compiler::pure::ffi_kind_name(marshalled.bad_kind),
                           aura::compiler::pure::ffi_value_kind_name(args[bi]));
    }

} // namespace

namespace {

    // Issue #4690: apply_closure returns optional, so a Diagnostic raised
    // inside a thunk (closure-form while) used to vanish. Park it here.
    // The while primitive stops without calling apply_closure again, and
    // the prim call site returns the parked diagnostic. Any other primitive
    // clears it, so a soft nullopt stays a soft miss.
    thread_local std::optional<aura::diag::Diagnostic> pending_apply_diagnostic;

    void clear_pending_apply_diagnostic() noexcept {
        pending_apply_diagnostic.reset();
    }

    void park_pending_apply_diagnostic(aura::diag::Diagnostic d) {
        pending_apply_diagnostic = std::move(d);
    }

    std::optional<aura::diag::Diagnostic> take_pending_apply_diagnostic() {
        if (!pending_apply_diagnostic)
            return std::nullopt;
        auto out = std::move(*pending_apply_diagnostic);
        pending_apply_diagnostic.reset();
        return out;
    }

    // Common case is an empty park: one thread_local check, no name compare.
    // Issue #5308: a map/filter/fold callback hits the walker C-stack guard
    // and apply_closure turns that diagnostic into an error value so try can
    // catch it. display then prints the value and the oneshot eval succeeds,
    // so the file runner never resumes onto the IR heap the way a direct
    // call of the same function does. Re-raise the walker's own diagnostic
    // (kind, raw message, "fiber=") and let the file root stamp the form.
    EvalResult finish_prim_call(std::string_view name, EvalValue value) {
        if (!pending_apply_diagnostic)
            return value;
        const bool depth_5308 =
            pending_apply_diagnostic->kind == aura::diag::ErrorKind::InternalError &&
            pending_apply_diagnostic->message.starts_with("recursion depth exceeded") &&
            pending_apply_diagnostic->message.find("fiber=") != std::string::npos;
        if (name == "while" || depth_5308) {
            auto diag = std::move(*pending_apply_diagnostic);
            pending_apply_diagnostic.reset();
            return std::unexpected(std::move(diag));
        }
        pending_apply_diagnostic.reset();
        return value;
    }

} // namespace

// Issue #4624: the diagnostic the last apply_closure parked when the
// closure body RAISED one. A caller that must fail loudly on a raised
// diagnostic (the IR faces) takes it here; a caller that propagates the
// error value apply_closure returns does not need it.
std::optional<aura::diag::Diagnostic> Evaluator::take_raised_diagnostic() {
    return take_pending_apply_diagnostic();
}

void Evaluator::park_raised_diagnostic(aura::diag::Diagnostic d) {
    park_pending_apply_diagnostic(std::move(d));
}

// Issue #5699: the integer loop calls a PURE aura_ext primitive in place.
// BLOCKING (offload pool) and FIBER_AWARE (wait_fd) rows keep apply_closure.
std::optional<Evaluator::ExtInlineCallee>
Evaluator::ext_inline_callee(ClosureId cid) const noexcept {
    if (!types::is_ffi_closure_id(cid))
        return std::nullopt;
    const auto fidx = types::ffi_closure_id_index(cid);
    if (fidx >= ffi_runtime_.func_count())
        return std::nullopt;
    const auto& ff = ffi_runtime_.func_at(static_cast<std::size_t>(fidx));
    if (ff.convention != 1 || ff.fn_ptr == nullptr)
        return std::nullopt;
    if ((ff.flags & AURA_EXT_PURE) == 0 ||
        (ff.flags & (AURA_EXT_BLOCKING | AURA_EXT_FIBER_AWARE)) != 0)
        return std::nullopt;
    return ExtInlineCallee{ff.fn_ptr, ff.ext_nargs};
}

// apply_closure — looks up closures_, foreign functions, or IR bridge
std::optional<EvalValue> Evaluator::apply_closure(ClosureId cid, std::span<const EvalValue> args) {
    // Issue #4467: drop a message left by a caller that did not take it.
    // Issue #4690: same for a diagnostic the previous apply parked.
    clear_pending_user_arity();
    clear_pending_apply_diagnostic();
    // Issue #252: closure dual-path observability. Bump the
    // total counter on every call. The path-specific counters
    // (ffi / tw / bridge / ir) are bumped in each branch.
    // The IR path (runtime_closures_) bumps the ir counter
    // via the shared metrics pointer (set by service.ixx).
    // Issue #1918: EDSL apply_closure hot path uses EnvFrame SoA +
    // dual-epoch checks (no AoS pointer-chasing for live closures).
    // Issue #2259 / #2616: hot-path invariant probe (zero assert cost under NDEBUG);
    // tag tests on args use pure is_* helpers — never classify_eval_value_tag (atomics).
    AURA_HOT_RECORD();
    types::note_value_tag_hot_path();
    note_soa_apply_5520(*this);
    // Issue #3688: do not eval_flat a half-green body when IR/JIT would
    // refuse typed-entry at this depth. Soft/Off: one hard-face load.
    if (production_eval_flat_commit_readiness_refuse(
            static_cast<CompilerMetrics*>(compiler_metrics_)))
        return std::nullopt;
    // Issue #3626 (#252/#3421 residual): process-wide fetch_add on every
    // apply is I1 eval tax under the production pack — the dashboard
    // counter rode inter-core coherency on the shared entry. Soft/unit
    // keep the dual-path counter; production pack + NDEBUG compiles it
    // out (AURA_HOT_RECORD remains the sampled observe arm). #3421
    // densify refuse + dispatch below unchanged; the FFI arm stays with
    // #3602.
#if !defined(NDEBUG) || !defined(AURA_PRODUCTION_PACK)
    if (compiler_metrics_) {
        auto* m = static_cast<struct CompilerMetrics*>(compiler_metrics_);
        m->closure_calls_total.fetch_add(1, std::memory_order_relaxed);
    }
#endif
    // Check for foreign function closure (Issue #4532: the FFI namespace
    // bit — the old raw `cid < func_count()` space collided with TW
    // closure ids once func_count() passed a TW closure's id).
    if (types::is_ffi_closure_id(cid)) {
        if (compiler_metrics_) {
            auto* m = static_cast<struct CompilerMetrics*>(compiler_metrics_);
            m->closure_ffi_calls.fetch_add(1, std::memory_order_relaxed);
        }
        const auto fidx = types::ffi_closure_id_index(cid);
        if (fidx < ffi_runtime_.func_count()) {
            auto& ff = ffi_runtime_.func_at(static_cast<std::size_t>(fidx));
            void* fn_ptr = ff.fn_ptr;
            int ret_type = ff.ret_type;
            auto& arg_types = ff.arg_types;

            // Issue #5699: aura_ext primitives pass tagged words. Branch
            // before marshal so a c-func row stays on the unboxed path.
            if (ff.convention == 1) {
                // Issue #5903: an error argument is the result. The C
                // function does not run, so its arity or type message
                // cannot replace the cause. No ext:func is an observer
                // (error? and display are primitives). A zero-arity
                // call given an error returns that error.
                for (const EvalValue& arg : args) {
                    if (is_error(arg) && !is_string(arg))
                        return arg;
                }
                if (args.size() != static_cast<std::size_t>(ff.ext_nargs))
                    return make_arith_type_error("ext call: arity mismatch");
                if (args.size() > 32)
                    return make_arith_type_error("ext call: arity is too large");
                std::int64_t words[32] = {};
                for (std::size_t index = 0; index < args.size(); ++index)
                    words[index] = args[index].val;
                std::int64_t raw = 0;
                char err_buf[256];
                err_buf[0] = '\0';
                // Issue #5702: a BLOCKING primitive runs on the offload pool
                // and parks this fiber; fiber:cancel returns 'cancelled now.
                if ((ff.flags & AURA_EXT_BLOCKING) != 0) {
                    const int rc = aura_ext_invoke_blocking(fn_ptr, words, args.size(), &raw,
                                                            err_buf, sizeof err_buf);
                    if (rc == 1) {
                        (void)aura_fiber_cancel_take_current();
                        return intern_symbol("cancelled");
                    }
                    if (rc != 0)
                        return make_arith_type_error(
                            err_buf[0] != '\0' ? err_buf : "error: extension call failed");
                    return types::EvalValue{raw};
                }
                if (aura_ext_invoke(fn_ptr, words, args.size(), 0, &raw, err_buf, sizeof err_buf) !=
                    0) {
                    return make_arith_type_error(
                        err_buf[0] != '\0' ? err_buf : "error: extension call failed");
                }
                return types::EvalValue{raw};
            }

            // Issue #146 Phase 5: FFI marshalling is now a pure
            // function (aura::compiler::pure::ffi_marshal_args_pure)
            // that takes all dependencies as spans. The legacy
            // stateful loop above has been replaced with a single
            // call to the pure version; the FFI dispatch (calling
            // the function pointer below) stays in this function
            // because it depends on the per-FFI function pointer
            // from ffi_runtime_.
            ::aura::compiler::StringPoolView string_heap_view(string_heap_);
            std::span<void* const> opaque_heap_view(opaque_heap_.data(), opaque_heap_.size());
            // Issue #4597: Handle:<tag> probe. The context dies with this call.
            FfiApplyHandleProbe handle_probe_ctx{&ffi_runtime_, &opaque_heap_};
            auto marshalled = aura::compiler::pure::ffi_marshal_args_pure(
                args, arg_types, string_heap_view, opaque_heap_view,
                ffi_runtime_.opaque_generations(), ff.arg_handle_tags,
                aura::compiler::pure::FfiHandleProbe{&handle_probe_ctx, ffi_apply_handle_probe});
            // Issue #4551 / #4597: kind, arity, stale opaque, Handle:<tag>.
            if (!marshalled.ok())
                return make_arith_type_error(
                    ffi_marshal_reject_message(ff.name, marshalled, arg_types, args));

            // Issue #3602: FFI arm shares the #3421 densify-stale refuse.
            // The TW/IR arms hard-refuse; this return path marshaled +
            // called native with no consult. Reuses closure_stale_returns
            // + compiler_root_dangling_prevented via the shared note
            // helper. Soft / objects_moved==0: two relaxed loads, then
            // proceed (same quiet shape as #3421).
            if (production_ffi_apply_densify_hard_refuse(arena_, fn_ptr, arg_types, marshalled,
                                                         static_cast<const void*>(this))) {
                note_apply_closure_densify_hard_refuse(
                    static_cast<struct CompilerMetrics*>(compiler_metrics_), *this);
                return std::nullopt;
            }

            std::int64_t result_i = 0;

            // Issue #4531: per DECLARED slot class — integer-class slots
            // (Int / String / Opaque) go to the integer registers in
            // declared order, Float slots to the SSE registers in declared
            // order; the result register follows the declared return type
            // (xmm0 for Float, rax otherwise). Issue #4553: the marshaler
            // fills ic / dc in the same pass (no second loop, no 6-arg cap);
            // integer-class slots past the registers go on the stack.
            const auto* ffi_ic = marshalled.ic.data();
            const auto* ffi_dc = marshalled.dc.data();
            const int ffi_ni = marshalled.ni;
            const int ffi_nd = marshalled.nd;
            // Issue #5720: track external FFI call blocking duration when running inside a fiber.
            const bool track_ffi_block = aura::perf_obs::current_fiber_id() != 0;
            std::string ffi_prim_name;
            if (track_ffi_block) {
                ffi_prim_name = "ffi:";
                ffi_prim_name += ff.name;
            }
            aura::perf_obs::FiberBlockScope ffi_block_scope(aura::perf_obs::BlockCategory::Blocking,
                                                            ffi_prim_name, track_ffi_block);
            if (ret_type == 2) {
                return types::make_float(aura::compiler::pure::ffi_call_by_class<double>(
                    fn_ptr, ffi_ic, ffi_dc, ffi_ni, ffi_nd));
            }
            {
                result_i = aura::compiler::pure::ffi_call_by_class<std::int64_t>(
                    fn_ptr, ffi_ic, ffi_dc, ffi_ni, ffi_nd);
                if (ret_type == 3 && result_i != 0) {
                    // String return: char* → string_heap
                    auto s = aura::core::pointer_from_address_bits<const char*>(
                        static_cast<std::uintptr_t>(static_cast<std::intptr_t>(result_i)));
                    // Issue #1397: size() read + emplace_back() must be atomic
                    // (fiber:spawn shares Evaluator across threads).
                    {
                        std::scoped_lock lock(alloc_storage_lock_);
                        auto sidx = string_heap_.mint(s ? s : "");
                        return types::make_string(sidx);
                    }
                }
                if (ret_type == 4) {
                    // Opaque: store pointer in opaque_heap_, return OpaqueRef.
                    // Issue #4386: feature-on takes alloc_storage_lock_ then the
                    // rewrite map and does not enqueue the element address.
                    auto* raw = aura::core::pointer_from_address_bits<void*>(
                        static_cast<std::uintptr_t>(result_i));
                    const bool moving_gate = aura::ast::moving_compact_feature_enabled() != 0;
                    bool cover_ok = false;
                    std::uint64_t oi = 0;
                    {
                        std::unique_lock<std::recursive_mutex> moving_alloc(alloc_storage_lock_,
                                                                            std::defer_lock);
                        std::unique_lock<std::mutex> moving_rewrite(densify_rewrite_mu_,
                                                                    std::defer_lock);
                        if (moving_gate) {
                            moving_alloc.lock();
                            moving_rewrite.lock();
                            raw = densify_rewrite_lookup_locked_(raw);
                        }
                        oi = ffi_runtime_.mint_opaque_slot(opaque_heap_, raw);
                        if (oi == ~std::uint64_t{0}) {
                            const auto slot = static_cast<std::uint32_t>(opaque_heap_.size());
                            opaque_heap_.push_back(raw);
                            ffi_runtime_.note_appended_opaque(opaque_heap_);
                            oi = types::pack_opaque_index(slot, 0);
                        }
                        // Issue #3022 / #3057 / #3274 / #3533: FFI return may alias
                        // an arena-tracked object (densify-tracked). Under production
                        // Moving the alias joins the pin/slot/EXEMPT triad via
                        // slot-rewrite cover (stable value slot, not this element)
                        // + #3210 canary fail-closed backstop; Soft/Off falls back
                        // to EXEMPT (zero extra). Required + no slot fail-closes
                        // at create (no live untracked ptr).
                        // GENERAL_OBJECT_PIN_EXEMPT: ffi-return-external
                        // note_ffi_opaque_alias_densify_cover (via required helper)
                        const auto si = types::opaque_slot_index(oi);
                        void** slot = si < opaque_heap_.size() ? &opaque_heap_[si] : nullptr;
                        cover_ok = aura::ast::opaque_heap_element_cover_or_required_fail(
                            raw, slot, "ffi-return-external", /*enqueue_slot=*/!moving_gate);
                        if (!cover_ok)
                            ffi_runtime_.abandon_opaque_slot(opaque_heap_, oi);
                    }
                    if (!cover_ok) {
                        auto es = push_string_heap("opaque-heap-pin-required");
                        auto eidx = primitives_detail::push_error_cause(error_values_,
                                                                        types::make_string(es));
                        return types::make_error(eidx);
                    }
                    return types::make_opaque(oi);
                }
                // Issue #4483: a C long outside the fixnum domain used to
                // trip make_int's contract (SIGABRT, uncatchable). Promote
                // like every other out-of-domain integer (#4462).
                return types::make_int_or_promote(result_i);
            }
        }
        return std::nullopt;
    }

    // Try tree-walker closures first
    // Issue #145 P0 follow-up + Wave2: shared lock on closures_mtx_
    // for lookup + lifetime gate + copy in ONE critical section.
    // Pre-Wave2 did copy, unlock, then revalidate_closure_snapshot
    // (second lock + hash find). Folding lifetime into the first
    // hold removes one shared_mutex acquire per apply on the happy
    // path; post-materialize revalidate still covers GC/erase races.
    // Issue #3832: epoch-local TLS cache — hot apply under N workers
    // skips process-wide closures_mtx_ on hit; miss falls back to the
    // Wave2 shared_lock path and refills TLS. Densify window_seq +
    // closures_apply_epoch_ invalidate; tombstone / densify-stale
    // refuse unchanged.
    Closure cl_copy;
    bool cl_found = false;
    bool tombstoned = false;
    if (try_apply_closure_tls_lookup(*this, cid, cl_copy, tombstoned)) {
        cl_found = true;
    } else if (!tombstoned) {
        note_apply_closure_mtx_lookup();
        std::shared_lock<std::shared_mutex> rlock(closures_shards_[closures_shard_index(cid)].mu);
        auto it = closures_shards_[closures_shard_index(cid)].map.find(cid);
        if (it != closures_shards_[closures_shard_index(cid)].map.end()) {
            // Issue #1926 / #1929 / #3021: refuse tombstoned entries
            // under lock before copying (apply/use-site protocol —
            // same skip as scan_skip_freed).
            if (!closure_apply_use_site_ok(it->second)) {
                tombstoned = true;
            } else {
                cl_copy = it->second;
                cl_found = true;
                store_apply_closure_tls(*this, cid, cl_copy);
            }
        }
    }
    // Issue #5122: bracket the call with the live CCT probe. No-op unless
    // AURA_BUS_CCT=1; the callee identity is its body node (or name hash
    // for an IR-only closure).
    const std::uint64_t cct_mid = !cl_found ? 0
                                            : (cl_copy.body_id != aura::ast::NULL_NODE
                                                   ? static_cast<std::uint64_t>(cl_copy.body_id)
                                                   : aura::cct::mix_name(cl_copy.name));
    aura::cct::Scope cct_scope(cct_mid, cl_found ? cl_copy.body_id : 0);
    // Issue #3210: cl_copy.flat / cl_copy.pool are stack copies — closures_
    // is unordered_map so &cl.flat is not a lasting void** slot. Note as
    // observe-only canaries for the apply window so concurrent Moving
    // densify (fiber steal × compact) fail-closes if they would go stale.
    // JIT/FFI apply sites use the same RAII. Soft / !moving_compact_enabled:
    // ctor is one atomic load (no mutex).
    // Issue #4066: bind under the inventory mutex rewrites a densify-old
    // stack copy to last_object_remap_ before the note is visible, and
    // blocks across recycle so the address noted is the one eval derefs.
    // Issue #4765: the registry pointers as copied, before the moving-live
    // bind below (the race-window revalidate compares against them).
    const aura::ast::FlatAST* const snap_flat_4765 = cl_copy.flat;
    const aura::ast::StringPool* const snap_pool_4765 = cl_copy.pool;
    // Issue #5520: bind flat + pool under ONE inventory lock and unnote both
    // in one dtor lock (the single-pointer forms took the process-wide
    // mutex four times with two O(n) finds per callback).
    aura::ast::TemporaryMovingLivePtrCanary2 tmp_pair_5520;
    aura::ast::ASTArena* live_arena = cl_copy.owner_arena != nullptr ? cl_copy.owner_arena : arena_;
    {
        void* flat_in = cl_copy.flat;
        void* pool_in = cl_copy.pool;
        void* flat_out = flat_in;
        void* pool_out = pool_in;
        bool flat_noted = false;
        bool pool_noted = false;
        if (live_arena != nullptr)
            live_arena->bind_temporary_moving_live_ptr2(flat_in, pool_in, &flat_out, &flat_noted,
                                                        &pool_out, &pool_noted);
        else
            aura::ast::bind_temporary_moving_live_ptr_any_arena2(
                flat_in, pool_in, &flat_out, &flat_noted, &pool_out, &pool_noted);
        cl_copy.flat = static_cast<aura::ast::FlatAST*>(flat_out);
        cl_copy.pool = static_cast<aura::ast::StringPool*>(pool_out);
        tmp_pair_5520.own_noted_pair(flat_noted ? flat_out : nullptr,
                                     pool_noted ? pool_out : nullptr);
    }
    CompilerMetrics* metrics =
        compiler_metrics_ ? static_cast<CompilerMetrics*>(compiler_metrics_) : nullptr;
    if (tombstoned) {
        g_closure_view_dangling_prevented_total.fetch_add(1, std::memory_order_relaxed);
        if (metrics) {
            metrics->closure_view_dangling_prevented_total.store(
                g_closure_view_dangling_prevented_total.load(std::memory_order_relaxed),
                std::memory_order_relaxed);
            metrics->closure_stale_returns.fetch_add(1, std::memory_order_relaxed);
        }
        bump_compiler_root_dangling_prevented();
        return std::nullopt;
    }
    if (cl_found) {
        // Issue #5700: the closure's package sits above the caller. Root (0)
        // must be pushed so evolved code does not keep a package underneath.
        // The same id already on top is not a second package.
        PackageFrame package_frame(*this, cl_copy.package_frame, true);
        // Issue #5819: never run the body as the caller's package.
        if (package_frame.exceeded())
            return make_typed_error(package_depth_exceeded_message(cl_copy.package_frame),
                                    aura::diag::ErrorKind::InternalError);
        return apply_closure_tw(cid, args, cl_copy, snap_flat_4765, snap_pool_4765, metrics);
    }

    // Try IR bridge (local-map miss). Issue #1511: still go through
    // dual-check helper (provenance=null → no local epoch to check;
    // bridge_calls metric still bumped; IR path has its own checks).
    if (closure_bridge_) {
        CompilerMetrics* metrics =
            compiler_metrics_ ? static_cast<CompilerMetrics*>(compiler_metrics_) : nullptr;
        return invoke_closure_bridge_checked(*this, closure_bridge_, cid, args, metrics,
                                             /*provenance=*/nullptr);
    }

    return std::nullopt;
}

std::optional<EvalValue> Evaluator::apply_closure_tw(ClosureId cid, std::span<const EvalValue> args,
                                                     Closure& cl_copy,
                                                     const aura::ast::FlatAST* snap_flat_4765,
                                                     const aura::ast::StringPool* snap_pool_4765,
                                                     CompilerMetrics* metrics) {
    if (metrics)
        metrics->closure_tw_calls.fetch_add(1, std::memory_order_relaxed);
    // Issue #2129: apply dual-check when closure carries linear_state.
    // Fail → bump linear_runtime_violation + safe fallback / reject.
    if (cl_copy.linear_state != 0 && metrics) {
        metrics->linear_apply_dual_check_total.fetch_add(1, std::memory_order_relaxed);
        const auto cur_ver = defuse_version_.load(std::memory_order_acquire);
        std::uint64_t frame_ver = cur_ver;
        if (cl_copy.env_id != NULL_ENV_ID) {
            std::shared_lock<std::shared_mutex> env_rlock(env_frames_mtx_);
            if (cl_copy.env_id < env_frames_.size())
                frame_ver = env_frames_[cl_copy.env_id].version_;
        }
        const bool lin_ok = validate_linear_ownership_state(
            cl_copy.linear_state, frame_ver, cur_ver, cl_copy.bridge_epoch, current_bridge_epoch(),
            &metrics->linear_validate_bridge_epoch_drift_total);
        if (!lin_ok) {
            metrics->linear_apply_dual_check_reject_total.fetch_add(1, std::memory_order_relaxed);
            metrics->linear_runtime_violation_total.fetch_add(1, std::memory_order_relaxed);
            metrics->linear_violations_caught_total.fetch_add(1, std::memory_order_relaxed);
            metrics->linear_deopt_on_mismatch_total.fetch_add(1, std::memory_order_relaxed);
            metrics->compiler_closure_safe_fallbacks.fetch_add(1, std::memory_order_relaxed);
            if (auto bridged = invoke_closure_bridge_checked(*this, closure_bridge_, cid, args,
                                                             metrics, &cl_copy))
                return bridged;
            return std::nullopt;
        }
    }
    {
        std::optional<EvalValue> done;
        if (apply_closure_must_deopt(cid, args, cl_copy, metrics, done))
            return done;
    }
    if (closure_needs_safe_fallback(*this, cl_copy, metrics)) {
        std::optional<EvalValue> done;
        if (apply_closure_safe_fallback(cid, args, cl_copy, metrics, done))
            return done;
    }
    return apply_closure_eval_body(cid, args, cl_copy, snap_flat_4765, snap_pool_4765, metrics);
}

bool Evaluator::apply_closure_must_deopt(ClosureId cid, std::span<const EvalValue> args,
                                         Closure& cl_copy, CompilerMetrics* metrics,
                                         std::optional<EvalValue>& out) {
    // Issue #2128: MustDeoptBeforeNextCall — force safe path; never
    // silently eval pre-reemit body after a failed live remount.
    // Issue #2578 / #2581: when body AST is still live (module / tree-
    // walker closures after unimpacted rebind), soft-recover like #2569
    // instead of poisoning bridge_epoch=0 (which emptied capture Env
    // and unbound private free-vars e.g. orch-yield-safe).
    if (cl_copy.must_deopt_before_next_call) {
        // Issue #3421: densify-old + production → MustDeopt refuse.
        // Do not #2569-style restamp and do not remount onto native.
        if (production_apply_closure_densify_hard_refuse(arena_, cl_copy,
                                                         static_cast<const void*>(this))) {
            if (metrics)
                metrics->compiler_closure_safe_fallbacks.fetch_add(1, std::memory_order_relaxed);
            note_apply_closure_densify_hard_refuse(metrics, *this);
            out = std::nullopt;
            return true;
        }
        // Issue #3681: production refuses to wash MustDeopt. The flag
        // is set by expire_stale_live_closures_ after the facade
        // invalidated this define (mutate×reemit without a densify
        // window — the #3421 refuse above does not fire when nothing
        // moved), and falling through to eval_flat would run the
        // pre-reemit body. Keep the flag SET, poison the bridge epoch
        // so dual-path also refuses stale views, try the IR bridge,
        // refuse. AC4 parity: JIT
        // aura_closure_dispatch_native_checked already leaves native on
        // MustDeopt. Soft/Off keeps the #2578/#2581 recover below (one
        // production probe; zero extra when it reads 0).
        if (aura::compiler::typed_audit::production_defaults_active()) {
            if (metrics) {
                metrics->compiler_closure_safe_fallbacks.fetch_add(1, std::memory_order_relaxed);
                metrics->closure_safe_fallback_apply_count_total.fetch_add(
                    1, std::memory_order_relaxed);
            }
            {
                std::unique_lock<std::shared_mutex> wlock(
                    closures_shards_[closures_shard_index(cid)].mu);
                bump_closures_apply_epoch(); // Issue #3832
                auto it = closures_shards_[closures_shard_index(cid)].map.find(cid);
                if (it != closures_shards_[closures_shard_index(cid)].map.end()) {
                    // keep must_deopt_before_next_call SET — do not wash.
                    it->second.bridge_epoch = 0;
                    cl_copy = it->second;
                } else {
                    cl_copy.bridge_epoch = 0;
                }
            }
            if (auto bridged = invoke_closure_bridge_checked(*this, closure_bridge_, cid, args,
                                                             metrics, &cl_copy)) {
                out = bridged;
                return true;
            }
            out = std::nullopt;
            return true;
        }
        const bool body_live_md = cl_copy.flat && cl_copy.pool &&
                                  cl_copy.body_id != aura::ast::NULL_NODE &&
                                  cl_copy.body_id < cl_copy.flat->size();
        bool env_terminal_md = false;
        if (cl_copy.env_id != NULL_ENV_ID) {
            if (!is_valid_env_id(cl_copy.env_id))
                env_terminal_md = true;
            else {
                std::shared_lock<std::shared_mutex> rlock(env_frames_mtx_);
                if (cl_copy.env_id < env_frames_.size() &&
                    env_frames_[cl_copy.env_id].version_ == INVALID_VERSION)
                    env_terminal_md = true;
            }
        }
        if (body_live_md && !env_terminal_md) {
            {
                std::unique_lock<std::shared_mutex> wlock(
                    closures_shards_[closures_shard_index(cid)].mu);
                bump_closures_apply_epoch(); // Issue #3832
                auto it = closures_shards_[closures_shard_index(cid)].map.find(cid);
                if (it != closures_shards_[closures_shard_index(cid)].map.end()) {
                    it->second.must_deopt_before_next_call = false;
                    stamp_closure_bridge_epoch(it->second);
                    cl_copy = it->second;
                } else {
                    cl_copy.must_deopt_before_next_call = false;
                    stamp_closure_bridge_epoch(cl_copy);
                }
            }
            // Issue #4072: do not refresh_stale_frame_in_walk
            // (apply_closure_must_deopt_soft_2581). Washing version_
            // then materialize_call_env would eval_flat the old capture.
            if (metrics) {
                metrics->must_deopt_force_deopt_success_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
                metrics->live_closure_epoch_restamp_total.fetch_add(1, std::memory_order_relaxed);
                metrics->compiler_closure_safe_fallbacks.fetch_add(1, std::memory_order_relaxed);
            }
            // Fall through to materialize + eval_flat with restamped epochs.
        } else {
            {
                std::unique_lock<std::shared_mutex> wlock(
                    closures_shards_[closures_shard_index(cid)].mu);
                bump_closures_apply_epoch(); // Issue #3832
                auto it = closures_shards_[closures_shard_index(cid)].map.find(cid);
                if (it != closures_shards_[closures_shard_index(cid)].map.end() &&
                    it->second.must_deopt_before_next_call) {
                    it->second.must_deopt_before_next_call = false;
                    // Poison bridge so dual-path also refuses stale views.
                    it->second.bridge_epoch = 0;
                    cl_copy = it->second;
                    if (metrics)
                        metrics->must_deopt_force_deopt_success_total.fetch_add(
                            1, std::memory_order_relaxed);
                } else if (metrics) {
                    metrics->must_deopt_force_deopt_success_total.fetch_add(
                        1, std::memory_order_relaxed);
                }
            }
            if (metrics) {
                metrics->compiler_closure_safe_fallbacks.fetch_add(1, std::memory_order_relaxed);
                metrics->closure_safe_fallback_apply_count_total.fetch_add(
                    1, std::memory_order_relaxed);
            }
            if (auto bridged = invoke_closure_bridge_checked(*this, closure_bridge_, cid, args,
                                                             metrics, &cl_copy)) {
                out = bridged;
                return true;
            }
            if (metrics)
                metrics->must_deopt_force_deopt_fail_total.fetch_add(1, std::memory_order_relaxed);
            out = std::nullopt;
            return true;
        }
        return false;
    }
    return false;
}

bool Evaluator::apply_closure_safe_fallback(ClosureId cid, std::span<const EvalValue> args,
                                            Closure& cl_copy, CompilerMetrics* metrics,
                                            std::optional<EvalValue>& out) {
    // Issue #681: epoch + EnvFrame version pre-check before
    // materialize_call_env (live closure across post-mutate inval).
    if (metrics) {
        metrics->compiler_closure_safe_fallbacks.fetch_add(1, std::memory_order_relaxed);
        // Issue #1509: safe fallback apply (bridge re-path or refuse).
        metrics->closure_safe_fallback_apply_count_total.fetch_add(1, std::memory_order_relaxed);
        // Issue #1525: multi-fiber safe fallback tally.
        metrics->multifiber_safe_fallback_total.fetch_add(1, std::memory_order_relaxed);
    }
    // Issue #2569: soft-recover unimpacted tree-walker closures after
    // global bridge/defuse epoch bumps from mutate:rebind / set-code of
    // *other* defines. If flat/pool/body are still addressable and the
    // EnvFrame is not terminally INVALID, re-stamp epochs and proceed
    // with eval_flat — do not require IR bridge (top-level helpers
    // often have none). Missing flat still goes through bridge/refuse.
    // Do not require flat->is_valid(gen): workspace COW gen bumps must
    // not kill unrelated eval-arena closures.
    // Issue #3421: production + densify-old is not recoverable —
    // restamp is not remap. Soft / no-move keep the recover below.
    if (production_apply_closure_densify_hard_refuse(arena_, cl_copy,
                                                     static_cast<const void*>(this))) {
        note_apply_closure_densify_hard_refuse(metrics, *this);
        out = std::nullopt;
        return true;
    }
    // Issue #3681: production + this closure's define was dirtied
    // this epoch (v2 dirty flag via is_define_dirty_fn_ — the same
    // surface the production facade publishes for set-body/rebind)
    // → epoch-stale must not recover onto the pre-reemit body
    // either. Rebind of *other* defines keeps the #2569/#2578
    // recover below (AC2); lambdas (empty name) are not
    // define-bound and keep the recover.
    if (aura::compiler::typed_audit::production_defaults_active() && !cl_copy.name.empty() &&
        is_define_dirty_fn_ && is_define_dirty_fn_(cl_copy.name)) {
        if (metrics) {
            metrics->compiler_closure_safe_fallbacks.fetch_add(1, std::memory_order_relaxed);
            metrics->closure_safe_fallback_apply_count_total.fetch_add(1,
                                                                       std::memory_order_relaxed);
        }
        if (auto bridged = invoke_closure_bridge_checked(*this, closure_bridge_, cid, args, metrics,
                                                         &cl_copy)) {
            out = bridged;
            return true;
        }
        if (metrics)
            metrics->closure_stale_returns.fetch_add(1, std::memory_order_relaxed);
        bump_compiler_root_dangling_prevented();
        out = std::nullopt;
        return true;
    }
    const bool body_live = cl_copy.flat && cl_copy.pool &&
                           cl_copy.body_id != aura::ast::NULL_NODE &&
                           cl_copy.body_id < cl_copy.flat->size();
    // Terminal = OOB/NULL frame id, or frame.version_ == INVALID_VERSION.
    // Version-stale alone is refreshable (refresh_stale_frame_in_walk).
    bool env_terminal = false;
    if (cl_copy.env_id != NULL_ENV_ID) {
        if (!is_valid_env_id(cl_copy.env_id))
            env_terminal = true;
        else {
            std::shared_lock<std::shared_mutex> rlock(env_frames_mtx_);
            if (cl_copy.env_id < env_frames_.size() &&
                env_frames_[cl_copy.env_id].version_ == INVALID_VERSION)
                env_terminal = true;
        }
    }
    // Issue #2578: allow soft-recover even when must_deopt was set —
    // clear it and restamp (module free-vars survive unimpacted rebind).
    if (body_live && !env_terminal) {
        {
            std::unique_lock<std::shared_mutex> wlock(
                closures_shards_[closures_shard_index(cid)].mu);
            bump_closures_apply_epoch(); // Issue #3832
            auto it = closures_shards_[closures_shard_index(cid)].map.find(cid);
            if (it != closures_shards_[closures_shard_index(cid)].map.end()) {
                it->second.must_deopt_before_next_call = false;
                stamp_closure_bridge_epoch(it->second);
                cl_copy = it->second;
            } else {
                cl_copy.must_deopt_before_next_call = false;
                stamp_closure_bridge_epoch(cl_copy);
            }
        }
        // Issue #4072: do not refresh_stale_frame_in_walk
        // (apply_closure_soft_recover_2569). materialize_call_env
        // returns an empty Env while version_ stays behind defuse.
        if (metrics) {
            metrics->live_closure_epoch_restamp_total.fetch_add(1, std::memory_order_relaxed);
        }
        // Fall through to materialize + eval_flat with restamped epochs.
    } else {
        // Issue #1511: dual-check + EnvFrame re-stamp at bridge entry.
        if (auto bridged = invoke_closure_bridge_checked(*this, closure_bridge_, cid, args, metrics,
                                                         &cl_copy)) {
            out = bridged;
            return true;
        }
        if (metrics)
            metrics->closure_stale_returns.fetch_add(1, std::memory_order_relaxed);
        bump_compiler_root_dangling_prevented();
        out = std::nullopt;
        return true;
    }
    return false;
}

std::optional<EvalValue>
Evaluator::apply_closure_eval_body(ClosureId cid, std::span<const EvalValue> args, Closure& cl_copy,
                                   const aura::ast::FlatAST* snap_flat_4765,
                                   const aura::ast::StringPool* snap_pool_4765,
                                   CompilerMetrics* metrics) {
    // Issue #145 Phase 2.3 — materialize the call env from
    // the SoA arena (env_frames_[cl.env_id]) -- legacy cl.env pointer path removed in P0.
    // materialize_call_env now takes env_frames_mtx_
    // internally (Issue #145 P0 follow-up — env_frames_
    // deque map-array reallocation race under fiber:spawn).
    Env ne = materialize_call_env(cl_copy);
    ne.set_primitives(&primitives_);
    // materialize_call_env returns a default Env (owner_=nullptr) for
    // no-capture closures; set owner so eval_flat's primitive dispatch
    // (eval_env.owner()->bump_primitive_call_count()) has a valid this.
    ne.set_owner(this);

    // Issue #145 / #1482 restore: set the pool so bind_symid can
    // mirror lambda params into the string-keyed bindings_ array
    // (so body code's lookup(name) still finds them). Prefer the
    // closure-captured pool; fall back to canonical_pool().
    if (cl_copy.pool)
        ne.set_pool(cl_copy.pool);
    else if (auto* cp = canonical_pool())
        ne.set_pool(cp);
    // Issue #4467: reject a short or long argument list before bind.
    // The overlap bind left an unread parameter unbound and dropped
    // extras. nullopt stays InvalidClosure; the pending message is
    // the arity diagnostic for a caller that has a source location.
    if (user_arity_mismatch(cl_copy.params.size(), cl_copy.dotted, args.size())) {
        set_pending_user_arity(
            user_arity_message(cl_copy.name, cl_copy.params.size(), cl_copy.dotted, args.size()));
        return std::nullopt;
    }
    // Issue #5532: the three binding arrays grow once per parameter.
    ne.reserve_bindings(cl_copy.params.size());
    if (cl_copy.dotted) {
        // Dotted rest param: bind named params, collect rest into list
        std::size_t named_count = cl_copy.params.size() - 1;
        for (std::size_t i = 0; i < named_count && i < args.size(); ++i)
            ne.bind_symid(cl_copy.params[i], args[i]); // Issue #145: SymId
        // Collect remaining args into a pair list for the rest param.
        // Issue #4733: mint_pair holds alloc_storage_lock_ across the
        // size+append+index. A raw pairs_.push_back here let two fiber
        // bodies read the same size (shared cons cell: another fiber's
        // argument / "car: not a pair") or race the vector growth
        // (vector::reserve length_error / heap corruption).
        types::EvalValue rest = make_void();
        for (std::size_t i = args.size(); i > named_count; --i) {
            const auto pid = mint_pair(args[i - 1], rest, /*check_quota=*/false);
            rest = make_pair(pid);
        }
        ne.bind_symid(cl_copy.params.back(), rest);
    } else {
        for (std::size_t i = 0; i < cl_copy.params.size() && i < args.size(); ++i)
            ne.bind_symid(cl_copy.params[i], args[i]); // Issue #145: SymId
    }
    if (cl_copy.flat) {
        // Issue #223: check if the closure's bridge is stale
        // (arena was reset, or major mutation invalidated the
        // captured flat*/pool*). If stale, the flat*/pool*
        // are dangling — invalidate the closure (return
        // nullopt) so the caller can re-bridge from the new
        // arena. The body_source re-parse fallback is a
        // future slice (requires parser integration).
        {
            // Issue #1287 / #1558 / #1655: race-window dual-check after
            // materialize_call_env — never eval through stale flat*/pool*
            // or EnvFrame after concurrent mutate / steal / GC compact.
            // (closure_needs_safe_fallback already ran; mutation may race
            // between that check and eval_flat.)
            //
            // Issue #1655: race-window path now uses closure_is_epoch_stale
            // (file-local helper) as the single source of truth for the
            // epoch-stale predicate. Replaces the previous inline
            // `bridge_stale || env_stale` check which left
            // closure_epoch_mismatch_fallback unconditional (bug: future
            // broadening of the predicate — e.g. adding a linear arm —
            // would silently inflate the metric). The body still gates
            // the envframe per-cause bump on env_stale separately to
            // preserve per-cause granularity.
            const bool env_stale =
                cl_copy.env_id != NULL_ENV_ID &&
                (is_env_frame_invalid(cl_copy.env_id) || is_env_frame_stale(cl_copy.env_id));
            // Issue #1926: second revalidate after materialize (GC/erase race).
            // Issue #4765: a sibling fiber's mutate:rebind + eval-current
            // soft-restamps every live closure's bridge_epoch
            // (expire_stale_live_closures_, #2569) between the copy and
            // this check. The body did not move: the fiber body closure
            // was refused (apply -> nullopt, fiber:join -> void). Adopt
            // the new stamp when only the epoch changed.
            bool restamped_4765 = false;
            if (cl_copy.bridge_epoch != 0) {
                std::shared_lock<std::shared_mutex> rl(
                    closures_shards_[closures_shard_index(cid)].mu);
                auto& sm = closures_shards_[closures_shard_index(cid)].map;
                auto lit = sm.find(cid);
                if (lit != sm.end()) {
                    const auto& live = lit->second;
                    if (live.lifetime_valid_for_views() &&
                        live.lifetime_version == cl_copy.lifetime_version &&
                        live.bridge_epoch != 0 && live.bridge_epoch != cl_copy.bridge_epoch &&
                        !live.must_deopt_before_next_call && live.flat == snap_flat_4765 &&
                        live.pool == snap_pool_4765 && live.body_id == cl_copy.body_id &&
                        live.env_id == cl_copy.env_id) {
                        cl_copy.bridge_epoch = live.bridge_epoch;
                        restamped_4765 = true;
                    }
                }
            }
            if (!restamped_4765 && !revalidate_closure_snapshot(cid, cl_copy)) {
                if (metrics) {
                    metrics->compiler_closure_safe_fallbacks.fetch_add(1,
                                                                       std::memory_order_relaxed);
                    metrics->closure_view_dangling_prevented_total.store(
                        g_closure_view_dangling_prevented_total.load(std::memory_order_relaxed),
                        std::memory_order_relaxed);
                    metrics->closure_stale_apply_count_total.fetch_add(1,
                                                                       std::memory_order_relaxed);
                    metrics->closure_race_caught_count_total.fetch_add(1,
                                                                       std::memory_order_relaxed);
                }
                bump_stale_closure_prevented();
                bump_compiler_root_dangling_prevented();
                return std::nullopt;
            }
            if (closure_is_epoch_stale(*this, cl_copy)) {
                if (metrics) {
                    metrics->compiler_closure_safe_fallbacks.fetch_add(1,
                                                                       std::memory_order_relaxed);
                    metrics->closure_bridge_epoch_safety_enforced.fetch_add(
                        1, std::memory_order_relaxed);
                    if (env_stale)
                        metrics->compiler_closure_envframe_stale_total.fetch_add(
                            1, std::memory_order_relaxed);
                    metrics->closure_stale_apply_count_total.fetch_add(1,
                                                                       std::memory_order_relaxed);
                    metrics->closure_safe_fallback_apply_count_total.fetch_add(
                        1, std::memory_order_relaxed);
                    metrics->closure_race_caught_count_total.fetch_add(1,
                                                                       std::memory_order_relaxed);
                    metrics->multifiber_mutate_races_detected_total.fetch_add(
                        1, std::memory_order_relaxed);
                    metrics->multifiber_safe_fallback_total.fetch_add(1, std::memory_order_relaxed);
                    record_epoch_stale_steal_caught(metrics);
                }
                // Issue #1485 / #1558 / #1632: race-window safety net for dual-epoch.
                bump_stale_closure_prevented();
                bump_closure_epoch_mismatch_fallback();
                bump_compiler_live_closure_stale_prevented();
                // Issue #2569: race-window soft-recover when body AST still live
                // (same policy as pre-materialize path).
                // Issue #3421: production densify-old must not restamp here
                // either — race recover would re-enter eval_flat.
                if (production_apply_closure_densify_hard_refuse(arena_, cl_copy,
                                                                 static_cast<const void*>(this))) {
                    note_apply_closure_densify_hard_refuse(metrics, *this);
                    return std::nullopt;
                }
                const bool race_body_live = cl_copy.flat && cl_copy.pool &&
                                            cl_copy.body_id != aura::ast::NULL_NODE &&
                                            cl_copy.body_id < cl_copy.flat->size();
                bool race_env_terminal = false;
                if (cl_copy.env_id != NULL_ENV_ID) {
                    if (!is_valid_env_id(cl_copy.env_id))
                        race_env_terminal = true;
                    else {
                        std::shared_lock<std::shared_mutex> rlock(env_frames_mtx_);
                        if (cl_copy.env_id < env_frames_.size() &&
                            env_frames_[cl_copy.env_id].version_ == INVALID_VERSION)
                            race_env_terminal = true;
                    }
                }
                if (race_body_live && !race_env_terminal) {
                    {
                        std::unique_lock<std::shared_mutex> wlock(
                            closures_shards_[closures_shard_index(cid)].mu);
                        bump_closures_apply_epoch(); // Issue #3832
                        auto it = closures_shards_[closures_shard_index(cid)].map.find(cid);
                        if (it != closures_shards_[closures_shard_index(cid)].map.end()) {
                            stamp_closure_bridge_epoch(it->second);
                            cl_copy = it->second;
                        } else {
                            stamp_closure_bridge_epoch(cl_copy);
                        }
                    }
                    // Issue #4072: do not refresh_stale_frame_in_walk
                    // (apply_closure_race_soft_recover_2569). The Env
                    // passed to eval_flat was already materialized
                    // without the unrefreshed capture.
                    if (metrics)
                        metrics->live_closure_epoch_restamp_total.fetch_add(
                            1, std::memory_order_relaxed);
                    // Continue to eval_flat below.
                } else {
                    // Issue #1511: dual-check + EnvFrame re-stamp at bridge entry.
                    if (auto bridged = invoke_closure_bridge_checked(*this, closure_bridge_, cid,
                                                                     args, metrics, &cl_copy))
                        return bridged;
                    if (metrics)
                        metrics->closure_stale_returns.fetch_add(1, std::memory_order_relaxed);
                    return std::nullopt;
                }
            }
        }
        // Issue #3849: production densify-old must refuse on the happy
        // path too — MustDeopt / safe_fallback / race arms already
        // consult; bridge-epoch-green went straight to eval_flat with
        // no resolve_object_remap / window / LCP gate. Soft/Off: helper
        // returns false when production defaults inactive (zero-cost).
        // Issue #3849 (happy-path refuse): full rationale above.
        if (production_apply_closure_densify_hard_refuse(arena_, cl_copy,
                                                         static_cast<const void*>(this))) {
            note_apply_closure_densify_hard_refuse(metrics, *this);
            return std::nullopt;
        }
        if (metrics)
            metrics->bridge_epoch_hit_count_.fetch_add(1, std::memory_order_relaxed);
        // Issue #4568: non-TCO callers (primitives, closure-form while).
        // The inline TCO arm records itself and does not reach here.
        {
            const auto nnote =
                std::min(args.size(), static_cast<std::size_t>(feedback::kMaxUserArgs));
            feedback_enter_call(cid, cl_copy.name, args.data(), static_cast<std::uint32_t>(nnote));
        }
        // Issue #5477 follow-up: hold a workspace body reader for the
        // whole applied body. The closure may have been fetched just
        // before a rebind published a new define (the stale-stamp case);
        // the reader makes that harmless by keeping the old body's node
        // slots out of the free list and out of the recycler. No epoch
        // abort: executing the body the closure actually names is the
        // rebind linearization point.
        struct ApplyWsReader {
            bool on = false;
            ~ApplyWsReader() {
                if (on)
                    aura::ast::FlatAST::exit_body_reader();
            }
        } apply_ws_reader;
        if (cl_copy.flat != nullptr && cl_copy.flat == workspace_flat_ &&
            !any_active_mutation_boundary() && !eval_current_holds_shared_pin()) {
            aura::ast::FlatAST::enter_body_reader();
            apply_ws_reader.on = true;
        }
        // Issue #5561: a reloaded host slot runs before the tree walker.
        // A miss falls through so the interpreter still reports the arity
        // error and runs the rebound body.
        if (!cl_copy.dotted && !cl_copy.must_deopt_before_next_call) {
            if (auto host = try_aot_host_slot(this, cl_copy.name.c_str(), args))
                return *host;
        }
        auto r = eval_flat(*cl_copy.flat, *cl_copy.pool, cl_copy.body_id, ne,
                           /*allow_file_diag_arm=*/false);
        if (r)
            return *r;
        // Issue #4690: keep the diagnostic. Callers that turn nullopt
        // into InvalidClosure, or the while primitive, take it.
        // Issue #4624: the body RAISED a diagnostic. A nullopt here made
        // every caller that applies a closure AS A CALLBACK read the
        // failure as no value: map consed (), filter dropped the element,
        // for-each went on to its own result and try never saw an error.
        // Surface the diagnostic as an error VALUE (the shape #4586
        // already propagates) so the caller propagates it and try can
        // catch it. The parked copy above still lets the #4690 while
        // face raise the diagnostic instead of returning the value.
        // Issue #5308: format() prefixes the kind ("internal error: ")
        // and a primitive error with no mark is a type error. A map /
        // filter / fold callback then dies as
        // "type error: internal error: recursion depth exceeded", and
        // the file runner does not resume onto the IR heap the way a
        // top-level call of the same function does. Keep the walker's
        // kind and the raw message so that resume still matches.
        const bool depth_5308 = r.error().kind == ErrorKind::InternalError &&
                                r.error().message.starts_with("recursion depth exceeded");
        const std::string diag_text = depth_5308 ? r.error().message : r.error().format();
        park_pending_apply_diagnostic(std::move(r.error()));
        if (depth_5308)
            return make_typed_error(diag_text, ErrorKind::InternalError);
        return primitives_detail::make_primitive_error(string_heap_, error_values_, diag_text,
                                                       primitive_error_counter_ptr());
    }
    return std::nullopt;
}

// ── ast_to_data: convert AST subtree to EvalValue data ───────
// Issue #4727: the datum flag marks a quoted-datum conversion. In datum
// context every identifier atom becomes an interned symbol (make_symbol);
// outside it (macro argument data, which eval_data_as_code consumes as
// code) the historical string materialization is kept.
EvalValue Evaluator::ast_to_data(const aura::ast::FlatAST& flat, const aura::ast::StringPool& pool,
                                 aura::ast::NodeId nid, bool datum) {
    if (nid == ast::NULL_NODE)
        return make_void();
    auto v = flat.get(nid);
    // Local helper: build (cons fn-name args)
    auto cd = [&](const std::string& fn, const EvalValue& args) -> EvalValue {
        // Issue #1397: size() read + push_back() + index return must be
        // atomic (fiber:spawn shares Evaluator across threads).
        std::scoped_lock lock(alloc_storage_lock_);
        // Issue #4727: a form head inside a quoted datum is an identifier
        // atom too, so it is a symbol there. Non-datum callers (macro data)
        // keep the string head eval_data_as_code matches on.
        EvalValue head = types::make_string(push_string_heap(fn));
        if (datum)
            head = intern_symbol(fn);
        auto pi = pairs_.size();
        pairs_.push_back({head, args});
        return types::make_pair(pi);
    };

    // Issue #5755: datum mode is what a legacy defmacro argument goes through
    // (#4759): the template result is printed with datum->string and re-read
    // as code. The binding-form encodings below - (let ("a" . 5) . body),
    // (lambda ("a") . body), (if c t . e), (define "f" . v) - are the private
    // shapes eval_data_as_code reads, not source. Re-read as code they lost
    // the bindings: (id (let ((a 5)) (+ a 1))) gave 1 instead of 6, and an
    // immediately applied lambda gave <unknown>. In datum mode build the
    // source-shaped list instead, one per node, so the re-read flat is the
    // same tree the caller wrote.
    if (datum) {
        const auto sym_5755 = [&](aura::ast::SymId id) -> EvalValue {
            return intern_symbol(pool.resolve(id));
        };
        const auto child_5755 = [&](std::size_t i) -> EvalValue {
            return ast_to_data(flat, pool, v.child(i), datum);
        };
        // Recurse first, then lock only for the pair pushes (#3703).
        const auto list_5755 = [&](const std::vector<EvalValue>& items,
                                   EvalValue tail) -> EvalValue {
            std::scoped_lock lock(alloc_storage_lock_);
            for (auto it = items.rbegin(); it != items.rend(); ++it) {
                const auto pi = pairs_.size();
                pairs_.push_back(Pair{*it, tail});
                tail = make_pair(pi);
            }
            return tail;
        };
        switch (v.tag) {
            case ast::NodeTag::IfExpr: {
                if (v.children.size() < 2)
                    break;
                std::vector<EvalValue> items{intern_symbol("if"), child_5755(0), child_5755(1)};
                // A missing else is NULL_NODE; printing it as () would turn
                // the re-read (if c t) into (if c t '()).
                if (v.children.size() > 2 && v.child(2) != ast::NULL_NODE)
                    items.push_back(child_5755(2));
                return list_5755(items, make_void());
            }
            case ast::NodeTag::Lambda: {
                // Bit 0 of int_value is the dotted-rest flag (add_lambda):
                // (lambda (a . rest) ...) and (lambda args ...).
                const bool dotted = (v.int_value & 1) != 0;
                std::vector<EvalValue> names;
                names.reserve(v.params.size());
                for (const auto pid : v.params)
                    names.push_back(sym_5755(pid));
                EvalValue params = make_void();
                if (dotted && !names.empty()) {
                    params = names.back();
                    names.pop_back();
                }
                params = list_5755(names, params);
                std::vector<EvalValue> items{intern_symbol("lambda"), params};
                if (!v.children.empty() && v.child(0) != ast::NULL_NODE)
                    items.push_back(child_5755(0));
                return list_5755(items, make_void());
            }
            case ast::NodeTag::Define:
            case ast::NodeTag::Set: {
                if (v.children.empty())
                    break;
                const auto* head = v.tag == ast::NodeTag::Define ? "define" : "set!";
                return list_5755({intern_symbol(head), sym_5755(v.sym_id), child_5755(0)},
                                 make_void());
            }
            case ast::NodeTag::Let:
            case ast::NodeTag::LetRec: {
                if (v.children.size() < 2)
                    break;
                const auto* head = v.tag == ast::NodeTag::LetRec ? "letrec" : "let";
                const auto body = child_5755(1);
                // (let () body) is parsed as a Let with no name (#4359).
                if (v.sym_id == ast::INVALID_SYM)
                    return list_5755({intern_symbol(head), make_void(), body}, make_void());
                const auto binding = list_5755({sym_5755(v.sym_id), child_5755(0)}, make_void());
                const auto bindings = list_5755({binding}, make_void());
                return list_5755({intern_symbol(head), bindings, body}, make_void());
            }
            default:
                break;
        }
    }

    switch (v.tag) {
        case ast::NodeTag::LiteralInt:
            // Issue #4490: #t / #f are LiteralInt 1/0 with the BoolLiteral
            // marker; quoted data must keep them booleans.
            if (v.marker == ast::SyntaxMarker::BoolLiteral)
                return types::make_bool(v.int_value != 0);
            // Issue #4635 follow-up: `()` is the empty list, not fixnum 0.
            if (v.marker == ast::SyntaxMarker::EmptyList)
                return make_void();
            return make_int_or_promote(v.int_value);
        case ast::NodeTag::LiteralFloat:
            return make_float(v.float_value);
        case ast::NodeTag::LiteralString: {
            // Issue #3703: intern by sym_id — the same hit path as eval_flat
            // LiteralString (#3401/#3457). Quote literals of the same sym_id
            // share one string_heap_ index (eq? true) without per-quote heap
            // growth or the Variable path's linear scan.
            {
                types::EvalValue cached{};
                if (string_intern_by_sym_.lookup(v.sym_id, cached))
                    return cached;
            }
            {
                aura::req_arena::GlobalAllocGuard global_intern_guard;
                auto name = std::string(pool.resolve(v.sym_id));
                auto idx = push_string_heap(std::move(name));
                auto val = make_string(idx);
                string_intern_by_sym_.set(v.sym_id, val);
                return val;
            }
        }
        case ast::NodeTag::Variable: {
            auto name = std::string(pool.resolve(v.sym_id));
            // Issue #4727: a quoted identifier atom is a SYMBOL, interned by
            // name in the evaluator-global table (not a string_heap_ entry).
            // SymId is pool-local, so the old string materialization split
            // the same name across a workspace layer and the caller program
            // (string_intern_by_sym_ keys on SymId) — eq? was #f and symbol?
            // was #f. Name interning holds identity across set-code /
            // eval-current / mutate:rebind and across the tree-walker and
            // tier faces alike.
            if (datum)
                return intern_symbol(name);
            // Issue #231 / #2568: dedup by content so two quote literals
            // of the same symbol produce the same string heap index.
            // Without this, `(eq? 'commit 'commit)` / `(eq? d 'skip)` fail
            // because each quote creates a fresh heap entry.
            // Issue #2568 root cause: short_str_cache_ was keyed with
            // name *after* std::move into string_heap_ (empty key "") —
            // every short symbol missed the cache. Key/insert before move.
            // Short path (≤6): O(1) cache. Longer: content index (#5146),
            // not a linear heap scan.
            // #2651: scan + append under alloc_storage_lock_. A fiber
            // apply and a host eval both intern here; an unlocked
            // size()/push_back pair corrupts the monotonic resource
            // and shows up later as a SIGSEGV in an unrelated
            // hashtable walk.
            std::scoped_lock lock(alloc_storage_lock_);
            if (name.size() <= 6) {
                auto it = short_str_cache_.find(name);
                if (it != short_str_cache_.end())
                    return it->second;
            } else if (const auto hit = string_heap_.find_content_locked(name);
                       hit != ::aura::compiler::LockedStringHeap::npos) {
                return make_string(static_cast<std::int64_t>(hit));
            }
            // Cache key must use name before move (empty-key bug #2568).
            aura::req_arena::GlobalAllocGuard global_intern_guard;
            const bool cache_short = name.size() <= 6;
            std::string key = cache_short ? name : std::string();
            const auto idx = static_cast<std::int32_t>(string_heap_.mint(std::move(name)));
            if (cache_short)
                short_str_cache_[key] = make_string(static_cast<std::int64_t>(idx));
            return make_string(static_cast<std::int64_t>(idx));
        }
        case ast::NodeTag::Call: {
            // Issue #4490: a quoted #( ... ) is parsed with the reserved
            // callee "#vector" — the datum is a real vector of the quoted
            // elements, not the list (vector ...).
            if (!v.children.empty()) {
                auto cv = flat.get(v.child(0));
                if (cv.tag == ast::NodeTag::Variable && pool.resolve(cv.sym_id) == "#vector") {
                    std::vector<EvalValue> elems;
                    elems.reserve(v.children.size() - 1);
                    for (std::size_t i = 1; i < v.children.size(); ++i)
                        elems.push_back(ast_to_data(flat, pool, v.child(i), datum));
                    const TwPinMany pin_elems(elems);
                    const auto vid = mint_vector(std::move(elems), /*check_quota=*/true);
                    if (vid == kFileHeapMintDenied)
                        return make_void();
                    return types::make_vector(vid);
                }
            }
            // Issue #3703: recurse WITHOUT alloc_storage_lock_ — the
            // evaluator-wide mutex must not be held across the ast_to_data
            // recursion (multi-fiber quote of disjoint lists serializes on
            // it). Lock only the pairs_.push_back slots (Issue #1397's
            // size+push atomicity is kept per slot).
            std::vector<EvalValue> items;
            items.reserve(v.children.size());
            for (auto it = v.children.rbegin(); it != v.children.rend(); ++it)
                items.push_back(ast_to_data(flat, pool, *it, datum));
            std::scoped_lock lock(alloc_storage_lock_);
            EvalValue tail = make_void();
            for (auto& item : items) {
                auto pair_idx = pairs_.size();
                pairs_.push_back(Pair{std::move(item), tail});
                tail = make_pair(pair_idx);
            }
            return tail;
        }
        case ast::NodeTag::Begin: {
            // Issue #3703: same unlocked-recursion shape as Call.
            std::vector<EvalValue> items;
            items.reserve(v.children.size());
            for (auto it = v.children.rbegin(); it != v.children.rend(); ++it)
                items.push_back(ast_to_data(flat, pool, *it, datum));
            std::scoped_lock lock(alloc_storage_lock_);
            EvalValue tail = make_void();
            for (auto& item : items) {
                auto pair_idx = pairs_.size();
                pairs_.push_back(Pair{std::move(item), tail});
                tail = make_pair(pair_idx);
            }
            return cd("begin", tail);
        }
        case ast::NodeTag::IfExpr: {
            auto cond =
                v.children.size() > 0 ? ast_to_data(flat, pool, v.child(0), datum) : make_void();
            auto then_b =
                v.children.size() > 1 ? ast_to_data(flat, pool, v.child(1), datum) : make_void();
            auto else_b =
                v.children.size() > 2 ? ast_to_data(flat, pool, v.child(2), datum) : make_void();
            // Issue #1397: lock across the two push_backs + make_pair calls
            // so the tail indices the IfExpr chain uses are stable.
            std::scoped_lock lock(alloc_storage_lock_);
            auto tail = make_pair(pairs_.size());
            pairs_.push_back({then_b, else_b});
            tail = make_pair(pairs_.size());
            pairs_.push_back({cond, tail});
            return cd("if", tail);
        }
        case ast::NodeTag::Lambda: {
            // Issue #1397: each push_back in the per-param loop + final body
            // push_back is atomic for stable returned pair index.
            std::scoped_lock lock(alloc_storage_lock_);
            EvalValue params_tail = make_void();
            for (auto it = v.params.rbegin(); it != v.params.rend(); ++it) {
                auto pname = std::string(pool.resolve(*it));
                auto pidx = push_string_heap(pname);
                auto pair_idx = pairs_.size();
                pairs_.push_back({make_string(pidx), params_tail});
                params_tail = make_pair(pair_idx);
            }
            auto body =
                v.children.empty() ? make_void() : ast_to_data(flat, pool, v.child(0), datum);
            auto tail = make_pair(pairs_.size());
            pairs_.push_back({params_tail, body});
            return cd("lambda", tail);
        }
        case ast::NodeTag::Define: {
            auto name_str = std::string(pool.resolve(v.sym_id));
            // Issue #1397: size() + push_back for both string_heap_ and pairs_
            // must be atomic so the symbol / value pair has stable indices.
            std::scoped_lock lock(alloc_storage_lock_);
            auto nidx = push_string_heap(name_str);
            auto val =
                v.children.empty() ? make_void() : ast_to_data(flat, pool, v.child(0), datum);
            auto tail = make_pair(pairs_.size());
            pairs_.push_back({make_string(nidx), val});
            return cd("define", tail);
        }
        case ast::NodeTag::DefineType: {
            auto type_name = pool.resolve(v.sym_id);
            auto tnidx = push_string_heap(std::string(type_name));
            EvalValue params_tail = make_void();
            for (auto it = v.params.rbegin(); it != v.params.rend(); ++it) {
                auto pname = std::string(pool.resolve(*it));
                auto pidx = push_string_heap(pname);
                auto pp = pairs_.size();
                pairs_.push_back({make_string(pidx), params_tail});
                params_tail = make_pair(pp);
            }
            auto type_spec = make_pair(pairs_.size());
            pairs_.push_back({make_string(tnidx), params_tail});
            EvalValue ctors_tail = make_void();
            for (auto it = v.children.rbegin(); it != v.children.rend(); ++it) {
                auto ctor_data = ast_to_data(flat, pool, *it, datum);
                auto pp = pairs_.size();
                pairs_.push_back({ctor_data, ctors_tail});
                ctors_tail = make_pair(pp);
            }
            auto tail = make_pair(pairs_.size());
            pairs_.push_back({type_spec, ctors_tail});
            return cd("define-type", tail);
        }
        case ast::NodeTag::Set: {
            auto name_str = std::string(pool.resolve(v.sym_id));
            auto nidx = push_string_heap(name_str);
            auto val =
                v.children.empty() ? make_void() : ast_to_data(flat, pool, v.child(0), datum);
            auto tail = make_pair(pairs_.size());
            pairs_.push_back({make_string(nidx), val});
            return cd("set!", tail);
        }
        case ast::NodeTag::Let:
        case ast::NodeTag::LetRec: {
            // The let node from add_let / parser has:
            //   sym_id = binding name (e.g. x)
            //   children = [val_node, body_node]
            // The body is always the LAST child.
            auto val_id = v.children.empty() ? aura::ast::NULL_NODE : v.child(0);
            auto body_id = v.children.size() < 2 ? aura::ast::NULL_NODE : v.child(1);
            auto bname = std::string(pool.resolve(v.sym_id));
            auto bni = push_string_heap(bname);
            auto bv = val_id != aura::ast::NULL_NODE ? ast_to_data(flat, pool, val_id, datum)
                                                     : make_void();
            auto body = body_id != aura::ast::NULL_NODE ? ast_to_data(flat, pool, body_id, datum)
                                                        : make_void();
            // Build: (cons name val) → bindings pair
            auto bp = pairs_.size();
            pairs_.push_back({make_string(bni), bv});
            auto bindings_tail = make_pair(bp);
            // Build: (cons bindings body) → complete let form
            auto full_bindings = make_pair(pairs_.size());
            pairs_.push_back({bindings_tail, body});
            auto kind = v.tag == ast::NodeTag::LetRec ? "letrec" : "let";
            return cd(kind, full_bindings);
        }
        case ast::NodeTag::Quote: {
            if (!v.children.empty()) {
                auto quoted = ast_to_data(flat, pool, v.child(0), datum);
                auto tail = make_pair(pairs_.size());
                pairs_.push_back({quoted, make_void()});
                return cd("quote", tail);
            }
            return make_void();
        }
        case ast::NodeTag::Coercion: {
            if (!v.children.empty()) {
                auto expr = ast_to_data(flat, pool, v.child(0), datum);
                auto tail = make_pair(pairs_.size());
                pairs_.push_back({expr, make_void()});
                return cd("cast", tail);
            }
            return make_void();
        }
        case ast::NodeTag::Pair: {
            // Issue #4487: a dotted-pair datum is the pair itself, not the
            // code list (cons car cdr) (which also came back cyclic when it
            // held a symbol). Same answer as the IR quote lowering
            // (cons(lower_q(car), lower_q(cdr))).
            auto car = ast_to_data(flat, pool, v.child(0), datum);
            auto cdr_val =
                v.children.size() > 1 ? ast_to_data(flat, pool, v.child(1), datum) : make_void();
            std::scoped_lock lock(alloc_storage_lock_);
            auto pi = pairs_.size();
            pairs_.push_back({car, cdr_val});
            return make_pair(pi);
        }
        default:
            return make_void();
    }
}
// Inverse of ast_to_data. Needed so lambda bodies from macro data
// can be converted to AST for closure creation.
ast::NodeId Evaluator::data_to_flat(const types::EvalValue& data, aura::ast::FlatAST& flat,
                                    aura::ast::StringPool& pool, int depth) {
    using namespace types;
    if (depth > 256)
        return ast::NULL_NODE;
    if (is_int(data)) {
        return flat.add_literal(as_int(data));
    }
    if (is_float(data)) {
        return flat.add_literal_float(as_float(data));
    }
    if (is_bool(data)) {
        auto id = flat.add_literal(as_bool(data) ? 1 : 0);
        flat.set_marker(id, ast::SyntaxMarker::BoolLiteral);
        return id;
    }
    if (is_void(data)) {
        // Issue #4635 follow-up: keep the empty-list marker so a re-parse /
        // unparse round trip still yields void and not fixnum 0.
        auto nil_id = flat.add_literal(0); // () sentinel
        flat.set_marker(nil_id, ast::SyntaxMarker::EmptyList);
        return nil_id;
    }
    // Issue #4727: a quoted datum's identifier atom is an interned symbol.
    // In code position it names a variable, so intern the text in the
    // target pool (the symbol table is name-keyed, so the AST name is the
    // same name the source had).
    if (is_symbol(data)) {
        const auto sidx = as_symbol_idx(data);
        if (sidx < symbol_table_.size())
            return flat.add_variable(pool.intern(symbol_table_[sidx]));
        return ast::NULL_NODE;
    }
    if (is_string(data)) {
        auto idx = as_string_idx(data);
        if (idx < string_heap_.size()) {
            // Strings in code context are variable references
            auto name = string_at(idx);
            auto sid = pool.intern(name);
            return flat.add_variable(sid);
        }
        return ast::NULL_NODE;
    }
    if (is_pair(data)) {
        auto pair_idx = as_pair_idx(data);
        if (pair_idx >= pairs_.size())
            return ast::NULL_NODE;

        auto car_data = pairs_.load_car(PairSlotId::from_size(pair_idx));
        auto cdr_data = pairs_.load_cdr(PairSlotId::from_size(pair_idx));

        // Issue #4727: a quoted form head is an interned symbol; the form
        // dispatch below reads its text, so project it back to the
        // string-heap shape once.
        if (is_symbol(car_data)) {
            const auto hidx = as_symbol_idx(car_data);
            if (hidx < symbol_table_.size())
                car_data =
                    make_string(static_cast<std::uint64_t>(push_string_heap(symbol_table_[hidx])));
        }

        if (is_string(car_data)) {
            auto fn_idx = as_string_idx(car_data);
            auto fn_name = string_at_or(fn_idx);

            if (auto named =
                    data_to_flat_named_form(flat, pool, depth, fn_name, car_data, cdr_data))
                return *named;
        }

        // General function call: build Call(node func, [args...])
        auto func_node = data_to_flat(car_data, flat, pool, depth);
        if (func_node == ast::NULL_NODE)
            return ast::NULL_NODE;
        std::vector<ast::NodeId> args;
        auto cur = cdr_data;
        while (is_pair(cur)) {
            auto cp = as_pair_idx(cur);
            auto arg_data = pairs_.load_car(PairSlotId::from_size(cp));
            // Direct string arguments (e.g., "hello" in quoted form) → LiteralString
            // Nested expressions → recurse normally
            if (is_string(arg_data)) {
                auto sidx = as_string_idx(arg_data);
                if (sidx < string_heap_.size()) {
                    auto name = string_at(sidx);
                    auto ssid = pool.intern(name);
                    // Issue #334 (Cycle 1): use add_variable
                    // instead of add_literalstring. In a macro
                    // body, strings represent identifier names
                    // (e.g. field names spliced into a lambda
                    // body), and we want runtime lookup, not a
                    // literal value. This affects ALL callers
                    // of data_to_flat, but the change is
                    // behaviorally a no-op for code that doesn't
                    // have bare-string args in non-quote
                    // positions — LiteralString args would
                    // always have been rare and unusual.
                    args.push_back(flat.add_variable(ssid));
                }
            } else {
                auto a = data_to_flat(arg_data, flat, pool, depth + 1);
                if (a != ast::NULL_NODE)
                    args.push_back(a);
            }
            cur = pairs_.load_cdr(PairSlotId::from_size(cp));
        }
        return flat.add_call(func_node, args);
    }
    if (is_cell(data)) {
        // Dereference cell and convert the inner value
        auto cid = as_cell_id(data);
        if (cid < cells_.size())
            return data_to_flat(cells_.load_slot(CellSlotId::from_size(cid)), flat, pool,
                                depth + 1);
    }
    return ast::NULL_NODE;
}

// Issue #4759: legacy defmacro call-site expansion cache. Key = evaluator,
// flat, call node, macro body and the printed argument data; value = the
// expansion parsed into its OWN flat + pool. Parsing into the caller's flat
// appended nodes under a running body walk (a define body spun forever), so
// the expansion never touches the program flat. Entries live for the process
// (closures made by an expansion keep pointing at its flat); past the cap new
// expansions are retained on the Evaluator instead of cached.
namespace {
    struct LegacyMacroSite4759 {
        std::shared_ptr<aura::ast::FlatAST> flat;
        std::shared_ptr<aura::ast::StringPool> pool;
        aura::ast::NodeId root = aura::ast::NULL_NODE;
    };
    constexpr std::size_t kLegacyMacroSiteCap4759 = 4096;
    std::mutex& legacy_macro_site_mtx_4759() {
        static std::mutex m;
        return m;
    }
    std::unordered_map<std::string, LegacyMacroSite4759>& legacy_macro_sites_4759() {
        static ::aura::core::immortal<std::unordered_map<std::string, LegacyMacroSite4759>> m;
        return *m;
    }
    [[maybe_unused]] static std::optional<LegacyMacroSite4759>
    legacy_macro_site_lookup_4759(const std::string& key) {
        std::scoped_lock lk(legacy_macro_site_mtx_4759());
        auto& sites = legacy_macro_sites_4759();
        auto it = sites.find(key);
        if (it == sites.end())
            return std::nullopt;
        return it->second;
    }
    // False when the cache is full (caller retains the program itself).
    [[maybe_unused]] static bool legacy_macro_site_store_4759(const std::string& key,
                                                              const LegacyMacroSite4759& site) {
        std::scoped_lock lk(legacy_macro_site_mtx_4759());
        auto& sites = legacy_macro_sites_4759();
        if (sites.size() >= kLegacyMacroSiteCap4759)
            return false;
        sites.emplace(key, site);
        return true;
    }
    // Issue #4775: decision = SUPPORT (option 1). A legacy defmacro whose
    // template calls another legacy defmacro with one of its OWN parameters,
    // `(defmacro (d y) (e y))`, hands `e` the datum bound to `y` - what the
    // pre-#4759 static subst pass produced - instead of the symbol `y` (which
    // reached e's `(+ y y)` as a type mismatch). Each running template pushes
    // its param env here; an inner legacy macro argument that is a bare
    // Variable naming a parameter of the innermost frame, and that resolves
    // in the caller env to that same binding (not a let shadow), is
    // substituted. Any other argument stays syntax data (#4759).
    struct LegacyMacroFrame4775 {
        const Env* env = nullptr;
        const std::vector<std::string>* params = nullptr;
    };
    thread_local std::vector<LegacyMacroFrame4775> t_legacy_macro_frames_4775;
    struct LegacyMacroFrameGuard4775 {
        LegacyMacroFrameGuard4775(const Env* e, const std::vector<std::string>* ps) {
            t_legacy_macro_frames_4775.push_back({e, ps});
        }
        ~LegacyMacroFrameGuard4775() {
            if (!t_legacy_macro_frames_4775.empty())
                t_legacy_macro_frames_4775.pop_back();
        }
        LegacyMacroFrameGuard4775(const LegacyMacroFrameGuard4775&) = delete;
        LegacyMacroFrameGuard4775& operator=(const LegacyMacroFrameGuard4775&) = delete;
        LegacyMacroFrameGuard4775(LegacyMacroFrameGuard4775&&) = delete;
        LegacyMacroFrameGuard4775& operator=(LegacyMacroFrameGuard4775&&) = delete;
    };
} // namespace

// Issue #4390: preserved, legacy defmacro, and eval_data_as_code share
// macro_expand_all's MacroSelfEvo face. Deny before template eval, tail
// bind, or data_to_flat. check_macro_self_evo already stores the process
// sentinel and capability-not-granted. Do not stamp the fiber — a mutate
// deny (#4149) and a later macro-free eval must not see #4078 armed.
// Soft/Off and a live grant return nullopt and keep the existing arm.
[[nodiscard]] static std::optional<Diagnostic>
legacy_eval_macro_self_evo_deny(bool stdlib_macro = false, aura::diag::SourceLocation loc = {}) {
    // Issue #5195: a macro defined by a lib/std module is shipped with the
    // runtime — expanding it is not code self-evolution, so the user-macro
    // MacroSelfEvo grant does not apply. User-defined macros keep the gate.
    if (stdlib_macro)
        return std::nullopt;
    using aura::core::capability::check_macro_self_evo;
    const auto tenant = macro_exp::tenant_for_macro_self_evo_check();
    const bool sandbox_active = aura::core::sandbox::is_sandbox_active();
    const auto chk = check_macro_self_evo(tenant, sandbox_active, /*wildcard_ok=*/false);
    if (chk.allowed)
        return std::nullopt;
    g_macro_self_evo_denied_total.fetch_add(1, std::memory_order_relaxed);
    // Issue #4876: actionable text on the error object itself (a try/catch
    // around eval sees it too), not the bare sentinel code.
    return Diagnostic{ErrorKind::TypeError,
                      std::string(aura::compiler::security::kMacroSelfEvoDenyMessage), loc};
}

// Issue #4876: a hygiene limit Diagnostic. The capability deny is a policy
// refusal (TypeError, like every effect-denied), not an internal error.
[[nodiscard]] Diagnostic macro_limit_diag_4876(const char* why, std::string_view fallback) {
    // Issue #5241: the sentinel reason code, not the rendered text, says
    // whether this was a capability deny.
    const bool deny = why != nullptr && std::string_view(why) == "capability-deny";
    const ErrorKind k = deny ? ErrorKind::EffectDenied : ErrorKind::InternalError;
    return Diagnostic{k, aura::compiler::security::macro_limit_user_reason(why, fallback)};
}

// ── eval_data_as_code: evaluate macro-expanded data as code ──
// Macro bodies produce data (lists) via cons/quote chains.
// This function interprets that data as code and evaluates it.
// flat/pool are needed for lambda and define-shorthand handling.
//
// Issue #230 #2 follow-up: unwrap Quote-wrapping on set! targets.
EvalResult Evaluator::eval_data_as_code(const types::EvalValue& data, const Env& env,
                                        ast::FlatAST* flat, ast::StringPool* pool) {
    // Not a pair → literal value (number, string, bool, void)
    if (!types::is_pair(data)) {
        // Strings are literal symbols/data, return as-is
        return data;
    }

    // Pair: (fn arg1 arg2 ...) or (special-form arg ...)
    auto pair_idx = types::as_pair_idx(data);
    if (pair_idx >= pairs_.size())
        return make_void();

    auto car_val = pairs_.load_car(PairSlotId::from_size(pair_idx));
    auto cdr_val = pairs_.load_cdr(PairSlotId::from_size(pair_idx));

    // Issue #4727: quoted data now carries interned symbols for identifiers.
    // Everything below keys on the operator/name TEXT (string-heap index),
    // so project a symbol back to that shape once, at the entry: eval of a
    // quoted form keeps dispatching to the special forms.
    auto ident_text_value = [&](const EvalValue& atom) -> EvalValue {
        if (!types::is_symbol(atom))
            return atom;
        const auto sidx = types::as_symbol_idx(atom);
        if (sidx >= symbol_table_.size())
            return atom;
        return types::make_string(
            static_cast<std::uint64_t>(push_string_heap(symbol_table_[sidx])));
    };
    car_val = ident_text_value(car_val);

    // Handle special forms by name
    if (types::is_string(car_val)) {
        auto fn_idx = types::as_string_idx(car_val);
        auto fn_name = string_at_or(fn_idx);

        if (auto spec = eval_data_forms_control(data, env, flat, pool, car_val, cdr_val, fn_name))
            return *spec;
        if (auto spec = eval_data_forms_bind(data, env, flat, pool, car_val, cdr_val, fn_name))
            return *spec;
        if (auto spec = eval_data_forms_apply(data, env, flat, pool, car_val, cdr_val, fn_name))
            return *spec;
    }

    // Not a string function name — evaluate car and cdr, apply
    auto fn = eval_data_as_code(car_val, env, flat, pool);
    if (!fn)
        return fn;
    TwPinResult pin_fn(fn);
    if (types::is_closure(*fn)) {
        auto cid = types::as_closure_id(*fn);
        // Try tree-walker closure first, then IR bridge
        auto result = apply_closure(cid, {});
        if (result)
            return *result;
        // The empty probe is not the real argument list (#4467).
        // Issue #4690: it is not the call that failed either.
        clear_pending_user_arity();
        clear_pending_apply_diagnostic();
        // Issue #3688: apply_closure nullopt on persist-reject must not
        // fall through to eval_flat of the pre-restore body.
        if (production_eval_flat_commit_readiness_refuse(
                static_cast<CompilerMetrics*>(compiler_metrics_)))
            return eval_flat_commit_readiness_refused();

        // Fallback: manual closure apply via eval_flat.
        // Issue #3021: never re-apply a slot apply_closure already
        // rejected as freed/tombstone (bare-apply UAF window).
        auto it = closures_shards_[closures_shard_index(cid)].map.find(cid);
        if (it != closures_shards_[closures_shard_index(cid)].map.end() &&
            it->second.lifetime_valid_for_views()) {
            auto& cl = it->second;
            std::vector<EvalValue> cargs;
            TwPinMany pin_cargs(cargs);
            auto current = cdr_val;
            while (types::is_pair(current)) {
                auto arg_pair = types::as_pair_idx(current);
                auto arg_val = eval_data_as_code(pairs_.load_car(PairSlotId::from_size(arg_pair)),
                                                 env, flat, pool);
                if (!arg_val)
                    return arg_val;
                cargs.push_back(*arg_val);
                current = pairs_.load_cdr(PairSlotId::from_size(arg_pair));
            }
            Env tail_env = materialize_call_env(cl);
            tail_env.set_primitives(&primitives_);

            // Issue #145: set the pool so bind_symid can mirror
            if (cl.pool)
                tail_env.set_pool(cl.pool);
            // Issue #4467: do not enter the body on a wrong arity.
            // This arm is not the string-name path, so the callee name is
            // the closure's own name (empty becomes "lambda").
            if (user_arity_mismatch(cl.params.size(), cl.dotted, cargs.size())) {
                return std::unexpected(Diagnostic{
                    ErrorKind::ArityMismatch,
                    user_arity_message(cl.name, cl.params.size(), cl.dotted, cargs.size()),
                    aura::diag::SourceLocation{1, 1, 0}});
            }
            tail_env.reserve_bindings(std::min(cargs.size(), cl.params.size())); // Issue #5532
            for (std::size_t i = 0; i < cargs.size() && i < cl.params.size(); ++i)
                tail_env.bind_symid(cl.params[i], std::move(cargs[i]));
            if (cl.body_id != aura::ast::NULL_NODE && cl.flat)
                return eval_flat(*cl.flat, cl.pool ? *cl.pool : *current_pool(), cl.body_id,
                                 tail_env);
        }
    }

    // Issue #4900: a macro body whose evaluated value is a DATA list (for
    // example the dotted-rest body "rest", which substitutes the list of
    // remaining arguments) is not a form to call. Returning void here made
    // the force-soa face print () for (m 1 2 3), while the static
    // expansion face evaluates the same clone in place and yields (2 3).
    // Keep the value: it is the body result, exactly what the static
    // face produces. Only a pair with no callable head reaches this arm.
    return data;
}
// ── Runtime type helpers for type annotation checking ────────
static aura::core::TypeTag runtime_type_tag(const types::EvalValue& v) {
    if (types::is_int(v))
        return aura::core::TypeTag::INT;
    if (types::is_float(v))
        return aura::core::TypeTag::FLOAT;
    if (types::is_bool(v))
        return aura::core::TypeTag::BOOL;
    if (types::is_string(v))
        return aura::core::TypeTag::STRING;
    if (types::is_pair(v))
        return aura::core::TypeTag::PAIR;
    if (types::is_closure(v))
        return aura::core::TypeTag::CLOSURE;
    if (types::is_vector(v))
        return aura::core::TypeTag::VECTOR;
    if (types::is_hash(v))
        return aura::core::TypeTag::HASH;
    return aura::core::TypeTag::DYNAMIC;
}

static std::string type_tag_name(aura::core::TypeTag tag) {
    switch (tag) {
        case aura::core::TypeTag::INT:
            return "Int";
        case aura::core::TypeTag::FLOAT:
            return "Float";
        case aura::core::TypeTag::BOOL:
            return "Bool";
        case aura::core::TypeTag::STRING:
            return "String";
        case aura::core::TypeTag::PAIR:
            return "Pair";
        case aura::core::TypeTag::CLOSURE:
            return "Closure";
        case aura::core::TypeTag::VECTOR:
            return "Vector";
        case aura::core::TypeTag::HASH:
            return "Hash";
        default:
            return "Dynamic";
    }
}

// Issue #146 Phase 2: thin legacy wrapper around the pure
// `coerce_value_pure` in `aura::compiler::pure`. Mirrors the
// legacy bool API; the underlying Result<void> is discarded.
// The 1 existing call site (L18281) keeps using the bool
// interface; new code can use `coerce_value_pure` directly
// for monadic composition.
static bool coerce_value(types::EvalValue& val, aura::core::TypeTag from, aura::core::TypeTag to,
                         ::aura::compiler::LockedStringHeap& heap) {
    return aura::compiler::pure::coerce_value_pure(val, from, to, heap).has_value();
}

// ── Phase 4: FlatAST tree-walker evaluator (EvalValue) ───────

// Issue #373 / #3213: shared `:allow-macro? #t` parse for lockless
// eval_flat_apply_mutate_* and (via thin wrap) public mutate prims.
// Keyword-table scan is ~10-30 entries; callers short-circuit with
// `is_macro_introduced && !(get_allow_macro_mutate() || parse…)` so
// Soft/Off / non-macro / already-allowed paths never scan.
bool Evaluator::parse_allow_macro_opt_out(std::span<const types::EvalValue> args) const {
    const auto& kt = keyword_table_;
    std::size_t target_idx = std::string::npos;
    for (std::size_t i = 0; i < kt.size(); ++i) {
        if (kt[i] == ":allow-macro?") {
            target_idx = i;
            break;
        }
    }
    if (target_idx == std::string::npos)
        return false;
    for (std::size_t i = 0; i + 1 < args.size(); ++i) {
        if (!is_keyword(args[i]))
            continue;
        if (as_keyword_idx(args[i]) != target_idx)
            continue;
        if (is_bool(args[i + 1]))
            return as_bool(args[i + 1]);
        return false;
    }
    return false;
}

// Issue #236: helper implementations for mutate:atomic-batch.
// The existing atomic-batch (line ~9071) called the sub-primitive
// via primitives_.lookup which re-enters MutationBoundaryGuard
// in each sub-op, deadlocking on the non-recursive shared_mutex.
// These helpers do the same work WITHOUT the guard — the batch's
// outer guard already holds the lock for the entire batch body.
//
// MVP scope: :rebind works for the "old Define exists" path.
// :replace-value and :tweak-literal are stubs (error-out) so
// they fail fast rather than deadlocking the batch. Follow-up
// to extract those internals.
// Issue #3652 / #3542: lockless allow-arm MSE gate. The mutate TU's
// deny_macro_opt_out_without_mse is file-local there (#3650 precedent:
// mirror the telemetry, caller builds the error), so this TU keeps a
// bool-returning mirror with the same deny face: capability deny
// counter + durable SE (EffectDeny, reason macro-mutate-needs-macro-
// self-evo) + typed hygiene audit + provenance blame. Returns true
// when DENIED (telemetry recorded); false when allowed —
// require_effect_for_node_id handles Soft/Off as one load.
static bool deny_macro_opt_out_without_mse(Evaluator& ev, aura::ast::NodeId id) {
    using aura::compiler::security::kEffectMacroSelfEvo;
    if (ev.require_effect_for_node_id(kEffectMacroSelfEvo, "macro-mutate", id))
        return false;
    auto& met = aura::core::capability::g_capability_effect_metrics();
    met.macro_mutate_capability_deny_total.fetch_add(1, std::memory_order_relaxed);
    using ::aura::core::security_event::SecurityEventKind;
    using ::aura::core::security_event_wal::emit_security_event_durable;
    const auto mid = typed_audit::join_audit_and_se_mid(0);
    const auto epoch = aura::core::current_mutation_epoch();
    emit_security_event_durable(
        SecurityEventKind::EffectDeny, ev.capability_tenant_id(), mid, epoch, kEffectMacroSelfEvo,
        "macro-self-evo", "macro-mutate-needs-macro-self-evo",
        /*denied=*/true, static_cast<std::int64_t>(aura_fiber_current_id()));
    ev.record_hygiene_violation_attempt();
    // Issue #4149: an MSE capability miss is a capability deny, not a
    // structural default-deny — stamp the capability-deny sentinel (7) via
    // the #3304 companion API (#3542/#3652 parity). The per-fiber slot
    // stays un-armed (#4034/#4078); SE reason keeps fine grain.
    aura::core::capability::note_capability_deny_last_reason(
        aura::core::capability::kCapabilityDenyReasonNotGranted);
    typed_audit::capture_macro_hygiene_audit(
        "macro-mutate-needs-macro-self-evo", typed_audit::AuditOutcome::Error,
        static_cast<std::uint32_t>(id), static_cast<std::int64_t>(aura_fiber_current_id()),
        ev.capability_tenant_id());
    if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics())) {
        m->macro_hygiene_provenance_hits_total.fetch_add(1, std::memory_order_relaxed);
        m->last_hygiene_blame_node = static_cast<std::uint32_t>(id);
        m->last_hygiene_blame_mutation = typed_audit::join_audit_and_se_mid(0);
    }
    return true;
}

EvalResult Evaluator::eval_flat_apply_mutate_rebind(std::span<const types::EvalValue> a) {
    EVAL_FLAT_HOLD_BUDGET_POLL();
    if (a.size() < 2 || !is_string(a[0]) || !is_string(a[1]))
        return std::unexpected(
            aura::diag::Diagnostic{aura::diag::ErrorKind::ArityMismatch,
                                   "batch :rebind requires name and code (string args)"});
    if (!workspace_flat_ || !workspace_pool_)
        return std::unexpected(aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                                      "batch :rebind: no workspace loaded"});
    auto name_idx = as_string_idx(a[0]);
    auto code_idx = as_string_idx(a[1]);
    if (name_idx >= string_heap_.size() || code_idx >= string_heap_.size())
        return std::unexpected(aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                                      "batch :rebind: string index out of range"});
    auto& flat = *workspace_flat_;
    auto name = string_at(name_idx);
    auto sym = canonical_pool()->intern(name);
    aura::ast::NodeId old_define = aura::ast::NULL_NODE;
    for (aura::ast::NodeId id = 0; id < flat.size(); ++id) {
        if ((id & 63u) == 0)
            EVAL_FLAT_HOLD_BUDGET_POLL();
        if (flat.is_free_slot(id))
            continue;
        auto v = flat.get(id);
        if (v.tag != aura::ast::NodeTag::Define)
            continue;
        if (v.sym_id == sym) {
            old_define = id;
            continue;
        }
        if (v.sym_id != aura::ast::INVALID_SYM && workspace_pool_->resolve(v.sym_id) == name)
            old_define = id;
    }
    if (old_define == aura::ast::NULL_NODE)
        return std::unexpected(aura::diag::Diagnostic{
            aura::diag::ErrorKind::ArityMismatch,
            "batch :rebind: no existing Define for '" + name +
                "' (new-binding path not yet supported; use standalone mutate:rebind)"});
    // Issue #3301: batch-level hygiene parity — lockless :rebind is a
    // name-based helper (no node-id arg), so the batch-entry target walk
    // cannot see its define; gate like standalone mutate:rebind (#373)
    // and the other lockless helpers (#3027/#3213). Pre-parse fail-fast:
    // a deny must not even parse the (potentially macro-derived) new code.
    // Issue #4248: capture MI for install-site marker propagate.
    const bool define_was_macro = flat.is_macro_introduced(old_define);
    if (define_was_macro) {
        if (!(get_allow_macro_mutate() || parse_allow_macro_opt_out(a))) {
            flat.note_rebind_hygiene_reject();
            record_hygiene_violation_attempt();
            note_hygiene_last_limit_reason(kHygieneLimitReasonMacroIntroduced);
            return std::unexpected(aura::diag::Diagnostic{
                aura::diag::ErrorKind::InternalError,
                "batch :rebind: cannot rebind MacroIntroduced define without :allow-macro? #t"});
        }
        // Issue #3652: the :allow-macro? opt-out arm still requires the
        // MacroSelfEvo capability (#3542 face) under Restricted/Strict —
        // parity with public mutate:rebind. Soft/Off: one mode load.
        if (effect_sandbox_mode() != 0) {
            if (deny_macro_opt_out_without_mse(*this, old_define))
                return std::unexpected(aura::diag::Diagnostic{
                    aura::diag::ErrorKind::InternalError,
                    "batch :rebind: mutation of MacroIntroduced requires "
                    "MacroSelfEvo capability (mutate :rebind :allow-macro? #t)"});
            // Issue #4248: MSE-validated allow — latch for the #3637 net
            // (public hygiene_protected_error / #4035 parity). Soft/Off
            // early-out stays latch-free.
            note_boundary_macro_allow_latch();
        }
    }
    // Issue #1685 / #1687: snapshot + re-resolve after parse_to_flat.
    const auto size_before_parse = static_cast<std::size_t>(flat.size());
    auto pr = aura::parser::parse_to_flat(string_at(code_idx), flat, *workspace_pool_);
    if (!pr.success || pr.root == aura::ast::NULL_NODE)
        return std::unexpected(aura::diag::Diagnostic{aura::diag::ErrorKind::ParseError,
                                                      "batch :rebind: parse failed for new code"});
    old_define = flat.resolve_define_after_parse(sym, old_define, size_before_parse);
    if (old_define == aura::ast::NULL_NODE)
        return std::unexpected(aura::diag::Diagnostic{
            aura::diag::ErrorKind::InternalError,
            "batch :rebind: define not found after parse for '" + name + "'"});
    aura::ast::NodeId new_value = pr.root;
    auto root_v = flat.get(pr.root);
    if (root_v.tag == aura::ast::NodeTag::Define) {
        if (root_v.children.empty())
            return std::unexpected(aura::diag::Diagnostic{
                aura::diag::ErrorKind::ParseError, "batch :rebind: define form has no body"});
        new_value = root_v.child(0);
    }
    std::string summary =
        (a.size() > 2 && is_string(a[2])) ? string_at(as_string_idx(a[2])) : "batch rebind " + name;
    // Issue #3374: new-body subtree walk (#2792 twin for the lockless
    // path). The pre-parse gate above only probes old_define (destination);
    // a macro-introduced body can still be rebound onto a normal Define,
    // defeating #373. Same :allow-macro? / global opt-out as the destination
    // gate. Pre-install fail-fast: a deny must not even reach
    // add_mutation_with_rollback + set_child + mark_dirty_upward_fast.
    {
        const bool allow_macro_body = get_allow_macro_mutate() || parse_allow_macro_opt_out(a);
        if (!allow_macro_body) {
            aura::ast::NodeId hit = aura::ast::NULL_NODE;
            flat.walk_subtree(new_value, [&](aura::ast::NodeId id) {
                if (hit == aura::ast::NULL_NODE && flat.is_macro_introduced(id))
                    hit = id;
            });
            if (hit != aura::ast::NULL_NODE) {
                flat.note_rebind_hygiene_reject();
                record_hygiene_violation_attempt();
                note_hygiene_last_limit_reason(kHygieneLimitReasonMacroIntroduced);
                return std::unexpected(aura::diag::Diagnostic{
                    aura::diag::ErrorKind::InternalError,
                    "batch :rebind: cannot install MacroIntroduced body without "
                    ":allow-macro? #t"});
            }
        } else if (effect_sandbox_mode() != 0) {
            // Issue #3652: the allow arm still requires MacroSelfEvo (#3542
            // face) for macro-provenance bodies under Restricted/Strict.
            // Soft/Off skips the walk entirely (one mode load).
            aura::ast::NodeId hit = aura::ast::NULL_NODE;
            flat.walk_subtree(new_value, [&](aura::ast::NodeId id) {
                if (hit == aura::ast::NULL_NODE && flat.is_macro_introduced(id))
                    hit = id;
            });
            if (hit != aura::ast::NULL_NODE) {
                if (deny_macro_opt_out_without_mse(*this, hit))
                    return std::unexpected(aura::diag::Diagnostic{
                        aura::diag::ErrorKind::InternalError,
                        "batch :rebind: MacroIntroduced body requires MacroSelfEvo "
                        "capability (mutate :rebind :allow-macro? #t)"});
                // Issue #4248: body MSE allow also latches #3637 net.
                note_boundary_macro_allow_latch();
            }
        }
    }
    // Issue #2795: capture body NodeId only after parse + resolve_define_after_parse
    // (never before parse_to_flat — stale free-list / SoA risk on Guard rollback).
    auto old_v = flat.get(old_define);
    auto old_value_node = old_v.children.empty() ? aura::ast::NULL_NODE : old_v.child(0);
    if (old_value_node != aura::ast::NULL_NODE &&
        (old_value_node >= flat.size() || flat.is_free_slot(old_value_node) ||
         !flat.is_live_node(old_value_node))) {
        flat.note_rebind_rollback_stale_nodeid_prevented();
        return std::unexpected(
            aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                   "batch :rebind: old body NodeId not live after parse (#2795)"});
    }
    // Issue #4406: public mutate:rebind walks the child set_child unlinks.
    // A User Define's old value can still be MacroIntroduced. !allow only;
    // the #3374 new-body walk above stays the install gate.
    {
        const bool allow_macro_old = get_allow_macro_mutate() || parse_allow_macro_opt_out(a);
        if (!allow_macro_old && old_value_node != aura::ast::NULL_NODE) {
            aura::ast::NodeId hit = aura::ast::NULL_NODE;
            flat.walk_subtree(old_value_node, [&](aura::ast::NodeId id) {
                if (hit == aura::ast::NULL_NODE && flat.is_macro_introduced(id))
                    hit = id;
            });
            if (hit != aura::ast::NULL_NODE) {
                if (size_before_parse < flat.size())
                    (void)flat.free_orphan_nodes_from(
                        static_cast<aura::ast::NodeId>(size_before_parse));
                flat.note_rebind_hygiene_reject();
                record_hygiene_violation_attempt();
                note_hygiene_last_limit_reason(kHygieneLimitReasonMacroIntroduced);
                return std::unexpected(aura::diag::Diagnostic{
                    aura::diag::ErrorKind::InternalError,
                    "batch :rebind: cannot replace MacroIntroduced child without "
                    ":allow-macro? #t"});
            }
        }
    }
    auto mid = flat.add_mutation_with_rollback(
        old_define, "batch-rebind", std::string("Define:") + name, std::string("Define:") + name,
        summary, aura::ast::MutationStatus::Committed, 0,
        static_cast<std::uint64_t>(old_value_node), static_cast<std::uint64_t>(new_value), true);
    flat.set_child(old_define, 0, new_value);
    // Issue #4248: allowed MacroIntroduced rebind → propagate marker onto
    // the installed body (parity with public set-body / replace-subtree
    // install restamp; Define stays MI, body must too for later deny).
    if (define_was_macro)
        primitives_detail::propagate_macro_introduced_marker(*this, flat, new_value);
    // Issue #493: fast dirty path (early-exit fixed point, #471).
    flat.mark_dirty_upward_fast(old_define);
    // Issue #3918 / #2730: public mutate:rebind refreshes top_env from
    // the live new value so nested calls (display (f x)) / live-fit see
    // the new closure. Lockless batch used to leave the old cell; Path B
    // only helps a bare top-level (f x).
    if (workspace_pool_ && new_value != aura::ast::NULL_NODE && new_value < flat.size()) {
        // #3918 follow-up: eval the whole Define node (eval_current's
        // root-eval semantics), not just the lambda child — the Define
        // eval carries the full rebind semantics (sym binding / closure
        // registration) that the (f x) call sites read back.
        //
        // Issue #4476: eval_flat of a Define re-keys top_env() onto the
        // workspace pool (the #3915 face — same as eval-current). The
        // lockless batch refresh left that re-key in place, so the next
        // bind in the CALLER's frame mirrored its SymId through the
        // workspace pool: (define x (mutate :atomic-batch ...)) stored the
        // define under a cross-pool SymId with no string mirror, and the
        // following set_pool re-key rebuilt bindings_symid_ from the
        // string truth — dropping x entirely (unbound variable).
        // Restore the caller's pool, mirroring eval-current and
        // rebind_workspace_defines_after_rollback.
        struct RestoreTopPool {
            Env& top;
            const aura::ast::StringPool* saved;
            explicit RestoreTopPool(Env& t)
                : top(t)
                , saved(t.pool()) {}
            RestoreTopPool(const RestoreTopPool&) = delete;
            RestoreTopPool& operator=(const RestoreTopPool&) = delete;
            RestoreTopPool(RestoreTopPool&&) = delete;
            RestoreTopPool& operator=(RestoreTopPool&&) = delete;
            ~RestoreTopPool() {
                if (saved && saved != top.pool())
                    top.set_pool(saved);
            }
        } restore_top_pool(top_env());
        flat.force_align_subtree_gen(old_define);
        auto refreshed = eval_flat(flat, *workspace_pool_, old_define, top_env());
        if (refreshed) {
            auto& tenv = top_env();
            // Issue #4715 AC2: inside a body with an open overlay the rebind is
            // PRIVATE - it lands in the overlay's cell instead of overwriting
            // the shared cell in place, so a sibling body keeps reading the old
            // version and fiber:overlay-commit publishes the new cell in one
            // step (old-or-new, never torn). Without an overlay this branch is
            // one thread_local load and the original in-place path runs.
            if (auto private_cell =
                    primitives_detail::fiber_cow_overlay_capture_define(*this, name, *refreshed)) {
                // The private cell is the overlay's: reads inside the body
                // resolve it through Env::lookup / lookup_cell_index, and the
                // commit publishes it. The shared top env is untouched.
                (void)private_cell;
            } else {
                std::size_t ci = 0;
                bool have = false;
                if (auto existing = tenv.lookup_binding(name); existing && is_cell(*existing)) {
                    ci = as_cell_id(*existing);
                    have = true;
                }
                if (!have)
                    ci = alloc_cell(*refreshed);
                else if (ci < cells().size())
                    cells()[ci] = *refreshed;
                tenv.bind(name, make_cell(ci));
            }
        }
    }
    last_eval_current_result_.reset();
    // Issue #4324 / #3918: public mutate:rebind publishes function_sources_
    // before the dirty mark. The lockless batch path left that table on
    // the pre-batch body, so the following eval-current specialised the
    // identity back over the new closure.
    if (update_function_source_fn_) {
        // Issue #5438: one wrapper for every publisher of a rebind body.
        update_function_source_fn_(name, canonical_define_source(name, string_at(code_idx)));
    }
    // Issue #3918: public mutate:rebind marks IR dirty so the next
    // eval("(f x)") / (begin (f x)) relowers from the live body.
    // Lockless batch used to leave ir_cache_v2_ on the identity.
    if (mark_define_dirty_fn_)
        mark_define_dirty_fn_(name);
    return make_int(static_cast<std::int64_t>(mid));
}

bool Evaluator::publish_define_scalar_cell(ast::NodeId node, types::EvalValue published) {
    // Issue #4323. replace-value rewrites the FlatAST literal and used to
    // leave the top-level cell at the old scalar until a later eval-current.
    // Only the Define whose value child is this node has that cell. A nested
    // literal (inside a lambda) has no scalar binding to publish.
    if (!workspace_flat_ || !workspace_pool_)
        return true;
    auto& flat = *workspace_flat_;
    if (node >= flat.size() || flat.is_free_slot(node))
        return false;
    const auto parent = flat.parent_of(node);
    if (parent == ast::NULL_NODE || parent >= flat.size() || flat.is_free_slot(parent))
        return true;
    const auto pv = flat.get(parent);
    if (pv.tag != ast::NodeTag::Define || pv.children.empty() || pv.child(0) != node)
        return true;
    if (pv.sym_id == ast::INVALID_SYM)
        return false;
    const auto name = workspace_pool_->resolve(pv.sym_id);
    if (name.empty())
        return false;
    auto& tenv = top_env();
    auto existing = tenv.lookup_binding(name);
    if ((!existing || !types::is_cell(*existing)) && tenv.pool() == workspace_pool_) {
        if (auto by_sym = tenv.lookup_by_symid(pv.sym_id); by_sym && types::is_cell(*by_sym))
            existing = by_sym;
    }
    if (!existing)
        return true;
    if (!types::is_cell(*existing))
        return false;
    const auto ci = types::as_cell_id(*existing);
    if (ci >= cells().size())
        return false;
    cells()[ci] = published;
    return true;
}

EvalResult Evaluator::eval_flat_apply_mutate_replace_value(std::span<const types::EvalValue> a) {
    EVAL_FLAT_HOLD_BUDGET_POLL();
    if (a.size() < 3 || !is_int(a[0]) || !is_string(a[2]))
        return std::unexpected(aura::diag::Diagnostic{
            aura::diag::ErrorKind::ArityMismatch,
            "batch :replace-value requires node-id (int), new-value, summary (string)"});
    if (!workspace_flat_)
        return std::unexpected(aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                                      "batch :replace-value: no workspace loaded"});
    auto sum_idx = as_string_idx(a[2]);
    if (sum_idx >= string_heap_.size())
        return std::unexpected(
            aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                   "batch :replace-value: summary index out of range"});
    auto& flat = *workspace_flat_;
    auto node = static_cast<aura::ast::NodeId>(as_int(a[0]));
    if (node >= flat.size())
        return std::unexpected(aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                                      "batch :replace-value: node out of range"});
    // Issue #3115 / Issue #3213: dual-track :allow-macro? (parity with
    // public mutate:replace-value). Global flag is not required when
    // the kwarg is present. Soft/Off: no parse unless MacroIntroduced
    // and global is false.
    if (flat.is_macro_introduced(node)) {
        if (!(get_allow_macro_mutate() || parse_allow_macro_opt_out(a))) {
            record_hygiene_violation_attempt();
            note_hygiene_last_limit_reason(kHygieneLimitReasonMacroIntroduced);
            return std::unexpected(
                aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                       "batch :replace-value: cannot replace-value MacroIntroduced "
                                       "without public mutate:replace-value :allow-macro? #t"});
        }
        // Issue #3652: the :allow-macro? opt-out arm still requires the
        // MacroSelfEvo capability (#3542 face) under Restricted/Strict.
        // Soft/Off: one mode load.
        if (effect_sandbox_mode() != 0) {
            if (deny_macro_opt_out_without_mse(*this, node))
                return std::unexpected(aura::diag::Diagnostic{
                    aura::diag::ErrorKind::InternalError,
                    "batch :replace-value: mutation of MacroIntroduced requires "
                    "MacroSelfEvo capability (mutate :replace-value :allow-macro? #t)"});
            // Issue #4248: MSE-validated allow — latch for #3637 net.
            note_boundary_macro_allow_latch();
        }
    }
    const bool was_macro_rv = flat.is_macro_introduced(node);
    auto restamp_if_allowed_rv = [&]() {
        // Issue #4248: public replace-value restamp when allow && was_macro.
        if (was_macro_rv)
            primitives_detail::propagate_macro_introduced_marker(
                *this, flat, node, primitives_detail::parse_no_auto_restamp_opt_out(*this, a));
    };
    auto nv = flat.get(node);
    switch (nv.tag) {
        case aura::ast::NodeTag::LiteralInt: {
            if (!is_int(a[1]))
                return std::unexpected(aura::diag::Diagnostic{
                    aura::diag::ErrorKind::TypeError,
                    "batch :replace-value: LiteralInt node requires an integer value"});
            auto new_val = static_cast<std::int64_t>(as_int(a[1]));
            std::uint64_t old_val = static_cast<std::uint64_t>(nv.int_value);
            auto mid = flat.add_mutation_with_rollback(
                node, "replace-value", "Int", "Int", string_at(sum_idx),
                aura::ast::MutationStatus::Committed, 0, old_val,
                static_cast<std::uint64_t>(new_val), true);
            flat.set_int(node, new_val);
            flat.mark_dirty_upward_fast(node, aura::ast::FlatAST::kGeneralDirty);
            restamp_if_allowed_rv();
            // Issue #4323: publish the new int into the Define's cell.
            if (!publish_define_scalar_cell(node, a[1]))
                return std::unexpected(aura::diag::Diagnostic{
                    aura::diag::ErrorKind::InternalError,
                    "batch :replace-value: define binding refresh failed (#4323)"});
            return make_int(static_cast<std::int64_t>(mid));
        }
        case aura::ast::NodeTag::LiteralFloat: {
            if (!is_float(a[1]))
                return std::unexpected(aura::diag::Diagnostic{
                    aura::diag::ErrorKind::TypeError,
                    "batch :replace-value: LiteralFloat node requires a float value"});
            double new_val = as_float(a[1]);
            std::uint64_t new_bits = std::bit_cast<std::uint64_t>(new_val);
            std::uint64_t old_bits = std::bit_cast<std::uint64_t>(nv.float_value);
            auto mid = flat.add_mutation_with_rollback(
                node, "replace-value", "Float", "Float", string_at(sum_idx),
                aura::ast::MutationStatus::Committed,
                static_cast<std::uint32_t>(aura::ast::MutationSoAField::FloatVal), old_bits,
                new_bits, true);
            flat.set_float(node, new_val);
            flat.mark_dirty_upward_fast(node, aura::ast::FlatAST::kGeneralDirty);
            restamp_if_allowed_rv();
            return make_int(static_cast<std::int64_t>(mid));
        }
        case aura::ast::NodeTag::Variable:
        case aura::ast::NodeTag::LiteralString: {
            if (!is_string(a[1]))
                return std::unexpected(aura::diag::Diagnostic{
                    aura::diag::ErrorKind::TypeError,
                    "batch :replace-value: Variable/LiteralString node requires a string value"});
            auto new_sym_idx = as_string_idx(a[1]);
            if (new_sym_idx >= string_heap_.size())
                return std::unexpected(aura::diag::Diagnostic{
                    aura::diag::ErrorKind::InternalError,
                    "batch :replace-value: new value string index out of range"});
            auto new_name = string_at(new_sym_idx);
            auto new_sym = workspace_pool_->intern(new_name);
            std::uint64_t old_val = nv.sym_id;
            auto mid = flat.add_mutation_with_rollback(
                node, "replace-value", "Sym", "Sym", string_at(sum_idx),
                aura::ast::MutationStatus::Committed,
                static_cast<std::uint32_t>(aura::ast::MutationSoAField::SymId), old_val, new_sym,
                true);
            flat.set_sym(node, new_sym);
            flat.mark_dirty_upward_fast(node, aura::ast::FlatAST::kGeneralDirty);
            restamp_if_allowed_rv();
            // Issue #4323: LiteralString only. A Variable rename is not a
            // scalar define value, so it does not touch top_env.
            if (nv.tag == aura::ast::NodeTag::LiteralString &&
                !publish_define_scalar_cell(node, a[1]))
                return std::unexpected(aura::diag::Diagnostic{
                    aura::diag::ErrorKind::InternalError,
                    "batch :replace-value: define binding refresh failed (#4323)"});
            return make_int(static_cast<std::int64_t>(mid));
        }
        default:
            return std::unexpected(aura::diag::Diagnostic{
                aura::diag::ErrorKind::TypeError,
                "batch :replace-value: node tag does not support value replacement (" +
                    std::to_string(static_cast<int>(nv.tag)) + ")"});
    }
}

EvalResult Evaluator::eval_flat_apply_mutate_tweak_literal(std::span<const types::EvalValue> a) {
    EVAL_FLAT_HOLD_BUDGET_POLL();
    if (a.size() < 2 || !is_int(a[0]) || !is_int(a[1]) || !workspace_flat_)
        return std::unexpected(
            aura::diag::Diagnostic{aura::diag::ErrorKind::ArityMismatch,
                                   "batch :tweak-literal requires node-id (int) and delta (int)"});
    auto& flat = *workspace_flat_;
    auto node = static_cast<aura::ast::NodeId>(as_int(a[0]));
    if (node >= flat.size())
        return std::unexpected(aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                                      "batch :tweak-literal: node out of range"});
    // Issue #3191 / Issue #3213: dual-track :allow-macro? on lockless
    // tweak-literal (post-#3131 scalar residual). Sibling #2249
    // remove-node pattern. Soft/Off: no parse unless MacroIntroduced
    // and global is false.
    if (flat.is_macro_introduced(node)) {
        if (!(get_allow_macro_mutate() || parse_allow_macro_opt_out(a))) {
            record_hygiene_violation_attempt();
            // Issue #3601: lockless deny was counters-only - stamp the landed #3543
            // SE face (MacroHygiene + hygiene-macro-introduced, mid via
            // join_audit_and_se_mid) so production denies join the batch mid.
            note_hygiene_last_limit_reason(kHygieneLimitReasonMacroIntroduced);
            return std::unexpected(aura::diag::Diagnostic{
                aura::diag::ErrorKind::InternalError,
                "batch :tweak-literal: cannot tweak-literal MacroIntroduced without "
                "global (mutate :set-allow-macro-mutate #t)"});
        }
        // Issue #3652: the opt-out arm still requires MacroSelfEvo (#3542
        // face) under Restricted/Strict. Soft/Off: one mode load.
        if (effect_sandbox_mode() != 0) {
            if (deny_macro_opt_out_without_mse(*this, node))
                return std::unexpected(aura::diag::Diagnostic{
                    aura::diag::ErrorKind::InternalError,
                    "batch :tweak-literal: mutation of MacroIntroduced requires "
                    "MacroSelfEvo capability (mutate :tweak-literal :allow-macro? #t)"});
            // Issue #4127: MSE-validated allow — latch for the #3637 net
            // (parity with the public hygiene_protected_error allow arm,
            // #4035). Soft/Off early-out stays latch-free.
            note_boundary_macro_allow_latch();
        }
    }
    auto delta = as_int(a[1]);
    auto v = flat.get(node);
    if (v.tag != aura::ast::NodeTag::LiteralInt)
        return std::unexpected(aura::diag::Diagnostic{
            aura::diag::ErrorKind::TypeError,
            "batch :tweak-literal: node " + std::to_string(node) + " is not a LiteralInt"});
    auto new_val = std::max<std::int64_t>(0, static_cast<std::int64_t>(v.int_value) + delta);
    auto old_val = v.int_value;
    std::string summary =
        (a.size() > 2 && is_string(a[2]))
            ? string_at(as_string_idx(a[2]))
            : "tweak-literal " + std::to_string(old_val) + "->" + std::to_string(new_val);
    // Issue #2799: log as Committed at write time (inside outer atomic-batch
    // Guard). On batch abort, abort_batch_workspace → rollback_since →
    // rollback_record_for_boundary_abort (#2793) restores the int and forces
    // status=RolledBack so audit never claims committed for a reverted tweak.
    flat.add_mutation_with_rollback(
        node, "tweak-literal", "Int", "Int", summary, aura::ast::MutationStatus::Committed,
        static_cast<std::uint32_t>(aura::ast::MutationSoAField::IntVal),
        static_cast<std::uint64_t>(old_val), static_cast<std::uint64_t>(new_val), true);
    flat.set_int(node, new_val);
    flat.mark_dirty_upward_fast(node);
    return make_int(static_cast<std::int64_t>(new_val));
}

// Issue #396 Phase 2: lockless variant of (mutate :remove-node).
// Replicates the inner logic of the wrapper primitive but skips
// the MutationBoundaryGuard + fiber-yield + read-only check (the
// outer atomic-batch guard already owns these). Called from
// (mutate :atomic-batch) for the "mutate:remove-node" sub-op.
// Issue #1688: removes target from ALL parents (DAG), same as public.
EvalResult Evaluator::eval_flat_apply_mutate_remove_node(std::span<const types::EvalValue> a) {
    EVAL_FLAT_HOLD_BUDGET_POLL();
    if (a.empty() || !is_int(a[0]))
        return std::unexpected(aura::diag::Diagnostic{
            aura::diag::ErrorKind::ArityMismatch, "batch :remove-node requires a node-id (int)"});
    if (!workspace_flat_)
        return std::unexpected(aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                                      "batch :remove-node: no workspace loaded"});
    auto target = static_cast<aura::ast::NodeId>(as_int(a[0]));
    auto& flat = *workspace_flat_;
    if (target >= flat.size())
        return std::unexpected(
            aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                   "batch :remove-node: node ID " + std::to_string(target) +
                                       " >= flat size " + std::to_string(flat.size())});
    // Issue #3027 / Issue #3213: dual-track :allow-macro? (parity with
    // public mutate:remove-node). Soft/Off: no parse unless MacroIntroduced
    // and global is false.
    if (flat.is_macro_introduced(target)) {
        if (!(get_allow_macro_mutate() || parse_allow_macro_opt_out(a))) {
            record_hygiene_violation_attempt();
            note_hygiene_last_limit_reason(kHygieneLimitReasonMacroIntroduced);
            return std::unexpected(aura::diag::Diagnostic{
                aura::diag::ErrorKind::InternalError,
                "batch :remove-node: cannot remove-node MacroIntroduced without "
                "public mutate:remove-node :allow-macro? #t"});
        }
        // Issue #3652: the opt-out arm still requires MacroSelfEvo (#3542
        // face) under Restricted/Strict. Soft/Off: one mode load.
        if (effect_sandbox_mode() != 0) {
            if (deny_macro_opt_out_without_mse(*this, target))
                return std::unexpected(aura::diag::Diagnostic{
                    aura::diag::ErrorKind::InternalError,
                    "batch :remove-node: mutation of MacroIntroduced requires "
                    "MacroSelfEvo capability (mutate :remove-node :allow-macro? #t)"});
            // Issue #4248: MSE-validated allow — latch for #3637 net.
            note_boundary_macro_allow_latch();
        }
    }
    // Issue #4434: a User target can still unlink a MacroIntroduced child.
    if (!(get_allow_macro_mutate() || parse_allow_macro_opt_out(a))) {
        aura::ast::NodeId hit = aura::ast::NULL_NODE;
        flat.walk_subtree(target, [&](aura::ast::NodeId id) {
            if (hit == aura::ast::NULL_NODE && flat.is_macro_introduced(id))
                hit = id;
        });
        if (hit != aura::ast::NULL_NODE) {
            record_hygiene_violation_attempt();
            note_hygiene_last_limit_reason(kHygieneLimitReasonMacroIntroduced);
            return std::unexpected(aura::diag::Diagnostic{
                aura::diag::ErrorKind::InternalError,
                "batch :remove-node: cannot unlink MacroIntroduced child without "
                "public mutate:remove-node :allow-macro? #t"});
        }
    }
    auto result = aura::ast::mutators::remove_node_from_all_parents(
        flat, target, [&](aura::ast::NodeId parent, std::uint32_t ci) {
            flat.add_structural_mutation_log_entry(parent, ci, target, aura::ast::NULL_NODE,
                                                   "remove-node");
        });
    if (!result) [[unlikely]]
        return std::unexpected(aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                                      std::string("batch :remove-node: ") +
                                                          std::string(result.error().message)});
    return make_bool(true);
}

// Issue #396 Phase 2: lockless variant of (mutate :insert-child).
// Replicates the inner logic but skips the guard + fiber-yield
// + read-only check. Parses the code-string into the workspace
// (so all existing IDs stay valid) then routes through
// InsertChildMutator. Returns the parsed new-child NodeId.
EvalResult Evaluator::eval_flat_apply_mutate_insert_child(std::span<const types::EvalValue> a) {
    EVAL_FLAT_HOLD_BUDGET_POLL();
    if (a.size() < 3 || !is_int(a[0]) || !is_int(a[1]) || !is_string(a[2]))
        return std::unexpected(aura::diag::Diagnostic{
            aura::diag::ErrorKind::ArityMismatch,
            "batch :insert-child requires parent-id, position, code-string"});
    if (!workspace_flat_ || !workspace_pool_)
        return std::unexpected(aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                                      "batch :insert-child: no workspace loaded"});
    auto parent = static_cast<aura::ast::NodeId>(as_int(a[0]));
    auto pos = static_cast<std::uint32_t>(as_int(a[1]));
    auto code_idx = as_string_idx(a[2]);
    if (code_idx >= string_heap_.size())
        return std::unexpected(
            aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                   "batch :insert-child: string index out of range"});
    auto& flat = *workspace_flat_;
    // Issue #1690 / #1685: re-validate parent after parse append (live pre-parse).
    const auto size_before_parse = static_cast<std::size_t>(flat.size());
    if (parent == aura::ast::NULL_NODE || static_cast<std::size_t>(parent) >= size_before_parse ||
        !flat.is_live_node(parent))
        return std::unexpected(aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                                      "batch :insert-child: parent out of range"});
    // Issue #3027 / Issue #3213: dual-track :allow-macro? on MacroIntroduced
    // spine (parity with public mutate:insert-child). Soft/Off: no parse
    // unless MacroIntroduced and global is false.
    // Issue #4248: capture MI for install-site marker propagate.
    const bool parent_was_macro_ins = flat.is_macro_introduced(parent);
    if (parent_was_macro_ins) {
        if (!(get_allow_macro_mutate() || parse_allow_macro_opt_out(a))) {
            record_hygiene_violation_attempt();
            note_hygiene_last_limit_reason(kHygieneLimitReasonMacroIntroduced);
            return std::unexpected(aura::diag::Diagnostic{
                aura::diag::ErrorKind::InternalError,
                "batch :insert-child: cannot insert-child MacroIntroduced without "
                "public mutate:insert-child :allow-macro? #t"});
        }
        // Issue #3652: the opt-out arm still requires MacroSelfEvo (#3542
        // face) under Restricted/Strict. Soft/Off: one mode load.
        if (effect_sandbox_mode() != 0) {
            if (deny_macro_opt_out_without_mse(*this, parent))
                return std::unexpected(aura::diag::Diagnostic{
                    aura::diag::ErrorKind::InternalError,
                    "batch :insert-child: mutation of MacroIntroduced requires "
                    "MacroSelfEvo capability (mutate :insert-child :allow-macro? #t)"});
            // Issue #4248: MSE-validated allow — latch for #3637 net.
            note_boundary_macro_allow_latch();
        }
    }
    auto pr = aura::parser::parse_to_flat(string_at(code_idx), flat, *workspace_pool_);
    if (!pr.success || pr.root == aura::ast::NULL_NODE) {
        std::string parse_err = "batch :insert-child: parse failed";
        if (!pr.errors.empty()) {
            for (auto& e : pr.errors) {
                if (!parse_err.empty() && parse_err.back() != ':')
                    parse_err += "; ";
                parse_err += e.format();
            }
        } else if (!pr.error.empty()) {
            parse_err += ": " + pr.error;
        }
        return std::unexpected(
            aura::diag::Diagnostic{aura::diag::ErrorKind::ParseError, parse_err});
    }
    if (static_cast<std::size_t>(parent) >= size_before_parse || !flat.is_live_node(parent))
        return std::unexpected(
            aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                   "batch :insert-child: parent invalid after parse"});
    auto result = aura::ast::mutators::apply_mutation(
        flat, parent, aura::ast::mutators::InsertChildMutator{pos, pr.root});
    if (!result) [[unlikely]]
        return std::unexpected(aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                                      std::string("batch :insert-child: ") +
                                                          std::string(result.error().message)});
    std::string summary = (a.size() > 3 && is_string(a[3]))
                              ? string_at(as_string_idx(a[3]))
                              : "insert child at " + std::to_string(pos);
    flat.add_structural_mutation_log_entry(parent, pos, aura::ast::NULL_NODE, pr.root,
                                           "insert-child");
    // Issue #4248: allowed MacroIntroduced parent → propagate onto installed
    // child (public mutate:insert-child parity).
    if (parent_was_macro_ins)
        primitives_detail::propagate_macro_introduced_marker(*this, flat, pr.root);
    return make_int(static_cast<std::int64_t>(pr.root));
}

// Issue #1900: lockless variant of (mutate :set-body). Inner logic
// from the wrapper primitive stripped of Guard + fiber-yield +
// read-only + hygiene + lazy COW + dep-graph query + typecheck +
// ownership validation + mark_define_dirty_fn + repopulate_dep_graph.
EvalResult Evaluator::eval_flat_apply_mutate_set_body(std::span<const types::EvalValue> a) {
    EVAL_FLAT_HOLD_BUDGET_POLL();
    if (a.size() < 2 || !is_string(a[0]) || !is_string(a[1]) || !workspace_flat_ ||
        !workspace_pool_)
        return std::unexpected(aura::diag::Diagnostic{
            aura::diag::ErrorKind::ArityMismatch,
            "batch :set-body requires name (string) and new-body-code (string)"});
    auto name_idx = as_string_idx(a[0]);
    auto code_idx = as_string_idx(a[1]);
    if (name_idx >= string_heap_.size() || code_idx >= string_heap_.size())
        return std::unexpected(aura::diag::Diagnostic{
            aura::diag::ErrorKind::InternalError, "batch :set-body: string index out of range"});
    auto& flat = *workspace_flat_;
    auto name = string_at(name_idx);
    auto sym = canonical_pool()->intern(name);
    aura::ast::NodeId target = aura::ast::NULL_NODE;
    aura::ast::NodeId lambda_id = aura::ast::NULL_NODE;
    for (aura::ast::NodeId id = 0; id < flat.size(); ++id) {
        auto v = flat.get(id);
        if (v.tag == aura::ast::NodeTag::Define && v.sym_id == sym) {
            if (v.children.size() != 1)
                return std::unexpected(aura::diag::Diagnostic{
                    aura::diag::ErrorKind::ArityMismatch, "batch :set-body: define has " +
                                                              std::to_string(v.children.size()) +
                                                              " children, expected 1"});
            lambda_id = v.child(0);
            auto lv = flat.get(lambda_id);
            if (lv.tag != aura::ast::NodeTag::Lambda)
                return std::unexpected(
                    aura::diag::Diagnostic{aura::diag::ErrorKind::TypeError,
                                           "batch :set-body: define body is not a Lambda"});
            target = id;
            break;
        }
    }
    if (target == aura::ast::NULL_NODE)
        return std::unexpected(
            aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                   "batch :set-body: function \"" + name + "\" not found"});
    // Issue #3027 / Issue #3213: dual-track :allow-macro? on MacroIntroduced
    // define/lambda (parity with public mutate:set-body). Soft/Off: no parse
    // unless MacroIntroduced and global is false.
    // Issue #3027 / Issue #3213: dual-track :allow-macro? on MacroIntroduced
    // define/lambda (parity with public mutate:set-body). Soft/Off: no parse
    // unless MacroIntroduced and global is false.
    // Issue #4127: capture MI state for the install-site marker propagate
    // (public parity: allow_macro_set_body && was_macro_set_body).
    const bool target_was_macro =
        flat.is_macro_introduced(target) || flat.is_macro_introduced(lambda_id);
    if (target_was_macro) {
        if (!(get_allow_macro_mutate() || parse_allow_macro_opt_out(a))) {
            record_hygiene_violation_attempt();
            note_hygiene_last_limit_reason(kHygieneLimitReasonMacroIntroduced);
            return std::unexpected(
                aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                       "batch :set-body: cannot set-body MacroIntroduced without "
                                       "public mutate:set-body :allow-macro? #t"});
        }
        // Issue #3652: the opt-out arm still requires MacroSelfEvo (#3542
        // face) under Restricted/Strict. Soft/Off: one mode load.
        if (effect_sandbox_mode() != 0) {
            const auto mse_id = flat.is_macro_introduced(target) ? target : lambda_id;
            if (deny_macro_opt_out_without_mse(*this, mse_id))
                return std::unexpected(aura::diag::Diagnostic{
                    aura::diag::ErrorKind::InternalError,
                    "batch :set-body: mutation of MacroIntroduced requires "
                    "MacroSelfEvo capability (mutate :set-body :allow-macro? #t)"});
            // Issue #4127: MSE-validated allow — latch for the #3637 net
            // (parity with the public reject_structural_macro_hygiene allow
            // arms on the define + lambda, #4035). Soft/Off: latch-free.
            note_boundary_macro_allow_latch();
        }
    }
    // Issue #1687: capture size before parse; re-resolve BOTH Define and
    // Lambda (double-stale NodeId risk, sibling of #1685 rebind path).
    const auto size_before_parse = static_cast<std::size_t>(flat.size());
    auto pr = aura::parser::parse_to_flat(string_at(code_idx), flat, *workspace_pool_);
    if (!pr.success || pr.root == aura::ast::NULL_NODE)
        return std::unexpected(aura::diag::Diagnostic{
            aura::diag::ErrorKind::ParseError, "batch :set-body: parse failed for new body"});
    target = flat.resolve_define_after_parse(sym, target, size_before_parse);
    if (target == aura::ast::NULL_NODE)
        return std::unexpected(aura::diag::Diagnostic{
            aura::diag::ErrorKind::InternalError,
            "batch :set-body: define not found after parse for \"" + name + "\""});
    lambda_id = flat.resolve_lambda_child_of_define(target);
    if (lambda_id == aura::ast::NULL_NODE)
        return std::unexpected(
            aura::diag::Diagnostic{aura::diag::ErrorKind::TypeError,
                                   "batch :set-body: define body is not a Lambda after parse"});
    // Issue #3027: parsed body walk (parity with public set-body / #2792).
    bool body_hit_macro = false; // Issue #4127: install-site propagate condition.
    {
        aura::ast::NodeId hit = aura::ast::NULL_NODE;
        flat.walk_subtree(pr.root, [&](aura::ast::NodeId id) {
            if (hit == aura::ast::NULL_NODE && flat.is_macro_introduced(id))
                hit = id;
        });
        body_hit_macro = hit != aura::ast::NULL_NODE;
        if (hit != aura::ast::NULL_NODE) {
            if (!(get_allow_macro_mutate() || parse_allow_macro_opt_out(a))) {
                if (size_before_parse < flat.size())
                    (void)flat.free_orphan_nodes_from(
                        static_cast<aura::ast::NodeId>(size_before_parse));
                record_hygiene_violation_attempt();
                note_hygiene_last_limit_reason(kHygieneLimitReasonMacroIntroduced);
                return std::unexpected(aura::diag::Diagnostic{
                    aura::diag::ErrorKind::InternalError,
                    "batch :set-body: cannot set-body MacroIntroduced without "
                    "public mutate:set-body :allow-macro? #t"});
            }
            // Issue #3652: the opt-out arm still requires MacroSelfEvo
            // (#3542 face) under Restricted/Strict. Free parse orphans on
            // reject.
            if (effect_sandbox_mode() != 0 && deny_macro_opt_out_without_mse(*this, hit)) {
                if (size_before_parse < flat.size())
                    (void)flat.free_orphan_nodes_from(
                        static_cast<aura::ast::NodeId>(size_before_parse));
                return std::unexpected(aura::diag::Diagnostic{
                    aura::diag::ErrorKind::InternalError,
                    "batch :set-body: MacroIntroduced body requires MacroSelfEvo "
                    "capability (mutate :set-body :allow-macro? #t)"});
            }
        }
    }
    auto root_v = flat.get(pr.root);
    aura::ast::NodeId body_to_set = pr.root;
    if (root_v.tag == aura::ast::NodeTag::Define) {
        if (root_v.children.empty())
            return std::unexpected(aura::diag::Diagnostic{
                aura::diag::ErrorKind::ParseError, "batch :set-body: define form has no body"});
        body_to_set = root_v.child(0);
    }
    auto new_root_v = flat.get(body_to_set);
    // Issue #4406: public mutate:set-body walks the child this install
    // unlinks (Define's lambda, or that lambda's body). Target/lambda
    // node checks above miss a User parent. !allow only.
    {
        const bool allow_old = get_allow_macro_mutate() || parse_allow_macro_opt_out(a);
        if (!allow_old) {
            aura::ast::NodeId displaced = aura::ast::NULL_NODE;
            if (new_root_v.tag == aura::ast::NodeTag::Lambda) {
                auto dv = flat.get(target);
                if (!dv.children.empty())
                    displaced = dv.child(0);
            } else {
                auto lv = flat.get(lambda_id);
                if (!lv.children.empty())
                    displaced = lv.child(0);
            }
            aura::ast::NodeId hit = aura::ast::NULL_NODE;
            if (displaced != aura::ast::NULL_NODE) {
                flat.walk_subtree(displaced, [&](aura::ast::NodeId id) {
                    if (hit == aura::ast::NULL_NODE && flat.is_macro_introduced(id))
                        hit = id;
                });
            }
            if (hit != aura::ast::NULL_NODE) {
                if (size_before_parse < flat.size())
                    (void)flat.free_orphan_nodes_from(
                        static_cast<aura::ast::NodeId>(size_before_parse));
                record_hygiene_violation_attempt();
                note_hygiene_last_limit_reason(kHygieneLimitReasonMacroIntroduced);
                return std::unexpected(aura::diag::Diagnostic{
                    aura::diag::ErrorKind::InternalError,
                    "batch :set-body: cannot replace MacroIntroduced child without "
                    "public mutate:set-body :allow-macro? #t"});
            }
        }
    }
    if (new_root_v.tag == aura::ast::NodeTag::Lambda) {
        flat.set_child(target, 0, body_to_set);
    } else {
        flat.set_child(lambda_id, 0, body_to_set);
    }
    // Issue #4127: allowed MacroIntroduced set-body → propagate the marker
    // onto the installed body (public mutate:set-body #3027 parity; default
    // restamp — no :no-auto-restamp? on this prim).
    if (target_was_macro || body_hit_macro)
        primitives_detail::propagate_macro_introduced_marker(*this, flat, body_to_set);
    aura::ast::NodeId old_body =
        (flat.children(target).size() > 1) ? flat.children(target)[1] : aura::ast::NULL_NODE;
    flat.add_structural_mutation_log_entry(target, 1, old_body, body_to_set, "set-body");
    flat.mark_dirty_upward_fast(target, aura::ast::FlatAST::kGeneralDirty |
                                            aura::ast::FlatAST::kConstraintDirty);
    return make_bool(true);
}

// Issue #1900: lockless variant of (mutate :replace-pattern). Inner
// logic stripped of Guard + fiber-yield + read-only + hygiene.
// Single-subtree wildcard match (no Kleene capture substitution
// in batch context — outer batch can be re-issued with strict-arity
// flag if needed).
//
// Issue #2800: two-phase StableNodeRef multi-match. Phase 1 collects
// all matches with make_ref_layout (no parse_to_flat). Phase 2 applies
// under begin_atomic_batch with is_valid_in + reverse parent-edge
// checks so a prior iteration's parse append cannot leave a raw NodeId
// / parent slot stale for set_child. Metric:
// replace_pattern_stale_nodeid_prevented_total. Issue #2798 free of
// unlinked parse orphans is retained on every post-parse skip.
//
// Issue #2802: pattern StringPool/FlatAST are allocated on a *per-call*
// local ASTArena — never Evaluator::temp_arena_. Sibling replace-pattern
// sub-ops in mutate:atomic-batch must not share/reuse pattern memory;
// GeneralObjectPin only wires create-pair lifetime, not sibling isolation.
// Metric: replace_pattern_temp_arena_corruption_prevented_total.
EvalResult Evaluator::eval_flat_apply_mutate_replace_pattern(std::span<const types::EvalValue> a) {
    EVAL_FLAT_HOLD_BUDGET_POLL();
    if (a.size() < 2 || !is_string(a[0]) || !is_string(a[1]) || !workspace_flat_ ||
        !workspace_pool_)
        return std::unexpected(aura::diag::Diagnostic{
            aura::diag::ErrorKind::ArityMismatch,
            "batch :replace-pattern requires pattern and replacement strings"});
    auto pattern_idx = as_string_idx(a[0]);
    auto repl_idx = as_string_idx(a[1]);
    if (pattern_idx >= string_heap_.size() || repl_idx >= string_heap_.size())
        return std::unexpected(
            aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                   "batch :replace-pattern: string index out of range"});
    auto& flat = *workspace_flat_;
    auto pattern_str = string_at(pattern_idx);
    std::string repl_template = string_at(repl_idx);
    std::string summary = "batch replace-pattern";
    for (std::size_t ai = 2; ai < a.size(); ++ai) {
        if (is_string(a[ai]))
            summary = string_at(as_string_idx(a[ai]));
    }
    // Issue #2802: local arena isolates pattern flat/pool from shared
    // temp_arena_ (and from sibling sub-ops in the same atomic-batch).
    // 256 KiB is ample for a pattern AST; heap-backed, not stack.
    aura::ast::ASTArena pat_arena(/*initial_size=*/256uz * 1024);
    auto alloc = pat_arena.allocator();
    aura::ast::StringPool* pat_pool = nullptr;
    aura::ast::FlatAST* pat_flat = nullptr;
    pat_pool = pat_arena.create_with_cover<aura::ast::StringPool>(
        reinterpret_cast<void**>(&pat_pool), nullptr, alloc);
    pat_flat = pat_arena.create_with_cover<aura::ast::FlatAST>(reinterpret_cast<void**>(&pat_flat),
                                                               nullptr, alloc);
    // Issue #3180: pat_pool/pat_flat are pattern AST — long-lived across the
    // batch :replace-pattern call (live until arena teardown). Provide slot
    // pointers to the stable arena-local fields so densify rewrites them
    // alongside the pool/flat canary list (slot rewrite path).
    if (pat_pool) {
        pat_arena.note_intermediate_create_with_cover_(
            pat_pool, reinterpret_cast<void**>(&pat_pool), nullptr);
    }
    if (pat_flat) {
        pat_arena.note_intermediate_create_with_cover_(
            pat_flat, reinterpret_cast<void**>(&pat_flat), nullptr);
    }
    if (!pat_pool || !pat_flat)
        return std::unexpected(
            aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                   "batch :replace-pattern: pattern arena allocate failed"});
    flat.note_replace_pattern_temp_arena_corruption_prevented();
    // Issue #2363: GeneralObjectPin adopt (site 2/7) — batch :replace-pattern.
    aura::core::lifetime::GeneralObjectPin pat_pool_pin;
    aura::core::lifetime::GeneralObjectPin pat_flat_pin;
    // Issue #2840: production required-mode fail-closed on pin wire.
    if (!aura::core::lifetime::wire_general_object_create_pair_or_required_fail(
            pat_pool_pin, pat_flat_pin, static_cast<void*>(pat_pool), static_cast<void*>(pat_flat)))
        return std::unexpected(aura::diag::Diagnostic{
            aura::diag::ErrorKind::InternalError,
            "batch :replace-pattern: GeneralObjectPin required under production (#2840)"});
    auto pat_pr = aura::parser::parse_to_flat(pattern_str, *pat_flat, *pat_pool);
    if (!pat_pr.success || pat_pr.root == aura::ast::NULL_NODE)
        return std::unexpected(aura::diag::Diagnostic{
            aura::diag::ErrorKind::ParseError, "batch :replace-pattern: pattern parse failed"});
    auto wildcard_sym = pat_pool->intern("...");

    // Issue #3664: recursive matcher without type-erased callable
    // (no heap closure, no indirect call per node). Wildcard `...`,
    // tag/sym equality, and per-child walk are unchanged. Soft/Off
    // same helper. Do not merge query:pattern (#1374).
    struct MatchSub {
        const aura::ast::FlatAST* flat;
        const aura::ast::FlatAST* pat;
        aura::ast::SymId wildcard;
        bool operator()(aura::ast::NodeId wid, aura::ast::NodeId pid) const {
            if (pid >= pat->size() || wid >= flat->size())
                return false;
            auto wv = flat->get(wid);
            auto pv = pat->get(pid);
            if (pv.tag == aura::ast::NodeTag::Variable && pv.sym_id == wildcard)
                return true;
            if (wv.tag != pv.tag)
                return false;
            if (wv.tag == aura::ast::NodeTag::Variable ||
                wv.tag == aura::ast::NodeTag::LiteralString ||
                wv.tag == aura::ast::NodeTag::Define || wv.tag == aura::ast::NodeTag::DefineType ||
                wv.tag == aura::ast::NodeTag::DefineModule)
                if (wv.sym_id != pv.sym_id)
                    return false;
            if (wv.children.size() != pv.children.size())
                return false;
            for (std::size_t ci = 0; ci < wv.children.size(); ++ci)
                if (!(*this)(wv.child(ci), pv.child(ci)))
                    return false;
            return true;
        }
    };
    const MatchSub match_sub{&flat, pat_flat, wildcard_sym};

    // ── Phase 1 (#2800): collect StableNodeRef before any workspace parse ──
    // Snapshot end_id so match scan does not extend into later replacements.
    // make_ref_layout + stamp captures gen; apply re-checks is_valid_in.
    const auto end_id = flat.size();
    using StableNodeRef = aura::ast::FlatAST::StableNodeRef;
    std::vector<StableNodeRef> matches;
    matches.reserve(static_cast<std::size_t>(end_id) / 4 + 1);
    for (aura::ast::NodeId id = 0; id < end_id; ++id) {
        if ((id & 63u) == 0)
            EVAL_FLAT_HOLD_BUDGET_POLL();
        if (flat.root != aura::ast::NULL_NODE && id != flat.root &&
            flat.parent_of(id) == aura::ast::NULL_NODE && !flat.is_macro_introduced(id))
            continue;
        // Issue #2961 / Issue #3213: default skip MacroIntroduced (parity
        // with public matcher :include-macro-introduced #f). :allow-macro?
        // #t or global allow includes macro sites. Soft/Off: keyword parse
        // only when the node is MacroIntroduced and global is false.
        if (flat.is_macro_introduced(id)) {
            if (!(get_allow_macro_mutate() || parse_allow_macro_opt_out(a))) {
                if (match_sub(id, pat_pr.root)) {
                    flat.note_replace_pattern_hygiene_reject();
                    record_hygiene_violation_attempt();
                    note_hygiene_last_limit_reason(kHygieneLimitReasonMacroIntroduced);
                }
                continue;
            }
            // Issue #3652: the :allow-macro? opt-out arm still requires the
            // MacroSelfEvo capability (#3542 face) under Restricted/Strict —
            // matching macro sites skip (default-deny face) unless MSE is
            // granted. Soft/Off: one mode load.
            if (effect_sandbox_mode() != 0 && match_sub(id, pat_pr.root)) {
                if (deny_macro_opt_out_without_mse(*this, id))
                    continue;
                // Issue #4248: MSE-validated allow — latch for #3637 net.
                note_boundary_macro_allow_latch();
            }
        }
        if (!match_sub(id, pat_pr.root))
            continue;
        // Issue #2759 / #2800: layout + Evaluator stamp (parity with public).
        auto mref = flat.make_ref_layout(id);
        stamp_stable_ref(mref);
        matches.push_back(mref);
    }
    if (matches.empty())
        return std::unexpected(aura::diag::Diagnostic{
            aura::diag::ErrorKind::InternalError,
            "batch :replace-pattern: no matches found (or all parse-failed)"});

    return apply_replace_pattern_matches(flat, matches, pattern_str, repl_template, summary, a,
                                         end_id);
}

EvalResult Evaluator::apply_replace_pattern_matches(
    aura::ast::FlatAST& flat, std::vector<aura::ast::FlatAST::StableNodeRef>& matches,
    const std::string& pattern_str, const std::string& repl_template, const std::string& summary,
    std::span<const types::EvalValue> a, aura::ast::NodeId end_id) {
    // Reverse parent-edge helper (lockless mirror of parent_child_index_if_attached).
    auto parent_child_index_if_attached =
        [](const aura::ast::FlatAST& f,
           aura::ast::NodeId match_id) -> std::optional<std::uint32_t> {
        if (match_id == aura::ast::NULL_NODE || match_id >= f.size())
            return std::nullopt;
        auto parent_id = f.parent_of(match_id);
        if (parent_id == aura::ast::NULL_NODE || parent_id >= f.size() ||
            !f.is_live_node(parent_id))
            return std::nullopt;
        auto pv = f.get(parent_id);
        for (std::uint32_t ci = 0; ci < pv.children.size(); ++ci) {
            if (pv.child(ci) == match_id)
                return ci;
        }
        return std::nullopt;
    };

    // ── Phase 2 (#2800): apply with is_valid_in + reverse parent checks ──
    // Issue #2802: when already under mutate:atomic-batch, outer owns
    // begin/commit/rollback. Nested begin+commit would clear the outer
    // metadata snapshot and bump generation mid-batch, breaking sibling
    // sub-ops (second replace-pattern then fails closed).
    int replaced_count = 0;
    std::vector<aura::ast::NodeId> dirty_parents;
    dirty_parents.reserve(matches.size());
    const bool nested_outer_batch = flat.atomic_batch_active();
    if (!nested_outer_batch)
        flat.begin_atomic_batch();
    // Issue #3066: lockless replace-pattern batch shares one join mid.
    (void)aura::compiler::typed_audit::pin_composite_batch_join_mid();
    // Issue #4434: a User match can unlink a MacroIntroduced child.
    // Refuse before any set_child when :allow-macro? is false.
    if (!(get_allow_macro_mutate() || parse_allow_macro_opt_out(a))) {
        for (const auto& match_ref : matches) {
            if (!match_ref.is_valid_in(flat))
                continue;
            aura::ast::NodeId hit = aura::ast::NULL_NODE;
            flat.walk_subtree(match_ref.id, [&](aura::ast::NodeId id) {
                if (hit == aura::ast::NULL_NODE && flat.is_macro_introduced(id))
                    hit = id;
            });
            if (hit == aura::ast::NULL_NODE)
                continue;
            flat.note_replace_pattern_hygiene_reject();
            record_hygiene_violation_attempt();
            note_hygiene_last_limit_reason(kHygieneLimitReasonMacroIntroduced);
            if (!nested_outer_batch)
                flat.rollback_atomic_batch();
            return std::unexpected(aura::diag::Diagnostic{
                aura::diag::ErrorKind::InternalError,
                "batch :replace-pattern: cannot unlink MacroIntroduced child without "
                ":allow-macro? #t"});
        }
    }
    for (auto& match_ref : matches) {
        // Issue #2800: gen-stale or free-slot → skip (no set_child on raw id).
        if (!match_ref.is_valid_in(flat)) {
            flat.note_replace_pattern_stale_nodeid_prevented();
            continue;
        }
        auto match_id = match_ref.id;
        auto child_idx_opt = parent_child_index_if_attached(flat, match_id);
        if (!child_idx_opt) {
            // parent_of may be non-null but children_ reverse edge missing.
            flat.note_replace_pattern_stale_nodeid_prevented();
            continue;
        }
        auto parent_id = flat.parent_of(match_id);
        std::string filled_repl = repl_template;
        // Issue #1694: snapshot pre-parse size; resolve parent only in that
        // range after parse (do not treat parse-appended nodes as parents).
        // Issue #2798: free_orphan_nodes_from on every skip after parse so
        // unlinked replacement trees do not accumulate (rollback_atomic_batch
        // only clears bump suppression — not parse appends).
        const auto size_before_parse = static_cast<std::size_t>(flat.size());
        auto free_repl_parse_orphans = [&flat, size_before_parse]() {
            if (size_before_parse < flat.size())
                (void)flat.free_orphan_nodes_from(
                    static_cast<aura::ast::NodeId>(size_before_parse));
        };
        auto repl_pr = aura::parser::parse_to_flat(filled_repl, flat, *workspace_pool_);
        if (!repl_pr.success || repl_pr.root == aura::ast::NULL_NODE) {
            free_repl_parse_orphans(); // #2798 partial/failed parse
            continue;
        }
        // Post-parse: do not use is_valid_in (parse may restamp outside batch
        // suppression edge cases). Re-check live match + reverse parent edge
        // among pre-parse nodes only (#1694 / #2800).
        if (static_cast<std::size_t>(match_id) >= size_before_parse ||
            !flat.is_live_node(match_id)) {
            free_repl_parse_orphans(); // #2798
            flat.note_replace_pattern_stale_nodeid_prevented();
            continue;
        }
        auto parent_ok = [&]() -> bool {
            if (parent_id == aura::ast::NULL_NODE ||
                static_cast<std::size_t>(parent_id) >= size_before_parse ||
                !flat.is_live_node(parent_id))
                return false;
            auto pv = flat.get(parent_id);
            return *child_idx_opt < pv.children.size() && pv.child(*child_idx_opt) == match_id;
        };
        if (!parent_ok()) {
            child_idx_opt = parent_child_index_if_attached(flat, match_id);
            if (!child_idx_opt) {
                free_repl_parse_orphans(); // #2798 unmatched slot
                flat.note_replace_pattern_stale_nodeid_prevented();
                continue;
            }
            parent_id = flat.parent_of(match_id);
            if (!parent_ok()) {
                free_repl_parse_orphans(); // #2798
                flat.note_replace_pattern_stale_nodeid_prevented();
                continue;
            }
        }
        // Issue #4248: capture MI before install; propagate onto replacement
        // when the match was MacroIntroduced (public replace-pattern parity).
        const bool match_was_macro = flat.is_macro_introduced(match_id);
        flat.set_child(parent_id, *child_idx_opt, repl_pr.root);
        if (match_was_macro)
            primitives_detail::propagate_macro_introduced_marker(
                *this, flat, repl_pr.root,
                primitives_detail::parse_no_auto_restamp_opt_out(*this, a));
        dirty_parents.push_back(parent_id);
        ++replaced_count;
    }
    if (replaced_count == 0) {
        // Do not rollback_atomic_batch when nested — outer batch owns the
        // batch lifetime (#2802 sibling isolation / outer commit contract).
        if (!nested_outer_batch)
            flat.rollback_atomic_batch();
        // Issue #2798: free any remaining parse appends from skip paths
        // (belt-and-suspenders if a continue missed free).
        if (static_cast<std::size_t>(end_id) < flat.size())
            (void)flat.free_orphan_nodes_from(static_cast<aura::ast::NodeId>(end_id));
        return std::unexpected(aura::diag::Diagnostic{
            aura::diag::ErrorKind::InternalError,
            "batch :replace-pattern: no matches found (or all parse-failed)"});
    }
    if (!nested_outer_batch)
        flat.commit_atomic_batch();
    // Issue #2961: dirty cascade + restamp (parity with public replace-pattern).
    for (auto pid : dirty_parents) {
        if (pid != aura::ast::NULL_NODE && flat.is_live_node(pid))
            flat.mark_dirty_upward(pid);
    }
    flat.restamp_all_node_generations();
    invalidate_tag_arity_index();
    // Issue #4935: the next eval-current specializes a define from
    // function_sources_, not from the flat. rebind republishes that row and
    // marks the define dirty (see the #4324/#3918 block below); this batch
    // primitive used to leave both on the pre-batch body, so query:code showed
    // the replacement while (f) still called the old closure. Publish the
    // owning define of every dirty parent the same way.
    for (auto pid : dirty_parents) {
        auto cur = pid;
        for (int hop = 0; hop < 64 && cur != aura::ast::NULL_NODE && cur < flat.size(); ++hop) {
            if (flat.is_free_slot(cur))
                break;
            if (flat.tag(cur) == aura::ast::NodeTag::Define) {
                const auto name = workspace_pool_->resolve(flat.sym_id(cur));
                if (!name.empty()) {
                    const std::string define_src =
                        aura::ast::unparse_to_string(flat, *workspace_pool_, cur);
                    if (update_function_source_fn_ && !define_src.empty())
                        update_function_source_fn_(std::string(name), define_src);
                    if (mark_define_dirty_fn_)
                        mark_define_dirty_fn_(std::string(name));
                }
                break;
            }
            cur = flat.parent_of(cur);
        }
    }
    // Issue #1696: multi-node op — NULL_NODE sentinel, not NodeId 0.
    flat.add_mutation(aura::ast::NULL_NODE, "replace-pattern", pattern_str, repl_template, summary);
    return make_bool(true);
}

// Issue #1900: lockless variant of (mutate :replace-subtree).
// Hygiene gate kept inline (per-#142 contract).
EvalResult Evaluator::eval_flat_apply_mutate_replace_subtree(std::span<const types::EvalValue> a) {
    EVAL_FLAT_HOLD_BUDGET_POLL();
    if (a.size() < 2 || !is_int(a[0]) || !is_string(a[1]) || !workspace_flat_ || !workspace_pool_)
        return std::unexpected(aura::diag::Diagnostic{
            aura::diag::ErrorKind::ArityMismatch,
            "batch :replace-subtree requires node-id (int) and new-code (string)"});
    auto target = static_cast<aura::ast::NodeId>(as_int(a[0]));
    auto code_idx = as_string_idx(a[1]);
    if (code_idx >= string_heap_.size())
        return std::unexpected(
            aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                   "batch :replace-subtree: code string index out of range"});
    auto& flat = *workspace_flat_;
    if (target == aura::ast::NULL_NODE || target >= flat.size())
        return std::unexpected(aura::diag::Diagnostic{
            aura::diag::ErrorKind::InternalError, "batch :replace-subtree: node-id out of range"});
    // Issue #3061 / Issue #3213: dual-track :allow-macro? (parity with
    // public mutate:replace-subtree). Global flag is not required when
    // the kwarg is present. Soft/Off: no parse unless MacroIntroduced
    // and global is false.
    // Issue #4127: capture MI state for the install-site marker propagate
    // (public parity: allow_macro_rs && target_was_macro at the #3061 arm).
    const bool target_was_macro = flat.is_macro_introduced(target);
    if (target_was_macro) {
        if (!(get_allow_macro_mutate() || parse_allow_macro_opt_out(a))) {
            record_hygiene_violation_attempt();
            note_hygiene_last_limit_reason(kHygieneLimitReasonMacroIntroduced);
            return std::unexpected(aura::diag::Diagnostic{
                aura::diag::ErrorKind::InternalError,
                "batch :replace-subtree: cannot mutate macro-introduced node"});
        }
        // Issue #3652: the opt-out arm still requires MacroSelfEvo (#3542
        // face) under Restricted/Strict. Soft/Off: one mode load.
        if (effect_sandbox_mode() != 0) {
            if (deny_macro_opt_out_without_mse(*this, target))
                return std::unexpected(aura::diag::Diagnostic{
                    aura::diag::ErrorKind::InternalError,
                    "batch :replace-subtree: mutation of MacroIntroduced requires "
                    "MacroSelfEvo capability (mutate :replace-subtree :allow-macro? #t)"});
            // Issue #4127: MSE-validated allow — latch for the #3637 net
            // (parity with the public reject_structural_macro_hygiene allow
            // arm, #4035). Soft/Off early-out stays latch-free.
            note_boundary_macro_allow_latch();
        }
    }
    auto new_code = string_at(code_idx);
    std::string summary =
        (a.size() > 2 && is_string(a[2])) ? string_at(as_string_idx(a[2])) : "replace-subtree";
    auto parent_id = flat.parent_of(target);
    std::uint32_t child_idx = 0;
    bool found_slot = false;
    if (parent_id != aura::ast::NULL_NODE && parent_id < flat.size()) {
        auto pv = flat.get(parent_id);
        for (std::size_t ci = 0; ci < pv.children.size(); ++ci) {
            if (pv.child(ci) == target) {
                child_idx = static_cast<std::uint32_t>(ci);
                found_slot = true;
                break;
            }
        }
    }
    if (!found_slot)
        return std::unexpected(
            aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                   "batch :replace-subtree: target has no parent slot to replace"});
    // Issue #1697 / #1685: re-validate parent/slot after parse; re-derive
    // from target if the pre-parse edge is no longer attached.
    // Use is_live_node not StableNodeRef::is_valid_in — parse_to_flat
    // restamps generations (#273 / #1699).
    const auto size_before_parse = static_cast<std::size_t>(flat.size());
    auto pr = aura::parser::parse_to_flat(new_code, flat, *workspace_pool_);
    if (!pr.success || pr.root == aura::ast::NULL_NODE)
        return std::unexpected(aura::diag::Diagnostic{aura::diag::ErrorKind::ParseError,
                                                      "batch :replace-subtree: parse failed"});
    // Issue #2797: hygiene on the *new* subtree (not only the target).
    // Target MacroIntroduced is blocked above; a macro-provenance body
    // installed under a normal parent would still defeat #142. Same gap
    // as #2792 rebind new_value. Free parse orphans on reject.
    {
        aura::ast::NodeId hit = aura::ast::NULL_NODE;
        flat.walk_subtree(pr.root, [&](aura::ast::NodeId id) {
            if (hit == aura::ast::NULL_NODE && flat.is_macro_introduced(id))
                hit = id;
        });
        if (hit != aura::ast::NULL_NODE) {
            if (!(get_allow_macro_mutate() || parse_allow_macro_opt_out(a))) {
                if (size_before_parse < flat.size())
                    (void)flat.free_orphan_nodes_from(
                        static_cast<aura::ast::NodeId>(size_before_parse));
                return std::unexpected(aura::diag::Diagnostic{
                    aura::diag::ErrorKind::InternalError,
                    "batch :replace-subtree: cannot install macro-introduced body"});
            }
            // Issue #3652: the opt-out arm still requires MacroSelfEvo
            // (#3542 face) under Restricted/Strict. Free parse orphans on
            // reject.
            if (effect_sandbox_mode() != 0 && deny_macro_opt_out_without_mse(*this, hit)) {
                if (size_before_parse < flat.size())
                    (void)flat.free_orphan_nodes_from(
                        static_cast<aura::ast::NodeId>(size_before_parse));
                return std::unexpected(aura::diag::Diagnostic{
                    aura::diag::ErrorKind::InternalError,
                    "batch :replace-subtree: MacroIntroduced body requires "
                    "MacroSelfEvo capability (mutate :replace-subtree :allow-macro? #t)"});
            }
        }
    }
    // Issue #4434: set_child unlinks target. A User parent can still hold a
    // MacroIntroduced child. Walk that subtree before the unlink.
    if (!(get_allow_macro_mutate() || parse_allow_macro_opt_out(a))) {
        aura::ast::NodeId old_hit = aura::ast::NULL_NODE;
        flat.walk_subtree(target, [&](aura::ast::NodeId id) {
            if (old_hit == aura::ast::NULL_NODE && flat.is_macro_introduced(id))
                old_hit = id;
        });
        if (old_hit != aura::ast::NULL_NODE) {
            if (size_before_parse < flat.size())
                (void)flat.free_orphan_nodes_from(
                    static_cast<aura::ast::NodeId>(size_before_parse));
            record_hygiene_violation_attempt();
            note_hygiene_last_limit_reason(kHygieneLimitReasonMacroIntroduced);
            return std::unexpected(aura::diag::Diagnostic{
                aura::diag::ErrorKind::InternalError,
                "batch :replace-subtree: cannot unlink MacroIntroduced child without "
                ":allow-macro? #t"});
        }
    }
    auto parent_slot_ok = [&]() -> bool {
        if (parent_id == aura::ast::NULL_NODE ||
            static_cast<std::size_t>(parent_id) >= size_before_parse ||
            !flat.is_live_node(parent_id))
            return false;
        auto pv = flat.get(parent_id);
        return child_idx < pv.children.size() && pv.child(child_idx) == target;
    };
    if (!parent_slot_ok()) {
        if (static_cast<std::size_t>(target) >= size_before_parse || !flat.is_live_node(target))
            return std::unexpected(
                aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                       "batch :replace-subtree: target invalid after parse"});
        parent_id = flat.parent_of(target);
        if (parent_id == aura::ast::NULL_NODE ||
            static_cast<std::size_t>(parent_id) >= size_before_parse ||
            !flat.is_live_node(parent_id))
            return std::unexpected(
                aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                       "batch :replace-subtree: parent edge lost after parse"});
        // Re-scan child index among pre-parse parent children.
        child_idx = 0;
        found_slot = false;
        {
            auto pv = flat.get(parent_id);
            for (std::size_t ci = 0; ci < pv.children.size(); ++ci) {
                if (pv.child(ci) == target) {
                    child_idx = static_cast<std::uint32_t>(ci);
                    found_slot = true;
                    break;
                }
            }
        }
        if (!found_slot || !parent_slot_ok())
            return std::unexpected(
                aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                       "batch :replace-subtree: parent invalid after parse"});
    }
    flat.set_child(parent_id, child_idx, pr.root);
    flat.mark_dirty_upward_fast(parent_id, aura::ast::FlatAST::kGeneralDirty);
    flat.add_mutation_subtree(pr.root, parent_id, child_idx, "<batch-captured>", "replace-subtree",
                              summary);
    // Issue #4127: allowed MacroIntroduced target → propagate the marker /
    // restamp onto the installed body (parity with public mutate:replace-subtree
    // #3061 arm). Reaching install with target_was_macro implies allow (the
    // gates above deny otherwise), and :no-auto-restamp? #t still suppresses.
    if (target_was_macro)
        primitives_detail::propagate_macro_introduced_marker(
            *this, flat, pr.root, primitives_detail::parse_no_auto_restamp_opt_out(*this, a));
    return make_bool(true);
}

// Issue #1900: lockless variant of (mutate :splice).
EvalResult Evaluator::eval_flat_apply_mutate_splice(std::span<const types::EvalValue> a) {
    EVAL_FLAT_HOLD_BUDGET_POLL();
    if (a.size() < 3 || !is_int(a[0]) || !is_int(a[1]) || !workspace_flat_ || !workspace_pool_)
        return std::unexpected(
            aura::diag::Diagnostic{aura::diag::ErrorKind::ArityMismatch,
                                   "batch :splice requires parent-id, position, code-strings..."});
    auto parent = static_cast<aura::ast::NodeId>(as_int(a[0]));
    auto pos = static_cast<std::uint32_t>(as_int(a[1]));
    auto& flat = *workspace_flat_;
    // Issue #1699 / #1690: parent must stay a live pre-parse node across
    // each append in the multi-arg loop (6th capture-before-parse site).
    // Do not use StableNodeRef::is_valid_in post-parse: parse_to_flat
    // restamps all node generations (#273), which would false-fail.
    if (parent == aura::ast::NULL_NODE || parent >= flat.size() || !flat.is_live_node(parent))
        return std::unexpected(aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                                      "batch :splice: parent out of range"});
    // Issue #3027 / Issue #3213: dual-track :allow-macro? on MacroIntroduced
    // spine (parity with public mutate:splice). Soft/Off: no parse unless
    // MacroIntroduced and global is false.
    // Issue #4248: capture MI for install-site marker propagate.
    const bool parent_was_macro_spl = flat.is_macro_introduced(parent);
    if (parent_was_macro_spl) {
        if (!(get_allow_macro_mutate() || parse_allow_macro_opt_out(a))) {
            record_hygiene_violation_attempt();
            note_hygiene_last_limit_reason(kHygieneLimitReasonMacroIntroduced);
            return std::unexpected(
                aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                       "batch :splice: cannot splice MacroIntroduced without "
                                       "public mutate:splice :allow-macro? #t"});
        }
        // Issue #3652: the opt-out arm still requires MacroSelfEvo (#3542
        // face) under Restricted/Strict. Soft/Off: one mode load.
        if (effect_sandbox_mode() != 0) {
            if (deny_macro_opt_out_without_mse(*this, parent))
                return std::unexpected(aura::diag::Diagnostic{
                    aura::diag::ErrorKind::InternalError,
                    "batch :splice: mutation of MacroIntroduced requires "
                    "MacroSelfEvo capability (mutate :splice :allow-macro? #t)"});
            // Issue #4248: MSE-validated allow — latch for #3637 net.
            note_boundary_macro_allow_latch();
        }
    }
    std::vector<types::EvalValue> code_args;
    for (std::size_t i = 2; i < a.size(); ++i) {
        if (i == a.size() - 1 && i >= 3 && is_string(a[i]))
            continue;
        if (is_string(a[i]))
            code_args.push_back(a[i]);
    }
    if (code_args.empty())
        return std::unexpected(aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                                      "batch :splice: no code strings provided"});
    std::string summary = "batch splice";
    if (a.size() >= 4 && is_string(a[a.size() - 1])) {
        auto sidx = as_string_idx(a[a.size() - 1]);
        if (sidx < string_heap_.size())
            summary = string_at(sidx);
    }
    EvalValue result_list = make_void();
    std::uint32_t insert_pos = pos;
    for (auto& code_val : code_args) {
        auto cidx = as_string_idx(code_val);
        if (cidx >= string_heap_.size())
            continue;
        const auto size_before_parse = static_cast<std::size_t>(flat.size());
        auto pr = aura::parser::parse_to_flat(string_at(cidx), flat, *workspace_pool_);
        if (!pr.success || pr.root == aura::ast::NULL_NODE)
            continue;
        // Parent is user-supplied insert target — no child edge to re-derive.
        if (static_cast<std::size_t>(parent) >= size_before_parse || !flat.is_live_node(parent))
            return std::unexpected(aura::diag::Diagnostic{
                aura::diag::ErrorKind::InternalError, "batch :splice: parent invalid after parse"});
        flat.insert_child(parent, insert_pos, pr.root);
        // Issue #4248: allowed MacroIntroduced parent → propagate onto
        // installed splice root (public mutate:splice parity).
        if (parent_was_macro_spl)
            primitives_detail::propagate_macro_introduced_marker(*this, flat, pr.root);
        flat.add_mutation(parent, "splice", std::to_string(insert_pos), string_at(cidx), summary);
        flat.mark_dirty_upward_fast(parent);
        auto pid = pairs_.size();
        pairs_.push_back({make_int(static_cast<std::int64_t>(pr.root)), result_list});
        result_list = make_pair(pid);
        ++insert_pos;
    }
    EvalValue reversed = make_void();
    auto cur = result_list;
    while (is_pair(cur)) {
        auto idx = as_pair_idx(cur);
        if (idx >= pairs_.size())
            break;
        auto ridx = pairs_.size();
        pairs_.push_back({pairs_.load_car(PairSlotId::from_size(idx)), reversed});
        reversed = make_pair(ridx);
        cur = pairs_.load_cdr(PairSlotId::from_size(idx));
    }
    return reversed;
}

// Issue #1900: lockless variant of (mutate :wrap).
// Issue #1700: re-validate parent_of_target after parse; resolve parents
// via parent_of (not O(N×C)); is_live_node not is_valid_in post-restamp.
EvalResult Evaluator::eval_flat_apply_mutate_wrap(std::span<const types::EvalValue> a) {
    EVAL_FLAT_HOLD_BUDGET_POLL();
    if (a.size() < 2 || !is_int(a[0]) || !is_string(a[1]) || !workspace_flat_ || !workspace_pool_)
        return std::unexpected(aura::diag::Diagnostic{
            aura::diag::ErrorKind::ArityMismatch,
            "batch :wrap requires node-id and wrapper-template (with '_' placeholder)"});
    auto node = static_cast<aura::ast::NodeId>(as_int(a[0]));
    auto tmpl_idx = as_string_idx(a[1]);
    if (tmpl_idx >= string_heap_.size())
        return std::unexpected(
            aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                   "batch :wrap: template string index out of range"});
    auto& flat = *workspace_flat_;
    if (node == aura::ast::NULL_NODE || node >= flat.size() || !flat.is_live_node(node))
        return std::unexpected(aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                                      "batch :wrap: node out of range"});
    // Issue #3027 / Issue #3213: dual-track :allow-macro? (parity with
    // public mutate:wrap). Soft/Off: no parse unless MacroIntroduced
    // and global is false.
    // Issue #4248: capture MI for install-site marker propagate.
    const bool node_was_macro_wrap = flat.is_macro_introduced(node);
    if (node_was_macro_wrap) {
        if (!(get_allow_macro_mutate() || parse_allow_macro_opt_out(a))) {
            record_hygiene_violation_attempt();
            note_hygiene_last_limit_reason(kHygieneLimitReasonMacroIntroduced);
            return std::unexpected(
                aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                       "batch :wrap: cannot wrap MacroIntroduced without "
                                       "public mutate:wrap :allow-macro? #t"});
        }
        // Issue #3652: the opt-out arm still requires MacroSelfEvo (#3542
        // face) under Restricted/Strict. Soft/Off: one mode load.
        if (effect_sandbox_mode() != 0) {
            if (deny_macro_opt_out_without_mse(*this, node))
                return std::unexpected(aura::diag::Diagnostic{
                    aura::diag::ErrorKind::InternalError,
                    "batch :wrap: mutation of MacroIntroduced requires "
                    "MacroSelfEvo capability (mutate :wrap :allow-macro? #t)"});
            // Issue #4248: MSE-validated allow — latch for #3637 net.
            note_boundary_macro_allow_latch();
        }
    }
    std::string summary = (a.size() > 2 && is_string(a[2])) ? string_at(as_string_idx(a[2]))
                                                            : "wrap node " + std::to_string(node);
    auto parent_of_target = flat.parent_of(node);
    int child_idx_in_parent = -1;
    if (parent_of_target != aura::ast::NULL_NODE && flat.is_live_node(parent_of_target)) {
        auto pv = flat.get(parent_of_target);
        for (std::size_t ci = 0; ci < pv.children.size(); ++ci) {
            if (pv.child(ci) == node) {
                child_idx_in_parent = static_cast<int>(ci);
                break;
            }
        }
    }
    if (parent_of_target == aura::ast::NULL_NODE || child_idx_in_parent < 0)
        return std::unexpected(
            aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                   "batch :wrap: node " + std::to_string(node) + " has no parent"});
    auto tmpl = string_at(tmpl_idx);
    auto sentinel_pos = tmpl.find('_');
    if (sentinel_pos == std::string::npos)
        return std::unexpected(
            aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                   "batch :wrap: wrapper-template must contain a '_' placeholder"});
    std::string sentinel = "__WRAP_TARGET_" + std::to_string(node) + "__";
    auto parsed_tmpl = tmpl.substr(0, sentinel_pos) + sentinel + tmpl.substr(sentinel_pos + 1);
    const auto size_before_parse = static_cast<std::size_t>(flat.size());
    auto pr = aura::parser::parse_to_flat(parsed_tmpl, flat, *workspace_pool_);
    if (!pr.success || pr.root == aura::ast::NULL_NODE)
        return std::unexpected(aura::diag::Diagnostic{
            aura::diag::ErrorKind::ParseError, "batch :wrap: wrapper template parse failed"});
    // Re-validate target + re-derive parent edge after parse (#1700).
    if (static_cast<std::size_t>(node) >= size_before_parse || !flat.is_live_node(node))
        return std::unexpected(aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                                      "batch :wrap: target invalid after parse"});
    auto parent_slot_ok = [&]() -> bool {
        if (parent_of_target == aura::ast::NULL_NODE ||
            static_cast<std::size_t>(parent_of_target) >= size_before_parse ||
            !flat.is_live_node(parent_of_target) || child_idx_in_parent < 0)
            return false;
        auto pv = flat.get(parent_of_target);
        return static_cast<std::size_t>(child_idx_in_parent) < pv.children.size() &&
               pv.child(static_cast<std::uint32_t>(child_idx_in_parent)) == node;
    };
    if (!parent_slot_ok()) {
        parent_of_target = flat.parent_of(node);
        child_idx_in_parent = -1;
        if (parent_of_target != aura::ast::NULL_NODE &&
            static_cast<std::size_t>(parent_of_target) < size_before_parse &&
            flat.is_live_node(parent_of_target)) {
            auto pv = flat.get(parent_of_target);
            for (std::size_t ci = 0; ci < pv.children.size(); ++ci) {
                if (pv.child(ci) == node) {
                    child_idx_in_parent = static_cast<int>(ci);
                    break;
                }
            }
        }
        if (!parent_slot_ok())
            return std::unexpected(aura::diag::Diagnostic{
                aura::diag::ErrorKind::InternalError, "batch :wrap: parent invalid after parse"});
    }
    auto sentinel_sym = workspace_pool_->intern(sentinel);
    aura::ast::NodeId sentinel_id = aura::ast::NULL_NODE;
    aura::ast::NodeId sentinel_parent = aura::ast::NULL_NODE;
    int sentinel_child_idx = -1;
    for (aura::ast::NodeId sid = static_cast<aura::ast::NodeId>(size_before_parse);
         sid < flat.size(); ++sid) {
        if (!flat.is_live_node(sid))
            continue;
        auto sv = flat.get(sid);
        if (sv.tag == aura::ast::NodeTag::Variable && sv.sym_id == sentinel_sym) {
            sentinel_id = sid;
            sentinel_parent = flat.parent_of(sid);
            if (sentinel_parent != aura::ast::NULL_NODE && flat.is_live_node(sentinel_parent)) {
                auto p2v = flat.get(sentinel_parent);
                for (std::size_t ci = 0; ci < p2v.children.size(); ++ci) {
                    if (p2v.child(ci) == sid) {
                        sentinel_child_idx = static_cast<int>(ci);
                        break;
                    }
                }
            }
            break;
        }
    }
    if (sentinel_id == aura::ast::NULL_NODE || sentinel_parent == aura::ast::NULL_NODE ||
        sentinel_child_idx < 0 || !flat.is_live_node(sentinel_parent))
        return std::unexpected(aura::diag::Diagnostic{
            aura::diag::ErrorKind::InternalError,
            "batch :wrap: sentinel placeholder not found in parsed wrapper"});
    flat.set_child(sentinel_parent, static_cast<std::uint32_t>(sentinel_child_idx), node);
    flat.set_child(parent_of_target, static_cast<std::uint32_t>(child_idx_in_parent), pr.root);
    // Issue #4248: allowed MacroIntroduced wrap → propagate onto wrapper
    // root (public mutate:wrap parity).
    if (node_was_macro_wrap)
        primitives_detail::propagate_macro_introduced_marker(*this, flat, pr.root);
    flat.add_mutation(node, "wrap", parsed_tmpl, summary, summary);
    flat.mark_dirty_upward_fast(parent_of_target);
    return make_int(static_cast<std::int64_t>(pr.root));
}

// Issue #1900: lockless variant of (mutate :rename-symbol).
// Issue #2961 / Issue #3213: MacroIntroduced / MacroDef sites default-reject;
// :allow-macro? #t or global allow unlocks. mark_dirty_upward + restamp
// after success.
EvalResult Evaluator::eval_flat_apply_mutate_rename_symbol(std::span<const types::EvalValue> a) {
    EVAL_FLAT_HOLD_BUDGET_POLL();
    if (a.size() < 2 || !is_string(a[0]) || !is_string(a[1]) || !workspace_flat_ ||
        !workspace_pool_)
        return std::unexpected(
            aura::diag::Diagnostic{aura::diag::ErrorKind::ArityMismatch,
                                   "batch :rename-symbol requires old-name and new-name strings"});
    auto old_name_idx = as_string_idx(a[0]);
    auto new_name_idx = as_string_idx(a[1]);
    if (old_name_idx >= string_heap_.size() || new_name_idx >= string_heap_.size())
        return std::unexpected(
            aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                   "batch :rename-symbol: string index out of range"});
    auto& flat = *workspace_flat_;
    auto old_name = string_at(old_name_idx);
    auto new_name = string_at(new_name_idx);
    auto old_sym = workspace_pool_->intern(old_name);
    auto new_sym = workspace_pool_->intern(new_name);
    std::string summary = (a.size() > 2 && is_string(a[2]))
                              ? string_at(as_string_idx(a[2]))
                              : "rename " + old_name + " -> " + new_name;
    // Issue #2961 / Issue #3213: reject if any MacroIntroduced / MacroDef
    // would be renamed unless :allow-macro? #t or global allow. Soft/Off:
    // keyword parse only on a hygiene hit (C++ `||` skips when global).
    for (aura::ast::NodeId id = 0; id < flat.size(); ++id) {
        if (!flat.is_live_node(id))
            continue;
        bool hit = (flat.sym_id(id) == old_sym);
        if (!hit && flat.tag(id) == aura::ast::NodeTag::Lambda) {
            auto v = flat.get(id);
            for (std::size_t pi = 0; pi < v.params.size(); ++pi) {
                if (v.params[pi] == old_sym) {
                    hit = true;
                    break;
                }
            }
        }
        if (!hit)
            continue;
        if (flat.is_macro_introduced(id) || flat.tag(id) == aura::ast::NodeTag::MacroDef) {
            if (!(get_allow_macro_mutate() || parse_allow_macro_opt_out(a))) {
                flat.note_rename_symbol_hygiene_reject();
                record_hygiene_violation_attempt();
                note_hygiene_last_limit_reason(kHygieneLimitReasonMacroIntroduced);
                return std::unexpected(aura::diag::Diagnostic{
                    aura::diag::ErrorKind::InternalError,
                    "batch :rename-symbol: MacroIntroduced / MacroDef site requires "
                    "public mutate:rename-symbol with :allow-macro? #t"});
            }
            // Issue #3652: the opt-out arm still requires MacroSelfEvo
            // (#3542 face) for MacroIntroduced sites under Restricted/Strict
            // (hand-written MacroDef sites keep the historical allow face).
            // Soft/Off: one mode load.
            if (flat.is_macro_introduced(id) && effect_sandbox_mode() != 0) {
                if (deny_macro_opt_out_without_mse(*this, id))
                    return std::unexpected(aura::diag::Diagnostic{
                        aura::diag::ErrorKind::InternalError,
                        "batch :rename-symbol: MacroIntroduced site requires MacroSelfEvo "
                        "capability (mutate :rename-symbol :allow-macro? #t)"});
                // Issue #4248: MSE-validated allow — latch for #3637 net
                // (once per allowed MI site; Soft/Off latch-free).
                note_boundary_macro_allow_latch();
            }
        }
    }
    int count = 0;
    for (aura::ast::NodeId id = 0; id < flat.size(); ++id) {
        if (flat.sym_id(id) == old_sym) {
            auto tag = flat.tag(id);
            if (tag == aura::ast::NodeTag::Variable || tag == aura::ast::NodeTag::Define ||
                tag == aura::ast::NodeTag::DefineType || tag == aura::ast::NodeTag::DefineModule ||
                tag == aura::ast::NodeTag::Let || tag == aura::ast::NodeTag::LetRec ||
                tag == aura::ast::NodeTag::Set || tag == aura::ast::NodeTag::MacroDef) {
                flat.sym_id(id) = new_sym;
                flat.mark_dirty_upward(id);
                ++count;
            }
        }
    }
    for (aura::ast::NodeId id = 0; id < flat.size(); ++id) {
        if (flat.tag(id) == aura::ast::NodeTag::Lambda) {
            const std::size_t n = flat.rename_param(id, old_sym, new_sym, nullptr);
            if (n > 0) {
                flat.mark_dirty_upward(id);
                count += static_cast<int>(n);
            }
        }
    }
    if (count == 0)
        return std::unexpected(aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                                      "batch :rename-symbol: symbol \"" + old_name +
                                                          "\" not found in AST"});
    // Issue #2961: restamp so StableNodeRef gens invalidate after multi-site rename.
    flat.restamp_all_node_generations();
    // Issue #1696: multi-node rename — NULL_NODE sentinel, not NodeId 0.
    flat.add_mutation(aura::ast::NULL_NODE, "rename-symbol", old_name, new_name, summary);
    return make_bool(true);
}

// Issue #1900: lockless variant of (mutate :move-node).
// Issue #2801 / #142: MacroIntroduced target rejected (parity with
// replace-subtree). Moving a macro-internal node into a non-macro
// parent would hoist macro scope bindings — hygiene contract leak.
// Issue #3815: also gate new_parent spine (parity with insert-child /
// splice) so a User node cannot hop under MacroIntroduced without
// :allow-macro? / MacroSelfEvo under Restricted/Strict.
EvalResult Evaluator::eval_flat_apply_mutate_move_node(std::span<const types::EvalValue> a) {
    EVAL_FLAT_HOLD_BUDGET_POLL();
    if (a.size() < 3 || !is_int(a[0]) || !is_int(a[1]) || !is_int(a[2]) || !workspace_flat_)
        return std::unexpected(aura::diag::Diagnostic{
            aura::diag::ErrorKind::ArityMismatch,
            "batch :move-node requires node-id, new-parent-id, new-position"});
    auto node = static_cast<aura::ast::NodeId>(as_int(a[0]));
    auto new_parent = static_cast<aura::ast::NodeId>(as_int(a[1]));
    auto new_pos = static_cast<std::uint32_t>(as_int(a[2]));
    auto& flat = *workspace_flat_;
    if (node >= flat.size() || new_parent >= flat.size() || node == aura::ast::NULL_NODE ||
        new_parent == aura::ast::NULL_NODE)
        return std::unexpected(aura::diag::Diagnostic{
            aura::diag::ErrorKind::InternalError, "batch :move-node: node or parent out of range"});
    // Issue #2801 / Issue #3061 / Issue #3213: dual-track :allow-macro?
    // before cycle / detach (parity with public mutate:move-node).
    // Soft/Off: no parse unless MacroIntroduced and global is false.
    // Issue #2801 / Issue #3061 / Issue #3213: dual-track :allow-macro?
    // before cycle / detach (parity with public mutate:move-node).
    // Soft/Off: no parse unless MacroIntroduced and global is false.
    // Issue #4127: capture MI state for the install-site marker propagate
    // (public parity: allow_macro_mv && (was_macro_mv || parent_was_macro_mv)).
    const bool was_macro_mv = flat.is_macro_introduced(node);
    const bool parent_was_macro_mv = flat.is_macro_introduced(new_parent);
    if (was_macro_mv) {
        if (!(get_allow_macro_mutate() || parse_allow_macro_opt_out(a))) {
            flat.note_move_node_hygiene_reject();
            record_hygiene_violation_attempt();
            note_hygiene_last_limit_reason(kHygieneLimitReasonMacroIntroduced);
            return std::unexpected(
                aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                       "batch :move-node: cannot move macro-introduced node"});
        }
        // Issue #3652: the opt-out arm still requires MacroSelfEvo (#3542
        // face) under Restricted/Strict. Soft/Off: one mode load.
        if (effect_sandbox_mode() != 0) {
            if (deny_macro_opt_out_without_mse(*this, node))
                return std::unexpected(aura::diag::Diagnostic{
                    aura::diag::ErrorKind::InternalError,
                    "batch :move-node: mutation of MacroIntroduced requires "
                    "MacroSelfEvo capability (mutate :move-node :allow-macro? #t)"});
            // Issue #4127: MSE-validated allow — latch for the #3637 net
            // (moved-node arm, public reject_structural parity #4035).
            note_boundary_macro_allow_latch();
        }
    }
    // Issue #3815: dest parent spine — same dual-track + #3652 MSE face as
    // insert-child / splice. Soft/Off: zero extra when parent is not
    // MacroIntroduced (single is_macro_introduced load).
    if (parent_was_macro_mv) {
        if (!(get_allow_macro_mutate() || parse_allow_macro_opt_out(a))) {
            record_hygiene_violation_attempt();
            note_hygiene_last_limit_reason(kHygieneLimitReasonMacroIntroduced);
            return std::unexpected(aura::diag::Diagnostic{
                aura::diag::ErrorKind::InternalError,
                "batch :move-node: cannot move into MacroIntroduced parent without "
                "public mutate:move-node :allow-macro? #t"});
        }
        if (effect_sandbox_mode() != 0) {
            if (deny_macro_opt_out_without_mse(*this, new_parent))
                return std::unexpected(aura::diag::Diagnostic{
                    aura::diag::ErrorKind::InternalError,
                    "batch :move-node: mutation of MacroIntroduced requires "
                    "MacroSelfEvo capability (mutate :move-node :allow-macro? #t)"});
            // Issue #4127: MSE-validated allow — latch for the #3637 net
            // (dest-parent arm, public reject_structural parity #4035).
            note_boundary_macro_allow_latch();
        }
    }
    if (node == new_parent)
        return std::unexpected(aura::diag::Diagnostic{
            aura::diag::ErrorKind::InternalError, "batch :move-node: cannot move node to itself"});
    {
        auto p = flat.parent_of(new_parent);
        while (p != aura::ast::NULL_NODE) {
            if (p == node)
                return std::unexpected(aura::diag::Diagnostic{
                    aura::diag::ErrorKind::InternalError,
                    "batch :move-node: new parent is a descendant of moved node"});
            auto next = flat.parent_of(p);
            if (next == p)
                break;
            p = next;
        }
    }
    auto cur_parent = flat.parent_of(node);
    if (cur_parent == aura::ast::NULL_NODE)
        return std::unexpected(
            aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                   "batch :move-node: node has no parent (possibly the root)"});
    int cur_idx = -1;
    auto cpv = flat.get(cur_parent);
    for (std::size_t ci = 0; ci < cpv.children.size(); ++ci) {
        if (cpv.child(ci) == node) {
            cur_idx = static_cast<int>(ci);
            break;
        }
    }
    if (cur_idx < 0)
        return std::unexpected(
            aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                   "batch :move-node: node not found in parent's children list"});
    // Issue #2794: already at the requested parent+index → idempotent no-op
    // success. Must NOT detach/reinsert (that would leave a NULL_NODE hole)
    // and must NOT signal failure to mutate:atomic-batch. Return #t (same as
    // a real move) so the bool-false heuristic never mis-classifies this.
    if (cur_parent == new_parent && static_cast<std::uint32_t>(cur_idx) == new_pos)
        return make_bool(true);
    std::string summary = (a.size() > 3 && is_string(a[3])) ? string_at(as_string_idx(a[3]))
                                                            : "move node " + std::to_string(node);
    // Issue #2803: try_move_child reattaches on insert failure so partial
    // detach cannot leave a NULL_NODE hole / dangling node.
    if (!flat.try_move_child(cur_parent, static_cast<std::uint32_t>(cur_idx), new_parent,
                             new_pos)) {
        return std::unexpected(aura::diag::Diagnostic{
            aura::diag::ErrorKind::InternalError,
            "batch :move-node: insert failed; node reattached (no dangling hole)"});
    }
    // Issue #4127: allowed MacroIntroduced move OR hop under a
    // MacroIntroduced parent → propagate marker / restamp (parity with the
    // public mutate:move-node #3061/#3815 arm). Reaching install with either
    // flag implies allow (the gates above deny otherwise).
    if (was_macro_mv || parent_was_macro_mv)
        primitives_detail::propagate_macro_introduced_marker(
            *this, flat, node, primitives_detail::parse_no_auto_restamp_opt_out(*this, a));
    flat.add_mutation(node, "move-node", std::to_string(cur_parent), std::to_string(new_parent),
                      summary);
    flat.mark_dirty_upward_fast(new_parent);
    return make_bool(true);
}

// Issue #1900: lockless variant of (mutate :inline-call).
EvalResult Evaluator::eval_flat_apply_mutate_inline_call(std::span<const types::EvalValue> a) {
    EVAL_FLAT_HOLD_BUDGET_POLL();
    if (a.empty() || !is_int(a[0]) || !workspace_flat_ || !workspace_pool_)
        return std::unexpected(aura::diag::Diagnostic{aura::diag::ErrorKind::ArityMismatch,
                                                      "batch :inline-call requires call-node-id"});
    auto call_id = static_cast<aura::ast::NodeId>(as_int(a[0]));
    auto& flat = *workspace_flat_;
    if (call_id >= flat.size())
        return std::unexpected(aura::diag::Diagnostic{
            aura::diag::ErrorKind::InternalError, "batch :inline-call: call node out of range"});
    // Issue #3027 / Issue #3213: dual-track :allow-macro? (parity with
    // public mutate:inline-call). Soft/Off: no parse unless MacroIntroduced
    // and global is false.
    // Issue #4248: capture MI for install-site marker propagate.
    bool was_macro_inl = flat.is_macro_introduced(call_id);
    if (was_macro_inl) {
        if (!(get_allow_macro_mutate() || parse_allow_macro_opt_out(a))) {
            record_hygiene_violation_attempt();
            note_hygiene_last_limit_reason(kHygieneLimitReasonMacroIntroduced);
            return std::unexpected(aura::diag::Diagnostic{
                aura::diag::ErrorKind::InternalError,
                "batch :inline-call: cannot inline-call MacroIntroduced without "
                "public mutate:inline-call :allow-macro? #t"});
        }
        // Issue #3652: the opt-out arm still requires MacroSelfEvo (#3542
        // face) under Restricted/Strict. Soft/Off: one mode load.
        if (effect_sandbox_mode() != 0) {
            if (deny_macro_opt_out_without_mse(*this, call_id))
                return std::unexpected(aura::diag::Diagnostic{
                    aura::diag::ErrorKind::InternalError,
                    "batch :inline-call: mutation of MacroIntroduced requires "
                    "MacroSelfEvo capability (mutate :inline-call :allow-macro? #t)"});
            // Issue #4248: MSE-validated allow — latch for #3637 net.
            note_boundary_macro_allow_latch();
        }
    }
    auto cv = flat.get(call_id);
    if (cv.tag != aura::ast::NodeTag::Call || cv.children.empty())
        return std::unexpected(aura::diag::Diagnostic{
            aura::diag::ErrorKind::TypeError,
            "batch :inline-call: node " + std::to_string(call_id) + " is not a call"});
    std::string summary = (a.size() > 1 && is_string(a[1]))
                              ? string_at(as_string_idx(a[1]))
                              : "inline call " + std::to_string(call_id);
    auto func_node = cv.child(0);
    auto fv = flat.get(func_node);
    aura::ast::NodeId func_body_node = aura::ast::NULL_NODE;
    std::vector<aura::ast::SymId> formal_params;
    if (fv.tag == aura::ast::NodeTag::Variable) {
        auto sym = fv.sym_id;
        for (aura::ast::NodeId id = 0; id < flat.size(); ++id) {
            auto v = flat.get(id);
            if (v.tag == aura::ast::NodeTag::Define && v.sym_id == sym && !v.children.empty()) {
                func_body_node = v.child(0);
                break;
            }
        }
        if (func_body_node == aura::ast::NULL_NODE)
            return std::unexpected(
                aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                       "batch :inline-call: function definition not found"});
        auto bn = flat.get(func_body_node);
        if (bn.tag != aura::ast::NodeTag::Lambda)
            return std::unexpected(
                aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                       "batch :inline-call: target is not a lambda"});
        formal_params.assign(bn.params.begin(), bn.params.end());
        if (bn.children.empty())
            return std::unexpected(aura::diag::Diagnostic{
                aura::diag::ErrorKind::InternalError, "batch :inline-call: lambda body is empty"});
        func_body_node = bn.child(0);
    } else if (fv.tag == aura::ast::NodeTag::Lambda) {
        formal_params.assign(fv.params.begin(), fv.params.end());
        if (fv.children.empty())
            return std::unexpected(aura::diag::Diagnostic{
                aura::diag::ErrorKind::InternalError, "batch :inline-call: lambda body is empty"});
        func_body_node = fv.child(0);
    } else {
        return std::unexpected(
            aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                   "batch :inline-call: target function form not supported"});
    }
    if (func_body_node != aura::ast::NULL_NODE && flat.is_macro_introduced(func_body_node)) {
        if (!(get_allow_macro_mutate() || parse_allow_macro_opt_out(a))) {
            record_hygiene_violation_attempt();
            note_hygiene_last_limit_reason(kHygieneLimitReasonMacroIntroduced);
            return std::unexpected(aura::diag::Diagnostic{
                aura::diag::ErrorKind::InternalError,
                "batch :inline-call: cannot inline-call MacroIntroduced without "
                "public mutate:inline-call :allow-macro? #t"});
        }
        // Issue #3652: the opt-out arm still requires MacroSelfEvo (#3542
        // face) under Restricted/Strict. Soft/Off: one mode load.
        if (effect_sandbox_mode() != 0) {
            if (deny_macro_opt_out_without_mse(*this, func_body_node))
                return std::unexpected(aura::diag::Diagnostic{
                    aura::diag::ErrorKind::InternalError,
                    "batch :inline-call: mutation of MacroIntroduced requires "
                    "MacroSelfEvo capability (mutate :inline-call :allow-macro? #t)"});
            // Issue #4248: body MSE allow also latches #3637 net.
            note_boundary_macro_allow_latch();
        }
        was_macro_inl = true;
    }
    std::vector<aura::ast::NodeId> actual_args;
    for (std::size_t i = 1; i < cv.children.size(); ++i)
        actual_args.push_back(cv.child(i));
    if (formal_params.size() != actual_args.size())
        return std::unexpected(aura::diag::Diagnostic{
            aura::diag::ErrorKind::InternalError, "batch :inline-call: parameter count mismatch"});
    // Issue #1702: capture parent edge before DFS clone; re-validate after.
    if (call_id == aura::ast::NULL_NODE || !flat.is_live_node(call_id))
        return std::unexpected(aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                                      "batch :inline-call: call node is not live"});
    auto call_parent = flat.parent_of(call_id);
    int call_idx_in_parent = -1;
    if (call_parent != aura::ast::NULL_NODE && flat.is_live_node(call_parent)) {
        auto cpv = flat.get(call_parent);
        for (std::size_t ci = 0; ci < cpv.children.size(); ++ci) {
            if (cpv.child(ci) == call_id) {
                call_idx_in_parent = static_cast<int>(ci);
                break;
            }
        }
    }
    if (call_parent == aura::ast::NULL_NODE || call_idx_in_parent < 0)
        return std::unexpected(aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                                      "batch :inline-call: call has no parent"});
    const auto size_before_clone = static_cast<std::size_t>(flat.size());
    std::vector<aura::ast::NodeId> old_to_new(flat.size(), aura::ast::NULL_NODE);
    std::vector<aura::ast::NodeId> dfs = {func_body_node};
    while (!dfs.empty()) {
        auto cur = dfs.back();
        dfs.pop_back();
        if (cur >= old_to_new.size())
            old_to_new.resize(cur + 1, aura::ast::NULL_NODE);
        if (old_to_new[cur] != aura::ast::NULL_NODE)
            continue;
        auto v = flat.get(cur);
        aura::ast::NodeId new_id = aura::ast::NULL_NODE;
        switch (v.tag) {
            case aura::ast::NodeTag::LiteralInt:
                new_id = flat.add_literal(v.int_value);
                break;
            case aura::ast::NodeTag::LiteralFloat:
                new_id = flat.add_literal_float(v.float_value);
                break;
            case aura::ast::NodeTag::LiteralString:
                new_id = flat.add_literalstring(v.sym_id);
                break;
            case aura::ast::NodeTag::Variable: {
                bool is_param = false;
                for (std::size_t pi = 0; pi < formal_params.size(); ++pi) {
                    if (formal_params[pi] == v.sym_id) {
                        new_id = actual_args[pi];
                        is_param = true;
                        break;
                    }
                }
                if (!is_param)
                    new_id = flat.add_variable(v.sym_id);
                break;
            }
            default:
                new_id = flat.add_raw_node(v.tag);
                break;
        }
        if (new_id != aura::ast::NULL_NODE) {
            old_to_new[cur] = new_id;
            for (auto c : v.children) {
                if (c != aura::ast::NULL_NODE)
                    dfs.push_back(c);
            }
        }
    }
    for (std::size_t old_nid = 0; old_nid < old_to_new.size(); ++old_nid) {
        auto new_id = old_to_new[old_nid];
        if (new_id == aura::ast::NULL_NODE)
            continue;
        bool is_reused_arg = false;
        for (auto arg : actual_args) {
            if (arg == new_id) {
                is_reused_arg = true;
                break;
            }
        }
        if (is_reused_arg)
            continue;
        auto old_v = flat.get(static_cast<aura::ast::NodeId>(old_nid));
        if (old_v.tag == aura::ast::NodeTag::Lambda && !old_v.params.empty())
            flat.set_lambda_params(new_id, old_v.params, old_v.param_annotations);
        for (std::size_t ci = 0; ci < old_v.children.size(); ++ci) {
            auto old_child = old_v.child(ci);
            if (old_child == aura::ast::NULL_NODE)
                continue;
            if (old_child < old_to_new.size() && old_to_new[old_child] != aura::ast::NULL_NODE) {
                flat.set_child(new_id, static_cast<std::uint32_t>(ci), old_to_new[old_child]);
            } else {
                auto old_cv = flat.get(old_child);
                if (old_cv.tag == aura::ast::NodeTag::Variable) {
                    for (std::size_t pi = 0; pi < formal_params.size(); ++pi) {
                        if (formal_params[pi] == old_cv.sym_id) {
                            flat.set_child(new_id, static_cast<std::uint32_t>(ci), actual_args[pi]);
                            break;
                        }
                    }
                }
            }
        }
    }
    auto cloned_body = old_to_new[func_body_node];
    if (cloned_body == aura::ast::NULL_NODE)
        return std::unexpected(aura::diag::Diagnostic{
            aura::diag::ErrorKind::InternalError,
            "batch :inline-call: function definition not found for inlining"});
    // Issue #1702: re-validate call parent after multi-add DFS clone.
    if (static_cast<std::size_t>(call_id) >= size_before_clone || !flat.is_live_node(call_id))
        return std::unexpected(
            aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                   "batch :inline-call: call node invalid after DFS clone"});
    auto parent_slot_ok = [&]() -> bool {
        if (call_parent == aura::ast::NULL_NODE ||
            static_cast<std::size_t>(call_parent) >= size_before_clone ||
            !flat.is_live_node(call_parent) || call_idx_in_parent < 0)
            return false;
        auto cpv = flat.get(call_parent);
        return static_cast<std::size_t>(call_idx_in_parent) < cpv.children.size() &&
               cpv.child(static_cast<std::uint32_t>(call_idx_in_parent)) == call_id;
    };
    if (!parent_slot_ok()) {
        call_parent = flat.parent_of(call_id);
        call_idx_in_parent = -1;
        if (call_parent != aura::ast::NULL_NODE &&
            static_cast<std::size_t>(call_parent) < size_before_clone &&
            flat.is_live_node(call_parent)) {
            auto cpv = flat.get(call_parent);
            for (std::size_t ci = 0; ci < cpv.children.size(); ++ci) {
                if (cpv.child(ci) == call_id) {
                    call_idx_in_parent = static_cast<int>(ci);
                    break;
                }
            }
        }
        if (!parent_slot_ok())
            return std::unexpected(
                aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                       "batch :inline-call: call_parent invalid after DFS clone"});
    }
    flat.set_child(call_parent, static_cast<std::uint32_t>(call_idx_in_parent), cloned_body);
    // Issue #4248: allowed MacroIntroduced inline → propagate onto cloned
    // body (public mutate:inline-call parity).
    if (was_macro_inl)
        primitives_detail::propagate_macro_introduced_marker(*this, flat, cloned_body);
    flat.mark_dirty_upward_fast(call_parent);
    flat.add_mutation(call_id, "inline-call", summary, summary, summary);
    flat.restamp_all_node_generations();
    return make_bool(true);
}

// Issue #4465: file mode. The cause string already names the primitive
// ("vector-ref: index out of bounds", "car: not a pair").
static EvalResult file_mode_escaped_primitive(Evaluator& ev, const EvalValue& err,
                                              const aura::ast::FlatAST& f, aura::ast::NodeId form) {
    std::string msg = ev.soft_error_message(err);
    // Issue #4855: point at the form that FAILED, not at the outermost call
    // that happened to be the last frame the error escaped through. The
    // evaluator records the innermost producer of an error value; the
    // top-level form is only the fallback when nothing recorded one.
    auto loc = ev.error_location(err);
    if (!loc) {
        const auto nv = f.get(form);
        const auto line = nv.line == 0 ? 1u : nv.line;
        const auto col = nv.col == 0 ? 1u : nv.col;
        loc = aura::diag::SourceLocation{line, col, diag_fid_4916(&f)};
    }
    // Issue #4909: the program's own (error ...) is an error, a refusal is
    // effect-denied; only the rest is a type error.
    return std::unexpected(Diagnostic{ev.error_value_kind(err), std::move(msg), *loc, form});
}

// ── Phase 4: FlatAST tree-walker evaluator (EvalValue) ───────
// Issue #4454: trip the C-stack guard before the fat frame exists.
// The body prologue is ~12KB (aarch64 `sub sp, #0x3060` plus the
// saved-register window). The default 8MB stack holds about 600 of
// those frames and SIGSEGV's in the prologue (eval_flat+36) of the
// next one, so a check inside the body never returns
// "recursion depth exceeded". This wrapper is the check. eval_flat_body
// is noinline so the fat frame is not merged back into this prologue.
// 512 leaves headroom for these thin frames and the host stack under
// ulimit -s 8192.
//
// #109: the counter is not per-Evaluator (threads would share it).
// #2650 / #2649: not pure thread_local either — stackful ucontext
// fibers share one OS thread, and a TLS depth sums them. The slot is
// fiber-local (aura_eval_c_stack_depth_slot); host TLS only when no
// fiber is current.
// ── Issue #4524: interpreter float-local arm ────────────────────────
// Named-let / TCO loop accumulators rebind per iteration; the boxed path
// allocates a fresh float-pool box for every step result (and, before the
// #4524 literal intern, every float literal — the #4503 churn driver).
// The TCO backedge arms the argument node it is about to bind to a loop
// parameter; a 2-operand + - * call matching the armed node computes the
// raw double directly (fixnum-first single-branch tests) and materializes
// exactly one fresh immutable box — the interpreter-side complement of the
// #4522 JIT shadow, with the rebox at the env-boundary materialization.
// Escape semantics are identical to the boxed path by construction:
// every box is fresh and immutable, so captures / snapshots freeze their
// value exactly as before.
//
// thread_local is safe even under stackful fibers: the arm bracket
// (push → recursive eval → pop) is contiguous within one fiber, and a
// stale arm after a fiber switch can only ENABLE the fast path for an
// unarmed call — the arithmetic is bit-exact either way, never unsound.
namespace {

    struct FloatLocalArmStack {
        static constexpr std::size_t kMaxDepth = 16;
        std::array<aura::ast::NodeId, kMaxDepth> nodes{};
        std::size_t depth = 0;
        void push(aura::ast::NodeId n) noexcept {
            if (depth < kMaxDepth)
                nodes[depth++] = n;
        }
        void pop() noexcept {
            if (depth > 0)
                --depth;
        }
        [[nodiscard]] bool matches(aura::ast::NodeId n) const noexcept {
            return depth > 0 && nodes[depth - 1] == n;
        }
    };

    thread_local FloatLocalArmStack g_float_local_arm;

    struct FloatLocalArmGuard {
        explicit FloatLocalArmGuard(aura::ast::NodeId n) { g_float_local_arm.push(n); }
        ~FloatLocalArmGuard() { g_float_local_arm.pop(); }
        FloatLocalArmGuard(const FloatLocalArmGuard&) = delete;
        FloatLocalArmGuard& operator=(const FloatLocalArmGuard&) = delete;
        FloatLocalArmGuard(FloatLocalArmGuard&&) = delete;
        FloatLocalArmGuard& operator=(FloatLocalArmGuard&&) = delete;
    };

} // namespace

std::uint8_t Evaluator::let_bind_kind_cached(aura::ast::FlatAST& flat, aura::ast::NodeId id,
                                             aura::ast::SymId name, aura::ast::NodeId body) {
    // Issue #5659: the decision lives on the FlatAST, keyed by the flat's
    // write ticket, so it survives the #4745 outermost-eval clear. The
    // first unknown Let runs one bottom-up pass for the whole flat; later
    // ticks read the cached cell. A no-Define Let reads as 2 (cell).
    return flat.let_bind_kind(id, body, name);
}

void Evaluator::remember_resolved_var(aura::ast::NodeId id, aura::ast::SymId sym, const Env& env,
                                      const types::EvalValue& bound) {
    // Host only. A fiber must keep Env::lookup's #4595 gate, and the
    // vector is not synchronized.
    // Issue #4669: materialize_call_env sets parent_id and leaves the
    // parent pointer null, so a call frame used to pass the parent()
    // guard and look like top_. The stored cell index is keyed by the
    // capture-snapshot address. That address is reused after the frame
    // is reclaimed, and the freelist puts a different value (a Bool, in
    // the it-set counter) in the old index. `(+ j 1)` then reads #f.
    // Only top_ is stable across calls; a rebind bumps top_bind_gen_.
    if (aura::serve::g_current_fiber != nullptr || &env != &top_)
        return;
    if (sym == aura::ast::INVALID_SYM)
        return;
    const auto* cap = env.cap_snapshot().get();
    auto store = [&](NameResEntry::Kind k, std::uint32_t aux) {
        const auto uid = static_cast<std::uint32_t>(id);
        if (name_res_by_node().size() <= uid)
            name_res_by_node().resize(static_cast<std::size_t>(uid) + 1);
        auto& e = name_res_by_node()[uid];
        if (e.kind == NameResEntry::Kind::PrimCall)
            return;
        e.kind = k;
        e.sym = sym;
        e.aux = aux;
        e.top_gen = top_bind_gen_;
        e.cap = cap;
        e.nchild = 0;
    };
    // true = the name lives here (cached or deliberately not).
    auto note_cell = [&](const types::EvalValue& bv) -> bool {
        if (!is_cell(bv))
            return false;
        const auto ci = as_cell_id(bv);
        if (ci > 0xffffffffu)
            return true;
        const auto idx = static_cast<std::size_t>(ci);
        if (idx < cells_.size() && !is_void(cells_.load_slot(CellSlotId::from_size(idx))))
            store(NameResEntry::Kind::Cell, static_cast<std::uint32_t>(ci));
        return true;
    };
    // SymId equality is not enough. A closer frame can shadow a stdlib
    // name that shares the id (`count`, `map`). Caching that global cell
    // made the next read of the parameter return the function.
    // Issue #4599 follow-up: the raw stored face may be the re-def cell
    // (or the closure) while the walk answers the other one. Accept either
    // direction before declining to cache.
    auto note_agreed = [&](const types::EvalValue& raw) -> bool {
        if (raw == bound) {
            (void)note_cell(raw);
            return true;
        }
        if (is_cell(raw)) {
            const auto ci = as_cell_id(raw);
            if (ci < cells_.size() && cells_.load_slot(CellSlotId::from_size(ci)) == bound) {
                store(NameResEntry::Kind::Cell, static_cast<std::uint32_t>(ci));
                return true;
            }
        }
        return false;
    };
    if (cap) {
        const auto it = cap->symid_index_.find(sym);
        if (it != cap->symid_index_.end() && it->second < cap->bindings_symid_.size() &&
            cap->bindings_symid_[it->second].first == sym) {
            (void)note_agreed(cap->bindings_symid_[it->second].second);
            return;
        }
    }
    if (const auto topv = top_.local_symid_last(sym)) {
        // Issue #4599 phase 3: define-bound functions store the raw closure
        // on top_'s SymId side while the string side (and Env::lookup's
        // answer) holds the re-def cell. Compare the cell's content before
        // refusing, so the per-node Cell cache forms for top-defined
        // callees too; the cell indirection keeps re-defines visible.
        bool agrees = *topv == bound;
        if (!agrees && is_cell(bound)) {
            const auto ci = as_cell_id(bound);
            if (ci < cells_.size() && cells_.load_slot(CellSlotId::from_size(ci)) == *topv)
                agrees = true;
        }
        // Issue #4599 follow-up: the SymId side may hold the re-def cell
        // while the string probe already dereferenced it.
        if (!agrees && is_cell(*topv)) {
            const auto ci = as_cell_id(*topv);
            if (ci < cells_.size() && cells_.load_slot(CellSlotId::from_size(ci)) == bound)
                agrees = true;
        }
        if (agrees) {
            (void)note_cell(bound);
            return;
        }
    }
    if (is_primitive(bound)) {
        const auto slot = as_primitive_slot(bound);
        if (slot <= 0xffffffffu)
            store(NameResEntry::Kind::Prim, static_cast<std::uint32_t>(slot));
    }
}

// #5066: integer primitive calls inside a CLI fiber body. The per-node
// PrimCall memo refuses call frames (parent() != nullptr) and every hit
// still goes through invoke_prim_with_telemetry_at, which fetch_adds a
// process-wide counter. A tight (+)/(modulo)/(>=) loop then both burns
// interpreter frames and bounces that cache line across cores.
//
// This table is thread-local and only records calls whose callee is not
// shadowed in the private call env. Scheduler fibers (g_current_fiber)
// keep the old lookup. top_bind_gen_ invalidates the entries when a
// top-level binding changes. Overflow, non-ints, and a local shadow
// fall through to the exact primitive.
namespace {

    enum class FastIOp : std::uint8_t { Add, Sub, Mul, Mod, Ge, Gt, Le, Lt };

    struct FastISite {
        const aura::ast::FlatAST* flat = nullptr;
        aura::ast::NodeId node = aura::ast::NULL_NODE;
        aura::ast::SymId sym = aura::ast::INVALID_SYM;
        std::uint64_t top_gen = 0;
        FastIOp op = FastIOp::Add;
        aura::ast::NodeId arg0 = aura::ast::NULL_NODE;
        aura::ast::NodeId arg1 = aura::ast::NULL_NODE;
        // Non-local integer operands (a top-level `WORK`), copied once.
        // cgen is the top_bind_gen_ observed around the lookup; a mismatch
        // drops the copy so a later define is re-read under the env lock.
        // Only a shared top-env cell is copied (#5116). A named-let free
        // var is a different frame on every call to the enclosing function;
        // caching that integer returned the first call's value.
        std::uint64_t cgen = 0;
        // #4466 follow-up: the cell-store generation is per operand slot.
        // One shared stamp let slot 0's re-read publish a fresh generation
        // and slot 1 keep the pre-set! integer, so (+ p p) summed one old
        // and one new operand and a top-level accumulator lost a step.
        std::uint64_t dgen[2] = {0, 0};
        // FlatAST::generation() when the site was recorded. A workspace
        // rebuild can keep this flat's address and recycle NodeIds.
        std::uint16_t flat_gen = 0;
        std::int64_t c0 = 0;
        std::int64_t c1 = 0;
        std::uint8_t arg_const = 0; // top-cell int, stable until top_bind_gen_ / set!
        std::uint8_t arg_cell = 0;  // reserved: cell id was not a safe hot-path key
        std::uint8_t arg_miss = 0;  // not a fast int; don't lock again this gen
    };

    // #5297: one captured integer for THIS named-let call. The site table
    // must not keep it (#5116: the next call's frame is a different value).
    // dgen is the cell-store generation at the snapshot. A later set! makes
    // the load miss so the interpreter re-reads the live binding.
    struct FreeInt5066 {
        aura::ast::SymId sym = aura::ast::INVALID_SYM;
        std::int64_t value = 0;
        std::uint64_t dgen = 0;
    };

    enum class FreeReadKind : std::uint8_t { Int, Cell, Other };

    struct FreeRead5066 {
        FreeReadKind kind = FreeReadKind::Other;
        std::int64_t value = 0;
        bool top_cell = false;
    };

    // Bumped by set! (eval_flat_on_set). Not defuse_version_: that epoch
    // also gates self-TCO frame reuse.
    std::atomic<std::uint64_t> g_cell_store_gen_5066{1};

    // #5433 follow-up: the set! cell-index lookup was the remaining
    // double-digit runner hotspot. A set! site resolves the same name in
    // the same Env every iteration; top_bind_gen_, the binding count and
    // the cell heap size invalidate the entry when a define, shadow or
    // heap reset can change the answer.
    struct SetCellSite5066 {
        const aura::ast::FlatAST* flat = nullptr;
        aura::ast::SymId sym = aura::ast::INVALID_SYM;
        const Env* env = nullptr;
        std::uint64_t top_gen = 0;
        std::uint64_t bind_n = 0;
        std::uint64_t cells_n = 0;
        std::uint16_t flat_gen = 0;
        // Oneshot eval frees its flat; the next flat often reuses the
        // address while generation() restarts at 1. name_res_uid() does not.
        std::uint64_t flat_uid = 0;
        std::uint64_t cell = 0;
    };
    thread_local SetCellSite5066 tls_set_cell_5066[16];
    thread_local std::uint32_t tls_set_cell_next_5066 = 0;
    // Issue #5740: fiber-safe top-cell read cache. The host-only per-node
    // name cache stands down in a fiber body, so a loop bound such as WORK
    // in (< i WORK) resolved through Env::lookup (StringPool::intern + the
    // shared top-env lock) on every iteration. The cache stores the stable
    // top cell index, not the value; the value is read live. top_gen /
    // binding count / cells size / flat generation invalidate.
    struct TopCellSite5066 {
        const aura::ast::FlatAST* flat = nullptr;
        aura::ast::SymId sym = aura::ast::INVALID_SYM;
        const void* cap = nullptr;
        std::uint64_t top_gen = 0;
        std::uint64_t bind_n = 0;
        std::uint64_t cells_n = 0;
        std::uint64_t flat_gen = 0;
        // Same address-reuse guard as SetCellSite5066. A fresh pool reissues
        // SymIds, so a pointer match would read the previous form's cell.
        std::uint64_t flat_uid = 0;
        std::uint64_t cell = 0;
        // Issue #5838: also cache immutable direct top-level bindings (e.g.
        // top-level define closures / aura_ext) validated by top_gen + bind_n.
        bool is_direct = false;
        types::EvalValue direct_val{};
    };
    thread_local TopCellSite5066 tls_top_cell_var_5066[16];
    thread_local std::uint32_t tls_top_cell_next_5066 = 0;

    // Issue #5838 phase 3/4: direct-mapped 64-entry TLS call-site cache for
    // user closures. Indexed by (NodeId & 63) for O(1) dispatch without
    // scanning tls_top_cell_var_5066, tls_tw_meta_5066, or name_res_by_node().
    struct CallClosureSite5838 {
        const aura::ast::FlatAST* flat = nullptr;
        std::uint64_t flat_uid = 0;
        aura::ast::NodeId call_id = aura::ast::NULL_NODE;
        aura::ast::SymId sym = aura::ast::INVALID_SYM;
        const void* cap = nullptr;
        std::uint64_t top_gen = 0;
        std::uint64_t cells_n = 0;
        std::uint64_t flat_gen = 0;
        std::uint32_t macro_gen = 0;
        std::uint32_t top_cell = 0;
        bool is_direct = false;
        types::EvalValue direct_val{};
        std::uint8_t nchild = 0;
        std::uint8_t meta_slot = 0xFF;
        std::array<aura::ast::NodeId, 8> child{};
    };
    thread_local std::array<CallClosureSite5838, 64> tls_call_closure_5838{};

    inline void tls_call_closure_clear_5838() noexcept {
        for (auto& s : tls_call_closure_5838)
            s.flat = nullptr;
    }

    // Issue #5838 phase 3: thread-local reusable Env call-frame pool.
    // Retains vector capacities across non-TCO closure calls (zero malloc/free,
    // zero unordered_map ctor/dtor on the call path).
    struct CallEnvPool5838 {
        static constexpr std::size_t kCap = 16;
        std::array<Env, kCap> slots;
        std::size_t depth = 0;
    };
    thread_local CallEnvPool5838 tls_call_env_pool_5838;

    struct CallEnvLease5838 {
        Env* env = nullptr;
        CallEnvLease5838() noexcept {
            if (tls_call_env_pool_5838.depth < CallEnvPool5838::kCap)
                env = &tls_call_env_pool_5838.slots[tls_call_env_pool_5838.depth++];
        }
        ~CallEnvLease5838() noexcept {
            if (env != nullptr) {
                env->release_call_frame_refs();
                --tls_call_env_pool_5838.depth;
            }
        }
        CallEnvLease5838(const CallEnvLease5838&) = delete;
        CallEnvLease5838& operator=(const CallEnvLease5838&) = delete;
    };

    thread_local std::uint32_t tls_hot_arg_depth_5838 = 0;

    struct HotArgDepthGuard5838 {
        bool ok = false;
        HotArgDepthGuard5838() noexcept {
            if (tls_hot_arg_depth_5838 < 64) {
                ++tls_hot_arg_depth_5838;
                ok = true;
            }
        }
        ~HotArgDepthGuard5838() noexcept {
            if (ok)
                --tls_hot_arg_depth_5838;
        }
        HotArgDepthGuard5838(const HotArgDepthGuard5838&) = delete;
        HotArgDepthGuard5838& operator=(const HotArgDepthGuard5838&) = delete;
    };

    inline bool eval_val_is_immediate_5838(const types::EvalValue& v) noexcept {
        return types::is_int(v) || types::is_bool(v) || types::is_void(v);
    }

    // Issue #5838 phase 3: inline SymId scan for small private frames (<= 8
    // bindings, covering virtually every closure/let call frame) — avoids the
    // cross-TU call into Env::local_symid_last -> find_symid_slot (~150 Ir).
    inline std::optional<types::EvalValue> local_symid_fast_5838(const Env& env,
                                                                 aura::ast::SymId sym) {
        if (!env.is_shared_top_env()) {
            const auto bs = env.bindings_symid();
            if (bs.size() <= 8) {
                for (std::size_t idx = bs.size(); idx > 0; --idx) {
                    if (bs[idx - 1].first == sym)
                        return bs[idx - 1].second;
                }
                return std::nullopt;
            }
        }
        return env.local_symid_last(sym);
    }
    // Issue #5740: fiber-safe primitive call cache. A fiber body skips the
    // host-only NameResEntry PrimCall memo, so (< i n) and (+ s i) resolved
    // the callee through Env::lookup + StringPool::intern on every call.
    // The cache stores the primitive slot; top_gen / flat_gen / cap / a
    // local shadow check keep it honest.
    struct PrimCallSite5066 {
        const aura::ast::FlatAST* flat = nullptr;
        aura::ast::NodeId node = 0;
        aura::ast::SymId sym = aura::ast::INVALID_SYM;
        const void* cap = nullptr;
        std::uint64_t top_gen = 0;
        std::uint64_t flat_gen = 0;
        // Same address-reuse guard as SetCellSite5066. A fiber worker keeps
        // this table across bodies, so a recycled flat must not replay a slot.
        std::uint64_t flat_uid = 0;
        std::uint32_t slot = 0;
        std::uint8_t nchild = 0;
        std::array<aura::ast::NodeId, 8> child{};
    };
    thread_local PrimCallSite5066 tls_prim_call_5066[16];
    thread_local std::uint32_t tls_prim_call_next_5066 = 0;

    thread_local FastISite tls_fast_i_5066[16];
    thread_local int tls_fast_i_n_5066 = 0;
    thread_local const aura::ast::FlatAST* tls_fast_flat_5066 = nullptr;
    // #5304: slots the active named-let still needs. A full table evicts the
    // rest so a later loop can record `modulo` instead of retrying the shape
    // check on every iteration.
    thread_local std::uint8_t tls_fast_keep_5304[16] = {};

    // A pure call folded to one number for this named-let entry: a literal
    // zero-arg function, a constant vector-ref, list-ref of a literal list,
    // or hash-ref of a literal key (#5307).
    struct Invar5304 {
        aura::ast::NodeId call = aura::ast::NULL_NODE;
        bool is_float = false;
        std::int64_t i = 0;
        double d = 0.0;
    };
    thread_local const Invar5304* tls_invar_p_5304 = nullptr;
    thread_local int tls_invar_n_5304 = 0;
    // #5304: (vector-ref v <index>) where v is not a named-let parameter.
    // The slot is this call's vector. The index is evaluated every step, so
    // (vector-ref c i) and (vector-ref c (- i 1)) stay on the integer loop.
    // A literal index remains an invariant. elem_float selects the raw
    // numeric loop when the first element is a float.
    struct VecRef5304 {
        aura::ast::NodeId call = aura::ast::NULL_NODE;
        aura::ast::NodeId index = aura::ast::NULL_NODE;
        std::uint64_t slot = 0;
        bool elem_float = false;
    };
    thread_local const VecRef5304* tls_vecref_p_5304 = nullptr;
    thread_local int tls_vecref_n_5304 = 0;
    // collect_free_int failed on a call that will not become a site. Latch
    // that shape. A free-var miss stays unlatched (#5297).
    thread_local bool tls_structural_miss_5304 = false;

    const Invar5304* find_invar_5304(aura::ast::NodeId node) noexcept {
        for (int i = 0; i < tls_invar_n_5304; ++i) {
            if (tls_invar_p_5304[i].call == node)
                return &tls_invar_p_5304[i];
        }
        return nullptr;
    }

    const VecRef5304* find_vecref_5304(aura::ast::NodeId node) noexcept {
        for (int i = 0; i < tls_vecref_n_5304; ++i) {
            if (tls_vecref_p_5304[i].call == node)
                return &tls_vecref_p_5304[i];
        }
        return nullptr;
    }

    // #5699: (f <int>...) where f is a free variable bound to a PURE aura_ext
    // primitive. The callee is resolved once per loop entry; the arguments
    // are integer operands evaluated every step. The primitive gets tagged
    // fixnum words, as apply_closure passes them, and must answer a fixnum;
    // anything else (an error value, a float, a string) is a miss and the
    // interpreter re-runs that step. PURE makes the repeated call
    // unobservable.
    struct ExtCall5699 {
        aura::ast::NodeId call = aura::ast::NULL_NODE;
        void* fn = nullptr;
        int nargs = 0;
        std::array<aura::ast::NodeId, 4> args{};
    };
    thread_local const ExtCall5699* tls_extcall_p_5699 = nullptr;
    thread_local int tls_extcall_n_5699 = 0;
    // closure_ffi_calls for the in-place calls (apply_closure bumps it too).
    thread_local std::atomic<std::uint64_t>* tls_extcall_counter_5699 = nullptr;

    const ExtCall5699* find_extcall_5699(aura::ast::NodeId node) noexcept {
        for (int i = 0; i < tls_extcall_n_5699; ++i) {
            if (tls_extcall_p_5699[i].call == node)
                return &tls_extcall_p_5699[i];
        }
        return nullptr;
    }

    // Re-index every step. Do not keep a pointer into the heap: a safepoint
    // can move the outer vector. No heap lock — vector-ref does not take one.
    bool read_vec_slot_int_5304(const Env& env, std::uint64_t slot, std::int64_t pos,
                                std::int64_t& out) {
        if (pos < 0)
            return false;
        auto* owner = env.owner();
        if (owner == nullptr)
            return false;
        const auto heap = owner->vector_heap();
        const auto p = static_cast<std::size_t>(pos);
        if (slot >= heap.size() || p >= heap[static_cast<std::size_t>(slot)].size())
            return false;
        const auto& elem = heap[static_cast<std::size_t>(slot)][p];
        if (!types::is_int(elem))
            return false;
        out = types::as_int(elem);
        return true;
    }

    void tls_fast_i_clear_5066() noexcept {
        tls_fast_i_n_5066 = 0;
    }

    std::optional<FastIOp> fast_iop_5066(std::string_view name) {
        if (name == "+")
            return FastIOp::Add;
        if (name == "-")
            return FastIOp::Sub;
        if (name == "*")
            return FastIOp::Mul;
        if (name == "modulo" || name == "mod")
            return FastIOp::Mod;
        if (name == ">=")
            return FastIOp::Ge;
        if (name == ">")
            return FastIOp::Gt;
        if (name == "<=")
            return FastIOp::Le;
        if (name == "<")
            return FastIOp::Lt;
        return std::nullopt;
    }

    bool load_fast_operand_5066(const std::atomic<std::uint64_t>& top_gen, std::uint64_t defuse,
                                const aura::ast::FlatAST& flat, const aura::ast::StringPool& pool,
                                const Env& env, FastISite& site, int which, std::int64_t& out,
                                int depth, std::span<const FreeInt5066> frees = {});
    std::optional<EvalValue> eval_fast_iop_5066(FastIOp op, std::int64_t x, std::int64_t y);
    std::optional<FreeRead5066> read_free_int_5066(const aura::ast::StringPool& pool,
                                                   const Env& env, aura::ast::SymId sym);
    bool eval_vecref_int_5304(const std::atomic<std::uint64_t>& top_gen, std::uint64_t defuse,
                              const aura::ast::FlatAST& flat, const aura::ast::StringPool& pool,
                              const Env& env, aura::ast::NodeId node, std::int64_t& out, int depth,
                              std::span<const FreeInt5066> frees);

    bool eval_extcall_5699(const std::atomic<std::uint64_t>& top_gen, std::uint64_t defuse,
                           const aura::ast::FlatAST& flat, const aura::ast::StringPool& pool,
                           const Env& env, const ExtCall5699& call, std::int64_t& out, int depth,
                           std::span<const FreeInt5066> frees);

    std::optional<EvalValue> eval_fast_site_5066(const std::atomic<std::uint64_t>& top_gen,
                                                 std::uint64_t defuse,
                                                 const aura::ast::FlatAST& flat,
                                                 const aura::ast::StringPool& pool, const Env& env,
                                                 FastISite& site, int depth,
                                                 std::span<const FreeInt5066> frees = {}) {
        if (depth > 4)
            return std::nullopt;
        if (site.top_gen != top_gen.load(std::memory_order_acquire))
            return std::nullopt;
        // A local binding of the operator wins over the cached primitive.
        if (env.local_symid_last(site.sym))
            return std::nullopt;
        std::int64_t x = 0, y = 0;
        if (!load_fast_operand_5066(top_gen, defuse, flat, pool, env, site, 0, x, depth, frees) ||
            !load_fast_operand_5066(top_gen, defuse, flat, pool, env, site, 1, y, depth, frees))
            return std::nullopt;
        return eval_fast_iop_5066(site.op, x, y);
    }

    std::optional<FreeRead5066> read_free_int_5066(const aura::ast::StringPool& pool,
                                                   const Env& env, aura::ast::SymId sym) {
        // Same probe as the slow Variable path. A captured parameter is not
        // a local of the named-let frame, so the SymId miss falls through to
        // the name. Do not cache the integer on the site: the next call has
        // another frame (#5116).
        const std::string name(pool.resolve(sym));
        std::optional<EvalValue> bound = env.lookup_by_symid(sym);
        if (!bound && !name.empty()) {
            if (auto ci = env.lookup_cell_index(name))
                bound = make_cell(*ci);
            else
                bound = env.lookup(name);
        }
        bool top_cell = false;
        if (bound && types::is_cell(*bound) && !name.empty()) {
            const auto seen = as_cell_id(*bound);
            if (auto* ev = env.owner()) {
                if (auto top_ci = ev->top_env().lookup_cell_index(name))
                    top_cell = *top_ci == seen;
            }
            // Deref through Env::lookup. Never hold a pointer into cells_.
            bound = env.lookup(name);
        }
        if (!bound || types::is_cell(*bound))
            return FreeRead5066{FreeReadKind::Cell, 0, false};
        if (!types::is_int(*bound))
            return FreeRead5066{FreeReadKind::Other, 0, false};
        return FreeRead5066{FreeReadKind::Int, types::as_int(*bound), top_cell};
    }

    bool load_fast_operand_5066(const std::atomic<std::uint64_t>& top_gen, std::uint64_t defuse,
                                const aura::ast::FlatAST& flat, const aura::ast::StringPool& pool,
                                const Env& env, FastISite& site, int which, std::int64_t& out,
                                int depth, std::span<const FreeInt5066> frees) {
        const auto node = which == 0 ? site.arg0 : site.arg1;
        if (node >= flat.size())
            return false;
        const auto tag = flat.tag(node);
        if (tag == aura::ast::NodeTag::LiteralInt) {
            const auto mark = flat.marker(node);
            if (mark == aura::ast::SyntaxMarker::BoolLiteral ||
                mark == aura::ast::SyntaxMarker::EmptyList)
                return false;
            out = flat.int_val(node);
            return types::fits_fixnum(out);
        }
        // (+ a (modulo i 7)): the operand is itself a cached integer call.
        // #5304: (five) / vector-ref / list-ref of literals is a per-entry copy.
        if (tag == aura::ast::NodeTag::Call) {
            if (const auto* inv = find_invar_5304(node)) {
                if (inv->is_float)
                    return false;
                out = inv->i;
                return true;
            }
            if (find_vecref_5304(node) != nullptr)
                return eval_vecref_int_5304(top_gen, defuse, flat, pool, env, node, out, depth,
                                            frees);
            if (const auto* ext = find_extcall_5699(node))
                return eval_extcall_5699(top_gen, defuse, flat, pool, env, *ext, out, depth, frees);
            for (int i = 0; i < tls_fast_i_n_5066; ++i) {
                FastISite& inner = tls_fast_i_5066[i];
                if (inner.flat != &flat || inner.node != node ||
                    inner.flat_gen != flat.generation())
                    continue;
                auto v =
                    eval_fast_site_5066(top_gen, defuse, flat, pool, env, inner, depth + 1, frees);
                if (!v || !types::is_int(*v))
                    return false;
                out = types::as_int(*v);
                return true;
            }
            return false;
        }
        if (tag != aura::ast::NodeTag::Variable || env.pool() != &pool)
            return false;
        const auto sym = flat.sym_id(node);
        // Private call env: the shared-top lock inside local_symid_last is a
        // no-op. A local cell is re-read (set! does not bump top_bind_gen_).
        const auto loc = env.local_symid_last(sym);
        if (loc) {
            // Cells live in the shared Evaluator vector. Another fiber can
            // reallocate it. A raw int is a private copy; a cell stays on
            // the slow path, which already publishes that read.
            if (types::is_int(*loc)) {
                out = types::as_int(*loc);
                return true;
            }
            return false;
        }
        // #5297: this call's captured integer. Checked before the top-cell
        // cache so a per-call frame is not stored on the site (#5116). A
        // set! moves defuse and the miss resumes the interpreter.
        for (const auto& fr : frees) {
            if (fr.sym != sym)
                continue;
            if (fr.dgen != defuse)
                return false;
            out = fr.value;
            return true;
        }
        const auto bit = static_cast<std::uint8_t>(1u << which);
        const auto gen1 = top_gen.load(std::memory_order_acquire);
        if (site.cgen != gen1) {
            site.arg_const = 0;
            site.arg_cell = 0;
            site.arg_miss = 0;
        }
        if ((site.arg_const & bit) != 0 && site.dgen[which] == defuse) {
            out = which == 0 ? site.c0 : site.c1;
            return true;
        }
        if ((site.arg_miss & bit) != 0 && site.dgen[which] == defuse)
            return false;
        // One lookup, then the copy is reused until top_bind_gen_ changes.
        // lookup_by_symid returns the raw binding (cell sentinel intact).
        // A free var whose SymId is pool-local to another env misses that
        // probe (`WORK` on a named-let frame). The string lookup is what
        // the slow Variable path uses. The generation is sampled on both
        // sides so a define that lands in between is not cached against
        // the new gen.
        //
        // Issue #5116: the copied integer is only valid for a cell that
        // lives in the shared top env. A named-let free var (`n` in
        // `(>= i n)`) is a per-call frame. The closure id and the
        // top/set! generations do not move between `(sum 3)` and
        // `(sum 7)`, so a copy keyed only by those generations replayed
        // the first call's `n`. The #5297 snapshot is per call and is
        // not written here.
        const auto read = read_free_int_5066(pool, env, sym);
        const auto gen2 = top_gen.load(std::memory_order_acquire);
        const bool stable = gen1 == gen2;
        auto store_slot = [&](std::int64_t slot) {
            if (which == 0)
                site.c0 = slot;
            else
                site.c1 = slot;
            site.cgen = gen2;
            site.dgen[which] = defuse;
        };
        if (!read || read->kind == FreeReadKind::Cell) {
            if (stable) {
                site.arg_miss = static_cast<std::uint8_t>(site.arg_miss | bit);
                site.arg_const =
                    static_cast<std::uint8_t>(site.arg_const & static_cast<std::uint8_t>(~bit));
                site.cgen = gen2;
                site.dgen[which] = defuse;
            }
            return false;
        }
        if (read->kind != FreeReadKind::Int) {
            if (stable) {
                site.arg_miss = static_cast<std::uint8_t>(site.arg_miss | bit);
                site.arg_const =
                    static_cast<std::uint8_t>(site.arg_const & static_cast<std::uint8_t>(~bit));
                site.cgen = gen2;
            }
            return false;
        }
        out = read->value;
        if (stable && read->top_cell) {
            store_slot(out);
            site.arg_const = static_cast<std::uint8_t>(site.arg_const | bit);
        } else if (stable) {
            site.arg_const =
                static_cast<std::uint8_t>(site.arg_const & static_cast<std::uint8_t>(~bit));
        }
        return true;
    }

    std::optional<EvalValue> eval_fast_iop_5066(FastIOp op, std::int64_t x, std::int64_t y) {
        std::int64_t next = 0;
        switch (op) {
            case FastIOp::Add:
                if (__builtin_add_overflow(x, y, &next) || !types::fits_fixnum(next))
                    return std::nullopt;
                return make_int(next);
            case FastIOp::Sub:
                if (__builtin_sub_overflow(x, y, &next) || !types::fits_fixnum(next))
                    return std::nullopt;
                return make_int(next);
            case FastIOp::Mul:
                if (__builtin_mul_overflow(x, y, &next) || !types::fits_fixnum(next))
                    return std::nullopt;
                return make_int(next);
            case FastIOp::Mod:
                if (y == 0 || (x == std::numeric_limits<std::int64_t>::min() && y == -1))
                    return std::nullopt;
                next = x % y;
                // Floor modulo, same sign as the divisor (#4486).
                if (next != 0 && ((next < 0) != (y < 0)))
                    next += y;
                if (!types::fits_fixnum(next))
                    return std::nullopt;
                return make_int(next);
            case FastIOp::Ge:
                return make_bool(x >= y);
            case FastIOp::Gt:
                return make_bool(x > y);
            case FastIOp::Le:
                return make_bool(x <= y);
            case FastIOp::Lt:
                return make_bool(x < y);
        }
        return std::nullopt;
    }

    // Publish `n` tree-walker closure calls without a shared RMW per call.
    // The steady-state integer loop below folds those calls into one C++ loop.
    void add_tw_closure_calls_5066(CompilerMetrics* m, std::uint64_t n) noexcept {
        if (m == nullptr || n == 0)
            return;
        auto& t = tls_tw_meter_5066;
        t.m = m;
        while (n > 0) {
            if (t.calls >= 128)
                flush_tw_meter_5066();
            const std::uint32_t room = 128 - t.calls;
            const auto take = static_cast<std::uint32_t>(std::min<std::uint64_t>(n, room));
            t.calls += take;
            t.tw += take;
            n -= take;
            if (t.calls >= 128)
                flush_tw_meter_5066();
        }
    }

    FastISite* find_fast_site_5066(const aura::ast::FlatAST& flat,
                                   aura::ast::NodeId node) noexcept {
        for (int i = 0; i < tls_fast_i_n_5066; ++i) {
            FastISite& site = tls_fast_i_5066[i];
            if (site.flat == &flat && site.node == node && site.flat_gen == flat.generation())
                return &site;
        }
        return nullptr;
    }

    // Index of a per-step vector-ref: a loop variable, a captured integer,
    // a literal, or an arithmetic site. A float index is the primitive's
    // error, so it misses and the interpreter reports it.
    bool eval_index_int_5304(const std::atomic<std::uint64_t>& top_gen, std::uint64_t defuse,
                             const aura::ast::FlatAST& flat, const aura::ast::StringPool& pool,
                             const Env& env, aura::ast::NodeId node, std::int64_t& out, int depth,
                             std::span<const FreeInt5066> frees) {
        if (depth > 6 || node >= flat.size())
            return false;
        if (const auto* inv = find_invar_5304(node)) {
            if (inv->is_float)
                return false;
            out = inv->i;
            return true;
        }
        if (find_vecref_5304(node) != nullptr)
            return eval_vecref_int_5304(top_gen, defuse, flat, pool, env, node, out, depth, frees);
        if (const auto* ext = find_extcall_5699(node))
            return eval_extcall_5699(top_gen, defuse, flat, pool, env, *ext, out, depth, frees);
        const auto tag = flat.tag(node);
        if (tag == aura::ast::NodeTag::LiteralInt) {
            const auto mark = flat.marker(node);
            if (mark == aura::ast::SyntaxMarker::BoolLiteral ||
                mark == aura::ast::SyntaxMarker::EmptyList)
                return false;
            out = flat.int_val(node);
            return types::fits_fixnum(out);
        }
        if (tag == aura::ast::NodeTag::Call) {
            FastISite* site = find_fast_site_5066(flat, node);
            if (site == nullptr)
                return false;
            auto v = eval_fast_site_5066(top_gen, defuse, flat, pool, env, *site, depth, frees);
            if (!v || !types::is_int(*v))
                return false;
            out = types::as_int(*v);
            return true;
        }
        if (tag != aura::ast::NodeTag::Variable || env.pool() != &pool)
            return false;
        const auto sym = flat.sym_id(node);
        if (const auto loc = env.local_symid_last(sym); loc && types::is_int(*loc)) {
            out = types::as_int(*loc);
            return true;
        }
        for (const auto& fr : frees) {
            if (fr.sym != sym)
                continue;
            if (fr.dgen != defuse)
                return false;
            out = fr.value;
            return true;
        }
        return false;
    }

    bool eval_vecref_int_5304(const std::atomic<std::uint64_t>& top_gen, std::uint64_t defuse,
                              const aura::ast::FlatAST& flat, const aura::ast::StringPool& pool,
                              const Env& env, aura::ast::NodeId node, std::int64_t& out, int depth,
                              std::span<const FreeInt5066> frees) {
        const auto* vr = find_vecref_5304(node);
        if (vr == nullptr || depth > 6)
            return false;
        std::int64_t ix = 0;
        if (!eval_index_int_5304(top_gen, defuse, flat, pool, env, vr->index, ix, depth + 1, frees))
            return false;
        return read_vec_slot_int_5304(env, vr->slot, ix, out);
    }

    bool eval_extcall_5699(const std::atomic<std::uint64_t>& top_gen, std::uint64_t defuse,
                           const aura::ast::FlatAST& flat, const aura::ast::StringPool& pool,
                           const Env& env, const ExtCall5699& call, std::int64_t& out, int depth,
                           std::span<const FreeInt5066> frees) {
        if (depth > 6)
            return false;
        std::array<std::int64_t, 4> words{};
        for (int i = 0; i < call.nargs; ++i) {
            std::int64_t arg = 0;
            if (!eval_index_int_5304(top_gen, defuse, flat, pool, env,
                                     call.args[static_cast<std::size_t>(i)], arg, depth + 1, frees))
                return false;
            words[static_cast<std::size_t>(i)] = make_int(arg).val;
        }
        std::int64_t raw = 0;
        std::array<char, 8> err{};
        if (aura_ext_invoke(call.fn, words.data(), static_cast<std::size_t>(call.nargs), 0, &raw,
                            err.data(), err.size()) != 0)
            return false;
        const EvalValue result{raw};
        if (!types::is_int(result))
            return false;
        if (tls_extcall_counter_5699 != nullptr)
            tls_extcall_counter_5699->fetch_add(1, std::memory_order_relaxed);
        out = types::as_int(result);
        return true;
    }

    int param_index_5066(std::span<const aura::ast::SymId> params, aura::ast::SymId sym) noexcept {
        for (std::size_t i = 0; i < params.size(); ++i) {
            if (params[i] == sym)
                return static_cast<int>(i);
        }
        return -1;
    }

    bool accel_arg_ok_5066(const aura::ast::FlatAST& flat, aura::ast::NodeId node,
                           std::span<const aura::ast::SymId> params) noexcept {
        if (node >= flat.size())
            return false;
        const auto tag = flat.tag(node);
        if (tag == aura::ast::NodeTag::LiteralInt) {
            const auto mark = flat.marker(node);
            if (mark == aura::ast::SyntaxMarker::BoolLiteral ||
                mark == aura::ast::SyntaxMarker::EmptyList)
                return false;
            return types::fits_fixnum(flat.int_val(node));
        }
        if (tag == aura::ast::NodeTag::LiteralFloat)
            return true;
        if (tag == aura::ast::NodeTag::Variable)
            return param_index_5066(params, flat.sym_id(node)) >= 0;
        if (tag == aura::ast::NodeTag::Call)
            return find_fast_site_5066(flat, node) != nullptr || find_extcall_5699(node) != nullptr;
        return false;
    }

    // #5302: `(car (list a …))` / `(car (cons a d))` in a numeric named let
    // is the car. The pair does not escape, so the loop must not mint it
    // (that mint takes the process-wide alloc lock and stops fiber scaling).
    struct CarFold5066 {
        aura::ast::NodeId call = aura::ast::NULL_NODE;
        aura::ast::NodeId head = aura::ast::NULL_NODE;
        std::array<aura::ast::NodeId, 6> extra{};
        int nextra = 0;
    };

    const CarFold5066* find_car_fold_5066(std::span<const CarFold5066> folds,
                                          aura::ast::NodeId node) noexcept {
        for (const auto& f : folds) {
            if (f.call == node)
                return &f;
        }
        return nullptr;
    }

    bool callee_is_prim_5066(const aura::ast::FlatAST& flat, const aura::ast::StringPool& pool,
                             const Env& env, aura::ast::NodeId callee, std::string_view name) {
        if (callee >= flat.size() || flat.tag(callee) != aura::ast::NodeTag::Variable)
            return false;
        if (env.local_symid_last(flat.sym_id(callee)))
            return false;
        const std::string text(pool.resolve(flat.sym_id(callee)));
        if (text != name)
            return false;
        auto* owner = env.owner();
        if (owner == nullptr)
            return false;
        const auto bound = env.lookup(text);
        if (!bound || !types::is_primitive(*bound))
            return false;
        const auto slot = types::as_primitive_slot(*bound);
        return slot < owner->primitives().slot_count() &&
               owner->primitives().name_for_slot(slot) == name;
    }

    std::optional<CarFold5066> match_car_fold_5066(const aura::ast::FlatAST& flat,
                                                   const aura::ast::StringPool& pool,
                                                   const Env& env, aura::ast::NodeId node) {
        if (node >= flat.size() || flat.tag(node) != aura::ast::NodeTag::Call)
            return std::nullopt;
        const auto outer = flat.children(node);
        if (outer.size() != 2)
            return std::nullopt;
        const auto car_callee = outer[0];
        const auto inner = outer[1];
        if (!callee_is_prim_5066(flat, pool, env, car_callee, "car"))
            return std::nullopt;
        if (inner >= flat.size() || flat.tag(inner) != aura::ast::NodeTag::Call)
            return std::nullopt;
        const auto inn = flat.children(inner);
        if (inn.size() < 2 || inn.size() > 8)
            return std::nullopt;
        const auto ctor = inn[0];
        const bool is_list = callee_is_prim_5066(flat, pool, env, ctor, "list");
        const bool is_cons = !is_list && callee_is_prim_5066(flat, pool, env, ctor, "cons");
        if (!is_list && !is_cons)
            return std::nullopt;
        if (is_cons && inn.size() != 3)
            return std::nullopt;
        CarFold5066 fold;
        fold.call = node;
        fold.head = inn[1];
        for (std::size_t i = 2; i < inn.size(); ++i) {
            if (fold.nextra >= static_cast<int>(fold.extra.size()))
                return std::nullopt;
            fold.extra[static_cast<std::size_t>(fold.nextra++)] = inn[i];
        }
        return fold;
    }

    // #5302: a float named-let accumulator stays a raw double for the whole
    // C++ loop. Boxing it on every step took g_float_pool_mtx and made eight
    // fibers share one lock. The result is boxed once, on the way out.
    enum class NumKind5302 : std::uint8_t { Int, Float, Box };

    struct Num5302 {
        NumKind5302 k = NumKind5302::Int;
        std::int64_t i = 0;
        double d = 0.0;
        types::EvalValue box{};
    };

    struct FreeNum5302 {
        aura::ast::SymId sym = aura::ast::INVALID_SYM;
        Num5302 num{};
        std::uint64_t dgen = 0;
    };

    types::EvalValue box_num_5302(const Num5302& n) {
        if (n.k == NumKind5302::Float)
            return make_float(n.d);
        if (n.k == NumKind5302::Box)
            return n.box;
        return make_int(n.i);
    }

    std::optional<Num5302> num_from_value_5302(const types::EvalValue& v) {
        if (types::is_int(v))
            return Num5302{NumKind5302::Int, types::as_int(v), 0.0, {}};
        if (types::is_float(v))
            return Num5302{NumKind5302::Float, 0, types::as_float(v), {}};
        return Num5302{NumKind5302::Box, 0, 0.0, v};
    }

    // #5304: live element. A non-number misses so the interpreter runs it.
    std::optional<Num5302> read_vec_slot_num_5304(const Env& env, std::uint64_t slot,
                                                  std::int64_t pos) {
        if (pos < 0)
            return std::nullopt;
        auto* owner = env.owner();
        if (owner == nullptr)
            return std::nullopt;
        const auto heap = owner->vector_heap();
        const auto p = static_cast<std::size_t>(pos);
        if (slot >= heap.size() || p >= heap[static_cast<std::size_t>(slot)].size())
            return std::nullopt;
        auto num = num_from_value_5302(heap[static_cast<std::size_t>(slot)][p]);
        if (!num || num->k == NumKind5302::Box)
            return std::nullopt;
        return num;
    }

    // Same probe as read_free_int_5066, keeping a float instead of rejecting it.
    std::optional<Num5302> read_free_num_5302(const aura::ast::StringPool& pool, const Env& env,
                                              aura::ast::SymId sym) {
        const std::string name(pool.resolve(sym));
        std::optional<types::EvalValue> bound = env.lookup_by_symid(sym);
        if (!bound && !name.empty()) {
            if (auto ci = env.lookup_cell_index(name))
                bound = make_cell(*ci);
            else
                bound = env.lookup(name);
        }
        if (bound && types::is_cell(*bound) && !name.empty())
            bound = env.lookup(name);
        if (!bound || types::is_cell(*bound))
            return std::nullopt;
        return num_from_value_5302(*bound);
    }

    double num_as_double_5302(const Num5302& n) noexcept {
        return n.k == NumKind5302::Float ? n.d : static_cast<double>(n.i);
    }

    std::optional<Num5302> apply_num_op_5302(FastIOp op, const Num5302& a, const Num5302& b) {
        if (a.k == NumKind5302::Box || b.k == NumKind5302::Box)
            return std::nullopt;
        const bool fp = a.k == NumKind5302::Float || b.k == NumKind5302::Float;
        auto cmp = [&](auto fn_i, auto fn_f) -> std::optional<Num5302> {
            const bool r = fp ? fn_f(num_as_double_5302(a), num_as_double_5302(b)) : fn_i(a.i, b.i);
            return Num5302{NumKind5302::Box, 0, 0.0, make_bool(r)};
        };
        switch (op) {
            case FastIOp::Ge:
                return cmp([](std::int64_t x, std::int64_t y) { return x >= y; },
                           [](double x, double y) { return x >= y; });
            case FastIOp::Gt:
                return cmp([](std::int64_t x, std::int64_t y) { return x > y; },
                           [](double x, double y) { return x > y; });
            case FastIOp::Le:
                return cmp([](std::int64_t x, std::int64_t y) { return x <= y; },
                           [](double x, double y) { return x <= y; });
            case FastIOp::Lt:
                return cmp([](std::int64_t x, std::int64_t y) { return x < y; },
                           [](double x, double y) { return x < y; });
            case FastIOp::Mod:
            case FastIOp::Add:
            case FastIOp::Sub:
            case FastIOp::Mul:
                break;
        }
        if (fp) {
            if (op == FastIOp::Mod)
                return std::nullopt;
            // Same seed and order as the #4524 armed back-edge (bit-exact
            // with arithmetic_sum/sub/mul_pure for two operands).
            const double dx = num_as_double_5302(a);
            const double dy = num_as_double_5302(b);
            double r = 0.0;
            if (op == FastIOp::Add) {
                r = 0.0 + dx;
                r = r + dy;
            } else if (op == FastIOp::Mul) {
                r = 1.0 * dx;
                r = r * dy;
            } else {
                r = dx - dy;
            }
            return Num5302{NumKind5302::Float, 0, r, {}};
        }
        auto iv = eval_fast_iop_5066(op, a.i, b.i);
        if (!iv || !types::is_int(*iv))
            return std::nullopt;
        return Num5302{NumKind5302::Int, types::as_int(*iv), 0.0, {}};
    }

    // Walk one recorded integer expression. A variable that is not a named-let
    // parameter is a capture: read it once into `store` (#5297). The site
    // table must not keep that integer (#5116).
    bool collect_free_int_5066(const aura::ast::FlatAST& flat, const aura::ast::StringPool& pool,
                               const Env& env, std::span<const aura::ast::SymId> params,
                               aura::ast::NodeId node, int depth, std::array<FreeInt5066, 8>& store,
                               int& nfree, std::uint64_t store_gen,
                               std::span<const CarFold5066> folds = {}) {
        if (depth > 4 || node >= flat.size()) {
            tls_structural_miss_5304 = true;
            return false;
        }
        if (const auto* inv = find_invar_5304(node)) {
            if (inv->is_float) {
                tls_structural_miss_5304 = true;
                return false;
            }
            return true;
        }
        if (const auto* vr = find_vecref_5304(node))
            return collect_free_int_5066(flat, pool, env, params, vr->index, depth + 1, store,
                                         nfree, store_gen, folds);
        if (const auto* ext = find_extcall_5699(node)) {
            for (int i = 0; i < ext->nargs; ++i) {
                if (!collect_free_int_5066(flat, pool, env, params,
                                           ext->args[static_cast<std::size_t>(i)], depth + 1, store,
                                           nfree, store_gen, folds))
                    return false;
            }
            return true;
        }
        if (const auto* fold = find_car_fold_5066(folds, node)) {
            if (!collect_free_int_5066(flat, pool, env, params, fold->head, depth + 1, store, nfree,
                                       store_gen, folds))
                return false;
            for (int i = 0; i < fold->nextra; ++i) {
                if (!collect_free_int_5066(flat, pool, env, params,
                                           fold->extra[static_cast<std::size_t>(i)], depth + 1,
                                           store, nfree, store_gen, folds))
                    return false;
            }
            return true;
        }
        const auto tag = flat.tag(node);
        if (tag == aura::ast::NodeTag::LiteralInt) {
            const auto mark = flat.marker(node);
            if (mark == aura::ast::SyntaxMarker::BoolLiteral ||
                mark == aura::ast::SyntaxMarker::EmptyList ||
                !types::fits_fixnum(flat.int_val(node))) {
                tls_structural_miss_5304 = true;
                return false;
            }
            return true;
        }
        if (tag == aura::ast::NodeTag::Variable) {
            const auto sym = flat.sym_id(node);
            if (param_index_5066(params, sym) >= 0)
                return true;
            for (int i = 0; i < nfree; ++i) {
                if (store[static_cast<std::size_t>(i)].sym == sym)
                    return true;
            }
            if (nfree >= 8) {
                tls_structural_miss_5304 = true;
                return false;
            }
            const auto read = read_free_int_5066(pool, env, sym);
            if (!read || read->kind != FreeReadKind::Int)
                return false;
            store[static_cast<std::size_t>(nfree)] = FreeInt5066{sym, read->value, store_gen};
            ++nfree;
            return true;
        }
        if (tag != aura::ast::NodeTag::Call) {
            tls_structural_miss_5304 = true;
            return false;
        }
        const FastISite* site = find_fast_site_5066(flat, node);
        if (site == nullptr) {
            tls_structural_miss_5304 = true;
            return false;
        }
        return collect_free_int_5066(flat, pool, env, params, site->arg0, depth + 1, store, nfree,
                                     store_gen, folds) &&
               collect_free_int_5066(flat, pool, env, params, site->arg1, depth + 1, store, nfree,
                                     store_gen, folds);
    }

    // #5302: raw numeric named-let. Floats stay unboxed until the loop
    // returns; a failing step writes the slots back and the interpreter
    // continues from that iteration.
    std::optional<EvalValue> try_raw_num_loop_5302(
        CompilerMetrics* metrics, const std::atomic<std::uint64_t>& top_gen, std::uint64_t tg,
        Env& env, const aura::ast::FlatAST& flat, const aura::ast::StringPool& pool,
        std::span<const aura::ast::SymId> params, FastISite* test, bool continue_when_truthy,
        bool result_lit, bool result_float_lit, int result_param, std::int64_t result_k,
        double result_d, std::span<const aura::ast::NodeId> arg_nodes,
        std::span<const CarFold5066> folds) {
        std::array<Num5302, 8> slots{};
        for (std::size_t i = 0; i < params.size(); ++i) {
            const auto loc = env.local_symid_last(params[i]);
            if (!loc)
                return std::nullopt;
            auto num = num_from_value_5302(*loc);
            if (!num)
                return std::nullopt;
            slots[i] = std::move(*num);
        }
        std::array<FreeNum5302, 8> snaps{};
        int nsnap = 0;
        const auto store_gen = g_cell_store_gen_5066.load(std::memory_order_acquire);
        auto note_free = [&](this auto& self, aura::ast::NodeId node, int depth) -> bool {
            if (depth > 6 || node >= flat.size())
                return false;
            if (const auto* fold = find_car_fold_5066(folds, node)) {
                if (!self(fold->head, depth + 1))
                    return false;
                for (int i = 0; i < fold->nextra; ++i) {
                    if (!self(fold->extra[static_cast<std::size_t>(i)], depth + 1))
                        return false;
                }
                return true;
            }
            if (const auto* vr = find_vecref_5304(node))
                return self(vr->index, depth + 1);
            const auto tag = flat.tag(node);
            if (find_invar_5304(node))
                return true;
            if (tag == aura::ast::NodeTag::LiteralInt || tag == aura::ast::NodeTag::LiteralFloat)
                return true;
            if (tag == aura::ast::NodeTag::Variable) {
                const auto sym = flat.sym_id(node);
                if (param_index_5066(params, sym) >= 0)
                    return true;
                for (int i = 0; i < nsnap; ++i) {
                    if (snaps[static_cast<std::size_t>(i)].sym == sym)
                        return true;
                }
                if (nsnap >= static_cast<int>(snaps.size()))
                    return false;
                auto num = read_free_num_5302(pool, env, sym);
                if (!num || num->k == NumKind5302::Box)
                    return false;
                snaps[static_cast<std::size_t>(nsnap++)] =
                    FreeNum5302{sym, std::move(*num), store_gen};
                return true;
            }
            if (tag != aura::ast::NodeTag::Call)
                return false;
            const FastISite* site = find_fast_site_5066(flat, node);
            if (site == nullptr)
                return false;
            return self(site->arg0, depth + 1) && self(site->arg1, depth + 1);
        };
        if (!note_free(test->arg0, 0) || !note_free(test->arg1, 0))
            return std::nullopt;
        for (std::size_t i = 0; i < params.size(); ++i) {
            if (!note_free(arg_nodes[i], 0))
                return std::nullopt;
        }
        std::uint64_t steps = 0;
        auto fail = [&]() -> std::optional<EvalValue> {
            add_tw_closure_calls_5066(metrics, steps);
            if (steps > 0) {
                std::array<types::EvalValue, 8> back{};
                for (std::size_t i = 0; i < params.size(); ++i)
                    back[i] = box_num_5302(slots[i]);
                (void)env.overwrite_param_slots(
                    params, std::span<const types::EvalValue>(back.data(), params.size()));
            }
            return std::nullopt;
        };
        auto eval_num = [&](this auto& self, aura::ast::NodeId node, std::uint64_t defuse,
                            int depth) -> std::optional<Num5302> {
            if (depth > 6 || node >= flat.size())
                return std::nullopt;
            if (const auto* inv = find_invar_5304(node)) {
                if (inv->is_float)
                    return Num5302{NumKind5302::Float, 0, inv->d, {}};
                return Num5302{NumKind5302::Int, inv->i, 0.0, {}};
            }
            if (const auto* vr = find_vecref_5304(node)) {
                auto ix = self(vr->index, defuse, depth + 1);
                if (!ix || ix->k != NumKind5302::Int)
                    return std::nullopt;
                return read_vec_slot_num_5304(env, vr->slot, ix->i);
            }
            if (const auto* fold = find_car_fold_5066(folds, node)) {
                auto head = self(fold->head, defuse, depth + 1);
                if (!head)
                    return std::nullopt;
                for (int i = 0; i < fold->nextra; ++i) {
                    if (!self(fold->extra[static_cast<std::size_t>(i)], defuse, depth + 1))
                        return std::nullopt;
                }
                return head;
            }
            const auto tag = flat.tag(node);
            if (tag == aura::ast::NodeTag::LiteralInt) {
                const auto mark = flat.marker(node);
                if (mark == aura::ast::SyntaxMarker::BoolLiteral ||
                    mark == aura::ast::SyntaxMarker::EmptyList)
                    return std::nullopt;
                const auto k = flat.int_val(node);
                if (!types::fits_fixnum(k))
                    return std::nullopt;
                return Num5302{NumKind5302::Int, k, 0.0, {}};
            }
            if (tag == aura::ast::NodeTag::LiteralFloat)
                return Num5302{NumKind5302::Float, 0, flat.get_core(node).float_value, {}};
            if (tag == aura::ast::NodeTag::Variable) {
                const auto sym = flat.sym_id(node);
                const int p = param_index_5066(params, sym);
                if (p >= 0)
                    return slots[static_cast<std::size_t>(p)];
                for (int i = 0; i < nsnap; ++i) {
                    const auto& fr = snaps[static_cast<std::size_t>(i)];
                    if (fr.sym != sym)
                        continue;
                    if (fr.dgen != defuse)
                        return std::nullopt;
                    return fr.num;
                }
                return std::nullopt;
            }
            if (tag != aura::ast::NodeTag::Call)
                return std::nullopt;
            FastISite* site = find_fast_site_5066(flat, node);
            if (site == nullptr || site->top_gen != top_gen.load(std::memory_order_acquire))
                return std::nullopt;
            if (env.local_symid_last(site->sym))
                return std::nullopt;
            auto x = self(site->arg0, defuse, depth + 1);
            auto y = self(site->arg1, defuse, depth + 1);
            if (!x || !y)
                return std::nullopt;
            return apply_num_op_5302(site->op, *x, *y);
        };
        while (true) {
            if (top_gen.load(std::memory_order_acquire) != tg)
                return fail();
            const auto defuse = g_cell_store_gen_5066.load(std::memory_order_acquire);
            auto bit = eval_num(test->node, defuse, 0);
            if (!bit || bit->k != NumKind5302::Box)
                return fail();
            const bool cont = continue_when_truthy ? is_truthy(bit->box) : !is_truthy(bit->box);
            if (!cont) {
                add_tw_closure_calls_5066(metrics, steps);
                if (result_float_lit)
                    return make_float(result_d);
                if (result_lit)
                    return make_int(result_k);
                if (result_param < 0)
                    return std::nullopt;
                return box_num_5302(slots[static_cast<std::size_t>(result_param)]);
            }
            std::array<Num5302, 8> next{};
            for (std::size_t i = 0; i < params.size(); ++i) {
                auto arg = eval_num(arg_nodes[i], defuse, 0);
                if (!arg)
                    return fail();
                next[i] = std::move(*arg);
            }
            slots = next;
            ++steps;
            if ((steps & 255u) == 0)
                tw_stw_safepoint();
        }
    }

    // #5304: install this loop's arithmetic sites, evicting ones that belong
    // to an earlier loop. The 16-slot table used to keep `(+ s (modulo i 7))`
    // and drop the inner `modulo`, and the shape check then ran on every
    // iteration.
    std::optional<FastIOp> fast_op_at_5304(const aura::ast::FlatAST& flat,
                                           const aura::ast::StringPool& pool, const Env& env,
                                           aura::ast::NodeId callee) {
        if (callee >= flat.size() || flat.tag(callee) != aura::ast::NodeTag::Variable)
            return std::nullopt;
        if (env.local_symid_last(flat.sym_id(callee)))
            return std::nullopt;
        const std::string name(pool.resolve(flat.sym_id(callee)));
        auto op = fast_iop_5066(name);
        if (!op || !callee_is_prim_5066(flat, pool, env, callee, name))
            return std::nullopt;
        return op;
    }

    void record_fast_site_5304(const aura::ast::FlatAST& flat,
                               const std::atomic<std::uint64_t>& top_gen, aura::ast::NodeId node,
                               aura::ast::SymId sym, FastIOp op, aura::ast::NodeId a0,
                               aura::ast::NodeId a1) {
        int slot = -1;
        for (int i = 0; i < tls_fast_i_n_5066; ++i) {
            const auto& s = tls_fast_i_5066[i];
            if (s.flat == &flat && s.node == node) {
                slot = i;
                break;
            }
        }
        if (slot < 0) {
            for (int i = 0; i < tls_fast_i_n_5066; ++i) {
                if (tls_fast_keep_5304[i] == 0) {
                    slot = i;
                    break;
                }
            }
            if (slot < 0 && tls_fast_i_n_5066 < 16)
                slot = tls_fast_i_n_5066++;
        }
        if (slot < 0)
            return;
        tls_fast_keep_5304[slot] = 1;
        FastISite& site = tls_fast_i_5066[slot];
        const auto gen = flat.generation();
        const bool same = site.flat == &flat && site.node == node && site.flat_gen == gen &&
                          site.op == op && site.arg0 == a0 && site.arg1 == a1;
        site.flat = &flat;
        site.node = node;
        site.flat_gen = gen;
        site.sym = sym;
        site.top_gen = top_gen.load(std::memory_order_relaxed);
        site.op = op;
        site.arg0 = a0;
        site.arg1 = a1;
        if (!same) {
            site.arg_const = 0;
            site.arg_cell = 0;
            site.arg_miss = 0;
            site.cgen = 0;
        }
    }

    void ensure_fast_sites_5304(const aura::ast::FlatAST& flat, const aura::ast::StringPool& pool,
                                const Env& env, const std::atomic<std::uint64_t>& top_gen,
                                aura::ast::NodeId node, int depth) {
        if (depth > 8 || node >= flat.size() || flat.tag(node) != aura::ast::NodeTag::Call)
            return;
        const auto kids = flat.children(node);
        aura::ast::NodeId callee = aura::ast::NULL_NODE;
        std::array<aura::ast::NodeId, 8> args{};
        int n = 0;
        if (!kids.empty())
            callee = kids[0];
        for (std::size_t i = 1; i < kids.size() && n < static_cast<int>(args.size()); ++i)
            args[n++] = kids[i];
        for (int i = 0; i < n; ++i)
            ensure_fast_sites_5304(flat, pool, env, top_gen, args[static_cast<std::size_t>(i)],
                                   depth + 1);
        if (n != 2)
            return;
        auto op = fast_op_at_5304(flat, pool, env, callee);
        if (!op)
            return;
        record_fast_site_5304(flat, top_gen, node, flat.sym_id(callee), *op, args[0], args[1]);
    }

    std::optional<EvalValue> read_any_5304(const aura::ast::StringPool& pool, const Env& env,
                                           aura::ast::SymId sym) {
        const std::string name(pool.resolve(sym));
        std::optional<EvalValue> bound = env.lookup_by_symid(sym);
        if (!bound && !name.empty()) {
            if (auto ci = env.lookup_cell_index(name))
                bound = make_cell(*ci);
            else
                bound = env.lookup(name);
        }
        if (bound && is_cell(*bound) && !name.empty())
            bound = env.lookup(name);
        if (!bound || is_cell(*bound))
            return std::nullopt;
        return bound;
    }

    bool plain_num_lit_5304(const aura::ast::FlatAST& flat, aura::ast::NodeId node, bool& is_float,
                            std::int64_t& i, double& d) {
        if (node >= flat.size())
            return false;
        if (flat.tag(node) == aura::ast::NodeTag::LiteralFloat) {
            is_float = true;
            d = flat.get_core(node).float_value;
            return true;
        }
        if (flat.tag(node) != aura::ast::NodeTag::LiteralInt)
            return false;
        const auto mark = flat.marker(node);
        if (mark == aura::ast::SyntaxMarker::BoolLiteral ||
            mark == aura::ast::SyntaxMarker::EmptyList || !types::fits_fixnum(flat.int_val(node)))
            return false;
        is_float = false;
        i = flat.int_val(node);
        return true;
    }

    // #5307: one hash-ref of a literal key. The table is not a named-let
    // parameter, so this call's value is stable. A miss, a deny, or a
    // non-number stays out of the fold and the interpreter reports it.
    // The probe matches hash-ref (#4612): linear, tombstones are skipped,
    // empty ends the chain. The hash lock is held only for this copy.
    std::optional<EvalValue> lookup_hash_literal_5307(Evaluator& ev, const EvalValue& table,
                                                      std::string_view key_text, bool key_is_int,
                                                      std::int64_t key_i) {
        if (!is_hash(table))
            return std::nullopt;
        std::scoped_lock hlock(ev.hash_tables_mutex());
        std::scoped_lock slock(ev.cells_storage_mutex());
        const auto hidx = as_hash_idx(table);
        if (hidx >= g_hash_tables.size() ||
            g_hash_tables[static_cast<std::size_t>(hidx)] == nullptr)
            return std::nullopt;
        if (aura_hash_gate_checked(hidx, ev.capability_tenant_id(), ev.effect_sandbox_mode(),
                                   "hash-ref"))
            return std::nullopt;
        auto* ht = g_hash_tables[static_cast<std::size_t>(hidx)];
        const auto cap = ht->capacity;
        if (cap == 0 || (cap & (cap - 1)) != 0)
            return std::nullopt;
        const auto sh = ev.string_heap();
        const auto kh = key_is_int ? static_cast<std::uint64_t>(key_i) * 0x9e3779b97f4a7c15ull
                                   : ::aura::compiler::hash::fnv1a_bytes(key_text);
        const auto* meta = ht->metadata();
        const auto* keys = ht->keys();
        const auto* vals = ht->values();
        for (std::uint64_t at = 0; at < cap; ++at) {
            const auto idx = ((kh >> 1) + at) & (cap - 1);
            const auto m = meta[idx];
            if (m == ::aura::compiler::hash::kEmptySlot)
                return std::nullopt;
            if (m == ::aura::compiler::hash::kTombstoneSlot)
                continue;
            EvalValue slot_key{keys[idx]};
            if (key_is_int) {
                if (is_int(slot_key) && as_int(slot_key) == key_i)
                    return EvalValue{vals[idx]};
                continue;
            }
            if (!is_string(slot_key))
                continue;
            const auto si = as_string_idx(slot_key);
            if (si >= sh.size() || std::string_view(sh[si]) != key_text)
                continue;
            if (!ev.inrange_string_tenant_allows(si, /*required_effects=*/0, "hash-ref"))
                return std::nullopt;
            return EvalValue{vals[idx]};
        }
        return std::nullopt;
    }

    std::optional<EvalValue> resolve_hash_ref_call_5307(const aura::ast::FlatAST& flat,
                                                        const aura::ast::StringPool& pool,
                                                        const Env& env,
                                                        std::span<const aura::ast::SymId> params,
                                                        aura::ast::NodeId node) {
        if (node >= flat.size() || flat.tag(node) != aura::ast::NodeTag::Call)
            return std::nullopt;
        const auto kids = flat.children(node);
        if (kids.size() != 3 || !callee_is_prim_5066(flat, pool, env, kids[0], "hash-ref"))
            return std::nullopt;
        if (flat.tag(kids[1]) != aura::ast::NodeTag::Variable ||
            param_index_5066(params, flat.sym_id(kids[1])) >= 0)
            return std::nullopt;
        auto table = read_any_5304(pool, env, flat.sym_id(kids[1]));
        auto* owner = env.owner();
        if (!table || owner == nullptr)
            return std::nullopt;
        const auto key = kids[2];
        if (flat.tag(key) == aura::ast::NodeTag::LiteralString)
            return lookup_hash_literal_5307(*owner, *table, pool.resolve(flat.sym_id(key)),
                                            /*key_is_int=*/false, 0);
        bool lit_float = false;
        std::int64_t lit_i = 0;
        double lit_d = 0.0;
        if (!plain_num_lit_5304(flat, key, lit_float, lit_i, lit_d) || lit_float)
            return std::nullopt;
        return lookup_hash_literal_5307(*owner, *table, {}, /*key_is_int=*/true, lit_i);
    }

    std::optional<Invar5304> invar_from_num_5307(aura::ast::NodeId call, const EvalValue& v) {
        Invar5304 inv;
        inv.call = call;
        if (is_float(v)) {
            inv.is_float = true;
            inv.d = as_float(v);
            return inv;
        }
        if (!is_int(v) || !types::fits_fixnum(as_int(v)))
            return std::nullopt;
        inv.i = as_int(v);
        return inv;
    }

    // (vector-ref v k) with k a literal and v not a loop parameter, (list-ref
    // (list <number lits>) k), hash-ref of a literal key, vector-ref of that
    // hash value, or a zero-arg closure whose body is a number literal. The
    // copy is this call's (#5116). A side-effecting body is not folded.
    std::optional<Invar5304> match_invar_5304(const aura::ast::FlatAST& flat,
                                              const aura::ast::StringPool& pool, const Env& env,
                                              std::span<const aura::ast::SymId> params,
                                              aura::ast::NodeId node) {
        if (node >= flat.size() || flat.tag(node) != aura::ast::NodeTag::Call)
            return std::nullopt;
        const auto kids = flat.children(node);
        if (kids.empty() || flat.tag(kids[0]) != aura::ast::NodeTag::Variable)
            return std::nullopt;
        auto* owner = env.owner();
        if (owner == nullptr)
            return std::nullopt;
        if (kids.size() == 1) {
            auto fn = read_any_5304(pool, env, flat.sym_id(kids[0]));
            if (!fn || !is_closure(*fn) || types::is_ffi_closure_id(as_closure_id(*fn)))
                return std::nullopt;
            auto lit = owner->literal_nullary_closure_value(as_closure_id(*fn));
            if (!lit)
                return std::nullopt;
            Invar5304 inv;
            inv.call = node;
            if (is_float(*lit)) {
                inv.is_float = true;
                inv.d = as_float(*lit);
                return inv;
            }
            if (!is_int(*lit))
                return std::nullopt;
            inv.i = as_int(*lit);
            return inv;
        }
        // #5304: length and car of a captured vector or pair are one copy.
        // A named-let parameter is not stable across steps.
        if (kids.size() == 2) {
            const std::string name(pool.resolve(flat.sym_id(kids[0])));
            const bool want_len = name == "vector-length";
            const bool want_car = name == "car";
            if ((!want_len && !want_car) || !callee_is_prim_5066(flat, pool, env, kids[0], name) ||
                flat.tag(kids[1]) != aura::ast::NodeTag::Variable ||
                param_index_5066(params, flat.sym_id(kids[1])) >= 0)
                return std::nullopt;
            auto bound = read_any_5304(pool, env, flat.sym_id(kids[1]));
            if (!bound)
                return std::nullopt;
            if (want_len) {
                if (!is_vector(*bound))
                    return std::nullopt;
                const auto vi = static_cast<std::size_t>(as_vector_idx(*bound));
                if (!owner->inrange_slot_tenant_allows(vi, /*vector_heap=*/true,
                                                       /*required_effects=*/0, "vector-length"))
                    return std::nullopt;
                const auto heap = owner->vector_heap();
                if (vi >= heap.size())
                    return std::nullopt;
                const auto n = static_cast<std::int64_t>(heap[vi].size());
                if (!types::fits_fixnum(n))
                    return std::nullopt;
                Invar5304 inv;
                inv.call = node;
                inv.i = n;
                return inv;
            }
            if (!is_pair(*bound))
                return std::nullopt;
            const auto id = as_pair_idx(*bound);
            if (!owner->inrange_slot_tenant_allows(id, /*vector_heap=*/false,
                                                   /*required_effects=*/0, "car"))
                return std::nullopt;
            const auto& pairs = owner->pairs();
            if (id >= pairs.size())
                return std::nullopt;
            const auto& car = pairs.load_car(PairSlotId::from_size(id));
            Invar5304 inv;
            inv.call = node;
            if (is_float(car)) {
                inv.is_float = true;
                inv.d = as_float(car);
                return inv;
            }
            if (!is_int(car))
                return std::nullopt;
            inv.i = as_int(car);
            return inv;
        }
        if (kids.size() != 3)
            return std::nullopt;
        const std::string name(pool.resolve(flat.sym_id(kids[0])));
        bool lit_float = false;
        std::int64_t lit_i = 0;
        double lit_d = 0.0;
        if (name == "vector-ref" && callee_is_prim_5066(flat, pool, env, kids[0], name)) {
            if (!plain_num_lit_5304(flat, kids[2], lit_float, lit_i, lit_d) || lit_float ||
                lit_i < 0)
                return std::nullopt;
            std::optional<EvalValue> vec;
            if (flat.tag(kids[1]) == aura::ast::NodeTag::Variable) {
                if (param_index_5066(params, flat.sym_id(kids[1])) >= 0)
                    return std::nullopt;
                vec = read_any_5304(pool, env, flat.sym_id(kids[1]));
            } else {
                vec = resolve_hash_ref_call_5307(flat, pool, env, params, kids[1]);
            }
            if (!vec || !is_vector(*vec))
                return std::nullopt;
            const auto vi = static_cast<std::size_t>(as_vector_idx(*vec));
            if (!owner->inrange_slot_tenant_allows(vi, /*vector_heap=*/true,
                                                   /*required_effects=*/0, "vector-ref"))
                return std::nullopt;
            const auto heap = owner->vector_heap();
            const auto pos = static_cast<std::size_t>(lit_i);
            if (vi >= heap.size() || pos >= heap[vi].size())
                return std::nullopt;
            return invar_from_num_5307(node, heap[vi][pos]);
        }
        if (name == "hash-ref" && callee_is_prim_5066(flat, pool, env, kids[0], name)) {
            auto got = resolve_hash_ref_call_5307(flat, pool, env, params, node);
            if (!got)
                return std::nullopt;
            return invar_from_num_5307(node, *got);
        }
        if (name != "list-ref" || !callee_is_prim_5066(flat, pool, env, kids[0], name))
            return std::nullopt;
        if (!plain_num_lit_5304(flat, kids[2], lit_float, lit_i, lit_d) || lit_float || lit_i < 0)
            return std::nullopt;
        const auto inner = kids[1];
        if (inner >= flat.size() || flat.tag(inner) != aura::ast::NodeTag::Call)
            return std::nullopt;
        const auto inn = flat.children(inner);
        if (inn.size() < 2 || inn[0] >= flat.size() ||
            !callee_is_prim_5066(flat, pool, env, inn[0], "list"))
            return std::nullopt;
        const auto nelt = inn.size() - 1;
        if (static_cast<std::uint64_t>(lit_i) >= nelt)
            return std::nullopt;
        const auto selected = inn[static_cast<std::size_t>(lit_i) + 1];
        if (!plain_num_lit_5304(flat, selected, lit_float, lit_i, lit_d))
            return std::nullopt;
        for (std::size_t i = 1; i < inn.size(); ++i) {
            bool ef = false;
            std::int64_t ei = 0;
            double ed = 0.0;
            if (!plain_num_lit_5304(flat, inn[i], ef, ei, ed))
                return std::nullopt;
        }
        Invar5304 inv;
        inv.call = node;
        inv.is_float = lit_float;
        inv.i = lit_i;
        inv.d = lit_d;
        return inv;
    }

    // (vector-ref v <index>) with a non-literal index. v is a variable or a
    // literal-key hash-ref, resolved once. The element is read again each
    // step. A literal index stays in match_invar.
    std::optional<VecRef5304> match_vecref_5304(const aura::ast::FlatAST& flat,
                                                const aura::ast::StringPool& pool, const Env& env,
                                                std::span<const aura::ast::SymId> params,
                                                aura::ast::NodeId node) {
        if (node >= flat.size() || flat.tag(node) != aura::ast::NodeTag::Call)
            return std::nullopt;
        const auto kids = flat.children(node);
        if (kids.size() != 3 || flat.tag(kids[0]) != aura::ast::NodeTag::Variable)
            return std::nullopt;
        if (flat.tag(kids[2]) == aura::ast::NodeTag::LiteralInt)
            return std::nullopt;
        if (!callee_is_prim_5066(flat, pool, env, kids[0], "vector-ref"))
            return std::nullopt;
        auto* owner = env.owner();
        if (owner == nullptr)
            return std::nullopt;
        std::optional<EvalValue> vec;
        if (flat.tag(kids[1]) == aura::ast::NodeTag::Variable) {
            if (param_index_5066(params, flat.sym_id(kids[1])) >= 0)
                return std::nullopt;
            vec = read_any_5304(pool, env, flat.sym_id(kids[1]));
        } else {
            vec = resolve_hash_ref_call_5307(flat, pool, env, params, kids[1]);
        }
        if (!vec || !is_vector(*vec))
            return std::nullopt;
        const auto vi = static_cast<std::size_t>(as_vector_idx(*vec));
        if (!owner->inrange_slot_tenant_allows(vi, /*vector_heap=*/true, /*required_effects=*/0,
                                               "vector-ref"))
            return std::nullopt;
        const auto heap = owner->vector_heap();
        if (vi >= heap.size())
            return std::nullopt;
        VecRef5304 vr;
        vr.call = node;
        vr.index = kids[2];
        vr.slot = vi;
        vr.elem_float = !heap[vi].empty() && is_float(heap[vi][0]);
        return vr;
    }

    // #5699: a call whose callee is a free variable bound to an inline-able
    // aura_ext primitive (Evaluator::ext_inline_callee) with the arity it
    // was registered with. A named-let parameter in callee position varies
    // per step and is not matched.
    std::optional<ExtCall5699> match_extcall_5699(const aura::ast::FlatAST& flat,
                                                  const aura::ast::StringPool& pool, const Env& env,
                                                  std::span<const aura::ast::SymId> params,
                                                  aura::ast::NodeId node) {
        if (node >= flat.size() || flat.tag(node) != aura::ast::NodeTag::Call)
            return std::nullopt;
        const auto kids = flat.children(node);
        if (kids.empty() || kids.size() > 5 || flat.tag(kids[0]) != aura::ast::NodeTag::Variable)
            return std::nullopt;
        if (param_index_5066(params, flat.sym_id(kids[0])) >= 0)
            return std::nullopt;
        auto* owner = env.owner();
        if (owner == nullptr)
            return std::nullopt;
        const auto fn = read_any_5304(pool, env, flat.sym_id(kids[0]));
        if (!fn || !is_closure(*fn))
            return std::nullopt;
        const auto callee = owner->ext_inline_callee(as_closure_id(*fn));
        if (!callee || callee->nargs != kids.size() - 1)
            return std::nullopt;
        ExtCall5699 call;
        call.call = node;
        call.fn = callee->fn;
        call.nargs = static_cast<int>(kids.size() - 1);
        for (std::size_t i = 1; i < kids.size(); ++i)
            call.args[i - 1] = kids[i];
        return call;
    }

    struct ExtScope5699 {
        ExtScope5699(const ExtCall5699* p, int n, std::atomic<std::uint64_t>* counter) noexcept {
            tls_extcall_p_5699 = p;
            tls_extcall_n_5699 = n;
            tls_extcall_counter_5699 = counter;
        }
        ~ExtScope5699() {
            tls_extcall_p_5699 = nullptr;
            tls_extcall_n_5699 = 0;
            tls_extcall_counter_5699 = nullptr;
        }
        ExtScope5699(const ExtScope5699&) = delete;
        ExtScope5699& operator=(const ExtScope5699&) = delete;
    };

    struct InvarScope5304 {
        InvarScope5304(const Invar5304* p, int n) noexcept {
            tls_invar_p_5304 = p;
            tls_invar_n_5304 = n;
        }
        ~InvarScope5304() {
            tls_invar_p_5304 = nullptr;
            tls_invar_n_5304 = 0;
        }
        InvarScope5304(const InvarScope5304&) = delete;
        InvarScope5304& operator=(const InvarScope5304&) = delete;
    };

    struct VecScope5304 {
        VecScope5304(const VecRef5304* p, int n) noexcept {
            tls_vecref_p_5304 = p;
            tls_vecref_n_5304 = n;
        }
        ~VecScope5304() {
            tls_vecref_p_5304 = nullptr;
            tls_vecref_n_5304 = 0;
        }
        VecScope5304(const VecScope5304&) = delete;
        VecScope5304& operator=(const VecScope5304&) = delete;
    };

    // #5066: once a named-let body is an integer compare whose arms are a
    // result (param or literal) and `(self <int-args>...)`, in either order,
    // run the rest of the loop without re-entering eval_flat. Captured
    // integers are snapshotted for this call (#5297). A pure nested call
    // (literal function, constant vector-ref, list-ref of a literal list) is
    // copied once (#5304). A varying vector-ref re-reads the slot each step.
    // vector-length and car of a captured value are one copy. hash-ref of a
    // literal key is one copy; a varying index re-reads that vector (#5307).
    // A miss returns nullopt and the interpreter re-reads that frame (#5116).
    // The site table
    // is thread-local, so a scheduler fiber runs the same loop.
    struct AccelLatch5066 {
        const aura::ast::FlatAST* flat = nullptr;
        aura::ast::NodeId body = aura::ast::NULL_NODE;
        std::uint64_t top_gen = 0;
        bool fail = false;
    };
    thread_local AccelLatch5066 tls_accel_latch_5066;

    // Issue #5642: a tail call wrapped in a trivial `(begin …)` is the same
    // loop shape. `(if c (begin (loop …)) s)` — and the common macro
    // expansion `(begin <literals> (loop …))` — ran the generic call path
    // (~750 ns/iteration) while the bare form hit this accelerator
    // (~63 ns). Strip a Begin whose leading children are literals only: a
    // literal has no effect, so dropping it is unobservable. Any other
    // leading child (a call, a variable read — it can raise unbound) keeps
    // the wrapper and latches a miss.
    aura::ast::NodeId strip_trivial_begin_5642(const aura::ast::FlatAST& flat,
                                               aura::ast::NodeId node) {
        for (int hops = 0; hops < 8 && node < flat.size(); ++hops) {
            if (flat.tag(node) != aura::ast::NodeTag::Begin)
                return node;
            const auto kids = flat.children(node);
            if (kids.empty())
                return node;
            std::size_t last = kids.size();
            while (last > 0 && kids[last - 1] == aura::ast::NULL_NODE)
                --last;
            if (last == 0)
                return node;
            bool literals_only = true;
            for (std::size_t i = 0; i + 1 < last; ++i) {
                const auto t = flat.tag(kids[i]);
                if (t != aura::ast::NodeTag::LiteralInt && t != aura::ast::NodeTag::LiteralFloat &&
                    t != aura::ast::NodeTag::LiteralString) {
                    literals_only = false;
                    break;
                }
            }
            if (!literals_only)
                return node;
            node = kids[last - 1];
        }
        return node;
    }

    std::optional<EvalValue>
    try_named_let_int_loop_5066(CompilerMetrics* metrics, const std::atomic<std::uint64_t>& top_gen,
                                Env& env, const aura::ast::FlatAST& flat,
                                const aura::ast::StringPool& pool, std::uint64_t cid,
                                std::span<const aura::ast::SymId> params, aura::ast::NodeId body) {
        if (params.empty() || params.size() > 8 || body >= flat.size())
            return std::nullopt;
        if (flat.tag(body) != aura::ast::NodeTag::IfExpr)
            return std::nullopt;
        const auto tg = top_gen.load(std::memory_order_acquire);
        auto& latch = tls_accel_latch_5066;
        if (latch.fail && latch.flat == &flat && latch.body == body && latch.top_gen == tg)
            return std::nullopt;
        const auto kids = flat.children(body);
        if (kids.size() < 3 || kids[2] == aura::ast::NULL_NODE)
            return std::nullopt;
        auto reject = [&]() -> std::optional<EvalValue> {
            latch.flat = &flat;
            latch.body = body;
            latch.top_gen = tg;
            latch.fail = true;
            return std::nullopt;
        };
        if (flat.tag(kids[0]) != aura::ast::NodeTag::Call)
            return reject();
        for (int i = 0; i < 16; ++i)
            tls_fast_keep_5304[i] = 0;
        ensure_fast_sites_5304(flat, pool, env, top_gen, kids[0], 0);
        FastISite* test = find_fast_site_5066(flat, kids[0]);
        if (test == nullptr)
            return reject();
        if (test->op != FastIOp::Ge && test->op != FastIOp::Gt && test->op != FastIOp::Le &&
            test->op != FastIOp::Lt)
            return reject();
        // `(if (>= i n) s (loop ...))` returns from the then arm.
        // `(if (< i n) (loop ...) s)` returns from the else arm (#5297).
        const bool then_call =
            flat.tag(strip_trivial_begin_5642(flat, kids[1])) == aura::ast::NodeTag::Call;
        const bool else_call =
            flat.tag(strip_trivial_begin_5642(flat, kids[2])) == aura::ast::NodeTag::Call;
        if (then_call == else_call)
            return reject();
        const bool continue_when_truthy = then_call;
        const auto result_node = then_call ? kids[2] : kids[1];
        const auto call_node = then_call ? strip_trivial_begin_5642(flat, kids[1])
                                         : strip_trivial_begin_5642(flat, kids[2]);
        const bool result_lit = flat.tag(result_node) == aura::ast::NodeTag::LiteralInt;
        const bool result_float_lit =
            !result_lit && flat.tag(result_node) == aura::ast::NodeTag::LiteralFloat;
        int result_param = -1;
        if (result_lit) {
            const auto mark = flat.marker(result_node);
            if (mark == aura::ast::SyntaxMarker::BoolLiteral ||
                mark == aura::ast::SyntaxMarker::EmptyList ||
                !types::fits_fixnum(flat.int_val(result_node)))
                return reject();
        } else if (result_float_lit) {
            // A constant float result is one box on the way out (#5302).
        } else if (flat.tag(result_node) == aura::ast::NodeTag::Variable) {
            result_param = param_index_5066(params, flat.sym_id(result_node));
            if (result_param < 0)
                return reject();
        } else {
            return reject();
        }
        const auto call = flat.children(call_node);
        if (call.size() != params.size() + 1 || flat.tag(call[0]) != aura::ast::NodeTag::Variable)
            return reject();
        const std::string callee_name(pool.resolve(flat.sym_id(call[0])));
        if (callee_name.empty())
            return reject();
        auto callee = env.lookup(callee_name);
        if (!callee)
            return reject();
        if (is_cell(*callee)) {
            // cells_ reallocates under alloc_storage_lock_ (alloc_cell). A bare
            // index read races that growth when many fibers enter the loop
            // together and corrupts the heap.
            auto* owner = env.owner();
            if (owner == nullptr)
                return reject();
            const auto ci = as_cell_id(*callee);
            std::scoped_lock lock(owner->cells_storage_mutex());
            const auto& cells = owner->cells();
            if (ci >= cells.size())
                return reject();
            callee = cells[ci];
        }
        if (!callee || !is_closure(*callee) || as_closure_id(*callee) != cid)
            return reject();
        std::array<aura::ast::NodeId, 8> arg_nodes{};
        for (std::size_t i = 1; i < call.size(); ++i)
            arg_nodes[i - 1] = call[i];
        for (std::size_t i = 0; i < params.size(); ++i)
            ensure_fast_sites_5304(flat, pool, env, top_gen, arg_nodes[i], 0);
        // Own the node ids. children() borrows AST storage that another
        // fiber can rebuild; the loop must not keep that span.
        // A dead `(car (list/cons …))` is folded so the pair is never minted
        // (#5302). A pure nested call is copied once (#5304). Capacity
        // overflow is a shape failure and latches.
        std::array<CarFold5066, 8> fold_store{};
        int nfold = 0;
        std::array<Invar5304, 8> inv_store{};
        int ninv = 0;
        std::array<VecRef5304, 8> vec_store{};
        int nvec = 0;
        std::array<ExtCall5699, 4> ext_store{};
        int next = 0;
        auto record_folds = [&](this auto& self, aura::ast::NodeId node, int depth) -> bool {
            if (depth > 6 || node >= flat.size())
                return true;
            if (auto fold = match_car_fold_5066(flat, pool, env, node)) {
                if (nfold >= static_cast<int>(fold_store.size()))
                    return false;
                fold_store[static_cast<std::size_t>(nfold++)] = *fold;
                if (!self(fold->head, depth + 1))
                    return false;
                for (int e = 0; e < fold->nextra; ++e) {
                    if (!self(fold->extra[static_cast<std::size_t>(e)], depth + 1))
                        return false;
                }
                return true;
            }
            if (auto inv = match_invar_5304(flat, pool, env, params, node)) {
                if (ninv >= static_cast<int>(inv_store.size()))
                    return false;
                inv_store[static_cast<std::size_t>(ninv++)] = *inv;
                return true;
            }
            if (auto vr = match_vecref_5304(flat, pool, env, params, node)) {
                if (nvec >= static_cast<int>(vec_store.size()))
                    return false;
                vec_store[static_cast<std::size_t>(nvec++)] = *vr;
                return self(vr->index, depth + 1);
            }
            if (auto ext = match_extcall_5699(flat, pool, env, params, node)) {
                if (next >= static_cast<int>(ext_store.size()))
                    return false;
                ext_store[static_cast<std::size_t>(next++)] = *ext;
                for (int i = 0; i < ext->nargs; ++i) {
                    if (!self(ext->args[static_cast<std::size_t>(i)], depth + 1))
                        return false;
                }
                return true;
            }
            if (flat.tag(node) == aura::ast::NodeTag::Call) {
                if (FastISite* site = find_fast_site_5066(flat, node))
                    return self(site->arg0, depth + 1) && self(site->arg1, depth + 1);
                const auto inner = flat.children(node);
                std::array<aura::ast::NodeId, 8> ch{};
                int nc = 0;
                for (std::size_t i = 1; i < inner.size() && nc < static_cast<int>(ch.size()); ++i)
                    ch[static_cast<std::size_t>(nc++)] = inner[i];
                for (int i = 0; i < nc; ++i) {
                    if (!self(ch[static_cast<std::size_t>(i)], depth + 1))
                        return false;
                }
            }
            return true;
        };
        auto fold_span = [&]() {
            return std::span<const CarFold5066>(fold_store.data(), static_cast<std::size_t>(nfold));
        };
        if (!record_folds(test->arg0, 0) || !record_folds(test->arg1, 0))
            return reject();
        for (std::size_t i = 0; i < params.size(); ++i) {
            if (!record_folds(arg_nodes[i], 0))
                return reject();
            // Top-level arguments only. `(< i n)` is the test, so a free `n`
            // is not a shape failure (#5297). A bare free var in argument
            // position still is: the integer eval reads captures only from
            // the snapshot taken below, and a bare arg is not a call site.
            bool invar_arg = false;
            for (int k = 0; k < ninv; ++k) {
                if (inv_store[static_cast<std::size_t>(k)].call == arg_nodes[i]) {
                    invar_arg = true;
                    break;
                }
            }
            bool vec_arg = false;
            for (int k = 0; k < nvec; ++k) {
                if (vec_store[static_cast<std::size_t>(k)].call == arg_nodes[i]) {
                    vec_arg = true;
                    break;
                }
            }
            bool ext_arg = false;
            for (int k = 0; k < next; ++k) {
                if (ext_store[static_cast<std::size_t>(k)].call == arg_nodes[i]) {
                    ext_arg = true;
                    break;
                }
            }
            if (!accel_arg_ok_5066(flat, arg_nodes[i], params) &&
                find_car_fold_5066(fold_span(), arg_nodes[i]) == nullptr && !invar_arg &&
                !vec_arg && !ext_arg)
                return reject();
        }
        InvarScope5304 invar_scope(inv_store.data(), ninv);
        VecScope5304 vec_scope(vec_store.data(), nvec);
        ExtScope5699 ext_scope(ext_store.data(), next,
                               metrics != nullptr ? &metrics->closure_ffi_calls : nullptr);
        const auto folds = fold_span();
        const std::int64_t result_k = result_lit ? flat.int_val(result_node) : 0;
        const double result_d = result_float_lit ? flat.get_core(result_node).float_value : 0.0;
        const auto result_sym = result_param >= 0 ? params[static_cast<std::size_t>(result_param)]
                                                  : aura::ast::INVALID_SYM;
        // #5302: a live float (param, literal, or capture) stays raw for the
        // rest of this call. Do not latch that choice — the next call may
        // pass an int. A float result literal alone stays on the integer
        // loop and is boxed once, at the exit.
        bool seen_float = false;
        for (const auto sym : params) {
            if (seen_float)
                break;
            if (const auto loc = env.local_symid_last(sym); loc && is_float(*loc))
                seen_float = true;
        }
        auto see_float = [&](this auto& self, aura::ast::NodeId node, int depth) -> void {
            if (seen_float || depth > 6 || node >= flat.size())
                return;
            if (const auto* inv = find_invar_5304(node)) {
                if (inv->is_float)
                    seen_float = true;
                return;
            }
            if (const auto* vr = find_vecref_5304(node)) {
                if (vr->elem_float)
                    seen_float = true;
                else
                    self(vr->index, depth + 1);
                return;
            }
            if (const auto* fold = find_car_fold_5066(folds, node)) {
                self(fold->head, depth + 1);
                for (int e = 0; e < fold->nextra; ++e)
                    self(fold->extra[static_cast<std::size_t>(e)], depth + 1);
                return;
            }
            if (const auto* ext = find_extcall_5699(node)) {
                for (int e = 0; e < ext->nargs; ++e)
                    self(ext->args[static_cast<std::size_t>(e)], depth + 1);
                return;
            }
            const auto tag = flat.tag(node);
            if (tag == aura::ast::NodeTag::LiteralFloat) {
                seen_float = true;
                return;
            }
            if (tag == aura::ast::NodeTag::LiteralInt)
                return;
            if (tag == aura::ast::NodeTag::Variable) {
                const auto sym = flat.sym_id(node);
                if (param_index_5066(params, sym) >= 0)
                    return;
                if (const auto num = read_free_num_5302(pool, env, sym);
                    num && num->k == NumKind5302::Float)
                    seen_float = true;
                return;
            }
            if (tag != aura::ast::NodeTag::Call)
                return;
            if (FastISite* site = find_fast_site_5066(flat, node)) {
                self(site->arg0, depth + 1);
                self(site->arg1, depth + 1);
            }
        };
        if (!seen_float) {
            see_float(test->arg0, 0);
            see_float(test->arg1, 0);
            for (std::size_t i = 0; i < params.size(); ++i)
                see_float(arg_nodes[i], 0);
        }
        if (seen_float) {
            // nullopt is not a shape failure and must not fall through. The
            // raw slots are the live values; the integer loop would either
            // double-count or miss the write-back inside try_raw.
            return try_raw_num_loop_5302(
                metrics, top_gen, tg, env, flat, pool, params, test, continue_when_truthy,
                result_lit, result_float_lit, result_param, result_k, result_d,
                std::span<const aura::ast::NodeId>(arg_nodes.data(), params.size()), folds);
        }
        // #5297: one lookup of each captured integer for this call. The
        // per-iteration name walk took every env-frame shard lock, so eight
        // fibers reading an outer parameter stalled near 1.5x.
        std::array<FreeInt5066, 8> free_store{};
        int nfree = 0;
        const auto store_gen = g_cell_store_gen_5066.load(std::memory_order_acquire);
        // A missed capture is not a shape failure: do not latch, or one
        // transient lookup would keep this loop off the fast path. A call
        // that is not an arithmetic site and not a pure fold will not appear
        // later; latch that (#5304) so the shape check does not run per step.
        tls_structural_miss_5304 = false;
        auto take = [&](aura::ast::NodeId node) -> bool {
            return collect_free_int_5066(flat, pool, env, params, node, 0, free_store, nfree,
                                         store_gen, folds);
        };
        bool args_ok = take(test->arg0) && take(test->arg1);
        for (std::size_t i = 0; args_ok && i < params.size(); ++i)
            args_ok = take(arg_nodes[i]);
        if (!args_ok) {
            if (tls_structural_miss_5304)
                return reject();
            return std::nullopt;
        }
        const auto frees =
            std::span<const FreeInt5066>(free_store.data(), static_cast<std::size_t>(nfree));
        auto finish = [&](std::uint64_t steps) -> std::optional<EvalValue> {
            add_tw_closure_calls_5066(metrics, steps);
            if (result_float_lit)
                return make_float(result_d);
            if (result_lit)
                return make_int(result_k);
            auto loc = env.local_symid_last(result_sym);
            if (!loc)
                return std::nullopt;
            return *loc;
        };
        // No folds: the recorded integer sites and their operand cache. This
        // is the #5066 / #5297 loop; a fold would be invisible to that cache.
        if (nfold == 0) {
            auto eval_arg = [&](aura::ast::NodeId node) -> std::optional<EvalValue> {
                if (const auto* inv = find_invar_5304(node)) {
                    if (inv->is_float)
                        return std::nullopt;
                    return make_int(inv->i);
                }
                if (find_vecref_5304(node) != nullptr) {
                    std::int64_t ix = 0;
                    if (!eval_vecref_int_5304(top_gen,
                                              g_cell_store_gen_5066.load(std::memory_order_acquire),
                                              flat, pool, env, node, ix, 0, frees))
                        return std::nullopt;
                    return make_int(ix);
                }
                if (const auto* ext = find_extcall_5699(node)) {
                    std::int64_t value = 0;
                    if (!eval_extcall_5699(top_gen,
                                           g_cell_store_gen_5066.load(std::memory_order_acquire),
                                           flat, pool, env, *ext, value, 0, frees))
                        return std::nullopt;
                    return make_int(value);
                }
                const auto tag = flat.tag(node);
                if (tag == aura::ast::NodeTag::LiteralInt)
                    return make_int(flat.int_val(node));
                if (tag == aura::ast::NodeTag::Variable) {
                    const auto sym = flat.sym_id(node);
                    if (param_index_5066(params, sym) < 0)
                        return std::nullopt;
                    return env.local_symid_last(sym);
                }
                FastISite* site = find_fast_site_5066(flat, node);
                if (site == nullptr)
                    return std::nullopt;
                return eval_fast_site_5066(top_gen,
                                           g_cell_store_gen_5066.load(std::memory_order_acquire),
                                           flat, pool, env, *site, 0, frees);
            };
            std::uint64_t steps = 0;
            while (true) {
                if (top_gen.load(std::memory_order_acquire) != tg) {
                    add_tw_closure_calls_5066(metrics, steps);
                    return std::nullopt;
                }
                auto tv = eval_fast_site_5066(top_gen,
                                              g_cell_store_gen_5066.load(std::memory_order_acquire),
                                              flat, pool, env, *test, 0, frees);
                if (!tv) {
                    add_tw_closure_calls_5066(metrics, steps);
                    return std::nullopt;
                }
                const bool cont = continue_when_truthy ? is_truthy(*tv) : !is_truthy(*tv);
                if (!cont)
                    return finish(steps);
                std::array<EvalValue, 8> next{};
                for (std::size_t i = 0; i < params.size(); ++i) {
                    auto arg = eval_arg(arg_nodes[i]);
                    if (!arg) {
                        add_tw_closure_calls_5066(metrics, steps);
                        return std::nullopt;
                    }
                    next[i] = std::move(*arg);
                }
                if (!env.overwrite_param_slots(
                        params, std::span<const EvalValue>(next.data(), params.size()))) {
                    add_tw_closure_calls_5066(metrics, steps);
                    return std::nullopt;
                }
                ++steps;
                // Let a collector park this body. The interpreter back-edge does
                // this; a loop that never returns to it would miss the safepoint.
                if ((steps & 255u) == 0)
                    tw_stw_safepoint();
            }
        }
        // Folded car/list/cons. Extras are evaluated so an overflow or other
        // effect still runs; only the head becomes the value. A failed step
        // does not overwrite the frame.
        auto eval_folded = [&](this auto& self, aura::ast::NodeId node, std::uint64_t defuse,
                               int depth, bool want_int) -> std::optional<EvalValue> {
            if (depth > 6 || node >= flat.size())
                return std::nullopt;
            if (const auto* inv = find_invar_5304(node)) {
                if (inv->is_float) {
                    if (want_int)
                        return std::nullopt;
                    return make_float(inv->d);
                }
                return make_int(inv->i);
            }
            if (const auto* vr = find_vecref_5304(node)) {
                auto ix = self(vr->index, defuse, depth + 1, true);
                if (!ix || !is_int(*ix))
                    return std::nullopt;
                std::int64_t elem = 0;
                if (!read_vec_slot_int_5304(env, vr->slot, as_int(*ix), elem))
                    return std::nullopt;
                return make_int(elem);
            }
            if (const auto* fold = find_car_fold_5066(folds, node)) {
                auto head = self(fold->head, defuse, depth + 1, false);
                if (!head)
                    return std::nullopt;
                for (int e = 0; e < fold->nextra; ++e) {
                    if (!self(fold->extra[static_cast<std::size_t>(e)], defuse, depth + 1, false))
                        return std::nullopt;
                }
                if (want_int && !is_int(*head))
                    return std::nullopt;
                return head;
            }
            const auto tag = flat.tag(node);
            if (tag == aura::ast::NodeTag::LiteralInt) {
                const auto mark = flat.marker(node);
                if (mark == aura::ast::SyntaxMarker::BoolLiteral ||
                    mark == aura::ast::SyntaxMarker::EmptyList)
                    return std::nullopt;
                const auto k = flat.int_val(node);
                if (!types::fits_fixnum(k))
                    return std::nullopt;
                return make_int(k);
            }
            if (tag == aura::ast::NodeTag::Variable) {
                const auto sym = flat.sym_id(node);
                if (param_index_5066(params, sym) >= 0) {
                    auto loc = env.local_symid_last(sym);
                    if (!loc || (want_int && !is_int(*loc)))
                        return std::nullopt;
                    return *loc;
                }
                for (const auto& fr : frees) {
                    if (fr.sym != sym)
                        continue;
                    if (fr.dgen != defuse)
                        return std::nullopt;
                    return make_int(fr.value);
                }
                return std::nullopt;
            }
            if (tag != aura::ast::NodeTag::Call)
                return std::nullopt;
            FastISite* site = find_fast_site_5066(flat, node);
            if (site == nullptr || site->top_gen != top_gen.load(std::memory_order_acquire))
                return std::nullopt;
            if (env.local_symid_last(site->sym))
                return std::nullopt;
            auto x = self(site->arg0, defuse, depth + 1, true);
            auto y = self(site->arg1, defuse, depth + 1, true);
            if (!x || !y)
                return std::nullopt;
            auto r = eval_fast_iop_5066(site->op, as_int(*x), as_int(*y));
            if (!r || (want_int && !is_int(*r)))
                return std::nullopt;
            return r;
        };
        std::uint64_t steps = 0;
        while (true) {
            if (top_gen.load(std::memory_order_acquire) != tg) {
                add_tw_closure_calls_5066(metrics, steps);
                return std::nullopt;
            }
            const auto defuse = g_cell_store_gen_5066.load(std::memory_order_acquire);
            auto tv = eval_folded(test->node, defuse, 0, false);
            if (!tv) {
                add_tw_closure_calls_5066(metrics, steps);
                return std::nullopt;
            }
            const bool cont = continue_when_truthy ? is_truthy(*tv) : !is_truthy(*tv);
            if (!cont)
                return finish(steps);
            std::array<EvalValue, 8> next{};
            for (std::size_t i = 0; i < params.size(); ++i) {
                auto arg = eval_folded(arg_nodes[i], defuse, 0, false);
                if (!arg) {
                    add_tw_closure_calls_5066(metrics, steps);
                    return std::nullopt;
                }
                next[i] = std::move(*arg);
            }
            if (!env.overwrite_param_slots(
                    params, std::span<const EvalValue>(next.data(), params.size()))) {
                add_tw_closure_calls_5066(metrics, steps);
                return std::nullopt;
            }
            ++steps;
            if ((steps & 255u) == 0)
                tw_stw_safepoint();
        }
    }

} // namespace

std::optional<types::EvalValue>
Evaluator::literal_nullary_closure_value(std::uint64_t closure_id) const {
    if (types::is_ffi_closure_id(closure_id))
        return std::nullopt;
    auto& shard = closures_shards_[closures_shard_index(closure_id)];
    std::shared_lock<std::shared_mutex> lock(shard.mu);
    const auto it = shard.map.find(closure_id);
    if (it == shard.map.end())
        return std::nullopt;
    const auto& cl = it->second;
    if (!cl.lifetime_valid_for_views() || cl.must_deopt_before_next_call || cl.dotted ||
        !cl.params.empty() || cl.flat == nullptr)
        return std::nullopt;
    auto body = cl.body_id;
    const auto* f = cl.flat;
    if (body >= f->size())
        return std::nullopt;
    if (f->tag(body) == aura::ast::NodeTag::Begin) {
        const auto ch = f->children(body);
        if (ch.size() != 1)
            return std::nullopt;
        body = ch[0];
        if (body >= f->size())
            return std::nullopt;
    }
    if (f->tag(body) == aura::ast::NodeTag::LiteralFloat)
        return make_float(f->get_core(body).float_value);
    if (f->tag(body) != aura::ast::NodeTag::LiteralInt)
        return std::nullopt;
    const auto mark = f->marker(body);
    if (mark == aura::ast::SyntaxMarker::BoolLiteral ||
        mark == aura::ast::SyntaxMarker::EmptyList || !types::fits_fixnum(f->int_val(body)))
        return std::nullopt;
    return make_int(f->int_val(body));
}

void Evaluator::remember_prim_call(aura::ast::NodeId call_id, aura::ast::NodeId callee_id,
                                   aura::ast::SymId sym, std::uint32_t slot, const Env& env,
                                   std::span<const aura::ast::NodeId> children) {
    // #5066: record integer calls on private envs (fiber bodies) even when
    // parent() != nullptr, which is what keeps the shared PrimCall memo off.
    if (aura::serve::g_current_fiber == nullptr && tls_fast_flat_5066 != nullptr &&
        !env.is_shared_top_env() && children.size() == 3 && slot < primitives_.slot_count() &&
        !env.local_symid_last(sym)) {
        if (auto op = fast_iop_5066(primitives_.name_for_slot(slot))) {
            int slot_i = -1;
            for (int i = 0; i < tls_fast_i_n_5066; ++i) {
                if (tls_fast_i_5066[i].flat == tls_fast_flat_5066 &&
                    tls_fast_i_5066[i].node == call_id) {
                    slot_i = i;
                    break;
                }
            }
            if (slot_i < 0 && tls_fast_i_n_5066 < 16)
                slot_i = tls_fast_i_n_5066++;
            if (slot_i >= 0) {
                FastISite& site = tls_fast_i_5066[slot_i];
                const auto flat_gen = tls_fast_flat_5066->generation();
                const bool same = site.flat == tls_fast_flat_5066 && site.node == call_id &&
                                  site.flat_gen == flat_gen && site.op == *op &&
                                  site.arg0 == children[1] && site.arg1 == children[2];
                site.flat = tls_fast_flat_5066;
                site.node = call_id;
                site.flat_gen = flat_gen;
                site.sym = sym;
                site.top_gen = top_bind_gen_.load(std::memory_order_relaxed);
                site.op = *op;
                site.arg0 = children[1];
                site.arg1 = children[2];
                if (!same) {
                    site.arg_const = 0;
                    site.arg_cell = 0;
                    site.arg_miss = 0;
                    site.cgen = 0;
                }
            }
        }
    }
    if (aura::serve::g_current_fiber != nullptr || env.parent() != nullptr)
        return;
    if (!env.binding_mirrors_aligned() || env.local_symid_last(sym))
        return;
    if (children.empty() || children.size() > 8)
        return;
    const auto* cap = env.cap_snapshot().get();
    const auto uid = static_cast<std::uint32_t>(call_id);
    if (name_res_by_node().size() <= uid)
        name_res_by_node().resize(static_cast<std::size_t>(uid) + 1);
    auto& e = name_res_by_node()[uid];
    e.kind = NameResEntry::Kind::PrimCall;
    e.sym = sym;
    e.aux = slot;
    e.top_gen = top_bind_gen_;
    e.cap = cap;
    e.nchild = static_cast<std::uint8_t>(children.size());
    for (std::uint8_t i = 0; i < e.nchild; ++i)
        e.child[i] = children[i];
    if (callee_id == aura::ast::NULL_NODE)
        return;
    const auto cid = static_cast<std::uint32_t>(callee_id);
    if (name_res_by_node().size() <= cid)
        name_res_by_node().resize(static_cast<std::size_t>(cid) + 1);
    auto& cv = name_res_by_node()[cid];
    if (cv.kind == NameResEntry::Kind::PrimCall)
        return;
    cv.kind = NameResEntry::Kind::Prim;
    cv.sym = sym;
    cv.aux = slot;
    cv.top_gen = top_bind_gen_;
    cv.cap = cap;
    cv.nchild = 0;
}

void Evaluator::remember_call_no_prim(aura::ast::NodeId id, aura::ast::SymId sym, const Env& env,
                                      const std::optional<types::EvalValue>& bound,
                                      std::string_view cname,
                                      std::span<const aura::ast::NodeId> children) {
    // Host only; the vector is not synchronized.
    if (aura::serve::g_current_fiber != nullptr || sym == aura::ast::INVALID_SYM)
        return;
    // SymId hits must agree with the string probe (mirrors aligned), and
    // the top decision needs the string probe's answer for the value
    // check below.
    if (!env.binding_mirrors_aligned())
        return;
    // Prim-table names are refused: an unbind between visits could flip
    // the stored decision to the prim. A name the prim table cannot
    // answer stays stable — a later binding is a cell/value (same
    // not-prim decision), an unbind errors in both shapes, and top_
    // binds bump the generation that invalidates the entry.
    if (!cname.empty() &&
        primitives_.slot_for_name(cname) != std::numeric_limits<std::size_t>::max())
        return;
    // top_ is not scanned by SymId safely across pools (#4599 prior
    // phase): a hit only vouches when it agrees with the string probe's
    // binding. A prim-valued hit means the prelude took the prim branch
    // — never reaches the store anyway.
    if (const auto tv = top_.local_symid_last(sym)) {
        // Issue #4599 phase 3: deref-aware agreement (see
        // remember_resolved_var) — a define-bound function's SymId side
        // holds the raw closure while the string probe answers the cell.
        bool agrees = bound.has_value() && !is_primitive(*tv) && *tv == *bound;
        if (!agrees && bound && is_cell(*bound)) {
            const auto ci = as_cell_id(*bound);
            if (ci < cells_.size() && cells_.load_slot(CellSlotId::from_size(ci)) == *tv)
                agrees = true;
        }
        // Issue #4599 follow-up: the mirror direction. A define-bound cell
        // lives on top_'s SymId side, while the string walk's live-top
        // consult (Env::lookup) dereferences it and answers the closure.
        // Deref the SymId side before refusing.
        if (!agrees && bound.has_value() && is_cell(*tv)) {
            const auto ci = as_cell_id(*tv);
            if (ci < cells_.size() && cells_.load_slot(CellSlotId::from_size(ci)) == *bound)
                agrees = true;
        }
        if (!agrees)
            return;
    }
    const auto uid = static_cast<std::uint32_t>(id);
    if (name_res_by_node().size() <= uid)
        name_res_by_node().resize(static_cast<std::size_t>(uid) + 1);
    auto& e = name_res_by_node()[uid];
    if (e.kind == NameResEntry::Kind::PrimCall)
        return;
    e.kind = NameResEntry::Kind::CallNoPrim;
    e.sym = sym;
    // Issue #5838: record macro_gen_tag() + child ids so try_eval_flat_hot
    // and eval_flat_on_call can bypass special-form/macro/prim probes safely.
    e.aux = macro_gen_tag();
    e.top_gen = top_bind_gen_;
    e.cap = env.cap_snapshot().get();
    if (!children.empty() && children.size() <= 8) {
        e.nchild = static_cast<std::uint8_t>(children.size());
        for (std::uint8_t i = 0; i < e.nchild; ++i)
            e.child[i] = children[i];
    } else {
        e.nchild = 0;
    }
}

void Evaluator::remember_short_circuit(aura::ast::NodeId id, aura::ast::SymId sym, bool is_and,
                                       std::span<const aura::ast::NodeId> clauses) {
    // Host only. No env guards: the and/or decision is the name table's,
    // not the env's (the short-circuit block runs before any binding
    // probe today, so a later (define and …) does not change it either).
    // Pool / flat switches clear the whole cache (bind_sym_intern_pool /
    // bind_float_intern_flat), which re-keys the SymId.
    if (aura::serve::g_current_fiber != nullptr || sym == aura::ast::INVALID_SYM)
        return;
    if (clauses.empty() || clauses.size() > 8)
        return;
    const auto uid = static_cast<std::uint32_t>(id);
    if (name_res_by_node().size() <= uid)
        name_res_by_node().resize(static_cast<std::size_t>(uid) + 1);
    auto& e = name_res_by_node()[uid];
    if (e.kind == NameResEntry::Kind::PrimCall)
        return;
    e.kind = NameResEntry::Kind::ShortCircuit;
    e.sym = sym;
    e.aux = is_and ? 1u : 0u;
    e.top_gen = 0;
    e.cap = nullptr;
    e.nchild = static_cast<std::uint8_t>(clauses.size());
    for (std::size_t i = 0; i < clauses.size(); ++i)
        e.child[i] = clauses[i];
}

std::optional<EvalResult> Evaluator::try_eval_flat_hot(aura::ast::FlatAST& flat,
                                                       aura::ast::StringPool& pool,
                                                       aura::ast::NodeId id, const Env& env) {
    if (id >= flat.size())
        return std::nullopt;
    const auto tag = flat.tag(id);
    if (tag == aura::ast::NodeTag::LiteralInt) {
        if (flat.marker(id) == aura::ast::SyntaxMarker::BoolLiteral)
            return EvalResult(make_bool(flat.int_val(id) != 0));
        // Issue #4635 follow-up: a bare `()` literal is void, not fixnum 0.
        if (flat.marker(id) == aura::ast::SyntaxMarker::EmptyList)
            return EvalResult(make_void());
        return EvalResult(make_int_or_promote(flat.int_val(id)));
    }
    if (tag == aura::ast::NodeTag::Variable) {
        // Keywords (':...') stay on the slow intern path. A miss falls
        // through; they are never stored in the name cache.
        if (!env.binding_mirrors_aligned())
            return std::nullopt;
        // Issue #4595: a live-safe EMPTY top_ capture answers through the
        // live top_ consult in Env::lookup, not through the per-node cache
        // (a cached Cell from the letrec #232 frozen registration frame
        // would re-introduce the stale-global split the consult fixes).
        if (const auto& cs = env.cap_snapshot(); cs && cs->live_safe_top)
            return std::nullopt;
        const auto sym = flat.sym_id(id);
        if (sym == aura::ast::INVALID_SYM)
            return std::nullopt;
        // SymIds are pool-local. A call or let frame is bound in the
        // body pool, so an integer compare is the name. top_ keeps
        // bindings from every eval pool; the same id there is a
        // different name (the next snippet's `(garbage 2000)` resolved
        // as `fb`).
        if (env.pool() == &pool && &env != &top_) {
            if (const auto loc = local_symid_fast_5838(env, sym)) {
                if (!is_cell(*loc))
                    return EvalResult(*loc);
                const auto ci = as_cell_id(*loc);
                if (ci < cells_.size() &&
                    !is_void(cells_.load_slot(CellSlotId::from_size(static_cast<std::size_t>(ci)))))
                    return EvalResult(
                        cells_.load_slot(CellSlotId::from_size(static_cast<std::size_t>(ci))));
                return std::nullopt;
            }
        }
        // Issue #4715 AC2: an open overlay must be observed by ordinary
        // Variable reads too - the per-node name cache below would answer the
        // pre-overlay cell. One thread_local load (the fiber test above is the
        // common exit, so this only costs on the host thread).
        if (aura::serve::g_current_fiber != nullptr || env.parent() != nullptr ||
            primitives_detail::t_fiber_cow_overlay_depth != 0)
            return std::nullopt;
        const auto uid = static_cast<std::uint32_t>(id);
        if (uid >= name_res_by_node().size())
            return std::nullopt;
        const auto e = name_res_by_node()[uid];
        if (e.sym != sym || e.top_gen != top_bind_gen_ || e.cap != env.cap_snapshot().get())
            return std::nullopt;
        if (e.kind == NameResEntry::Kind::Prim)
            return EvalResult(make_primitive(e.aux));
        // Issue #4669: do not hand a call frame a cell cached for this
        // node. parent() is null on those frames (see remember_resolved_var),
        // so the guard above does not keep them out. The index belongs to
        // an earlier capture; the freelist reuses it. Locals already
        // returned above. A free var falls through to chain_read_var and
        // reads the cell this call actually bound. top_ still caches.
        if (e.kind == NameResEntry::Kind::Cell) {
            if (&env != &top_)
                return std::nullopt;
            if (e.aux < cells_.size() && !is_void(cells_.load_slot(CellSlotId::from_size(e.aux))))
                return EvalResult(cells_.load_slot(CellSlotId::from_size(e.aux)));
            return std::nullopt;
        }
        types::EvalValue fast_v{};
        if (try_fast_variable_read_sym(&flat, &pool, sym, env, fast_v))
            return EvalResult(fast_v);
        return std::nullopt;
    }
    if (tag != aura::ast::NodeTag::Call)
        return std::nullopt;
    // A clean node that already has a result must not re-run (display).
    if (!(flat.is_dirty(id) || flat.get_cached_value(id) == aura::ast::FlatAST::kNotCached))
        return std::nullopt;
    // Issue #5838 phase 3/4: O(1) direct-mapped TLS closure call-site probe.
    // Runs before tls_fast_i_n_5066 and name_res_by_node() (eval_ctx lookup),
    // with direct O(1) top_cell read and direct O(1) TwMetaSlot5066 index.
    if (aura::serve::g_current_fiber == nullptr && env.parent() == nullptr &&
        primitives_detail::t_fiber_cow_overlay_depth == 0) {
        const auto& cs = tls_call_closure_5838[id & 63u];
        if (cs.flat == &flat && cs.call_id == id && cs.flat_uid == flat.name_res_uid() &&
            cs.flat_gen == flat.generation() &&
            cs.top_gen == top_bind_gen_.load(std::memory_order_relaxed) &&
            cs.cap == env.cap_snapshot().get() && cs.macro_gen == macro_gen_tag() &&
            cs.cells_n == cells_.size() && env.binding_mirrors_aligned() &&
            !local_symid_fast_5838(env, cs.sym)) {
            types::EvalValue fn_val{};
            bool got_fn = false;
            if (cs.is_direct) {
                fn_val = cs.direct_val;
                got_fn = true;
            } else if (cs.top_cell < cells_.size()) {
                const auto cv = cells_.load_slot(CellSlotId::from_size(cs.top_cell));
                if (!is_void(cv) || cell_nil_assigned(cs.top_cell)) {
                    fn_val = cv;
                    got_fn = true;
                }
            }
            if (got_fn && is_closure(fn_val)) {
                const auto cid = as_closure_id(fn_val);
                const auto nargs = static_cast<std::size_t>(cs.nchild - 1);
                if (cs.meta_slot < std::size(tls_tw_meta_5066.slots)) {
                    auto& mslot = tls_tw_meta_5066.slots[cs.meta_slot];
                    if (mslot.ok && mslot.cid == cid && mslot.instance_id == instance_id() &&
                        mslot.epoch == closures_apply_epoch()) {
                        const TwCallMeta& cl_ref = mslot.cl;
                        if (!cl_ref.dotted && cl_ref.flat != nullptr &&
                            cl_ref.body_id != aura::ast::NULL_NODE &&
                            cl_ref.body_id < cl_ref.flat->size() && cl_ref.params.size() == nargs &&
                            cl_ref.linear_state == 0 && !cl_ref.must_deopt_before_next_call &&
                            cl_ref.package_frame == 0 && !aura_host_any_arity_noted() &&
                            !production_eval_flat_commit_readiness_refuse(
                                static_cast<CompilerMetrics*>(compiler_metrics_)) &&
                            (cl_ref.flat != workspace_flat_ ||
                             cl_ref.workspace_epoch == Closure::kNoWorkspaceEpoch ||
                             any_active_mutation_boundary() || eval_current_holds_shared_pin() ||
                             cl_ref.workspace_epoch ==
                                 workspace_mutation_epoch_.load(std::memory_order_acquire))) {
                            const auto body_tag = cl_ref.flat->tag(cl_ref.body_id);
                            const bool tier_ok =
                                mslot.tier_ineligible || body_tag == aura::ast::NodeTag::Variable ||
                                body_tag == aura::ast::NodeTag::LiteralInt ||
                                !(tw_tier_hook_4682_ && tw_tier_ctx_4682_ != nullptr);
                            if (tier_ok) {
                                // Fast 1-arg identity leaf closure: zero stack buffers, zero Env.
                                if (nargs == 1 && body_tag == aura::ast::NodeTag::Variable &&
                                    cl_ref.params[0] == cl_ref.flat->sym_id(cl_ref.body_id)) {
                                    const auto arg_id = cs.child[1];
                                    types::EvalValue av{};
                                    if (!try_fast_call_arg(&flat, &pool, arg_id, env, av)) {
                                        std::optional<EvalResult> hot_arg;
                                        if (flat.tag(arg_id) == aura::ast::NodeTag::Call &&
                                            flat.node_gen_for(arg_id) == flat.generation()) {
                                            HotArgDepthGuard5838 dg;
                                            if (dg.ok)
                                                hot_arg =
                                                    try_eval_flat_hot(flat, pool, arg_id, env);
                                        }
                                        if (hot_arg) {
                                            if (!*hot_arg)
                                                return std::move(*hot_arg);
                                            av = **hot_arg;
                                        } else {
                                            auto ar = eval_flat(flat, pool, arg_id, env);
                                            if (!ar)
                                                return ar;
                                            av = *ar;
                                        }
                                    }
                                    if (is_error(av))
                                        return EvalResult(av);
                                    if (!is_cell(av)) {
                                        if (mslot.ok && mslot.cid == cid &&
                                            mslot.instance_id == instance_id()) {
                                            feedback_enter_call_hot_5838(cid, mslot.cl.name, &av,
                                                                         1u, mslot.fb_cooled_epoch);
                                        }
                                        if (compiler_metrics_)
                                            note_tw_closure_call_5066(
                                                static_cast<CompilerMetrics*>(compiler_metrics_));
                                        note_tw_meta_probe_5066(*this, true);
                                        return EvalResult(av);
                                    }
                                } else if (cl_ref.flat == &flat && cl_ref.pool == &pool &&
                                           flat.node_gen_for(cl_ref.body_id) == flat.generation()) {
                                    ast::NodeId cl_body_id = cl_ref.body_id;
                                    EnvId cl_env_id = cl_ref.env_id;
                                    std::uint64_t cl_bridge_epoch = cl_ref.bridge_epoch;
                                    std::uint64_t cl_lifetime_version = cl_ref.lifetime_version;
                                    std::uint64_t cl_workspace_epoch = cl_ref.workspace_epoch;
                                    std::array<aura::ast::SymId, 8> cl_params;
                                    for (std::size_t pi = 0; pi < nargs; ++pi)
                                        cl_params[pi] = cl_ref.params[pi];
                                    std::array<aura::ast::NodeId, 8> arg_nodes;
                                    for (std::size_t pi = 0; pi < nargs; ++pi)
                                        arg_nodes[pi] = cs.child[pi + 1];
                                    std::array<types::EvalValue, 9> pin_buf;
                                    pin_buf[0] = fn_val;
                                    std::size_t pin_n = 1;
                                    std::optional<TwPinSpan> pin_guard;
                                    auto ensure_pinned = [&]() {
                                        if (!pin_guard)
                                            pin_guard.emplace(TwPinSpan::Live{}, pin_buf.data(),
                                                              &pin_n);
                                    };
                                    for (std::size_t i = 0; i < nargs; ++i) {
                                        types::EvalValue av{};
                                        const auto arg_id = arg_nodes[i];
                                        if (!try_fast_call_arg(&flat, &pool, arg_id, env, av)) {
                                            ensure_pinned();
                                            std::optional<EvalResult> hot_arg;
                                            if (flat.tag(arg_id) == aura::ast::NodeTag::Call &&
                                                flat.node_gen_for(arg_id) == flat.generation()) {
                                                HotArgDepthGuard5838 dg;
                                                if (dg.ok)
                                                    hot_arg =
                                                        try_eval_flat_hot(flat, pool, arg_id, env);
                                            }
                                            if (hot_arg) {
                                                if (!*hot_arg)
                                                    return std::move(*hot_arg);
                                                av = **hot_arg;
                                            } else {
                                                auto ar = eval_flat(flat, pool, arg_id, env);
                                                if (!ar)
                                                    return ar;
                                                av = *ar;
                                            }
                                        }
                                        if (is_error(av))
                                            return EvalResult(av);
                                        pin_buf[i + 1] = av;
                                        pin_n = i + 2;
                                        if (!eval_val_is_immediate_5838(av))
                                            ensure_pinned();
                                    }
                                    if (mslot.ok && mslot.cid == cid &&
                                        mslot.instance_id == instance_id()) {
                                        const auto nnote = std::min(
                                            nargs,
                                            static_cast<std::size_t>(feedback::kMaxUserArgs));
                                        feedback_enter_call_hot_5838(
                                            cid, mslot.cl.name, pin_buf.data() + 1,
                                            static_cast<std::uint32_t>(nnote),
                                            mslot.fb_cooled_epoch);
                                    }
                                    if (compiler_metrics_)
                                        note_tw_closure_call_5066(
                                            static_cast<CompilerMetrics*>(compiler_metrics_));
                                    note_tw_meta_probe_5066(*this, true);
                                    if (body_tag == aura::ast::NodeTag::Variable) {
                                        const auto bsym = flat.sym_id(cl_body_id);
                                        for (std::size_t pi = 0; pi < nargs; ++pi) {
                                            if (cl_params[pi] == bsym) {
                                                if (!is_cell(pin_buf[pi + 1]))
                                                    return EvalResult(pin_buf[pi + 1]);
                                                break;
                                            }
                                        }
                                    } else if (body_tag == aura::ast::NodeTag::LiteralInt) {
                                        const auto bmark = flat.marker(cl_body_id);
                                        if (bmark == aura::ast::SyntaxMarker::BoolLiteral)
                                            return EvalResult(
                                                make_bool(flat.int_val(cl_body_id) != 0));
                                        if (bmark == aura::ast::SyntaxMarker::EmptyList)
                                            return EvalResult(make_void());
                                        return EvalResult(
                                            make_int_or_promote(flat.int_val(cl_body_id)));
                                    }
                                    static constexpr std::size_t kHotMaxDepth = 512;
                                    std::size_t& c_depth =
                                        aura::serve::aura_eval_c_stack_depth_slot();
                                    if (c_depth < kHotMaxDepth) {
                                        Closure cl_view;
                                        cl_view.flat = &flat;
                                        cl_view.pool = &pool;
                                        cl_view.body_id = cl_body_id;
                                        cl_view.env_id = cl_env_id;
                                        cl_view.bridge_epoch = cl_bridge_epoch;
                                        cl_view.lifetime_version = cl_lifetime_version;
                                        cl_view.workspace_epoch = cl_workspace_epoch;
                                        CallEnvLease5838 lease;
                                        if (lease.env != nullptr &&
                                            try_init_delegated_call_env(cl_view, *lease.env)) {
                                            lease.env->bind_params_symid_deferred(
                                                std::span<const aura::ast::SymId>(cl_params.data(),
                                                                                  nargs),
                                                std::span<const types::EvalValue>(
                                                    pin_buf.data() + 1, nargs));
                                            ensure_pinned();
                                            ++c_depth;
                                            struct HotDepthPop {
                                                std::size_t& d;
                                                ~HotDepthPop() { --d; }
                                            } depth_pop{c_depth};
                                            if (auto body_hot = try_eval_flat_hot(
                                                    flat, pool, cl_body_id, *lease.env))
                                                return body_hot;
                                            try {
                                                return eval_flat_body(flat, pool, cl_body_id,
                                                                      *lease.env);
                                            } catch (const env_frame_arena::Exhausted& ex) {
                                                return EvalResult(std::unexpected(
                                                    Diagnostic{ErrorKind::OutOfMemory,
                                                               std::string(ex.what())}));
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    // #5066: CLI integer calls, including ones inside a fiber body. Scheduler
    // fibers stay on the lookup below (g_current_fiber != nullptr).
    if (aura::serve::g_current_fiber == nullptr && !env.is_shared_top_env()) {
        for (int i = 0; i < tls_fast_i_n_5066; ++i) {
            FastISite& site = tls_fast_i_5066[i];
            if (site.flat != &flat || site.node != id || site.flat_gen != flat.generation())
                continue;
            if (auto v = eval_fast_site_5066(top_bind_gen_,
                                             g_cell_store_gen_5066.load(std::memory_order_acquire),
                                             flat, pool, env, site, 0))
                return EvalResult(*v);
            break;
        }
    }
    if (env.parent() != nullptr)
        return std::nullopt;
    if (!env.binding_mirrors_aligned())
        return std::nullopt;
    NameResEntry e{};
    if (aura::serve::g_current_fiber != nullptr) {
        // Issue #5740: fiber-safe hot PrimCall dispatch via thread-local
        // tls_prim_call_5066 (avoids eval_flat_body + std::vector<EvalValue>
        // mallocs inside multi-fiber loops while keeping host-only NameResEntry
        // untouched).
        const auto tg = top_bind_gen_.load(std::memory_order_relaxed);
        const auto fg = flat.generation();
        const auto fuid = flat.name_res_uid();
        const void* cap = env.cap_snapshot().get();
        bool found_fiber_prim = false;
        for (std::size_t idx = 0; idx < 16; ++idx) {
            const auto& s = tls_prim_call_5066[idx];
            if (s.flat == &flat && s.flat_uid == fuid && s.node == id && s.cap == cap &&
                s.top_gen == tg && s.flat_gen == fg && s.nchild > 0 && s.nchild <= 8 &&
                s.slot < primitives_.slot_count()) {
                e.kind = NameResEntry::Kind::PrimCall;
                e.aux = s.slot;
                e.sym = s.sym;
                e.nchild = s.nchild;
                e.child = s.child;
                found_fiber_prim = true;
                break;
            }
        }
        if (!found_fiber_prim)
            return std::nullopt;
    } else {
        const auto uid = static_cast<std::uint32_t>(id);
        const auto& nrb = name_res_by_node();
        if (uid >= nrb.size())
            return std::nullopt;
        e = nrb[uid];
        if (e.nchild == 0 || e.nchild > 8)
            return std::nullopt;
        if (e.top_gen != top_bind_gen_ || e.cap != env.cap_snapshot().get())
            return std::nullopt;
    }
    if (e.kind == NameResEntry::Kind::CallNoPrim) {
        // Issue #5838 phase 3/4: direct closure & PURE aura_ext dispatch from
        // the cached CallNoPrim descriptor, bypassing eval_flat_body,
        // eval_flat_prepare_visit, special-form/macro probes, and Env mallocs.
        if (e.aux != macro_gen_tag())
            return std::nullopt;
        const auto nchild = e.nchild;
        const auto sym = e.sym;
        std::array<aura::ast::NodeId, 8> children{};
        for (std::uint8_t i = 0; i < nchild; ++i) {
            children[i] = e.child[i];
            if (children[i] >= flat.size())
                return std::nullopt;
        }
        if (flat.tag(children[0]) != aura::ast::NodeTag::Variable ||
            flat.sym_id(children[0]) != sym)
            return std::nullopt;
        if (local_symid_fast_5838(env, sym))
            return std::nullopt;
        // Direct top-cell/top-value lookup (local shadow already ruled out above).
        types::EvalValue fn_val{};
        bool got_fn = false;
        bool fn_is_direct = false;
        std::uint32_t fn_top_cell = 0;
        if (primitives_detail::t_fiber_cow_overlay_depth == 0) {
            const void* cap = env.cap_snapshot().get();
            const auto tg = top_bind_gen_.load(std::memory_order_relaxed);
            const auto bn = top_env().bindings_symid().size();
            const auto cn = cells_.size();
            const auto fg = flat.generation();
            const auto fuid = flat.name_res_uid();
            for (std::size_t i = 0; i < 16; ++i) {
                const auto& s = tls_top_cell_var_5066[i];
                if (s.flat == &flat && s.flat_uid == fuid && s.sym == sym && s.cap == cap &&
                    s.top_gen == tg && s.bind_n == bn && s.cells_n == cn && s.flat_gen == fg) {
                    if (s.is_direct) {
                        fn_val = s.direct_val;
                        fn_is_direct = true;
                        got_fn = true;
                    } else if (s.cell < cells_.size()) {
                        const auto cv = cells_.load_slot(CellSlotId::from_size(s.cell));
                        if (!is_void(cv) || cell_nil_assigned(s.cell)) {
                            fn_val = cv;
                            fn_top_cell = static_cast<std::uint32_t>(s.cell);
                            got_fn = true;
                        }
                    }
                    break;
                }
            }
        }
        if (!got_fn || !is_closure(fn_val))
            return std::nullopt;
        const auto cid = as_closure_id(fn_val);
        const auto nargs = static_cast<std::size_t>(nchild - 1);
        // Subcase A: PURE aura_ext direct call (no eval_flat_body, no std::vector).
        if (types::is_ffi_closure_id(cid)) {
            if (auto ext = ext_inline_callee(cid); ext && ext->nargs == nargs && nargs <= 4) {
                std::array<types::EvalValue, 5> pin_buf{};
                pin_buf[0] = fn_val;
                std::size_t pin_n = 1;
                std::optional<TwPinSpan> pin_guard;
                auto ensure_pinned = [&]() {
                    if (!pin_guard)
                        pin_guard.emplace(TwPinSpan::Live{}, pin_buf.data(), &pin_n);
                };
                std::array<std::int64_t, 4> words{};
                for (std::size_t i = 0; i < nargs; ++i) {
                    types::EvalValue av{};
                    const auto arg_id = children[i + 1];
                    if (!try_fast_call_arg(&flat, &pool, arg_id, env, av)) {
                        ensure_pinned();
                        std::optional<EvalResult> hot_arg;
                        if (flat.tag(arg_id) == aura::ast::NodeTag::Call &&
                            flat.node_gen_for(arg_id) == flat.generation()) {
                            HotArgDepthGuard5838 depth_guard;
                            if (depth_guard.ok)
                                hot_arg = try_eval_flat_hot(flat, pool, arg_id, env);
                        }
                        if (hot_arg) {
                            if (!*hot_arg)
                                return std::move(*hot_arg);
                            av = **hot_arg;
                        } else {
                            auto ar = eval_flat(flat, pool, arg_id, env);
                            if (!ar)
                                return ar;
                            av = *ar;
                        }
                    }
                    // Issue #5903: propagate before the inline C call.
                    if (is_error(av) && !is_string(av))
                        return EvalResult(av);
                    pin_buf[i + 1] = av;
                    pin_n = i + 2;
                    if (!eval_val_is_immediate_5838(av))
                        ensure_pinned();
                    words[i] = av.val;
                }
                std::int64_t raw = 0;
                std::array<char, 8> err{};
                if (aura_ext_invoke(ext->fn, words.data(), nargs, 0, &raw, err.data(),
                                    err.size()) == 0) {
                    if (auto* cm = static_cast<CompilerMetrics*>(compiler_metrics_))
                        cm->closure_ffi_calls.fetch_add(1, std::memory_order_relaxed);
                    return EvalResult(EvalValue{raw});
                }
            }
            return std::nullopt;
        }
        // Subcase B: tree-walker user closure from TLS TwCallMeta cache.
        auto* mslot = tw_meta_lookup_5066(instance_id(), cid, closures_apply_epoch());
        if (mslot == nullptr)
            return std::nullopt;
        const TwCallMeta& cl_ref = mslot->cl;
        if (cl_ref.dotted || cl_ref.flat == nullptr || cl_ref.body_id == aura::ast::NULL_NODE ||
            cl_ref.body_id >= cl_ref.flat->size() || cl_ref.params.size() != nargs ||
            cl_ref.linear_state != 0 || cl_ref.must_deopt_before_next_call ||
            cl_ref.package_frame != 0 || aura_host_any_arity_noted() ||
            production_eval_flat_commit_readiness_refuse(
                static_cast<CompilerMetrics*>(compiler_metrics_)))
            return std::nullopt;
        const auto cl_body_tag_check = cl_ref.flat->tag(cl_ref.body_id);
        if ((tw_tier_hook_4682_ && tw_tier_ctx_4682_ != nullptr) && !mslot->tier_ineligible &&
            cl_body_tag_check != aura::ast::NodeTag::Variable &&
            cl_body_tag_check != aura::ast::NodeTag::LiteralInt)
            return std::nullopt;
        if (cl_ref.flat == workspace_flat_ &&
            cl_ref.workspace_epoch != Closure::kNoWorkspaceEpoch &&
            !any_active_mutation_boundary() && !eval_current_holds_shared_pin() &&
            cl_ref.workspace_epoch != workspace_mutation_epoch_.load(std::memory_order_acquire))
            return std::nullopt;
        // Populate O(1) direct-mapped CallClosureSite5838 slot for future calls.
        {
            const std::size_t mslot_idx =
                static_cast<std::size_t>(mslot - &tls_tw_meta_5066.slots[0]);
            if (mslot_idx < std::size(tls_tw_meta_5066.slots)) {
                auto& dslot = tls_call_closure_5838[id & 63u];
                dslot.flat = &flat;
                dslot.flat_uid = flat.name_res_uid();
                dslot.call_id = id;
                dslot.sym = sym;
                dslot.cap = env.cap_snapshot().get();
                dslot.top_gen = top_bind_gen_.load(std::memory_order_relaxed);
                dslot.cells_n = cells_.size();
                dslot.flat_gen = flat.generation();
                dslot.macro_gen = macro_gen_tag();
                dslot.top_cell = fn_top_cell;
                dslot.is_direct = fn_is_direct;
                dslot.direct_val = fn_val;
                dslot.nchild = nchild;
                dslot.meta_slot = static_cast<std::uint8_t>(mslot_idx);
                dslot.child = children;
            }
        }
        // Copy only lightweight scalar fields + inline param SymIds before
        // evaluating arguments (nested calls may evict TLS slots; no std::string
        // or std::vector copy!).
        ast::FlatAST* const cl_flat = cl_ref.flat;
        ast::StringPool* const cl_pool = cl_ref.pool;
        const ast::NodeId cl_body_id = cl_ref.body_id;
        const EnvId cl_env_id = cl_ref.env_id;
        const std::uint64_t cl_bridge_epoch = cl_ref.bridge_epoch;
        const std::uint64_t cl_lifetime_version = cl_ref.lifetime_version;
        const std::uint64_t cl_workspace_epoch = cl_ref.workspace_epoch;
        std::array<aura::ast::SymId, 8> cl_params{};
        for (std::size_t pi = 0; pi < nargs; ++pi)
            cl_params[pi] = cl_ref.params[pi];
        // Evaluate arguments (leaf fast path -> nested try_eval_flat_hot -> eval_flat).
        std::array<types::EvalValue, 9> pin_buf{};
        pin_buf[0] = fn_val;
        std::size_t pin_n = 1;
        std::optional<TwPinSpan> pin_guard;
        auto ensure_pinned = [&]() {
            if (!pin_guard)
                pin_guard.emplace(TwPinSpan::Live{}, pin_buf.data(), &pin_n);
        };
        for (std::size_t i = 0; i < nargs; ++i) {
            types::EvalValue av{};
            const auto arg_id = children[i + 1];
            if (!try_fast_call_arg(&flat, &pool, arg_id, env, av)) {
                ensure_pinned();
                std::optional<EvalResult> hot_arg;
                if (flat.tag(arg_id) == aura::ast::NodeTag::Call &&
                    flat.node_gen_for(arg_id) == flat.generation())
                    hot_arg = try_eval_flat_hot(flat, pool, arg_id, env);
                if (hot_arg) {
                    if (!*hot_arg)
                        return std::move(*hot_arg);
                    av = **hot_arg;
                } else {
                    auto ar = eval_flat(flat, pool, arg_id, env);
                    if (!ar)
                        return ar;
                    av = *ar;
                }
            }
            if (is_error(av))
                return EvalResult(av);
            pin_buf[i + 1] = av;
            pin_n = i + 2;
            if (!eval_val_is_immediate_5838(av))
                ensure_pinned();
        }
        if (mslot->ok && mslot->cid == cid && mslot->instance_id == instance_id()) {
            const auto nnote = std::min(nargs, static_cast<std::size_t>(feedback::kMaxUserArgs));
            feedback_enter_call_hot_5838(cid, mslot->cl.name, pin_buf.data() + 1,
                                         static_cast<std::uint32_t>(nnote), mslot->fb_cooled_epoch);
        }
        if (compiler_metrics_)
            note_tw_closure_call_5066(static_cast<CompilerMetrics*>(compiler_metrics_));
        note_tw_meta_probe_5066(*this, true);
        // Leaf-bodied closure: zero Env, zero eval_flat_body.
        const auto body_tag = cl_flat->tag(cl_body_id);
        if (body_tag == aura::ast::NodeTag::Variable) {
            const auto bsym = cl_flat->sym_id(cl_body_id);
            for (std::size_t pi = 0; pi < nargs; ++pi) {
                if (cl_params[pi] == bsym) {
                    if (!is_cell(pin_buf[pi + 1]))
                        return EvalResult(pin_buf[pi + 1]);
                    break;
                }
            }
        } else if (body_tag == aura::ast::NodeTag::LiteralInt) {
            const auto bmark = cl_flat->marker(cl_body_id);
            if (bmark == aura::ast::SyntaxMarker::BoolLiteral)
                return EvalResult(make_bool(cl_flat->int_val(cl_body_id) != 0));
            if (bmark == aura::ast::SyntaxMarker::EmptyList)
                return EvalResult(make_void());
            return EvalResult(make_int_or_promote(cl_flat->int_val(cl_body_id)));
        }
        // Non-leaf same-flat, same-pool closure: pooled lazy-mirror call frame
        // + direct try_eval_flat_hot body entry (falls through to eval_flat_body).
        if (cl_flat == &flat && cl_pool == &pool &&
            flat.node_gen_for(cl_body_id) == flat.generation()) {
            static constexpr std::size_t kHotMaxDepth = 512;
            std::size_t& c_depth = aura::serve::aura_eval_c_stack_depth_slot();
            if (c_depth >= kHotMaxDepth)
                return std::nullopt;
            Closure cl_view;
            cl_view.flat = cl_flat;
            cl_view.pool = cl_pool;
            cl_view.body_id = cl_body_id;
            cl_view.env_id = cl_env_id;
            cl_view.bridge_epoch = cl_bridge_epoch;
            cl_view.lifetime_version = cl_lifetime_version;
            cl_view.workspace_epoch = cl_workspace_epoch;
            CallEnvLease5838 lease;
            if (lease.env != nullptr && try_init_delegated_call_env(cl_view, *lease.env)) {
                lease.env->bind_params_symid_deferred(
                    std::span<const aura::ast::SymId>(cl_params.data(), nargs),
                    std::span<const types::EvalValue>(pin_buf.data() + 1, nargs));
                ensure_pinned();
                ++c_depth;
                struct HotDepthPop {
                    std::size_t& d;
                    ~HotDepthPop() { --d; }
                } depth_pop{c_depth};
                if (auto body_hot = try_eval_flat_hot(flat, pool, cl_body_id, *lease.env))
                    return body_hot;
                try {
                    return eval_flat_body(flat, pool, cl_body_id, *lease.env);
                } catch (const env_frame_arena::Exhausted& ex) {
                    return EvalResult(std::unexpected(
                        Diagnostic{ErrorKind::OutOfMemory, std::string(ex.what())}));
                }
            }
        }
        return std::nullopt;
    }
    if (e.kind != NameResEntry::Kind::PrimCall)
        return std::nullopt;
    if (e.aux >= primitives_.slot_count())
        return std::nullopt;
    for (std::uint8_t i = 0; i < e.nchild; ++i) {
        if (e.child[i] >= flat.size())
            return std::nullopt;
    }
    if (flat.tag(e.child[0]) != aura::ast::NodeTag::Variable || flat.sym_id(e.child[0]) != e.sym)
        return std::nullopt;
    if (local_symid_fast_5838(env, e.sym))
        return std::nullopt;
    const std::string& cname = primitives_.name_for_slot(e.aux);
    const std::uint32_t pflags = primitives_.effect_word_fast(e.aux);
    // Issue #4599 follow-up: remember_prim_call never stores if/and/or
    // (the eager path must not run them), so the per-visit name compares
    // here were dead weight on every cached primitive call.
    // Issue #4599 follow-up: no PrimFn copy (SBO clone + destroy) per call.
    const PrimFn* pfn = primitives_.slot_ptr_fast(e.aux);
    if (pfn == nullptr)
        return std::nullopt;
    const auto nargs = static_cast<std::size_t>(e.nchild - 1);
    std::array<types::EvalValue, 8> buf{};
    // Issue #4611 / #5838: pin lazily — immediate leaf arguments (fixnums,
    // bools, void) require no GC rooting, while any non-leaf eval or heap ref
    // engages TwPinSpan immediately before a potential GC safepoint.
    std::size_t buf_n = 0;
    std::optional<TwPinSpan> pin;
    auto ensure_buf_pinned = [&]() {
        if (!pin)
            pin.emplace(TwPinSpan::Live{}, buf.data(), &buf_n);
    };
    const bool is_err_q = (pflags & Primitives::kPrimHotErrorQ) != 0;
    const bool is_disp = (pflags & Primitives::kPrimHotDisplay) != 0;
    for (std::size_t i = 0; i < nargs; ++i) {
        types::EvalValue av{};
        const auto arg_id = e.child[i + 1];
        if (!try_fast_call_arg(&flat, &pool, arg_id, env, av)) {
            ensure_buf_pinned();
            std::optional<EvalResult> hot_arg;
            if (flat.tag(arg_id) == aura::ast::NodeTag::Call &&
                flat.node_gen_for(arg_id) == flat.generation()) {
                HotArgDepthGuard5838 depth_guard;
                if (depth_guard.ok)
                    hot_arg = try_eval_flat_hot(flat, pool, arg_id, env);
            }
            if (hot_arg) {
                if (!*hot_arg)
                    return std::move(*hot_arg);
                av = **hot_arg;
            } else {
                auto ar = eval_flat(flat, pool, arg_id, env);
                if (!ar)
                    return ar;
                av = *ar;
            }
        }
        // Issue #4596 / #4456: error? observes; display escapes only in try.
        if (is_error(av) && !is_string(av) && !is_err_q && (!is_disp || try_body_depth_ctx() > 0))
            return EvalResult(av);
        buf[i] = av;
        // Publish the freshly rooted argument before the next argument
        // can trigger a reclaim.
        buf_n = i + 1;
        if (!eval_val_is_immediate_5838(av))
            ensure_buf_pinned();
    }
    // Issue #4524: the named-let step `(+ i 1)` is the armed node. Integer
    // arithmetic still goes through the prim (overflow promotes).
    if (nargs == 2 && (pflags & Primitives::kPrimHotFloatArith) != 0 &&
        g_float_local_arm.matches(id)) {
        const types::EvalValue& x = buf[0];
        const types::EvalValue& y = buf[1];
        const bool xi = is_int(x);
        const bool yi = is_int(y);
        const bool xf = !xi && is_float(x);
        const bool yf = !yi && is_float(y);
        if ((xi || xf) && (yi || yf) && (xf || yf)) {
            const double dx = xf ? as_float(x) : static_cast<double>(as_int(x));
            const double dy = yf ? as_float(y) : static_cast<double>(as_int(y));
            double r = 0.0;
            if (cname[0] == '+') {
                r = 0.0 + dx;
                r = r + dy;
            } else if (cname[0] == '*') {
                r = 1.0 * dx;
                r = r * dy;
            } else {
                r = dx - dy;
            }
            return EvalResult(
                invoke_prim_with_telemetry_at(cname, e.aux, [&]() { return make_float(r); }));
        }
    }
    // Issue #4690: closure-form while on the cached prim path.
    // Issue #5190: the remembered prim call skips the slow path's operand
    // push. The second hash-set! in a loop would otherwise still demand Mutate.
    const bool track_hash =
        (pflags & Primitives::kPrimHotHashMut) != 0 && nargs > 0 && is_hash(buf[0]);
    if (track_hash)
        aura_hash_mutate_operand_push(buf[0].val);
    struct HashOperandPop {
        bool on;
        ~HashOperandPop() {
            if (on)
                aura_hash_mutate_operand_pop();
        }
    } hash_operand_pop{track_hash};
    // Issue #5195: the remembered prim call needs the vector operand too —
    // the second vector-set! of a loop runs here, not on the slow path.
    const bool track_vec =
        (pflags & Primitives::kPrimHotVecMut) != 0 && nargs > 0 && is_vector(buf[0]);
    if (track_vec)
        aura_vector_mutate_operand_push(
            vector_is_workspace_reachable(static_cast<std::size_t>(as_vector_idx(buf[0]))) ? 0 : 1);
    struct VectorOperandPop {
        bool on;
        ~VectorOperandPop() {
            if (on)
                aura_vector_mutate_operand_pop();
        }
    } vector_operand_pop{track_vec};
    return finish_prim_call(cname, invoke_prim_with_telemetry_at(cname, e.aux, [&]() {
                                return (*pfn)(std::span<const types::EvalValue>(buf.data(), nargs));
                            }));
}

EvalResult Evaluator::eval_flat(aura::ast::FlatAST& flat, aura::ast::StringPool& pool,
                                aura::ast::NodeId id, const Env& env, bool allow_file_diag_arm) {
    static constexpr std::size_t MAX_C_STACK_DEPTH = 512;
    std::size_t& c_stack_depth = aura::serve::aura_eval_c_stack_depth_slot();
    // Issue #5838 phase 4: nested sub-expressions on the active flat & pool
    // attempt try_eval_flat_hot BEFORE constructing eval_flat_body's TCO/root
    // guards and running eval_flat_prepare_visit.
    if (c_stack_depth > 0 && c_stack_depth < MAX_C_STACK_DEPTH && tls_fast_flat_5066 == &flat &&
        current_pool_.load(std::memory_order_relaxed) == &pool &&
        (!allow_file_diag_arm || !require_failure_is_diagnostic_ ||
         file_diag_root_flat() != nullptr) &&
        !aura::perf_obs::alloc_sampling_enabled() && id < flat.size() &&
        flat.node_gen_for(id) == flat.generation()) {
        ++c_stack_depth;
        struct NestedHotDepthPop {
            std::size_t& d;
            ~NestedHotDepthPop() { --d; }
        } nested_pop{c_stack_depth};
        if (auto hot = try_eval_flat_hot(flat, pool, id, env))
            return std::move(*hot);
    }
    struct FastFlatScope5066 {
        const aura::ast::FlatAST* prev;
        explicit FastFlatScope5066(const aura::ast::FlatAST* f)
            : prev(tls_fast_flat_5066) {
            tls_fast_flat_5066 = f;
        }
        ~FastFlatScope5066() { tls_fast_flat_5066 = prev; }
        FastFlatScope5066(const FastFlatScope5066&) = delete;
        FastFlatScope5066& operator=(const FastFlatScope5066&) = delete;
    } fast_flat_scope_5066{&flat};
    aura::perf_obs::AllocSiteTrampolineGuard alloc_site_guard_5720;
    if (c_stack_depth == 0) {
        tls_fast_i_clear_5066();
        tls_call_closure_clear_5838();
        // Closure ids and the apply epoch restart per CompilerService. A
        // thread-local meta hit would run another service's body.
        // Issue #5532: clear every slot. The hit/lookup burst stays — the
        // caller flushes it after this eval returns.
        for (auto& s : tls_tw_meta_5066.slots) {
            s.ok = false;
            s.tier_ineligible = false;
            s.fb_cooled_epoch = 0;
        }
    }
    // Issue #4745 follow-up: the #4599 per-node memo is keyed by NodeId and
    // scoped to one flat. A workspace/rebuilt flat can keep the same address
    // (and even the same pool) while its slots are recycled for different
    // nodes, so the flat/pool pointer check in bind_float_intern_flat cannot
    // see the rebuild. Never let the memo cross a top-level eval boundary:
    // node ids are only meaningful inside the eval that produced them.
    if (c_stack_depth == 0)
        clear_name_res_cache();
    if (c_stack_depth >= MAX_C_STACK_DEPTH) {
        const auto fid = aura::serve::g_current_fiber ? aura::serve::g_current_fiber->id()
                                                      : static_cast<std::uint64_t>(0);
        return std::unexpected(Diagnostic{
            ErrorKind::InternalError,
            std::format("recursion depth exceeded (>{}) fiber={}", MAX_C_STACK_DEPTH, fid)});
    }
    ++c_stack_depth;
    struct DepthGuard : ::aura::core::NoCopy {
        std::size_t& d;
        ~DepthGuard() {
            // #5066: publish batched closure-call counters before the
            // outermost eval returns, so a join sees the full totals.
            if (d == 1)
                flush_tw_meter_5066();
            --d;
        }
    } guard{{}, c_stack_depth};
    // Issue #4465: arm only the outermost eval. Nested module eval keeps
    // its error value so load_module_file still fail-closes (#2570).
    // Issue #4717: per-body (fiber Context) — two bodies each arm their own
    // outermost file-diag root instead of clobbering one shared slot.
    // Issue #4823: closure bodies pass allow_file_diag_arm=false so an
    // uncaught error keeps its Error value (symbol/hash cause) and can be
    // bound by the caller's try/catch instead of being stringified into a
    // located TypeError diagnostic.
    // #5064: a fiber body has no file-mode root of its own. Arming one on
    // the first nested eval stringifies a primitive error into
    // "file:line:col: type error: ..." before the body's try/catch can
    // bind the cause. The host file's outermost eval still arms.
    // Issue #5140: the bench face evaluates its whole script on one fiber
    // body; that body IS the top-level program, so it may arm the root when
    // the host marked it (file_diag_in_fiber_body). Spawned nested bodies
    // keep #5064's rule (no root of their own).
    const bool arm_file_diag = allow_file_diag_arm && require_failure_is_diagnostic_ &&
                               file_diag_root_flat() == nullptr &&
                               (aura_fiber_body_active() == 0 || file_diag_in_fiber_body());
    if (arm_file_diag) {
        set_file_diag_root_flat(&flat);
        set_file_diag_root_id(id);
        set_file_resume_form({});
    }
    struct FileDiagGuard : ::aura::core::NoCopy {
        Evaluator* ev;
        bool armed;
        ~FileDiagGuard() {
            if (!armed)
                return;
            ev->set_file_diag_root_flat(nullptr);
            ev->set_file_diag_root_id(ast::NULL_NODE);
        }
    } file_diag_guard{{}, this, arm_file_diag};
    EvalResult result;
    try {
        result = eval_flat_body(flat, pool, id, env);
    } catch (const env_frame_arena::Exhausted& e) {
        // Issue #5057: the EnvFrame arena is full and no slot can be
        // reclaimed. #4790 aborted the process here; that left a program with
        // a large live capture-frame set (a list of >1M closures) no way to
        // react. Surface it as an ordinary evaluation diagnostic instead:
        // the enclosing (try ... (catch (e) ...)) binds its message, and a
        // top-level program prints it and exits non-zero without SIGABRT.
        // The allocation site still refuses to hand out NULL_ENV_ID, so no
        // caller builds a captureless closure (#4787).
        return std::unexpected(Diagnostic{ErrorKind::OutOfMemory, std::string(e.what())});
    }
    if (arm_file_diag && result && is_error(*result) && !is_string(*result))
        return file_mode_escaped_primitive(*this, *result, flat, id);
    return result;
}

Evaluator::FlatStep Evaluator::eval_flat_on_linear_move(EvalFlatCursor& cur,
                                                        const aura::ast::NodeView& v,
                                                        const Env& eval_env) {
    auto& f = cur.f;
    auto& p = cur.p;
    auto& current_env = cur.current_env;
    auto& current_id = cur.current_id;
    auto& tail_env = cur.tail_env;
    auto& tco_pinned = cur.tco_pinned;
    auto& tco = cur.tco;
    // Issue #1539: after reading the value, mark the source
    // binding as Moved so linear_post_mutate_enforce can
    // intercept subsequent use-after-move.
    if (v.children.empty())
        return FlatStep::ret(EvalResult(make_void()));
    const auto inner = v.child(0);
    auto result = eval_flat(*f, *p, inner, eval_env);
    if (!result) [[unlikely]]
        return FlatStep::ret(result);
    if (inner != aura::ast::NULL_NODE && inner < f->size() &&
        f->get_core(inner).tag == aura::ast::NodeTag::Variable) {
        (void)mark_linear_binding_moved(const_cast<Env&>(eval_env), f->get(inner).sym_id);
    }
    return FlatStep::ret(result);

    return FlatStep::fall();
}

Evaluator::FlatStep Evaluator::eval_flat_on_macrodef(EvalFlatCursor& cur,
                                                     const aura::ast::NodeView& v,
                                                     const Env& eval_env) {
    auto& f = cur.f;
    auto& p = cur.p;
    auto& current_env = cur.current_env;
    auto& current_id = cur.current_id;
    auto& tail_env = cur.tail_env;
    auto& tco_pinned = cur.tco_pinned;
    auto& tco = cur.tco;
    // Issue #4350-family: own the name bytes (the registration
    // path interns into the pool).
    std::string name(p->resolve(v.sym_id));
    std::vector<std::string> param_names;
    for (auto pn : v.params)
        param_names.push_back(std::string(p->resolve(pn)));
    auto body_id = v.children.empty() ? aura::ast::NULL_NODE : v.child(0);
    if (body_id == aura::ast::NULL_NODE)
        return FlatStep::ret(EvalResult(make_void()));

    // ── Warn: unused macro parameters ──────────────────────────
    // Scan the body for variable references and compare with params.
    {
        // Collect all variable names referenced in the macro body
        std::unordered_set<std::string> used_vars;
        auto collect_vars = [&](this const auto& self, aura::ast::NodeId nid) -> void {
            if (nid == aura::ast::NULL_NODE || nid >= f->size())
                return;
            auto nv = f->get_core(nid);
            if (nv.tag == aura::ast::NodeTag::Variable && nv.sym_id != aura::ast::INVALID_SYM) {
                used_vars.insert(std::string(p->resolve(nv.sym_id)));
            }
            for (auto c : nv.children)
                self(c);
        };
        collect_vars(body_id);

        int used_count = 0;
        for (auto& pn : param_names) {
            if (used_vars.count(pn) == 0) {
                std::println(std::cerr, "warning: macro '{}': parameter '{}' never used",
                             std::string(name), pn);
            } else {
                ++used_count;
            }
        }
        if (used_count == 0) {
            std::println(std::cerr, "warning: macro '{}': body does not reference any parameter",
                         std::string(name));
        }
    }

    // Store macro definition with proper dotted flag
    // Issue #120: dotted is bit 0, hygienic is bit 1 of
    // int_val_ (encoded by add_macrodef in parser_impl.cpp).
    bool is_dotted = (v.int_value & 1) != 0;
    bool is_hygienic = (v.int_value & 2) != 0;
    // Issue #230 #2: bit 2 of int_val_ flags the
    // `define-hygienic-macro*` (preserved-params) variant.
    bool is_preserved = (v.int_value & 4) != 0;
    // Issue #4859: a macro is a GLOBAL registry entry — it
    // outlives the eval call that registered it — so it keeps
    // the (eval ...) program that owns f / p alive.
    bool stdlib_owned = stdlib_module_load_depth_ > 0;
    if (!stdlib_owned) {
        // Issue #5766: a std defmacro the CLI inlined (consumed once).
        const auto hit = std::ranges::find(inlined_stdlib_macros_, name);
        if (hit != inlined_stdlib_macros_.end()) {
            stdlib_owned = true;
            inlined_stdlib_macros_.erase(hit);
        }
    }
    macros_epoch_4894_.fetch_add(1, std::memory_order_acq_rel); // Issue #4894
    macros_[std::string(name)] =
        MacroDef{std::move(param_names),        is_dotted, is_hygienic, is_preserved, f, p, body_id,
                 eval_program_for_pool(p),
                 /*stdlib_module=*/stdlib_owned};
    bump_macro_gen();
    note_macro_def_4901(std::string(name)); // Issue #4901
    macros_epoch_4894_.fetch_add(1, std::memory_order_acq_rel);
    return FlatStep::ret(EvalResult(make_void()));

    return FlatStep::fall();
}

Evaluator::FlatStep Evaluator::eval_flat_on_typeannotation(EvalFlatCursor& cur,
                                                           const aura::ast::NodeView& v,
                                                           const Env& eval_env) {
    auto& f = cur.f;
    auto& p = cur.p;
    auto& current_env = cur.current_env;
    auto& current_id = cur.current_id;
    auto& tail_env = cur.tail_env;
    auto& tco_pinned = cur.tco_pinned;
    auto& tco = cur.tco;
    if (v.children.empty())
        return FlatStep::ret(EvalResult(make_void()));
    auto annot_id = current_id;
    auto child_result = eval_flat(*f, *p, v.child(0), eval_env);
    if (!child_result)
        return FlatStep::ret(child_result);
    // 3-arg form (: name Type val): bind the result in eval_env
    if (v.int_value != 0) {
        auto var_name = p->resolve(static_cast<aura::ast::SymId>(v.int_value));
        if (!var_name.empty()) {
            auto& me = const_cast<Env&>(eval_env);

            auto ci = alloc_cell(*child_result);
            if (types::is_void(*child_result))
                note_cell_nil_assigned(ci); // Issue #4789
            me.bind(std::string(var_name), make_cell(ci));
        }
    }
    // Runtime type check: compare value type against annotation
    if (type_registry_ && annot_id < f->size()) {
        auto expected_type_id = f->type_id(annot_id);
        if (expected_type_id != 0) {
            auto& treg = *static_cast<aura::core::TypeRegistry*>(type_registry_);
            auto expected_tag = treg.tag_of(aura::core::TypeId{expected_type_id, 1});
            auto actual_tag = runtime_type_tag(*child_result);
            if (actual_tag != expected_tag && actual_tag != aura::core::TypeTag::DYNAMIC) {
                auto& val = *child_result;
                // Attempt coercion at runtime
                bool coerced = coerce_value(val, actual_tag, expected_tag, string_heap_);
                if (!coerced) {
                    std::string expected_name(
                        treg.format_type(aura::core::TypeId{expected_type_id, 1}));
                    std::string actual_name = type_tag_name(actual_tag);
                    std::println(std::cerr, "type warning: expected {}, got {}\n", expected_name,
                                 actual_name);
                }
            }
        }
    }
    return FlatStep::ret(child_result);

    return FlatStep::fall();
}

Evaluator::FlatStep Evaluator::eval_flat_on_quote(EvalFlatCursor& cur, const aura::ast::NodeView& v,
                                                  const Env& eval_env) {
    auto& f = cur.f;
    auto& p = cur.p;
    auto& current_env = cur.current_env;
    auto& current_id = cur.current_id;
    auto& tail_env = cur.tail_env;
    auto& tco_pinned = cur.tco_pinned;
    auto& tco = cur.tco;
    if (v.children.empty())
        return FlatStep::ret(EvalResult(make_void()));
    // Issue #1137: quoted empty list is often LiteralInt(0) in the AST
    // (parser uses 0 as the empty-list sentinel). Map that to void so
    // (equal? 0 '()) / (eq? 0 '()) can distinguish fixnum 0 from nil.
    {
        auto qv = f->get_core(v.child(0));
        if (qv.tag == aura::ast::NodeTag::LiteralInt && qv.int_value == 0 &&
            qv.marker != aura::ast::SyntaxMarker::BoolLiteral)
            return FlatStep::ret(EvalResult(make_void()));
    }
    // Issue #4727: quoted data materializes identifier atoms
    // as interned symbols (datum context).
    return FlatStep::ret(EvalResult(ast_to_data(*f, *p, v.child(0), /*datum=*/true)));

    return FlatStep::fall();
}

Evaluator::FlatStep Evaluator::eval_flat_on_set(EvalFlatCursor& cur, const aura::ast::NodeView& v,
                                                const Env& eval_env) {
    auto& f = cur.f;
    auto& p = cur.p;
    auto& current_env = cur.current_env;
    auto& current_id = cur.current_id;
    auto& tail_env = cur.tail_env;
    auto& tco_pinned = cur.tco_pinned;
    auto& tco = cur.tco;
    auto val_id = v.children.empty() ? aura::ast::NULL_NODE : v.child(0);
    auto val = eval_flat(*f, *p, val_id, eval_env);
    if (!val)
        return FlatStep::ret(val);
    // Issue #5740: a local let/define cell is found by the site's SymId.
    // This avoids resolving the name to a std::string, interning it in the
    // shared pool, and probing the shared top env on every loop set!.
    // Inside a fiber body, a private local cell can never be cached by host
    // FastISite (which only runs when g_current_fiber == nullptr and only
    // reads caller-visible cells), so skip the global g_cell_store_gen_5066
    // atomic bump to avoid cross-core cache-line contention across workers.
    if (primitives_detail::t_fiber_cow_overlay_depth == 0 && v.sym_id != aura::ast::INVALID_SYM &&
        eval_env.pool() == p && eval_env.binding_mirrors_aligned()) {
        if (auto local_ci = eval_env.lookup_local_cell_index_symid(v.sym_id)) {
            if (*local_ci < cells_.size())
                store_cell_value(*local_ci, *val);
            if (eval_env.is_shared_top_env() ||
                (aura::serve::g_current_fiber == nullptr && aura_fiber_body_active() == 0)) {
                bump_cell_store_gen_5066();
            }
            return FlatStep::ret(*val);
        }
    }
    // #5066: integer fast-path copies key off this counter, not
    // defuse_version_. Bumping defuse makes a named-let that set!s drop
    // its loop binding ("unbound variable: loop").
    struct CellStoreBump5066 {
        Evaluator* ev;
        ~CellStoreBump5066() { ev->bump_cell_store_gen_5066(); }
    } cell_store_bump_5066{this};
    // Issue #4350-family: own the name bytes — the value eval
    // interns into the pool (buf_ growth frees the view's
    // storage) and the name is used after (lookup_cell_index).
    std::string name(p->resolve(v.sym_id));
    // Issue #4715 AC2: an open overlay owns the write. A set!
    // of a top-level binding is captured as a private cell (the
    // shared cell is never overwritten in place); a local
    // (parameter / let) target keeps the ordinary path below.
    if (primitives_detail::t_fiber_cow_overlay_depth != 0 &&
        primitives_detail::fiber_cow_overlay_capture_set(*this, name, *val, eval_env))
        return FlatStep::ret(*val);
    // Use stable index instead of pointer (cells_ may reallocate).
    // Reuse the last resolution for this (flat, site, env) while the
    // top binding generation, binding count and cell heap size agree.
    // A local call Env's address can be reused after the call returns, so
    // only a *top-resolved* name is cached across calls. A site whose name
    // is shadowed locally stays on the exact lookup. The high-frequency
    // runner globals resolve to top_ even when read from a function body.
    const auto top_gen = top_bind_gen_.load(std::memory_order_relaxed);
    const auto top_bind_n = top_env().bindings_symid().size();
    const auto cells_n = cells_.size();
    const auto flat_gen = f->generation();
    SetCellSite5066* set_site = nullptr;
    for (std::size_t i = 0; i < 16; ++i) {
        SetCellSite5066& s = tls_set_cell_5066[i];
        if (s.flat == f && s.flat_uid == f->name_res_uid() && s.sym == v.sym_id &&
            s.top_gen == top_gen && s.bind_n == top_bind_n && s.cells_n == cells_n &&
            s.flat_gen == flat_gen) {
            set_site = &s;
            break;
        }
    }
    std::optional<std::uint64_t> cell_idx;
    if (set_site) {
        cell_idx = set_site->cell;
    } else {
        cell_idx = eval_env.lookup_cell_index(name);
        if (cell_idx && *cell_idx < cells_n) {
            const auto top_cell = top_env().lookup_cell_index(name);
            if (top_cell && *top_cell == *cell_idx) {
                SetCellSite5066& s = tls_set_cell_5066[tls_set_cell_next_5066++ & 15u];
                s.flat = f;
                s.flat_uid = f->name_res_uid();
                s.sym = v.sym_id;
                s.env = &top_env();
                s.top_gen = top_gen;
                s.bind_n = top_bind_n;
                s.cells_n = cells_n;
                s.flat_gen = flat_gen;
                s.cell = *cell_idx;
            }
        }
    }
    if (cell_idx) {
        if (*cell_idx < cells_.size())
            store_cell_value(*cell_idx, *val);
        return FlatStep::ret(*val);
    }
    // Issue #5342 follow-up: the #4599 chain read answers a frame local
    // from bindings_symid_, so a set! that writes only the string mirror
    // leaves the fast path reading the pre-set! value (a parameter set!
    // then spun its own while loop forever). Keep both mirrors in step.
    const auto barrier = aura_gc_barrier_load();
    auto store_name_value = [&](types::EvalValue& slot) {
        if (is_cell(slot)) {
            const auto ci = as_cell_id(slot);
            if (ci < cells_.size())
                store_cell_value(ci, *val);
        } else {
            if ((barrier & kAuraGcBarrierSatb) != 0)
                gc_satb_write_slow(slot);
            slot = *val;
        }
    };
    auto sync_symid_mirror = [&](Env& target) {
        if (target.bindings_symid().empty())
            return;
        auto* pool = const_cast<aura::ast::StringPool*>(target.pool());
        if (pool == nullptr)
            return;
        const auto sid = pool->intern(name);
        auto& syms = target.bindings_symid_mut();
        for (auto it = syms.rbegin(); it != syms.rend(); ++it) {
            if (it->first != sid)
                continue;
            store_name_value(it->second);
            return;
        }
    };
    // Fallback 1: direct binding in current env
    const auto active_arena_id = (barrier & kAuraGcBarrierArena) != 0
                                     ? aura::req_arena::active_frame_id()
                                     : std::uint64_t{0};
    for (auto& b : const_cast<Env&>(eval_env).bindings()) {
        if (b.first == name) {
            if (active_arena_id != 0 && eval_env.arena_frame_id() != active_arena_id)
                arena_promote_value(*val, "env-set");
            b.second = *val;
            sync_symid_mirror(const_cast<Env&>(eval_env));
            return FlatStep::ret(*val);
        }
    }
    // Fallback 2: scan parent envs for direct (non-cell) bindings
    {
        const Env* e = eval_env.parent();
        while (e) {
            for (auto& b : const_cast<Env&>(*e).bindings()) {
                if (b.first == name) {
                    if (active_arena_id != 0 && e->arena_frame_id() != active_arena_id)
                        arena_promote_value(*val, "env-set");
                    b.second = *val;
                    sync_symid_mirror(const_cast<Env&>(*e));
                    return FlatStep::ret(*val);
                }
            }
            e = e->parent();
        }
    }
    // Named-let set! (#4122) stores the let cell in
    // bindings_symid_ (string bindings_ often empty).
    // lookup reads that symid entry, including a non-cell
    // copy. set! must write the same entry.
    if (auto* pool = const_cast<aura::ast::StringPool*>(eval_env.pool())) {
        const auto sid = pool->intern(name);
        auto write_syms = [&](Env& e) -> bool {
            auto& syms = e.bindings_symid_mut();
            for (auto it = syms.rbegin(); it != syms.rend(); ++it) {
                if (it->first != sid)
                    continue;
                if (is_cell(it->second)) {
                    const auto ci = as_cell_id(it->second);
                    if (ci < cells_.size())
                        store_cell_value(ci, *val);
                } else {
                    if (active_arena_id != 0 && e.arena_frame_id() != active_arena_id)
                        arena_promote_value(*val, "env-set");
                    if ((barrier & kAuraGcBarrierSatb) != 0)
                        gc_satb_write_slow(it->second);
                    it->second = *val;
                }
                return true;
            }
            return false;
        };
        if (write_syms(const_cast<Env&>(eval_env)))
            return FlatStep::ret(*val);
        for (auto* e = const_cast<Env*>(eval_env.parent()); e; e = const_cast<Env*>(e->parent())) {
            if (write_syms(*e))
                return FlatStep::ret(*val);
        }
    }
    // Issue #4122: same SoA parent chain Env::lookup reads.
    // A behind named-let capture keeps the cell here after
    // set-car! bumps defuse. write_frame records that entry.
    if (auto* owner = eval_env.owner()) {
        const auto sid = eval_env.pool()
                             ? const_cast<aura::ast::StringPool*>(eval_env.pool())->intern(name)
                             : aura::ast::INVALID_SYM;
        auto write_frame = [&](EnvFrame& fr) -> bool {
            for (auto& b : fr.bindings_) {
                if (b.first != name)
                    continue;
                if (is_cell(b.second)) {
                    const auto ci = as_cell_id(b.second);
                    if (ci < cells_.size())
                        store_cell_value(ci, *val);
                } else {
                    b.second = *val;
                }
                return true;
            }
            if (sid != aura::ast::INVALID_SYM) {
                for (auto it = fr.bindings_symid_.rbegin(); it != fr.bindings_symid_.rend(); ++it) {
                    if (it->first != sid)
                        continue;
                    if (is_cell(it->second)) {
                        const auto ci = as_cell_id(it->second);
                        if (ci < cells_.size())
                            store_cell_value(ci, *val);
                    } else {
                        it->second = *val;
                    }
                    return true;
                }
            }
            return false;
        };
        EnvId cur = eval_env.parent_id();
        for (std::size_t hops = 0; cur != NULL_ENV_ID && hops < 64; ++hops) {
            // Issue #4529: the chain can be stale post-truncate
            // (restore_panic_checkpoint shrank env_frames_ while
            // this env was parked) — the unchecked env_frame_mut
            // accessor asserts past size. Skip the stale tail.
            if (static_cast<std::size_t>(cur) >= owner->env_frames_size())
                break;
            std::unique_lock<std::shared_mutex> wlock(
                owner->env_frame_shard_mu(Evaluator::env_frame_shard_index(cur)));
            EnvFrame& fr = owner->env_frame_mut(cur);
            if (write_frame(fr))
                return FlatStep::ret(*val);
            // Issue #4734: drop the shard lock before the top_
            // consult (shard -> bindings is the inverse of the
            // bindings -> shard order env-frame writers take).
            const EnvId next_frame = fr.parent_id;
            const bool at_root_frame = (cur == 0);
            wlock.unlock();
            if (at_root_frame) {
                // Issue #4717: shared top env read.
                auto top_bind_guard = owner->top_env().lock_bindings_shared();
                for (auto& b : owner->top_env().bindings()) {
                    if (b.first != name)
                        continue;
                    if (is_cell(b.second)) {
                        const auto ci = as_cell_id(b.second);
                        if (ci < cells_.size())
                            store_cell_value(ci, *val);
                    } else {
                        b.second = *val;
                    }
                    return FlatStep::ret(*val);
                }
            }
            cur = next_frame;
        }
    }
    // Issue #4374: display and newline are primitives, not
    // cells. set! of a name that was never bound is not an
    // unbound variable. Leave the primitive in place — a new
    // cell would be updated in place by a later eval define.
    if (eval_env.lookup_primitive(name))
        return FlatStep::ret(*val);
    // Suggest closest bound variables
    {
        std::vector<std::string> candidates;
        {
            const Env* e = &eval_env;
            while (e) {
                for (auto& b : const_cast<Env&>(*e).bindings())
                    candidates.push_back(b.first);
                e = e->parent();
            }
        }
        auto best = closest_match(name, candidates);
        // Issue #79: source location from the offending node.
        Diagnostic d(
            ErrorKind::UnboundVariable, "set!: " + std::string(name),
            aura::diag::SourceLocation{f->line(current_id), f->col(current_id), diag_fid_4916(f)},
            current_id);
        if (!best.empty())
            d.with_suggestion("did you mean '" + best + "'?");
        return FlatStep::ret(std::unexpected(std::move(d)));
    }
    return FlatStep::ret(std::unexpected(Diagnostic{
        ErrorKind::UnboundVariable, "set!: " + std::string(name),
        aura::diag::SourceLocation{f->line(current_id), f->col(current_id), diag_fid_4916(f)},
        current_id}));

    return FlatStep::fall();
}

Evaluator::FlatStep Evaluator::eval_flat_on_export(EvalFlatCursor& cur,
                                                   const aura::ast::NodeView& v,
                                                   const Env& eval_env) {
    auto& f = cur.f;
    auto& p = cur.p;
    auto& current_env = cur.current_env;
    auto& current_id = cur.current_id;
    auto& tail_env = cur.tail_env;
    auto& tco_pinned = cur.tco_pinned;
    auto& tco = cur.tco;
    // (export sym ...) — record into the innermost module's export set
    // (Issue #5197). load_module_file installs a fresh set for this load;
    // several (export ...) forms in one module accumulate here. Outside a
    // load the entry file creates the set on first use. No runtime effect;
    // children are Variable nodes.
    if (!current_export_set_) {
        current_export_set_ = std::make_unique<std::unordered_set<std::string>>();
    }
    for (auto cid : v.children) {
        auto cv = f->get_core(cid);
        if (cv.tag == aura::ast::NodeTag::Variable) {
            current_export_set_->insert(std::string(p->resolve(cv.sym_id)));
        }
    }
    return FlatStep::ret(types::make_void());

    return FlatStep::fall();
}

Evaluator::FlatStep Evaluator::eval_flat_on_definemodule(EvalFlatCursor& cur,
                                                         const aura::ast::NodeView& v,
                                                         const Env& eval_env) {
    auto& f = cur.f;
    auto& p = cur.p;
    auto& current_env = cur.current_env;
    auto& current_id = cur.current_id;
    auto& tail_env = cur.tail_env;
    auto& tco_pinned = cur.tco_pinned;
    auto& tco = cur.tco;
    // (define-module (Name :T ...) body...)
    // Store module template and bind Name to functor
    auto mod_name = std::string(p->resolve(v.sym_id));
    ModuleTemplate mt;

    // Extract type parameter names from AST params metadata
    // (type params = all params minus cap params)
    auto num_cap_params = f->cap_require_count(v.id);
    std::size_t num_type_params = (num_cap_params > 0 && v.params.size() >= num_cap_params)
                                      ? v.params.size() - num_cap_params
                                      : v.params.size();
    for (std::size_t i = 0; i < num_type_params; ++i) {
        auto pid = f->param_at(v.id, i);
        mt.type_param_names.push_back(std::string(p->resolve(pid)));
    }
    if (num_cap_params > 0) {
        // cap params are at the end of the param list
        for (std::size_t i = 0; i < num_cap_params; ++i) {
            auto pid = f->param_at(v.id, v.params.size() - num_cap_params + i);
            mt.cap_param_names.push_back(std::string(p->resolve(pid)));
        }
    }

    // Serialize body expressions to source strings (for cross-eval instantiation)
    // Build a node-to-source serializer using the current FlatAST
    std::function<std::string(aura::ast::NodeId)> node_source;
    node_source = [&](aura::ast::NodeId nid) -> std::string {
        if (nid >= f->size() || nid == aura::ast::NULL_NODE)
            return "";
        auto nv = f->get_core(nid);
        switch (nv.tag) {
            case aura::ast::NodeTag::LiteralInt:
                return std::to_string(nv.int_value);
            case aura::ast::NodeTag::LiteralFloat:
                return std::to_string(nv.float_value);
            case aura::ast::NodeTag::LiteralString:
                return "\"" + std::string(p->resolve(nv.sym_id)) + "\"";
            case aura::ast::NodeTag::Variable:
                return std::string(p->resolve(nv.sym_id));
            case aura::ast::NodeTag::Quote: {
                if (nv.children.empty())
                    return "'()";
                return "'" + node_source(nv.child(0));
            }
            case aura::ast::NodeTag::Lambda: {
                std::string s = "(lambda (";
                for (std::size_t pi = 0; pi < nv.params.size(); ++pi) {
                    if (pi > 0)
                        s += " ";
                    s += std::string(p->resolve(nv.params[pi]));
                }
                s += ")";
                if (!nv.children.empty())
                    s += " " + node_source(nv.child(0));
                return s + ")";
            }
            case aura::ast::NodeTag::Define: {
                std::string s = "(define";
                if (!nv.children.empty()) {
                    auto val_nv = f->get_core(nv.child(0));
                    if (val_nv.tag == aura::ast::NodeTag::Lambda) {
                        // Shorthand: (define (name params...) body...)
                        s += " (" + std::string(p->resolve(nv.sym_id));
                        for (std::size_t pi = 0; pi < val_nv.params.size(); ++pi) {
                            s += " ";
                            s += std::string(p->resolve(val_nv.params[pi]));
                        }
                        s += ")";
                        if (!val_nv.children.empty())
                            s += " " + node_source(val_nv.child(0));
                    } else {
                        s += " " + std::string(p->resolve(nv.sym_id));
                        s += " " + node_source(nv.child(0));
                    }
                }
                return s + ")";
            }
            case aura::ast::NodeTag::Export: {
                std::string s = "(export";
                for (auto eid : nv.children) {
                    auto ev = f->get_core(eid);
                    if (ev.tag == aura::ast::NodeTag::Variable)
                        s += " " + std::string(p->resolve(ev.sym_id));
                }
                return s + ")";
            }
            case aura::ast::NodeTag::Call: {
                std::string s = "(";
                for (std::size_t ci = 0; ci < nv.children.size(); ++ci) {
                    if (ci > 0)
                        s += " ";
                    s += node_source(nv.child(ci));
                }
                return s + ")";
            }
            default:
                return "()";
        }
    };

    // Serialize each body expression
    std::string body_src;
    for (auto cid : v.children) {
        auto sexpr = node_source(cid);
        if (!sexpr.empty()) {
            if (!body_src.empty())
                body_src += "\n";
            body_src += sexpr;
        }
    }
    mt.body_source = std::move(body_src);

    // Scan body for `:require` directives
    // Format: ((:require FileRead FileWrite) ...) or ((:require FileRead) ...)
    for (auto cid : v.children) {
        auto cv = f->get_core(cid);
        if (cv.tag == aura::ast::NodeTag::Call && cv.children.size() > 0) {
            auto callee_node = f->get_core(cv.child(0));
            if (callee_node.tag == aura::ast::NodeTag::Variable ||
                callee_node.tag == aura::ast::NodeTag::Quote) {
                aura::ast::SymId sym = (callee_node.tag == aura::ast::NodeTag::Variable)
                                           ? callee_node.sym_id
                                           : aura::ast::INVALID_SYM;
                std::string_view callee_name =
                    (sym != aura::ast::INVALID_SYM) ? p->resolve(sym) : std::string_view();
                // Check for :require or require keyword
                if (callee_name == ":require" || callee_name == ":require-all") {
                    // Extract required capability names from remaining children
                    for (std::size_t ai = 1; ai < cv.children.size(); ++ai) {
                        auto arg_node = f->get_core(cv.child(ai));
                        if (arg_node.tag == aura::ast::NodeTag::Variable) {
                            auto cap_name = std::string(p->resolve(arg_node.sym_id));
                            // Skip duplicates
                            bool dup = false;
                            for (auto& r : mt.cap_require) {
                                if (r == cap_name) {
                                    dup = true;
                                    break;
                                }
                            }
                            if (!dup)
                                mt.cap_require.push_back(cap_name);
                        }
                    }
                }
            }
        }
    }

    module_templates_[mod_name] = std::move(mt);

    // Bind Name in the current env (as a cell with functor marker)
    Env& me = const_cast<Env&>(eval_env);

    auto ci = alloc_cell(make_void());
    auto sidx = push_string_heap("%functor");
    me.bind(mod_name, make_cell(ci));
    (void)cells_.store_slot(CellSlotId::from_size(ci), make_string(sidx));
    return FlatStep::ret(make_string(sidx));

    return FlatStep::fall();
}

Evaluator::FlatStep Evaluator::eval_flat_on_define(EvalFlatCursor& cur,
                                                   const aura::ast::NodeView& v,
                                                   const Env& eval_env) {
    auto& f = cur.f;
    auto& p = cur.p;
    auto& current_env = cur.current_env;
    auto& current_id = cur.current_id;
    auto& tail_env = cur.tail_env;
    auto& tco_pinned = cur.tco_pinned;
    auto& tco = cur.tco;
    // Own the name bytes. set_pool below interns into this
    // pool and can grow buf_, freeing the view from resolve
    // (ASAN heap-use-after-free on typed_mutate define).
    std::string name(p->resolve(v.sym_id));
    auto val_id = v.children.empty() ? aura::ast::NULL_NODE : v.child(0);
    Env& me = const_cast<Env&>(eval_env);
    // Issue #1482 restore: pool so bind dual-writes bindings_symid_
    // (closure capture PRIMARY) + string mirror for set!/lookup.
    if (p)
        me.set_pool(p);

    // Check if already bound as a cell — update existing cell to maintain
    // sequential define chains across multiple eval calls
    // Use lookup_binding to get the raw cell sentinel (not dereferenced value)
    auto existing = eval_env.lookup_binding(name);
    if (!existing && v.sym_id != aura::ast::INVALID_SYM) {
        // SymId path: re-define after capture/materialize may only
        // have the cell on bindings_symid_.
        // Issue #2868: only trust SymId equality when the env is
        // already keyed by *this* AST pool (set_pool re-keys on
        // change). Cross-pool integer match reused another
        // define's cell without binding the new name.
        // Issue #4817: lookup_by_symid walks the
        // legacy parent_ chain with this raw SymId, so a
        // parent keyed by another pool (top_ under a module
        // env from a require that runs after the main file's
        // first define) collides too: the module's first
        // define stored into the main file's first top-level
        // cell and never bound its own name (the #4547 test
        // pad). Only trust the SymId hit when every parent
        // shares this pool.
        bool chain_same_pool = eval_env.pool() == p;
        for (const Env* up = eval_env.parent(); chain_same_pool && up != nullptr; up = up->parent())
            chain_same_pool = up->pool() == p;
        if (chain_same_pool) {
            if (auto by_sym = eval_env.lookup_by_symid(v.sym_id); by_sym && is_cell(*by_sym))
                existing = by_sym;
        }
    }
    // Issue #2872: only commit the cell after RHS succeeds.
    // Re-define: leave prior cell untouched on failure.
    if (existing && is_cell(*existing)) {
        auto ci = as_cell_id(*existing);
        // Issue #5314: remember a module import before this child define
        // overwrites the shared cell. A parent define is left to the
        // switch re-eval.
        if (&eval_env == &top_)
            snapshot_shadowed_import_cell_5314(name, static_cast<std::uint64_t>(ci));
        auto vv = eval_flat(*f, *p, val_id, eval_env);
        if (!vv)
            return FlatStep::ret(vv);
        // Issue #4715 AC2: a define / rebind of a TOP-LEVEL
        // binding inside a body with an open overlay must not
        // overwrite the shared cell in place - the value lands
        // in the overlay's private cell (one thread_local load
        // when no overlay is open, then the original path).
        if (!primitives_detail::fiber_cow_overlay_capture_define_cell(
                *this, name, *vv, static_cast<std::uint64_t>(ci)))
            store_cell_value(ci, *vv);
        // Issue #3681: name the closure so set-body can
        // must-deopt this view after the define is dirtied.
        if (is_closure(*vv)) {
            name_live_closure(as_closure_id(*vv), name);
            // Issue #4779: retire the generation before the
            // one this re-define superseded.
            if (&eval_env == &top_)
                retire_superseded_define_closure(name, as_closure_id(*vv));
        }
        return FlatStep::ret(*vv);
    }

    // Issue #2872: Lambda RHS needs a pre-bound cell so
    // `(define f (lambda () f))` / `(define (f) …)` capture
    // the name for self-reference. Non-lambda RHS must NOT
    // pre-bind: a failed RHS (recursion depth, etc.) used to
    // leave `name` bound to void — later forms read `()` or
    // a stale alias, and multi-define chains looked wiped.
    const bool rhs_is_lambda = val_id != aura::ast::NULL_NODE && val_id < f->size() &&
                               f->get_core(val_id).tag == aura::ast::NodeTag::Lambda;

    if (!rhs_is_lambda) {
        // Eval first; bind only on success.
        auto vv = (val_id == aura::ast::NULL_NODE) ? EvalResult(make_void())
                                                   : eval_flat(*f, *p, val_id, eval_env);
        if (!vv)
            return FlatStep::ret(vv);
        // Issue #4546: the RHS can re-key this env to another
        // pool (set-code / eval-current walking a workspace).
        // bind_symid mirrors the name through pool_, so re-key
        // back to this define's pool first.
        // Issue #5471: the re-key and the bind are one step. On the
        // shared top env a fiber body's eval-current re-keys top_ onto
        // the workspace pool between the two: the mirror was built
        // through that pool, where the SymId resolves to no name, and
        // the body's next set_pool rebuilt bindings_symid_ from the
        // string mirror without this binding. The next read of the name
        // answered "unbound variable". The guard is empty on a private
        // frame.
        auto ci = alloc_cell(*vv);
        if (types::is_void(*vv))
            note_cell_nil_assigned(ci); // Issue #4789
        {
            auto bind_guard = me.lock_bindings_exclusive();
            if (p)
                me.set_pool(p);
            if (v.sym_id != aura::ast::INVALID_SYM)
                me.bind_symid(v.sym_id, make_cell(ci));
            else
                me.bind(std::string(name), make_cell(ci));
        }
        if (is_closure(*vv)) {
            name_live_closure(as_closure_id(*vv), name);
            // Issue #4779: retire the generation before the
            // one this re-define superseded.
            if (&eval_env == &top_)
                retire_superseded_define_closure(name, as_closure_id(*vv));
        }
        return FlatStep::ret(*vv);
    }

    // Lambda: pre-bind void cell, eval, commit or roll back.
    auto ci = alloc_cell(make_void());
    {
        // Issue #5471: same one-step re-key and bind as above.
        auto bind_guard = me.lock_bindings_exclusive();
        if (p)
            me.set_pool(p);
        if (v.sym_id != aura::ast::INVALID_SYM)
            me.bind_symid(v.sym_id, make_cell(ci));
        else
            me.bind(std::string(name), make_cell(ci));
    }
    auto vv = eval_flat(*f, *p, val_id, eval_env);
    if (!vv) {
        // Issue #4546: unbind by this define's SymId only
        // under its own pool.
        auto bind_guard = me.lock_bindings_exclusive();
        if (p)
            me.set_pool(p);
        // Roll back so name is unbound (not void cell).
        if (v.sym_id != aura::ast::INVALID_SYM)
            me.unbind_local_symid(v.sym_id);
        me.unbind_local(std::string(name));
        return FlatStep::ret(vv);
    }
    store_cell_value(ci, *vv);
    // Issue #3681: name the closure so set-body can
    // must-deopt this view after the define is dirtied.
    if (is_closure(*vv)) {
        name_live_closure(as_closure_id(*vv), name);
        // Issue #4779: retire the generation before the one
        // this re-define superseded.
        if (&eval_env == &top_)
            retire_superseded_define_closure(name, as_closure_id(*vv));
    }
    return FlatStep::ret(*vv);

    return FlatStep::fall();
}

Evaluator::FlatStep Evaluator::eval_flat_on_definetype(EvalFlatCursor& cur,
                                                       const aura::ast::NodeView& v,
                                                       const Env& eval_env) {
    auto& f = cur.f;
    auto& p = cur.p;
    auto& current_env = cur.current_env;
    auto& current_id = cur.current_id;
    auto& tail_env = cur.tail_env;
    auto& tco_pinned = cur.tco_pinned;
    auto& tco = cur.tco;
    // (define-type (Name params...) (Ctor fields...) ...)
    // Bind each constructor by evaluating an Aura lambda:
    //   (define <Ctor> (lambda args (cons 'Ctor args)))
    // This avoids C++ complexity and works with existing pair infrastructure.
    auto type_name = p->resolve(v.sym_id);
    Env& me = const_cast<Env&>(eval_env);


    for (auto cid : v.children) {
        if (cid >= f->size())
            continue;
        auto cv = f->get_core(cid);
        if (cv.tag != aura::ast::NodeTag::Quote || cv.children.empty())
            continue;
        auto quoted = cv.child(0);
        if (quoted >= f->size())
            continue;
        auto qv = f->get_core(quoted);
        // Constructor data is now (cons 'ctor-name (cons 'ft1 (cons 'ft2 ...)))
        // Extract the constructor name from the head of the list
        std::string ctor_name;
        aura::ast::NodeId current = quoted;
        auto cur_v = f->get_core(current);
        if (cur_v.tag == aura::ast::NodeTag::Pair) {
            auto car_id = cur_v.child(0);
            if (car_id < f->size()) {
                auto car_v = f->get_core(car_id);
                if (car_v.tag == aura::ast::NodeTag::Variable)
                    ctor_name = std::string(p->resolve(car_v.sym_id));
            }
        }
        if (ctor_name.empty())
            continue;

        // Register constructor as a primitive that creates tagged lists:
        // (Ctor arg1 arg2 ...) → (cons 'Ctor (cons arg1 (cons arg2 ...)))
        auto tag_slot = push_string_heap(ctor_name);
        auto tag_str = make_string(tag_slot);

        // Count fields to determine if zero-arg constructor
        int field_count = 0;
        {
            aura::ast::NodeId fields_node = quoted;
            auto fv = f->get_core(fields_node);
            if (fv.tag == aura::ast::NodeTag::Pair && fv.children.size() >= 2)
                fields_node = fv.child(1);
            while (fields_node < f->size()) {
                auto fnv = f->get_core(fields_node);
                if (fnv.tag != aura::ast::NodeTag::Pair || fnv.children.empty())
                    break;
                field_count++;
                if (fnv.children.size() >= 2)
                    fields_node = fnv.child(1);
                else
                    break;
            }
        }
        if (field_count == 0) {
            me.bind(ctor_name, make_adt_zero_arg_ctor(tag_str));
        } else {
            register_adt_ctor(ctor_name, tag_str, field_count);
        }
    }
    return FlatStep::ret(EvalResult(make_void()));

    return FlatStep::fall();
}

Evaluator::FlatStep Evaluator::eval_flat_on_let_letrec(EvalFlatCursor& cur,
                                                       const aura::ast::NodeView& v,
                                                       const Env& eval_env) {
    auto& f = cur.f;
    auto& p = cur.p;
    auto& current_env = cur.current_env;
    auto& current_id = cur.current_id;
    auto& tail_env = cur.tail_env;
    auto& tco_pinned = cur.tco_pinned;
    auto& tco = cur.tco;
    bool rec = (v.tag == aura::ast::NodeTag::LetRec);
    // Issue #4350-family: own the name bytes — the init eval
    // and binds intern into the pool, which can grow buf_ and
    // free the storage this view points at.
    std::string name(p->resolve(v.sym_id));
    auto val_id = v.children.empty() ? aura::ast::NULL_NODE : v.child(0);
    auto body_id = v.children.size() < 2 ? aura::ast::NULL_NODE : v.child(1);
    if (rec) {
        // For letrec, the init value is evaluated in the new env (with cell
        // binding).
        // Issue #2871: pin parent when it lives in tail_env (TCO call frame
        // holding free vars such as named-let outer `n`) so emplace does not
        // destroy the parent while child.parent_ still points at it.
        cur.pin_if_current_in_tail();
        const Env& letrec_parent = *current_env;
        tail_env.emplace(&letrec_parent);
        tail_env->set_primitives(&primitives_);
        // Issue #1482 restore: pool is required so bind_symid (and
        // bind-with-pool) populate bindings_symid_ — the PRIMARY array
        // copied by alloc_env_frame_from_env into the lambda capture.
        // Without it, recursive names (e.g. fact in letrec fact) only
        // land in string bindings_ and are dropped at capture time,
        // yielding "unbound variable: fact" on recursive apply
        // (gradual fact_5 / suite letrec).
        if (p)
            tail_env->set_pool(p);

        // Issue #232 fix: register parent in env_frames_
        // (always, not just when parent_id_ is NULL), then
        // set tail_env's parent_id_ to parent's id. The
        // materialized call env can then walk the SoA chain
        // via lookup()'s parent_id_ fallback (added in #232
        // commit 6e73ef2). The fix below is needed because
        // even when parent.parent_id_ is non-NULL (e.g., a
        // materialized call env has parent_id_ = top_'s id),
        // the SoA walk needs to find the BINDINGS (e.g., 'n'
        // from a let*), which live in the parent but NOT in top_.
        // Registering the parent in env_frames_ makes those
        // bindings visible to the SoA walk.
        //
        // Idempotency: skip if parent is already a frame
        // (this would require tracking which envs are frames;
        // for now, we always register, which is wasteful but
        // correct).
        // Issue #4595: this registration (and the repoint
        // of top_.parent_id() at the frozen copy of top_'s
        // bindings) is load-bearing for the steal /
        // panic-checkpoint / reclaim graph — removing it
        // crashed the chaos release blocker (steal-snapshot
        // hard-fail, resume-fence surplus, invalid free).
        // The shadow bug it causes — a lambda created in
        // top_ captures an EMPTY live-safe frame parented
        // here (#4350/#4474) and its free-var walk stopped
        // at the stale copy, so a later top-level
        // let/define rebind of an existing name resolved to
        // the global cell frozen at named-let time — is
        // fixed lookup-side in Env::lookup /
        // lookup_cell_ptr / lookup_cell_index: live-safe
        // EMPTY captures consult the LIVE top_ before their
        // SoA walk (host-thread only; see #4595).
        if (letrec_parent.parent_id() == NULL_ENV_ID) {
            EnvId eval_id = alloc_env_frame_from_env(letrec_parent);
            const_cast<Env&>(letrec_parent).set_parent_id(eval_id);
        } else {
            // parent already has a parent_id_ (probably the
            // top env). The SoA walk starts at this parent_id_
            // which is top_ — but top_ doesn't have the let*'s
            // bindings. Register parent as a NEW frame in
            // env_frames_ (at the next index) and update its
            // parent_id_ to the new id. The old parent_id_ is
            // preserved on the parent's OWN frame.
            EnvId new_id = alloc_env_frame_from_env(letrec_parent);
            const_cast<Env&>(letrec_parent).set_parent_id(new_id);
        }
        tail_env->set_parent_id(letrec_parent.parent_id());

        auto ci = alloc_cell(make_void());
        // SymId primary (captured by alloc_env_frame_from_env) +
        // string mirror via bind_symid when pool_ is set. Parity
        // with the Let path below.
        if (v.sym_id != aura::ast::INVALID_SYM)
            tail_env->bind_symid(v.sym_id, make_cell(ci));
        else
            tail_env->bind(std::string(name), make_cell(ci));
        // Evaluate value in *tail_env (has cell binding for self-reference)
        auto vv = eval_flat(*f, *p, val_id, *tail_env);
        if (!vv)
            return FlatStep::ret(vv);
        // Issue #4586: an error value is not a binding. The
        // body must not run.
        if (is_error(*vv))
            return FlatStep::ret(vv);
        store_cell_value(ci, *vv);
        // Body evaluated in *tail_env (recursive refs need the child env).
        // Issue #2871: TCO into body — named-let desugars to
        // (letrec ((name lambda)) (name inits)); the call that
        // drives the loop must not nest a new eval_flat frame.
        if (body_id != aura::ast::NULL_NODE) {
            current_env = &*tail_env;
            current_id = body_id;
            return FlatStep::cont();
        }
        return FlatStep::ret(make_void());
    } else {
        // Issue #4359: (let () body) carries no binding. The
        // body runs in this env; a define there is not a let
        // variable.
        if (v.sym_id == aura::ast::INVALID_SYM) {
            if (body_id != aura::ast::NULL_NODE) {
                current_id = body_id;
                return FlatStep::cont();
            }
            return FlatStep::ret(make_void());
        }
        // For let, bind directly to current eval_env (like define) to avoid
        // creating a stack-local child env whose parent_ pointer becomes
        // dangling when captured by a closure (bug: closure capture copies
        // the env but parent_ still points to the original stack env).
        auto vv = eval_flat(*f, *p, val_id, eval_env);
        if (!vv)
            return FlatStep::ret(vv);
        // Issue #4586: same as the letrec arm. A callback
        // error in the init aborts before the body.
        if (is_error(*vv))
            return FlatStep::ret(vv);

        // ── Match exhaustiveness check (tree-walker path) ──
        // At runtime we don't have static type info, so we resolve the
        // target ADT by finding which ADT in the registry contains the
        // first used constructor (e.g. `Cons` -> `List`). Bare-identifier
        // candidates are only counted as used if they are real ctors of
        // that ADT (so a variable binding doesn't false-positive).
        if (!rec && type_registry_ && f->has_match_info(current_id)) {
            auto* minfo = f->get_match_info(current_id);
            if (minfo && !minfo->has_wildcard &&
                (!minfo->used_constructors.empty() || !minfo->candidate_constructors.empty())) {
                auto& treg = *static_cast<aura::core::TypeRegistry*>(type_registry_);
                // Find the target ADT by scanning for the first used_ctor
                // or candidate_ctor (bare-id patterns).
                const std::vector<std::string>* target_ctors = nullptr;
                aura::core::TypeId target_tid{};
                auto find_adt_for = [&](aura::ast::SymId sid) -> bool {
                    auto cname = std::string(p->resolve(sid));
                    for (std::size_t ti = 0; ti < treg.size(); ++ti) {
                        auto tid = aura::core::TypeId{static_cast<std::uint32_t>(ti), 1};
                        auto* c = treg.get_adt_constructors(tid);
                        if (!c)
                            continue;
                        if (std::find(c->begin(), c->end(), cname) != c->end()) {
                            target_ctors = c;
                            target_tid = tid;
                            return true;
                        }
                    }
                    return false;
                };
                for (auto sid : minfo->used_constructors) {
                    if (find_adt_for(sid))
                        break;
                }
                if (!target_ctors) {
                    for (auto sid : minfo->candidate_constructors) {
                        if (find_adt_for(sid))
                            break;
                    }
                }
                if (target_ctors) {
                    // Build effective used set
                    std::vector<std::string> used_eff;
                    used_eff.reserve(minfo->used_constructors.size() +
                                     minfo->candidate_constructors.size());
                    for (auto sid : minfo->used_constructors)
                        used_eff.push_back(std::string(p->resolve(sid)));
                    for (auto sid : minfo->candidate_constructors) {
                        auto cname = std::string(p->resolve(sid));
                        if (std::find(target_ctors->begin(), target_ctors->end(), cname) !=
                            target_ctors->end())
                            used_eff.push_back(std::move(cname));
                    }
                    bool match_non_exhaustive = false;
                    for (auto& expected_ctor : *target_ctors) {
                        if (std::find(used_eff.begin(), used_eff.end(), expected_ctor) ==
                            used_eff.end()) {
                            // Issue #3559: bump fail counter on every
                            // non-exhaustive match (observe-only under
                            // Soft; Production/Full additionally sets
                            // the hard-reject face below).
                            aura::compiler::typed_audit::g_typed_mutation_audit_counters
                                .adt_exhaustiveness_fail_total.fetch_add(1,
                                                                         std::memory_order_relaxed);
                            match_non_exhaustive = true;
                            std::println(std::cerr,
                                         "match warning: unhandled constructor '{}' in {}",
                                         expected_ctor, treg.name_of(target_tid));
                        }
                    }
                    // Issue #3559: production/Full hard-reject
                    // non-exhaustive match after variant mutate.
                    // Soft / Sampled / audit-only fall through to the
                    // observe-only path (counter bumped above, no reject).
                    if (match_non_exhaustive &&
                        aura::compiler::typed_audit::production_hard_face_active()) {
                        aura::compiler::typed_audit::g_typed_mutation_audit_counters
                            .adt_exhaustiveness_hard_reject_face.store(1,
                                                                       std::memory_order_release);
                        return FlatStep::ret(EvalResult{}); // force reject; no Dynamic fallback
                    }
                }
            }
        }

        // Issue #1539: stamp Owned when init is Linear e.
        // State lives on Env.bindings_linear_ownership_state_ and is
        // copied into EnvFrame by alloc_env_frame_from_env (closure capture).
        std::uint8_t lin_state = linear_rt::Untracked;
        if (val_id != aura::ast::NULL_NODE && val_id < f->size() &&
            f->get_core(val_id).tag == aura::ast::NodeTag::Linear) {
            lin_state = linear_rt::Owned;
        }
        // Issue #4599: an uncaptured non-set! let binds the value.
        // A cell mint is what made (g 1) scale with define count.
        // Letrec stays a cell (self-reference, #232 / #4595).
        const std::uint8_t bind_kind = let_bind_kind_cached(*f, current_id, v.sym_id, body_id);
        const bool needs_cell = lin_state != linear_rt::Untracked || bind_kind != 1;
        // Issue #4618: the in-place bind below writes into the
        // LIVE top_ for a top-level let. A lambda created in
        // the body then captures top_ as the #4350 empty
        // live-safe frame and resolves the name through the
        // live top_, while a second define's same-named let
        // appends a new cell. Both closures then share
        // whichever cell is newest: set! writes that cell
        // while a closure that captured earlier keeps its own
        // read path (or the reverse), so a counter and a
        // neg?-style predicate built from the same let shape
        // interfere. A cell-binding top-level let gets its own
        // child env, parented at a registered copy of top_, so
        // each define owns its cell (normal capture, no
        // live-top consult).
        // Issue #5305: a plain value used to stay on that live
        // top_. The bind is a workspace-root binding, so
        // note_workspace_binding seals a fresh hash or vector
        // and Restricted refuses the body's hash-set!
        // (trie-insert of a top-level let). The name also
        // outlives the let, so skipping the seal alone would
        // leave a workspace table writable without Mutate.
        // The same child keeps the value off the root for the
        // body only. An inner let (current_env != &top_) keeps
        // the #4599 in-place bind. define and module bindings
        // still seal and keep the grant.
        Env* bind_env = const_cast<Env*>(&eval_env);
        const bool scoped_child = current_env == &top_;
        if (scoped_child) {
            cur.pin_if_current_in_tail();
            const Env& let_parent = *current_env;
            const EnvId pid = let_parent.parent_id() != NULL_ENV_ID
                                  ? let_parent.parent_id()
                                  : alloc_env_frame_from_env(let_parent);
            tail_env.emplace(&let_parent);
            bind_env = &*tail_env;
            bind_env->set_primitives(&primitives_);
            bind_env->set_owner(this);
            bind_env->set_parent_id(pid);
        }
        Env& me = *bind_env;
        me.set_pool(p);
        // bind_symid_with_linear_state mirrors into string bindings_
        // when pool_ is set. Do NOT also call bind() — that would
        // dual-write a second Untracked entry and shadow Owned
        // linear state for (let ((x (Linear ...))) ...).
        if (!needs_cell) {
            me.bind_symid_with_linear_state(v.sym_id, std::move(*vv), lin_state);
        } else {
            auto ci = alloc_cell(*vv);
            if (types::is_void(*vv))
                note_cell_nil_assigned(ci); // Issue #4789
            me.bind_symid_with_linear_state(v.sym_id, make_cell(ci), lin_state);
        }
        // Issue #2871: TCO into let body (tail position).
        if (body_id != aura::ast::NULL_NODE) {
            if (scoped_child)
                current_env = bind_env;
            current_id = body_id;
            return FlatStep::cont();
        }
        return FlatStep::ret(make_void());
    }

    return FlatStep::fall();
}

Evaluator::FlatStep Evaluator::eval_flat_on_ifexpr_lambda(EvalFlatCursor& cur,
                                                          const aura::ast::NodeView& v,
                                                          const Env& eval_env) {
    auto& f = cur.f;
    auto& p = cur.p;
    auto& current_env = cur.current_env;
    auto& current_id = cur.current_id;
    auto& tail_env = cur.tail_env;
    auto& tco_pinned = cur.tco_pinned;
    auto& tco = cur.tco;
    // Capture params from FlatAST directly. Issue #145:
    // store as SymId (SoA) — the apply_closure path now
    // does integer-compare parameter binding instead of
    // string-compare.
    auto pspan = v.params;
    std::vector<aura::ast::SymId> params;
    params.reserve(pspan.size());
    for (auto pid : pspan)
        params.push_back(pid);
    bool dotted = v.int_value != 0;
    auto* target = (temp_arena_ && in_task_context_) ? temp_arena_ : arena_;
    auto cid = next_id();
    auto body_id = v.children.empty() ? aura::ast::NULL_NODE : v.child(0);
    // P0: legacy env pointer removed. Register captured env in SoA for this
    // closure.
    // Issue #4350 / #4474: a closure created directly in top_
    // captures an EMPTY frame parented at top_'s root frame
    // instead of a copy of every top-level binding. Free
    // variables resolve through the live top_ consult at the
    // root of the SoA walk (Env::lookup / lookup_cell_*), which
    // already held the same cells. Copying made K top-level
    // procedure defines cost K^2 frame bindings: every lookup
    // miss (each primitive call) scanned the copy, and the
    // file-mode reclaim mark walked all K copies per window.
    // Linear-tracked top_ bindings (#1539) keep the exact copy.
    auto top_capture_is_live_safe = [&]() -> bool {
        if (current_env != &top_ || top_.cap_snapshot())
            return false;
        // Issue #4679: O(bindings) per Lambda made W top-level
        // defines O(W^2) per eval-current. With no linear state
        // ever written every binding is Untracked (#4683 flag).
        if (!linear_rt::state_ever_written())
            return true;
        for (auto st : top_.bindings_linear_ownership_state())
            if (st != linear_rt::Untracked)
                return false;
        return true;
    };
    EnvId cap_id = NULL_ENV_ID;
    if (top_capture_is_live_safe()) {
        const EnvId root = top_.parent_id();
        cap_id = alloc_env_frame(root);
        if (cap_id != NULL_ENV_ID) {
            std::unique_lock<std::shared_mutex> fwlock(
                env_frame_shards_[env_frame_shard_index(cap_id)].mu);
            EnvFrame& cfr = env_frames_[cap_id];
            cfr.pool_ = top_.pool();
            cfr.set_owner(this);
            cfr.version_ = defuse_version_.load(std::memory_order_acquire);
            // Issue #4373: mark the frame so a consumer that
            // unbinds names from top_ (the (eval …)
            // primitive's RestoreTopPool dropping let-nested
            // internal defines) can rehome closures created
            // in its window to a real copy first — the empty
            // capture resolves those names through the LIVE
            // top_ consult, so the drop would unbind them out
            // from under the returned closure.
            cfr.live_safe_top_ = true;
            std::unique_lock<std::shared_mutex> snap_lock(cap_snap_mtx_);
            cap_snap_cache_.erase(cap_id);
        }
    }
    // Issue #4474: closures created in the body of a module
    // being loaded (letrec: every define's cell is pre-bound
    // before any RHS runs) all capture the SAME bindings.
    // Share one capture frame instead of K identical copies
    // (K^2 bindings for K procedure defines, all walked by
    // the file-mode reclaim mark). Reuse requires identical
    // content (pool, parent, every (name, value) pair), so
    // the shared frame is exactly the copy this closure
    // would have built; any define in between makes a new one.
    if (cap_id == NULL_ENV_ID && current_env == require_inject_env_ &&
        !current_env->cap_snapshot()) {
        struct ModuleCaptureShare {
            const Evaluator* ev = nullptr;
            const Env* env = nullptr;
            std::uint64_t gen = 0;
            EnvId id = NULL_ENV_ID;
        };
        thread_local ModuleCaptureShare share;
        bool linear_free = true;
        if (linear_rt::state_ever_written())
            for (auto st : current_env->bindings_linear_ownership_state())
                if (st != linear_rt::Untracked) {
                    linear_free = false;
                    break;
                }
        if (linear_free) {
            const Env& ce = *current_env;
            const auto pid = ce.parent_id();
            if (share.ev == this && share.env == current_env && share.gen == env_generation_ &&
                share.id != NULL_ENV_ID && static_cast<std::size_t>(share.id) < env_frames_size()) {
                std::shared_lock<std::shared_mutex> frlock(
                    env_frame_shards_[env_frame_shard_index(share.id)].mu);
                const EnvFrame& sfr = env_frames_[share.id];
                auto bss = ce.bindings_symid();
                auto bs = ce.bindings();
                if (sfr.version_ != INVALID_VERSION && sfr.parent_id == pid &&
                    sfr.pool_ == ce.pool() && std::ranges::equal(sfr.bindings_symid_, bss) &&
                    std::ranges::equal(sfr.bindings_, bs))
                    cap_id = share.id;
            }
            if (cap_id == NULL_ENV_ID) {
                cap_id = alloc_env_frame_from_env(ce);
                share = {this, current_env, env_generation_, cap_id};
            }
        }
    }
    if (cap_id == NULL_ENV_ID)
        cap_id = alloc_env_frame_from_env(*current_env);
    note_tw_closure_owner(cid); // Issue #4428
    // Issue #4859: when f / p belong to an (eval ...) program,
    // keep that program alive for as long as this closure
    // lives — Closure::flat / Closure::pool are raw pointers
    // into it. Null for an arena-owned body. Resolved BEFORE
    // the shard lock (the registry lock is never taken under
    // a closures-shard lock in the other direction).
    auto eval_program_owner = eval_program_for_pool(p);
    const auto req_arena_fid = aura::req_arena::active_frame_id();
    {
        std::unique_lock<std::shared_mutex> wlock(closures_shards_[closures_shard_index(cid)].mu);
        Closure cl{"", std::move(params), f, p, body_id, cap_id, dotted, target};
        cl.program = eval_program_owner;
        cl.arena_frame_id = req_arena_fid;
        // Issue #1365: stamp bridge_epoch at construction
        stamp_closure_bridge_epoch(cl);
        // Issue #5532: a fresh cid is not in any TLS cache.
        publish_closure_locked(cid, std::move(cl));
    }
    if (req_arena_fid != 0)
        note_arena_closure_alloc(cid, req_arena_fid);
    else
        note_tw_closure_alloc();
    // Issue #2676: shared_lock to serialize with closures_ write
    // (P0 multi-fiber race — see block above).
    {
        std::shared_lock<std::shared_mutex> rlock(closures_shards_[closures_shard_index(cid)].mu);
        // Do NOT cache closure values — the closure captures the current env and a
        // cached closure would reuse the same env on subsequent evaluations (wrong
        // when the same Lambda node is evaluated with different captured
        // variables).
        return FlatStep::ret(make_closure(cid));
    }

    return FlatStep::fall();
}

namespace {
    bool fast_literal_value(const aura::ast::NodeView& v, types::EvalValue& out) {
        switch (v.tag) {
            case aura::ast::NodeTag::LiteralInt:
                if (v.marker == aura::ast::SyntaxMarker::BoolLiteral)
                    out = types::make_bool(v.int_value != 0);
                else if (v.marker == aura::ast::SyntaxMarker::EmptyList)
                    out = types::make_void();
                else
                    out = types::make_int_or_promote(v.int_value);
                return true;
            // LiteralFloat stays on the recursive path: the evaluator
            // interns float literals by node; a fresh box here would
            // change that.
            default:
                return false;
        }
    }
} // namespace

bool Evaluator::try_fast_variable_read_sym(const aura::ast::FlatAST* flat,
                                           const aura::ast::StringPool* pool,
                                           aura::ast::SymId sym_id, const Env& eval_env,
                                           types::EvalValue& out) const {
    if (primitives_detail::t_fiber_cow_overlay_depth != 0 || flat == nullptr || pool == nullptr ||
        sym_id == aura::ast::INVALID_SYM)
        return false;
    if (eval_env.pool() == pool && &eval_env != &top_ && eval_env.binding_mirrors_aligned()) {
        if (auto loc = local_symid_fast_5838(eval_env, sym_id)) {
            if (!is_cell(*loc)) {
                out = *loc;
                return true;
            }
            const auto ci = static_cast<std::size_t>(as_cell_id(*loc));
            if (ci < cells_.size()) {
                const auto cv = cells_.load_slot(CellSlotId::from_size(ci));
                if (!is_void(cv) || cell_nil_assigned(ci)) {
                    out = cv;
                    return true;
                }
            }
            // Local shadow exists (uninitialized cell): never fall through to top_.
            return false;
        }
    }
    if (eval_env.parent() != nullptr)
        return false;
    const void* cap = eval_env.cap_snapshot().get();
    const auto tg = top_bind_gen_.load(std::memory_order_relaxed);
    const auto bn = top_env().bindings_symid().size();
    const auto cn = cells_.size();
    const auto fg = flat->generation();
    const auto fuid = flat->name_res_uid();
    for (std::size_t i = 0; i < 16; ++i) {
        const auto& s = tls_top_cell_var_5066[i];
        if (s.flat == flat && s.flat_uid == fuid && s.sym == sym_id && s.cap == cap &&
            s.top_gen == tg && s.bind_n == bn && s.cells_n == cn && s.flat_gen == fg) {
            if (s.is_direct) {
                out = s.direct_val;
                return true;
            }
            if (s.cell < cells_.size()) {
                const auto cv = cells_.load_slot(CellSlotId::from_size(s.cell));
                if (!is_void(cv) || cell_nil_assigned(s.cell)) {
                    out = cv;
                    return true;
                }
            }
            break;
        }
    }
    return false;
}

bool Evaluator::try_fast_variable_read(const aura::ast::FlatAST* flat,
                                       const aura::ast::StringPool* pool,
                                       const aura::ast::NodeView& v, const Env& eval_env,
                                       types::EvalValue& out) const {
    return try_fast_variable_read_sym(flat, pool, v.sym_id, eval_env, out);
}

bool Evaluator::try_fast_call_arg(const aura::ast::FlatAST* flat, const aura::ast::StringPool* pool,
                                  aura::ast::NodeId id, const Env& eval_env,
                                  types::EvalValue& out) const {
    if (flat == nullptr || id >= flat->size())
        return false;
    const auto tag = flat->tag(id);
    if (tag == aura::ast::NodeTag::Variable)
        return try_fast_variable_read_sym(flat, pool, flat->sym_id(id), eval_env, out);
    if (tag == aura::ast::NodeTag::LiteralInt) {
        const auto mark = flat->marker(id);
        if (mark == aura::ast::SyntaxMarker::BoolLiteral)
            out = types::make_bool(flat->int_val(id) != 0);
        else if (mark == aura::ast::SyntaxMarker::EmptyList)
            out = types::make_void();
        else
            out = types::make_int_or_promote(flat->int_val(id));
        return true;
    }
    return false;
}

Evaluator::FlatStep Evaluator::eval_flat_on_variable(EvalFlatCursor& cur,
                                                     const aura::ast::NodeView& v,
                                                     const Env& eval_env) {
    auto& f = cur.f;
    auto& p = cur.p;
    auto& current_env = cur.current_env;
    auto& current_id = cur.current_id;
    auto& tail_env = cur.tail_env;
    auto& tco_pinned = cur.tco_pinned;
    auto& tco = cur.tco;
    // Issue #5740/#5838 phase 2: local/top cell leaf read without the
    // string resolve or a reevaluation of this node.
    {
        types::EvalValue fast_value{};
        if (try_fast_variable_read(f, p, v, eval_env, fast_value))
            return FlatStep::ret(fast_value);
    }
    // Issue #4599 phase 3: same-pool SymId chain read for a Variable
    // visit — integer compares instead of the pool resolve, per-frame
    // interns, and string-keyed index probes of Env::lookup. Raw
    // parent_ hops first, then the SoA parent_id_ walk (per-hop shard
    // lock, same-pool frames only, reverse scan — shadowing parity).
    // Every hop re-checks pool identity + mirror alignment and the walk
    // DECLINES (nullopt) at a root frame: live top_ bindings are
    // cross-pool by contract, so those answers stay on the string walk.
    // A decline is "not answered", never "unbound" — the caller falls
    // back to the exact resolve + Env::lookup path. set!s and new
    // shadowing binds are honored live (per-visit walk).
    auto chain_read_var = [&](const Env& start,
                              aura::ast::SymId sym) -> std::optional<types::EvalValue> {
        constexpr std::size_t kMaxChainHops = 1024; // Env::lookup MAX_ENV_DEPTH parity
        // Issue #4595: a live-safe EMPTY capture (a lambda created
        // directly in top_ — #4350/#4474) has no local bindings of its
        // own; its authoritative answer is the LIVE top_ consult in
        // Env::lookup. Walking the SoA parent chain here instead hits
        // the letrec #232 registration frame — a frozen copy of top_
        // taken at named-let time — and answers with the stale global
        // cell (the #4595 repro read x=0 instead of the later let's 42,
        // and set! then split from the read). Decline on the capture's
        // live_safe_top marker (copied into the snapshot) so the exact
        // Env::lookup path runs the live top_ consult.
        {
            const auto& cs = start.cap_snapshot();
            // Issue #5342: locals of THIS frame (params / let binds) win
            // over the closure's live-safe capture — Env::lookup checks
            // them first, and #5059 defines "empty" as both arrays empty.
            // The old order declined on cs->live_safe_top before looking
            // at a call frame's own parameters, so every cross-unit call
            // fell back to the string walk. eval_flat_on_set keeps both
            // binding mirrors in step, so a local set! stays visible here.
            if (start.pool() == p && start.binding_mirrors_aligned()) {
                if (auto loc = start.local_symid_last(sym))
                    return loc;
            }
            const bool frame_empty = start.bindings_symid().empty() && start.bindings().empty();
            const bool live_safe_empty = cs ? (frame_empty && cs->live_safe_top)
                                            : (frame_empty && start.parent_id() != NULL_ENV_ID);
            if (live_safe_empty)
                return std::nullopt;
            // Issue #4595 follow-up (#4618): the capture snapshot is
            // CLOSER than the SoA chain, which starts at the capture
            // frame's PARENT. A top-level let cell binds in its own
            // child env (#4618), so a closure created in that body
            // captured the shadowing cell — while the chain still leads
            // to the letrec #232 frozen copy of top_ and answers the
            // stale global (AC3 read 0 instead of 42). Answer the
            // snapshot by NAME first — the same pool-independent order
            // Env::lookup uses. A miss on every level keeps the walk:
            // the chain content is then all that is left.
            if (cs) {
                const std::string_view nm = p->resolve(sym);
                if (!nm.empty()) {
                    for (const CapSnapshot* s = cs.get(); s; s = s->parent.get()) {
                        auto it = s->name_index_.find(nm);
                        if (it == s->name_index_.end())
                            continue;
                        return s->bindings_[it->second].second;
                    }
                }
            }
        }
        const Env* e = &start;
        for (std::size_t hops = 0; e != nullptr && hops < kMaxChainHops; ++hops) {
            if (e->pool() != p || !e->binding_mirrors_aligned())
                return std::nullopt;
            if (auto loc = e->local_symid_last(sym))
                return loc;
            if (const Env* nxt = e->parent()) {
                e = nxt;
                continue;
            }
            break;
        }
        // SoA parent_id_ walk (Env::lookup 2b's SymId arm). Same pool
        // per frame; a frame whose string/symid array lengths diverge
        // is declined (the string side could hold shadowing names this
        // walk cannot see). Root frame 0 consults live top_ by NAME —
        // decline there (cross-pool SymIds).
        if (start.parent_id() == NULL_ENV_ID)
            return std::nullopt;
        EnvId cur = start.parent_id();
        for (std::size_t hops = 0; cur != NULL_ENV_ID && hops < kMaxChainHops; ++hops) {
            std::shared_lock<std::shared_mutex> hop_rlock(
                env_frame_shard_mu(env_frame_shard_index(cur)));
            if (static_cast<std::size_t>(cur) >= env_frames_size())
                return std::nullopt;
            const EnvFrame& pfr = env_frame(cur);
            if (!pfr.bindings_.empty() && pfr.bindings_.size() != pfr.bindings_symid_.size())
                return std::nullopt;
            if (pfr.pool_ == p && !pfr.bindings_symid_.empty()) {
                for (auto it = pfr.bindings_symid_.rbegin(); it != pfr.bindings_symid_.rend();
                     ++it) {
                    if (it->first == sym) {
                        if (is_cell(it->second)) {
                            const auto ci = as_cell_id(it->second);
                            if (ci < cells_.size())
                                return cells_.load_slot(CellSlotId::from_size(ci));
                        }
                        return it->second;
                    }
                }
            }
            if (cur == static_cast<EnvId>(0))
                return std::nullopt;
            cur = pfr.parent_id;
        }
        return std::nullopt;
    };
    // Issue #4599 phase 3: host-thread same-pool fast read.
    // A chain hit answers without the pool resolve, the
    // per-frame interns, and the string-keyed index probes
    // of Env::lookup. A hit through a live (non-void) cell
    // is exact (same value the string walk reads); a void
    // cell needs the name for the prim-reexport face, so it
    // falls through. Keyword faces are unreachable here:
    // the walk consults only frame bindings, and the keyword
    // intern path below still owns every ':'-leading name
    // the chain missed.
    // Issue #4715 AC2: skip the same-pool chain read while an
    // overlay is open on this thread, so the overlay (and not
    // the pre-overlay cell) answers the read.
    if (aura::serve::g_current_fiber == nullptr &&
        primitives_detail::t_fiber_cow_overlay_depth == 0 && v.sym_id != aura::ast::INVALID_SYM &&
        eval_env.pool() == p && eval_env.binding_mirrors_aligned()) {
        auto cval = chain_read_var(eval_env, v.sym_id);
        if (cval) {
            if (!is_cell(*cval)) {
                remember_resolved_var(current_id, v.sym_id, eval_env, *cval);
                if (eval_env.parent() == nullptr && !is_void(*cval)) {
                    const auto cname_sv = p->resolve(v.sym_id);
                    if (!cname_sv.empty()) {
                        if (auto top_ci = top_env().lookup_cell_index(cname_sv);
                            top_ci && *top_ci < cells_.size() &&
                            cells_.load_slot(CellSlotId::from_size(*top_ci)) == *cval) {
                            auto& s = tls_top_cell_var_5066[tls_top_cell_next_5066++ & 15u];
                            s.flat = f;
                            s.flat_uid = f->name_res_uid();
                            s.sym = v.sym_id;
                            s.cap = eval_env.cap_snapshot().get();
                            s.top_gen = top_bind_gen_.load(std::memory_order_relaxed);
                            s.bind_n = top_env().bindings_symid().size();
                            s.cells_n = cells_.size();
                            s.flat_gen = f->generation();
                            s.cell = static_cast<std::uint64_t>(*top_ci);
                            s.is_direct = false;
                        } else if (auto top_b = top_env().lookup_local_binding(cname_sv);
                                   top_b && !is_cell(*top_b) && *top_b == *cval) {
                            auto& s = tls_top_cell_var_5066[tls_top_cell_next_5066++ & 15u];
                            s.flat = f;
                            s.flat_uid = f->name_res_uid();
                            s.sym = v.sym_id;
                            s.cap = eval_env.cap_snapshot().get();
                            s.top_gen = top_bind_gen_.load(std::memory_order_relaxed);
                            s.bind_n = top_env().bindings_symid().size();
                            s.cells_n = cells_.size();
                            s.flat_gen = f->generation();
                            s.cell = 0;
                            s.is_direct = true;
                            s.direct_val = *cval;
                        }
                    }
                }
                return FlatStep::ret(EvalResult(*cval));
            }
            const auto ci = as_cell_id(*cval);
            // Issue #4789: a cell that explicitly holds '()
            // is a value, not an uninitialized placeholder.
            if (ci < cells_.size() &&
                (!is_void(cells_.load_slot(CellSlotId::from_size(ci))) || cell_nil_assigned(ci))) {
                remember_resolved_var(current_id, v.sym_id, eval_env, *cval);
                if (eval_env.parent() == nullptr) {
                    const auto cname_sv = p->resolve(v.sym_id);
                    if (!cname_sv.empty()) {
                        if (auto top_ci = top_env().lookup_cell_index(cname_sv);
                            top_ci &&
                            static_cast<std::uint64_t>(*top_ci) == static_cast<std::uint64_t>(ci)) {
                            auto& s = tls_top_cell_var_5066[tls_top_cell_next_5066++ & 15u];
                            s.flat = f;
                            s.flat_uid = f->name_res_uid();
                            s.sym = v.sym_id;
                            s.cap = eval_env.cap_snapshot().get();
                            s.top_gen = top_bind_gen_.load(std::memory_order_relaxed);
                            s.bind_n = top_env().bindings_symid().size();
                            s.cells_n = cells_.size();
                            s.flat_gen = f->generation();
                            s.cell = static_cast<std::uint64_t>(ci);
                            s.is_direct = false;
                        }
                    }
                }
                return FlatStep::ret(EvalResult(cells_.load_slot(CellSlotId::from_size(ci))));
            }
            // void cell / OOB: the prim-reexport decision
            // needs the name — take the full slow path.
        }
    }
    // Issue #4731: the scan + append below are serialized on
    // keyword_table_mtx_ (concurrent fiber bodies intern into
    // this Evaluator-global table; unsynchronized push_back
    // reallocated it under another body's move-ctor: ASan UAF).
    // Issue #3401: keyword O(1) intern. std::string
    // construction + keyword_table_.push_back happen only
    // on the first encounter of a unique :foo literal.
    // Issue #3457: lookup by v.sym_id (dense).
    // The leading ':' is preserved in keyword_table_[kidx]
    // for backward compatibility with existing readers.
    std::string_view name = p->resolve(v.sym_id);
    if (!name.empty() && name[0] == ':') {
        {
            types::EvalValue cached{};
            if (keyword_intern_by_sym_.lookup(v.sym_id, cached))
                return FlatStep::ret(cached);
        }
        // keyword_table_ is Evaluator-global: primitives may
        // have pushed the same name. Reuse that index so
        // (eq? fr :no-workspace) is identity. SymId cache
        // avoids the scan on hits.
        std::scoped_lock kw_lock(keyword_table_mtx_);
        for (std::size_t ki = 0; ki < keyword_table_.size(); ++ki) {
            if (keyword_table_[ki] == name) {
                auto val = make_keyword(static_cast<std::uint64_t>(ki));
                keyword_intern_by_sym_.set(v.sym_id, val);
                return FlatStep::ret(val);
            }
        }
        auto kidx = static_cast<std::uint64_t>(keyword_table_.size());
        keyword_table_.push_back(std::string(name));
        auto val = make_keyword(kidx);
        keyword_intern_by_sym_.set(v.sym_id, val);
        return FlatStep::ret(val);
    }
    // Issue #3401: name is std::string_view (no std::string
    // construction); Env::lookup already takes string_view.
    auto val = eval_env.lookup(name);
    if (val) {
        // Pre-deref binding: a cell id, not the cell's value.
        remember_resolved_var(current_id, v.sym_id, eval_env, *val);
        // Issue #229 Cycle 1 fix: dereference cell
        // sentinel. The Define case binds the name to
        // a cell (make_cell(ci)) for re-def support;
        // ordinary lookups (Variable here, call sites
        // elsewhere) should auto-deref the cell to
        // the underlying value. Without this, simple
        // `(define x 10) (display x)` shows
        // `<cell[0]>` instead of `10`.
        //
        // Issue #2570 follow-up / std/math: multi-define
        // (letrec) pre-allocates void cells before RHS
        // eval. `(define ceil ceil)` would re-bind the
        // local void cell to itself. If the cell is still
        // void, prefer a same-named first-class primitive
        // (prim re-export); otherwise return void (bound
        // but uninitialized — do not report unbound).
        if (is_cell(*val)) {
            auto ci = as_cell_id(*val);
            // Issue #5740/#5838: remember the top cell index for the fast read
            // cache. Only a top_ binding is cached; a capture of the same name
            // resolves to a different cell and fails the compare.
            if (v.sym_id != aura::ast::INVALID_SYM && !name.empty() &&
                eval_env.parent() == nullptr) {
                if (auto top_ci = top_env().lookup_cell_index(name);
                    top_ci &&
                    static_cast<std::uint64_t>(*top_ci) == static_cast<std::uint64_t>(ci)) {
                    auto& s = tls_top_cell_var_5066[tls_top_cell_next_5066++ & 15u];
                    s.flat = f;
                    s.flat_uid = f->name_res_uid();
                    s.sym = v.sym_id;
                    s.cap = eval_env.cap_snapshot().get();
                    s.top_gen = top_bind_gen_.load(std::memory_order_relaxed);
                    s.bind_n = top_env().bindings_symid().size();
                    s.cells_n = cells_.size();
                    s.flat_gen = f->generation();
                    s.cell = static_cast<std::uint64_t>(ci);
                    s.is_direct = false;
                }
            }
            if (ci < cells_.size() && !is_void(cells_.load_slot(CellSlotId::from_size(ci))))
                return FlatStep::ret(cells_.load_slot(CellSlotId::from_size(ci)));
            // Issue #4789: '() stored by let/letrec/define/
            // set! is the binding's value - never replace it
            // with a same-named primitive.
            if (ci < cells_.size() && cell_nil_assigned(ci))
                return FlatStep::ret(cells_.load_slot(CellSlotId::from_size(ci)));
            std::string var_name(name);
            auto slot = primitives_.slot_for_name(var_name);
            if (slot != std::numeric_limits<std::size_t>::max())
                return FlatStep::ret(make_primitive(slot));
            if (auto ctor = adt_runtime_.find_ctor(var_name))
                return FlatStep::ret(make_primitive(*ctor));
            return FlatStep::ret(make_void());
        }
        // Issue #5838: Env::lookup already dereferences top_ cells on live-top
        // consults, so match either top_ cell (live deref) or direct top_ value.
        if (v.sym_id != aura::ast::INVALID_SYM && !name.empty() && eval_env.parent() == nullptr &&
            !is_void(*val)) {
            if (auto top_ci = top_env().lookup_cell_index(name);
                top_ci && *top_ci < cells_.size() &&
                cells_.load_slot(CellSlotId::from_size(*top_ci)) == *val) {
                auto& s = tls_top_cell_var_5066[tls_top_cell_next_5066++ & 15u];
                s.flat = f;
                s.flat_uid = f->name_res_uid();
                s.sym = v.sym_id;
                s.cap = eval_env.cap_snapshot().get();
                s.top_gen = top_bind_gen_.load(std::memory_order_relaxed);
                s.bind_n = top_env().bindings_symid().size();
                s.cells_n = cells_.size();
                s.flat_gen = f->generation();
                s.cell = static_cast<std::uint64_t>(*top_ci);
                s.is_direct = false;
            } else if (auto top_b = top_env().lookup_local_binding(name);
                       top_b && !is_cell(*top_b) && *top_b == *val) {
                auto& s = tls_top_cell_var_5066[tls_top_cell_next_5066++ & 15u];
                s.flat = f;
                s.flat_uid = f->name_res_uid();
                s.sym = v.sym_id;
                s.cap = eval_env.cap_snapshot().get();
                s.top_gen = top_bind_gen_.load(std::memory_order_relaxed);
                s.bind_n = top_env().bindings_symid().size();
                s.cells_n = cells_.size();
                s.flat_gen = f->generation();
                s.cell = 0;
                s.is_direct = true;
                s.direct_val = *val;
            }
        }
        return FlatStep::ret(*val);
    }
    std::string var_name(name);
    if (var_name.empty()) {
        var_name = std::format("<sym:{}>", v.sym_id);
    }
    // First-class primitive / ADT ctor when name is unbound
    // (Env::lookup steps 3–4; call-position also has prim path).
    {
        auto slot = primitives_.slot_for_name(var_name);
        if (slot != std::numeric_limits<std::size_t>::max()) {
            auto pv = make_primitive(slot);
            remember_resolved_var(current_id, v.sym_id, eval_env, pv);
            return FlatStep::ret(pv);
        }
        if (auto ctor = adt_runtime_.find_ctor(var_name))
            return FlatStep::ret(make_primitive(*ctor));
    }
    std::vector<std::string> candidates;
    {
        const Env* e = &eval_env;
        while (e) {
            for (auto& b : const_cast<Env&>(*e).bindings())
                candidates.push_back(b.first);
            e = e->parent();
        }
    }
    auto best = closest_match(var_name, candidates);
    // Issue #4796: stdlib-only name → actionable hint first.
    const auto std_hint = stdlib_only_unbound_hint(var_name);
    // Issue #79: source location from the offending node so the
    // error report includes line:col instead of just node[id:N].
    Diagnostic d(
        ErrorKind::UnboundVariable, std::move(var_name),
        aura::diag::SourceLocation{f->line(current_id), f->col(current_id), diag_fid_4916(f)},
        current_id);
    if (!std_hint.empty())
        d.with_suggestion(std::string(std_hint));
    else if (!best.empty())
        d.with_suggestion("did you mean '" + best + "'?");
    return FlatStep::ret(std::unexpected(std::move(d)));

    return FlatStep::fall();
}

Evaluator::FlatStep Evaluator::eval_flat_on_literalint_literalfloat_literalstring(
    EvalFlatCursor& cur, const aura::ast::NodeView& v, const Env& eval_env) {
    auto& p = cur.p;
    auto& current_id = cur.current_id;
    switch (v.tag) {
        case aura::ast::NodeTag::LiteralInt:
            // #t/#f have BoolLiteral marker — convert to Bool at runtime
            if (v.marker == aura::ast::SyntaxMarker::BoolLiteral)
                return FlatStep::ret(make_bool(v.int_value != 0));
            // Issue #4635 follow-up: `()` is the empty list, not fixnum 0.
            if (v.marker == aura::ast::SyntaxMarker::EmptyList)
                return FlatStep::ret(make_void());
            return FlatStep::ret(make_int_or_promote(v.int_value));
        case aura::ast::NodeTag::LiteralFloat: {
            // Issue #4524: intern the boxed literal per node
            // (bit-exact). Re-evaluating a float literal per loop
            // iteration allocated a fresh float-pool box every
            // time; the constant step of a named-let loop drove
            // half the interpreter's boxed-double churn (#4503).
            // Bit-pattern validation keeps mutate/tweak-literal
            // edits on the re-make path instead of serving a
            // stale box.
            types::EvalValue interned{};
            if (float_intern_by_node_.lookup(static_cast<std::uint32_t>(current_id), v.float_value,
                                             interned))
                return FlatStep::ret(interned);
            auto val = make_float(v.float_value);
            float_intern_by_node_.set(static_cast<std::uint32_t>(current_id), v.float_value, val);
            return FlatStep::ret(val);
        }
        case aura::ast::NodeTag::LiteralString:
            break;
        default:
            return FlatStep::fall();
    }
    // The empty string is the immortal heap slot 0. Check before the
    // per-SymId intern cache: a prelude/workspace intern may have cached a
    // different empty slot, and returning that would reintroduce #5431.
    if (p->resolve(v.sym_id).empty())
        return FlatStep::ret(make_string(0));
    // Issue #3401: happy-path string intern. std::string
    // construction + push_string_heap (#4543) on first use only.
    // Issue #3457: lookup by v.sym_id (dense), not hashed
    // string_view into the pool.
    {
        types::EvalValue cached{};
        if (string_intern_by_sym_.lookup(v.sym_id, cached))
            return FlatStep::ret(cached);
    }
    std::string_view raw_sv = p->resolve(v.sym_id);
    // Issue #4455: quoted symbols (≤6) live in short_str_cache_.
    // Assigning a fresh heap index here moved the next
    // (quote sym) off the slot bound earlier, so eq? became #f
    // after a same-text string literal. Reuse the quote slot.
    // emplace does not replace a key a quote already owns.
    // #4717: shared map; same recursive lock as the mint path.
    std::scoped_lock short_cache_lock(alloc_storage_lock_);
    if (raw_sv.size() <= 6) {
        if (auto it = short_str_cache_.find(raw_sv); it != short_str_cache_.end()) {
            string_intern_by_sym_.set(v.sym_id, it->second);
            return FlatStep::ret(it->second);
        }
    }
    aura::req_arena::GlobalAllocGuard global_intern_guard;
    std::string raw(raw_sv);
    auto sid = push_string_heap(std::move(raw));
    auto val = make_string(sid);
    string_intern_by_sym_.set(v.sym_id, val);
    if (raw_sv.size() <= 6)
        short_str_cache_.emplace(std::string(raw_sv), val);
    return FlatStep::ret(val);
}

Evaluator::FlatStep Evaluator::eval_flat_on_prim_value(EvalFlatCursor& cur,
                                                       const aura::ast::NodeView& v,
                                                       const Env& eval_env, const EvalResult& fn) {
    auto& f = cur.f;
    auto& p = cur.p;
    auto& current_env = cur.current_env;
    auto& current_id = cur.current_id;
    auto& tail_env = cur.tail_env;
    auto& tco_pinned = cur.tco_pinned;
    auto& tco = cur.tco;
    if (is_primitive(*fn)) {
        auto slot = as_primitive_slot(*fn);
        if (slot < primitives_.slot_count()) {
            auto prim = eval_env.lookup_primitive(primitives_.name_for_slot(slot));
            // Issue #4232: the env-level primitive table is caller-wired
            // after materialize_call_env (#145 Phase 2.3 contract —
            // "primitives_/cells_/pool_ are NOT set here ... the caller
            // wires them"). Helper eval envs built without that wiring
            // (serve-async Soft worldline select, soft_worldline_pick) made
            // this lookup return nullopt and the call degrade to
            // "cannot call: car / did you forget to define 'car'?" even
            // though the Variable fallback above had just resolved the
            // name from THIS full registry (slot_for_name). Fall back to
            // the same registry slot the prim value was manufactured
            // from: bare prim names stay callable in any eval env
            // regardless of env-table wiring. User shadowing is
            // unaffected — this handler only runs on a prim VALUE, and
            // the #2873 fast path still prefers env bindings ahead of it.
            if (!prim)
                prim = primitives_.slot_lookup_fast(slot);
            if (prim) {
                std::vector<EvalValue> args;
                TwPinMany pin_args(args);
                for (std::size_t i = 1; i < v.children.size(); ++i) {
                    auto ar = eval_flat(*f, *p, v.child(i), eval_env);
                    if (!ar)
                        return FlatStep::ret(ar);
                    args.push_back(*ar);
                }
                // Issue #441 / #1357: call count + render latency.
                // Null-owner fallback — see Variable primitive path above.
                Evaluator* prim_owner = eval_env.owner() != nullptr ? eval_env.owner() : this;
                const auto& pname = primitives_.name_for_slot(slot);
                // Issue #4690: a primitive value `while`.
                return FlatStep::ret(
                    finish_prim_call(pname, prim_owner->invoke_prim_with_telemetry(
                                                pname, args, [&]() { return (*prim)(args); })));
            }
        }
    }

    return FlatStep::fall();
}

Evaluator::FlatStep Evaluator::eval_flat_on_functor(EvalFlatCursor& cur,
                                                    const aura::ast::NodeView& v,
                                                    const Env& eval_env, const EvalResult& fn,
                                                    const aura::ast::NodeView& callee) {
    auto& f = cur.f;
    auto& p = cur.p;
    auto& current_env = cur.current_env;
    auto& current_id = cur.current_id;
    auto& tail_env = cur.tail_env;
    auto& tco_pinned = cur.tco_pinned;
    auto& tco = cur.tco;
    if (is_string(*fn) && as_string_idx(*fn) < string_heap_.size() &&
        string_at(as_string_idx(*fn)) == "%functor") {
        auto callee_v = f->get_core(v.child(0));
        if (callee_v.tag == aura::ast::NodeTag::Variable) {
            auto tpl_name = std::string(p->resolve(callee_v.sym_id));
            auto tpl_it = module_templates_.find(tpl_name);
            if (tpl_it != module_templates_.end()) {
                // 构建缓存 key: "template|arg1|arg2|..."
                std::string cache_key = tpl_name;
                for (std::size_t ki = 1; ki < v.children.size(); ++ki) {
                    auto kv = f->get_core(v.child(ki));
                    cache_key += "|";
                    if (kv.tag == aura::ast::NodeTag::Variable)
                        cache_key += std::string(p->resolve(kv.sym_id));
                    else
                        cache_key += "#" + std::to_string(v.child(ki));
                }
                auto cache_it = functor_instance_cache_.find(cache_key);
                if (cache_it != functor_instance_cache_.end()) {
                    return FlatStep::ret(types::make_module(cache_it->second));
                }

                // 使用 ModuleTemplate 中缓存的参数名（避免跨 FlatAST 扫描）
                auto& param_names = tpl_it->second.type_param_names;

                // 创建隔离环境
                Env mod_env(&eval_env);
                mod_env.set_primitives(&primitives_);


                // 绑定类型参数到环境（按原始参数名）
                for (std::size_t ai = 1; ai < v.children.size(); ++ai) {
                    auto arg_v = f->get_core(v.child(ai));
                    std::string pname = (ai - 1 < param_names.size())
                                            ? param_names[ai - 1]
                                            : (":T" + std::to_string(ai - 1));
                    if (arg_v.tag == aura::ast::NodeTag::Variable) {
                        // 类型参数：存为字符串（类型名）
                        auto type_name = std::string(p->resolve(arg_v.sym_id));
                        auto sidx = push_string_heap(type_name);
                        mod_env.bind(pname, make_string(sidx));
                    } else {
                        // 值参数：正常 eval
                        auto ar = eval_flat(*f, *p, v.child(ai), eval_env);
                        if (!ar)
                            return FlatStep::ret(ar);
                        mod_env.bind(pname, *ar);
                    }
                }

                // Capability requirement check
                if (!tpl_it->second.cap_require.empty()) {
                    // Find the capability argument
                    // Capability params are stored at the end of param_names
                    std::string provided_caps_str;
                    for (std::size_t ai = 1; ai < v.children.size(); ++ai) {
                        auto arg_v = f->get_core(v.child(ai));
                        std::string pname =
                            (ai - 1 < param_names.size()) ? param_names[ai - 1] : "";
                        // Check if this param is a cap param
                        bool is_cap_param = false;
                        for (auto& cp : tpl_it->second.cap_param_names) {
                            if (cp == pname) {
                                is_cap_param = true;
                                break;
                            }
                        }
                        if (is_cap_param) {
                            if (arg_v.tag == aura::ast::NodeTag::Variable) {
                                provided_caps_str = std::string(p->resolve(arg_v.sym_id));
                            } else if (arg_v.tag == aura::ast::NodeTag::LiteralString) {
                                provided_caps_str = "";
                            }
                        }
                    }
                    // Check if provided caps satisfy requirements
                    // Simple string matching: "FileReadWrite" contains "FileRead"
                    // and "FileWrite"
                    std::vector<std::string> missing;
                    for (auto& req : tpl_it->second.cap_require) {
                        bool found = false;
                        if (provided_caps_str.find(req) != std::string::npos)
                            found = true;
                        // Also check for "*" wildcard
                        if (provided_caps_str == "*")
                            found = true;
                        if (!found) [[unlikely]]
                            missing.push_back(req);
                    }
                    if (!missing.empty()) {
                        std::string err = "functor " + tpl_name + ": missing capabilities: ";
                        for (std::size_t mi = 0; mi < missing.size(); ++mi) {
                            if (mi > 0)
                                err += ", ";
                            err += missing[mi];
                        }
                        auto es = push_string_heap(err);
                        auto ev =
                            primitives_detail::push_error_cause(error_values_, make_string(es));
                        return FlatStep::ret(make_error(ev));
                    }
                }

                // Eval body by re-parsing the serialized source
                EvalResult last = make_void();
                TwPinResult pin_last(last);
                auto& body_src = tpl_it->second.body_source;
                if (!body_src.empty()) {
                    // Parse body as a begin block so all expressions become
                    // children
                    std::string wrapped = "(begin " + body_src + ")";
                    aura::ast::ASTArena body_arena;
                    auto body_alloc = body_arena.allocator();
                    aura::ast::StringPool body_pool(body_alloc);
                    aura::ast::FlatAST body_flat(body_alloc);
                    auto body_pr = aura::parser::parse_to_flat(wrapped, body_flat, body_pool);
                    if (body_pr.success && body_pr.root != aura::ast::NULL_NODE) {
                        body_flat.root = body_pr.root;
                        auto body_v = body_flat.get_core(body_flat.root);
                        if (body_v.tag == aura::ast::NodeTag::Begin) {
                            for (auto nid : body_v.children) {
                                auto br = eval_flat(body_flat, body_pool, nid, mod_env);
                                if (!br)
                                    return FlatStep::ret(br);
                                last = *br;
                            }
                        } else {
                            auto br = eval_flat(body_flat, body_pool, body_flat.root, mod_env);
                            if (!br)
                                return FlatStep::ret(br);
                            last = *br;
                        }
                    }
                }
                // 实例化后生成 .aura-type 签名
                // Extract export names from the body source
                std::vector<std::string> export_names;
                {
                    std::string scan_wrapped = "(begin " + body_src + ")";
                    aura::ast::ASTArena scan_arena;
                    auto scan_alloc = scan_arena.allocator();
                    aura::ast::StringPool scan_pool(scan_alloc);
                    aura::ast::FlatAST scan_flat(scan_alloc);
                    auto scan_pr = aura::parser::parse_to_flat(scan_wrapped, scan_flat, scan_pool);
                    if (scan_pr.success && scan_pr.root != aura::ast::NULL_NODE) {
                        scan_flat.root = scan_pr.root;
                        auto scan_v = scan_flat.get_core(scan_flat.root);
                        auto scan_children =
                            (scan_v.tag == aura::ast::NodeTag::Begin)
                                ? scan_v.children
                                : std::span<const aura::ast::NodeId>(&scan_flat.root, 1);
                        for (auto nid : scan_children) {
                            auto nv = scan_flat.get_core(nid);
                            if (nv.tag == aura::ast::NodeTag::Export) {
                                for (auto eid : nv.children) {
                                    auto ev = scan_flat.get_core(eid);
                                    if (ev.tag == aura::ast::NodeTag::Variable)
                                        export_names.push_back(
                                            std::string(scan_pool.resolve(ev.sym_id)));
                                }
                            }
                        }
                    }
                }
                if (!export_names.empty()) {
                    // 对实例化后的 body 做类型推断，生成实际签名
                    // Parse body source, type-check via TypeChecker, register
                    // signatures
                    aura::core::TypeRegistry tc_reg;
                    aura::compiler::TypeChecker functor_tc(tc_reg);
                    aura::diag::DiagnosticCollector tc_diag;

                    std::string tc_wrapped = "(begin " + body_src + ")";
                    aura::ast::ASTArena tc_arena;
                    auto tc_alloc = tc_arena.allocator();
                    aura::ast::StringPool tc_pool(tc_alloc);
                    aura::ast::FlatAST tc_flat(tc_alloc);
                    auto tc_pr = aura::parser::parse_to_flat(tc_wrapped, tc_flat, tc_pool);
                    aura::ast::NodeId tc_root = tc_pr.root;
                    if (tc_pr.success && tc_root != aura::ast::NULL_NODE) {
                        tc_flat.root = tc_root;
                        // Type-check the whole body to populate func types
                        functor_tc.infer_flat(tc_flat, tc_pool, tc_root, tc_diag);

                        // Scan body for export functions and extract their types
                        for (auto& en : export_names) {
                            std::string sig_key = cache_key + "/" + en;
                            if (declared_type_sigs_.find(sig_key) != declared_type_sigs_.end())
                                continue;

                            // Find the Define node for this export
                            bool found = false;
                            std::string type_str = "Any|Any";
                            for (aura::ast::NodeId nid = 0; nid < tc_flat.size(); ++nid) {
                                auto nv = tc_flat.get_core(nid);
                                if (nv.tag == aura::ast::NodeTag::Define &&
                                    nv.sym_id != aura::ast::INVALID_SYM &&
                                    std::string(tc_pool.resolve(nv.sym_id)) == en &&
                                    !nv.children.empty()) {
                                    // Re-infer the value expression to get its type
                                    auto val_type = functor_tc.infer_flat(tc_flat, tc_pool,
                                                                          nv.child(0), tc_diag);
                                    if (val_type.valid() && val_type.index > 0) {
                                        // Format as type signature
                                        auto fmt = tc_reg.format_type(val_type);
                                        if (!fmt.empty()) {
                                            // Convert from '->' to '|' format for
                                            // declared_type_sigs_
                                            auto pipe_pos = fmt.find(" -> ");
                                            if (pipe_pos != std::string::npos) {
                                                auto params = fmt.substr(0, pipe_pos);
                                                auto ret = fmt.substr(pipe_pos + 4);
                                                type_str = params + "|" + ret;
                                            } else {
                                                type_str = "|" + fmt;
                                            }
                                        }
                                    }
                                    found = true;
                                    break;
                                }
                            }

                            declared_type_sigs_[sig_key] = {.type_str = type_str,
                                                            .module_file = "%functor:" + tpl_name,
                                                            .resolved = found};
                        }
                    } else {
                        // Fallback: Any|Any (shouldn't happen since body was parsed
                        // earlier)
                        for (auto& en : export_names) {
                            std::string sig_key = cache_key + "/" + en;
                            if (declared_type_sigs_.find(sig_key) == declared_type_sigs_.end()) {
                                declared_type_sigs_[sig_key] = {.type_str = "Any|Any",
                                                                .module_file =
                                                                    "%functor:" + tpl_name,
                                                                .resolved = false};
                            }
                        }
                    }
                }

                return eval_flat_publish_functor_instance(cache_key, mod_env);
            }
        }
        return FlatStep::ret(make_void());
    }

    return FlatStep::fall();
}

Evaluator::FlatStep Evaluator::eval_flat_on_closure(EvalFlatCursor& cur,
                                                    const aura::ast::NodeView& v,
                                                    const Env& eval_env, const EvalResult& fn,
                                                    const aura::ast::NodeView& callee) {
    auto& f = cur.f;
    auto& p = cur.p;
    auto& current_env = cur.current_env;
    auto& current_id = cur.current_id;
    auto& tail_env = cur.tail_env;
    auto& tco_pinned = cur.tco_pinned;
    auto& tco = cur.tco;
    if (is_closure(*fn)) {
        auto cid = as_closure_id(*fn);
        // Check for foreign function (Issue #4532: the FFI
        // namespace bit; see apply_closure).
        if (types::is_ffi_closure_id(cid)) {
            // Dispatch FFI through apply_closure
            // (Issue #252: apply_closure increments
            // closure_calls_total + closure_ffi_calls
            // for the FFI branch — no double-count
            // here because eval_flat's FFI inline path
            // delegates the counter bumps to it.)
            // Issue #5838: a stack argument buffer (pinned) instead of a
            // heap vector per foreign call.
            TwSmallArgs cargs;
            if (v.children.size() > 1)
                cargs.reserve(v.children.size() - 1);
            for (std::size_t i = 0; i + 1 < v.children.size(); ++i) {
                auto ar = eval_flat(*f, *p, v.child(i + 1), eval_env);
                if (!ar)
                    return FlatStep::ret(ar);
                // Issue #5903: same as a primitive argument. Stop before
                // later arguments run and before apply_closure.
                if (is_error(*ar) && !is_string(*ar))
                    return FlatStep::ret(*ar);
                cargs.push_back(*ar);
            }
            auto result =
                apply_closure(cid, std::span<const EvalValue>(cargs.data(), cargs.size()));
            if (result)
                return FlatStep::ret(*result);
            // Issue #4690: the foreign call's body raised.
            // Do not replace that diagnostic with InvalidClosure.
            if (auto diag = take_pending_apply_diagnostic())
                return FlatStep::ret(std::unexpected(std::move(*diag)));
            if (auto msg = take_pending_user_arity()) {
                if (callee.tag == aura::ast::NodeTag::Variable)
                    prefer_user_arity_call_name(*msg, p->resolve(callee.sym_id));
                const auto line = f->line(current_id) == 0 ? 1u : f->line(current_id);
                const auto col = f->col(current_id) == 0 ? 1u : f->col(current_id);
                // Issue #5308: the IR depth guard parks its message on
                // the arity channel because the define bridge drops the
                // diagnostic. It is a stack limit, not an arity mismatch.
                const auto kind = msg->starts_with("recursion depth exceeded")
                                      ? ErrorKind::InternalError
                                      : ErrorKind::ArityMismatch;
                return FlatStep::ret(std::unexpected(Diagnostic{
                    kind, std::move(*msg), aura::diag::SourceLocation{line, col, diag_fid_4916(f)},
                    current_id}));
            }
            return FlatStep::ret(std::unexpected(
                Diagnostic{ErrorKind::InvalidClosure, "eval_flat: foreign call failed"}));
        }
        // Issue #3688: TW TCO inlines the body without
        // apply_closure — refuse here so persist-reject
        // cannot eval_flat a half-green Define.
        if (production_eval_flat_commit_readiness_refuse(
                static_cast<CompilerMetrics*>(compiler_metrics_)))
            return FlatStep::ret(eval_flat_commit_readiness_refused());
        // Issue #252: eval_flat's inline TW closure
        // call path does NOT go through apply_closure
        // (it inlines the body for TCO). Bump the
        // total + TW counter here so the snapshot is
        // consistent with apply_closure's other
        // entry points.
        if (compiler_metrics_) {
            note_tw_closure_call_5066(static_cast<CompilerMetrics*>(compiler_metrics_));
        }
        TwCallMeta cl;
        bool tw_closure = false;
        const auto closure_epoch = closures_apply_epoch();
        const auto tw_instance = instance_id();
        bool tw_cache_hit = false;
        bool tw_tier_ineligible = false;
        if (auto* slot = tw_meta_lookup_5066(tw_instance, cid, closure_epoch)) {
            copy_tw_meta_5066(cl, slot->cl);
            tw_closure = true;
            tw_cache_hit = true;
            tw_tier_ineligible = slot->tier_ineligible;
        } else {
            std::shared_lock<std::shared_mutex> rlock(
                closures_shards_[closures_shard_index(cid)].mu);
            auto it = closures_shards_[closures_shard_index(cid)].map.find(cid);
            if (it != closures_shards_[closures_shard_index(cid)].map.end()) {
                // Issue #3021: no bare TCO apply of
                // freed/tombstoned slots (scan_skip_freed
                // semantics). Stale-but-live still
                // inlines; force-drop uses apply_closure.
                if (!closure_apply_use_site_ok(it->second)) {
                    tw_meta_drop_cid_5066(tw_instance, cid);
                    note_tw_meta_probe_5066(*this, false);
                    return FlatStep::ret(std::unexpected(Diagnostic{
                        ErrorKind::InvalidClosure, "eval_flat: freed/tombstoned closure"}));
                }
                tw_meta_store_5066(tw_instance, cid, closure_epoch, it->second);
                if (auto* stored = tw_meta_lookup_5066(tw_instance, cid, closure_epoch))
                    copy_tw_meta_5066(cl, stored->cl);
                tw_closure = true;
            } else {
                tw_meta_drop_cid_5066(tw_instance, cid);
            }
        }
        note_tw_meta_probe_5066(*this, tw_cache_hit);
        if (!tw_closure) {
            // IR-produced closure (e.g. lambda arg to cached define).
            std::vector<EvalValue> cargs;
            TwPinMany pin_cargs(cargs);
            for (std::size_t i = 1; i < v.children.size(); ++i) {
                auto ar = eval_flat(*f, *p, v.child(i), eval_env);
                if (!ar)
                    return FlatStep::ret(ar);
                if (is_error(*ar))
                    return FlatStep::ret(ar);
                cargs.push_back(*ar);
            }
            // Issue #5561: eval-current installs an IR closure, so this call
            // never inlines a tree-walker body. A reloaded host slot still
            // runs here. A miss leaves the IR bridge, including after a
            // rebind has cleared the slot.
            if (callee.tag == aura::ast::NodeTag::Variable && aura_host_any_arity_noted()) {
                const auto host_name = std::string(p->resolve(callee.sym_id));
                if (auto host =
                        try_aot_host_slot(this, host_name.c_str(),
                                          std::span<const EvalValue>(cargs.data(), cargs.size())))
                    return FlatStep::ret(*host);
            }
            // Issue #5477 follow-up: a sibling rebind can erase/replace
            // the workspace closure between the callee lookup and this
            // apply. The arguments are already evaluated, so retry the
            // dispatch from the live variable cell without re-evaluating
            // them. The rebind may still be between its parse and its
            // eval-current install; yield and re-read the cell for a few
            // turns instead of giving up on the first same-id read. A real
            // invalid closure / arity error still leaves as before.
            std::optional<EvalValue> bridged;
            for (int attempt = 0;; ++attempt) {
                bridged = apply_closure(cid, cargs);
                if (bridged)
                    return FlatStep::ret(*bridged);
                // Issue #4690: an unbound name inside the bridge
                // body is not an invalid closure.
                if (auto diag = take_pending_apply_diagnostic())
                    return FlatStep::ret(std::unexpected(std::move(*diag)));
                if (attempt >= 7 || callee.tag != aura::ast::NodeTag::Variable)
                    break;
                std::this_thread::yield();
                auto fresh_fn = eval_flat(*f, *p, v.child(0), eval_env);
                if (!fresh_fn || !is_closure(*fresh_fn))
                    break;
                cid = as_closure_id(*fresh_fn);
            }
            if (auto diag = take_pending_apply_diagnostic())
                return FlatStep::ret(std::unexpected(std::move(*diag)));
            if (auto msg = take_pending_user_arity()) {
                // The IR define bridge drops call_closure's
                // diagnostic. The parked text says "lambda"
                // when the function was lowered unnamed.
                // Issue #5308: a recursion-depth message on this
                // channel is the IR stack limit, not a bad arity.
                if (callee.tag == aura::ast::NodeTag::Variable)
                    prefer_user_arity_call_name(*msg, p->resolve(callee.sym_id));
                const auto line = f->line(current_id) == 0 ? 1u : f->line(current_id);
                const auto col = f->col(current_id) == 0 ? 1u : f->col(current_id);
                const auto kind = msg->starts_with("recursion depth exceeded")
                                      ? ErrorKind::InternalError
                                      : ErrorKind::ArityMismatch;
                return FlatStep::ret(std::unexpected(Diagnostic{
                    kind, std::move(*msg), aura::diag::SourceLocation{line, col, diag_fid_4916(f)},
                    current_id}));
            }
            return FlatStep::ret(std::unexpected(
                Diagnostic{ErrorKind::InvalidClosure, "eval_flat: invalid closure"}));
        }
        // Issue #5477 follow-up: the closure was fetched from a cell that
        // a sibling rebind can replace between the fetch and this inline.
        // Register as a workspace body reader FIRST, then compare the
        // closure's build epoch with the live one. The writer bumps the
        // epoch before it may reuse a slot and consults the reader count
        // before reusing; the pair orders so at least one side observes
        // the other (a reader that loses fails closed before any body
        // node is read).
        if (cl.flat != nullptr && cl.flat == workspace_flat_ &&
            cl.workspace_epoch != Closure::kNoWorkspaceEpoch && !any_active_mutation_boundary() &&
            !eval_current_holds_shared_pin()) {
            bool just_registered = false;
            if (cur.ws_reader_flat != cl.flat) {
                aura::ast::FlatAST::enter_body_reader();
                cur.ws_reader_flat = cl.flat;
                just_registered = true;
            }
            if (just_registered &&
                cl.workspace_epoch != workspace_mutation_epoch_.load(std::memory_order_acquire)) {
                // Issue #5477 follow-up: the common case is a rebind that
                // landed between the callee lookup and this inline. Re-read
                // the callee cell and retry the call; arguments have not
                // been evaluated yet, so a retry is side-effect free. A
                // bounded recursive retry keeps a continuous rebind loop
                // from turning the whole caller body into a stale error.
                static thread_local int t_ws_inline_retry_5477 = 0;
                if (t_ws_inline_retry_5477 < 2) {
                    struct RetryPop {
                        int& depth;
                        ~RetryPop() { --depth; }
                    } retry_pop{t_ws_inline_retry_5477};
                    ++t_ws_inline_retry_5477;
                    auto fresh_fn = eval_flat(*f, *p, v.child(0), eval_env);
                    if (fresh_fn && is_closure(*fresh_fn)) {
                        TwPinResult pin_fresh(fresh_fn);
                        auto retried = eval_flat_on_closure(cur, v, eval_env, fresh_fn, callee);
                        if (retried.kind != FlatStep::Kind::Fall)
                            return retried;
                    }
                }
                if (just_registered) {
                    aura::ast::FlatAST::exit_body_reader();
                    cur.ws_reader_flat = nullptr;
                }
                return FlatStep::ret(std::unexpected(Diagnostic{
                    ErrorKind::StaleWorkspace,
                    "stale workspace: the definition changed before the call — retry the form "
                    "(or re-run (eval-current))"}));
            }
        }
        // Evaluate ALL args before overwriting tail_env.
        // Issue #3915: dotted rest used to eval after
        // materialize_call_env, which destroys the TCO
        // caller Env `eval_env` aliases (round-once's
        // `body` became unbound at agent:closed-loop-once).
        std::size_t named_count =
            cl.dotted && !cl.params.empty() ? cl.params.size() - 1 : cl.params.size();
        // Issue #4467: every argument is evaluated first.
        // A fixed-arity call with the wrong count is an error
        // at this call, before the body runs.
        // Issue #4599 follow-up: stack buffers for small calls.
        TwSmallArgs provided;
        if (v.children.size() > 1)
            provided.reserve(v.children.size() - 1);
        for (std::size_t i = 1; i < v.children.size(); ++i) {
            // Issue #4524: arm float-local for each named
            // parameter position — the argument node about
            // to be bound to a loop accumulator slot.
            FloatLocalArmGuard fl_arm{i - 1 < named_count ? v.child(i) : aura::ast::NULL_NODE};
            // Issue #5838 phase 2: same leaf argument fast path as the
            // primitive branch; expressions keep the recursive eval.
            types::EvalValue av{};
            const auto arg_id = v.child(i);
            if (!try_fast_call_arg(f, p, arg_id, eval_env, av)) {
                std::optional<EvalResult> hot_arg;
                if (arg_id < f->size() && f->tag(arg_id) == aura::ast::NodeTag::Call &&
                    f->node_gen_for(arg_id) == f->generation())
                    hot_arg = try_eval_flat_hot(*f, *p, arg_id, eval_env);
                if (hot_arg) {
                    if (!*hot_arg)
                        return FlatStep::ret(std::move(*hot_arg));
                    av = **hot_arg;
                } else {
                    auto ar = eval_flat(*f, *p, arg_id, eval_env);
                    if (!ar)
                        return FlatStep::ret(ar);
                    av = *ar;
                }
            }
            if (is_error(av))
                return FlatStep::ret(av);
            provided.push_back(std::move(av));
        }
        if (user_arity_mismatch(cl.params.size(), cl.dotted, provided.size())) {
            std::string arity_name = cl.name;
            if (arity_name.empty() && callee.tag == aura::ast::NodeTag::Variable)
                arity_name = std::string(p->resolve(callee.sym_id));
            const auto line = f->line(current_id) == 0 ? 1u : f->line(current_id);
            const auto col = f->col(current_id) == 0 ? 1u : f->col(current_id);
            return FlatStep::ret(std::unexpected(Diagnostic{
                ErrorKind::ArityMismatch,
                user_arity_message(arity_name, cl.params.size(), cl.dotted, provided.size()),
                aura::diag::SourceLocation{line, col, diag_fid_4916(f)}, current_id}));
        }
        // Issue #5838 phase 3/4: a leaf-bodied closure needs no call frame.
        // The workspace epoch check above already validated a workspace
        // body; a parameter read or integer literal has no effects. Linear
        // captures and a cross-package boundary keep the exact materialize
        // path so the contract and package-depth state stay visible.
        //
        // The fast return skips the frame, not the profile: note_call_current
        // and the callee arg lattice (#4568) are recorded exactly as the
        // frame path does before it binds. Without this a leaf define called
        // from a higher-order site reports entries=0 / arg0=none
        // (CI: test_type_feedback_4568) and the caller's call-target
        // lattice never sees the callee.
        if (!cl.dotted && cl.flat != nullptr && cl.linear_state == 0 &&
            !cl.must_deopt_before_next_call && cl.package_frame == 0 &&
            cl.body_id != aura::ast::NULL_NODE && cl.body_id < cl.flat->size()) {
            const auto note_leaf_feedback = [&]() {
                const auto nnote =
                    std::min(provided.size(), static_cast<std::size_t>(feedback::kMaxUserArgs));
                feedback_enter_call(cid, cl.name, provided.data(),
                                    static_cast<std::uint32_t>(nnote));
            };
            const auto body_tag = cl.flat->tag(cl.body_id);
            if (body_tag == aura::ast::NodeTag::Variable && cl.params.size() == provided.size()) {
                const auto bsym = cl.flat->sym_id(cl.body_id);
                for (std::size_t pi = 0; pi < cl.params.size(); ++pi) {
                    if (cl.params[pi] == bsym) {
                        if (!is_cell(provided[pi])) {
                            note_leaf_feedback();
                            return FlatStep::ret(provided[pi]);
                        }
                        break;
                    }
                }
            } else if (body_tag == aura::ast::NodeTag::LiteralInt) {
                note_leaf_feedback();
                const auto bmark = cl.flat->marker(cl.body_id);
                if (bmark == aura::ast::SyntaxMarker::BoolLiteral)
                    return FlatStep::ret(make_bool(cl.flat->int_val(cl.body_id) != 0));
                if (bmark == aura::ast::SyntaxMarker::EmptyList)
                    return FlatStep::ret(make_void());
                return FlatStep::ret(make_int_or_promote(cl.flat->int_val(cl.body_id)));
            }
        }
        // Issue #4682 (6b): opt-in native tier (exact; the
        // hook returns nullopt unless the native body ran
        // to a fixnum/bool result under its guards).
        // A tail self-call is already inside this closure. The file-mode
        // name resolve (#5491) and the host-slot lookup are two pool reads
        // per iteration, and the #4599 budget is exactly 8 of those with
        // no room left. The first entry still consults both; the TCO
        // back-edge does not (current_env == tco.env distinguishes a fresh
        // call from the back-edge).
        const bool tail_self = tco.live && tco.cid == cid && current_env == tco.env && !cl.dotted &&
                               !cl.must_deopt_before_next_call;
        if (!tail_self) {
            void* tw_tier_ctx = tw_tier_ctx_4682_;
            // Issue #3681/#5491: a file define's closure name is often empty;
            // the call head is the name the slot was frozen under. Use it for
            // the tier key so a file-mode hot define can reach the hook.
            // Issue #5838: the name is resolved only when the hook can run.
            const bool tier_armed = !tw_tier_ineligible && tw_tier_hook_4682_ &&
                                    tw_tier_ctx != nullptr && !cl.dotted &&
                                    !cl.must_deopt_before_next_call;
            std::string_view tw_tier_name = cl.name;
            if (tier_armed && tw_tier_name.empty() && callee.tag == aura::ast::NodeTag::Variable)
                tw_tier_name = p->resolve(callee.sym_id);
            if (tier_armed && !tw_tier_name.empty()) {
                if (auto tr = tw_tier_hook_4682_(
                        tw_tier_ctx, *fn, tw_tier_name, cl.flat, cl.pool, cl.body_id,
                        cl.lifetime_version,
                        std::span<const EvalValue>(provided.data(), provided.size())))
                    return FlatStep::ret(*tr);
            }
            // Issue #5561: a reloaded host slot runs before this path inlines
            // the body. A file define's closure name is often empty (#3681);
            // the call head is the name the slot was frozen under.
            // Issue #5838: no host arity noted means no slot can dispatch;
            // skip the name copy and the id-map lock.
            if (!cl.dotted && !cl.must_deopt_before_next_call && aura_host_any_arity_noted()) {
                std::string host_name = cl.name;
                if (host_name.empty() && callee.tag == aura::ast::NodeTag::Variable)
                    host_name = std::string(p->resolve(callee.sym_id));
                if (auto host = try_aot_host_slot(
                        this, host_name.c_str(),
                        std::span<const EvalValue>(provided.data(), provided.size())))
                    return FlatStep::ret(*host);
            }
        }
        // Issue #4599 follow-up: a non-dotted call uses the
        // evaluated argument buffer directly — the second
        // TwSmallArgs + pin pair was a pure copy.
        TwSmallArgs cargs_buf;
        std::span<EvalValue> cargs;
        if (!cl.dotted) {
            cargs = std::span<EvalValue>(provided.data(), named_count);
        }
        TwSmallArgs rest_args;
        if (cl.dotted) {
            cargs_buf.reserve(named_count);
            for (std::size_t i = 0; i < named_count && i < provided.size(); ++i)
                cargs_buf.push_back(std::move(provided[i]));
            cargs = std::span<EvalValue>(cargs_buf.data(), cargs_buf.size());
            if (!cl.params.empty()) {
                for (std::size_t i = named_count; i < provided.size(); ++i)
                    rest_args.push_back(std::move(provided[i]));
            }
        }
        // Issue #4568: note the caller target, then the
        // callee lattice, before bind_symid moves cargs.
        // TLS holds the row across the TCO continue.
        {
            const auto nnote =
                std::min(cargs.size(), static_cast<std::size_t>(feedback::kMaxUserArgs));
            feedback_enter_call(cid, cl.name, cargs.data(), static_cast<std::uint32_t>(nnote));
        }
        if (aura::perf_obs::alloc_sampling_enabled()) [[unlikely]] {
            std::string_view site = cl.name;
            if (site.empty() && callee.tag == aura::ast::NodeTag::Variable)
                site = p->resolve(callee.sym_id);
            aura::perf_obs::set_current_trampoline_site(site);
        }
        // Issue #4599: self-TCO reuses the frame. Pointers are
        // compared before any overwrite. A moved frame (pin)
        // cleared the stamp, so a dangling pointer is not read.
        bool reused = false;
        if (tco.live && !cl.dotted && tail_env.has_value() && current_env == &*tail_env &&
            current_env == tco.env && tco.cid == cid && cargs.size() == tco.n &&
            tco.n == named_count && tco.n <= 8 && cl.bridge_epoch == tco.bridge &&
            defuse_version_.load(std::memory_order_acquire) == tco.defuse &&
            env_generation_ == tco.env_gen && named_count <= cl.params.size()) {
            bool syms_ok = true;
            for (std::uint32_t i = 0; i < tco.n; ++i) {
                if (cl.params[i] != tco.syms[i]) {
                    syms_ok = false;
                    break;
                }
            }
            if (syms_ok) {
                reused = tail_env->overwrite_param_slots(
                    std::span<const aura::ast::SymId>(tco.syms, tco.n),
                    std::span<const types::EvalValue>(cargs.data(), cargs.size()));
            }
        }
        if (!reused) {
            // Drop the stamp before materialize re-enters eval.
            tco.live = false;
            bool fast_bound = false;
            if (!cl.dotted && cl.linear_state == 0 && cargs.size() == named_count &&
                named_count <= cl.params.size()) {
                if (tail_env.has_value() && current_env != &*tail_env) {
                    fast_bound = try_init_delegated_call_env(cl.call_env_view(), *tail_env);
                } else if (!tail_env.has_value()) {
                    tail_env.emplace();
                    fast_bound = try_init_delegated_call_env(cl.call_env_view(), *tail_env);
                    if (!fast_bound)
                        tail_env.reset();
                }
                if (fast_bound) {
                    tail_env->bind_params_symid_deferred(
                        std::span<const aura::ast::SymId>(cl.params.data(), named_count), cargs);
                }
            }
            if (!fast_bound) {
                tail_env = materialize_call_env(cl.call_env_view());
                tail_env->set_primitives(&primitives_);

                // Issue #145: set the pool so bind_symid can mirror
                if (cl.pool)
                    tail_env->set_pool(cl.pool);
                if (!cl.dotted && cl.linear_state == 0 && cargs.size() == named_count &&
                    named_count <= cl.params.size() && tail_env->bindings_symid().empty()) {
                    tail_env->bind_params_symid_deferred(
                        std::span<const aura::ast::SymId>(cl.params.data(), named_count), cargs);
                } else {
                    for (std::size_t i = 0; i < cargs.size(); ++i) {
                        tail_env->bind_symid_fast(cl.params[i], std::move(cargs[i]));
                    }
                    if (cl.dotted && !cl.params.empty()) {
                        // Issue #4733: the hot dotted-call spine used
                        // a raw unlocked push_back; two bodies could
                        // land on the same index (wrong rest list) or
                        // race the vector growth. mint_pair locks the
                        // size+append.
                        types::EvalValue rest = make_void();
                        for (std::size_t i = rest_args.size(); i > 0; --i) {
                            const auto pid =
                                mint_pair(rest_args[i - 1], rest, /*check_quota=*/false);
                            rest = make_pair(pid);
                        }
                        tail_env->bind_symid_fast(cl.params.back(), rest);
                    }
                }
            }
            bool can_stamp = !cl.dotted && named_count <= 8 && cargs.size() == named_count &&
                             tail_env->bindings_symid().size() == named_count &&
                             named_count <= cl.params.size();
            if (can_stamp) {
                const auto bs = tail_env->bindings_symid();
                const auto lin = tail_env->bindings_linear_ownership_state();
                for (std::size_t i = 0; i < named_count; ++i) {
                    if (bs[i].first != cl.params[i] ||
                        (i < lin.size() && lin[i] != linear_rt::Untracked)) {
                        can_stamp = false;
                        break;
                    }
                }
            }
            if (can_stamp) {
                tco.live = true;
                tco.cid = cid;
                tco.env = &*tail_env;
                tco.n = static_cast<std::uint32_t>(named_count);
                tco.bridge = cl.bridge_epoch;
                tco.defuse = defuse_version_.load(std::memory_order_acquire);
                tco.env_gen = env_generation_;
                for (std::size_t i = 0; i < named_count; ++i)
                    tco.syms[i] = cl.params[i];
            }
        }
        // Issue #5066: an integer named-let stays in a C++ loop. Sites are
        // installed from the AST on this entry, including the first one.
        // The loop snapshots captured integers for this call (#5297). A miss
        // keeps the TCO continue below, so the next iteration re-reads the
        // live frame (#5116) and a shadowed operator never runs as the
        // primitive. #5304: fibers share this loop. The site table is
        // thread-local.
        if (!cl.dotted && cl.body_id != aura::ast::NULL_NODE && cl.flat != nullptr &&
            tail_env.has_value()) {
            const auto* accel_pool = cl.pool != nullptr ? cl.pool : p;
            if (accel_pool != nullptr) {
                if (auto accelerated = try_named_let_int_loop_5066(
                        static_cast<CompilerMetrics*>(compiler_metrics_), top_bind_gen_, *tail_env,
                        *cl.flat, *accel_pool, cid, cl.params, cl.body_id))
                    return FlatStep::ret(std::move(*accelerated));
            }
        }
        // Issue #2871: true TCO for TW closure calls.
        // Previously `return eval_flat(body)` grew C stack per
        // hop; named-let (letrec→lambda) never hit IR TCOPass
        // and failed at MAX_C_STACK_DEPTH (~700). Self-rec
        // define paths often lower to IR (PendingCall) and
        // appeared TCO-safe while named-let did not.
        if (cl.body_id != aura::ast::NULL_NODE && cl.flat) {
            // Issue #4758: the continue below walks cl.flat after this
            // function returns and TwPinResult drops the closure id. A
            // sweep then erases an unreferenced (eval ...) closure and
            // ~FlatAST runs under the walk (tag still published, children_
            // already released). The frame holds the program until the
            // inlined body returns; an arena closure stores a null pin.
            cur.inline_eval_program = cl.program;
            f = cl.flat;
            if (cl.pool)
                p = cl.pool;
            // Issue #5342: the callee body visits its own flat's bucket.
            // Issue #4599/#4745: do NOT clear the let-kind memo here. It is
            // flat- and pool-scoped, and eval_flat_prepare_visit's
            // bind_sym_intern_pool / bind_float_intern_flat drop it when
            // this body really switches flat or pool; the top-level eval
            // clears it at c_stack_depth 0. Clearing on every same-flat
            // tail call made the game tick re-walk the same let bodies
            // (native profile: assemble_nodeview 10.4% self, ~9.4% of the
            // process under let_bind_kind_cached via FlatAST::get).
            name_res_enter(f, p);
            cur.direct_body_same_flat_pool = (f == cl.flat && p == cl.pool);
            current_env = &*tail_env;
            current_id = cl.body_id;
            // Issue #5700: the body runs after this returns. The owning
            // eval_flat_body pushes cl.package_frame before the next node.
            arm_inline_package(cl.package_frame);
            return FlatStep::cont();
        }
        return FlatStep::ret(make_void());
    }

    return FlatStep::fall();
}

Evaluator::FlatStep
Evaluator::eval_flat_on_primitive(EvalFlatCursor& cur, const aura::ast::NodeView& v,
                                  const Env& eval_env, const aura::ast::NodeView& callee,
                                  aura::ast::NodeId callee_id, const std::string* callee_name) {
    auto& f = cur.f;
    auto& p = cur.p;
    auto& current_env = cur.current_env;
    auto& current_id = cur.current_id;
    auto& tail_env = cur.tail_env;
    auto& tco_pinned = cur.tco_pinned;
    auto& tco = cur.tco;
    if (callee.tag == aura::ast::NodeTag::Variable) {
        // Issue #4599: a body-pool frame binding for this name
        // answers Env::lookup before the prim table can
        // (shadowing ⇒ prim stays nullopt either way). SymIds
        // are pool-local: the frame pool must be the call-site
        // pool and the string mirror aligned for the SymId hit
        // to agree with the name probe. top_ is excluded — its
        // ids are cross-pool. A prim-VALUED local keeps the
        // string prelude: the name may be a prim-table name,
        // and today's path then invokes the prim with the
        // try-face error handling the value-apply fallback
        // lacks.
        std::optional<types::EvalValue> callee_local;
        if (callee.sym_id != aura::ast::INVALID_SYM && eval_env.pool() == p && &eval_env != &top_ &&
            eval_env.binding_mirrors_aligned())
            callee_local = eval_env.local_symid_last(callee.sym_id);
        const bool callee_locally_bound = callee_local.has_value() && !is_primitive(*callee_local);
        std::optional<PrimFn> prim;
        std::string cname;
        bool known_not_prim = false;
        if (!callee_locally_bound) {
            // Issue #4599: per-node decision cache (host
            // only). A stored CallNoPrim skips the resolve +
            // string probes; a stored Prim slot reconstructs
            // the prim without them. Guards mirror the other
            // entries: sym, top generation, capture snapshot.
            if (aura::serve::g_current_fiber == nullptr &&
                callee.sym_id != aura::ast::INVALID_SYM && eval_env.binding_mirrors_aligned()) {
                const auto cc_uid = static_cast<std::uint32_t>(current_id);
                if (cc_uid < name_res_by_node().size()) {
                    const auto& cc = name_res_by_node()[cc_uid];
                    if (cc.sym == callee.sym_id && cc.top_gen == top_bind_gen_ &&
                        cc.cap == eval_env.cap_snapshot().get()) {
                        if (cc.kind == NameResEntry::Kind::Prim &&
                            cc.aux < primitives_.slot_count()) {
                            cname = primitives_.name_for_slot(cc.aux);
                            prim = primitives_.slot_lookup_fast(cc.aux);
                        } else if (cc.kind == NameResEntry::Kind::CallNoPrim) {
                            known_not_prim = true;
                        }
                    }
                }
            }
            // Issue #5740: fiber-safe primitive call cache. The host-only
            // NameResEntry path above stands down in a fiber body, so a
            // primitive callee was resolved through Env::lookup +
            // StringPool::intern on every call. A local shadow check keeps
            // (let ((+ ...)) ...) off the cache.
            if (!prim && !known_not_prim && callee.sym_id != aura::ast::INVALID_SYM &&
                eval_env.pool() == p && eval_env.binding_mirrors_aligned() &&
                !eval_env.local_symid_last(callee.sym_id)) {
                const auto tg = top_bind_gen_.load(std::memory_order_relaxed);
                const auto fg = f->generation();
                const void* cap = eval_env.cap_snapshot().get();
                for (std::size_t i = 0; i < 16; ++i) {
                    const auto& s = tls_prim_call_5066[i];
                    if (s.flat == f && s.flat_uid == f->name_res_uid() && s.node == current_id &&
                        s.sym == callee.sym_id && s.cap == cap && s.top_gen == tg &&
                        s.flat_gen == fg && s.slot < primitives_.slot_count()) {
                        cname = primitives_.name_for_slot(s.slot);
                        prim = primitives_.slot_lookup_fast(s.slot);
                        break;
                    }
                }
            }
            if (!prim && !known_not_prim) {
                // #223 follow-up: skip primitive lookup when
                // cname is empty (e.g. when sym_id was out of
                // bounds at the resolve() call). The
                // environment lookup below handles missing
                // names gracefully via nullopt.
                std::optional<types::EvalValue> bound;
                // Issue #5525: the caller already resolved this callee name.
                cname = callee_name ? *callee_name : std::string(p->resolve(callee.sym_id));
                if (!cname.empty()) {
                    bound = eval_env.lookup(cname);
                    // PrimitiveRef ⇒ unbound prim name (lookup fallback)
                    // or explicit prim value — use fast path.
                    // Cell / closure / other ⇒ user shadow — skip prim.
                    if (!bound || is_primitive(*bound))
                        prim = eval_env.lookup_primitive(cname);
                }
                // Issue #4599: record the not-a-prim decision
                // for the next visit. remember_call_no_prim
                // refuses prim-table names and top SymId
                // collisions.
                if (!prim) {
                    remember_call_no_prim(current_id, callee.sym_id, eval_env, bound, cname,
                                          v.children);
                }
            }
        }
        if (prim) {
            std::vector<EvalValue> args;
            TwPinMany pin_args(args);
            for (std::size_t i = 1; i < v.children.size(); ++i) {
                // Issue #5838 phase 2: a Variable/LiteralInt/LiteralFloat
                // argument is a leaf; answering it here skips the nested
                // eval_flat / prepare_visit / nodeview work for that
                // argument. Anything else stays on the exact recursive
                // path (overlay, capture, string, expression).
                types::EvalValue av{};
                if (!try_fast_call_arg(f, p, v.child(i), eval_env, av)) {
                    auto ar = eval_flat(*f, *p, v.child(i), eval_env);
                    if (!ar)
                        return FlatStep::ret(ar);
                    av = *ar;
                }
                // Propagate error values through normal eval
                // Note: is_string check prevents accidental collision
                // where make_string(idx) with odd idx matches is_ref/RefError
                // encoding
                // Issue #4456: display must print a primitive error
                // (float vector-ref index) and return void, so a
                // later form in the same begin still runs.
                // EXCEPT inside a try body: there the error-valued
                // argument must propagate so the catch fires
                // ((try (display (car ())) …) in the regression
                // net must print the handler's value).
                // Issue #4596: error? observes the value, in or
                // out of try. Other prims still propagate.
                if (is_error(av) && !is_string(av) && cname != "error?" &&
                    (cname != "display" || try_body_depth_ctx() > 0))
                    return FlatStep::ret(av);
                args.push_back(av);
            }
            // Issue #441 / #1357: call count + render latency telemetry.
            // Fall back to `this` when Env::owner_ is null (e.g. stack
            // Envs / module-inject paths that never set_owner). Calling
            // through a null owner SIGSEGVs in bump_primitive_call_count
            // (si_addr=0x730) — suite/poly_mutation_soundness + suite/gc
            // after (require ... all:). Mirrors materialize_call_env /
            // IR bridge set_owner pattern.
            Evaluator* prim_owner = eval_env.owner() != nullptr ? eval_env.owner() : this;
            // Issue #4599: record the call so the next iteration
            // skips get(). remember_prim_call refuses a local
            // shadow, so `(let ((+ ...)))` stays off the cache.
            const std::size_t slot = primitives_.slot_for_name(cname);
            if (cname != "if" && cname != "and" && cname != "or" &&
                slot < primitives_.slot_count() && slot <= 0xffffffffu && v.children.size() <= 8) {
                remember_prim_call(current_id, callee_id, callee.sym_id,
                                   static_cast<std::uint32_t>(slot), eval_env, v.children);
                // Issue #5740: fiber-safe fill (the host-only memo above
                // does not store for a fiber body).
                if (callee.sym_id != aura::ast::INVALID_SYM && eval_env.pool() == p &&
                    eval_env.binding_mirrors_aligned() &&
                    !eval_env.local_symid_last(callee.sym_id)) {
                    auto& pc = tls_prim_call_5066[tls_prim_call_next_5066++ & 15u];
                    pc.flat = f;
                    pc.flat_uid = f->name_res_uid();
                    pc.node = current_id;
                    pc.sym = callee.sym_id;
                    pc.cap = eval_env.cap_snapshot().get();
                    pc.top_gen = top_bind_gen_.load(std::memory_order_relaxed);
                    pc.flat_gen = f->generation();
                    pc.slot = static_cast<std::uint32_t>(slot);
                    pc.nchild = static_cast<std::uint8_t>(v.children.size());
                    for (std::uint8_t ci = 0; ci < pc.nchild; ++ci)
                        pc.child[ci] = v.children[ci];
                }
            }
            const bool slot_here = prim_owner == this && slot < primitives_.slot_count();
            // Issue #4524: interpreter float-local fast path.
            // At an armed TCO backedge argument position, a
            // 2-operand + - * with a float operand computes
            // the raw double directly — fixnum-first
            // single-branch classification (#2259/#4524 hot
            // tests), same seed and operation order as
            // arithmetic_sum/sub/mul_pure (bit-exact) — and
            // materializes one fresh immutable box at the
            // env-boundary rebox. Everything else falls
            // through to the generic primitive below:
            // both-fixnum results allocate nothing through
            // make_int, and overflow / non-number semantics
            // stay exactly on the generic path.
            if (v.children.size() == 3 && g_float_local_arm.matches(current_id) &&
                (cname == "+" || cname == "-" || cname == "*")) {
                const EvalValue& x = args[0];
                const EvalValue& y = args[1];
                const bool xi = is_int(x); // fixnum-first (#4524)
                const bool yi = is_int(y);
                const bool xf = !xi && is_float(x);
                const bool yf = !yi && is_float(y);
                if ((xi || xf) && (yi || yf) && (xf || yf)) {
                    const double dx = xf ? as_float(x) : static_cast<double>(as_int(x));
                    const double dy = yf ? as_float(y) : static_cast<double>(as_int(y));
                    double r = 0.0;
                    if (cname[0] == '+') {
                        r = 0.0 + dx; // sum_pure seed: (0.0 + x) + y
                        r = r + dy;
                    } else if (cname[0] == '*') {
                        r = 1.0 * dx; // mul_pure seed: (1.0 * x) * y
                        r = r * dy;
                    } else {
                        r = dx - dy; // sub_pure: r = x; r -= y
                    }
                    if (slot_here)
                        return FlatStep::ret(prim_owner->invoke_prim_with_telemetry_at(
                            cname, slot, [&]() { return make_float(r); }));
                    return FlatStep::ret(prim_owner->invoke_prim_with_telemetry(
                        cname, [&]() { return make_float(r); }));
                }
            }
            // Issue #4690: closure-form while parks the thunk diagnostic.
            // Issue #5190: the slot-cached path calls _at directly, so the
            // argument-taking overload would miss it. One push covers both.
            const bool track_hash = (cname == "hash-set!" || cname == "hash-remove!") &&
                                    !args.empty() && is_hash(args[0]);
            if (track_hash)
                aura_hash_mutate_operand_push(args[0].val);
            struct HashOperandPop {
                bool on;
                ~HashOperandPop() {
                    if (on)
                        aura_hash_mutate_operand_pop();
                }
            } hash_operand_pop{track_hash};
            // Issue #5195: same for the vector writers. This is the hot
            // tree-walker face (a module function call); the argument-taking
            // overload covers eval_data_as_code. 1 = a vector this evaluator
            // has not published into a workspace.
            const bool track_vec = (cname == "vector-set!" || cname == "vector-fill!") &&
                                   !args.empty() && is_vector(args[0]);
            if (track_vec)
                aura_vector_mutate_operand_push(
                    prim_owner->vector_is_workspace_reachable(
                        static_cast<std::size_t>(as_vector_idx(args[0])))
                        ? 0
                        : 1);
            struct VectorOperandPop {
                bool on;
                ~VectorOperandPop() {
                    if (on)
                        aura_vector_mutate_operand_pop();
                }
            } vector_operand_pop{track_vec};
            auto prim_result = [&]() {
                if (slot_here)
                    return prim_owner->invoke_prim_with_telemetry_at(
                        cname, slot, [&]() { return (*prim)(args); });
                return prim_owner->invoke_prim_with_telemetry(cname,
                                                              [&]() { return (*prim)(args); });
            }();
            // Issue #4855: remember the form that produced an
            // error value so the located diagnostic points at
            // the failing form, not the outermost call. The
            // FIRST producer wins (the innermost form).
            if (is_error(prim_result) && !is_string(prim_result)) {
                const auto line = f->line(current_id) == 0 ? 1u : f->line(current_id);
                const auto col = f->col(current_id) == 0 ? 1u : f->col(current_id);
                // The cause store is THIS evaluator's
                // (primitives_ writes into error_values_), so
                // the location table is this one too.
                note_error_location(prim_result,
                                    aura::diag::SourceLocation{line, col, diag_fid_4916(f)});
            }
            return FlatStep::ret(finish_prim_call(cname, prim_result));
        }
    }

    return FlatStep::fall();
}

Evaluator::FlatStep Evaluator::eval_flat_on_and_or(EvalFlatCursor& cur,
                                                   const aura::ast::NodeView& v,
                                                   const Env& eval_env,
                                                   const aura::ast::NodeView& callee) {
    // and/or: short-circuit evaluation (not eager arg eval)
    auto& f = cur.f;
    auto& p = cur.p;
    auto& current_env = cur.current_env;
    auto& current_id = cur.current_id;
    auto& tail_env = cur.tail_env;
    auto& tco_pinned = cur.tco_pinned;
    auto& tco = cur.tco;
    if (callee.tag == aura::ast::NodeTag::Variable) {
        // Issue #4599: set when the per-node cache already
        // vouches the callee is not and/or — the resolve and
        // the name compares below are skipped.
        bool sc_known_not = false;
        // Issue #4599: cached short-circuit shape — the hot
        // visit skips the pool resolve + std::string entirely.
        // The entry carries no env guards (see
        // remember_short_circuit); child validity is re-checked
        // against the live flat size.
        if (aura::serve::g_current_fiber == nullptr && callee.sym_id != aura::ast::INVALID_SYM) {
            const auto sc_uid = static_cast<std::uint32_t>(current_id);
            if (sc_uid < name_res_by_node().size()) {
                // Issue #5309: copy the entry. A recursive operand of
                // this same and/or records further name-cache rows and
                // can reallocate the vector. A reference into it then
                // names some other form: the file's first define, or
                // the require that loaded a std function on the way.
                const auto sc = name_res_by_node()[sc_uid];
                if (sc.kind == NameResEntry::Kind::CallNoPrim && sc.sym == callee.sym_id &&
                    sc.top_gen == top_bind_gen_ && sc.cap == eval_env.cap_snapshot().get()) {
                    // Issue #4599: the stored not-a-prim
                    // decision also vouches "not and/or" —
                    // skip this block's pool resolve; the prim
                    // prelude below consults the same entry.
                    sc_known_not = true;
                } else if (sc.kind == NameResEntry::Kind::ShortCircuit && sc.sym == callee.sym_id &&
                           sc.top_gen == top_bind_gen_ && sc.nchild >= 1 &&
                           sc.nchild <= sc.child.size()) {
                    bool sc_ok = true;
                    for (std::uint8_t sci = 0; sci < sc.nchild; ++sci) {
                        if (sc.child[sci] >= f->size()) {
                            sc_ok = false;
                            break;
                        }
                    }
                    if (sc_ok) {
                        const bool sc_and = sc.aux != 0;
                        // ShortCircuit branch
                        for (std::uint8_t sci = 0; sci + 1 < sc.nchild; ++sci) {
                            auto ar = eval_flat(*f, *p, sc.child[sci], eval_env);
                            if (!ar)
                                return FlatStep::ret(ar);
                            // Issue #4735: an error value in a
                            // non-last clause is not a truth
                            // value — it leaves and/or the way a
                            // leading error leaves begin (#2570),
                            // so try/catch sees it.
                            if (is_error(*ar) && !is_string(*ar))
                                return FlatStep::ret(ar);
                            if (sc_and ? !is_truthy(*ar) : is_truthy(*ar))
                                return FlatStep::ret(*ar);
                        }
                        current_id = sc.child[sc.nchild - 1];
                        return FlatStep::cont();
                    }
                }
            }
        }
        // Issue #4599: a cached CallNoPrim decision for
        // this node answers the and/or question — no resolve.
        if (!sc_known_not) {
            auto cname = std::string(p->resolve(callee.sym_id));
            if (cname == "and" && v.children.size() >= 2) {
                // Issue #4599: record the clause ids so the next
                // visit resolves nothing.
                if (aura::serve::g_current_fiber == nullptr)
                    remember_short_circuit(current_id, callee.sym_id, true, v.children.subspan(1));
                // Issue #4454: short-circuit the prefix, tail-call
                // the last clause. (and) with no args does not
                // enter (children.size() < 2).
                for (std::size_t ci = 1; ci + 1 < v.children.size(); ++ci) {
                    auto ar = eval_flat(*f, *p, v.child(ci), eval_env);
                    if (!ar)
                        return FlatStep::ret(ar);
                    // Issue #4735: a primitive type error is an
                    // error VALUE; truthiness must not swallow
                    // it in a non-last clause (the last clause
                    // is tail-called and already propagates).
                    if (is_error(*ar) && !is_string(*ar))
                        return FlatStep::ret(ar);
                    if (!is_truthy(*ar))
                        return FlatStep::ret(*ar);
                }
                current_id = v.child(v.children.size() - 1);
                return FlatStep::cont();
            }
            if (cname == "or" && v.children.size() >= 2) {
                // Issue #4599: same clause caching as `and`.
                if (aura::serve::g_current_fiber == nullptr)
                    remember_short_circuit(current_id, callee.sym_id, false, v.children.subspan(1));
                // Issue #4454: same tail-call for the last clause.
                for (std::size_t ci = 1; ci + 1 < v.children.size(); ++ci) {
                    auto ar = eval_flat(*f, *p, v.child(ci), eval_env);
                    if (!ar)
                        return FlatStep::ret(ar);
                    // Issue #4735: same error-value face as the
                    // and prefix loop — an error is not a
                    // short-circuit value.
                    if (is_error(*ar) && !is_string(*ar))
                        return FlatStep::ret(ar);
                    if (is_truthy(*ar))
                        return FlatStep::ret(*ar);
                }
                current_id = v.child(v.children.size() - 1);
                return FlatStep::cont();
            }
        }
    }

    return FlatStep::fall();
}

Evaluator::FlatStep Evaluator::eval_flat_on_try(EvalFlatCursor& cur, const aura::ast::NodeView& v,
                                                const Env& eval_env, const std::string& cname,
                                                const aura::ast::NodeView& callee) {
    auto& f = cur.f;
    auto& p = cur.p;
    auto& current_env = cur.current_env;
    auto& current_id = cur.current_id;
    auto& tail_env = cur.tail_env;
    auto& tco_pinned = cur.tco_pinned;
    auto& tco = cur.tco;
    if (cname == "try" && v.children.size() >= 2) {
        auto body_id = v.child(1);
        // Issue #4456 vs try-catch contract: mark the body
        // so display's arg-error consumption is suspended
        // here — the error must reach this try's catch.
        ++try_body_depth_ctx();
        struct TryBodyScope : ::aura::core::NoCopy {
            int& d;
            ~TryBodyScope() { --d; }
        } try_body_scope{{}, try_body_depth_ctx()};
        // Issue #4838: the try body must NOT arm the
        // file-diag rewrite. Under a closure/fiber body
        // no outer eval has armed a root, so the first
        // nested eval used to stringify the raised value
        // into "L:C: type error: ..." before this catch
        // could bind it. Keep the Error value (symbol /
        // hash / message cause) for the handler.
        auto result = eval_flat(*f, *p, body_id, eval_env,
                                /*allow_file_diag_arm=*/false);
        if (result && !is_error(*result)) {
            // Body succeeded — return result as-is
            return FlatStep::ret(result);
        }
        // Body failed: either error value (is_error) or unexpected
        // Diagnostic (unbound / arity / …). Issue #2567: bind a
        // *first-class* payload so (catch (e) … e …) works.
        // RefError values short-circuit as Call args (is_error
        // propagation), so bind the cause string / Diagnostic
        // message — usable with display, string?, list, cons.
        if (v.children.size() < 3)
            return FlatStep::ret(result); // no catch — propagate as-is
        EvalValue err_val;
        if (result && is_error(*result) && !is_string(*result)) {
            // Prefer the stored cause (often a string from (error …)).
            const auto eidx = as_error_idx(*result);
            if (eidx < error_values_.size())
                err_val = error_values_[eidx];
            else
                err_val = *result;
        } else if (result) {
            err_val = *result; // non-error truthy failure edge
        } else {
            // unexpected Diagnostic → string message (first-class)
            auto sidx = push_string_heap(result.error().format());
            err_val = make_string(sidx);
        }
        for (std::size_t ci = 2; ci < v.children.size(); ++ci) {
            auto catch_id = v.child(ci);
            auto cv = f->get_core(catch_id);
            if (cv.tag == aura::ast::NodeTag::Call) {
                auto catch_fn = f->get_core(cv.child(0));
                if (catch_fn.tag == aura::ast::NodeTag::Variable &&
                    std::string(p->resolve(catch_fn.sym_id)) == "catch") {
                    // Issue #4594: (catch EXPR) has no binder. Evaluate
                    // EXPR in the enclosing env. (catch (var) handler)
                    // and (catch var handler) stay at size >= 3.
                    if (cv.children.size() == 2)
                        return FlatStep::ret(eval_flat(*f, *p, cv.child(1), eval_env,
                                                       /*allow_file_diag_arm=*/false));
                    // (catch (var) handler) — child[0]=catch, child[1]=(var),
                    // child[2]=handler
                    // Also accept (catch var handler) bare Variable binding.
                    if (cv.children.size() < 3)
                        return FlatStep::cont();
                    auto var_form = f->get_core(cv.child(1));
                    std::string var_name;
                    if (var_form.tag == aura::ast::NodeTag::Call && var_form.children.size() >= 1) {
                        // (var) form — Call with Variable callee
                        auto var_node = f->get_core(var_form.child(0));
                        if (var_node.tag == aura::ast::NodeTag::Variable)
                            var_name = std::string(p->resolve(var_node.sym_id));
                    } else if (var_form.tag == aura::ast::NodeTag::Variable) {
                        // bare var form: (catch e handler)
                        var_name = std::string(p->resolve(var_form.sym_id));
                    }
                    // Bind error value to var and evaluate the handler.
                    Env catch_env(&eval_env);
                    catch_env.set_primitives(&primitives_);
                    catch_env.set_owner(this);
                    if (p)
                        catch_env.set_pool(p);
                    // Issue #2567: always bind when we have a name
                    // (Diagnostic failures previously skipped bind).
                    if (!var_name.empty())
                        catch_env.bind(var_name, err_val);
                    // Issue #5839: catch_env lives on this C++ frame and no
                    // walker frame names it: the handler's eval_flat registers
                    // it only until its first tail call swaps current_env to
                    // the callee frame. A fresh message string bound to the
                    // var was then unreachable while the handler allocated,
                    // and its slot was reused. Root the bound value for the
                    // whole handler sequence.
                    const EvalResult err_root(err_val);
                    TwPinResult pin_err_5839(err_root);
                    // Issue #5672: a catch clause's body is a sequence,
                    // like begin. Only child(2) used to run, silently
                    // dropping every later form. Evaluate all of them;
                    // a non-final first-class error aborts the sequence
                    // the same way begin does.
                    EvalResult last = EvalResult(make_void());
                    for (std::size_t hi = 2; hi < cv.children.size(); ++hi) {
                        last = eval_flat(*f, *p, cv.child(hi), catch_env,
                                         /*allow_file_diag_arm=*/false);
                        if (!last || (is_error(*last) && !is_string(*last)))
                            return FlatStep::ret(std::move(last));
                    }
                    // Issue #4838: a handler that raises
                    // again keeps that value for the
                    // joiner (fiber.rethrow-in-handler).
                    return FlatStep::ret(std::move(last));
                }
            }
        }
        // No matching catch — propagate original failure
        return FlatStep::ret(result);
    }

    return FlatStep::fall();
}

// Issue #5730: (guard (var clause...) body...) evaluated from the caller's
// AST. A legacy defmacro expansion loses caller locals (identifiers become
// strings), so a guard wrapping a blocking tcp-recv inside a fiber dropped
// the connection. This mirrors eval_flat_on_try and evaluates the clause
// tests/bodies with the caller's Variables intact.
Evaluator::FlatStep Evaluator::eval_flat_on_guard(EvalFlatCursor& cur, const aura::ast::NodeView& v,
                                                  const Env& eval_env, const std::string& cname,
                                                  const aura::ast::NodeView& callee) {
    auto& f = cur.f;
    auto& p = cur.p;
    (void)callee;
    if (cname != "guard" || v.children.size() < 2)
        return FlatStep::fall();
    if (v.child(1) >= f->size())
        return FlatStep::fall();
    auto spec = f->get(v.child(1));
    if (spec.children.empty())
        return FlatStep::fall();
    std::string var_name;
    auto var_node = f->get(spec.child(0));
    if (var_node.tag == aura::ast::NodeTag::Variable)
        var_name = std::string(p->resolve(var_node.sym_id));
    // Body sequence; any non-error value is the guard result.
    EvalResult result = make_void();
    for (std::size_t bi = 2; bi < v.children.size(); ++bi) {
        result = eval_flat(*f, *p, v.child(bi), eval_env);
        if (!result)
            break;
        if (is_error(*result))
            break;
    }
    if (result && !is_error(*result))
        return FlatStep::ret(result);
    EvalValue err_val;
    if (result && is_error(*result) && !is_string(*result)) {
        const auto eidx = as_error_idx(*result);
        if (eidx < error_values_.size())
            err_val = error_values_[eidx];
        else
            err_val = *result;
    } else if (result) {
        err_val = *result;
    } else {
        auto sidx = push_string_heap(result.error().format());
        err_val = make_string(sidx);
    }
    Env catch_env(&eval_env);
    catch_env.set_primitives(&primitives_);
    catch_env.set_owner(this);
    if (p)
        catch_env.set_pool(p);
    if (!var_name.empty())
        catch_env.bind(var_name, err_val);
    // Issue #5839: same as eval_flat_on_try — no walker frame names the
    // stack catch_env once a clause tail-calls, so root the bound value.
    const EvalResult err_root(err_val);
    TwPinResult pin_err_5839(err_root);
    for (std::size_t ci = 1; ci < spec.children.size(); ++ci) {
        auto clause = f->get(spec.child(ci));
        if (clause.children.empty())
            continue;
        auto test_node = f->get(clause.child(0));
        const bool is_else = test_node.tag == aura::ast::NodeTag::Variable &&
                             std::string(p->resolve(test_node.sym_id)) == "else";
        if (!is_else) {
            auto test = eval_flat(*f, *p, clause.child(0), catch_env);
            if (!test)
                return FlatStep::ret(test);
            if (is_error(*test))
                return FlatStep::ret(test);
            if (!is_truthy(*test))
                continue;
        }
        EvalResult last = make_void();
        for (std::size_t hi = 1; hi < clause.children.size(); ++hi) {
            last = eval_flat(*f, *p, clause.child(hi), catch_env);
            if (!last)
                return FlatStep::ret(last);
            if (is_error(*last))
                return FlatStep::ret(last);
        }
        return FlatStep::ret(last);
    }
    return FlatStep::ret(result);
}

Evaluator::FlatStep Evaluator::eval_flat_on_while(EvalFlatCursor& cur, const aura::ast::NodeView& v,
                                                  const Env& eval_env, const std::string& cname,
                                                  const aura::ast::NodeView& callee) {
    auto& f = cur.f;
    auto& p = cur.p;
    auto& current_env = cur.current_env;
    auto& current_id = cur.current_id;
    auto& tail_env = cur.tail_env;
    auto& tco_pinned = cur.tco_pinned;
    auto& tco = cur.tco;
    if (cname == "while" && v.children.size() >= 3) {
        // Check if args are Lambda nodes (EDSL while with closures)
        // In that case, fall through to primitive dispatch instead
        auto c1_node = v.child(1) < f->size() ? f->get_core(v.child(1)) : v;
        auto c2_node = v.child(2) < f->size() ? f->get_core(v.child(2)) : v;
        if (c1_node.tag != aura::ast::NodeTag::Lambda &&
            c2_node.tag != aura::ast::NodeTag::Lambda) {
            // Issue #2571: education-mode warning — agents copy
            // nested-for patterns using (define counter 0) inside
            // the while body. Prefer outer (define x 0) + (set! x 0)
            // each iteration. (define) rebinds/reassigns the cell
            // when already bound, but multi-define + set! previously
            // could freeze counters; warn once per process.
            {
                static std::atomic<bool> warned_define_in_while{false};
                if (!warned_define_in_while.load(std::memory_order_relaxed)) {
                    std::function<bool(aura::ast::NodeId)> has_define =
                        [&](aura::ast::NodeId nid) -> bool {
                        if (nid == aura::ast::NULL_NODE || nid >= f->size())
                            return false;
                        auto nv = f->get_core(nid);
                        if (nv.tag == aura::ast::NodeTag::Define)
                            return true;
                        for (auto c : nv.children)
                            if (has_define(c))
                                return true;
                        return false;
                    };
                    // Issue #4466: a define in a later body form
                    // still warns. The single-body begin still hits.
                    bool found_define = false;
                    for (std::size_t bi = 2; bi < v.children.size() && !found_define; ++bi)
                        found_define = has_define(v.child(bi));
                    if (found_define && !warned_define_in_while.exchange(true)) {
                        std::println(std::cerr, "warning: (define …) inside (while …) body "
                                                "(Issue #2571). Loop counters should usually be "
                                                "outer-define + (set! name …) each iteration; "
                                                "inner define is easy to misread as "
                                                "per-iteration init from other languages.");
                    }
                }
            }
            while (true) {
                // Issue #4568: back-edge budget. Cooled
                // rows leave a TLS flag check.
                feedback::note_loop_edge();
                auto cond_result = eval_flat(*f, *p, v.child(1), eval_env);
                if (!cond_result)
                    return FlatStep::ret(cond_result);
                // Issue #4619: an error value as the test is
                // not a truth value — it leaves the loop the
                // way begin lets an error leave (#2570).
                // Treating it as true ran the loop forever.
                if (is_error(*cond_result))
                    return FlatStep::ret(cond_result);
                if (!is_truthy(*cond_result))
                    break;
                // Issue #4466: implicit begin. An unexpected
                // diagnostic still aborts. Issue #4619: an
                // error value does too — it is not a body
                // result the loop may drop.
                for (std::size_t bi = 2; bi < v.children.size(); ++bi) {
                    auto body_result = eval_flat(*f, *p, v.child(bi), eval_env);
                    if (!body_result)
                        return FlatStep::ret(body_result);
                    if (is_error(*body_result))
                        return FlatStep::ret(body_result);
                }
            }
            return FlatStep::ret(make_void());
        }
    }

    return FlatStep::fall();
}

Evaluator::FlatStep Evaluator::eval_flat_on_check_capability(EvalFlatCursor& cur,
                                                             const aura::ast::NodeView& v,
                                                             const Env& eval_env,
                                                             const std::string& cname) {
    auto& f = cur.f;
    auto& p = cur.p;
    auto& current_env = cur.current_env;
    auto& current_id = cur.current_id;
    auto& tail_env = cur.tail_env;
    auto& tco_pinned = cur.tco_pinned;
    auto& tco = cur.tco;
    if (cname == "check-capability" && v.children.size() >= 2) {
        auto arg_result = eval_flat(*f, *p, v.child(1), eval_env);
        if (!arg_result)
            return FlatStep::ret(arg_result);
        std::string cap_name;
        if (is_string(*arg_result)) {
            auto sidx = as_string_idx(*arg_result);
            if (sidx < string_heap_.size())
                cap_name = string_at(sidx);
        }
        auto val = eval_env.lookup("%cap:" + cap_name);
        return FlatStep::ret(val.has_value() ? make_bool(true) : make_bool(false));
    }

    return FlatStep::fall();
}

Evaluator::FlatStep Evaluator::eval_flat_on_with_capability(EvalFlatCursor& cur,
                                                            const aura::ast::NodeView& v,
                                                            const Env& eval_env,
                                                            const std::string& cname) {
    auto& f = cur.f;
    auto& p = cur.p;
    auto& current_env = cur.current_env;
    auto& current_id = cur.current_id;
    auto& tail_env = cur.tail_env;
    auto& tco_pinned = cur.tco_pinned;
    auto& tco = cur.tco;
    if (cname == "with-capability" && v.children.size() >= 2) {
        auto cap_id = v.child(1);
        auto cap_result = eval_flat(*f, *p, cap_id, eval_env);
        if (!cap_result)
            return FlatStep::ret(cap_result);
        // Extract capability name(s)
        std::vector<std::string> caps;
        if (is_string(*cap_result)) {
            auto sidx = as_string_idx(*cap_result);
            if (sidx < string_heap_.size())
                caps.push_back(string_at(sidx));
        } else if (is_pair(*cap_result)) {
            auto cidx = as_pair_idx(*cap_result);
            while (cidx < pairs_.size()) {
                const Pair pr = pairs_.load_slot(PairSlotId::from_size(cidx));
                if (is_string(pr.car)) {
                    auto sidx2 = as_string_idx(pr.car);
                    if (sidx2 < string_heap_.size())
                        caps.push_back(string_at(sidx2));
                }
                break;
            }
        }
        // Create child env with %cap:name bindings
        tail_env.emplace(&eval_env);
        tail_env->set_primitives(&primitives_);

        for (auto& cap : caps)
            tail_env->bind("%cap:" + cap, make_bool(true));
        // Push to capability_stack_ for capability-stack readout.
        // Issue #4058: lexical scope only — never an
        // authorization oracle (has_capability does not
        // scan this stack).
        capability_stack_.push_back(caps);
        // Evaluate body in child env
        EvalResult last = make_void();
        TwPinResult pin_last(last);
        for (std::size_t ci = 2; ci < v.children.size(); ++ci) {
            last = eval_flat(*f, *p, v.child(ci), *tail_env);
            if (!last) {
                capability_stack_.pop_back();
                return FlatStep::ret(last);
            }
        }
        capability_stack_.pop_back();
        return FlatStep::ret(last);
    }

    return FlatStep::fall();
}

Evaluator::FlatStep Evaluator::eval_flat_on_evolution_region(EvalFlatCursor& cur,
                                                             const aura::ast::NodeView& v,
                                                             const Env& eval_env,
                                                             const std::string& cname) {
    auto& f = cur.f;
    auto& p = cur.p;
    auto& current_env = cur.current_env;
    auto& current_id = cur.current_id;
    auto& tail_env = cur.tail_env;
    auto& tco_pinned = cur.tco_pinned;
    auto& tco = cur.tco;
    if (cname == "evolution-region" && v.children.size() >= 2) {
        EvalResult last = make_void();
        TwPinResult pin_last(last);
        for (std::size_t ci = 1; ci < v.children.size(); ++ci) {
            last = eval_flat(*f, *p, v.child(ci), eval_env);
            if (!last)
                return FlatStep::ret(last);
        }
        return FlatStep::ret(last);
    }

    return FlatStep::fall();
}

Evaluator::FlatStep Evaluator::eval_flat_on_performance_region(EvalFlatCursor& cur,
                                                               const aura::ast::NodeView& v,
                                                               const Env& eval_env,
                                                               const std::string& cname) {
    auto& f = cur.f;
    auto& p = cur.p;
    auto& current_env = cur.current_env;
    auto& current_id = cur.current_id;
    auto& tail_env = cur.tail_env;
    auto& tco_pinned = cur.tco_pinned;
    auto& tco = cur.tco;
    if (cname == "performance-region" && v.children.size() >= 2) {
        EvalResult last = make_void();
        TwPinResult pin_last(last);
        for (std::size_t ci = 1; ci < v.children.size(); ++ci) {
            last = eval_flat(*f, *p, v.child(ci), eval_env);
            if (!last)
                return FlatStep::ret(last);
        }
        return FlatStep::ret(last);
    }

    return FlatStep::fall();
}

Evaluator::FlatStep Evaluator::eval_flat_on_with_arena(EvalFlatCursor& cur,
                                                       const aura::ast::NodeView& v,
                                                       const Env& eval_env,
                                                       const std::string& cname) {
    auto& f = cur.f;
    auto& p = cur.p;
    auto& current_env = cur.current_env;
    auto& current_id = cur.current_id;
    auto& tail_env = cur.tail_env;
    auto& tco_pinned = cur.tco_pinned;
    auto& tco = cur.tco;
    if (cname == "with-arena" && v.children.size() >= 1) {
        std::size_t body_start = 1;
        // Optional size: a positive literal, or (with-arena (1024) body...)
        // whose one child is a positive literal. Any other first form is the
        // body. (with-arena (cons 7 8)) must run the cons; (with-arena () ...)
        // keeps the default size.
        if (v.children.size() >= 2) {
            auto first_v = f->get_core(v.child(1));
            bool size_spec = first_v.tag == ast::NodeTag::LiteralInt && first_v.int_value > 0;
            if (first_v.tag == ast::NodeTag::Call && first_v.children.size() == 1) {
                auto inner = f->get_core(first_v.child(0));
                size_spec = inner.tag == ast::NodeTag::LiteralInt && inner.int_value > 0;
            }
            if (size_spec)
                body_start = 2;
        }
        tl_arena_push(&g_tl_arena);
        EvalResult last_result = make_void();
        for (std::size_t ci = body_start; ci < v.children.size(); ++ci) {
            last_result = eval_flat(*f, *p, v.child(ci), eval_env);
            if (!last_result)
                return FlatStep::ret(last_result);
        }
        // Issue #3771: TLS-arena PairSlot must not escape via
        // std::malloc. Intern into Evaluator pairs_ (same heap
        // as cons / densify-tracked pair storage) before
        // tl_arena_pop. Soft/Off: same path, no second allocator.
        if (last_result && is_pair(*last_result)) {
            auto idx = as_pair_idx(*last_result);
            if (idx < g_pair_slots.size() && g_pair_slots[idx]) {
                auto* slot = g_pair_slots[idx];
                auto arena_end = g_tl_arena.base + g_tl_arena.offset;
                auto ptr = static_cast<std::uint8_t*>(static_cast<void*>(slot));
                if (g_tl_arena.base && ptr >= g_tl_arena.base && ptr < arena_end) {
                    // Snapshot car/cdr before pop invalidates slot.
                    // Same densify path as cons: pairs_ under
                    // alloc_storage_lock_ (no std::malloc / g_pair_slots).
                    const auto car_v = types::EvalValue{slot->car};
                    const auto cdr_v = types::EvalValue{slot->cdr};
                    std::scoped_lock lock(alloc_storage_lock_);
                    const auto new_id = pairs_.size();
                    pairs_.push_back({car_v, cdr_v});
                    *last_result = make_pair(new_id);
                }
            }
        }
        tl_arena_pop(&g_tl_arena);
        return FlatStep::ret(last_result);
    }

    return FlatStep::fall();
}

Evaluator::FlatStep Evaluator::eval_flat_on_unless(EvalFlatCursor& cur,
                                                   const aura::ast::NodeView& v,
                                                   const Env& eval_env, const std::string& cname) {
    auto& f = cur.f;
    auto& p = cur.p;
    auto& current_env = cur.current_env;
    auto& current_id = cur.current_id;
    auto& tail_env = cur.tail_env;
    auto& tco_pinned = cur.tco_pinned;
    auto& tco = cur.tco;
    if (cname == "unless" && v.children.size() >= 2) {
        auto cond_id = v.child(1);
        auto cond_result = eval_flat(*f, *p, cond_id, eval_env);
        if (!cond_result)
            return FlatStep::ret(cond_result);
        // Issue #4619: an error value as the test is not a
        // false test — it propagates, the same way an
        // IfExpr test does (Issue #4493).
        if (is_error(*cond_result))
            return FlatStep::ret(cond_result);
        // Issue #4454: tail-call the last body form.
        if (is_truthy(*cond_result) || v.children.size() < 3)
            return FlatStep::ret(types::make_unspecified()); // #4502 step 4
        for (std::size_t ci = 2; ci + 1 < v.children.size(); ++ci) {
            auto step = eval_flat(*f, *p, v.child(ci), eval_env);
            if (!step)
                return FlatStep::ret(step);
            // Issue #4619: an error value in a body form
            // leaves the body the way begin lets it leave
            // (#2570) — it is not a value the body may drop.
            if (is_error(*step))
                return FlatStep::ret(step);
        }
        current_id = v.child(v.children.size() - 1);
        return FlatStep::cont();
    }

    return FlatStep::fall();
}

Evaluator::FlatStep Evaluator::eval_flat_on_when(EvalFlatCursor& cur, const aura::ast::NodeView& v,
                                                 const Env& eval_env, const std::string& cname) {
    auto& f = cur.f;
    auto& p = cur.p;
    auto& current_env = cur.current_env;
    auto& current_id = cur.current_id;
    auto& tail_env = cur.tail_env;
    auto& tco_pinned = cur.tco_pinned;
    auto& tco = cur.tco;
    if (cname == "when" && v.children.size() >= 2) {
        auto cond_id = v.child(1);
        auto cond_result = eval_flat(*f, *p, cond_id, eval_env);
        if (!cond_result)
            return FlatStep::ret(cond_result);
        // Issue #4619: an error value as the test is not a
        // true test — it propagates, the same way an
        // IfExpr test does (Issue #4493).
        if (is_error(*cond_result))
            return FlatStep::ret(cond_result);
        // (when cond) and a falsy cond are void. Issue #4454:
        // non-tail body forms stay recursive; the last form
        // is tail position (same continue as IfExpr).
        if (!is_truthy(*cond_result) || v.children.size() < 3)
            return FlatStep::ret(types::make_unspecified()); // #4502 step 4
        for (std::size_t ci = 2; ci + 1 < v.children.size(); ++ci) {
            auto step = eval_flat(*f, *p, v.child(ci), eval_env);
            if (!step)
                return FlatStep::ret(step);
            // Issue #4619: an error value in a body form
            // leaves the body the way begin lets it leave
            // (#2570) — it is not a value the body may drop.
            if (is_error(*step))
                return FlatStep::ret(step);
        }
        current_id = v.child(v.children.size() - 1);
        return FlatStep::cont();
    }

    return FlatStep::fall();
}

Evaluator::FlatStep Evaluator::eval_flat_on_require(EvalFlatCursor& cur,
                                                    const aura::ast::NodeView& v,
                                                    const Env& eval_env,
                                                    const aura::ast::NodeView& callee) {
    auto& f = cur.f;
    auto& p = cur.p;
    auto& current_env = cur.current_env;
    auto& current_id = cur.current_id;
    auto& tail_env = cur.tail_env;
    auto& tco_pinned = cur.tco_pinned;
    auto& tco = cur.tco;
    if (callee.tag == aura::ast::NodeTag::Variable) {
        auto cname = std::string(p->resolve(callee.sym_id));
        if (cname == "require" && v.children.size() > 1) {
            // Issue #5827: serialize the whole require body. The import
            // parse transients live in the shared temp_arena_ and the module
            // env is injected into shared tables; sibling fibers requiring
            // concurrently corrupted the arena (SEGV / unbound names) and
            // could observe a half-published module. Nested requires from
            // this body re-enter by depth.
            struct RequireGateGuard {
                Evaluator& ev;
                explicit RequireGateGuard(Evaluator& e)
                    : ev(e) {
                    ev.enter_require_gate();
                }
                ~RequireGateGuard() noexcept { ev.leave_require_gate(); }
                RequireGateGuard(const RequireGateGuard&) = delete;
                RequireGateGuard& operator=(const RequireGateGuard&) = delete;
            } require_gate_5827(*this);
            // Issue #4575: file mode already denied this require.
            // Replay the diagnostic; do not run the gate again.
            if (auto pending = take_pending_require_diag())
                return FlatStep::ret(std::unexpected(std::move(*pending)));
            auto surface = [&](Diagnostic d) -> EvalResult {
                if (require_failure_is_diagnostic_)
                    stash_pre_exec_require_diag(d);
                return std::unexpected(std::move(d));
            };
            // Collect module names and check for all: flag
            // (require mod1 mod2 ... all:) — all: applies to ALL modules
            std::vector<std::string> mod_names;
            bool use_prefix = true;
            for (std::size_t ci = 1; ci < v.children.size(); ++ci) {
                auto arg_v = f->get_core(v.child(ci));
                if (arg_v.tag == aura::ast::NodeTag::Variable) {
                    auto arg_name = std::string(p->resolve(arg_v.sym_id));
                    if (arg_name == "all:") {
                        use_prefix = false;
                    } else {
                        mod_names.push_back(arg_name);
                    }
                } else if (arg_v.tag == aura::ast::NodeTag::LiteralString) {
                    mod_names.push_back(std::string(p->resolve(arg_v.sym_id)));
                }
            }

            // Load all modules in sequence
            if (!arena_)
                return FlatStep::ret(make_void());
            EvalResult last = make_void();
            TwPinResult pin_last(last);
            for (auto& mod_path : mod_names) {
                // Derive prefix from module name (last path component)
                std::string prefix;
                if (use_prefix) {
                    auto slash = mod_path.rfind('/');
                    auto base =
                        (slash == std::string::npos) ? mod_path : mod_path.substr(slash + 1);
                    prefix = base + ":";
                }

                // Build (import "path" "prefix:") or (import "path")
                std::string import_expr;
                if (prefix.empty()) {
                    import_expr = std::string("(import \"") + mod_path + "\")";
                } else {
                    import_expr = std::string("(import \"") + mod_path + "\" \"" + prefix + "\")";
                }

                // Use temp_arena_ so (gc-temp) reclaims the
                // parse state for each (require ...) call.
                auto alloc = temp_arena_->allocator();
                auto* ipool = temp_arena_->create_with_cover<aura::ast::StringPool>(
                    nullptr, "require-import-parse-transient", alloc);
                auto* iflat = temp_arena_->create_with_cover<aura::ast::FlatAST>(
                    nullptr, "require-import-parse-transient", alloc);
                // Issue #3180: require-import parse state is transient (lives
                // only inside this call; gc-temp reclaims). Declare EXEMPT
                // cover so the implicit intermediate bump does not bump
                // the uncovered metric under production required.
                if (ipool) {
                    temp_arena_->note_intermediate_create_with_cover_(
                        ipool, nullptr, "require-import-parse-transient");
                }
                if (iflat) {
                    temp_arena_->note_intermediate_create_with_cover_(
                        iflat, nullptr, "require-import-parse-transient");
                }
                // Issue #2363: GeneralObjectPin adopt (site 3/7) — require import.
                aura::core::lifetime::GeneralObjectPin ipool_pin;
                aura::core::lifetime::GeneralObjectPin iflat_pin;
                // Issue #2840: production required-mode fail-closed.
                if (!aura::core::lifetime::wire_general_object_create_pair_or_required_fail(
                        ipool_pin, iflat_pin, static_cast<void*>(ipool),
                        static_cast<void*>(iflat))) {
                    return FlatStep::ret(surface(Diagnostic{
                        ErrorKind::InternalError, "import: GeneralObjectPin required under "
                                                  "production (#2840)"}));
                }
                auto pr = aura::parser::parse_to_flat(import_expr, *iflat, *ipool);
                if (!pr.success || pr.root == aura::ast::NULL_NODE) {
                    return FlatStep::ret(
                        surface(Diagnostic{ErrorKind::ParseError, "require: internal error"}));
                }
                iflat->root = pr.root;
                // Pre-expand macros so import primitive is recognized
                auto expanded_root = aura::compiler::macro_expand_all(*iflat, *ipool, iflat->root);
                // Issue #4078: do not eval a refused half-expand.
                if (aura_hygiene_expand_deny_blocks_eval()) {
                    const char* why = aura_macro_hygiene_last_limit_reason_string();
                    return FlatStep::ret(surface(macro_limit_diag_4876(why, "hygiene-pass-limit")));
                }
                // Issue #3457: this import is a fresh pool. SymId
                // intern is pool-local; clear around the eval so
                // the path is not a cached non-string.
                struct RequireSymReset {
                    Evaluator* ev;
                    explicit RequireSymReset(Evaluator* e) noexcept
                        : ev(e) {
                        ev->clear_sym_intern();
                    }
                    ~RequireSymReset() noexcept { ev->clear_sym_intern(); }
                    RequireSymReset(const RequireSymReset&) = delete;
                    RequireSymReset& operator=(const RequireSymReset&) = delete;
                    RequireSymReset(RequireSymReset&&) = delete;
                    RequireSymReset& operator=(RequireSymReset&&) = delete;
                } require_sym_reset(this);
                last = eval_flat(*iflat, *ipool, expanded_root, eval_env);
                if (!last) {
                    // Issue #4460: file mode needs a source
                    // location so the oneshot runner resumes.
                    Diagnostic d = last.error();
                    if (require_failure_is_diagnostic_ && !d.location.valid()) {
                        d.location = aura::diag::SourceLocation{
                            f->line(current_id) == 0 ? 1u : f->line(current_id),
                            f->col(current_id) == 0 ? 1u : f->col(current_id), diag_fid_4916(f)};
                        d.node_id = current_id;
                    }
                    return FlatStep::ret(surface(std::move(d)));
                }
                // Issue #4460: import turns a void load into an
                // error value. File mode reports that once, at
                // this require. Flag off keeps the value (#2570).
                if (require_failure_is_diagnostic_ && is_error(*last) && !is_string(*last)) {
                    std::string why;
                    const auto eidx = as_error_idx(*last);
                    if (eidx < error_values_.size() && is_string(error_values_[eidx])) {
                        // Issue #4691: file-mode require copies
                        // the cause. Gate before the bytes.
                        const auto si =
                            static_cast<std::size_t>(as_string_idx(error_values_[eidx]));
                        if (!inrange_string_tenant_allows(si, /*required_effects=*/0, "file-mode"))
                            why = "file-mode: cross-tenant string slot read "
                                  "denied (#4505)";
                        else
                            why = copy_string_heap_at(si);
                    }
                    if (!last_module_load_failure_.empty() &&
                        (why.empty() || why.find(last_module_load_failure_) == std::string::npos)) {
                        why = last_module_load_failure_;
                    }
                    // Issue #4817: a resolve miss is not a
                    // deny. pre_exec_requires runs a require ahead of
                    // the forms before it, so a module those forms
                    // write (write-file, then require) is not there
                    // yet. Stashing the miss made the in-order load
                    // replay it (#4575 replay, armed for --load by
                    // #4750); unstashed, the require runs again in
                    // program order and a real miss still fails there.
                    const bool resolve_miss =
                        last_module_load_failure_.starts_with("cannot resolve '");
                    last_module_load_failure_.clear();
                    if (why.empty())
                        why = "module load failed";
                    std::string msg = "require: " + why;
                    if (!mod_path.empty() && msg.find(mod_path) == std::string::npos)
                        msg = "require \"" + mod_path + "\": " + why;
                    const auto line = f->line(current_id) == 0 ? 1u : f->line(current_id);
                    const auto col = f->col(current_id) == 0 ? 1u : f->col(current_id);
                    // Issue #4918: a module that cannot be
                    // found / loaded is the program's problem,
                    // not an interpreter bug.
                    Diagnostic d{ErrorKind::ModuleError, std::move(msg),
                                 aura::diag::SourceLocation{line, col, diag_fid_4916(f)},
                                 current_id};
                    if (resolve_miss)
                        return FlatStep::ret(std::unexpected(std::move(d)));
                    return FlatStep::ret(surface(std::move(d)));
                }
            }
            return FlatStep::ret(last);
        }
    }

    return FlatStep::fall();
}

Evaluator::FlatStep
Evaluator::eval_flat_on_macro_hygienic(EvalFlatCursor& cur, const aura::ast::NodeView& v,
                                       const Env& eval_env, const std::string& cname, MacroDef& md,
                                       bool is_rest, const aura::ast::NodeView& callee) {
    auto& f = cur.f;
    auto& p = cur.p;
    auto& current_env = cur.current_env;
    auto& current_id = cur.current_id;
    auto& tail_env = cur.tail_env;
    auto& tco_pinned = cur.tco_pinned;
    auto& tco = cur.tco;
    if (md.hygienic) {
        // Issue #4894: reuse this call site's earlier
        // expansion. A macro registered by an earlier
        // form is not in this flat's static expand
        // pass, so every call cloned the body, inner-
        // expanded it and restamped the WHOLE flat —
        // which grew per call: O(N^2) for N calls.
        // Issue #4902: the memo is safe on the
        // production (sandbox-active) face too. The
        // per-call MacroSelfEvo consult moves to the
        // memo-hit arm below, so a grant/deny is
        // still re-checked on every call; only the
        // clone + full-flat restamp is reused.
        constexpr bool memo_ok_4894 = true;
        const auto memo_epoch_4894 = macros_epoch_4894_.load(std::memory_order_acquire);
        // Issue #5532: the steady hit used to take the process-wide memo
        // mutex on every call. One thread-local slot answers the same
        // site, epoch, body and children without the lock. A miss, a
        // stale entry, or a different site still takes the mutex.
        struct HygMemoTls5532 {
            const aura::ast::FlatAST* flat = nullptr;
            aura::ast::NodeId site = aura::ast::NULL_NODE;
            std::uint64_t epoch = 0;
            const void* md_flat = nullptr;
            aura::ast::NodeId body_id = aura::ast::NULL_NODE;
            aura::ast::NodeId expanded = aura::ast::NULL_NODE;
            std::size_t flat_size = 0;
            std::vector<aura::ast::NodeId> children;
            bool ok = false;
        };
        thread_local HygMemoTls5532 tls_hyg_memo_5532;
        auto remember_hyg_tls_5532 = [&](aura::ast::NodeId expanded, std::size_t flat_size) {
            auto& t = tls_hyg_memo_5532;
            t.flat = f;
            t.site = current_id;
            t.epoch = memo_epoch_4894;
            t.md_flat = md.flat;
            t.body_id = md.body_id;
            t.expanded = expanded;
            t.flat_size = flat_size;
            t.children.assign(v.children.begin(), v.children.end());
            t.ok = true;
        };
        if (memo_ok_4894) {
            aura::ast::NodeId memo_hit = aura::ast::NULL_NODE;
            auto& tls = tls_hyg_memo_5532;
            const bool tls_hit =
                tls.ok && tls.flat == f && tls.site == current_id && tls.epoch == memo_epoch_4894 &&
                tls.md_flat == md.flat && tls.body_id == md.body_id && f->size() >= tls.flat_size &&
                f->is_live_node(tls.expanded) && f->is_macro_introduced(tls.expanded) &&
                std::equal(tls.children.begin(), tls.children.end(), v.children.begin(),
                           v.children.end());
            if (tls_hit) {
                memo_hit = tls.expanded;
            } else {
                std::size_t hit_flat_size = 0;
                {
                    std::scoped_lock memo_lk(hyg_call_memo_mtx_4894_);
                    auto fit = hyg_call_memo_4894_.find(f);
                    if (fit != hyg_call_memo_4894_.end()) {
                        auto cit = fit->second.find(current_id);
                        if (cit != fit->second.end()) {
                            const auto& m = cit->second;
                            if (m.epoch == memo_epoch_4894 && m.md_flat == md.flat &&
                                m.body_id == md.body_id && f->size() >= m.flat_size &&
                                f->is_live_node(m.expanded) && f->is_macro_introduced(m.expanded) &&
                                std::equal(m.children.begin(), m.children.end(), v.children.begin(),
                                           v.children.end())) {
                                memo_hit = m.expanded;
                                hit_flat_size = m.flat_size;
                            } else {
                                fit->second.erase(cit);
                            }
                        }
                    }
                }
                if (memo_hit != aura::ast::NULL_NODE)
                    remember_hyg_tls_5532(memo_hit, hit_flat_size);
                else if (tls.flat == f && tls.site == current_id)
                    tls.ok = false;
            }
            if (memo_hit != aura::ast::NULL_NODE) {
                // Issue #4902: clone_macro_body's
                // depth-0 MacroSelfEvo gate is what a
                // non-memoized call pays for. Keep the
                // per-call consult here so a revoked or
                // missing grant still denies; only the
                // expansion work is reused.
                if (aura::core::sandbox::is_sandbox_active()) {
                    if (auto denied = legacy_eval_macro_self_evo_deny(
                            md.stdlib_module,
                            aura::diag::SourceLocation{
                                f->line(current_id) == 0 ? 1u : f->line(current_id),
                                f->col(current_id) == 0 ? 1u : f->col(current_id),
                                diag_fid_4916(f)}))
                        return FlatStep::ret(std::unexpected(*denied));
                }
                auto memo_result = eval_flat(*f, *p, memo_hit, eval_env);
                if (!memo_result)
                    return FlatStep::ret(memo_result);
                return FlatStep::ret(eval_data_as_code(*memo_result, eval_env, f, p));
            }
        }
        // Issue #146 follow-up: build the subst
        // map via the pure helper. Local
        // materialization of v.children into a
        // vector (one alloc per macro call) keeps
        // the call site short.
        std::vector<aura::ast::NodeId> call_args(v.children.begin(), v.children.end());
        auto subst = aura::compiler::pure::compute_macro_subst_pure(md.params, call_args,
                                                                    /*dotted=*/is_rest);
        // Issue #3817: ExpandCheckpointGuard is inside
        // clone_macro_body, so rest add_*/stamp before
        // clone sits outside size0. Snapshot FlatAST
        // size here; on NULL clone under production,
        // truncate_to rewinds MacroIntroduced rest
        // orphans. Soft/Off keeps historical half-write.
        std::size_t rest_spine_ckpt = 0;
        bool rest_spine_pending = false;
        if (is_rest && !md.params.empty()) {
            rest_spine_ckpt = f->size();
            rest_spine_pending = true;
            const std::size_t regular_count = md.params.size() - 1;
            std::vector<aura::ast::NodeId> remaining;
            for (std::size_t ai = regular_count + 1; ai < call_args.size(); ++ai)
                remaining.push_back(call_args[ai]);
            // Rest list as (list a1 a2 …) — evaluated
            // when the expanded body runs (same
            // runtime shape as non-hygienic rest list).
            auto list_var = f->add_variable(p->intern("list"));
            auto list_call = f->add_call(list_var, remaining);
            // Issue #3153: stamp the freshly allocated
            // (list a1 a2 ...) spine with
            // kMacroExpansion dirty + MacroIntroduced
            // marker + provenance + schema_cache.
            // macro_expand_all / expand_inner_macros
            // already stamp; eval_flat hot path was
            // dropping the marker, so is_macro_introduced
            // stayed false on rest nodes and
            // mutate:replace-subtree / rebind gates
            // could not reject them. Single shared
            // helper now (exported from
            // aura.compiler.macro_expansion).
            stamp_rest_param_hygiene(*f, *md.flat, md.body_id, list_call);
            subst[md.params.back()] = list_call;
        }
        // Issue #4101: clone_ckpt is the size before the
        // rest spine and the clone, same as reexpand_call.
        // An inner deny truncates this range so the caller
        // flat does not keep the MacroIntroduced clone
        // (half-expanded body is not evaluated).
        const auto clone_ckpt = rest_spine_pending ? rest_spine_ckpt : f->size();
        // Clone the macro body with substitution +
        // name_map. The cloned tree is in the
        // *current* FlatAST (we use the target's
        // flat = f, source = md.flat). name_map is
        // empty initially; clone_macro_body
        // populates it as it gensym's
        // template-introduced bindings.
        std::unordered_map<std::string, std::string, aura::core::TransparentStringHash,
                           std::equal_to<>>
            rename_map;
        auto* src_pool = md.pool ? md.pool : p;
        auto expanded =
            clone_macro_body(*f, *p, *md.flat, *src_pool, md.body_id, &subst, &rename_map,
                             /*cloned_marker=*/aura::ast::SyntaxMarker::MacroIntroduced,
                             rest_spine_pending ? rest_spine_ckpt : static_cast<std::size_t>(-1));
        if (expanded == aura::ast::NULL_NODE) {
            // Issue #3817: production rewind pre-clone
            // MacroIntroduced rest spine. #4101:
            // clone_ckpt is that size when the spine
            // is pending, else the size before the
            // clone. Soft/Off keeps the half-write.
            if (aura::core::sandbox::is_sandbox_active()) {
                if (rest_spine_pending)
                    f->truncate_to(rest_spine_ckpt);
                else
                    f->truncate_to(clone_ckpt);
                if (macro_exp::inner_expand_production_limit_deny_all()) {
                    // Module read, not the extern "C"
                    // string: light-link tests
                    // interpose a weak stub that
                    // returns empty (#4101).
                    const char* why = macro_exp::hygiene_last_limit_reason_string();
                    return FlatStep::ret(
                        std::unexpected(macro_limit_diag_4876(why, "hygiene-depth-limit")));
                }
            }
            return FlatStep::ret(make_void());
        }
        // Issue #230 #2 follow-up: undo the Quote-wrap
        // on set! targets. Same rationale as the
        // lambda case in eval_data_as_code — the
        // Quote-wrap helps symbol-generating macros
        // but breaks set! semantics.
        // unwrap_set_quotes removed (Quote-wrap reverted)
        // Issue #121: recursively expand any nested
        // macro calls in the cloned body using the
        // runtime `macros_` registry. The cloned body
        // lives in the calling flat (`*f`), but other
        // macros (m1, m2, ...) were defined in earlier
        // forms with their own flates — so the static
        // `macro_expand_all` (which scans the flat)
        // wouldn't see them. We walk the cloned tree
        // and, for each Call whose callee is in
        // `macros_`, recursively expand it. Bounded by
        // a depth limit (10) to prevent infinite loops
        // (e.g., macro X calls macro X).
        // Issue #4649: the expand's entry root — the
        // caller-owned slot it may have rewritten
        // is restored before the deny truncate.
        const auto expand_entry = expanded;
        expanded = expand_inner_macros(f, p, expanded, /*depth=*/0,
                                       /*max_depth=*/10, as_expansion_registry(macros_));
        // Issue #3684 / #4101: production refuses to eval a
        // half-expanded body. deny_all covers depth/pass/
        // steal/cap/gensym and same-flat/name-map/
        // concurrent-top-level (8/9/10). Truncate the
        // rest spine and the clone; do not restamp and
        // do not eval_flat the clone. The deny site
        // already stamped last_limit_reason. Soft/Off
        // keeps the historical expand-then-eval
        // (one sandbox load, no truncate).
        if (aura::core::sandbox::is_sandbox_active() &&
            macro_exp::inner_expand_production_limit_deny_all()) {
            // Issue #4649: truncate_to is not the
            // only undo — a caller-owned slot
            // BELOW clone_ckpt that the expand
            // rewrote keeps a tail id (dead after
            // the truncate). Restore it first.
            restore_caller_slot_before_truncate(*f, expand_entry, clone_ckpt);
            f->truncate_to(clone_ckpt);
            // Same module read as the NULL arm —
            // the extern "C" string is a weak stub
            // under light-link (#4101).
            const char* why = macro_exp::hygiene_last_limit_reason_string();
            return FlatStep::ret(
                std::unexpected(macro_limit_diag_4876(why, "hygiene-depth-limit")));
        }
        // Issue #2019: full restamp for all live nodes after
        // structural splice + MacroIntroduced-only parent/dirty fix.
        f->restamp_all_node_generations();
        (void)f->restamp_macro_introduced_generations();
        // Issue #2096: per-cloned-subtree restamp on the
        // expanded body so the freshly introduced MacroIntroduced
        // closure gets a subtree-local gen+parent+dirty repair
        // (no AST-wide scan, pairs with the zero-arg sweep).
        if (expanded != aura::ast::NULL_NODE)
            (void)f->restamp_macro_introduced_subtree(expanded);
        // Issue #4894: remember this call site's
        // expansion (bounded; cleared when full).
        if (memo_ok_4894 && expanded != aura::ast::NULL_NODE && f->is_macro_introduced(expanded)) {
            std::scoped_lock memo_lk(hyg_call_memo_mtx_4894_);
            if (hyg_call_memo_4894_.size() >= 64 && !hyg_call_memo_4894_.contains(f))
                hyg_call_memo_4894_.clear();
            auto& sites = hyg_call_memo_4894_[f];
            if (sites.size() >= 4096)
                sites.clear();
            sites.insert_or_assign(
                current_id,
                HygienicCallMemo4894{
                    memo_epoch_4894, md.flat, md.body_id, expanded, f->size(),
                    std::vector<aura::ast::NodeId>(v.children.begin(), v.children.end())});
            remember_hyg_tls_5532(expanded, f->size());
        }
        // Evaluate the cloned + inner-expanded
        // body. eval_flat returns a runtime
        // value (a list for cons-chain qq
        // bodies). The list needs to be
        // re-evaluated as code so the
        // inner macro's result is invoked
        // (e.g., `(bar ,x)` returns
        // `(* x 2)`, which then evaluates
        // as a call to `*`). This mirrors
        // the legacy defmacro path's
        // eval_data_as_code re-evaluation
        // and is what enables macro
        // composition in the hygienic
        // case (Issue #158).
        auto hygienic_result = eval_flat(*f, *p, expanded, eval_env);
        if (!hygienic_result)
            return FlatStep::ret(hygienic_result);
        return FlatStep::ret(eval_data_as_code(*hygienic_result, eval_env, f, p));
    }

    return FlatStep::fall();
}

Evaluator::FlatStep
Evaluator::eval_flat_on_macro_preserved(EvalFlatCursor& cur, const aura::ast::NodeView& v,
                                        const Env& eval_env, const std::string& cname, MacroDef& md,
                                        bool is_rest, const aura::ast::NodeView& callee) {
    auto& f = cur.f;
    auto& p = cur.p;
    auto& current_env = cur.current_env;
    auto& current_id = cur.current_id;
    auto& tail_env = cur.tail_env;
    auto& tco_pinned = cur.tco_pinned;
    auto& tco = cur.tco;
    if (md.preserved) {
        // Issue #4390: no template eval and no
        // data_to_flat without MacroSelfEvo. #5195: stdlib macros are
        // runtime-shipped and keep working under the production preset.
        if (auto denied = legacy_eval_macro_self_evo_deny(
                md.stdlib_module,
                aura::diag::SourceLocation{f->line(current_id) == 0 ? 1u : f->line(current_id),
                                           f->col(current_id) == 0 ? 1u : f->col(current_id),
                                           diag_fid_4916(f)}))
            return FlatStep::ret(std::unexpected(*denied));
        if (is_rest) {
            // Rest params on preserved
            // macros are not yet supported
            // — fall through to a "no
            // expansion" return.
            return FlatStep::ret(make_void());
        }
        // Bind macro args as data in tail_env
        std::size_t regular_count = md.params.size();
        tail_env.emplace(&eval_env);
        tail_env->set_primitives(&primitives_);
        for (std::size_t i = 0; i < regular_count && i + 1 < v.children.size(); ++i) {
            tail_env->bind(md.params[i], ast_to_data(*f, *p, v.child(i + 1)));
        }
        // Issue #334: use md.pool if set (the
        // macro was defined in a different
        // workspace), else use the current pool
        // p. The body's Variables look up by
        // string name in tail_env, so pool
        // alignment doesn't matter for the
        // Variable case (it just needs a valid
        // pool to resolve symids into strings).
        auto* mb_pool = md.pool ? md.pool : p;
        auto* mb_flat = md.pool ? md.flat : f;
        auto template_result = eval_flat(*mb_flat, *mb_pool, md.body_id, *tail_env);
        if (!template_result)
            return FlatStep::ret(template_result);
        // Issue #334 (Cycle 1): convert the
        // macro body data to FlatAST via
        // data_to_flat. eval_data_as_code
        // (the legacy path used here before)
        // treats strings as literal values,
        // so Variable references in the body
        // become string values rather than
        // runtime lookups — meaning
        // symbol-generating macros that
        // splice field names into the lambda
        // body get the field-name strings
        // baked into the vector instead of
        // the call args. data_to_flat
        // converts each string to a Variable
        // AST node (add_variable), so the
        // resulting lambda body has proper
        // Variable refs that look up in the
        // lambda's call env at call time.
        auto ast_root = data_to_flat(*template_result, *f, *p, /*depth=*/0);
        if (ast_root == aura::ast::NULL_NODE)
            return FlatStep::ret(std::unexpected(
                aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                       "data_to_flat returned NULL for env-binding macro body"}));
        return FlatStep::ret(eval_flat(*f, *p, ast_root, eval_env));
    }

    return FlatStep::fall();
}

Evaluator::FlatStep Evaluator::eval_flat_on_inline_lambda(EvalFlatCursor& cur,
                                                          const aura::ast::NodeView& v,
                                                          const Env& eval_env,
                                                          const aura::ast::NodeView& callee) {
    auto& f = cur.f;
    auto& p = cur.p;
    auto& current_env = cur.current_env;
    auto& current_id = cur.current_id;
    auto& tail_env = cur.tail_env;
    auto& tco_pinned = cur.tco_pinned;
    auto& tco = cur.tco;
    if (callee.tag == aura::ast::NodeTag::Lambda) {
        // Issue #3688: workspace lambda Apply — same face as IR.
        if (production_eval_flat_commit_readiness_refuse(
                static_cast<CompilerMetrics*>(compiler_metrics_)))
            return FlatStep::ret(eval_flat_commit_readiness_refused());
        auto pspan = callee.params;
        bool dotted = callee.int_value != 0;
        std::size_t named_count = dotted && !pspan.empty() ? pspan.size() - 1 : pspan.size();
        // Evaluate named + rest args before emplace.
        // Issue #3915: rest eval after emplace dangled the
        // TCO caller Env (same class as TW closure TCO).
        // Issue #4467: evaluate every provided argument, then
        // reject a wrong fixed arity at this call. Extras used
        // to be dropped; a missing parameter stayed unbound.
        std::vector<EvalValue> provided;
        TwPinMany pin_provided(provided);
        if (v.children.size() > 1)
            provided.reserve(v.children.size() - 1);
        for (std::size_t i = 1; i < v.children.size(); ++i) {
            // Issue #4524: arm float-local for each named
            // parameter position — the argument node about
            // to be bound to a loop accumulator slot.
            const std::size_t fl_named =
                dotted ? (pspan.empty() ? 0 : pspan.size() - 1) : pspan.size();
            FloatLocalArmGuard fl_arm{i - 1 < fl_named ? v.child(i) : aura::ast::NULL_NODE};
            auto ar = eval_flat(*f, *p, v.child(i), eval_env);
            if (!ar)
                return FlatStep::ret(ar);
            provided.push_back(std::move(*ar));
        }
        if (user_arity_mismatch(pspan.size(), dotted, provided.size())) {
            const auto line = f->line(current_id) == 0 ? 1u : f->line(current_id);
            const auto col = f->col(current_id) == 0 ? 1u : f->col(current_id);
            return FlatStep::ret(std::unexpected(
                Diagnostic{ErrorKind::ArityMismatch,
                           user_arity_message("lambda", pspan.size(), dotted, provided.size()),
                           aura::diag::SourceLocation{line, col, diag_fid_4916(f)}, current_id}));
        }
        std::vector<EvalValue> iargs;
        TwPinMany pin_iargs(iargs);
        iargs.reserve(named_count);
        for (std::size_t i = 0; i < named_count && i < provided.size(); ++i)
            iargs.push_back(std::move(provided[i]));
        std::vector<EvalValue> rest_args;
        TwPinMany pin_rest(rest_args);
        if (dotted && !pspan.empty()) {
            for (std::size_t i = named_count; i < provided.size(); ++i)
                rest_args.push_back(std::move(provided[i]));
        }
        // Issue #2871: pin parent if it lives in tail_env before emplace.
        cur.pin_if_current_in_tail();
        tail_env.emplace(current_env);
        tail_env->set_primitives(&primitives_);
        // Issue #4701: the inline-lambda call frame MUST carry the
        // pool before the parameter binds. Without pool_ a bind
        // lands ONLY in the legacy string array (bindings_); the
        // SymId array (bindings_symid_, the PRIMARY array) stays
        // empty. The capture frame built later by
        // alloc_env_frame_from_env is then dual-path desynced
        // (bindings_.size() != bindings_symid_.size()), the
        // dual-path gate hard-fails at materialize_call_env and
        // drops the captured bindings, and a body closure that
        // captures the parameter reports "unbound variable: j"
        // for ((lambda (j) (lambda () j)) 3). Same shape as the
        // #1482 restore in the letrec path below.
        if (p)
            tail_env->set_pool(p);
        for (std::size_t i = 0; i < iargs.size(); ++i) {
            tail_env->bind_symid(pspan[i], std::move(iargs[i]));
        }
        if (dotted && !pspan.empty()) {
            // Issue #4733: same locked mint as the apply_closure
            // rest spine (per-call list must stay per-fiber).
            types::EvalValue rest = make_void();
            for (std::size_t i = rest_args.size(); i > 0; --i) {
                const auto pid = mint_pair(rest_args[i - 1], rest, /*check_quota=*/false);
                rest = make_pair(pid);
            }
            tail_env->bind_symid(pspan.back(), rest);
        }
        auto body_id = callee.children.empty() ? aura::ast::NULL_NODE : callee.child(0);
        // Issue #2871: true TCO — stay in this eval_flat frame
        // (named-let / inline lambda tail calls must not grow C stack).
        if (body_id != aura::ast::NULL_NODE) {
            current_env = &*tail_env;
            current_id = body_id;
            return FlatStep::cont();
        }
        return FlatStep::ret(make_void());
    }

    return FlatStep::fall();
}

Evaluator::FlatStep Evaluator::eval_flat_on_cannot_call(EvalFlatCursor& cur,
                                                        const aura::ast::NodeView& v,
                                                        const Env& eval_env,
                                                        const aura::ast::NodeView& callee,
                                                        const EvalResult& fn) {
    auto& f = cur.f;
    auto& p = cur.p;
    auto& current_env = cur.current_env;
    auto& current_id = cur.current_id;
    auto& tail_env = cur.tail_env;
    auto& tco_pinned = cur.tco_pinned;
    auto& tco = cur.tco;
    auto callee_name = std::string(p->resolve(callee.sym_id));
    // Issue #4478: a non-Variable callee (literal / computed
    // value) has no symbol to resolve — describe the evaluated
    // value so the diagnostic is not "cannot call: ".
    if (callee.tag != aura::ast::NodeTag::Variable) {
        if (is_int(*fn))
            callee_name = std::to_string(as_int(*fn));
        else if (is_float(*fn))
            callee_name = std::to_string(as_float(*fn));
        else if (is_string(*fn))
            callee_name = "\"" + string_at(as_string_idx(*fn)) + "\"";
        else
            callee_name = "value";
    }
    // Build diagnostic with appropriate suggestion (no self-move)
    std::string suggestion;
    if (callee_name.size() > 3 && callee_name.substr(callee_name.size() - 3) == "-fn")
        suggestion = "if using c-func: (c-func -1 \"" +
                     callee_name.substr(0, callee_name.size() - 3) + "\" \"(String) -> Int\")";
    else if (callee.tag == aura::ast::NodeTag::Variable)
        suggestion = "did you forget to define '" + callee_name + "'?";
    return FlatStep::ret(std::unexpected(
        // Issue #4478: the type error must carry the call
        // site. An unlocated "cannot call" made the oneshot
        // file runner fall back to a full re-run of every
        // earlier top-level form (side effects ran twice).
        Diagnostic{ErrorKind::TypeError, "cannot call: " + callee_name,
                   aura::diag::SourceLocation{f->line(current_id) == 0 ? 1u : f->line(current_id),
                                              f->col(current_id) == 0 ? 1u : f->col(current_id),
                                              diag_fid_4916(f)},
                   current_id}
            .with_suggestion(std::move(suggestion))));

    return FlatStep::fall();
}

Evaluator::FlatStep
Evaluator::eval_flat_on_macro_legacy(EvalFlatCursor& cur, const aura::ast::NodeView& v,
                                     const Env& eval_env, const std::string& cname, MacroDef& md,
                                     bool is_rest, const aura::ast::NodeView& callee) {
    auto& f = cur.f;
    auto& p = cur.p;
    auto& current_env = cur.current_env;
    auto& current_id = cur.current_id;
    auto& tail_env = cur.tail_env;
    auto& tco_pinned = cur.tco_pinned;
    auto& tco = cur.tco;
    // Issue #4390: legacy defmacro double-eval. Refuse
    // before the template runs, so a source-named
    // binding in the template is not evaluated.
    // Issue #5195: stdlib macros are exempt (runtime-shipped body).
    if (auto denied = legacy_eval_macro_self_evo_deny(
            md.stdlib_module,
            aura::diag::SourceLocation{f->line(current_id) == 0 ? 1u : f->line(current_id),
                                       f->col(current_id) == 0 ? 1u : f->col(current_id),
                                       diag_fid_4916(f)}))
        return FlatStep::ret(std::unexpected(*denied));
    // Convert AST args to data (NOT evaluate — macros receive syntax)
    // Bind regular params first (all but the last)
    std::size_t regular_count = is_rest ? md.params.size() - 1 : md.params.size();
    // Issue #4759: a private env for the macro parameters. In a
    // tail position eval_env IS *macro_env_4759, so emplacing tail_env
    // here made the new env its own parent and set! in the
    // expansion walked that cycle forever.
    std::optional<Env> macro_env_4759;
    macro_env_4759.emplace(&eval_env);
    macro_env_4759->set_primitives(&primitives_);
    // Issue #4775: see LegacyMacroFrame4775.
    auto legacy_macro_arg_4775 = [&](aura::ast::NodeId arg) -> EvalValue {
        if (!t_legacy_macro_frames_4775.empty()) {
            auto an = f->get_core(arg);
            if (an.tag == aura::ast::NodeTag::Variable) {
                const auto& fr = t_legacy_macro_frames_4775.back();
                auto nm = std::string(p->resolve(an.sym_id));
                if (fr.env && fr.params && std::ranges::find(*fr.params, nm) != fr.params->end()) {
                    auto outer = fr.env->lookup(nm);
                    auto here = eval_env.lookup(nm);
                    if (outer && here && *outer == *here)
                        return *outer;
                }
            }
        }
        return ast_to_data(*f, *p, arg, /*datum=*/true);
    };


    for (std::size_t i = 0; i < regular_count && i + 1 < v.children.size(); ++i) {
        // Issue #4759: macro arguments are syntax data — identifiers
        // are symbols, string literals stay strings — so the
        // printed expansion re-reads as the same code.
        macro_env_4759->bind(md.params[i], legacy_macro_arg_4775(v.child(i + 1)));
    }

    // Rest param: collect remaining args as a list
    if (is_rest) {
        auto& rest_name = md.params.back();
        EvalValue rest_list = make_void();
        for (std::size_t i = v.children.size() - 1; i >= regular_count + 1; --i) {
            auto item = legacy_macro_arg_4775(v.child(i)); // #4759/#4775
            // Issue #4733: locked size+append (a fiber
            // body may build macro rest spines too).
            const auto pid = mint_pair(item, rest_list, /*check_quota=*/false);
            rest_list = make_pair(pid);
        }
        macro_env_4759->bind(rest_name, std::move(rest_list));
    }
    // Issue #4759: expand once per call site and run the
    // expansion as real code. eval_data_as_code's mini
    // interpreter returned symbol atoms unevaluated
    // (`(list 'display v)` printed the name, `(my-inc! z)`
    // added a symbol) and knows only a few special forms.
    // The expansion is printed with datum->string (symbols
    // bare, strings quoted) and parsed into this flat. The
    // site key carries the printed argument data, so a
    // mutated call site re-expands. A template that
    // datum->string cannot print (a spliced closure) or
    // that does not parse keeps the historical
    // eval_data_as_code path (#334 note below).
    auto legacy_macro_print_datum_4759 = [&](const EvalValue& d, std::string& out) {
        auto prim = macro_env_4759->lookup_primitive("datum->string");
        if (!prim)
            return false;
        std::array<EvalValue, 1> pargs{d};
        auto r = (*prim)(std::span<const EvalValue>(pargs));
        if (!is_string(r))
            return false;
        out = std::string(string_at_or(as_string_idx(r)));
        return true;
    };
    // A define in the expansion re-keys top_ onto the
    // expansion's pool (#4373); restore the caller's.
    auto legacy_macro_run_4759 = [&](const LegacyMacroSite4759& site) -> EvalResult {
        // Issue #4421 / #3688: the expansion is parsed into
        // its own flat and evaluated as real code, so a
        // shorthand `define` in the template arrives as a
        // Define node - not the eval_data_as_code branch
        // that refuses. A refused commit window must not
        // install that binding either: refuse before the
        // expansion runs, with the same TypeError IR and
        // eval_flat use.
        if (production_eval_flat_commit_readiness_refuse(
                static_cast<CompilerMetrics*>(compiler_metrics_)))
            return eval_flat_commit_readiness_refused();
        auto saved_pool = top_env().pool();
        auto r = eval_flat(*site.flat, *site.pool, site.root, eval_env);
        if (saved_pool && top_env().pool() != saved_pool)
            top_env().set_pool(saved_pool);
        return r;
    };
    std::string site_key_4759;
    {
        std::string args_text;
        bool printable = true;
        for (std::size_t i = 0; printable && i < md.params.size(); ++i) {
            auto bound = macro_env_4759->lookup(md.params[i]);
            std::string one;
            printable = bound && legacy_macro_print_datum_4759(*bound, one);
            args_text += one;
            args_text += '\x1f';
        }
        if (printable)
            site_key_4759 = std::format("{}|{}|{}|{}|{}|{}", static_cast<const void*>(this),
                                        static_cast<const void*>(f), current_id,
                                        static_cast<const void*>(md.flat), md.body_id, args_text);
    }
    if (!site_key_4759.empty()) {
        if (auto hit = legacy_macro_site_lookup_4759(site_key_4759))
            return FlatStep::ret(legacy_macro_run_4759(*hit));
    }
    // Evaluate macro body (quasiquote-expanded template) → produces data
    auto template_result = [&] {
        LegacyMacroFrameGuard4775 frame_4775(&*macro_env_4759, &md.params);
        return eval_flat(*md.flat, md.pool ? *md.pool : *p, md.body_id, *macro_env_4759);
    }();
    if (!template_result)
        return FlatStep::ret(template_result);
    TwPinResult pin_template_4759(template_result);
    if (!site_key_4759.empty()) {
        std::string text;
        if (legacy_macro_print_datum_4759(*template_result, text)) {
            auto fu = std::make_unique<aura::ast::FlatAST>();
            auto pu = std::make_unique<aura::ast::StringPool>();
            auto pr = aura::parser::parse_to_flat(text, *fu, *pu);
            if (pr.success && pr.root != aura::ast::NULL_NODE) {
                fu->root = pr.root;
                LegacyMacroSite4759 site;
                site.root = pr.root;
                site.flat = std::shared_ptr<aura::ast::FlatAST>(fu.release());
                site.pool = std::shared_ptr<aura::ast::StringPool>(pu.release());
                // Over the cap: still fine — `site` holds the
                // flat for this call; closures it makes are
                // kept alive by an intentional leak below.
                if (!legacy_macro_site_store_4759(site_key_4759, site)) {
                    static ::aura::core::immortal<std::vector<LegacyMacroSite4759>> overflow_4759;
                    static std::mutex overflow_mtx_4759;
                    std::scoped_lock lk(overflow_mtx_4759);
                    overflow_4759->push_back(site);
                }
                return FlatStep::ret(legacy_macro_run_4759(site));
            }
        }
    }
    // Issue #334 (deferred): the simpler
    // data_to_flat path was tried here and
    // reverted — it can't work because the
    // first eval_flat (line above) already
    // fails when the macro body references
    // lambda-local Variables (e.g. `args` of a
    // generated `(lambda (args) ...)`) that
    // aren't bound in tail_env at expansion
    // time. The proper fix for #1/#2
    // (define-struct) is the env-binding path
    // (issue 334), not a refactor of the
    // defmacro expansion here.
    return FlatStep::ret(eval_data_as_code(*template_result, eval_env, f, p));

    return FlatStep::fall();
}

Evaluator::FlatStep Evaluator::eval_flat_on_begin(EvalFlatCursor& cur, const aura::ast::NodeView& v,
                                                  const Env& eval_env) {
    auto& f = cur.f;
    auto& p = cur.p;
    auto& current_env = cur.current_env;
    auto& current_id = cur.current_id;
    auto& tail_env = cur.tail_env;
    auto& tco_pinned = cur.tco_pinned;
    auto& tco = cur.tco;
    auto count = v.children.size();
    if (count == 0)
        return FlatStep::ret(EvalResult(make_void()));

    // Issue #4465: file-mode root only. A primitive error that
    // escapes a direct child is a located diagnostic, so the
    // oneshot runner reports it and resumes later forms.
    // Issue #2570: abort begin on first-class error for every
    // other begin, so a module load does not continue.
    const bool file_root =
        require_failure_is_diagnostic_ && file_diag_root_flat() == f && file_diag_root_id() == v.id;
    // Multiple defines at the *head* of a body → letrec semantics
    // (mutual recursion + private free-var capture). Issue #2740 /
    // #2739: if any define appears *after* a non-define expression
    // (vector-set! / fill / side effects), do NOT lift those defines
    // — Agent denseness writes "mutate then define flag" and letrec
    // init sees pre-mutation zeros while later reads look correct
    // (silent false denseness). Sequential eval when define-after-expr.
    //
    // Issue #2766: module prologue forms — (export …) and
    // (require …)/(import …) — must NOT count as "body expr"
    // for define_after_expr. require-before-export previously
    // forced sequential multi-define; export filtering then
    // stripped private cells (*cell*, agent-register) that
    // closures free-ref, yielding unbound-at-call. Prologue
    // is declarative load order, not Agent denseness mutate.
    auto is_module_prologue = [&](const aura::ast::NodeView& nv) -> bool {
        if (nv.tag == aura::ast::NodeTag::Export)
            return true;
        if (nv.tag != aura::ast::NodeTag::Call || nv.children.empty())
            return false;
        auto head = f->get_core(nv.child(0));
        if (head.tag != aura::ast::NodeTag::Variable)
            return false;
        auto hn = p->resolve(head.sym_id);
        return hn == "require" || hn == "import";
    };
    std::vector<std::pair<std::string, aura::ast::NodeId>> letrec_defs;
    // Issue #4818: source position of each letrec_defs entry,
    // so a deferred Phase 0 require runs back in source order.
    std::vector<std::size_t> letrec_idx;
    bool has_multiple_defs = false;
    bool define_after_expr = false;
    int define_count = 0;
    bool saw_non_define = false;
    // Find last non-NULL child (NULL_NODE holes may exist from mutate:move-node)
    aura::ast::NodeId last_expr = aura::ast::NULL_NODE;
    for (std::size_t si = count; si > 0; --si) {
        auto cid = v.child(si - 1);
        if (cid != aura::ast::NULL_NODE) {
            last_expr = cid;
            break;
        }
    }
    if (last_expr == aura::ast::NULL_NODE)
        return FlatStep::ret(EvalResult(make_void()));
    for (std::size_t i = 0; i < count; ++i) {
        auto cid = v.child(i);
        if (cid == aura::ast::NULL_NODE)
            return FlatStep::cont();
        // Issue #4679: Define children read SoA columns; a
        // full NodeView per top-level form was O(W) assembly.
        if (f->tag(cid) == aura::ast::NodeTag::Define) {
            define_count++;
            if (define_count > 1)
                has_multiple_defs = true;
            if (saw_non_define)
                define_after_expr = true;
            const auto dch = f->children(cid);
            letrec_defs.push_back({std::string(p->resolve(f->sym_id(cid))),
                                   dch.empty() ? aura::ast::NULL_NODE : dch[0]});
            letrec_idx.push_back(i);
        } else if (!is_module_prologue(f->get_core(cid))) {
            // Real body expr (not export/require/import).
            saw_non_define = true;
        }
    }

    // Skip NULL_NODE children (left by mutate:move-node / mutate:remove-node)
    std::size_t effective_count = 0;
    for (std::size_t ci = 0; ci < count; ++ci) {
        if (v.child(ci) != aura::ast::NULL_NODE)
            effective_count++;
    }
    if (effective_count < count) {
        // Recount defines / define-after-expr on live children only.
        // Issue #2766: same prologue skip as the primary scan.
        has_multiple_defs = false;
        define_after_expr = false;
        define_count = 0;
        saw_non_define = false;
        letrec_defs.clear();
        letrec_idx.clear();
        for (std::size_t ci = 0; ci < count; ++ci) {
            auto cid = v.child(ci);
            if (cid == aura::ast::NULL_NODE)
                return FlatStep::cont();
            // Issue #4679: Define children read SoA columns; a
            // full NodeView per top-level form was O(W) assembly.
            if (f->tag(cid) == aura::ast::NodeTag::Define) {
                define_count++;
                if (define_count > 1)
                    has_multiple_defs = true;
                if (saw_non_define)
                    define_after_expr = true;
                const auto dch = f->children(cid);
                letrec_defs.push_back({std::string(p->resolve(f->sym_id(cid))),
                                       dch.empty() ? aura::ast::NULL_NODE : dch[0]});
                letrec_idx.push_back(ci);
            } else if (!is_module_prologue(f->get_core(cid))) {
                saw_non_define = true;
            }
        }
    }

    if (has_multiple_defs && !define_after_expr) {
        // Issue #2766 Phase 0: module prologue first so
        // (require …)/(import …) inject bindings before
        // lambda free-var capture, and (export …) records
        // the API set. Independent of textual order among
        // prologue forms and defines.
        //
        // Issue #4818: hoisting is for bindings that already
        // exist. A require whose module path does not resolve
        // yet (the file is written by an earlier form of this
        // body: write-file in a define RHS or a body expr)
        // gains nothing from running first. Such a resolve
        // miss is deferred, not reported: the require runs
        // again at its source position, after the forms
        // before it, and a real miss still fails there. Any
        // other failure (deny, parse error) stops here as before.
        std::vector<std::pair<std::size_t, aura::ast::NodeId>> deferred_requires;
        auto phase0_resolve_miss = [&](aura::ast::NodeId cid, const EvalResult& r) -> bool {
            if (r && !(is_error(*r) && !is_string(*r)))
                return false;
            const auto nv = f->get_core(cid);
            if (nv.tag != aura::ast::NodeTag::Call)
                return false;
            const std::string& why = r ? last_module_load_failure_ : r.error().message;
            constexpr std::string_view kMiss = "cannot resolve '";
            for (std::size_t ci = 1; ci < nv.children.size(); ++ci) {
                auto av = f->get_core(nv.child(ci));
                if (av.tag != aura::ast::NodeTag::LiteralString &&
                    av.tag != aura::ast::NodeTag::Variable)
                    continue;
                auto name = std::string(p->resolve(av.sym_id));
                if (name == "all:" || name.empty())
                    continue;
                if (why.find(std::string(kMiss) + name) != std::string::npos)
                    return true;
            }
            return false;
        };
        for (std::size_t i = 0; i < count; ++i) {
            auto cid = v.child(i);
            if (cid == aura::ast::NULL_NODE)
                continue;
            const auto ctag = f->tag(cid);
            if (ctag != aura::ast::NodeTag::Export && ctag != aura::ast::NodeTag::Call)
                continue;
            if (!is_module_prologue(f->get_core(cid)))
                continue;
            last_module_load_failure_.clear();
            auto raw = eval_flat(*f, *p, cid, eval_env);
            if (ctag == aura::ast::NodeTag::Call && phase0_resolve_miss(cid, raw)) {
                last_module_load_failure_.clear();
                deferred_requires.push_back({i, cid});
                continue;
            }
            auto r = finish_begin_child(std::move(raw), cid, file_root, f);
            if (!r || (is_error(*r) && !is_string(*r)))
                return FlatStep::ret(r);
        }
        {
            auto step = eval_flat_on_begin_letrec(cur, v, eval_env, deferred_requires, letrec_defs,
                                                  letrec_idx, file_root, last_expr, count);
            if (step.kind == FlatStep::Kind::Cont)
                return FlatStep::cont();
            if (step.kind == FlatStep::Kind::Ret)
                return FlatStep::ret(std::move(*step.value));
        }
    }

    // Single define (or no defines) — sequential evaluation
    for (std::size_t i = 0; i < count - 1; ++i) {
        auto cid = v.child(i);
        if (cid == aura::ast::NULL_NODE)
            return FlatStep::cont();
        auto r = finish_begin_child(eval_flat(*f, *p, cid, eval_env), cid, file_root, f);
        if (!r || (is_error(*r) && !is_string(*r)))
            return FlatStep::ret(r);
    }
    // Find last non-NULL child
    current_id = aura::ast::NULL_NODE;
    for (std::size_t i = count; i > 0; --i) {
        auto cid = v.child(i - 1);
        if (cid != aura::ast::NULL_NODE) {
            current_id = cid;
            break;
        }
    }
    if (current_id == aura::ast::NULL_NODE)
        return FlatStep::ret(EvalResult(make_void()));
    // Issue #2570: a non-file begin still tail-calls, and an
    // error value from that form aborts the caller. Issue
    // #4465: the file root reports it at this form instead.
    if (file_root)
        return FlatStep::ret(
            finish_begin_child(eval_flat(*f, *p, current_id, eval_env), current_id, file_root, f));
    return FlatStep::cont(); // TCO: last expression in begin

    return FlatStep::fall();
}

namespace {
    // Issue #5838: the exact callee spellings eval_flat_on_call's probe chain
    // handles (guard, require, when, unless, with-arena, performance-region,
    // evolution-region, with-capability, check-capability, while, try). Each
    // handler matches its own name exactly, so a callee outside this set can
    // never be taken by the chain. KEEP IN SYNC with the handlers' name
    // checks when a walker special form is added.
    [[nodiscard]] constexpr bool is_flat_walker_special_form(std::string_view n) noexcept {
        switch (n.size()) {
            case 3:
                return n == "try";
            case 4:
                return n == "when";
            case 5:
                return n == "guard" || n == "while";
            case 6:
                return n == "unless";
            case 7:
                return n == "require";
            case 10:
                return n == "with-arena";
            case 15:
                return n == "with-capability";
            case 16:
                return n == "evolution-region" || n == "check-capability";
            case 18:
                return n == "performance-region";
            default:
                return false;
        }
    }
    static_assert(is_flat_walker_special_form("performance-region") &&
                  is_flat_walker_special_form("check-capability") &&
                  !is_flat_walker_special_form("abs") && !is_flat_walker_special_form(""));
} // namespace

Evaluator::FlatStep Evaluator::eval_flat_on_call(EvalFlatCursor& cur, const aura::ast::NodeView& v,
                                                 const Env& eval_env) {
    auto& f = cur.f;
    auto& p = cur.p;
    auto& current_env = cur.current_env;
    auto& current_id = cur.current_id;
    auto& tail_env = cur.tail_env;
    auto& tco_pinned = cur.tco_pinned;
    auto& tco = cur.tco;
    if (v.children.empty())
        return FlatStep::ret(EvalResult(make_void()));
    auto callee_id = v.child(0);
    auto callee = f->get_core(callee_id);
    // Inline lambda (arg evals are recursive; body is tail)
    {
        auto step = eval_flat_on_inline_lambda(cur, v, eval_env, callee);
        if (step.kind == FlatStep::Kind::Cont)
            return FlatStep::cont();
        if (step.kind == FlatStep::Kind::Ret)
            return FlatStep::ret(std::move(*step.value));
    }
    // Macro expansion: evaluate args, bind in env, evaluate body (produces template
    // data), then re-evaluate the data as code
    // Issue #5525: resolve the callee name once per call. Fiber calls bypass
    // the #4599 memo, so this path used to resolve for the macro probe and
    // again for the special-form chain (and once more inside the primitive
    // probe).
    //
    // Issue #5838: the name is a view into the pool (no allocation) and is
    // classified once. Only a callee spelled like one of the walker's
    // special forms enters the probe chain below; every other call (the
    // common closure / prim / ext call) skips ~15 probe calls and the
    // per-call std::string. The owned copy is materialized only for a
    // special form or a macro hit, whose handlers take a std::string.
    const bool callee_is_var = callee.tag == aura::ast::NodeTag::Variable;
    // Issue #5838: if this call site is already cached as CallNoPrim under
    // current macro_gen / top_gen / cap, skip pool resolve, special-form
    // classification, macro table probe, and/or, and primitive lookup.
    bool fast_known_closure_call = false;
    if (callee_is_var && aura::serve::g_current_fiber == nullptr &&
        callee.sym_id != aura::ast::INVALID_SYM && eval_env.binding_mirrors_aligned()) {
        const auto cc_uid = static_cast<std::uint32_t>(current_id);
        const auto& nrb = name_res_by_node();
        if (cc_uid < nrb.size()) {
            const auto& cc = nrb[cc_uid];
            if (cc.kind == NameResEntry::Kind::CallNoPrim && cc.sym == callee.sym_id &&
                cc.aux == macro_gen_tag() && cc.top_gen == top_bind_gen_ &&
                cc.cap == eval_env.cap_snapshot().get()) {
                fast_known_closure_call = true;
            }
        }
    }
    const std::string_view callee_sv = (callee_is_var && !fast_known_closure_call)
                                           ? p->resolve(callee.sym_id)
                                           : std::string_view{};
    const bool callee_special =
        callee_is_var && !fast_known_closure_call && is_flat_walker_special_form(callee_sv);
    std::string callee_name;
    if (callee_special)
        callee_name = std::string(callee_sv);
    // Issue #5730: guard is a stdlib macro, but the walker evaluates it as a
    // special form from the caller's AST. Intercept BEFORE macro expansion;
    // the legacy defmacro data path cannot preserve caller locals.
    if (callee_special) {
        auto step = eval_flat_on_guard(cur, v, eval_env, callee_name, callee);
        if (step.kind == FlatStep::Kind::Cont)
            return FlatStep::cont();
        if (step.kind == FlatStep::Kind::Ret)
            return FlatStep::ret(std::move(*step.value));
    }
    // Issue #4599 follow-up: an empty registry cannot match.
    // Every call used to pay a pool resolve + std::string +
    // hash-table probe here before the prim/closure paths.
    if (callee_is_var && !fast_known_closure_call && !macros_.empty()) {
        auto macro_it = macros_.find(callee_sv);
        if (macro_it != macros_.end()) {
            if (!callee_special)
                callee_name = std::string(callee_sv);
            const std::string& cname = callee_name;
            // Issue #4901: a procedure defined by an earlier
            // form keeps the definition in effect when that
            // form finished (force-soa evaluates one form at
            // a time, so the static pass never saw it).
            auto md_pin_4901 = pinned_macro_def_4901(cname, f, macro_it->second);
            auto& md = md_pin_4901 ? *md_pin_4901 : macro_it->second;
            bool is_rest = md.dotted;
            // Issue #4834: a macro call is fixed-arity unless
            // the macro declares a trailing rest parameter.
            // Extra arguments used to be dropped silently and
            // a missing one surfaced as "unbound variable:
            // <formal>" pointing INSIDE the macro body, which
            // hid the caller's mistake. Reject at the call site
            // for hygienic and legacy macros alike.
            const std::size_t provided_args = v.children.empty() ? 0 : v.children.size() - 1;
            const std::size_t regular_params =
                is_rest ? (md.params.empty() ? 0 : md.params.size() - 1) : md.params.size();
            if (is_rest ? provided_args < regular_params : provided_args != regular_params) {
                std::string expected = std::to_string(regular_params);
                if (is_rest)
                    expected += "+";
                const auto arity_line = f->line(current_id) == 0 ? 1u : f->line(current_id);
                const auto arity_col = f->col(current_id) == 0 ? 1u : f->col(current_id);
                const bool singular = regular_params == 1 && !is_rest;
                return FlatStep::ret(std::unexpected(aura::diag::Diagnostic{
                    aura::diag::ErrorKind::ArityMismatch,
                    "macro " + cname + ": expected " + expected + " argument" +
                        (singular ? "" : "s") + ", got " + std::to_string(provided_args),
                    aura::diag::SourceLocation{arity_line, arity_col, diag_fid_4916(f)},
                    current_id}));
            }

            // Issue #334: env-binding path for
            // `define-hygienic-macro*` (md.preserved).
            // The macro args are bound in a child env
            // (name → ast_to_data), and the body is
            // evaluated in that env. This makes the
            // body's Variable refs resolve to the
            // literal arg values directly — the same
            // behavior as the legacy `defmacro` path.
            // Used by symbol-generating macros like
            // define-struct where `name` should
            // resolve to the literal symbol and
            // `fields` to the literal field list.
            {
                auto step =
                    eval_flat_on_macro_preserved(cur, v, eval_env, cname, md, is_rest, callee);
                if (step.kind == FlatStep::Kind::Cont)
                    return FlatStep::cont();
                if (step.kind == FlatStep::Kind::Ret)
                    return FlatStep::ret(std::move(*step.value));
            }

            // Issue #120: hygienic macros use clone_macro_body
            // with a name_map (single-eval AST substitution +
            // automatic gensym for template-introduced
            // bindings). Non-hygienic macros keep the legacy
            // double-eval path for backward compatibility.
            //
            // Issue #2018: hygienic rest params — build a
            // (list remaining...) AST for the rest binding
            // and put it in subst so free uses of the rest
            // identifier expand to the rest-arg list. Nested
            // dotted lambdas inside the body get `__rest_`
            // gensym via clone_macro_body pre-scan.
            {
                auto step =
                    eval_flat_on_macro_hygienic(cur, v, eval_env, cname, md, is_rest, callee);
                if (step.kind == FlatStep::Kind::Cont)
                    return FlatStep::cont();
                if (step.kind == FlatStep::Kind::Ret)
                    return FlatStep::ret(std::move(*step.value));
            }

            {
                auto step = eval_flat_on_macro_legacy(cur, v, eval_env, cname, md, is_rest, callee);
                if (step.kind == FlatStep::Kind::Cont)
                    return FlatStep::cont();
                if (step.kind == FlatStep::Kind::Ret)
                    return FlatStep::ret(std::move(*step.value));
            }
        }
    }
    // Built-in require: (require mod-name) — symbol, not string
    // Phase 4: prefix by default. (require std/list) → (import "std/list" "list:")
    //          (require std/list all:) → (import "std/list")  (backward compat)
    if (callee_special) {
        auto step = eval_flat_on_require(cur, v, eval_env, callee);
        if (step.kind == FlatStep::Kind::Cont)
            return FlatStep::cont();
        if (step.kind == FlatStep::Kind::Ret)
            return FlatStep::ret(std::move(*step.value));
    }
    // try/catch: (try body (catch (var) handler))
    // body is evaluated; if it returns an error, handler is evaluated with var
    // bound
    if (callee_special) {
        const std::string& cname = callee_name;
        // when: (when cond body...) — evaluate body only if cond is truthy
        {
            auto step = eval_flat_on_when(cur, v, eval_env, cname);
            if (step.kind == FlatStep::Kind::Cont)
                return FlatStep::cont();
            if (step.kind == FlatStep::Kind::Ret)
                return FlatStep::ret(std::move(*step.value));
        }
        // unless: (unless cond body...) — body only if cond is falsy
        {
            auto step = eval_flat_on_unless(cur, v, eval_env, cname);
            if (step.kind == FlatStep::Kind::Cont)
                return FlatStep::cont();
            if (step.kind == FlatStep::Kind::Ret)
                return FlatStep::ret(std::move(*step.value));
        }
        // with-arena: (with-arena (size) body...)
        {
            auto step = eval_flat_on_with_arena(cur, v, eval_env, cname);
            if (step.kind == FlatStep::Kind::Cont)
                return FlatStep::cont();
            if (step.kind == FlatStep::Kind::Ret)
                return FlatStep::ret(std::move(*step.value));
        }
        // performance-region: (performance-region body...)
        {
            auto step = eval_flat_on_performance_region(cur, v, eval_env, cname);
            if (step.kind == FlatStep::Kind::Cont)
                return FlatStep::cont();
            if (step.kind == FlatStep::Kind::Ret)
                return FlatStep::ret(std::move(*step.value));
        }
        // evolution-region: (evolution-region body...)
        {
            auto step = eval_flat_on_evolution_region(cur, v, eval_env, cname);
            if (step.kind == FlatStep::Kind::Cont)
                return FlatStep::cont();
            if (step.kind == FlatStep::Kind::Ret)
                return FlatStep::ret(std::move(*step.value));
        }
        // with-capability: (with-capability cap-name body...)
        // Bind capabilities as special variables in the environment.
        {
            auto step = eval_flat_on_with_capability(cur, v, eval_env, cname);
            if (step.kind == FlatStep::Kind::Cont)
                return FlatStep::cont();
            if (step.kind == FlatStep::Kind::Ret)
                return FlatStep::ret(std::move(*step.value));
        }
        // check-capability: (check-capability "Name") — look up %cap:Name binding
        {
            auto step = eval_flat_on_check_capability(cur, v, eval_env, cname);
            if (step.kind == FlatStep::Kind::Cont)
                return FlatStep::cont();
            if (step.kind == FlatStep::Kind::Ret)
                return FlatStep::ret(std::move(*step.value));
        }

        // while: (while cond body ...) — re-evaluate cond, then every
        // body form in order (Issue #4466). Repeat.
        {
            auto step = eval_flat_on_while(cur, v, eval_env, cname, callee);
            if (step.kind == FlatStep::Kind::Cont)
                return FlatStep::cont();
            if (step.kind == FlatStep::Kind::Ret)
                return FlatStep::ret(std::move(*step.value));
        }

        {
            auto step = eval_flat_on_try(cur, v, eval_env, cname, callee);
            if (step.kind == FlatStep::Kind::Cont)
                return FlatStep::cont();
            if (step.kind == FlatStep::Kind::Ret)
                return FlatStep::ret(std::move(*step.value));
        }

        // Issue #5730: guard from the caller's AST.
        {
            auto step = eval_flat_on_guard(cur, v, eval_env, cname, callee);
            if (step.kind == FlatStep::Kind::Cont)
                return FlatStep::cont();
            if (step.kind == FlatStep::Kind::Ret)
                return FlatStep::ret(std::move(*step.value));
        }
    }

    if (!fast_known_closure_call) {
        {
            auto step = eval_flat_on_and_or(cur, v, eval_env, callee);
            if (step.kind == FlatStep::Kind::Cont)
                return FlatStep::cont();
            if (step.kind == FlatStep::Kind::Ret)
                return FlatStep::ret(std::move(*step.value));
        }

        // Primitive call (all arg evals are recursive).
        // Issue #2873: only take the prim fast-path when the name is
        // not shadowed by an env binding. Env::lookup returns a
        // PrimitiveRef for bare prim names (fallback) and cells/
        // closures for user bindings — so `(let take …)` / named-let
        // loop names that collide with list prims (take/drop/map/…)
        // must fall through to the closure TCO path, not invoke the
        // prim. Multi-frame load-sim patterns used `let take` and
        // silently returned empty instead of iterating.
        {
            // Issue #5838: hand over the resolved name only when it was
            // materialized; otherwise the prim probe resolves on a memo miss.
            auto step = eval_flat_on_primitive(cur, v, eval_env, callee, callee_id,
                                               callee_name.empty() ? nullptr : &callee_name);
            if (step.kind == FlatStep::Kind::Cont)
                return FlatStep::cont();
            if (step.kind == FlatStep::Kind::Ret)
                return FlatStep::ret(std::move(*step.value));
        }
    }
    // Closure call (eval func + arg evals are recursive; body is tail)
    // Issue #5838 phase 3: resolve Variable callee through try_fast_variable_read_sym
    // without entering a nested eval_flat / eval_flat_body frame.
    types::EvalValue fn_fast{};
    EvalResult fn =
        (callee_is_var && try_fast_variable_read_sym(f, p, callee.sym_id, eval_env, fn_fast))
            ? EvalResult(fn_fast)
            : eval_flat(*f, *p, callee_id, eval_env);
    if (!fn)
        return FlatStep::ret(fn);
    TwPinResult pin_fn(fn);
    {
        auto step = eval_flat_on_closure(cur, v, eval_env, fn, callee);
        if (step.kind == FlatStep::Kind::Cont)
            return FlatStep::cont();
        if (step.kind == FlatStep::Kind::Ret)
            return FlatStep::ret(std::move(*step.value));
    }
    // Functor instantiation: callee is a %functor marker
    {
        auto step = eval_flat_on_functor(cur, v, eval_env, fn, callee);
        if (step.kind == FlatStep::Kind::Cont)
            return FlatStep::cont();
        if (step.kind == FlatStep::Kind::Ret)
            return FlatStep::ret(std::move(*step.value));
    }

    // Primitive value call: callee is a PrimitiveRef (passed as value, not a
    // Variable node)
    {
        auto step = eval_flat_on_prim_value(cur, v, eval_env, fn);
        if (step.kind == FlatStep::Kind::Cont)
            return FlatStep::cont();
        if (step.kind == FlatStep::Kind::Ret)
            return FlatStep::ret(std::move(*step.value));
    }
    {
        auto step = eval_flat_on_cannot_call(cur, v, eval_env, callee, fn);
        if (step.kind == FlatStep::Kind::Cont)
            return FlatStep::cont();
        if (step.kind == FlatStep::Kind::Ret)
            return FlatStep::ret(std::move(*step.value));
    }
    return FlatStep::fall();
}

EvalResult Evaluator::finish_begin_child(EvalResult r, aura::ast::NodeId form, bool file_root,
                                         aura::ast::FlatAST* flat) {
    if (r && file_root && is_error(*r) && !is_string(*r))
        r = file_mode_escaped_primitive(*this, *r, *flat, form);
    // Issue #4471: resume after this top-level form. The diagnostic
    // location can be an earlier define body.
    if (file_root && !r) {
        const auto nv = flat->get(form);
        if (nv.line > 0)
            set_file_resume_form(aura::diag::SourceLocation{nv.line, nv.col == 0 ? 1u : nv.col, 0});
    }
    return r;
}

void Evaluator::eval_flat_sample_memory() {
    // ── Memory pressure auto-governance sampling (P1) ─────────
    // Every sample_every_ calls to eval_flat, recompute pressure
    // and (if policy allows) auto-trigger gc-module for the top arena.
    // Outside the hot path for typical evals (default 1-in-1000).
    // Issue #991: thread_local counters (shared Evaluator, multi-worker).
    thread_local std::size_t t_last_auto_gc_eval_depth = 0;
    thread_local std::string t_last_warn_level;
    {
        sample_counter_.store(0, std::memory_order_relaxed);
        // Snapshot arena state. Inline rather than refactoring into
        // a shared helper to avoid std::function capture-lifetime issues.
        struct Snap {
            std::string name;
            double used;
            double cap;
            int pct;
        };
        std::vector<Snap> snaps;
        double total_used = 0.0, total_cap = 0.0;
        if (arena_) {
            auto s = arena_->stats();
            double u = static_cast<double>(s.used) / 1048576.0;
            double c = static_cast<double>(s.capacity) / 1048576.0;
            snaps.push_back({"main", u, c, c > 0 ? static_cast<int>(u / c * 100.0) : 0});
            total_used += u;
            total_cap += c;
        }
        if (arena_group_) {
            for (auto& [full_name, stats] : arena_group_->module_stats()) {
                auto slash = full_name.rfind('/');
                auto short_name =
                    slash == std::string::npos ? full_name : full_name.substr(slash + 1);
                double u = static_cast<double>(stats.used) / 1048576.0;
                double c = static_cast<double>(stats.capacity) / 1048576.0;
                snaps.push_back({short_name, u, c, c > 0 ? static_cast<int>(u / c * 100.0) : 0});
                total_used += u;
                total_cap += c;
            }
        }
        int overall = total_cap > 0 ? static_cast<int>(total_used / total_cap * 100.0) : 0;
        std::string level = "low";
        if (overall >= 95)
            level = "critical";
        else if (overall >= 80)
            level = "high";
        else if (overall >= 60)
            level = "medium";

        // Log warning on level transitions (avoid spam — only log when
        // the level string changes from the last warned one).
        if (level != t_last_warn_level && (level == "high" || level == "critical")) {
            std::println(std::cerr,
                         "[memory-pressure] WARNING: level={} overall-pct={} total-used={:.1f}MB",
                         level, overall, total_used);
            t_last_warn_level = level;
        } else if (level == "low" || level == "medium") {
            t_last_warn_level = level;
        }

        // Auto-gc: only at critical AND policy enabled AND cooldown elapsed.
        if (memory_policy_.auto_gc && level == "critical" &&
            eval_depth_ctx() - t_last_auto_gc_eval_depth > memory_policy_.cooldown_evals) {
            // Find top arena (highest used-pct, then largest used, then name asc).
            std::string top_name;
            int top_pct = 0;
            double top_used = 0.0;
            for (auto& s : snaps) {
                if (s.pct > top_pct || (s.pct == top_pct && s.used > top_used) ||
                    (s.pct == top_pct && s.used == top_used && s.name < top_name)) {
                    top_name = s.name;
                    top_pct = s.pct;
                    top_used = s.used;
                }
            }
            if (!top_name.empty()) {
                std::println(std::cerr, "[memory-pressure] AUTO-GC: freeing arena '{}' ({}% full)",
                             top_name, top_pct);
                gc_module(top_name);
                t_last_auto_gc_eval_depth = eval_depth_ctx();
                last_auto_gc_eval_depth_ctx() = eval_depth_ctx();
            }
        }
    }
}

void Evaluator::sample_heap_budget(bool force) {
    if (force) {
        // A native/IR/scheduler caller may arrive far more often than a node
        // visit; one /proc read per 5 ms is enough to feed the pacer.
        const auto now_us = aura::gc_trace::now_steady_us();
        if (now_us - t_gc_budget_force_sample_us < 5'000)
            return;
        t_gc_budget_force_sample_us = now_us;
    } else if ((++t_gc_budget_poll_tick & 0x3FF) != 0) {
        return;
    }
    const auto budget = aura::heap_budget::snapshot();
    gc_heap_limit_bytes_.store(budget.limit, std::memory_order_relaxed);
    gc_heap_budget_bytes_.store(budget.budget, std::memory_order_relaxed);
    gc_heap_rss_bytes_.store(budget.rss, std::memory_order_relaxed);
    gc_heap_native_bytes_.store(budget.native_reserved, std::memory_order_relaxed);
    gc_heap_aura_rss_bytes_.store(budget.aura_rss, std::memory_order_relaxed);
    if (budget.pressure) {
        gc_budget_pressure_events_.fetch_add(1, std::memory_order_relaxed);
        gc_budget_pressure_pending_.store(true, std::memory_order_relaxed);
    }
    // Issue #5742: idle-shaped pressure. Above half the budget, ask for a
    // full reclaim at most every 5 s; after it, the Aura-heap watermark keeps
    // a large live set from triggering again until it grows another 50%.
    if (budget.budget != 0 && budget.aura_rss >= budget.budget / 2) {
        const auto now_us = aura::gc_trace::now_steady_us();
        auto last_us = gc_budget_idle_last_us_.load(std::memory_order_relaxed);
        const auto post = gc_idle_post_reclaim_rss_.load(std::memory_order_relaxed);
        const bool grew = post == 0 || budget.aura_rss > post + post / 2;
        if (grew && now_us >= last_us + 5'000'000 &&
            gc_budget_idle_last_us_.compare_exchange_strong(last_us, now_us,
                                                            std::memory_order_relaxed)) {
            gc_budget_idle_triggers_.fetch_add(1, std::memory_order_relaxed);
            gc_budget_idle_reclaim_pending_.store(true, std::memory_order_relaxed);
        }
    }
    if (budget.exceeded)
        force_reclaim_on_budget_exceeded(budget.budget, budget.aura_rss);
}

void Evaluator::force_reclaim_on_budget_exceeded(std::uint64_t budget_bytes,
                                                 std::uint64_t aura_rss) {
    if (budget_bytes == 0)
        return;
    // Issue #5922: an incremental cycle can advance one bounded slice per
    // safepoint while the heap keeps climbing; latching OOM then aborts a run
    // whose garbage a full cycle would have returned. Give the full collector
    // one chance first. A failed/stood-down cycle still latches, so a
    // genuinely live set remains fail-closed.
    std::uint64_t final_rss = aura_rss;
    if (!gc_heap_budget_exceeded_.load(std::memory_order_relaxed) && !t_budget_force_reclaim &&
        !t_tw_blocked_wait_collect) {
        // Issue #5927: RAII, so a bad_alloc from the reclaim does not leave
        // this thread permanently unable to force the next one.
        const BudgetForceReclaimGuard force_reclaim;
        (void)reclaim_tw_unreachable_now();
        const auto after = aura::heap_budget::snapshot();
        final_rss = after.aura_rss;
        gc_heap_rss_bytes_.store(after.rss, std::memory_order_relaxed);
        gc_heap_native_bytes_.store(after.native_reserved, std::memory_order_relaxed);
        gc_heap_aura_rss_bytes_.store(after.aura_rss, std::memory_order_relaxed);
        if (!after.exceeded) {
            gc_budget_force_reclaim_attempts_.store(0, std::memory_order_relaxed);
            gc_budget_pressure_pending_.store(false, std::memory_order_relaxed);
            gc_budget_idle_reclaim_pending_.store(false, std::memory_order_relaxed);
        } else if (gc_budget_force_reclaim_attempts_.load(std::memory_order_relaxed) < 2) {
            // A full cycle may need a second sample to settle after
            // returning pages; do not abort on the first over-line snapshot.
            gc_budget_force_reclaim_attempts_.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (final_rss > budget_bytes &&
        gc_budget_force_reclaim_attempts_.load(std::memory_order_relaxed) >= 2 &&
        !gc_heap_budget_exceeded_.exchange(true, std::memory_order_relaxed)) {
        gc_heap_budget_exceeded_total_.fetch_add(1, std::memory_order_relaxed);
        std::fprintf(stderr,
                     "AURA_HEAP_BUDGET: exceeded: %llu MiB resident (%llu MiB aura, "
                     "%llu MiB native reserved) of %llu MiB budget (AURA_HEAP_MAX); "
                     "evaluation returns OutOfMemory\n",
                     static_cast<unsigned long long>(gc_heap_rss_bytes_.load() >> 20),
                     static_cast<unsigned long long>(gc_heap_aura_rss_bytes_.load() >> 20),
                     static_cast<unsigned long long>(gc_heap_native_bytes_.load() >> 20),
                     static_cast<unsigned long long>(budget_bytes >> 20));
    }
}

void Evaluator::run_budget_force_reclaim_for_test(std::uint64_t budget_bytes,
                                                  std::uint64_t aura_rss) {
    force_reclaim_on_budget_exceeded(budget_bytes, aura_rss);
}

bool Evaluator::tw_budget_force_reclaim_probe_for_test() const noexcept {
    return t_budget_force_reclaim;
}

void Evaluator::arm_reclaim_badalloc_for_test() noexcept {
    t_inject_badalloc_on_reclaim = true;
}

std::optional<EvalResult> Evaluator::eval_flat_prepare_visit(EvalFlatCursor& cur,
                                                             std::uint16_t& body_gen,
                                                             aura::ast::FlatAST*& body_gen_flat,
                                                             const Env& eval_env,
                                                             aura::ast::NodeView& out) {
    auto& f = cur.f;
    auto& p = cur.p;
    auto& current_env = cur.current_env;
    auto& current_id = cur.current_id;
    // Issue #5477 follow-up: a frame that TCOs onto the workspace flat
    // (or a nested eval that entered through another flat) registers as a
    // reader before its first node read. The closure apply sites do the
    // epoch handshake that makes a mid-entry mutation fail closed; here we
    // only need the registration for the rest of the frame.
    if (f == workspace_flat_ && cur.ws_reader_flat != f && !any_active_mutation_boundary() &&
        !eval_current_holds_shared_pin()) {
        aura::ast::FlatAST::enter_body_reader();
        cur.ws_reader_flat = f;
    }
    // Park, and reclaim if this thread owes a sweep, before any fast return.
    // Integer calls then skip the intern-pool generation and current-flat
    // publish loads. The if / self-call still run the full prologue.
    // Issue #4713: this visit-entry pair is the walker back-edge. One
    // safepoint per node is the park; the second pair used to repeat the
    // same two loads on the miss path (Issue #5532).
    tw_stw_safepoint();
    // Issue #5742 / #5927: one budget sample every 1024 visits (plus the
    // IR / scheduler / JIT call sites that never reach this back-edge).
    sample_heap_budget();
    // Issue #5729: the allocation window is the primary trigger; the
    // process-global pending flag is polled on a stride so a sibling loop
    // that allocates nothing still serves a sweep a fiber exit asked for.
    // Issue #5761: the same stride graduates a full fiber-private window. The
    // shared collection may run on another thread (the server's main thread,
    // a certified sibling), so this body would otherwise never see a due
    // window and its private frame would only grow.
    if (tw_reclaim_due()) {
        maybe_reclaim_tw_unreachable();
    } else if (((++t_tw_pending_poll) % kTwPendingPollStride) == 0) {
        maybe_graduate_fiber_private_heap();
        if (aura_gc_pending_reclaim() ||
            gc_budget_idle_reclaim_pending_.load(std::memory_order_relaxed))
            maybe_reclaim_tw_unreachable();
    }
    // Issue #5742: the reclaim sample latches when RSS passes the budget; turn
    // it into a catchable OutOfMemory diagnostic instead of letting the kernel
    // OOM-kill the process. The latch is consumed so the catch handler can run.
    if (gc_heap_budget_exceeded_.load(std::memory_order_relaxed)) [[unlikely]] {
        (void)take_gc_heap_budget_exceeded();
        return std::unexpected(Diagnostic{
            ErrorKind::OutOfMemory,
            std::format("heap budget exceeded: {} MiB resident of {} MiB (AURA_HEAP_MAX)",
                        gc_heap_rss_bytes_.load(std::memory_order_relaxed) >> 20,
                        gc_heap_budget_bytes_.load(std::memory_order_relaxed) >> 20)});
    }
    // Issue #5722: a deferred reclaim window accumulated more than the
    // backpressure cap. Return a catchable OOM instead of growing to 17 GiB
    // (and then indexing CellHeap's fixed block array out of bounds).
    if (take_gc_defer_backpressure()) [[unlikely]] {
        return std::unexpected(
            Diagnostic{ErrorKind::OutOfMemory,
                       "GC deferred while unreclaimed allocations exceeded the backpressure cap"});
    }
    if (aura::serve::g_current_fiber == nullptr && f != nullptr && p != nullptr &&
        !eval_env.is_shared_top_env()) {
        for (int i = 0; i < tls_fast_i_n_5066; ++i) {
            FastISite& site = tls_fast_i_5066[i];
            if (site.flat != f || site.node != current_id || site.flat_gen != f->generation())
                continue;
            if (auto v = eval_fast_site_5066(top_bind_gen_,
                                             g_cell_store_gen_5066.load(std::memory_order_acquire),
                                             *f, *p, eval_env, site, 0))
                return EvalResult(*v);
            break;
        }
    }
    // Issue #4717 (P5): read-mostly publish. This pair is the
    // per-eval "current source" hint; a store per node visit made all
    // bodies write one shared cache line on every node, so every
    // fiber's copy of that line was invalidated by every other fiber
    // (the store is an exclusive grab even when the value is
    // unchanged). Re-stamp only when the line does not already hold
    // this body's pointers: the post-condition ("after this point the
    // hint is f/p unless another body races") is unchanged, but the
    // steady state leaves the line shared-clean and the per-node cost
    // is two relaxed loads off a line that stays in S.
    if (current_flat_.load(std::memory_order_relaxed) != f)
        current_flat_.store(f, std::memory_order_relaxed);
    if (current_pool_.load(std::memory_order_relaxed) != p)
        current_pool_.store(p, std::memory_order_relaxed);
    // Issue #5342: a nested eval body restores the caller's name-cache
    // bucket when it returns; the callee body's entries stay in their own.
    const auto dbg_prev_nr_uid = name_res_uid();
    struct NameResScope5342 {
        Evaluator* ev;
        std::uint64_t prev;
        ~NameResScope5342() { ev->name_res_restore_uid(prev); }
    } nr_scope_5342{this, dbg_prev_nr_uid};
    // Issue #3457: SymId intern is pool-local. TCO / nested
    // eval / a fresh CompilerService::eval snippet swap `p`.
    // Issue #5838 phase 4: a closure body entered with the caller's flat/pool
    // already current does not need these two rebind probes.
    if (std::exchange(cur.direct_body_same_flat_pool, false)) {
        // both already bound by the caller's prepare
    } else {
        bind_sym_intern_pool(p);
        // Issue #4524: float literal intern is flat-scoped (node ids).
        bind_float_intern_flat(f);
    }
    if (current_id == aura::ast::NULL_NODE)
        return EvalResult(make_void());
    // Issue #273: catch stale NodeIds before tree-walker field access.
    // Softened to runtime Diagnostic so a COW/swap-workspace boundary
    // that leaves current_id with node_gen_[id] != generation_ returns
    // a friendly InternalError instead of aborting the test binary.
    // Callers that need the debug assertion can use f->is_valid() +
    // f->is_live_node() checks at higher layers.
    // Issue #3523 / #3388: is_valid(NodeId) is observe-only (no
    // write-up). Macro expand bumps generation_ and restamps
    // MacroIntroduced only; residual live slots lag. Eval of the
    // current tree is the layout face — refresh live current_id
    // then re-check. Free-list tombstones stay InternalError.
    //
    // Issue #4717 (P5): the observe-only predicate
    // (id in range && node_gen_[id] == generation_) is answered from a
    // loop-local generation snapshot so the interpreter does not pay
    // is_valid()'s shared-line counter RMW on every node visit. The
    // snapshot can only ACCEPT a slot whose generation equals the
    // snapshot generation while the workspace generation still equals
    // it, i.e. exactly what is_valid() would accept; any mismatch —
    // TCO re-point of f, a mid-body restamp, a generation bump, a
    // recycled slot (node_gen_ == 0) or an out-of-range id — falls
    // into the exact oracle below, which keeps the #3523 restamp and
    // the #4349 StaleWorkspace refusal byte-for-byte.
    if (f != body_gen_flat) {
        body_gen_flat = f;
        body_gen = f->generation();
    }
    const auto live_gen = f->generation();
    if (live_gen != body_gen || current_id >= f->size() ||
        f->node_gen_for(current_id) != live_gen) {
        if (!f->is_valid(current_id)) {
            if (f->is_live_node(current_id))
                f->restamp_node_generation(current_id);
            if (!f->is_valid(current_id)) {
                // Issue #4758: a sibling fiber's string eval bumps
                // generation_ between the restamp and this recheck. The
                // slot is still this workspace's live node; align it
                // again and keep going. A free-list tombstone
                // (node_gen_ == 0) is the #4349 mutate :restore case.
                if (f->is_live_node(current_id))
                    f->restamp_node_generation(current_id);
                else
                    return std::unexpected(
                        Diagnostic{ErrorKind::StaleWorkspace,
                                   "stale node id (gen mismatch): the workspace "
                                   "changed under compiled definitions (mutate :restore) "
                                   "— run (eval-current) to re-bind, then retry"});
            }
        }
        // Re-validate the snapshot against whatever the slow path
        // just settled (restamp_node_generation writes node_gen_ from
        // the live generation).
        body_gen_flat = f;
        body_gen = f->generation();
    }
    if (current_id >= f->size())
        return std::unexpected(Diagnostic{ErrorKind::InternalError, "invalid node id"});
    // Issue #4599: ints, locals, and cached prim calls skip FlatAST::get.
    // nullopt falls through. An engaged error is returned as-is.
    if (auto hot = try_eval_flat_hot(*f, *p, current_id, eval_env))
        return *hot;
    // Issue #4682: clean cached non-leaf nodes return before
    // FlatAST::get assembles a NodeView (child PCV + field copies).
    // eval-current re-walks every top-level form of a W-define
    // workspace; each clean Define paid a full NodeView assemble
    // only to hit the cache below. Same predicate, SoA columns.
    {
        const auto t0 = f->tag(current_id);
        if (t0 != aura::ast::NodeTag::LiteralInt && t0 != aura::ast::NodeTag::LiteralFloat &&
            t0 != aura::ast::NodeTag::LiteralString && t0 != aura::ast::NodeTag::Variable &&
            !f->is_dirty(current_id)) {
            auto cached = f->get_cached_value(current_id);
            if (cached != aura::ast::FlatAST::kNotCached)
                return EvalResult(EvalValue(cached));
        }
    }
    auto v = f->get_core(current_id);

    // Issue #5532: the clean-cache test above already returned. Repeating
    // it on v.tag walked the same columns get() just assembled.

    // Issue #5477: own the borrowed SoA spans before dispatch. A sibling
    // workspace mutation can append/reallocate children_/params_ while
    // this frame evaluates the node's arguments; the NodeView's spans
    // would then point at freed storage, and the child ids read after
    // the reallocation name unrelated forms (the observed Closure-in-+
    // failure: id 0 for both arguments). Copy immediately after get(),
    // so the id list this dispatch walks is a stable snapshot. Only the
    // workspace flat is mutated by another fiber; every other flat keeps
    // the zero-copy path.
    if (f == workspace_flat_) {
        const auto nch = v.children.size();
        if (nch <= EvalFlatCursor::kWsSnapInline) {
            std::copy(v.children.begin(), v.children.end(), cur.ws_children_inline.begin());
            v.children = std::span<const aura::ast::NodeId>(cur.ws_children_inline.data(), nch);
        } else {
            cur.ws_children_heap.assign(v.children.begin(), v.children.end());
            v.children = std::span<const aura::ast::NodeId>(cur.ws_children_heap.data(),
                                                            cur.ws_children_heap.size());
        }
        const auto npar = v.params.size();
        if (npar <= EvalFlatCursor::kWsSnapInline) {
            std::copy(v.params.begin(), v.params.end(), cur.ws_params_inline.begin());
            v.params = std::span<const aura::ast::SymId>(cur.ws_params_inline.data(), npar);
        } else {
            cur.ws_params_heap.assign(v.params.begin(), v.params.end());
            v.params = std::span<const aura::ast::SymId>(cur.ws_params_heap.data(),
                                                         cur.ws_params_heap.size());
        }
        const auto nann = v.param_annotations.size();
        if (nann <= EvalFlatCursor::kWsSnapInline) {
            std::copy(v.param_annotations.begin(), v.param_annotations.end(),
                      cur.ws_ann_inline.begin());
            v.param_annotations =
                std::span<const aura::ast::NodeId>(cur.ws_ann_inline.data(), nann);
        } else {
            cur.ws_ann_heap.assign(v.param_annotations.begin(), v.param_annotations.end());
            v.param_annotations =
                std::span<const aura::ast::NodeId>(cur.ws_ann_heap.data(), cur.ws_ann_heap.size());
        }
    }

    out = v;
    return std::nullopt;
}

Evaluator::FlatStep Evaluator::eval_flat_on_begin_letrec(
    EvalFlatCursor& cur, const aura::ast::NodeView& v, const Env& eval_env,
    std::vector<std::pair<std::size_t, aura::ast::NodeId>>& deferred_requires,
    std::vector<std::pair<std::string, aura::ast::NodeId>>& letrec_defs,
    std::vector<std::size_t>& letrec_idx, bool file_root, aura::ast::NodeId last_expr,
    std::size_t count) {
    auto& f = cur.f;
    auto& p = cur.p;
    auto& current_env = cur.current_env;
    auto& current_id = cur.current_id;
    auto& tail_env = cur.tail_env;
    auto& tco_pinned = cur.tco_pinned;
    auto& tco = cur.tco;
    auto is_module_prologue = [&](const aura::ast::NodeView& nv) -> bool {
        if (nv.tag == aura::ast::NodeTag::Export)
            return true;
        if (nv.tag != aura::ast::NodeTag::Call || nv.children.empty())
            return false;
        auto head = f->get_core(nv.child(0));
        if (head.tag != aura::ast::NodeTag::Variable)
            return false;
        auto hn = p->resolve(head.sym_id);
        return hn == "require" || hn == "import";
    };
    // Issue #4818: run deferred requires whose source
    // position is before `upto`, in source order.
    std::size_t deferred_next = 0;
    auto run_deferred_before = [&](std::size_t upto) -> EvalResult {
        while (deferred_next < deferred_requires.size() &&
               deferred_requires[deferred_next].first < upto) {
            auto dcid = deferred_requires[deferred_next++].second;
            auto r = finish_begin_child(eval_flat(*f, *p, dcid, eval_env), dcid, file_root, f);
            if (!r || (is_error(*r) && !is_string(*r)))
                return r;
        }
        return EvalResult(make_void());
    };
    // Phase 1: pre-allocate cells for all defines
    // This ensures all function names are visible to each other
    // (and module private free-vars survive export filtering:
    // closures capture a snapshot via alloc_env_frame_from_env
    // that includes sibling cells, not only parent_id).
    std::vector<std::size_t> cell_ids;
    {
        auto& mutable_env = const_cast<Env&>(eval_env);
        // Issue #1482 restore: pool so multi-define cells land on
        // bindings_symid_ and survive lambda capture (nested
        // recursive helpers like seen? in tools/ast-viz.aura).
        if (p)
            mutable_env.set_pool(p);

        // #4679: index last local cell per name once (was an
        // O(W*bindings) scan).
        constexpr std::size_t kLetrecIndexMin = 16;
        const bool use_index = letrec_defs.size() >= kLetrecIndexMin;
        std::unordered_map<std::string, std::size_t> last_cell;
        if (use_index) {
            const auto& bs = mutable_env.bindings();
            last_cell.reserve(bs.size() + letrec_defs.size());
            for (const auto& b : bs) {
                if (is_cell(b.second))
                    last_cell[b.first] = as_cell_id(b.second);
            }
        }
        cell_ids.reserve(letrec_defs.size());
        for (auto& d : letrec_defs) {
            // Issue #2571: re-entering a multi-define begin
            // inside (while …) must reuse an existing cell
            // for the same name. Fresh bind() stacks a new
            // cell; if set! resolved the oldest cell, loop
            // counters froze. Prefer update-in-place.
            //
            // Issue #2868: use *local string* binding only —
            // not full lookup_cell_index (parent / SymId
            // paths). Cross-pool SymId equality could treat
            // a new name as an existing foreign cell and
            // skip bind() → first multi-define leaf unbound
            // from module frames; set_pool re-keys SymIds
            // but local string match is the correct policy
            // for "same name re-entry" here.
            std::optional<std::size_t> existing_ci;
            if (use_index) {
                if (auto it = last_cell.find(d.first); it != last_cell.end())
                    existing_ci = it->second;
            } else {
                for (auto it = mutable_env.bindings().rbegin(); it != mutable_env.bindings().rend();
                     ++it) {
                    if (it->first == d.first && is_cell(it->second)) {
                        existing_ci = as_cell_id(it->second);
                        break;
                    }
                }
            }
            if (existing_ci) {
                cell_ids.push_back(*existing_ci);
                continue;
            }
            auto ci = alloc_cell(make_void());
            mutable_env.bind(d.first, make_cell(ci));
            if (use_index)
                last_cell[d.first] = ci;
            cell_ids.push_back(ci);
        }
    }
    // Phase 2: evaluate values and set cells.
    // Issue #2579 / #2581: two-pass so (1) Lambdas install
    // first for mutual recursion + private free-var
    // capture snapshots (std/orchestrator orch-yield-safe),
    // (2) non-Lambda values (define g (f)) see callables.
    //
    // Issue #4354: that lambda-first pass overwrites a
    // reused cell before an earlier bare alias is
    // evaluated. `(define *f-base* f)` then
    // `(define (f x) …)` in a loaded file (one begin of
    // defines) made *f-base* call the new f. Snapshot
    // each lambda cell before the overwrite. A bare
    // variable alias with no earlier lambda of that name
    // in this group keeps the snapshot — the value the
    // name had when the alias form was reached.
    std::vector<EvalValue> pre_lambda_cell(letrec_defs.size());
    TwPinMany pin_pre_lambda(pre_lambda_cell);
    std::vector<char> lambda_def(letrec_defs.size(), 0);
    for (std::size_t i = 0; i < letrec_defs.size(); ++i) {
        auto rhs = letrec_defs[i].second;
        if (rhs == aura::ast::NULL_NODE)
            continue;
        if (f->tag(rhs) != aura::ast::NodeTag::Lambda)
            continue;
        lambda_def[i] = 1;
        if (cell_ids[i] < cells_.size())
            pre_lambda_cell[i] = cells_.load_slot(CellSlotId::from_size(cell_ids[i]));
    }
    // Pure sequential multi-define broke module private
    // free-vars when a non-Lambda (*agents*) forced that
    // path — export filtering then stripped parent env.
    // Issue #2872: on RHS failure, unbind every name in this
    // multi-define batch whose cell is still void (failed
    // name + not-yet-evaluated siblings). Successfully
    // committed cells keep their bindings.
    auto rollback_still_void_defs = [&]() {
        auto& mutable_env = const_cast<Env&>(eval_env);
        for (std::size_t i = 0; i < cell_ids.size() && i < letrec_defs.size(); ++i) {
            auto ci = cell_ids[i];
            if (ci < cells_.size() && is_void(cells_.load_slot(CellSlotId::from_size(ci)))) {
                mutable_env.unbind_local(letrec_defs[i].first);
                if (p) {
                    auto s = const_cast<aura::ast::StringPool*>(p)->intern(letrec_defs[i].first);
                    mutable_env.unbind_local_symid(s);
                }
            }
        }
    };
    for (std::size_t i = 0; i < letrec_defs.size(); ++i) {
        auto& d = letrec_defs[i];
        if (d.second == aura::ast::NULL_NODE)
            continue;
        if (f->tag(d.second) != aura::ast::NodeTag::Lambda)
            continue;
        // Issue #4679: a clean top-level lambda whose cell
        // still holds the closure built from this very node
        // is reused instead of re-allocating a closure + env
        // frame per define per eval-current (O(W) closures).
        // Rebinds dirty their own subtree (and cascaded
        // callers), so those still rebuild.

        if (&eval_env == &top_ && !f->has_dirty_subtree(d.second) && cell_ids[i] < cells_.size() &&
            is_closure(cells_.load_slot(CellSlotId::from_size(cell_ids[i])))) {
            const auto rcid = as_closure_id(cells_.load_slot(CellSlotId::from_size(cell_ids[i])));
            const auto dch = f->children(d.second);
            const auto want_body = dch.empty() ? aura::ast::NULL_NODE : dch[0];
            bool reuse = false;
            if (!types::is_ffi_closure_id(rcid)) {
                auto& sh = closures_shards_[closures_shard_index(rcid)];
                std::shared_lock<std::shared_mutex> rl(sh.mu);
                auto it = sh.map.find(rcid);
                if (it != sh.map.end()) {
                    const auto& cl = it->second;
                    reuse = cl.flat == f && cl.body_id == want_body &&
                            cl.lifetime_valid_for_views() && !cl.must_deopt_before_next_call &&
                            cl.linear_state == 0;
                }
            }
            if (reuse) {
                ++closure_reuse_4679_count_;
                continue;
            }
        }
        auto val = eval_flat(*f, *p, d.second, eval_env);
        if (!val) {
            rollback_still_void_defs();
            return FlatStep::ret(val);
        }
        (void)cells_.store_slot(CellSlotId::from_size(cell_ids[i]), *val);
        if ((aura_gc_barrier_load() & kAuraGcBarrierCard) != 0) [[unlikely]]
            gc_card_mark_cell(cell_ids[i], *val);
    }
    for (std::size_t i = 0; i < letrec_defs.size(); ++i) {
        auto& d = letrec_defs[i];
        if (d.second == aura::ast::NULL_NODE)
            continue;
        if (f->tag(d.second) == aura::ast::NodeTag::Lambda)
            continue;
        // Issue #4818: a deferred require written before
        // this define runs before its value.
        if (auto dr = run_deferred_before(letrec_idx[i]);
            !dr || (is_error(*dr) && !is_string(*dr))) {
            rollback_still_void_defs();
            return FlatStep::ret(dr);
        }
        // Issue #4354: bare alias written before the
        // lambda redefinition captures the pre-group value.
        if (p && f->tag(d.second) == aura::ast::NodeTag::Variable) {
            auto vname = std::string(p->resolve(f->sym_id(d.second)));
            bool earlier_lambda = false;
            bool later_lambda = false;
            EvalValue snap = make_void();
            for (std::size_t j = 0; j < letrec_defs.size(); ++j) {
                if (!lambda_def[j] || letrec_defs[j].first != vname)
                    continue;
                if (j < i) {
                    earlier_lambda = true;
                } else if (j > i) {
                    later_lambda = true;
                    snap = pre_lambda_cell[j];
                }
            }
            if (later_lambda && !earlier_lambda) {
                (void)cells_.store_slot(CellSlotId::from_size(cell_ids[i]), snap);
                if ((aura_gc_barrier_load() & kAuraGcBarrierCard) != 0) [[unlikely]]
                    gc_card_mark_cell(cell_ids[i], snap);
                continue;
            }
        }
        auto val = eval_flat(*f, *p, d.second, eval_env);
        if (!val) {
            rollback_still_void_defs();
            return FlatStep::ret(val);
        }
        // Issue #4909: an error VALUE (a closure call that
        // returned one, e.g. `(define r (f 5))` with
        // `(car z)` in f) was stored in the cell and the
        // file ran on with rc=0 — the sequential face
        // already reports it. File root only: the error
        // becomes the located diagnostic for this define.
        if (file_root && is_error(*val) && !is_string(*val)) {
            rollback_still_void_defs();
            return FlatStep::ret(
                finish_begin_child(std::move(val), v.child(letrec_idx[i]), file_root, f));
        }
        (void)cells_.store_slot(CellSlotId::from_size(cell_ids[i]), *val);
        if ((aura_gc_barrier_load() & kAuraGcBarrierCard) != 0) [[unlikely]]
            gc_card_mark_cell(cell_ids[i], *val);
    }
    // Phase 3: remaining non-define / non-prologue exprs
    // (require/export already ran in Phase 0).
    for (std::size_t i = 0; i < count - 1; ++i) {
        auto cid = v.child(i);
        if (cid == aura::ast::NULL_NODE)
            continue;
        if (f->tag(cid) == aura::ast::NodeTag::Define)
            continue;
        if (is_module_prologue(f->get_core(cid))) {
            // #2766 Phase 0 already ran it, unless it was
            // deferred (#4818): run it here, in order.
            if (auto dr = run_deferred_before(i + 1); !dr || (is_error(*dr) && !is_string(*dr)))
                return FlatStep::ret(dr);
            continue;
        }
        if (auto dr = run_deferred_before(i); !dr || (is_error(*dr) && !is_string(*dr)))
            return FlatStep::ret(dr);
        auto r = finish_begin_child(eval_flat(*f, *p, cid, eval_env), cid, file_root, f);
        if (!r || (is_error(*r) && !is_string(*r)))
            return FlatStep::ret(r);
    }
    // Issue #4818: deferred requires written before the
    // last form (e.g. after only lambda defines) run now;
    // a deferred last form runs as the tail form below.
    {
        std::size_t last_idx = count - 1;
        while (last_idx > 0 && v.child(last_idx) != last_expr)
            --last_idx;
        if (auto dr = run_deferred_before(last_idx); !dr || (is_error(*dr) && !is_string(*dr)))
            return FlatStep::ret(dr);
    }
    // TCO: last expression (if last is prologue, re-run is
    // idempotent for export; require cache-hits).
    // Issue #4465: file root evals the last form so an
    // escaped error is reported at that form, not lost
    // to the tail call.
    if (file_root)
        return FlatStep::ret(
            finish_begin_child(eval_flat(*f, *p, last_expr, eval_env), last_expr, file_root, f));
    current_id = last_expr;
    return FlatStep::cont();

    return FlatStep::fall();
}

std::optional<ast::NodeId> Evaluator::data_to_flat_named_form(aura::ast::FlatAST& flat,
                                                              aura::ast::StringPool& pool,
                                                              int depth, const std::string& fn_name,
                                                              const types::EvalValue& car_data,
                                                              const types::EvalValue& cdr_data) {
    using namespace types;
    // Quote: (quote expr)
    if (fn_name == "quote" && is_pair(cdr_data)) {
        auto qp = as_pair_idx(cdr_data);
        auto quoted = pairs_.load_car(PairSlotId::from_size(qp));
        auto quoted_node = data_to_flat(quoted, flat, pool, depth + 1);
        if (quoted_node != ast::NULL_NODE)
            return flat.add_quote(quoted_node);
        return flat.add_literal(0); // fallback
    }

    // Quasiquote: (quasiquote expr)
    if (fn_name == "quasiquote" && is_pair(cdr_data)) {
        auto qp = as_pair_idx(cdr_data);
        auto quoted = pairs_.load_car(PairSlotId::from_size(qp));
        return data_to_flat(quoted, flat, pool, depth + 1);
    }

    // Unquote: (unquote expr) — just convert the inner expression
    if (fn_name == "unquote" && is_pair(cdr_data)) {
        auto qp = as_pair_idx(cdr_data);
        auto inner = pairs_.load_car(PairSlotId::from_size(qp));
        return data_to_flat(inner, flat, pool, depth + 1);
    }

    // Define-type: (define-type (type-name params...) (ctor1 ctor2 ...))
    if (fn_name == "define-type") {
        if (is_pair(cdr_data)) {
            auto np = as_pair_idx(cdr_data);
            auto type_name_data = pairs_.load_car(PairSlotId::from_size(np));
            auto ctor_rest = pairs_.load_cdr(PairSlotId::from_size(np));

            aura::ast::SymId type_name_val = 0;
            std::vector<aura::ast::SymId> params;
            std::vector<ast::NodeId> ctors;

            if (is_pair(type_name_data)) {
                auto tnp = as_pair_idx(type_name_data);
                if (is_string(pairs_.load_car(PairSlotId::from_size(tnp)))) {
                    auto ti = as_string_idx(pairs_.load_car(PairSlotId::from_size(tnp)));
                    auto ts = string_at_or(ti);
                    type_name_val = pool.intern(ts);
                    auto rest = pairs_.load_cdr(PairSlotId::from_size(tnp));
                    while (is_pair(rest)) {
                        auto rp = as_pair_idx(rest);
                        if (is_string(pairs_.load_car(PairSlotId::from_size(rp)))) {
                            auto pi = as_string_idx(pairs_.load_car(PairSlotId::from_size(rp)));
                            auto ps = string_at_or(pi);
                            params.push_back(pool.intern(ps));
                        }
                        rest = pairs_.load_cdr(PairSlotId::from_size(rp));
                    }
                }
            } else if (is_string(type_name_data)) {
                auto ti = as_string_idx(type_name_data);
                auto ts = string_at_or(ti);
                type_name_val = pool.intern(ts);
            }

            if (type_name_val != 0) {
                auto cur = ctor_rest;
                while (is_pair(cur)) {
                    auto cp = as_pair_idx(cur);
                    auto ctor_form = pairs_.load_car(PairSlotId::from_size(cp));
                    cur = pairs_.load_cdr(PairSlotId::from_size(cp));

                    if (is_pair(ctor_form)) {
                        auto ctor_pair = as_pair_idx(ctor_form);
                        auto ctor_car = pairs_.load_car(PairSlotId::from_size(ctor_pair));
                        // Handle (quote Name) format
                        if (is_string(ctor_car)) {
                            auto ci = as_string_idx(ctor_car);
                            auto cs = string_at_or(ci);
                            if (cs == "quote" &&
                                is_pair(pairs_.load_cdr(PairSlotId::from_size(ctor_pair)))) {
                                // (quote Some) — extract "Some" from cdr
                                auto qcdr =
                                    as_pair_idx(pairs_.load_cdr(PairSlotId::from_size(ctor_pair)));
                                auto name_val = pairs_.load_car(PairSlotId::from_size(qcdr));
                                if (is_string(name_val)) {
                                    auto ni = as_string_idx(name_val);
                                    auto ns = string_at_or(ni);
                                    auto ctor_var = flat.add_variable(pool.intern(ns));
                                    ctors.push_back(flat.add_quote(ctor_var));
                                }
                            }
                        } else {
                            // Direct ctor descriptor — store as-is
                            auto ctor_node = data_to_flat(ctor_form, flat, pool, depth + 1);
                            if (ctor_node != ast::NULL_NODE)
                                ctors.push_back(ctor_node);
                        }
                    }
                }
                return flat.add_define_type(type_name_val, params, ctors);
            }
        }
        return ast::NULL_NODE;
    }

    // Begin: (begin ...)
    if (fn_name == "begin") {
        std::vector<ast::NodeId> exprs;
        auto cur = cdr_data;
        while (is_pair(cur)) {
            auto cp = as_pair_idx(cur);
            auto e =
                data_to_flat(pairs_.load_car(PairSlotId::from_size(cp)), flat, pool, depth + 1);
            if (e != ast::NULL_NODE)
                exprs.push_back(e);
            cur = pairs_.load_cdr(PairSlotId::from_size(cp));
        }
        return flat.add_begin(exprs);
    }

    // If: (if cond then else)
    if (fn_name == "if") {
        ast::NodeId cond_node = ast::NULL_NODE, then_node = ast::NULL_NODE,
                    else_node = ast::NULL_NODE;
        if (is_pair(cdr_data)) {
            auto cp = as_pair_idx(cdr_data);
            cond_node =
                data_to_flat(pairs_.load_car(PairSlotId::from_size(cp)), flat, pool, depth + 1);
            auto rest = pairs_.load_cdr(PairSlotId::from_size(cp));
            if (is_pair(rest)) {
                auto tp = as_pair_idx(rest);
                then_node =
                    data_to_flat(pairs_.load_car(PairSlotId::from_size(tp)), flat, pool, depth + 1);
                auto erest = pairs_.load_cdr(PairSlotId::from_size(tp));
                if (is_pair(erest)) {
                    auto ep = as_pair_idx(erest);
                    else_node = data_to_flat(pairs_.load_car(PairSlotId::from_size(ep)), flat, pool,
                                             depth + 1);
                }
            }
        }
        if (cond_node != ast::NULL_NODE && then_node != ast::NULL_NODE &&
            else_node != ast::NULL_NODE)
            return flat.add_if(cond_node, then_node, else_node);
        if (cond_node != ast::NULL_NODE && then_node != ast::NULL_NODE)
            return flat.add_if(cond_node, then_node, flat.add_literal(0));
        return cond_node != ast::NULL_NODE ? cond_node : flat.add_literal(0);
    }

    // Lambda: (lambda (args) body)
    if (fn_name == "lambda") {
        if (is_pair(cdr_data)) {
            auto params_pair = as_pair_idx(cdr_data);
            auto params_data = pairs_.load_car(PairSlotId::from_size(params_pair));
            auto body_rest = pairs_.load_cdr(PairSlotId::from_size(params_pair));

            std::vector<ast::SymId> params;
            auto args_data = params_data;
            while (is_pair(args_data)) {
                auto ap = as_pair_idx(args_data);
                auto arg = pairs_.load_car(PairSlotId::from_size(ap));
                if (is_string(arg)) {
                    auto aidx = as_string_idx(arg);
                    auto astr = string_at_or(aidx);
                    params.push_back(pool.intern(astr));
                }
                args_data = pairs_.load_cdr(PairSlotId::from_size(ap));
            }

            ast::NodeId body_node = ast::NULL_NODE;
            if (is_pair(body_rest)) {
                auto bp = as_pair_idx(body_rest);
                body_node =
                    data_to_flat(pairs_.load_car(PairSlotId::from_size(bp)), flat, pool, depth + 1);
            }
            if (body_node == ast::NULL_NODE)
                body_node = flat.add_literal(0);
            return flat.add_lambda(params, body_node);
        }
        return ast::NULL_NODE;
    }

    // Define: (define name value)
    if (fn_name == "define") {
        if (is_pair(cdr_data)) {
            auto np = as_pair_idx(cdr_data);
            auto name_data = pairs_.load_car(PairSlotId::from_size(np));
            auto val_rest = pairs_.load_cdr(PairSlotId::from_size(np));

            if (is_string(name_data) && is_pair(val_rest)) {
                auto ni = as_string_idx(name_data);
                auto ns = string_at_or(ni);
                auto vp = as_pair_idx(val_rest);
                auto val_node =
                    data_to_flat(pairs_.load_car(PairSlotId::from_size(vp)), flat, pool, depth + 1);
                return flat.add_define(pool.intern(ns), val_node);
            }
        }
        return ast::NULL_NODE;
    }

    // Issue #150 Phase 1: performance-region / evolution-region
    // wrappers. The forms are:
    //   (performance-region (define f ...))
    //   (performance-region (lambda (x) ...))
    //   (evolution-region (define g ...))
    //   (evolution-region (lambda (x) ...))
    // The wrapper is transparent — the inner form is
    // processed normally — but it records a side-table
    // mapping the resulting function's name to the
    // specified region. The lowering pass (FlatFnBuilder
    // in lowering_impl.cpp) reads this side-table to set
    // IRFunction::region accordingly.
    //
    // If the inner form is not a define/lambda, the
    // wrapper is silently a no-op (the inner form is
    // processed; the region tag is discarded). This
    // matches the user's mental model: "annotate this
    // form with a region hint" — the hint is only useful
    // for define/lambda; for other forms it's ignored.
    if (fn_name == "performance-region" || fn_name == "evolution-region") {
        if (is_pair(cdr_data)) {
            auto rp = as_pair_idx(cdr_data);
            auto inner_node =
                data_to_flat(pairs_.load_car(PairSlotId::from_size(rp)), flat, pool, depth + 1);
            if (inner_node == ast::NULL_NODE)
                return ast::NULL_NODE;
            // The inner form should be a Define or Lambda.
            // If it's a Define, get the name and record
            // (name -> region) in the side-table.
            if (flat.get(inner_node).tag == ast::NodeTag::Define) {
                auto sym = flat.get(inner_node).sym_id;
                if (sym != ast::INVALID_SYM) {
                    auto region = (fn_name == "performance-region") ? std::uint8_t{1}
                                                                    /*Performance*/
                                                                    : std::uint8_t{2} /*Evolution*/;
                    flat.set_function_region(sym, region);
                }
            } else if (flat.get(inner_node).tag == ast::NodeTag::Lambda) {
                // Lambdas are anonymous — use the
                // overload-tagged setter for lambdas.
                auto region = (fn_name == "performance-region") ? std::uint8_t{1} /*Performance*/
                                                                : std::uint8_t{2} /*Evolution*/;
                flat.set_function_region_lambda(inner_node, region);
            }
            return inner_node;
        }
        return ast::NULL_NODE;
    }

    // Set!: (set! name value)
    if (fn_name == "set!") {
        if (is_pair(cdr_data)) {
            auto np = as_pair_idx(cdr_data);
            auto name_val = pairs_.load_car(PairSlotId::from_size(np));
            auto val_rest = pairs_.load_cdr(PairSlotId::from_size(np));
            if (is_string(name_val) && is_pair(val_rest)) {
                auto ni = as_string_idx(name_val);
                auto ns = string_at_or(ni);
                auto vp = as_pair_idx(val_rest);
                auto val_node =
                    data_to_flat(pairs_.load_car(PairSlotId::from_size(vp)), flat, pool, depth + 1);
                return flat.add_set(pool.intern(ns), val_node);
            }
        }
        return ast::NULL_NODE;
    }

    // Let: (let ((x val)) body)
    if (fn_name == "let") {
        // For data_to_flat, let is just a call node
        // (let ((x val)) body) is sugar and should already be expanded
        // Just treat as a general call
    }

    return std::nullopt;
}

std::optional<EvalResult>
Evaluator::eval_data_forms_control(const types::EvalValue& data, const Env& env, ast::FlatAST* flat,
                                   ast::StringPool* pool, const types::EvalValue& car_val,
                                   const types::EvalValue& cdr_val, const std::string& fn_name) {
    // ── if: (if cond then else) ──
    if (fn_name == "if") {
        if (types::is_pair(cdr_val)) {
            auto cond_pair = types::as_pair_idx(cdr_val);
            auto cond_val = pairs_.load_car(PairSlotId::from_size(cond_pair));
            auto rest = pairs_.load_cdr(PairSlotId::from_size(cond_pair));
            auto cond_result = eval_data_as_code(cond_val, env, flat, pool);
            if (!cond_result)
                return cond_result;
            if (types::is_pair(rest)) {
                auto then_pair = types::as_pair_idx(rest);
                auto then_val = pairs_.load_car(PairSlotId::from_size(then_pair));
                auto else_rest = pairs_.load_cdr(PairSlotId::from_size(then_pair));
                if (aura::compiler::pure::is_truthy(*cond_result)) {
                    auto r = eval_data_as_code(then_val, env, flat, pool);
                    return r;
                } else {
                    // Evaluate else branch
                    if (types::is_pair(else_rest)) {
                        auto else_pair = types::as_pair_idx(else_rest);
                        auto else_val = pairs_.load_car(PairSlotId::from_size(else_pair));
                        return eval_data_as_code(else_val, env, flat, pool);
                    }
                    return types::make_unspecified(); // #4502 step 4: no else
                }
            }
        }
        return make_void();
    }

    // ── when: (when cond body...) — like (if cond (begin body...) (void))
    if (fn_name == "when" || fn_name == "unless") {
        if (types::is_pair(cdr_val)) {
            auto cond_pair = types::as_pair_idx(cdr_val);
            auto cond_val = pairs_.load_car(PairSlotId::from_size(cond_pair));
            auto body_rest = pairs_.load_cdr(PairSlotId::from_size(cond_pair));
            auto cond_result = eval_data_as_code(cond_val, env, flat, pool);
            if (!cond_result)
                return cond_result;
            // Issue #4619: an error value as the test is not a truth
            // value — it propagates, the same way an IfExpr test does
            // (Issue #4493).
            if (is_error(*cond_result))
                return cond_result;
            // unless runs the body on a false test (was treated like when).
            if (aura::compiler::pure::is_truthy(*cond_result) == (fn_name == "when")) {
                // Evaluate body expressions sequentially
                EvalResult last = make_void();
                TwPinResult pin_last(last);
                while (types::is_pair(body_rest)) {
                    auto bp = types::as_pair_idx(body_rest);
                    last = eval_data_as_code(pairs_.load_car(PairSlotId::from_size(bp)), env, flat,
                                             pool);
                    if (!last)
                        return last;
                    // Issue #4619: an error value in a body form leaves
                    // the body the way begin lets it leave (#2570) — it
                    // is not a value the body may drop.
                    if (is_error(*last))
                        return last;
                    body_rest = pairs_.load_cdr(PairSlotId::from_size(bp));
                }
                return last;
            }
        }
        return types::make_unspecified(); // #4502 step 4: when/unless miss
    }

    // ── lambda: (lambda (params) body) ──
    // Needs flat/pool to create an AST closure
    if (fn_name == "lambda") {
        if (!flat || !pool) {
            // Without flat/pool, we can't create closures — return as-is
            return make_void();
        }
        if (types::is_pair(cdr_val)) {
            auto params_pair = types::as_pair_idx(cdr_val);
            auto params_data =
                pairs_.load_car(PairSlotId::from_size(params_pair));              // (arg1 arg2 ...)
            auto body_rest = pairs_.load_cdr(PairSlotId::from_size(params_pair)); // (body ...)

            // Extract param names
            std::vector<ast::SymId> param_syms;
            auto args_data = params_data;
            while (types::is_pair(args_data)) {
                auto ap = types::as_pair_idx(args_data);
                auto arg_data = pairs_.load_car(PairSlotId::from_size(ap));
                if (types::is_string(arg_data)) {
                    auto aidx = types::as_string_idx(arg_data);
                    auto astr = string_at_or(aidx);
                    param_syms.push_back(pool->intern(astr));
                }
                args_data = pairs_.load_cdr(PairSlotId::from_size(ap));
            }

            // Extract and convert body data to FlatAST
            ast::NodeId body_node = ast::NULL_NODE;
            if (types::is_pair(body_rest)) {
                auto bp = types::as_pair_idx(body_rest);
                auto body_data = pairs_.load_car(PairSlotId::from_size(bp));
                body_node = data_to_flat(body_data, *flat, *pool);
            }
            if (body_node == ast::NULL_NODE)
                body_node = flat->add_literal(0);

            // Create lambda node and closure
            auto lambda_id = flat->add_lambda(param_syms, body_node);
            auto cid = next_id();
            // Allocate closure body in temp arena during task context,
            // otherwise in persistent arena (module functions, while loops).
            auto* target_arena = (temp_arena_ && in_task_context_) ? temp_arena_ : arena_;
            if (!target_arena) {
                return make_void();
            }
            auto cl_alloc = target_arena->allocator();
            auto* cl_flat = target_arena->create_with_cover<aura::ast::FlatAST>(
                nullptr, "eval-flat-closure-body-transient", cl_alloc);
            // Issue #3180: closure body is transient (lives inside temp_arena
            // or the persistent arena; densify observes the pool+flat as
            // owned roots via wire_general_object_create_pair_or_required_fail).
            // Declare EXEMPT cover here so the implicit intermediate bump
            // at allocate_raw_impl does not bump the uncovered metric.
            if (cl_flat && aura::core::lifetime::general_object_pin_required_active()) {
                // Issue #3180: in_render_hotpath() guard already enforced
                // inside maybe_note_allocate_intermediate_ (the single
                // funnel); no need to duplicate at the call site.
                target_arena->note_intermediate_create_with_cover_(
                    cl_flat, nullptr, "eval-flat-closure-body-transient");
            }
            // Issue #334: keep the closure's body symids in the SAME
            // pool as the macro's `pool` and the env's bindings. If
            // we use a fresh cl_pool for the cloned body, the body's
            // Variable symids and the env's symids are in different
            // pools, so Env::lookup_by_symid (the fast path) misses
            // and the body's lambda params are reported as unbound.
            // Using the macro's pool here aligns the body's Variables
            // with the env's bindings at lookup time.
            auto* cl_pool = pool;
            auto cloned_body =
                clone_macro_body(*cl_flat, *cl_pool, *flat, *pool, body_node, nullptr,
                                 /*name_map=*/nullptr,
                                 /*cloned_marker=*/aura::ast::SyntaxMarker::User);
            // Issue #230 #2 follow-up: undo the Quote-wrap on set!
            // targets. The Quote-wrap was added to give symbol-
            // generating macros access to the literal arg value,
            // but it broke set! semantics for normal macros. The
            // pass walks the body, finds `(set! <target> <value>)`
            // calls, and replaces the <target> Quote with the
            // inner Variable. This is safe to run on every
            // macro body — bodies that don't use set! have no
            // set! calls, so the pass is a no-op for them.
            // unwrap_set_quotes removed (Quote-wrap reverted)
            cl_flat->root = cloned_body;
            // P0: register captured for SoA, no legacy env pointer in Closure.
            EnvId cap_id = alloc_env_frame_from_env(env);
            note_tw_closure_owner(cid); // Issue #4428
            {
                std::unique_lock<std::shared_mutex> wlock(
                    closures_shards_[closures_shard_index(cid)].mu);
                Closure cl{"", {}, cl_flat, cl_pool, cloned_body, cap_id, false, target_arena};
                // Issue #1365: stamp bridge_epoch at construction
                stamp_closure_bridge_epoch(cl);
                // Store param SymIds directly (Issue #145: SoA migration).
                for (auto ps : param_syms)
                    cl.params.push_back(ps);
                // Issue #5532: a fresh cid is not in any TLS cache.
                publish_closure_locked(cid, std::move(cl));
            }
            note_tw_closure_alloc();
            // Issue #2676: extend closures_mtx_ critical section to cover
            // the make_closure read (P0 multi-fiber race: another fiber
            // could mutate closures_ between the write block end and the
            // make_closure read). Re-acquire as shared_lock to allow
            // concurrent readers (closure materialization is read-only
            // here, no need for unique exclusion post-write).
            {
                std::shared_lock<std::shared_mutex> rlock(
                    closures_shards_[closures_shard_index(cid)].mu);
                return make_closure(cid);
            }
        }
        return make_void();
    }

    // ── begin: (begin expr1 expr2 ...) ──
    if (fn_name == "begin") {
        auto current = cdr_val;
        EvalResult last = make_void();
        TwPinResult pin_last(last);
        while (types::is_pair(current)) {
            auto elem_pair = types::as_pair_idx(current);
            last = eval_data_as_code(pairs_.load_car(PairSlotId::from_size(elem_pair)), env, flat,
                                     pool);
            if (!last)
                return last;
            current = pairs_.load_cdr(PairSlotId::from_size(elem_pair));
        }
        return last;
    }

    // ── quote: (quote expr) ──
    if (fn_name == "quote") {
        if (types::is_pair(cdr_val)) {
            auto quote_pair = types::as_pair_idx(cdr_val);
            return pairs_.load_car(
                PairSlotId::from_size(quote_pair)); // Return the quoted value as-is
        }
        return make_void();
    }


    return std::nullopt;
}

std::optional<EvalResult>
Evaluator::eval_data_forms_bind(const types::EvalValue& data, const Env& env, ast::FlatAST* flat,
                                ast::StringPool* pool, const types::EvalValue& car_val,
                                const types::EvalValue& cdr_val, const std::string& fn_name) {
    // Issue #4727: same symbol→string projection as eval_data_as_code.
    auto ident_text_value = [&](const EvalValue& atom) -> EvalValue {
        if (!types::is_symbol(atom))
            return atom;
        const auto sidx = types::as_symbol_idx(atom);
        if (sidx >= symbol_table_.size())
            return atom;
        return types::make_string(
            static_cast<std::uint64_t>(push_string_heap(symbol_table_[sidx])));
    };
    // ── define: (define name value) or (define (name args) body) ──
    if (fn_name == "define") {
        if (types::is_pair(cdr_val)) {
            auto name_pair = types::as_pair_idx(cdr_val);
            auto name_val = ident_text_value(pairs_.load_car(PairSlotId::from_size(name_pair)));
            auto val_rest = pairs_.load_cdr(PairSlotId::from_size(name_pair));

            // (define name value)
            if (types::is_string(name_val) && types::is_pair(val_rest)) {
                auto val_pair = types::as_pair_idx(val_rest);
                auto val = eval_data_as_code(pairs_.load_car(PairSlotId::from_size(val_pair)), env,
                                             flat, pool);
                if (val) {
                    auto name_idx = types::as_string_idx(name_val);
                    auto name_str = string_at_or(name_idx);
                    auto ci = alloc_cell(make_void());
                    const_cast<Env&>(env).bind(name_str, make_cell(ci));
                    store_cell_value(ci, *val);
                    return *val;
                }
                return val;
            }

            // (define (name args...) body) — function shorthand
            if (types::is_pair(name_val) && types::is_pair(val_rest) && flat && pool) {
                auto fn_pair = types::as_pair_idx(name_val);
                // Issue #4727: the shorthand name inside quoted data is an
                // interned symbol, so project it to identifier text like
                // the form head / let / set! above. Without this the
                // is_string gate below misses and the define is dropped.
                auto fn_name_data =
                    ident_text_value(pairs_.load_car(PairSlotId::from_size(fn_pair)));
                auto fn_args_data = pairs_.load_cdr(PairSlotId::from_size(fn_pair));

                if (types::is_string(fn_name_data)) {
                    // Issue #4421: shorthand define add_lambda's a
                    // closure with no mark_dirty and no proof update.
                    // Refuse before the node is installed; a depth==0
                    // pending window has nothing to roll back.
                    if (production_eval_flat_commit_readiness_refuse(
                            static_cast<CompilerMetrics*>(compiler_metrics_)))
                        return eval_flat_commit_readiness_refused();
                    auto ni = types::as_string_idx(fn_name_data);
                    auto fn_str = string_at_or(ni);

                    // Extract param names from (arg1 arg2 ...)
                    std::vector<ast::SymId> param_syms;
                    auto args_data = fn_args_data;
                    while (types::is_pair(args_data)) {
                        auto ap = types::as_pair_idx(args_data);
                        // Issue #4727: parameter atoms are symbols too.
                        auto arg_data =
                            ident_text_value(pairs_.load_car(PairSlotId::from_size(ap)));
                        if (types::is_string(arg_data)) {
                            auto aidx = types::as_string_idx(arg_data);
                            auto astr = string_at_or(aidx);
                            param_syms.push_back(pool->intern(astr));
                        }
                        args_data = pairs_.load_cdr(PairSlotId::from_size(ap));
                    }

                    // Extract and convert body data
                    ast::NodeId body_node = ast::NULL_NODE;
                    if (types::is_pair(val_rest)) {
                        auto bp = types::as_pair_idx(val_rest);
                        auto body_data = pairs_.load_car(PairSlotId::from_size(bp));
                        body_node = data_to_flat(body_data, *flat, *pool);
                    }
                    if (body_node == ast::NULL_NODE)
                        body_node = flat->add_literal(0);

                    // Create lambda node and closure
                    auto lambda_id = flat->add_lambda(param_syms, body_node);
                    auto cid = next_id();
                    auto* target = (temp_arena_ && in_task_context_) ? temp_arena_ : arena_;
                    auto* copied_env = copy_env(env, target);
                    Closure cl;
                    // Issue #1365: stamp first so unstamped closures cannot bypass safety
                    stamp_closure_bridge_epoch(cl);
                    for (auto ps : param_syms) {
                        cl.params.push_back(ps); // Issue #145: SymId, not string
                    }
                    cl.name = fn_str;
                    cl.flat = flat;
                    cl.pool = pool;
                    cl.body_id = body_node;
                    // Issue #4859: keep the (eval ...) program that owns
                    // flat / pool alive with this closure.
                    cl.program = eval_program_for_pool(pool);
                    // P0: legacy cl.env removed. Always register in env_frames_
                    // for SoA (GC-safe, no pointer). env_id is now the only handle.
                    cl.env_id = alloc_env_frame_from_env(*copied_env);
                    cl.owner_arena = target;
                    note_tw_closure_owner(cid); // Issue #4428
                    {
                        std::unique_lock<std::shared_mutex> wlock(
                            closures_shards_[closures_shard_index(cid)].mu);
                        // Issue #5532: a fresh cid is not in any TLS cache.
                        publish_closure_locked(cid, std::move(cl));
                    }
                    note_tw_closure_alloc();

                    // Bind in env
                    auto ci = alloc_cell(make_void());
                    const_cast<Env&>(env).bind(fn_str, make_cell(ci));
                    // Issue #2676: shared_lock to serialize with closures_ write
                    // (P0 multi-fiber race — see block above).
                    {
                        std::shared_lock<std::shared_mutex> rlock(
                            closures_shards_[closures_shard_index(cid)].mu);
                        (void)cells_.store_slot(CellSlotId::from_size(ci), make_closure(cid));
                        return make_closure(cid);
                    }
                }
            }
        }
        return make_void();
    }

    // ── set!: (set! name value) ──
    if (fn_name == "set!") {
        if (types::is_pair(cdr_val)) {
            auto name_pair = types::as_pair_idx(cdr_val);
            auto name_val = ident_text_value(pairs_.load_car(PairSlotId::from_size(name_pair)));
            auto val_rest = pairs_.load_cdr(PairSlotId::from_size(name_pair));
            if (types::is_string(name_val) && types::is_pair(val_rest)) {
                auto val = eval_data_as_code(
                    pairs_.load_car(PairSlotId::from_size(types::as_pair_idx(val_rest))), env, flat,
                    pool);
                if (val) {
                    auto name_idx = types::as_string_idx(name_val);
                    auto name_str = string_at_or(name_idx);
                    auto cell_idx = const_cast<Env&>(env).lookup_cell_index(name_str);
                    if (cell_idx && *cell_idx < cells_.size()) {
                        store_cell_value(*cell_idx, *val);
                        return *val;
                    }
                }
            }
        }
        return make_void();
    }

    // ── let: (let ((x val)) body) ──
    if (fn_name == "let") {
        if (types::is_pair(cdr_val)) {
            auto bindings_val = pairs_.load_car(PairSlotId::from_size(types::as_pair_idx(cdr_val)));
            auto body_rest = pairs_.load_cdr(PairSlotId::from_size(types::as_pair_idx(cdr_val)));
            // Collect bindings
            std::vector<std::pair<std::string, EvalValue>> bindings;
            auto current = bindings_val;
            while (types::is_pair(current)) {
                auto binding_pair =
                    pairs_.load_car(PairSlotId::from_size(types::as_pair_idx(current)));
                if (types::is_pair(binding_pair)) {
                    auto name_val = ident_text_value(
                        pairs_.load_car(PairSlotId::from_size(types::as_pair_idx(binding_pair))));
                    auto val_expr =
                        pairs_.load_cdr(PairSlotId::from_size(types::as_pair_idx(binding_pair)));
                    if (types::is_string(name_val) && types::is_pair(val_expr)) {
                        auto name_idx = types::as_string_idx(name_val);
                        auto name_str = string_at_or(name_idx);
                        auto val = eval_data_as_code(
                            pairs_.load_car(PairSlotId::from_size(types::as_pair_idx(val_expr))),
                            env, flat, pool);
                        if (!val)
                            return val;
                        bindings.emplace_back(name_str, *val);
                    }
                }
                current = pairs_.load_cdr(PairSlotId::from_size(types::as_pair_idx(current)));
            }
            // Create new env and bind
            Env new_env(&env);
            new_env.set_primitives(&primitives_);

            for (auto& [n, v] : bindings)
                new_env.bind(n, v);
            // Evaluate body in new env
            auto body_current = body_rest;
            EvalResult last = make_void();
            TwPinResult pin_last(last);
            while (types::is_pair(body_current)) {
                auto elem_pair = types::as_pair_idx(body_current);
                last = eval_data_as_code(pairs_.load_car(PairSlotId::from_size(elem_pair)), new_env,
                                         flat, pool);
                if (!last)
                    return last;
                body_current = pairs_.load_cdr(PairSlotId::from_size(elem_pair));
            }
            return last;
        }
        return make_void();
    }

    return std::nullopt;
}

std::optional<EvalResult>
Evaluator::eval_data_forms_apply(const types::EvalValue& data, const Env& env, ast::FlatAST* flat,
                                 ast::StringPool* pool, const types::EvalValue& car_val,
                                 const types::EvalValue& cdr_val, const std::string& fn_name) {
    // ── General function call ──
    // Look up the function in the environment or primitives.
    // #223 follow-up: skip primitive lookup when fn_name is
    // empty (e.g. when fn_idx was out of bounds at line 17542).
    // Without this guard, env.lookup_primitive("") triggers
    // the pre (!n.empty()) contract on Primitives::lookup.
    // The environment lookup below (lookup_by_intern) handles
    // missing names gracefully via nullopt.
    std::optional<PrimFn> prim;
    if (!fn_name.empty()) {
        prim = env.lookup_primitive(fn_name);
    }
    if (prim) {
        std::vector<EvalValue> args;
        TwPinMany pin_args(args);
        auto current = cdr_val;
        while (types::is_pair(current)) {
            auto arg_pair = types::as_pair_idx(current);
            auto arg_val = eval_data_as_code(pairs_.load_car(PairSlotId::from_size(arg_pair)), env,
                                             flat, pool);
            if (!arg_val)
                return arg_val;
            args.push_back(*arg_val);
            current = pairs_.load_cdr(PairSlotId::from_size(arg_pair));
        }
        // Issue #441 / #1357: call count + optional render latency.
        // Issue #4690: a closure-form while parks its thunk's diagnostic.
        return finish_prim_call(
            fn_name, invoke_prim_with_telemetry(fn_name, args, [&]() { return (*prim)(args); }));
    }

    // Issue #158: macro expansion in eval_data_as_code. The
    // cons-chain result of a legacy `defmacro` body is
    // re-evaluated here. If the head of the list is itself a
    // macro (e.g., the qq-built form `(bar ,x)` in a macro
    // body where `bar` is also a macro), the system needs to
    // detect this and trigger the macro path. Before this
    // fix, eval_data_as_code only checked env + primitives,
    // so `bar` (which lives in `macros_`, not env) was never
    // expanded — the cons chain produced the list `(bar <x>)`
    // but `bar` was just a symbol at re-eval time.
    if (macros_.count(fn_name)) {
        // Issue #4390: this arm does not read md.hygienic / md.preserved.
        // Refuse before the tail-env template eval when MacroSelfEvo
        // is not granted. A granted hygienic clone still stamps
        // MacroIntroduced in clone_macro_body.
        auto macro_it = macros_.find(fn_name);
        auto& md = macro_it->second;
        // Issue #5195: stdlib macros are exempt from the user-macro gate.
        if (auto denied = legacy_eval_macro_self_evo_deny(md.stdlib_module))
            return std::unexpected(*denied);
        bool is_rest = md.dotted;
        // Rest params on legacy macros via eval_data_as_code
        // are not yet supported (same limitation as the main
        // eval_flat path). Fall through to a no-op return if
        // the macro has a dotted rest param.
        if (is_rest) {
            return make_void();
        }
        // Collect args (already data — no ast_to_data needed).
        std::vector<EvalValue> cargs;
        auto current = cdr_val;
        while (types::is_pair(current)) {
            auto arg_pair = types::as_pair_idx(current);
            cargs.push_back(pairs_.load_car(PairSlotId::from_size(arg_pair)));
            current = pairs_.load_cdr(PairSlotId::from_size(arg_pair));
        }
        // Build tail env with regular params bound.
        Env tail_env(&env);
        tail_env.set_primitives(&primitives_);

        if (md.pool)
            tail_env.set_pool(md.pool);
        for (std::size_t i = 0; i < md.params.size() && i < cargs.size(); ++i) {
            tail_env.bind(md.params[i], std::move(cargs[i]));
        }
        // Evaluate macro body (quasiquote-expanded template)
        // → produces data (a list).
        auto template_result =
            eval_flat(*md.flat, md.pool ? *md.pool : *current_pool(), md.body_id, tail_env);
        if (!template_result)
            return template_result;
        TwPinResult pin_template(template_result);
        // Re-evaluate the data as code. The recursive call
        // here is what enables macro composition: the inner
        // macro's expansion is re-evaluated, which may itself
        // contain another macro call.
        return eval_data_as_code(*template_result, env, flat, pool);
    }

    // Look up in environment. Phase 2.5.0: route through
    // lookup_by_intern (SymId-first). canonical_pool() is
    // the long-lived workspace pool; env.pool_ is the
    // fallback for closures that captured a non-canonical
    // pool. Observable behavior matches env.lookup(name).
    auto env_val = env.lookup_by_intern(fn_name, canonical_pool());
    if (env_val) {
        auto fn_val = *env_val;
        // Dereference cells — needed when lookup returned cell sentinel (cells_ not set on env)
        if (types::is_cell(fn_val)) {
            auto ci = types::as_cell_id(fn_val);
            if (ci < cells_.size())
                fn_val = cells_.load_slot(CellSlotId::from_size(ci));
        }
        if (types::is_closure(fn_val)) {
            auto cid = types::as_closure_id(fn_val);
            auto it = closures_shards_[closures_shard_index(cid)].map.find(cid);
            if (it != closures_shards_[closures_shard_index(cid)].map.end()) {
                // Issue #3021: no bare apply of freed/tombstone.
                if (!closure_apply_use_site_ok(it->second))
                    return std::unexpected(Diagnostic{
                        ErrorKind::InvalidClosure, "eval_data_as_code: freed/tombstoned closure"});
                auto& cl = it->second;
                // Issue #4421: this arm eval_flats the body without
                // apply_closure. The value-fallback below already
                // refuses; a named re-entry must too, before the body.
                if (production_eval_flat_commit_readiness_refuse(
                        static_cast<CompilerMetrics*>(compiler_metrics_)))
                    return eval_flat_commit_readiness_refused();
                // Evaluate args and apply
                std::vector<EvalValue> cargs;
                TwPinMany pin_cargs(cargs);
                auto current = cdr_val;
                while (types::is_pair(current)) {
                    auto arg_pair = types::as_pair_idx(current);
                    auto arg_val = eval_data_as_code(
                        pairs_.load_car(PairSlotId::from_size(arg_pair)), env, flat, pool);
                    if (!arg_val)
                        return arg_val;
                    cargs.push_back(*arg_val);
                    current = pairs_.load_cdr(PairSlotId::from_size(arg_pair));
                }
                // Create tail env and apply
                Env tail_env = materialize_call_env(cl);
                tail_env.set_primitives(&primitives_);

                // Issue #145: set the pool so bind_symid can mirror
                if (cl.pool)
                    tail_env.set_pool(cl.pool);
                // Issue #4467: do not enter the body on a wrong arity.
                if (user_arity_mismatch(cl.params.size(), cl.dotted, cargs.size())) {
                    const std::string who = cl.name.empty() ? fn_name : cl.name;
                    return std::unexpected(Diagnostic{
                        ErrorKind::ArityMismatch,
                        user_arity_message(who, cl.params.size(), cl.dotted, cargs.size()),
                        aura::diag::SourceLocation{1, 1, 0}});
                }
                for (std::size_t i = 0; i < cargs.size() && i < cl.params.size(); ++i)
                    tail_env.bind_symid(cl.params[i], std::move(cargs[i]));
                if (cl.body_id != aura::ast::NULL_NODE && cl.flat)
                    return eval_flat(*cl.flat, cl.pool ? *cl.pool : *current_pool(), cl.body_id,
                                     tail_env);
                return make_void();
            }
        }
    }
    return std::nullopt;
}


Evaluator::FlatStep Evaluator::eval_flat_publish_functor_instance(const std::string& cache_key,
                                                                  Env& mod_env) {
    // 缓存实例化结果 — per-instance arena so the
    // Env and any closures it owns can be freed later
    // via gc_module(cache_key).
    auto& inst_arena = arena_group_->module_arena(cache_key);
    // Issue #3443: cached Env* survives Phase-5 Moving —
    // lasting void** slot in modules_, not EXEMPT
    // (EXEMPT is only legal when would_move==false).
    if (aura::ast::moving_compact_feature_enabled()) {
        // Issue #4386: deque element, not &modules_.back().
        // Do not hold module_mtx_ across create_with_cover,
        // and do not hold the deque lock across module_mtx_.
        void** env_slot = nullptr;
        {
            std::scoped_lock<std::mutex> cover_lock(module_create_cover_mu_);
            module_create_covers_.push_back(nullptr);
            env_slot = &module_create_covers_.back();
        }
        auto* cached_env = inst_arena.create_with_cover<Env>(env_slot, nullptr, mod_env);
        if (cached_env) {
            inst_arena.note_intermediate_create_with_cover_(cached_env, env_slot, nullptr);
        }
        void* created = nullptr;
        {
            std::scoped_lock<std::mutex> cover_lock(module_create_cover_mu_);
            created = env_slot ? *env_slot : nullptr;
        }
        std::size_t mod_idx = 0;
        {
            std::unique_lock<std::shared_mutex> mod_lock(module_mtx_);
            std::scoped_lock<std::mutex> rewrite_lock(densify_rewrite_mu_);
            created = densify_rewrite_lookup_locked_(created);
            mod_idx = modules_.size();
            if (created != nullptr)
                static_cast<Env*>(created)->mark_workspace_root(); // Issue #5532
            modules_.push_back(static_cast<Env*>(created));
            module_cache_[cache_key] = mod_idx;
            module_arena_ptrs_[cache_key] = &inst_arena;
            module_names_.push_back(cache_key);
            functor_instance_cache_[cache_key] = mod_idx;
        }
        {
            std::scoped_lock<std::mutex> cover_lock(module_create_cover_mu_);
            if (env_slot)
                *env_slot = created;
        }
        return FlatStep::ret(types::make_module(mod_idx));
    }
    auto mod_idx = modules_.size();
    modules_.push_back(nullptr);
    void** env_slot = aura::core::moving_pointer_slot(modules_.back());
    auto* cached_env = inst_arena.create_with_cover<Env>(env_slot, nullptr, mod_env);
    if (cached_env) {
        cached_env->mark_workspace_root(); // Issue #5532
        inst_arena.note_intermediate_create_with_cover_(cached_env, env_slot, nullptr);
    }
    module_cache_[cache_key] = mod_idx;
    module_arena_ptrs_[cache_key] = &inst_arena;
    module_names_.push_back(cache_key);
    functor_instance_cache_[cache_key] = mod_idx;
    return FlatStep::ret(types::make_module(mod_idx));
}

void Evaluator::EvalFlatCursor::pin_if_current_in_tail() {
    // Issue #2871: an Env that is still a raw parent_ must outlive the
    // tail_env emplace that would otherwise move it out from under the child.
    if (tail_env.has_value() && current_env == &*tail_env) {
        if (tco.live && tco.env == &*tail_env)
            tco.live = false;
        tco_pinned.push_back(std::make_unique<Env>(std::move(*tail_env)));
        tail_env.reset();
        current_env = tco_pinned.back().get();
    }
}

Evaluator::FlatStep Evaluator::eval_flat_on_if(EvalFlatCursor& cur, const aura::ast::NodeView& v,
                                               const Env& eval_env) {
    auto& f = cur.f;
    auto& p = cur.p;
    auto& current_id = cur.current_id;
    if (v.children.size() < 2)
        return FlatStep::ret(EvalResult(make_void()));
    auto c = eval_flat(*f, *p, v.child(0), eval_env);
    if (!c)
        return FlatStep::ret(std::move(c));
    // Issue #4493: an error value as the test (e.g. (< i #f))
    // propagates — it is not a true test.
    if (is_error(*c))
        return FlatStep::ret(std::move(c));
    if (v.children.size() == 2 || (v.children.size() >= 3 && v.child(2) == aura::ast::NULL_NODE)) {
        // (if cond then) — conditionally execute then-branch
        if (is_truthy(*c)) {
            current_id = v.child(1);
            return FlatStep::cont();
        }
        // Condition false, no else: the unspecified value
        // (#4502 step 4), not '(). Same answer as the IR path.
        return FlatStep::ret(types::make_unspecified());
    }
    current_id = is_truthy(*c) ? v.child(1) : v.child(2);
    return FlatStep::cont(); // TCO: branch
}

// Issue #4454: noinline so this ~12KB frame stays out of eval_flat.
__attribute__((noinline)) EvalResult Evaluator::eval_flat_body(aura::ast::FlatAST& flat,
                                                               aura::ast::StringPool& pool,
                                                               aura::ast::NodeId id,
                                                               const Env& env) {
    // Issue #4599: a nested eval (the (f1 1) inside the loop begin) must
    // not clobber the caller's self-TCO stamp. continue stays in this frame.
    TcoReuseGuard tco_reuse_guard(this);
    // Issue #4717: the self-TCO stamp is per-body state (fiber Context).
    auto& tco = tco_reuse_ctx();
    if (compiler_metrics_ && ++tco.hotpath_calls >= 1024) {
        static_cast<CompilerMetrics*>(compiler_metrics_)
            ->hotpath_eval_flat_calls.fetch_add(tco.hotpath_calls, std::memory_order_relaxed);
        tco.hotpath_calls = 0;
    }
    // Issue #3401: production (NDEBUG) builds skip the function-scope
    // try/catch — every error path inside the TCO loop already returns
    // std::unexpected(Diagnostic), so the catch only adds C-stack frame
    // cost + try-table overhead on the hot path. Soft / unit builds
    // keep the catch for friendly error messages.
#ifndef NDEBUG
    // Soft: catch bad_variant_access and out_of_range / bad_alloc for
    // friendly Diagnostic instead of crash.
    try {
#endif
        // TCO loop state: f/p point to the current FlatAST/Pool,
        // which may change during closure/macro tail calls.
        aura::ast::FlatAST* f = &flat;
        aura::ast::StringPool* p = &pool;
        const Env* current_env = &env;
        aura::ast::NodeId current_id = id;
        std::optional<Env> tail_env;
        // Issue #4717 (P5): loop-local validity snapshot (see the is_valid
        // fast path below). body_gen_flat tracks the flat the snapshot was
        // taken from — TCO may re-point f mid-loop.
        std::uint16_t body_gen = f->generation();
        aura::ast::FlatAST* body_gen_flat = f;
        // Issue #5477 follow-up: a body over the workspace flat registers
        // as a reader for its whole frame. While registered, rebind appends
        // new nodes instead of reusing or recycling slots, so the body's
        // NodeIds keep naming the same content. The registration is skipped
        // inside a mutation boundary / eval-current hold, where no peer
        // mutation can run concurrently.
        aura::ast::FlatAST* ws_reader_flat = nullptr;
        struct WsBodyReaderGuard {
            aura::ast::FlatAST*& held;
            ~WsBodyReaderGuard() {
                if (held != nullptr) {
                    aura::ast::FlatAST::exit_body_reader();
                    held = nullptr;
                }
            }
        } ws_reader_guard{ws_reader_flat};
        if (f == workspace_flat_ && !any_active_mutation_boundary() &&
            !eval_current_holds_shared_pin()) {
            // Registration alone is enough here: the closure apply site has
            // already validated the body epoch (or the body came from a
            // frame that holds this registration). A reopen-race between the
            // two epoch reads would abort nearly every call under a
            // continuous rebind and is not needed for memory safety: the
            // counter now prevents slot reuse for the whole frame.
            aura::ast::FlatAST::enter_body_reader();
            ws_reader_flat = f;
        }
        // Issue #2871: when TCO rebinds tail_env, any Env that still serves
        // as a raw parent_ target (letrec / inline-lambda child frames)
        // must outlive the rebind. Call TCO materialize uses SoA capture
        // (no raw parent to the prior frame) so it can overwrite freely;
        // pin only when we are about to emplace a child of *current_env
        // while current_env lives inside tail_env.
        std::vector<std::unique_ptr<Env>> tco_pinned;
        EvalFlatCursor cursor{f,        p,          current_env, current_id,
                              tail_env, tco_pinned, tco,         ws_reader_flat};
        auto pin_if_current_in_tail = [&]() { cursor.pin_if_current_in_tail(); };

        // Issue #4454: C-stack depth is checked in the eval_flat wrapper
        // before this frame is allocated. Do not count again here.
        // eval_depth_ below is a different signal (auto-gc sampling).

        if (++tco.mem_sample_counter >= memory_policy_.sample_every) {
            tco.mem_sample_counter = 0;
            eval_flat_sample_memory();
        }

        struct TwFrameReg {
            std::vector<TwFrame>& frames;
            TwFrameReg(TwRootSet& roots, const Env** c, std::optional<Env>* t,
                       std::vector<std::unique_ptr<Env>>* p)
                : frames(roots.frames) {
                // Issue #4713: only PLAIN (non-fiber) threads are counted —
                // fiber segments certify through the process registry.
                if (frames.empty() && t_tw_cur == nullptr)
                    tw_mark_plain_walking(true);
                frames.push_back(TwFrame{c, t, p});
            }
            ~TwFrameReg() {
                if (!frames.empty()) {
                    frames.pop_back();
                    if (frames.empty() && t_tw_cur == nullptr)
                        tw_mark_plain_walking(false);
                }
            }
            TwFrameReg(const TwFrameReg&) = delete;
            TwFrameReg& operator=(const TwFrameReg&) = delete;
            TwFrameReg(TwFrameReg&&) = delete;
            TwFrameReg& operator=(TwFrameReg&&) = delete;
        } tw_frame_reg(tw_current_roots(), &current_env, &tail_env, &tco_pinned);

        // Issue #5700: one package slot for every closure body this frame
        // tail-continues into. Nested calls get their own frame. A root
        // body on an empty stack does not push — depth 0 is already root.
        bool inline_package_pushed = false;
        struct InlinePackagePop {
            Evaluator* evaluator;
            bool& pushed;
            ~InlinePackagePop() noexcept {
                if (pushed)
                    evaluator->pop_package_frame();
            }
        } inline_package_pop{this, inline_package_pushed};
        auto take_inline_package = [&]() -> std::optional<EvalResult> {
            if (!tls_inline_package_arm)
                return std::nullopt;
            tls_inline_package_arm = false;
            const std::uint16_t frame_id = tls_inline_package_id;
            auto& package_ctx = eval_ctx();
            if (!inline_package_pushed) {
                // Same package (or root on an empty stack): the capability
                // owner does not change, so nothing is pushed.
                const auto pushed = push_package_frame_unless_same(frame_id);
                if (pushed == PackagePush::DepthExceeded)
                    return std::unexpected(
                        aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                               package_depth_exceeded_message(frame_id)});
                inline_package_pushed = pushed == PackagePush::Pushed;
                return std::nullopt;
            }
            // A tail call into std keeps the caller's package. std runs
            // on that package's behalf; replacing the slot would judge
            // the primitive as root.
            const auto top = package_top(package_ctx);
            if (frame_id == 1 && package_ctx.package_depth > 0 && top != 1)
                return std::nullopt;
            if (package_ctx.package_depth > 0 && top != frame_id)
                set_package_frame_at(package_ctx,
                                     static_cast<std::uint16_t>(package_ctx.package_depth - 1),
                                     frame_id);
            return std::nullopt;
        };

        while (true) {
            EVAL_FLAT_HOLD_BUDGET_POLL();
            const Env& eval_env = *current_env;
            aura::ast::NodeView v;
            if (auto early = eval_flat_prepare_visit(cursor, body_gen, body_gen_flat, eval_env, v))
                return std::move(*early);

            switch (v.tag) {
                case aura::ast::NodeTag::LiteralInt:
                case aura::ast::NodeTag::LiteralFloat:
                case aura::ast::NodeTag::LiteralString: {
                    auto step =
                        eval_flat_on_literalint_literalfloat_literalstring(cursor, v, eval_env);
                    if (step.kind == FlatStep::Kind::Cont)
                        continue;
                    if (step.kind == FlatStep::Kind::Ret)
                        return std::move(*step.value);
                    break;
                }
                case aura::ast::NodeTag::Variable: {
                    {
                        auto step = eval_flat_on_variable(cursor, v, eval_env);
                        if (step.kind == FlatStep::Kind::Cont)
                            continue;
                        if (step.kind == FlatStep::Kind::Ret)
                            return std::move(*step.value);
                        break;
                    }
                }
                case aura::ast::NodeTag::Call: {
                    {
                        auto step = eval_flat_on_call(cursor, v, eval_env);
                        if (step.kind == FlatStep::Kind::Cont) {
                            // Issue #5700: a closure tail-continuation armed
                            // its package. Other call continuations did not.
                            if (auto package_refused = take_inline_package())
                                return std::move(*package_refused);
                            continue;
                        }
                        if (step.kind == FlatStep::Kind::Ret)
                            return std::move(*step.value);
                        break;
                    }
                }
                case aura::ast::NodeTag::IfExpr: {
                    auto step = eval_flat_on_if(cursor, v, eval_env);
                    if (step.kind == FlatStep::Kind::Cont)
                        continue;
                    if (step.kind == FlatStep::Kind::Ret)
                        return std::move(*step.value);
                    break;
                }
                case aura::ast::NodeTag::Lambda: {
                    {
                        auto step = eval_flat_on_ifexpr_lambda(cursor, v, eval_env);
                        if (step.kind == FlatStep::Kind::Cont)
                            continue;
                        if (step.kind == FlatStep::Kind::Ret)
                            return std::move(*step.value);
                        break;
                    }
                }
                case aura::ast::NodeTag::Let:
                case aura::ast::NodeTag::LetRec: {
                    {
                        auto step = eval_flat_on_let_letrec(cursor, v, eval_env);
                        if (step.kind == FlatStep::Kind::Cont)
                            continue;
                        if (step.kind == FlatStep::Kind::Ret)
                            return std::move(*step.value);
                        break;
                    }
                }
                case aura::ast::NodeTag::DefineType: {
                    {
                        auto step = eval_flat_on_definetype(cursor, v, eval_env);
                        if (step.kind == FlatStep::Kind::Cont)
                            continue;
                        if (step.kind == FlatStep::Kind::Ret)
                            return std::move(*step.value);
                        break;
                    }
                }

                case aura::ast::NodeTag::Define: {
                    {
                        auto step = eval_flat_on_define(cursor, v, eval_env);
                        if (step.kind == FlatStep::Kind::Cont)
                            continue;
                        if (step.kind == FlatStep::Kind::Ret)
                            return std::move(*step.value);
                        break;
                    }
                }
                case aura::ast::NodeTag::Begin: {
                    {
                        auto step = eval_flat_on_begin(cursor, v, eval_env);
                        if (step.kind == FlatStep::Kind::Cont)
                            continue;
                        if (step.kind == FlatStep::Kind::Ret)
                            return std::move(*step.value);
                        break;
                    }
                }
                case aura::ast::NodeTag::DefineModule: {
                    {
                        auto step = eval_flat_on_definemodule(cursor, v, eval_env);
                        if (step.kind == FlatStep::Kind::Cont)
                            continue;
                        if (step.kind == FlatStep::Kind::Ret)
                            return std::move(*step.value);
                        break;
                    }
                }
                case aura::ast::NodeTag::Export: {
                    {
                        auto step = eval_flat_on_export(cursor, v, eval_env);
                        if (step.kind == FlatStep::Kind::Cont)
                            continue;
                        if (step.kind == FlatStep::Kind::Ret)
                            return std::move(*step.value);
                        break;
                    }
                }
                case aura::ast::NodeTag::Set: {
                    {
                        auto step = eval_flat_on_set(cursor, v, eval_env);
                        if (step.kind == FlatStep::Kind::Cont)
                            continue;
                        if (step.kind == FlatStep::Kind::Ret)
                            return std::move(*step.value);
                        break;
                    }
                }
                case aura::ast::NodeTag::Quote: {
                    {
                        auto step = eval_flat_on_quote(cursor, v, eval_env);
                        if (step.kind == FlatStep::Kind::Cont)
                            continue;
                        if (step.kind == FlatStep::Kind::Ret)
                            return std::move(*step.value);
                        break;
                    }
                }
                case aura::ast::NodeTag::TypeAnnotation: {
                    {
                        auto step = eval_flat_on_typeannotation(cursor, v, eval_env);
                        if (step.kind == FlatStep::Kind::Cont)
                            continue;
                        if (step.kind == FlatStep::Kind::Ret)
                            return std::move(*step.value);
                        break;
                    }
                }
                case aura::ast::NodeTag::MacroDef: {
                    {
                        auto step = eval_flat_on_macrodef(cursor, v, eval_env);
                        if (step.kind == FlatStep::Kind::Cont)
                            continue;
                        if (step.kind == FlatStep::Kind::Ret)
                            return std::move(*step.value);
                        break;
                    }
                }
                case aura::ast::NodeTag::Linear: {
                    // Issue #1539: Linear e evaluates the payload; binding
                    // sites (Let) stamp Owned via bind_with_linear_state.
                    if (v.children.empty())
                        return EvalResult(make_void());
                    return eval_flat(*f, *p, v.child(0), eval_env);
                }
                case aura::ast::NodeTag::Move: {
                    {
                        auto step = eval_flat_on_linear_move(cursor, v, eval_env);
                        if (step.kind == FlatStep::Kind::Cont)
                            continue;
                        if (step.kind == FlatStep::Kind::Ret)
                            return std::move(*step.value);
                        break;
                    }
                }
                case aura::ast::NodeTag::Borrow:
                case aura::ast::NodeTag::MutBorrow:
                case aura::ast::NodeTag::Drop: {
                    // Borrow/Drop: evaluate inner; Borrow may stamp Borrowed
                    // in a follow-up. Drop leaves Moved stamping to Move.
                    if (v.children.empty())
                        return EvalResult(make_void());
                    return eval_flat(*f, *p, v.child(0), eval_env);
                }
                default:
                    return std::unexpected(
                        Diagnostic{ErrorKind::InternalError, "eval_flat: unsupported node type"});
            }
        }
#ifndef NDEBUG
    } catch (const std::bad_alloc& e) {
        return std::unexpected(Diagnostic{ErrorKind::InternalError, "out of memory"});
    } catch (const std::out_of_range& e) {
        return std::unexpected(Diagnostic{ErrorKind::InternalError,
                                          std::format("argument out of range: {}", e.what())});
    } catch (const std::bad_variant_access& e) {
        return std::unexpected(Diagnostic{
            ErrorKind::TypeError,
            std::format("type mismatch (wrong argument type passed to primitive): {}", e.what())});
    }
#endif
}


// Issue #165 Phase 1B: post-mutation macro re-expansion.
//
// Walks the mutation's affected subtree and re-expands any
// macro call sites it finds. This fixes the bug where
// EDSL mutations (mutate :rebind, mutate:set-body, etc.)
// leave stale macro expansions — the macro's gensym'd
// bindings may not be re-generated, and the call site
// may pick up caller's bindings that should have been
// hygiene-isolated.
//
// Algorithm (incremental — only on affected subtrees, not
// the full AST):
//   1. Compute the affected subtree using the same
//      walk pattern as affected_subtree_from_mutation
//      (Issue #148): descendants of target_node/parent_id
//      + dirty-upward ancestors.
//   2. For each node in the affected set, check if it's:
//        (a) A MacroDef — the macro body was mutated. Find
//            every Call site whose callee is this macro and
//            re-expand them.
//        (b) A Call whose callee is a known macro — the
//            call site context was mutated. Re-expand it.
//   3. For each call site, build a substitution (param →
//      arg), call clone_macro_body with fresh gensym (or
//      without, for non-hygienic macros), then run
//      expand_inner_macros on the result to handle nested
//      macros.
//   4. Set SyntaxMarker::MacroIntroduced on the new
//      expansion so the post-expansion tree is properly
//      marked for downstream consumers (type checker, IR
//      lowering, mutation operators).
//
// Returns the number of call sites re-expanded. The
// function is safe to call on any mutation record —
// bails on malformed input (NULL_NODE, out-of-range,
// empty macros_ registry).
// Issue #2762: also covers MacroDef body mutates (workspace-wide
// call-site re-expand of that macro) and splices expanded roots
// into the parent via set_child so next eval-current sees them.
std::size_t Evaluator::post_mutation_macro_reexpand(aura::ast::FlatAST& flat,
                                                    aura::ast::StringPool& pool,
                                                    const aura::ast::MutationRecord& rec) {
    using namespace aura::ast;

    std::size_t re_expanded = 0;
    if (rec.target_node == NULL_NODE && rec.parent_id == NULL_NODE)
        return 0;
    if (macros_.empty())
        return 0; // no macros registered, nothing to do (quiet path)

    // Issue #3132: MacroSelfEvo chokepoint at the outermost
    // post_mutation entry. Without this, the reexpand path could
    // re-enter clone_macro_body + expand_inner_macros without a
    // capability gate (clone_macro_body's internal depth=0 gate is
    // a coarser fence — it fires on the inner call but does not
    // cover the reexpand itself; Soft/Off zero-cost contract
    // requires the gate to be at the OUTERMOST entry, not deep
    // inside every reexpand_call). On deny: bump existing counters,
    // set existing reason surface (no new vocabulary), return 0 so
    // no re-expansion work is performed.
    {
        using aura::core::capability::check_macro_self_evo;
        // Issue #3609: live Evaluator principal (#3378 parity) — was the
        // process default_tenant (#3132 residual), which mis-attributed
        // denies and blocked granted tenants in multi-Evaluator faces.
        const auto tenant = macro_exp::tenant_for_macro_self_evo_check();
        const bool sandbox_active = aura::core::sandbox::is_sandbox_active();
        // Issue #3594: pass the live join mid (composite / TypedMid /
        // session) so production MacroSelfEvo checks join session-bound
        // grants instead of false-denying on epoch-only keys.
        const auto chk = check_macro_self_evo(
            tenant, sandbox_active, /*wildcard_ok=*/false,
            /*call_fiber_id=*/0, aura::compiler::typed_audit::join_audit_and_se_mid(0));
        if (!chk.allowed) {
            g_macro_self_evo_denied_total.fetch_add(1, std::memory_order_relaxed);
            // Issue #3609: principal-accurate replay face — same #3304
            // capability-deny sentinel as every other MacroSelfEvo deny.
            macro_exp::note_hygiene_last_limit_reason(macro_exp::kHygieneLimitReasonCapabilityDeny);
            return 0;
        }
    }

    // Collect affected node IDs: descendants of target_node
    // + parent_id + dirty-upward chain. This is a conservative
    // set — we may visit nodes that aren't actually affected
    // by the macro, but the re-expansion is idempotent for
    // already-fresh gensym (fresh clone each time under hygiene).
    // Issue #5530: one visit per node. target-inside-parent used to
    // push every descendant twice, so reexpand_call cloned the same
    // Call twice. The parent climb still pins ancestors only — it
    // does not pull in their other children. Both subtree walks run
    // before the climb, so a duplicate root already owns its
    // descendants.
    std::vector<NodeId> affected;
    std::unordered_set<NodeId> affected_set;
    auto add_subtree = [&](NodeId root_id) {
        if (root_id == NULL_NODE || root_id >= flat.size())
            return;
        if (!affected_set.insert(root_id).second)
            return;
        affected.push_back(root_id);
        std::vector<NodeId> frontier{root_id};
        while (!frontier.empty()) {
            std::vector<NodeId> next;
            for (auto n : frontier) {
                auto v = flat.get(n);
                for (auto c : v.children) {
                    if (c == NULL_NODE || c >= flat.size())
                        continue;
                    if (!affected_set.insert(c).second)
                        continue;
                    affected.push_back(c);
                    next.push_back(c);
                }
            }
            frontier = std::move(next);
        }
    };
    add_subtree(rec.target_node);
    add_subtree(rec.parent_id);

    // Climb parent_of chain for dirty-upward ancestors.
    // Safety-bounded to defend against cycles in malformed
    // FlatASTs.
    NodeId climb = rec.target_node;
    for (int i = 0; i < 256 && climb != NULL_NODE && climb < flat.size(); ++i) {
        if (auto p = flat.parent_of(climb); p != NULL_NODE && p < flat.size()) {
            if (affected_set.insert(p).second)
                affected.push_back(p);
            climb = p;
        } else {
            break;
        }
    }

    // Issue #2762: which registered macros had their body / MacroDef
    // definition mutated? Those need workspace-wide call-site re-expand
    // (call sites may lie outside the local dirty cone).
    std::unordered_set<std::string> macros_body_dirty;
    {
        for (const auto& [name, md] : macros_) {
            if (md.body_id != NULL_NODE && affected_set.count(md.body_id) != 0)
                macros_body_dirty.insert(name);
        }
        for (auto id : affected) {
            if (id == NULL_NODE || id >= flat.size())
                continue;
            auto v = flat.get(id);
            if (v.tag == NodeTag::MacroDef && v.has_name())
                macros_body_dirty.insert(std::string(pool.resolve(v.sym_id)));
        }
    }

    // Issue #5530: one child -> live-parent map for every splice this
    // mutation performs (the local cone and the workspace-wide walk).
    // The helper fills it on the first lookup and updates it on each
    // splice, so fill_live_slot_cache runs once instead of once per Call.
    std::unordered_map<NodeId, NodeId> reexpand_live_slots;

    // Re-expand one Call site: clone + expand_inner + splice into parent.
    aura::ast::NodeId last_expanded = aura::ast::NULL_NODE;
    auto reexpand_call = [&](NodeId call_id) -> bool {
        if (call_id == NULL_NODE || call_id >= flat.size())
            return false;
        auto v = flat.get(call_id);
        if (v.tag != NodeTag::Call || v.children.empty())
            return false;
        auto callee_id = v.child(0);
        if (callee_id == NULL_NODE || callee_id >= flat.size())
            return false;
        auto callee_v = flat.get(callee_id);
        if (!callee_v.has_name())
            return false;
        auto callee_name = std::string(pool.resolve(callee_v.sym_id));
        auto macro_it = macros_.find(callee_name);
        if (macro_it == macros_.end())
            return false;
        const auto& md = macro_it->second;

        std::vector<aura::ast::NodeId> call_args;
        for (std::size_t i = 1; i < v.children.size(); ++i)
            call_args.push_back(v.child(i));

        std::unordered_map<std::string, aura::ast::NodeId, aura::core::TransparentStringHash,
                           std::equal_to<>>
            subst_map;
        std::unordered_map<std::string, std::string, aura::core::TransparentStringHash,
                           std::equal_to<>>
            rename_map;
        for (std::size_t i = 0; i < md.params.size() && i < call_args.size(); ++i)
            subst_map[md.params[i]] = call_args[i];
        // Issue #3817: checkpoint before rest add_*/stamp — clone's
        // ExpandCheckpointGuard cannot rewind pre-entry MacroIntroduced
        // rest spine. Soft/Off keeps historical half-write.
        std::size_t rest_spine_ckpt = 0;
        bool rest_spine_pending = false;
        if (md.dotted && !md.params.empty()) {
            rest_spine_ckpt = flat.size();
            rest_spine_pending = true;
            aura::ast::NodeId list_end = aura::ast::NULL_NODE;
            if (call_args.size() >= md.params.size()) {
                std::size_t first_rest_idx = md.params.size() - 1;
                for (std::size_t k = call_args.size(); k > first_rest_idx; --k) {
                    std::size_t i = k - 1;
                    list_end = flat.add_pair(call_args[i], list_end);
                }
            }
            // Issue #3753: zero extras still bind rest to a stamped empty
            // (list) — same as eval_flat dotted. Leaving rest unbound was
            // a caller-env capture. Non-empty pair-spine stamp is #3153.
            if (list_end == aura::ast::NULL_NODE) {
                auto list_var = flat.add_variable(pool.intern("list"));
                std::vector<aura::ast::NodeId> empty_rest;
                list_end = flat.add_call(list_var, empty_rest);
            }
            // Issue #3153: stamp the rest spine (pair or empty (list)).
            if (list_end != aura::ast::NULL_NODE) {
                stamp_rest_param_hygiene(flat, md.flat ? *md.flat : flat, md.body_id, list_end);
            }
            subst_map[md.params.back()] = list_end;
        }

        auto* src_pool = md.pool ? md.pool : &pool;
        auto* src_flat = md.flat ? md.flat : &flat;
        // Issue #3979: snapshot before clone so inner-deny can truncate the
        // committed MI clone + rest spine even when Guard owns the outer
        // mutate (expand_inner #3890 skips truncate at boundary_depth>0).
        // Soft/Off: historical half-write (one sandbox load).
        const auto clone_ckpt = rest_spine_pending ? rest_spine_ckpt : flat.size();
        auto expanded =
            clone_macro_body(flat, pool, *src_flat, *src_pool, md.body_id, &subst_map, &rename_map,
                             /*cloned_marker=*/aura::ast::SyntaxMarker::MacroIntroduced,
                             rest_spine_pending ? rest_spine_ckpt : static_cast<std::size_t>(-1));
        if (expanded == NULL_NODE) {
            if (aura::core::sandbox::is_sandbox_active())
                flat.truncate_to(clone_ckpt);
            return false;
        }
        // Issue #4649: the expand's entry root — the caller-owned slot
        // it may have rewritten is restored before the deny truncate.
        const auto expand_entry = expanded;
        expanded =
            expand_inner_macros(&flat, &pool, expanded, 0, 10, as_expansion_registry(macros_));
        // Issue #3753: expand_inner_macros on production deny returns the
        // clone root, not NULL_NODE — refuse to splice it into the Call
        // parent. Issue #3979: truncate rest+clone even under
        // MutationBoundary (pre-Guard-owned range). Soft/Off: historical
        // half-write (one sandbox load). Issue #4511: the consult widens
        // to the #3787 deny_all face — same-flat (8) / name-map-shared (9)
        // / concurrent-top-level (10), stamped by the nested depth-0 clone
        // inside expand_inner_macros, refuse the splice too; the #3979
        // deny() disjunct stays for that AC window (deny_all subsumes it).
        if (expanded == NULL_NODE) {
            if (aura::core::sandbox::is_sandbox_active())
                flat.truncate_to(clone_ckpt);
            return false;
        }
        if (aura::core::sandbox::is_sandbox_active() &&
            (inner_expand_production_limit_deny() ||
             macro_exp::inner_expand_production_limit_deny_all())) {
            // Issue #4649: truncate_to is not the only undo — a
            // caller-owned slot BELOW clone_ckpt that the expand
            // rewrote keeps a tail id (dead after the truncate).
            // Restore it first.
            restore_caller_slot_before_truncate(flat, expand_entry, clone_ckpt);
            flat.truncate_to(clone_ckpt);
            return false;
        }

        // Issue #2762: splice expanded root into the Call's parent slot
        // so subsequent eval-current / IR lower sees the hygienic tree.
        // Issue #4687: the slot is the LIVE node that lists the Call. The
        // expanded Call may itself be a shared subst argument whose
        // parent_of is the CALLER (which expand_inner_macros may have
        // already spliced away), so parent_of alone is not the slot —
        // set_child on it left the clone's slot unexpanded. The caller
        // edge is preserved by the shared splice helper.
        if (macro_exp::splice_expansion_into_live_slot(flat, flat.root, call_id, expanded,
                                                       &reexpand_live_slots))
            flat.mark_dirty_upward(expanded);
        last_expanded = expanded;
        return true;
    };

    // (b) Call sites inside the local dirty cone.
    for (auto id : affected) {
        if (reexpand_call(id))
            ++re_expanded;
    }

    // (a) MacroDef body mutated → re-expand every live Call to that
    // macro (workspace-wide). Only runs when macros_body_dirty is
    // non-empty (zero cost on pure non-macro-def mutates).
    if (!macros_body_dirty.empty()) {
        for (NodeId id = 0; id < flat.size(); ++id) {
            if (!flat.is_live_node(id))
                continue;
            auto v = flat.get(id);
            if (v.tag != NodeTag::Call || v.children.empty())
                continue;
            auto callee_id = v.child(0);
            if (callee_id == NULL_NODE || callee_id >= flat.size())
                continue;
            auto callee_v = flat.get(callee_id);
            if (!callee_v.has_name())
                continue;
            auto cname = std::string(pool.resolve(callee_v.sym_id));
            if (macros_body_dirty.count(cname) == 0)
                continue;
            // Skip if already re-expanded in local walk (parent now
            // points at expanded MacroIntroduced, not the old Call).
            if (reexpand_call(id))
                ++re_expanded;
        }
    }

    // Issue #2019 / #2096 / #2762: after re-expand, restamp MacroIntroduced
    // gens so subsequent mutate/query/JIT see stable markers.
    if (re_expanded > 0) {
        (void)flat.restamp_macro_introduced_generations();
        if (last_expanded != aura::ast::NULL_NODE)
            (void)flat.restamp_macro_introduced_subtree(last_expanded);
        // Also restamp any MacroIntroduced in the local dirty cone that
        // carries kMacroExpansion (marker consistency after structural splice).
        constexpr auto kExpansion =
            static_cast<std::uint8_t>(FlatAST::MacroDirtyReason::kMacroExpansion);
        for (auto id : affected) {
            if (id == NULL_NODE || id >= flat.size())
                continue;
            if (flat.is_macro_introduced(id) && (flat.macro_dirty(id) & kExpansion) != 0)
                (void)flat.restamp_macro_introduced_subtree(id);
        }
    }

    return re_expanded;
}

// Issue #488 / #1611: post-mutate reflect validation hook for Guard success path.
// Integrates reflect.hh hygiene-aware MutationReflectHealth (default rejects
// MacroIntroduced schema evolution without allow_macro_mutate).
bool Evaluator::post_mutation_reflect_validate() const noexcept {
    bump_guard_panic_reflect_validate_hook();
    auto* ws = workspace_flat_;
    if (!ws || ws->size() == 0) {
        bump_schema_validation_fail_count();
        return false;
    }
    using aura::ast::FlatAST;
    using aura::ast::NodeId;

    // Issue #1611: use reflect.hh MutationReflectHealth as the
    // authoritative post-mutate hygiene probe.
    aura::reflect::MutationReflectHealth health;
    health.allow_macro_evolution = get_allow_macro_mutate();
    // Soft default: expansion dirtiness alone does not hard-fail
    // (preserve self-evo after hygienic expand). Hard reject when
    // marker consistency fails OR enforce flag is set by agent.
    health.enforce_macro_hygiene_reject = false;
    if (ws->root >= ws->size()) {
        bump_schema_validation_fail_count();
        return false;
    }
    health.generation_healthy = ws->generation_wrap_count() < 1'000'000;
    constexpr auto kExpansion =
        static_cast<std::uint8_t>(FlatAST::MacroDirtyReason::kMacroExpansion);
    // Issue #712: subtree-level reflect validation. After the
    // whole-workspace marker-consistency scan, walk MacroIntroduced
    // nodes specifically and tally three diagnostics. The walk
    // happens unconditionally (no early-out) so the counters
    // reflect the actual post-mutate state the Agent sees.
    // Issue #2904 AC2: dirty_nodes from columnar scan only (no tree
    // walk / no per-id is_dirty parent chain) — MutationBoundary /
    // post-mutate health measures dirty columns, not AST depth.
    health.dirty_nodes = static_cast<std::uint64_t>(ws->scan_dirty_columns());
    bool called_macro_validate = false;
    std::uint64_t macro_dirty = 0;
    std::uint64_t macro_marker_mismatches = 0;
    for (NodeId id = 0; id < ws->size(); ++id) {
        if (ws->is_macro_introduced(id)) {
            ++health.macro_markers;
            if ((ws->macro_dirty(id) & kExpansion) == 0) {
                health.marker_consistent = false;
                ++macro_marker_mismatches;
            }
            // Subtree-level: count MacroIntroduced nodes whose
            // dirty bit is set in the latest post-mutate snapshot.
            // That means: macro subtree was mutated between the
            // previous committed snapshot and now (post-mutate
            // hygiene drift). The Agent can query this counter to
            // decide whether to run a deep schema validate on the
            // affected subtree before trusting it.
            if (ws->is_dirty(id) && (ws->macro_dirty(id) & kExpansion) != 0)
                ++macro_dirty;
        }
        const auto parent = ws->parent_of(id);
        if (parent != aura::ast::NULL_NODE && parent >= ws->size())
            health.marker_consistent = false;
    }
    health.dirty_macro_nodes = macro_dirty;
    // Issue #1611: hard-reject when MacroIntroduced markers lack
    // expansion provenance (true hygiene leak) without allow flag —
    // enforce via reflect.hh policy (marker_consistent already false).
    if (macro_marker_mismatches > 0 && !health.allow_macro_evolution)
        health.enforce_macro_hygiene_reject = true;
    // Subtree-level auto_validate call count: one bump per
    // post_mutation_reflect_validate() invocation that found at
    // least one MacroIntroduced node (i.e., a macro subtree was
    // walked for reflect validation this mutation cycle).
    if (health.macro_markers > 0) {
        called_macro_validate = true;
        bump_macro_reflect_validation_calls();
    }
    if (macro_marker_mismatches > 0)
        bump_macro_reflect_schema_mismatches_caught();
    if (macro_dirty > 0)
        bump_macro_reflect_post_mutate_hygiene_drift();
    (void)called_macro_validate;
    set_dirty_nodes_in_snapshot(health.dirty_nodes);
    set_macro_markers_in_snapshot(health.macro_markers);

    // Issue #1611: single path through reflect.hh hygiene gate.
    std::string reflect_err;
    const bool ok = aura::reflect::validate_mutation_reflect_health(health, &reflect_err);
    // Also count MacroIntroduced context checks for observability.
    if (health.macro_markers > 0) {
        if (auto* m =
                compiler_metrics_ ? static_cast<CompilerMetrics*>(compiler_metrics_) : nullptr) {
            m->reflect_macro_hygiene_checks_total.fetch_add(1, std::memory_order_relaxed);
            if (!ok && !health.allow_macro_evolution)
                m->reflect_macro_hygiene_rejects_total.fetch_add(1, std::memory_order_relaxed);
        }
    }
    set_last_schema_validation_ok(ok);
    if (ok) {
        bump_schema_validation_pass_count();
        if (health.macro_markers > 0)
            bump_macro_reflect_hygiene_validation();
        if (compiler_metrics_) {
            auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
            m->reflection_schema_validated_total.fetch_add(1, std::memory_order_relaxed);
            if (health.macro_markers > 0)
                m->reflection_macro_provenance_held_total.fetch_add(1, std::memory_order_relaxed);
            // Issue #1246 Phase 1: runtime_reflect_bridge under Guard —
            // auto_validate mutated macro bodies / EDSL structs after mutate.
            m->runtime_reflect_bridge_guard.store(1, std::memory_order_relaxed);
            if (health.macro_markers > 0 || health.dirty_nodes > 0) {
                m->runtime_reflect_mutated_schema_checks.fetch_add(1, std::memory_order_relaxed);
            }
        }
    } else {
        bump_schema_validation_fail_count();
        if (compiler_metrics_) {
            auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
            m->reflection_schema_violations_total.fetch_add(1, std::memory_order_relaxed);
            if (!health.generation_healthy)
                m->reflection_stale_validation_prevented_total.fetch_add(1,
                                                                         std::memory_order_relaxed);
            m->runtime_reflect_bridge_guard.store(1, std::memory_order_relaxed);
            m->runtime_reflect_mutated_schema_checks.fetch_add(1, std::memory_order_relaxed);
        }
    }
    (void)reflect_err;
    return ok;
}

std::int64_t Evaluator::capture_workspace_snapshot_under_lock(std::string_view name) noexcept {
    if (!workspace_flat_ || !workspace_pool_)
        return -1;
    auto src_fn = primitives_.lookup("current-source");
    if (!src_fn)
        return -1;
    auto src = (*src_fn)({});
    if (!types::is_string(src))
        return -1;
    auto src_idx = types::as_string_idx(src);
    if (src_idx >= string_heap_.size())
        return -1;
    auto source = string_at(src_idx);
    workspace_flat_->recycle_dead_nodes();
    FlatSnapshot fs;
    try {
        // Issue #4772: structural-sharing images (see ast:snapshot).
        fs.flat = workspace_flat_->capture_image();
        fs.pool = workspace_pool_->capture_image();
        fs.has_flat = true;
        fs.flat_generation = workspace_flat_->generation();
        fs.flat_size = workspace_flat_->size();
        if (workspace_tree_) {
            auto* wt = static_cast<WorkspaceTree*>(workspace_tree_);
            if (auto* node = wt->active())
                fs.cow_epoch = node->cow_epoch;
        }
    } catch (...) {
        // [SILENCE-PRIM-#615] OOM / copy failure during snapshot — keep
        // source-only snapshot (has_flat=false); same contract as
        // ast:snapshot deep-copy path (#1669 class A).
        fs.flat.reset();
        fs.pool.reset();
        fs.has_flat = false;
    }
    fs.restore_epoch = ast_restore_epoch_; // Issue #4782
    const auto id = snapshot_next_id();    // Issue #5462: external id
    snapshot_sources_.push_back(source);
    snapshot_names_.push_back(std::string(name));
    snapshot_flats_.push_back(std::move(fs));
    // Issue #4271 / #4772 / #5462: bound the entry table first, then the
    // images it references.
    trim_ast_snapshot_entries();
    trim_ast_snapshot_images();
    return static_cast<std::int64_t>(id);
}

void Evaluator::rebind_workspace_defines_after_rollback() noexcept {
    if (!workspace_flat_ || !workspace_pool_)
        return;
    auto* flat = workspace_flat_;
    auto* pool = workspace_pool_;
    const auto root = flat->root;
    if (root == aura::ast::NULL_NODE || !flat->is_live_node(root))
        return;
    try {
        const auto n = flat->size();
        for (aura::ast::NodeId id = 0; id < n; ++id) {
            if (!flat->is_free_slot(id))
                flat->clear_cached_value(id);
        }
        last_eval_current_result_.reset();
        // Guard restore_children bumps generation_ and leaves node_gen_
        // behind (including 0 on slots the batch appended and then freed
        // while a child edge still named them). eval_flat refuses those
        // and the mutation-era IR closure ids stay in top_env.
        // restamp_subtree_generation writes generation_ even when the
        // slot was 0; force_align skips that case.
        flat->restamp_subtree_generation(root);
        // eval_flat of a Define re-keys top_ onto the workspace pool.
        // Put the caller's pool back so the surrounding script keeps
        // its own interned names (same shape as eval-current).
        struct RestoreTopPool {
            Env& top;
            const aura::ast::StringPool* saved;
            explicit RestoreTopPool(Env& t)
                : top(t)
                , saved(t.pool()) {}
            RestoreTopPool(const RestoreTopPool&) = delete;
            RestoreTopPool& operator=(const RestoreTopPool&) = delete;
            RestoreTopPool(RestoreTopPool&&) = delete;
            RestoreTopPool& operator=(RestoreTopPool&&) = delete;
            ~RestoreTopPool() {
                if (saved && saved != top.pool())
                    top.set_pool(saved);
            }
        } restore_top_pool(top_env());
        auto result = eval_flat(*flat, *pool, root, top_);
        if (result && sync_workspace_value_cells_fn_)
            sync_workspace_value_cells_fn_();
        // Do not specialize from function_sources_. A rolled-back rebind
        // updates that table and does not roll it back, so an IR bind
        // would install the mutation-era body while query:code still
        // shows the restored tree. The tree-walker closures above eval
        // the restored bodies.
        (void)result;
    } catch (...) {
        // [SILENCE-PRIM-#615] noexcept: a throw here would terminate the
        // failed batch's destructor. Leave the cells unchanged.
    }
}

// Issue #5411 / #4682: a failed mutate:rebind must not re-evaluate the
// target from the script env. rebind_refresh_env runs only after every gate,
// and sync_workspace_value_cells does not overwrite bindings, so the
// pre-rebind cell in top_env is still the live one. Re-evaluating the
// restored define built a fresh closure in the script env, where workspace
// shadowing (e.g. a user `abs`) is not visible, and made a live function
// fall back to primitive bindings (tc_prim_base_env_4682). Keep the old cell.
void Evaluator::rebind_workspace_define_after_rollback(const std::string& name) noexcept {
    (void)name;
}

namespace {

    std::uint64_t mix_switch_define_fp(std::uint64_t h, std::uint64_t v) noexcept {
        h ^= v + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
        return h;
    }

    bool flat_defines_name_5314(const aura::ast::FlatAST* flat, const aura::ast::StringPool* pool,
                                std::string_view name) {
        if (flat == nullptr || pool == nullptr || name.empty())
            return false;
        const auto root = flat->root;
        if (root == aura::ast::NULL_NODE || root >= flat->size() || flat->is_free_slot(root))
            return false;
        std::vector<unsigned char> seen(static_cast<std::size_t>(flat->size()), 0);
        std::vector<aura::ast::NodeId> pending;
        pending.push_back(root);
        while (!pending.empty()) {
            const auto cur = pending.back();
            pending.pop_back();
            if (cur == aura::ast::NULL_NODE || cur >= flat->size() ||
                seen[static_cast<std::size_t>(cur)] != 0 || flat->is_free_slot(cur))
                continue;
            seen[static_cast<std::size_t>(cur)] = 1;
            const auto v = flat->get(cur);
            if (v.tag == aura::ast::NodeTag::Define && v.sym_id != aura::ast::INVALID_SYM &&
                pool->resolve(v.sym_id) == name)
                return true;
            for (const auto child : v.children)
                pending.push_back(child);
        }
        return false;
    }

} // namespace

void Evaluator::snapshot_shadowed_import_cell_5314(const std::string& name, std::uint64_t cell) {
    if (name.empty() || workspace_tree_ == nullptr)
        return;
    auto* tree = static_cast<WorkspaceTree*>(workspace_tree_);
    auto* node = tree->active();
    // Only a child can leak into its parent. The root is the live worldline.
    if (node == nullptr || node->is_root || node->parent_flat_ == nullptr ||
        node->parent_pool_ == nullptr)
        return;
    // Pre-COW the child still shares the parent flat. A define on it is
    // the parent's, and the switch re-eval puts that body back.
    if (node->parent_flat_ == workspace_flat_)
        return;
    if (flat_defines_name_5314(node->parent_flat_, node->parent_pool_, name))
        return;
    if (cell >= cells().size())
        return;
    if (import_cell_shadows_5314_.contains(name))
        return;
    ImportCellShadow5314 row;
    row.cell = cell;
    row.original = cells()[static_cast<std::size_t>(cell)];
    // The id alone is not enough. must-deopt / retire drop or poison this
    // generation once the child body is published (#4779).
    if (is_closure(row.original)) {
        const auto cid = as_closure_id(row.original);
        auto& shard = closures_shards_[closures_shard_index(cid)];
        std::shared_lock<std::shared_mutex> rlock(shard.mu);
        auto it = shard.map.find(cid);
        if (it != shard.map.end() && it->second.lifetime_valid_for_views()) {
            row.have_closure = true;
            row.closure_id = cid;
            row.closure_copy = it->second;
            row.closure_copy.must_deopt_before_next_call = false;
        }
    }
    import_cell_shadows_5314_.emplace(name, std::move(row));
}

void Evaluator::restore_shadowed_import_cells_5314() noexcept {
    if (import_cell_shadows_5314_.empty())
        return;
    try {
        for (auto& [name, row] : import_cell_shadows_5314_) {
            if (flat_defines_name_5314(workspace_flat_, workspace_pool_, name))
                continue;
            if (row.cell >= cells().size())
                continue;
            auto restored = row.original;
            if (row.have_closure) {
                Closure published = row.closure_copy;
                published.must_deopt_before_next_call = false;
                stamp_closure_bridge_epoch(published);
                bool live = false;
                {
                    auto& shard = closures_shards_[closures_shard_index(row.closure_id)];
                    std::unique_lock<std::shared_mutex> wlock(shard.mu);
                    auto it = shard.map.find(row.closure_id);
                    // Same module body still registered: wash the poison the
                    // child publication left on it. A retired id is republished
                    // from the copy taken before that publication.
                    if (it != shard.map.end() && it->second.lifetime_valid_for_views() &&
                        it->second.flat == published.flat &&
                        it->second.body_id == published.body_id) {
                        it->second.must_deopt_before_next_call = false;
                        it->second.bridge_epoch = published.bridge_epoch;
                        it->second.linear_state = published.linear_state;
                        live = true;
                    }
                }
                if (!live) {
                    const auto nid = register_active_closure(published);
                    restored = make_closure(nid);
                    row.closure_id = nid;
                    row.original = restored;
                    row.closure_copy = std::move(published);
                }
            }
            cells()[static_cast<std::size_t>(row.cell)] = restored;
        }
    } catch (...) {
        // [SILENCE-PRIM-#615] noexcept: leave whatever cells were already
        // written. The caller is a workspace switch.
    }
}

bool Evaluator::try_restore_switch_define_snap() {
    auto* flat = workspace_flat_;
    auto* pool = workspace_pool_;
    if (!flat || !pool)
        return false;
    const SwitchDefineSnap* snap = nullptr;
    for (const auto& s : switch_define_snaps_) {
        if (s.flat == flat) {
            snap = &s;
            break;
        }
    }
    if (!snap)
        return false;
    // One mutate:rebind COWs the child onto its own flat. Every later
    // switch used to re-eval that flat because defines_bound_flat_ only
    // remembers the last one. The stamp is the content that the captured
    // closures were built from: a later edit misses and re-evals once.
    if (snap->generation != flat->generation() || snap->install_id != flat->install_id() ||
        snap->node_count != static_cast<std::uint64_t>(flat->size()) ||
        snap->mutation_count != static_cast<std::uint64_t>(flat->mutation_log_size()))
        return false;
    std::uint64_t fp = 0;
    for (const auto& e : snap->entries) {
        if (e.define_id == aura::ast::NULL_NODE || e.define_id >= flat->size() ||
            flat->is_free_slot(e.define_id))
            return false;
        const auto v = flat->get(e.define_id);
        if (v.tag != aura::ast::NodeTag::Define || v.sym_id == aura::ast::INVALID_SYM)
            return false;
        if (pool->resolve(v.sym_id) != e.name)
            return false;
        fp = mix_switch_define_fp(fp, static_cast<std::uint64_t>(e.define_id));
        fp = mix_switch_define_fp(fp, flat->subtree_generation(e.define_id));
    }
    if (fp != snap->define_gen_fp)
        return false;
    // Check every cell before writing any, so a miss falls through to
    // the re-eval with the previous workspace's values still in place.
    // The ids stay on the stack for the usual handful of defines; a
    // wide workspace falls through and re-evals rather than allocating
    // on the switch.
    constexpr std::size_t kStackCells = 64;
    if (snap->entries.size() > kStackCells)
        return false;
    std::uint64_t cell_ids[kStackCells];
    auto& tenv = top_env();
    for (std::size_t i = 0; i < snap->entries.size(); ++i) {
        auto existing = tenv.lookup(snap->entries[i].name);
        if (!existing || !is_cell(*existing))
            return false;
        const auto ci = as_cell_id(*existing);
        if (ci >= cells().size())
            return false;
        cell_ids[i] = ci;
    }
    for (std::size_t i = 0; i < snap->entries.size(); ++i)
        cells()[cell_ids[i]] = snap->entries[i].value;
    if (!snap->entries.empty() && sync_workspace_value_cells_fn_)
        sync_workspace_value_cells_fn_();
    return true;
}

void Evaluator::drop_switch_define_snap(const aura::ast::FlatAST* flat) noexcept {
    if (flat == nullptr)
        return;
    std::size_t w = 0;
    for (std::size_t i = 0; i < switch_define_snaps_.size(); ++i) {
        if (switch_define_snaps_[i].flat == flat)
            continue;
        if (w != i)
            switch_define_snaps_[w] = std::move(switch_define_snaps_[i]);
        ++w;
    }
    if (w != switch_define_snaps_.size())
        switch_define_snaps_.resize(w);
    if (defines_bound_flat_ == flat)
        defines_bound_flat_ = nullptr;
}

void Evaluator::rebind_workspace_defines_on_switch() noexcept {
    // Issue #5314: put imported module closures back before any snap
    // reinstall. The parent flat does not define those names, so the
    // snap below would leave the child's closure in the shared cell.
    try {
        restore_shadowed_import_cells_5314();
    } catch (...) {
        // [SILENCE-PRIM-#615] noexcept: a throw here would terminate the
        // switch primitive. The define walk below still runs.
    }
    if (!workspace_flat_ || !workspace_pool_)
        return;
    auto* flat = workspace_flat_;
    auto* pool = workspace_pool_;
    const auto root = flat->root;
    if (root == aura::ast::NULL_NODE || !flat->is_live_node(root))
        return;
    try {
        // Issue #5282: eval_flat below installs tree-walker closures, and
        // a restored snap puts the previous publication's ids back.
        // eval-current specialises those defines when AURA_SANDBOX=off.
        // A discarded evo:trial switches back through here, so the live
        // fingerprint stays put and the old algorithm still runs, but a
        // named-let loop that used to inline its callees pays a closure
        // call per step. Re-specialise this flat and store those
        // closures. A restored id may already have been retired by the
        // child rebind; a retired id runs the current publication, which
        // is still the child body until this pass replaces it.
        // Production returns immediately.
        auto publish_switch_ir = [&]() {
            bind_workspace_lambda_via_ir("");
            for (auto& snap : switch_define_snaps_) {
                if (snap.flat != flat)
                    continue;
                for (auto& e : snap.entries) {
                    auto existing = top_env().lookup(e.name);
                    if (!existing || !is_cell(*existing))
                        continue;
                    const auto ci = as_cell_id(*existing);
                    if (ci >= cells().size())
                        continue;
                    e.value = cells()[static_cast<std::size_t>(ci)];
                }
            }
        };
        // Issue #4632: same flat content as the last switch — put the
        // captured closures back in the shared cells. No eval, no
        // set_pool, no new binding.
        if (try_restore_switch_define_snap()) {
            publish_switch_ir();
            return;
        }
        // The stamp missed (or this flat has never been evaluated).
        // Drop the stale row before the walk so a partial eval cannot
        // leave the old closures installed as if they were current.
        drop_switch_define_snap(flat);
        last_eval_current_result_.reset();
        // Issue #4368: do not eval_flat the whole root and do not
        // restamp_subtree_generation. After ast:restore + delete + create
        // the root walk tail-calls a cycle (gen-0 slots restamp resurrects
        // it). A seen-set finds each live define; eval_flat of that define
        // installs its tree-walker closure and does not follow the cycle.
        std::vector<unsigned char> seen(static_cast<std::size_t>(flat->size()), 0);
        std::vector<aura::ast::NodeId> pending;
        std::vector<aura::ast::NodeId> defines;
        pending.push_back(root);
        while (!pending.empty()) {
            const auto cur = pending.back();
            pending.pop_back();
            if (cur == aura::ast::NULL_NODE || cur >= flat->size() ||
                seen[static_cast<std::size_t>(cur)] || flat->is_free_slot(cur))
                continue;
            seen[static_cast<std::size_t>(cur)] = 1;
            const auto v = flat->get(cur);
            // Only named defines. A restored flat can carry nameless
            // Define-tagged slots whose eval_flat tail-calls forever;
            // unparse already skips those, and they bind nothing.
            if (v.tag == aura::ast::NodeTag::Define && v.sym_id != aura::ast::INVALID_SYM) {
                auto nm = pool->resolve(v.sym_id);
                if (!nm.empty())
                    defines.push_back(cur);
            }
            for (auto child : v.children)
                pending.push_back(child);
        }
        struct RestoreTopPool {
            Env& top;
            const aura::ast::StringPool* saved;
            explicit RestoreTopPool(Env& t)
                : top(t)
                , saved(t.pool()) {}
            RestoreTopPool(const RestoreTopPool&) = delete;
            RestoreTopPool& operator=(const RestoreTopPool&) = delete;
            RestoreTopPool(RestoreTopPool&&) = delete;
            RestoreTopPool& operator=(RestoreTopPool&&) = delete;
            ~RestoreTopPool() {
                if (saved && saved != top.pool())
                    top.set_pool(saved);
            }
        } restore_top_pool(top_env());
        bool any = false;
        bool all_ok = true;
        std::vector<SwitchDefineSnapEntry> captured;
        captured.reserve(defines.size());
        std::uint64_t fp = 0;
        for (auto id : defines) {
            flat->clear_cached_value(id);
            auto result = eval_flat(*flat, *pool, id, top_);
            if (!result) {
                all_ok = false;
                continue;
            }
            any = true;
            const auto v = flat->get(id);
            std::string name(pool->resolve(v.sym_id));
            auto existing = top_env().lookup(name);
            if (name.empty() || !existing || !is_cell(*existing)) {
                all_ok = false;
                continue;
            }
            const auto ci = as_cell_id(*existing);
            if (ci >= cells().size()) {
                all_ok = false;
                continue;
            }
            fp = mix_switch_define_fp(fp, static_cast<std::uint64_t>(id));
            fp = mix_switch_define_fp(fp, flat->subtree_generation(id));
            captured.push_back(SwitchDefineSnapEntry{std::move(name), id, cells()[ci]});
        }
        if (any && sync_workspace_value_cells_fn_)
            sync_workspace_value_cells_fn_();
        // Snapshot only a complete eval. A missed define must re-eval
        // on the next switch instead of reinstalling a partial row.
        if (all_ok) {
            SwitchDefineSnap snap;
            snap.flat = flat;
            snap.generation = flat->generation();
            snap.install_id = flat->install_id();
            snap.node_count = static_cast<std::uint64_t>(flat->size());
            snap.mutation_count = static_cast<std::uint64_t>(flat->mutation_log_size());
            snap.define_gen_fp = fp;
            snap.entries = std::move(captured);
            // Issue #4936: one move of snap (replace-or-append).
            const auto it = std::ranges::find(switch_define_snaps_, flat, &SwitchDefineSnap::flat);
            if (it != switch_define_snaps_.end())
                *it = std::move(snap);
            else
                switch_define_snaps_.push_back(std::move(snap));
        }
        publish_switch_ir();
    } catch (...) {
        // [SILENCE-PRIM-#615] noexcept: a throw here would terminate the
        // switch primitive. Leave the cells unchanged.
    }
}

// Issue #5476: set-code writes the pending parse failure inside a
// mutation boundary while eval-current/(load ...)/query readers move it
// on another fiber. The strings own heap buffers, so every access goes
// through the mutex; take_* move the fields out under the lock.
Evaluator::HeapSizes Evaluator::heap_sizes_snapshot() const {
    // string_heap_ is internally synchronized; read it outside the storage
    // lock so the two locks never nest. The pmr vectors are only grown
    // under alloc_storage_lock_, so one lock gives a consistent snapshot.
    const std::size_t strings = string_heap_.size();
    std::scoped_lock lock(alloc_storage_lock_);
    HeapSizes s;
    s.strings = strings;
    s.pairs = pairs_.size();
    s.cells = cells_.size();
    s.errors = error_values_.size();
    s.vectors = vector_heap_.size();
    s.opaque = opaque_heap_.size();
    return s;
}

void Evaluator::set_set_code_error(std::string kind, std::string msg) {
    std::scoped_lock lock(set_code_error_mtx_);
    last_set_code_error_kind_ = std::move(kind);
    last_set_code_error_msg_ = std::move(msg);
}

void Evaluator::clear_set_code_error() {
    std::scoped_lock lock(set_code_error_mtx_);
    last_set_code_error_kind_.clear();
    last_set_code_error_msg_.clear();
}

std::optional<std::string> Evaluator::take_set_code_error_msg() {
    std::scoped_lock lock(set_code_error_mtx_);
    if (last_set_code_error_kind_.empty())
        return std::nullopt;
    return std::move(last_set_code_error_msg_);
}

std::pair<std::string, std::string> Evaluator::take_set_code_error() {
    std::scoped_lock lock(set_code_error_mtx_);
    if (last_set_code_error_kind_.empty())
        return {};
    std::string kind = std::move(last_set_code_error_kind_);
    std::string msg = std::move(last_set_code_error_msg_);
    last_set_code_error_kind_.clear();
    last_set_code_error_msg_.clear();
    return {std::move(kind), std::move(msg)};
}

bool Evaluator::restore_workspace_snapshot_under_lock(std::size_t id) noexcept {
    if (!snapshot_exists(id) || workspace_read_only_ || !workspace_flat_ || !workspace_pool_)
        return false;
    clear_set_code_error();
    last_eval_current_result_.reset();
    // Issue #4266 follow-up: snapshot contents are copied into the live flat,
    // so the #159 clean-workspace gate sees no dirty bits — drop the cached
    // typecheck report/status too.
    invalidate_typecheck_report_cache();
    const auto snap_index = snapshot_local_index(id);
    if (snap_index < snapshot_flats_.size() && snapshot_flats_[snap_index].has_flat &&
        snapshot_flats_[snap_index].flat && snapshot_flats_[snap_index].pool) {
        try {
            // Issue #4772: delta assign from the structural-sharing image.
            workspace_flat_->assign_from_image(snapshot_flats_[snap_index].flat);
            workspace_pool_->assign_from_image(snapshot_flats_[snap_index].pool);
            // No recycle_dead_nodes(): see the ast:restore primitive (#4772).
            update_shared_tree_root();
            last_post_restore_report_ = workspace_flat_->validate_post_restore();
            last_post_restore_violations_ = last_post_restore_report_.violations;
            defuse_index_destroy(aura::core::moving_pointer_slot(defuse_index_));
            defuse_affected_syms_.clear();
            {
                aura::compiler::MarkAllClearsIrOwners clear_ir_owners;
                if (mark_all_defines_dirty_fn_)
                    mark_all_defines_dirty_fn_();
            }
            if (pre_cache_workspace_defines_fn_)
                pre_cache_workspace_defines_fn_();
            ++ast_restore_epoch_; // Issue #4782: stamps captured before are stale
            return true;
        } catch (...) {
            // [SILENCE-PRIM-#615] restore_workspace_snapshot_under_lock is
            // noexcept bool API — false is the documented failure signal
            // (#1669 class A intentional-return-value).
            return false;
        }
    }
    return false;
}

Evaluator::MutationImpactEntry Evaluator::get_latest_mutation_impact_entry() const noexcept {
    const auto seq = mutation_impact_ring_seq_.load(std::memory_order_acquire);
    if (seq == 0)
        return {};
    return mutation_impact_ring_[(seq - 1) % kMutationImpactRingSize];
}

// Issue #420: end-to-end MacroIntroduced hygiene contract.
// clone_macro_body / expand_inner_macros stamp both
// SyntaxMarker::MacroIntroduced and kMacroExpansion on
// every node in an expanded subtree. Drift between the
// marker column and macro_dirty_ signals a post-split
// regression on the clone/expand → query/mutate/IR path.
void Evaluator::ensure_macro_hygiene_contract() const noexcept {
    auto* ws = workspace_flat_;
    if (!ws)
        return;
    using aura::ast::FlatAST;
    using aura::ast::NodeId;
    using aura::ast::SyntaxMarker;
    constexpr auto kExpansion =
        static_cast<std::uint8_t>(FlatAST::MacroDirtyReason::kMacroExpansion);
    for (NodeId id = 0; id < ws->size(); ++id) {
        if (!ws->is_macro_introduced(id))
            continue;
        // Caller-arg substitution slots stay User-marked but
        // may inherit kMacroExpansion from the subtree walk;
        // only verify the clone_macro_body stamp direction.
        if ((ws->macro_dirty(id) & kExpansion) == 0) {
            macro_hygiene_contract_violations_.fetch_add(1, std::memory_order_relaxed);
            // Issue #593: post-mutate IR hygiene violation tally.
            if (compiler_metrics_) {
                auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
                m->ir_hygiene_post_mutate_violation_total.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
}

bool Evaluator::queue_workspace_source_patch_for_define(const std::string& new_code,
                                                        aura::ast::NodeId define_node) {
    if (workspace_source_text_valid_ == false || workspace_source_text_.empty() ||
        workspace_flat_ == nullptr)
        return false;
    const auto sym = workspace_flat_->sym_id(define_node);
    if (sym == aura::ast::INVALID_SYM)
        return false;
    const std::string name(workspace_pool_->resolve(sym));
    if (name.empty())
        return false;
    const std::string_view source(workspace_source_text_);
    // Issue #5438: the form is found by name in the current text. A node's
    // line/col was stamped when the text was last parsed, and every earlier
    // patch moved what follows it: after a rebind that changed the line
    // count, the next rebind of a later define replaced whatever sat at the
    // stale offset, and the :preserve export lost a define. The position is
    // a tie-break only, for a name that is defined more than once: the form
    // nearest it wins.
    const auto forms = source_define_forms(source, name);
    if (forms.empty())
        return false;
    std::pair<std::size_t, std::size_t> span = forms.front();
    if (forms.size() > 1) {
        const auto def_view = workspace_flat_->get(define_node);
        if (def_view.line == 0 || def_view.col == 0)
            return false;
        std::size_t line_start = 0;
        bool found = true;
        for (std::uint32_t line_index = 1; line_index < def_view.line; ++line_index) {
            const auto newline = source.find('\n', line_start);
            if (newline == std::string_view::npos) {
                found = false;
                break;
            }
            line_start = newline + 1;
        }
        if (!found)
            return false;
        const std::size_t hint = line_start + static_cast<std::size_t>(def_view.col - 1);
        const auto distance = [hint](const std::pair<std::size_t, std::size_t>& form) {
            return form.first > hint ? form.first - hint : hint - form.first;
        };
        span = *std::min_element(forms.begin(), forms.end(),
                                 [&distance](const auto& lhs, const auto& rhs) {
                                     return distance(lhs) < distance(rhs);
                                 });
    }
    // A bare rebind value replaces the define's value, not a sugar body:
    // the canonical wrapper keeps a lambda `(define name (lambda ...))`.
    pending_workspace_source_patch_.assign(source.substr(0, span.first));
    pending_workspace_source_patch_ += canonical_define_source(name, new_code);
    pending_workspace_source_patch_ += source.substr(span.second);
    pending_workspace_source_patch_valid_ = true;
    return true;
}

bool Evaluator::queue_workspace_source_append_define(const std::string& name,
                                                     const std::string& new_code) {
    if (!workspace_source_text_valid_ || workspace_source_text_.empty() ||
        workspace_flat_ == nullptr)
        return false;
    if (name.empty())
        return false;
    pending_workspace_source_patch_ = workspace_source_text_;
    if (pending_workspace_source_patch_.back() != '\n')
        pending_workspace_source_patch_ += '\n';
    pending_workspace_source_patch_ += canonical_define_source(name, new_code);
    pending_workspace_source_patch_ += '\n';
    pending_workspace_source_patch_valid_ = true;
    return true;
}

bool Evaluator::commit_pending_workspace_source_patch() {
    if (pending_workspace_source_patch_valid_ == false)
        return false;
    workspace_source_text_ = std::move(pending_workspace_source_patch_);
    workspace_source_text_valid_ = true;
    workspace_source_text_generation_ =
        workspace_flat_ ? workspace_flat_->generation() : std::uint16_t{0};
    workspace_source_text_rebind_patch_pending_ = true;
    workspace_source_text_rebind_patched_ = true;
    pending_workspace_source_patch_valid_ = false;
    pending_workspace_source_patch_.clear();
    return true;
}

void Evaluator::discard_pending_workspace_source_patch() noexcept {
    pending_workspace_source_patch_valid_ = false;
    pending_workspace_source_patch_.clear();
}

void Evaluator::bump_cell_store_gen_5066() noexcept {
    g_cell_store_gen_5066.fetch_add(1, std::memory_order_release);
}

std::uint64_t Evaluator::cell_store_gen_5066() const noexcept {
    return g_cell_store_gen_5066.load(std::memory_order_acquire);
}

} // namespace aura::compiler
