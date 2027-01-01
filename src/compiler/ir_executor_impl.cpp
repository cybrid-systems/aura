module;
#include "core/scale_constants.hh"
#include <bit>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <expected>
#include <format>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>
#include "core/escape_analysis.hh" // Issue #5735: 3-tier escape analysis & feedback
#include "core/fiber_context.hh"   // Issue #4716: fiber-local execution context
#include "core/request_arena.hh"   // Issue #5714: request-level arena IR ArenaPush/Pop
#include "compiler/cct_probe.hh"   // Issue #5122: live calling-context samples
#include "runtime_shared.h"
#include "compiler/value_tags.h" // Issue #5640: bridged cell index mask
#include "core/diag_print.hh"    // #4936 eprintln_nothrow
#include "aura_jit_bridge.h"     // #2129: aura_get_aot_live_linear_state_fingerprint
#include "observability_logger.h"
#include "shape_jit_pass_closedloop_stats.h"
#include "core/provenance_tracker.hh"      // Issue #2026: validate_linear_provenance
#include "compiler/typed_mutation_audit.h" // Issue #2899: linear_ir_fastpath_try_skip
#include "compiler/mutation_hold_budget.h" // Issue #3988: opcode-stride poll stride
#include "compiler/user_arity.hh"          // Issue #4467: call-site procedure arity
#include "compiler/locked_string_heap.hh" // Issue #4608: the IR reads strings from the evaluator heap
#include "compiler/ir_inflight_roots.hh" // Issue #4617: IR frame roots for the TW reclaim
#include "codec_inflight_roots.hh"       // Issue #5294: defer marks during a codec decode
#include "hash_meta.h"                   // FNV constants (#901)
// Issue #4568: this TU owns the feedback row map. The macro must be
// set before the include so the definition arrives via the header
// (a global module fragment may only contain preprocessor inclusion).
#define AURA_TYPE_FEEDBACK_DEFINE_TABLE
#include "compiler/type_feedback.h"    // Issue #4568: relaxed per-site feedback
#include "compiler/hotness.hh"         // Issue #6025: unified hotness counters
#include "compiler/jit_assumptions.hh" // Issue #6026: call-target DefineVersion
#include "core/ownership.hh"           // #4936 c_alloc / c_free
#include "core/runtime_config.hh"
module aura.compiler.ir_executor;
import std;
import aura.compiler.value;
import aura.compiler.evaluator;
import aura.compiler.evaluator_pure;
import aura.core.ast;
using namespace ::aura::scale;
// Issue #146 Phase 3: bring the pure is_truthy into the
// global namespace so existing call sites that use
// `is_truthy(x)` (unqualified) keep working.
using aura::compiler::pure::is_truthy;
// Shared runtime pair allocation (defined in aura_jit_runtime.cpp)
extern "C" std::int64_t aura_alloc_pair_arena(std::int64_t car, std::int64_t cdr);
extern "C" std::int64_t aura_alloc_pair(std::int64_t car, std::int64_t cdr);
// Issue #3988: production opcode-stride hold-budget poll (strong in
// evaluator_fiber_mutation.cpp; weak 0 in fiber_bridge / stubs).
extern "C" int aura_jit_poll_hold_budget_safepoint() noexcept;
// Issue #6019: scheduler cooperative timeslice poll (weak: light-link IR tests).
extern "C" void aura_scheduler_fiber_preempt_poll() noexcept __attribute__((weak));
// Issue #4747: plain (non-fiber-segment) tree-walker threads on OTHER threads
// — see the definition in evaluator_eval_flat.cpp. Weak no-op (0) in
// light-link units that do not link the evaluator.
extern "C" int aura_tw_plain_walkers_other() noexcept;
// Issue #4747: bodies inside an IR drain on OTHER threads. Their live IR
// locals/args/cells sit in an IRInterpreter frame set, published only through
// the thread-local ir_inflight provider stack, so a sweep on this thread cannot
// mark them. See the definition in runtime_ssot.cpp.
extern "C" int aura_ir_active_drains_total() noexcept;
extern "C" int aura_scheduler_fibers_pinned() noexcept;
// Issue #4768: the process-wide skip probe for the control-arm knob.
extern "C" void aura_gc_reclaim_off_note_ir_skip() noexcept;
// Issue #4768: publish the closure-id cursor at the stand-down check so the
// sweep can keep closures minted while it is in flight (newborn rule).
extern "C" void aura_gc_sweep_publish_closure_hi(std::uint64_t v) noexcept;
// Issue #4768: the sweep gate + body-liveness counter (runtime_ssot.cpp).
extern "C" bool aura_gc_sweep_try_begin() noexcept;
extern "C" void aura_gc_sweep_end() noexcept;
extern "C" int aura_fiber_bodies_running_other() noexcept;
extern "C" int aura_fiber_spawn_starting() noexcept;
extern "C" int aura_fiber_body_active() noexcept;
extern "C" int aura_tw_plain_parked_now() noexcept;
extern "C" void aura_ir_drain_begin() noexcept;
extern "C" void aura_ir_drain_end() noexcept;
// Issue #5729: the process-global pending-reclaim request shared by both
// file-heap sweeps (runtime_ssot.cpp).
extern "C" void aura_gc_note_pending_reclaim() noexcept;
extern "C" bool aura_gc_pending_reclaim() noexcept;
extern "C" void aura_gc_clear_pending_reclaim() noexcept;
namespace aura::compiler {
// Issue #6025: unified hotness helpers for IR execution. The per-binding
// tier still decides eligibility elsewhere; this only records every executed
// unit's call / back-edge counts.
inline hotness::UnitKey ir_hot_key(const aura::ir::IRFunction& func) noexcept {
    return hotness::UnitKey{func.hot_source_id, func.hot_define_sym, func.hot_source_node,
                            func.hot_body_id};
}
inline bool ir_hot_valid(const aura::ir::IRFunction& func) noexcept {
    return func.hot_source_id != 0 && !func.name.empty() && func.name != "__top__";
}
inline void ir_hot_record_call(const aura::ir::IRFunction& func) noexcept {
    if (ir_hot_valid(func))
        (void)hotness::record_call(ir_hot_key(func));
}
inline void ir_hot_record_backedge(const aura::ir::IRFunction& func) noexcept {
    if (ir_hot_valid(func))
        (void)hotness::record_backedge(ir_hot_key(func));
}
// Issue #5662 CI residual: the empty-env closure memo is shared by every
// fiber that runs the same IRDefineEnvBinding. MakeClosure find/insert and
// the reclaim walk must not race a rehash (SIGSEGV in unordered_map::find).
namespace {
    std::mutex g_empty_env_closure_mu;
}
using namespace aura::ir;
using namespace aura::diag;
// Issue #918 Phase 1
using types::as_bool;
using types::as_cell_id;
using types::as_closure_id;
using types::as_float;
using types::as_int;
using types::as_pair_idx;
using types::as_primitive_slot;
using types::as_string_idx;
using types::EvalValue;
using types::fits_fixnum;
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
using types::make_int;
using types::make_int_or_promote;
using types::make_keyword;
using types::make_pair;
using types::make_primitive;
using types::make_string;
using types::make_void;
// Issue #4620: the IR call stack is a heap deque, so an unbounded
// non-tail recursion never trips the tree-walker's C-stack guard
// (Evaluator::eval_flat's MAX_C_STACK_DEPTH = 512, which returns
// "recursion depth exceeded"). The IR frames just pile up on the
// heap - about 0.77 KB each - until the kernel OOM-kills the process
// (rc=-9, nothing on stderr, no chance for the program to try/catch).
// A host that evaluates untrusted or generated code cannot survive a
// single runaway recursion, so the IR path gets the same bounded,
// catchable failure the tree-walker has.
//
// AURA_IR_MAX_CALL_DEPTH overrides the default. 0 disables the check
// (the pre-#4620 behaviour) for a host that budgets the call itself.
//
// The default (2^20 frames) keeps the issue's own table working: the
// 10 000 / 100 000 / 1 000 000 deep recursions still complete, and the
// 10 000 000 deep one - the row that died with SIGKILL at 4 GB - now
// stops with the depth error. With a frame sized to the function's own
// slots (~0.32 KB) the worst case is ~340 MB of IR frames, an order of
// magnitude under the container limit the issue hit.
inline constexpr std::size_t kIrDefaultMaxCallDepth = 1048576;
static std::size_t ir_max_call_depth() {
    static const std::size_t limit = [] {
        const char* e = ::aura::config::raw(::aura::config::Key::AURA_IR_MAX_CALL_DEPTH);
        if (!e || !*e)
            return kIrDefaultMaxCallDepth;
        char* end = nullptr;
        const long long v = std::strtoll(e, &end, 10);
        if (end == e || v < 0)
            return kIrDefaultMaxCallDepth;
        return static_cast<std::size_t>(v);
    }();
    return limit;
}
// Issue #4620: the operand index that carries an opcode's result
// slot. Most opcodes write their result to operands[0]; Call and
// PrimCall write it to operands[3] and Apply to operands[2]. The
// opcode table's has_result_slot flag only models the operands[0]
// shape, so the frame-size check (the frame is sized to the
// function's slot count now) has to ask here which operand the
// opcode really writes.
// (An if-chain, not a switch: a Call opcode label here would shadow the
// opcode arms the #3834 / #3798 coverage checks window on.)
static std::uint32_t ir_result_slot_operand(IROpcode op) {
    if (op == IROpcode::Call || op == IROpcode::PrimCall)
        return 3;
    if (op == IROpcode::Apply)
        return 2;
    return 0;
}
// Issue #638: bump linear ownership + GuardShape runtime safety
// counters when an instruction carries linear_ownership_state.
static void record_linear_runtime_safety(CompilerMetrics* metrics, bool mismatch) {
    if (!metrics)
        return;
    metrics->linear_post_mutate_enforcements_total.fetch_add(1, std::memory_order_relaxed);
    if (mismatch) {
        metrics->linear_deopt_on_mismatch_total.fetch_add(1, std::memory_order_relaxed);
        metrics->linear_violations_caught_total.fetch_add(1, std::memory_order_relaxed);
        // Issue #1515: also feed GC-compiler violation surface.
        metrics->linear_ownership_gc_violations_prevented_total.fetch_add(
            1, std::memory_order_relaxed);
    } else {
        metrics->linear_check_pass_count_.fetch_add(1, std::memory_order_relaxed);
    }
}
// Issue #2067: capture_linear_runtime_violation — first-class, always-on runtime
// check helper for MoveOp / MutBorrowOp / DropOp / BorrowOp violations. Bumps
// linear_runtime_violation_total + linear_post_mutate_force_rollback_total under
// AuditStrategy::Full so TypedMutationAudit can capture the event before the
// mutated code is executed by fibers / JIT. The mutation_id correlation lets
// the post-mutate revalidate correlate the violation with the current
// MutationBoundary, so a Full-strategy audit can force-rollback cleanly.
static void capture_linear_runtime_violation(CompilerMetrics* metrics, std::uint64_t mutation_id,
                                             aura::ir::IROpcode opcode, std::uint32_t node_id,
                                             std::uint8_t state, std::uint8_t expected) noexcept {
    if (!metrics)
        return;
    // Issue #2067: bump runtime violation counter (always-on, not gated on
    // linear_ownership_state != 0). The Full-strategy force-rollback path
    // lives in evaluator_mutation_boundary.cpp's enforce_linear_boundary_consistency
    // exit (correlates via active_mutation_id_). Keeping this helper
    // module-internal avoids the C-linkage shim import issue (#1908 pattern).
    metrics->linear_runtime_violation_total.fetch_add(1, std::memory_order_relaxed);
    // Side log: stderr (matches existing pattern).
    ::aura::core::eprintln_nothrow(
        "linear-runtime-violation: mutation_id={} opcode={} node={} state={} expected={}",
        mutation_id, static_cast<int>(opcode), node_id, static_cast<int>(state),
        static_cast<int>(expected));
    (void)mutation_id; // captured in side log for post-mutate correlation
}
// Issue #1515: linear_ownership_state state machine
// (0=untracked, 1=Owned, 2=Borrowed, 3=MutBorrowed, 4=Moved).
// Returns true when the instruction's stamped state is compatible
// with the op about to run (runtime heap check still applies).
enum class LinearOpKind : std::uint8_t { Move, Borrow, MutBorrow, Drop, Wrap };
static bool linear_state_allows_op(std::uint8_t state, LinearOpKind op) noexcept {
    if (state == 0)
        return true; // untracked — runtime heap gate only
    switch (op) {
        case LinearOpKind::Wrap:
            return state == 1; // Owned after LinearWrap
        case LinearOpKind::Move:
            // Move consumes Owned only; Borrowed/MutBorrowed/Moved reject.
            return state == 1;
        case LinearOpKind::Borrow:
            // Immutable borrow from Owned or already Borrowed.
            return state == 1 || state == 2;
        case LinearOpKind::MutBorrow:
            // Exclusive mut-borrow requires Owned.
            return state == 1;
        case LinearOpKind::Drop:
            // Drop owns Owned; Moved is double-drop (reject).
            return state == 1;
    }
    return true;
}
// Issue #4667: per-op readiness re-sample for the linear ops the
// Move/Drop face does not cover.
//
// The #3224 grant is ENTRY-ONLY: an IR/JIT function enters with a
// valid readiness grant, but a concurrent densify/steal can flip
// readiness while the same function body still runs. Move/Drop
// re-sample the live commit_readiness face (#3130 / #3186);
// Borrow / MutBorrow / CastOp / Apply did not - they rode the
// entry-era grant into the provenance path.
//
// This is the SAME readiness face the entry gate uses (no second
// readiness model): the refusal bumps the existing
// g_linear_fast_path_elide_blocked_production_total inside the shared
// helper - no new counter. Soft / Off: zero-cost (one
// production_defaults load inside the shared helper).
static bool ir_per_op_typed_entry_readiness_ok() noexcept {
    return aura::compiler::typed_audit::linear_per_op_typed_entry_readiness_ok();
}
// Issue #1515 / #2026 / Issue #2103: pure state-machine gate + provenance
// consistency.
// Caller records metrics once per op path (either state reject, or heap
// pass/fail) to avoid double-counting linear_check_pass + violations.
// Shared helper with Evaluator GC/steal/boundary via provenance_tracker.
//
// Issue #2207: production default Strict — incomplete forensic trail
// hard-fails (no successful linear op commit). Soft (explicit opt-in
// via set_linear_enforce_mode / AURA_LINEAR_ENFORCE=soft) is metric-only
// continue. Full TypedMutationAudit + Strict hard-fail bumps force-rollback
// so Agents can correlate self-evo rollbacks with provenance gaps.
static bool enforce_linear_ownership_state(std::uint8_t state, LinearOpKind op,
                                           std::uint32_t provenance_id = 0,
                                           std::uint64_t mutation_id = 0,
                                           CompilerMetrics* metrics = nullptr,
                                           Evaluator* ev = nullptr,
                                           bool complete_provenance_required = true) noexcept {
    if (!linear_state_allows_op(state, op))
        return false;
    // Issue #4667: per-op readiness re-sample for Borrow / MutBorrow -
    // the ops the Move/Drop face does not cover. A mid-function
    // densify/steal invalidates the entry-era grant, so the op is
    // denied via the readiness path (the provenance path is NOT
    // consulted). Same counter as the Move/Drop face
    // (g_linear_fast_path_elide_blocked_production_total, no new
    // counter). Soft / Off: zero-cost (one production_defaults load).
    if ((op == LinearOpKind::Borrow || op == LinearOpKind::MutBorrow) &&
        !ir_per_op_typed_entry_readiness_ok()) {
        ::aura::core::eprintln_nothrow("error: linear op refused - commit-readiness-refused");
        return false;
    }
    // Issue #2026: Moved is never a valid live state for any op (double-drop
    // / use-after-move). Owned/Borrow gates are op-specific above.
    if (state == 0)
        return true;
    // Issue #2899 / #2964 / #3006: proven Move/Drop fast-path — skip
    // redundant provenance re-sim when linear_fast_path_ok (proof fresh +
    // linear_ok, boundary_depth==0, !escape, !densify_pending). Production
    // never elides under a false predicate (#3006). Heap double-move
    // checks still run at the op site. Inverse on MutationBoundary exit:
    // !ok forces dirty-root revalidate (#2964 / #3006).
    // Issue #3063: steal/densify restamp advances invalidate_gen first so
    // this try_skip cannot stay true across a concurrent success restamp.
    // Issue #3982: elision-true path stays zero extra loads (no Evaluator).
    if ((op == LinearOpKind::Move || op == LinearOpKind::Drop) &&
        aura::compiler::typed_audit::linear_move_drop_elision_ok()) {
        return true;
    }
    using aura::core::provenance::linear_enforce_require_complete;
    using aura::core::provenance::linear_enforce_require_complete_effective;
    using aura::core::provenance::validate_linear_provenance;
    // Hot IR Move/Borrow/MutBorrow/Drop: Strict require_complete (#2207 / #2103).
    // force_deopt on Moved live / would-be-stale is always hard-fail.
    // Issue #2675: explicit wire to the single pure API
    // `effective_linear_enforce()` (production_defaults = process-Strict
    // signal in this scope; fiber_boundary_hold = boundary hold active;
    // env_force_strict = false — IR never reads the env directly, that
    // signal is already folded into process Strict). The state-reader
    // overload remains as a fallback for call sites without explicit
    // booleans in scope.
    const bool require_strict_signal = aura::core::provenance::linear_enforce_mode() ==
                                       aura::core::provenance::LinearEnforceMode::Strict;
    bool require = complete_provenance_required &&
                   linear_enforce_require_complete_effective(
                       /*production_defaults=*/require_strict_signal,
                       /*fiber_boundary_hold=*/
                       aura::core::provenance::linear_enforce_boundary_strict_active(),
                       /*env_force_strict=*/false);
    // Issue #3982: pass live EnvFrame/bridge from the executing Evaluator
    // (same pair IRClosure dual-check already uses). 0/0 only when no
    // Evaluator is bound — then production/Full require_complete refuses
    // rather than skipping the version/bridge arms.
    std::uint64_t frame_ver = 0;
    std::uint64_t cur_ver = 0;
    std::uint64_t stamp_br = 0;
    std::uint64_t cur_br = 0;
    const bool prod = aura::compiler::typed_audit::production_defaults_active() ||
                      aura::compiler::typed_audit::get_strategy() ==
                          aura::compiler::typed_audit::AuditStrategy::Full;
    if (ev) {
        cur_ver = ev->defuse_version();
        cur_br = ev->current_bridge_epoch();
        frame_ver = cur_ver;
        stamp_br = cur_br;
        if (prod) {
            const auto inv = aura::compiler::typed_audit::g_rehydrate_miss_invalidate_gen.load(
                std::memory_order_acquire);
            const auto bind = aura::compiler::typed_audit::g_rehydrate_miss_green_bind_gen.load(
                std::memory_order_acquire);
            if (bind != 0 && inv > bind) {
                frame_ver = bind;
                cur_ver = inv;
            }
        }
    } else if (prod) {
        require = true;
    }
    const auto r = validate_linear_provenance(state, /*node_id=*/0, provenance_id, mutation_id,
                                              frame_ver, cur_ver, stamp_br, cur_br, require);
    if (!r.ok && metrics && (require || prod)) {
        // Strict hard-fail correlates with force-rollback counter under
        // Full audit. Issue #3982: production remount gen overlay also
        // bumps when process linear-enforce is Soft (AURA_SANDBOX=off).
        metrics->linear_post_mutate_force_rollback_total.fetch_add(1, std::memory_order_relaxed);
    }
    return r.ok;
}
static void record_epoch_stale_steal_caught(CompilerMetrics* metrics) {
    if (!metrics)
        return;
    metrics->epoch_stale_steal_caught.fetch_add(1, std::memory_order_relaxed);
    metrics->linear_violation_prevented_epoch_total.fetch_add(1, std::memory_order_relaxed);
}
// Issue #740: linear JIT L2 safety counters on interpreter hot path.
static void record_linear_jit_safety(CompilerMetrics* metrics, IROpcode opcode) {
    if (!metrics)
        return;
    metrics->linear_jit_post_invalidate_total.fetch_add(1, std::memory_order_relaxed);
    switch (opcode) {
        case IROpcode::DropOp:
            metrics->linear_jit_drop_op_emitted_total.fetch_add(1, std::memory_order_relaxed);
            break;
        case IROpcode::ArenaPop:
            metrics->linear_jit_arena_forced_post_mutate_total.fetch_add(1,
                                                                         std::memory_order_relaxed);
            break;
        case IROpcode::GuardShape:
            metrics->linear_jit_arena_forced_post_mutate_total.fetch_add(1,
                                                                         std::memory_order_relaxed);
            metrics->linear_jit_drop_op_emitted_total.fetch_add(1, std::memory_order_relaxed);
            break;
        case IROpcode::Capture:
        case IROpcode::CaptureRef:
            metrics->linear_jit_gc_root_resync_total.fetch_add(1, std::memory_order_relaxed);
            break;
        case IROpcode::MoveOp:
            metrics->linear_jit_drop_op_emitted_total.fetch_add(1, std::memory_order_relaxed);
            break;
        default:
            break;
    }
}
// Issue #61 Iter 4: deopt tracing switch. Off by default
// (perf: avoid a printf on every guard). Enable by setting
// AURA_DEOPT_TRACE=1 in the env before launching the process.
static const bool kDeoptTrace = []() noexcept {
    const char* e = ::aura::config::raw(::aura::config::Key::AURA_DEOPT_TRACE);
    return e && (e[0] == '1' || e[0] == 't' || e[0] == 'T');
}();
// Issue #61 Iter 3: runtime shape of a value. Mirrors the
// encoding in aura_jit.h (SHAPE_INT=1, SHAPE_PAIR=10) and the
// service's set_shape_map encoder. Returns 0 for unknown/Dynamic.
static std::uint32_t runtime_shape_of(const EvalValue& v) {
    if (is_int(v))
        return 1; // SHAPE_INT
    if (is_bool(v))
        return 3; // SHAPE_BOOL (encoded as Int encoding in
                  // value but logically Bool shape)
    if (is_float(v))
        return 2; // SHAPE_FLOAT
    if (is_string(v))
        return 4; // SHAPE_STRING
    if (is_pair(v))
        return 10; // SHAPE_PAIR
    // Issue #160 sub-item #5: distinguish Closure and Vector
    // shapes for GuardShape precision. A specialized function
    // that takes a closure should not be confused with one
    // that takes a pair.
    if (is_closure(v))
        return 13; // SHAPE_CLOSURE
    return 0;      // SHAPE_DYNAMIC (default)
}
// Content-aware equality helper for strings (used by Eq instruction)
// Issue #4608: the evaluator's string heap is the only string store — the
// IR keeps no index-parallel mirror, so a reclaimed (and re-used) slot can
// never leave a stale copy behind.
static bool eq_str_content(const EvalValue& a, const EvalValue& b,
                           const LockedStringHeap& string_heap) {
    if (a == b)
        return true;
    if (is_string(a) && is_string(b)) {
        auto ai = as_string_idx(a), bi = as_string_idx(b);
        if (ai < string_heap.size() && bi < string_heap.size())
            return string_heap[ai].view() == string_heap[bi].view();
        return false;
    }
    return false;
}
// Issue #3224: production IR entry under active mutation + !would_allow
// refuses before typed linear / provenance ops. Soft / depth==0: helper
// short-circuits. Reuses linear_post_mutate_force_rollback_total.
static std::optional<EvalResult> ir_typed_entry_blocked_result(CompilerMetrics* metrics) {
    // Issue #3568: IR execute is never the #3510 helper probe. A prior
    // unit test can leave g_linear_ir_fastpath_boundary_depth_override==0
    // which would refuse engine:metrics / hash-ref for the rest of the
    // batch process. Force real depth for this entry; restore after.
    using aura::compiler::typed_audit::g_linear_ir_fastpath_boundary_depth_override;
    const auto saved = g_linear_ir_fastpath_boundary_depth_override;
    g_linear_ir_fastpath_boundary_depth_override = -1;
    const bool ok = aura::compiler::typed_audit::ir_typed_entry_commit_readiness_ok();
    g_linear_ir_fastpath_boundary_depth_override = saved;
    if (ok)
        return std::nullopt;
    if (metrics)
        metrics->linear_post_mutate_force_rollback_total.fetch_add(1, std::memory_order_relaxed);
    return std::unexpected(Diagnostic{ErrorKind::TypeError, "commit-readiness-refused"});
}
// Issue #4459: true when every instruction after this call only copies
// `result_slot` and returns it. Parent frames otherwise keep the
// per-iteration closure alive until the recursion unwinds, so a safepoint
// sweep cannot bound RSS. Anything other than Local/Jump/Return is not
// a tail — fact-style `(* n (fact …))` stays a real frame.
static bool ir_call_is_tail(const IRFunction& func, std::uint32_t block_idx, std::size_t instr_idx,
                            std::uint32_t result_slot) {
    if (block_idx >= func.blocks.size())
        return false;
    struct Step {
        std::uint32_t block;
        std::size_t index;
        std::uint32_t slot;
    };
    std::vector<Step> work;
    std::vector<std::uint8_t> seen(func.blocks.size(), 0);
    work.push_back({block_idx, instr_idx + 1, result_slot});
    // Issue #6361: nested if/let chains emit Local+Jump per level, exceeding
    // the old 16-step cap. Visited-block tracking guarantees termination.
    while (!work.empty()) {
        const Step s = work.back();
        work.pop_back();
        if (s.block >= func.blocks.size() || seen[s.block])
            return false;
        seen[s.block] = 1;
        const auto& ins = func.blocks[s.block].instructions;
        std::uint32_t slot = s.slot;
        for (std::size_t i = s.index; i < ins.size(); ++i) {
            const auto& in = ins[i];
            if (in.opcode == IROpcode::Return)
                return in.operands[0] == slot && work.empty();
            if (in.opcode == IROpcode::Local && in.operands[1] == slot) {
                slot = in.operands[0];
                continue;
            }
            if (in.opcode == IROpcode::Jump) {
                work.push_back({in.operands[0], 0, slot});
                break;
            }
            return false;
        }
    }
    return false;
}
// Issue #4716: the active interpreter is execution context, not a
// per-thread cache: a fiber that yields inside IR execution (deopt guard
// exit, tree-walker callee, channel wait) and resumes on another worker must
// still see its own interpreter. The slot lives in the running fiber's
// context; the thread_local is only the cached context pointer.
IRInterpreter*& IRInterpreter::t_active() noexcept {
    return reinterpret_cast<IRInterpreter*&>(aura::core::fiber_ctx::active().ir_active);
}
EvalResult IRInterpreter::drain_call_stack(std::size_t base) {
    // Issue #4747: count THIS interpreter's drain process-wide for its duration,
    // so a file-heap sweep started from a sibling fiber's interpreter stands down
    // instead of freeing this body's live IR frames. The count belongs to the
    // interpreter (not the thread): a body may yield inside IR and resume on
    // another worker, and the pairing must not leak.
    if (drain_depth_.fetch_add(1, std::memory_order_acq_rel) == 0)
        aura_ir_drain_begin();
    struct DrainCountGuard : ::aura::core::NoCopy {
        std::atomic<int>& depth;
        ~DrainCountGuard() {
            if (depth.fetch_sub(1, std::memory_order_acq_rel) == 1)
                aura_ir_drain_end();
        }
    } drain_count_guard{{}, drain_depth_};
    // Issue #4600 §3: publish this instance for the duration of the drain.
    // A JIT guard exit inside a native callee resumes the deopting frame;
    // that resume must run here, where the frame's cell / closure ids live.
    const ActiveInstanceGuard active_guard{this};
    // Issue #4617: publish this frame set to the tree-walker's file-mode
    // reclaim for the duration of the drain. IR code can call a tree-walked
    // file-level procedure by name; that procedure's eval loop fires
    // Evaluator::maybe_reclaim_tw_unreachable while this frame is suspended.
    // Without these roots the sweep freed the caller's locals (a vector read
    // length 0, a list's cells read ()). Access control is lexical, so this
    // no-capture lambda may read the private frame/heap fields.
    const ir_inflight::ScopedProvider inflight_roots(
        [](void* ctx, std::vector<std::int64_t>& out) {
            const auto* self = static_cast<const IRInterpreter*>(ctx);
            std::size_t n = 0;
            for (const auto& fr : self->call_stack_)
                n += fr.locals.size() + fr.args.size();
            n += self->linear_heap_.size() + self->cell_heap_.size() +
                 self->const_string_cache_.size() + self->const_keyword_cache_.size();
            out.reserve(out.size() + n);
            for (const auto& fr : self->call_stack_) {
                for (const auto& v : fr.locals)
                    out.push_back(v.val);
                for (const auto& v : fr.args)
                    out.push_back(v.val);
            }
            for (const auto& le : self->linear_heap_) {
                if (le.live)
                    out.push_back(le.value.val);
            }
            // A local can name an IR cell; the TW mark does not walk
            // cell_heap_, so export the contents or the cell's pair/vector
            // is freed even though the cell value itself is rooted.
            for (const auto& v : self->cell_heap_)
                out.push_back(v.val);
            for (const auto& entry : self->const_string_cache_)
                out.push_back(entry.second.val);
            for (const auto& entry : self->const_keyword_cache_)
                out.push_back(entry.second.val);
        },
        this,
        // Issue #4816: (gc-heap) under --load sweeps through this driver.
        [](void* ctx) -> int {
            return static_cast<IRInterpreter*>(ctx)->reclaim_unreachable_now() ? 1 : 0;
        },
        // Issue #4915: every IR closure env, for the tree-walker sweep (it
        // cannot walk IR closures). Conservative: all held closures, live or
        // not - the walker never frees IR closures, only what they name.
        [](void* ctx, std::vector<std::int64_t>& out) {
            const auto* self = static_cast<const IRInterpreter*>(ctx);
            for (const auto& [id, ircl] : self->runtime_closures_) {
                (void)id;
                for (const auto& v : ircl.env)
                    out.push_back(v.val);
            }
        });
    // Issue #4600 §3 (phase 3): consecutive same-function tail-call
    // replacements = the named-let back-edge as the interpreter sees it
    // (the loop closure calls itself; #4459 replaces the frame per
    // iteration). Past the threshold the chain escapes to the module's
    // registered native code via the OSR bridge. A different function
    // in the chain resets the count; a decline (no host / busy) is
    // sticky for the chain — the chain keeps interpreting.
    auto unwind_auto_arenas = [&](std::size_t target_depth) {
        if (!context_.evaluator)
            return;
        for (std::size_t idx = call_stack_.size(); idx > target_depth; --idx) {
            if (auto* af = call_stack_[idx - 1].auto_arena_frame) {
                call_stack_[idx - 1].auto_arena_frame = nullptr;
                (void)context_.evaluator->exit_request_arena(af, make_void());
            }
        }
    };
    std::uint64_t osr_tail_self = 0;
    bool osr_declined = false;
    while (call_stack_.size() > base) {
        // Issue #2292: snapshot frame fields before run_function / pop —
        // a reference into call_stack_ dangles after pop_back().
        const bool is_top = call_stack_.back().is_top_level;
        const std::uint32_t result_slot = call_stack_.back().result_slot;
        auto result = run_function(*call_stack_.back().func, call_stack_.back().locals,
                                   call_stack_.back().args);
        if (std::holds_alternative<PendingCall>(result)) {
            // Issue #252: PendingCall is the actual closure call. Bump
            // here as well as on IROpcode::Call (some Calls never pend).
            if (context_.metrics) {
                context_.metrics->closure_calls_total.fetch_add(1, std::memory_order_relaxed);
            }
            auto& pc = std::get<PendingCall>(result);
            // Issue #4620: bound the call depth. A tail call replaces
            // the caller frame (the depth does not grow), so only a
            // non-tail call can run away. The check counts the
            // interpreter's whole frame stack, so a reentrant
            // call_closure (a nested drain) cannot slip past it
            // either. Unwind this drain's frames and raise the same
            // "recursion depth exceeded" error the tree-walker
            // raises, so the host sees a catchable failure instead of
            // an OOM kill.
            if (!pc.tail) {
                const std::size_t max_depth = ir_max_call_depth();
                if (max_depth > 0 && call_stack_.size() >= max_depth) {
                    depth_exceeded_ = true;
                    unwind_auto_arenas(base);
                    call_stack_.resize(base);
                    return std::unexpected(
                        Diagnostic{ErrorKind::InternalError,
                                   std::format("recursion depth exceeded (>{})", max_depth)});
                }
            }
            // Issue #4620: a frame's locals are the callee's own
            // slots. The old floor of 64 slots per frame made every
            // frame ~0.77 KB, so a deep recursion grew the heap ~10x
            // faster than the function needed. fn.local_count IS the
            // frame size: the JIT's native frame has exactly that many
            // slots (aura_jit.cpp: "for result-producing opcodes,
            // inst.ops[0] must be a valid local slot (<
            // fn.local_count)"), and every pass that allocates a slot
            // bumps local_count with it.
            auto new_count = pc.func->local_count;
            std::vector<EvalValue> new_locals(new_count, make_void());
            // Issue #4459: replace the caller. run_function has returned, so
            // its locals& is dead — pop here, not inside the opcode.
            if (pc.tail && call_stack_.size() > base) {
                // Issue #4600 §3 (phase 3): OSR at the named-let
                // back-edge. The pending frame carries exactly the next
                // iteration's env+args, which are the native entry's
                // OpArg inputs — calling the registered ScalarFn with
                // them runs the remaining loop natively (guards intact:
                // a failed guard deopts through the §1/§2 stub and
                // resumes interpreted, same as any native entry). The
                // value completes the replaced frame: top frames return
                // it, callers see it in their result slot — the same
                // protocol drain already applies to a completed callee.
                if (pc.func == call_stack_.back().func) {
                    ++osr_tail_self;
                    static const std::uint64_t osr_threshold = [] {
                        const char* e = ::aura::config::raw(::aura::config::Key::AURA_JIT_OSR_N);
                        const long v = e && *e ? std::strtol(e, nullptr, 10) : kBits64;
                        return v > 0 ? static_cast<std::uint64_t>(v) : std::uint64_t{kBits64};
                    }();
                    // Issue #4600 §3: the hand-off targets a DEFINE's
                    // registered body. A letrec/lambda body is lowered as
                    // "__lambda__" and stamped "__lambda__#<id>" (the #4567
                    // name rule), i.e. a per-lowering identity rather than a
                    // define — the same name set the §8 memo/dep snapshot
                    // treats as non-defines. Those frames read their self-
                    // reference cell through the env prefix and keep running
                    // in the interpreter (the §1/§2 deopt stub already
                    // resumes them), so the escape never publishes a #4084 0
                    // for them.
                    const std::string_view osr_fname = pc.func->name;
                    const bool osr_define_body =
                        !osr_fname.empty() && osr_fname.rfind("__", 0) != 0;
                    // One attempt per chain: a decline (no host, busy) is
                    // sticky — the busy guard outlives the chain it
                    // protects, so re-marshal + re-attempt per iteration
                    // would only burn allocations.
                    if (osr_tail_self == osr_threshold && !osr_declined && osr_define_body) {
                        std::vector<std::int64_t> osr_slots(
                            static_cast<std::size_t>(pc.func->local_count), 0);
                        if (osr_slots.size() < pc.args.size())
                            osr_slots.resize(pc.args.size(), 0);
                        for (std::size_t i = 0; i < pc.args.size(); ++i)
                            osr_slots[i] = pc.args[i].val;
                        std::int64_t osr_bits = 0;
                        if (aura_jit_osr_enter(pc.func->name.c_str(), osr_slots.data(),
                                               static_cast<std::uint32_t>(osr_slots.size()),
                                               static_cast<std::uint32_t>(pc.args.size()),
                                               &osr_bits) != 0) {
                            types::EvalValue osr_val(osr_bits);
                            const bool osr_top = call_stack_.back().is_top_level;
                            const std::uint32_t osr_slot = call_stack_.back().result_slot;
                            if (auto* af = call_stack_.back().auto_arena_frame) {
                                call_stack_.back().auto_arena_frame = nullptr;
                                if (context_.evaluator)
                                    osr_val = context_.evaluator->exit_request_arena(af, osr_val);
                            }
                            call_stack_.pop_back();
                            if (osr_top || call_stack_.size() <= base)
                                return osr_val;
                            if (osr_slot < call_stack_.back().locals.size())
                                call_stack_.back().locals[osr_slot] = osr_val;
                            continue;
                        }
                        osr_declined = true;
                    }
                } else {
                    osr_tail_self = 0;
                }
                const bool tail_top = call_stack_.back().is_top_level;
                const std::uint32_t tail_slot = call_stack_.back().result_slot;
                const std::size_t tail_ex = call_stack_.back().ex_depth_at_entry;
                auto* tail_arena = call_stack_.back().auto_arena_frame;
                call_stack_.pop_back();
                call_stack_.push_back({.func = pc.func,
                                       .current_block = pc.func->entry_block,
                                       .locals = std::move(new_locals),
                                       .args = std::move(pc.args),
                                       .resume_instr = 0,
                                       .is_top_level = tail_top,
                                       .result_slot = tail_slot,
                                       .ex_depth_at_entry = tail_ex,
                                       .auto_arena_frame = tail_arena});
                continue;
            }
            // Issue #5735: if compile-time escape analysis proved this callee is
            // fiber_local_safe (no global/channel/spawn/mutate effects, scalar return)
            // and has allocations, scope its temporary allocations in a fiber-local
            // request arena automatically without user annotations!
            aura::req_arena::RequestArenaFrame* auto_af = nullptr;
            if (aura::escape::escape_enabled() && context_.evaluator != nullptr &&
                aura::req_arena::active_stack().raw_top() == nullptr &&
                pc.func->id < escape_summaries_.size() &&
                escape_summaries_[pc.func->id].fiber_local_safe &&
                escape_summaries_[pc.func->id].has_allocations) {
                auto_af = context_.evaluator->enter_request_arena();
                if (auto_af)
                    aura::escape::global_state().note_auto_fiber_scope();
            }
            call_stack_.push_back({.func = pc.func,
                                   .current_block = pc.func->entry_block,
                                   .locals = std::move(new_locals),
                                   .args = std::move(pc.args),
                                   .resume_instr = 0,
                                   .is_top_level = false,
                                   .result_slot = pc.result_slot,
                                   .ex_depth_at_entry = ex_stack_.size(),
                                   .auto_arena_frame = auto_af});
            continue;
        }
        auto& eval_res = std::get<EvalResult>(result);
        if (!eval_res) {
            unwind_auto_arenas(base);
            call_stack_.resize(base);
            return eval_res;
        }
        if (is_top) {
            if (auto* af = call_stack_.back().auto_arena_frame) {
                call_stack_.back().auto_arena_frame = nullptr;
                if (context_.evaluator)
                    eval_res = context_.evaluator->exit_request_arena(af, *eval_res);
            }
            call_stack_.pop_back();
            return eval_res;
        }
        auto retval = *eval_res;
        if (auto* af = call_stack_.back().auto_arena_frame) {
            call_stack_.back().auto_arena_frame = nullptr;
            if (context_.evaluator)
                retval = context_.evaluator->exit_request_arena(af, retval);
        }
        call_stack_.pop_back();
        if (call_stack_.size() > base && result_slot < call_stack_.back().locals.size())
            call_stack_.back().locals[result_slot] = retval;
    }
    return std::unexpected(Diagnostic{ErrorKind::IRCorruption, "stack underflow"});
}
EvalResult IRInterpreter::execute() {
    if (module_.functions.empty())
        return std::unexpected(Diagnostic{ErrorKind::IRNoReturn, "empty module"});
    if (auto blocked = ir_typed_entry_blocked_result(context_.metrics))
        return *blocked;
    const auto& entry = module_.entry();
    // Issue #4620: the entry frame holds the function's own slots
    // (the same contract as every other frame - see drain_call_stack).
    auto local_count = entry.local_count;
    // Keep any frames a reentrant caller still owns. clear() dropped them.
    const auto base = call_stack_.size();
    ir_hot_record_call(entry);
    call_stack_.push_back({.func = &entry,
                           .current_block = entry.entry_block,
                           .locals = std::vector<EvalValue>(local_count, make_void()),
                           .args = {},
                           .resume_instr = 0,
                           .is_top_level = true,
                           .result_slot = 0,
                           .ex_depth_at_entry = ex_stack_.size()});
    return drain_call_stack(base);
}
// Issue #4896: a statement-position EffectDenied used to die in a local
// and the force-soa file exited 0. Issue #4899 now returns that value
// from the entry (emit_error_escape) and file mode turns it into a
// diagnostic. Raising here also fired for an expression the caller
// binds — (read-file ...) / (getenv ...) — so CompilerService::eval
// saw unexpected instead of the refusal value.
std::optional<Diagnostic> IRInterpreter::effect_deny_diagnostic(const EvalValue&) const {
    return std::nullopt;
}
// Issue #1513 / #1616: dual-check IRClosure (bridge_epoch + EnvFrame version_/id
// + MacroIntroduced hygiene marker). Returns true when the closure must take
// safe fallback (no dangling flat*/pool* or EnvFrame walk after mutate/invalidate).
static bool ir_closure_needs_safe_fallback(const IRClosure& cl, Evaluator* ev,
                                           CompilerMetrics* metrics) {
    if (!ev)
        return false;
    bool stale = false;
    const auto cur_epoch = ev->current_bridge_epoch();
    // Issue #1491: same strict is_bridge_stale contract as apply_closure
    // (unstamped while tracking active → stale; nonzero mismatch → stale).
    if (Evaluator::is_bridge_stale(cl.bridge_epoch, cur_epoch)) {
        stale = true;
    }
    // Stamp on IRClosure itself (may lag live EnvFrame after compact).
    if (cl.env_version != 0) {
        const auto defuse = ev->defuse_version();
        if (cl.env_version < defuse)
            stale = true;
    }
    constexpr auto kNullEnv = std::numeric_limits<std::uint32_t>::max();
    if (cl.env_id != kNullEnv) {
        const auto eid = static_cast<EnvId>(cl.env_id);
        // Live EnvFrame dual-check (#1475 / #1491 / #1626).
        if (ev->is_env_frame_invalid(eid) || ev->is_env_frame_stale(eid)) {
            stale = true;
            if (metrics)
                metrics->compiler_closure_envframe_stale_total.fetch_add(1,
                                                                         std::memory_order_relaxed);
        }
        // #1626: linear third arm (parity with tree-walker apply_closure).
        if (!ev->linear_post_mutate_enforce(eid)) {
            stale = true;
            if (metrics)
                metrics->linear_ownership_violation_prevented.fetch_add(1,
                                                                        std::memory_order_relaxed);
        }
    }
    // Issue #2129: stamped linear_state dual-check (frame version + bridge).
    if (cl.linear_state != 0) {
        if (metrics)
            metrics->linear_apply_dual_check_total.fetch_add(1, std::memory_order_relaxed);
        const auto cur_ver = ev->defuse_version();
        std::uint64_t frame_ver = cl.env_version != 0 ? cl.env_version : cur_ver;
        constexpr auto kNullEnv2 = std::numeric_limits<std::uint32_t>::max();
        if (cl.env_id != kNullEnv2) {
            // Prefer live frame version when available. Issue #4536: the
            // detailed resolve copies version under the shard lock — the
            // bare pointer deref raced compact's deque move. In-range
            // INVALID (tombstone) frames keep their version (the pre-4536
            // escaped-pointer read did).
            const auto eid = static_cast<EnvId>(cl.env_id);
            if (!ev->is_env_frame_invalid(eid)) {
                const auto r = ev->resolve_env_frame_detailed(eid);
                if (r)
                    frame_ver = r.version();
            }
        }
        if (!Evaluator::validate_linear_ownership_state(
                cl.linear_state, frame_ver, cur_ver, cl.bridge_epoch, cur_epoch,
                metrics ? &metrics->linear_validate_bridge_epoch_drift_total : nullptr)) {
            stale = true;
            if (metrics) {
                metrics->linear_apply_dual_check_reject_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
                metrics->linear_runtime_violation_total.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    // Expired views (invalidate cleared flat/pool while epoch still set).
    if (cl.bridge_epoch != 0 && !cl.flat && !cl.pool && cl.body_id == aura::ast::NULL_NODE) {
        // Views cleared on invalidate — treat as needing fallback if
        // we would otherwise try to eval through empty flat.
        // Only force stale when we also have no params-only IR path
        // (func_id dispatch still works without flat).
        (void)0;
    }
    // Issue #1616: MacroIntroduced closures always consult hygiene path.
    // When marker is set, bump consult counter; if also epoch-stale, count
    // as macro_introduced_ignored_in_ir (would have been treated as user).
    const bool is_macro = cl.source_marker == 1; // MacroIntroduced
    if (is_macro && metrics) {
        metrics->ir_closure_macro_marker_consults_total.fetch_add(1, std::memory_order_relaxed);
        if (stale)
            metrics->macro_introduced_ignored_in_ir_total.fetch_add(1, std::memory_order_relaxed);
    }
    if (stale && metrics) {
        metrics->compiler_closure_epoch_mismatch_hits.fetch_add(1, std::memory_order_relaxed);
        metrics->compiler_closure_safe_fallbacks.fetch_add(1, std::memory_order_relaxed);
        metrics->closure_stale_returns.fetch_add(1, std::memory_order_relaxed);
        metrics->closure_stale_apply_count_total.fetch_add(1, std::memory_order_relaxed);
        metrics->closure_safe_fallback_apply_count_total.fetch_add(1, std::memory_order_relaxed);
        metrics->ir_closure_env_version_stale_total.fetch_add(1, std::memory_order_relaxed);
        // Issue #1525: multi-fiber race/fallback (IR path).
        metrics->multifiber_mutate_races_detected_total.fetch_add(1, std::memory_order_relaxed);
        metrics->multifiber_safe_fallback_total.fetch_add(1, std::memory_order_relaxed);
        record_epoch_stale_steal_caught(metrics);
    }
    return stale;
}
// Issue #4349: ast:snapshot bumps defuse without rewriting the body.
// A workspace caller owns the callee closure in this interpreter, so
// apply_closure cannot see it. Restamp and keep the direct call when
// the function is still in the module (call_closure already does this).
static void restamp_ir_call_closure(IRClosure& closure, Evaluator* ev, CompilerMetrics* metrics) {
    closure.bridge_epoch = ev->current_bridge_epoch();
    const auto defuse = ev->defuse_version();
    if (defuse != 0)
        closure.env_version = defuse;
    constexpr auto kNullEnv = std::numeric_limits<std::uint32_t>::max();
    if (closure.env_id != kNullEnv) {
        const auto eid = static_cast<EnvId>(closure.env_id);
        if (ev->is_valid_env_id(eid))
            ev->refresh_stale_frame_in_walk(eid, "ir_call_opcode_soft_recover_4349");
    }
    if (metrics)
        metrics->live_closure_epoch_restamp_total.fetch_add(1, std::memory_order_relaxed);
}
// Issue #4467: user arity is IRFunction::arg_count (parameters only).
// Captures are a prefix of the runtime args vector, not part of arg_count.
// A variadic procedure accepts any count at or above its named parameters.
static bool ir_user_arity_bad(const aura::ir::IRFunction& func, std::size_t got) noexcept {
    return user_arity_mismatch(static_cast<std::size_t>(func.arg_count), func.variadic, got);
}
// Issue #5421: dotted-rest packing for the interpreter. The JIT packs in
// OpArg (#5222); the interpreter hands the callee a user-args vector in
// the same shape: named parameters followed by one pair-list rest slot.
//
// Issue #5461: a fixed-arity call returns the caller's span unchanged —
// no vector copy. A variadic call packs into *packed, mints every rest
// pair through Evaluator::mint_pair, so the pairs go on the reuse
// freelist and the file-heap reclaim window advances.
static std::span<const EvalValue> ir_pack_rest_args(const aura::ir::IRFunction& func,
                                                    std::span<const EvalValue> args, Evaluator* ev,
                                                    std::vector<EvalValue>* packed) {
    if (!func.variadic || func.arg_count == 0)
        return args;
    packed->assign(args.begin(), args.end());
    const std::size_t named = static_cast<std::size_t>(func.arg_count) - 1;
    if (packed->size() > named && ev != nullptr) {
        EvalValue rest = types::make_void();
        for (std::size_t ri = packed->size(); ri > named; --ri) {
            const auto pid = ev->mint_pair((*packed)[ri - 1], rest, /*check_quota=*/false);
            rest = types::make_pair(pid);
        }
        packed->resize(named);
        packed->push_back(rest);
    } else if (packed->size() == named) {
        packed->push_back(types::make_void());
    }
    return *packed;
}
static SourceLocation ir_call_arity_loc(const IRInstruction* instr, Evaluator* ev) {
    std::uint32_t line = 1;
    std::uint32_t col = 1;
    std::uint32_t fid = 0;
    if (ev && instr && instr->source_ast_node_id != 0) {
        auto* flat = ev->current_flat();
        fid = aura::diag::source_file_for_flat(flat); // Issue #4916
        const auto nid = static_cast<aura::ast::NodeId>(instr->source_ast_node_id);
        if (flat && nid < flat->size()) {
            auto call = flat->get(nid);
            if (call.line > 0)
                line = call.line;
            if (call.col > 0)
                col = call.col;
        }
    }
    return SourceLocation{line, col, fid};
}
// Issue #4909: remember where an IR instruction produced an error value — the
// same first-producer-wins table the tree-walker fills at primitive calls
// (#4855) — so an error that display consumes or that escapes a function body
// names its own form, not the outermost call. Only a known source node is
// recorded (never a 1:1 placeholder that would win over the real producer).
//
// The instruction's node id belongs to the flat the function was LOWERED from.
// A closure defined by an earlier top-level form (force-soa, a define bound via
// IR, a required module) runs while the evaluator's current flat is the
// caller's, so the id was out of range there and nothing was recorded: the
// error was then located at the outermost call instead of the failing form.
// Issue #4909 recorded the location through the bridge's flat; Issue #4931
// replaced that with the owned node_locs snapshot the bridge captures at
// lowering time (the flat view can outlive its arena).
static void ir_note_producer(const IRInstruction* instr, Evaluator* ev,
                             const aura::ir::IRModule* mod, const aura::ir::IRFunction* fn,
                             const EvalValue& v) {
    if (!is_error(v) || types::is_string(v) || !ev || !instr || instr->source_ast_node_id == 0)
        return;
    const auto nid = static_cast<aura::ast::NodeId>(instr->source_ast_node_id);
    // Issue #4931: use the locations captured at lowering time instead of
    // dereferencing the bridge's flat. That flat is a non-owning view of the
    // lowering arena; mutate:rebind lowers from a temp-arena rebuild, so the
    // view is dead once the mutation returns even though its epoch still
    // matches. Reading a node out of it SIGSEGV'd in
    // FlatAST::assemble_nodeview (4363 soft arm, small stacks).
    if (mod && fn && fn->id < mod->functions.size() && &mod->functions[fn->id] == fn &&
        fn->id < mod->closure_bridge.size()) {
        const auto& bd = mod->closure_bridge[fn->id];
        if (const auto* loc = find_bridge_node_loc(bd, nid); loc != nullptr) {
            // source_file_for_flat is a pointer-key lookup: it never touches
            // the (possibly dead) flat.
            ev->note_error_location(
                v, SourceLocation{loc->line, loc->col,
                                  aura::diag::source_file_for_flat(bd.flat.get())});
            return;
        }
    }
    // No captured location: fall back to the live current flat, exactly as
    // the pre-#4909 path did.
    const aura::ast::FlatAST* flat = ev->current_flat();
    if (!flat || nid >= flat->size())
        return;
    const auto nv = flat->get(nid);
    if (nv.line == 0)
        return;
    ev->note_error_location(v, SourceLocation{nv.line, nv.col == 0 ? 1u : nv.col,
                                              aura::diag::source_file_for_flat(flat)});
}
static std::string ir_arity_proc_name(const aura::ir::IRFunction& func, const IRInstruction* instr,
                                      Evaluator* ev) {
    if (ev && instr && instr->source_ast_node_id != 0) {
        auto* flat = ev->current_flat();
        auto* pool = ev->current_pool();
        const auto nid = static_cast<aura::ast::NodeId>(instr->source_ast_node_id);
        if (flat && pool && nid < flat->size()) {
            auto call = flat->get(nid);
            if (call.tag == aura::ast::NodeTag::Call && !call.children.empty()) {
                auto cal = flat->get(call.child(0));
                if (cal.tag == aura::ast::NodeTag::Variable) {
                    auto n = pool->resolve(cal.sym_id);
                    if (!n.empty())
                        return std::string(n);
                }
            }
        }
    }
    const std::string& n = func.name;
    if (n.empty() || n == "__lambda__" || n == "__top__" || n == "__self_placeholder__")
        return "lambda";
    const auto hash = n.find('#');
    if (hash != std::string::npos && hash > 0)
        return n.substr(0, hash);
    return n;
}
// Issue #4478: a non-procedure in an IR Call's callee slot must raise at the
// call site. The top-level apply path used to return the callee as the call
// result (silent apply: (5 5) ⇒ 5, (z 5) with z=0 ⇒ 0, exit 0). c-func/c-load
// can leave 0 in a kernel slot, so a ground value callee is reachable in
// normal programs. Name the callee from the source Call node when it is a
// Variable; describe the value otherwise.
static Diagnostic ir_cannot_call_diag(const IRInstruction* instr, const EvalValue& callee_val,
                                      Evaluator* ev) {
    std::string name;
    if (ev && instr && instr->source_ast_node_id != 0) {
        auto* flat = ev->current_flat();
        auto* pool = ev->current_pool();
        const auto nid = static_cast<aura::ast::NodeId>(instr->source_ast_node_id);
        if (flat && pool && nid < flat->size()) {
            auto call = flat->get(nid);
            if (call.tag == aura::ast::NodeTag::Call && !call.children.empty()) {
                auto cal = flat->get(call.child(0));
                if (cal.tag == aura::ast::NodeTag::Variable) {
                    auto n = pool->resolve(cal.sym_id);
                    if (!n.empty())
                        name = std::string(n);
                }
            }
        }
    }
    if (name.empty()) {
        if (is_int(callee_val))
            name = std::to_string(as_int(callee_val));
        else if (is_float(callee_val))
            name = std::to_string(as_float(callee_val));
        else if (is_string(callee_val) && ev) {
            const auto idx = as_string_idx(callee_val);
            const auto heap = ev->string_heap();
            name = idx < heap.size() ? "\"" + heap[idx] + "\"" : "string";
        } else if (is_void(callee_val))
            name = "<void>";
        else
            name = "value";
    }
    Diagnostic d{ErrorKind::TypeError, "cannot call: " + name, ir_call_arity_loc(instr, ev)};
    // Issue #4909: force-soa reaches an unbound common Scheme name here (the
    // walker face says "unbound variable … did you mean"); keep the hint.
    if (name == "memq" || name == "memv")
        d.with_suggestion("did you mean 'member'? (Aura's member compares with equal?; "
                          "memq/memv are not provided)");
    return d;
}
static std::optional<Diagnostic> ir_user_arity_diag(const IRInstruction* instr,
                                                    const aura::ir::IRFunction& func,
                                                    std::size_t got, Evaluator* ev) {
    if (!ir_user_arity_bad(func, got))
        return std::nullopt;
    // dispatch_ir_define_closure turns a call_closure error into nullopt.
    // The pending text is what eval_flat reports for that bridge (#4467).
    auto message = user_arity_message(ir_arity_proc_name(func, instr, ev),
                                      static_cast<std::size_t>(func.arg_count), func.variadic, got);
    set_pending_user_arity(message);
    return Diagnostic{ErrorKind::ArityMismatch, std::move(message), ir_call_arity_loc(instr, ev)};
}
static std::optional<Diagnostic> take_ir_apply_arity(const IRInstruction* instr, Evaluator* ev) {
    auto msg = take_pending_user_arity();
    if (!msg)
        return std::nullopt;
    // Issue #5308: call_closure parks "recursion depth exceeded" on the
    // arity channel when the define bridge drops the diagnostic. Report
    // that as the stack limit, not as an arity mismatch.
    const auto kind = msg->starts_with("recursion depth exceeded") ? ErrorKind::InternalError
                                                                   : ErrorKind::ArityMismatch;
    return Diagnostic{kind, std::move(*msg), ir_call_arity_loc(instr, ev)};
}
// Issue #6362: turn an arity mismatch Diagnostic into a catchable RefError
// value carrying its ErrorKind and SourceLocation so try/catch (lowered via
// IsError) intercepts it while uncaught errors keep the exact diagnostic.
static EvalValue ir_arity_error_value(const Diagnostic& diag, Evaluator* ev) {
    EvalValue err = ev->make_typed_error(diag.message, diag.kind);
    if (diag.location.line != 0)
        ev->note_error_location(err, diag.location);
    return err;
}
EvalResult IRInterpreter::call_closure(std::uint64_t closure_id, std::span<const EvalValue> args) {
    // Issue #4450: mints made while executing a CALL are runtime escapes
    // (register in runtime_minted_ids_); mints made during define-binding
    // execute() stay out of that set so the service's dispatch fallback
    // never resurrects a bind-time closure after a restore / rebind.
    struct RuntimeCallScope {
        bool& flag;
        explicit RuntimeCallScope(bool& f)
            : flag(f) {
            flag = true;
        }
        RuntimeCallScope(const RuntimeCallScope&) = delete;
        RuntimeCallScope& operator=(const RuntimeCallScope&) = delete;
        RuntimeCallScope(RuntimeCallScope&&) = delete;
        RuntimeCallScope& operator=(RuntimeCallScope&&) = delete;
        ~RuntimeCallScope() { flag = false; }
    } runtime_call_scope(in_runtime_call_);
    if (auto blocked = ir_typed_entry_blocked_result(context_.metrics))
        return *blocked;
    auto it = runtime_closures_.find(closure_id);
    if (it == runtime_closures_.end()) {
        return std::unexpected(
            Diagnostic{ErrorKind::InvalidClosure, "unknown IR closure in call_closure"});
    }
    auto& closure = it->second;
    // Issue #681 / #1513 / #1632: dual-check bridge_epoch + EnvFrame before
    // IR dispatch (mandated on all hot paths with apply/JIT).
    if (context_.evaluator &&
        ir_closure_needs_safe_fallback(closure, context_.evaluator, context_.metrics)) {
        // Issue #1632 AC metrics (parity with apply_closure / aura_closure_call).
        if (context_.metrics) {
            context_.metrics->stale_closure_prevented.fetch_add(1, std::memory_order_relaxed);
            context_.metrics->closure_epoch_mismatch_fallback.fetch_add(1,
                                                                        std::memory_order_relaxed);
            context_.metrics->compiler_live_closure_stale_prevented_total.fetch_add(
                1, std::memory_order_relaxed);
            context_.metrics->compiler_closure_safe_fallbacks.fetch_add(1,
                                                                        std::memory_order_relaxed);
        }
        // Issue #2569: soft-recover IR closures whose func body is still in
        // this module after an unrelated mutate:rebind / mark_define_dirty
        // global epoch bump. Top-level helpers (bump, hash telemetry) are
        // IR-define bound; without restamp they hard-fail while score rebinds.
        // Only restamp when the IR function is still present — cleared views
        // (func_id OOB / empty module) still refuse.
        if (closure.func_id < module_.functions.size()) {
            closure.bridge_epoch = context_.evaluator->current_bridge_epoch();
            const auto defuse = context_.evaluator->defuse_version();
            if (defuse != 0)
                closure.env_version = defuse;
            constexpr auto kNullEnv = std::numeric_limits<std::uint32_t>::max();
            if (closure.env_id != kNullEnv) {
                const auto eid = static_cast<EnvId>(closure.env_id);
                if (context_.evaluator->is_valid_env_id(eid))
                    context_.evaluator->refresh_stale_frame_in_walk(
                        eid, "ir_call_closure_soft_recover_2569");
            }
            if (context_.metrics)
                context_.metrics->live_closure_epoch_restamp_total.fetch_add(
                    1, std::memory_order_relaxed);
            // Fall through to IR dispatch with restamped epochs.
        } else {
            if (auto tw =
                    context_.evaluator->apply_closure(static_cast<ClosureId>(closure_id), args)) {
                // Issue #4624: a diagnostic the closure body RAISED comes
                // back as an error value; the IR face fails loudly with the
                // diagnostic instead of returning it as a value.
                if (types::is_error(*tw)) {
                    if (auto diag = context_.evaluator->take_raised_diagnostic())
                        return std::unexpected(std::move(*diag));
                }
                return *tw;
            }
            if (auto arity = take_ir_apply_arity(nullptr, context_.evaluator)) {
                // Issue #6362: catchable only under an open try; otherwise the
                // IR face must fail with the #4467 Diagnostic (CompilerService
                // / force-soa treat Ok(error-value) as success).
                if (context_.evaluator && arity->kind == ErrorKind::ArityMismatch &&
                    !ex_stack_.empty())
                    return ir_arity_error_value(*arity, context_.evaluator);
                return std::unexpected(std::move(*arity));
            }
            return std::unexpected(
                Diagnostic{ErrorKind::InvalidClosure,
                           "stale IR closure after mutation (bridge_epoch/env_version mismatch)"}
                    .with_suggestion("re-run (eval-current) after mutate"));
        }
    }
    if (context_.metrics && closure.bridge_epoch != 0)
        context_.metrics->bridge_epoch_hit_count_.fetch_add(1, std::memory_order_relaxed);
    if (closure.func_id >= module_.functions.size()) {
        return std::unexpected(
            Diagnostic{ErrorKind::IRCorruption, "invalid function id in IR closure"});
    }
    auto& callee_func = module_.functions[closure.func_id];
    // Issue #4467: user args only. closure.env is the capture prefix.
    if (auto arity = ir_user_arity_diag(nullptr, callee_func, args.size(), context_.evaluator)) {
        if (context_.evaluator && !ex_stack_.empty()) {
            (void)take_pending_user_arity();
            return ir_arity_error_value(*arity, context_.evaluator);
        }
        return std::unexpected(std::move(*arity));
    }
    // Issue #5421: the IR interpreter used to pass a dotted-rest slot the
    // argument as-is. Bind the trailing actual arguments as a pair list,
    // exactly like the tree walker and the #5222 JIT path.
    std::vector<EvalValue> packed_args;
    const auto user_args = ir_pack_rest_args(callee_func, args, context_.evaluator, &packed_args);
    std::vector<EvalValue> all_args;
    all_args.reserve(closure.env.size() + user_args.size());
    for (auto& ev : closure.env)
        all_args.push_back(ev);
    for (auto& a : user_args)
        all_args.push_back(a);
    if (context_.metrics) {
        context_.metrics->closure_calls_total.fetch_add(1, std::memory_order_relaxed);
        context_.metrics->closure_ir_calls.fetch_add(1, std::memory_order_relaxed);
    }
    ir_hot_record_call(callee_func);
    // Issue #5122: record the IR call context for the live CCT. No-op
    // unless AURA_BUS_CCT=1; the callee identity is its IR function name.
    aura::cct::Scope cct_scope(aura::cct::mix_name(callee_func.name), callee_func.id);
    // Reentrant: orch:parallel applies a lambda this same interpreter
    // minted while run_function still holds the outer frame. clear()
    // freed that frame; the outer pop_back then aborted.
    const auto base = call_stack_.size();
    // Issue #4620: frame locals are the callee's own slots.
    auto local_count = callee_func.local_count;
    call_stack_.push_back({.func = &callee_func,
                           .current_block = callee_func.entry_block,
                           .locals = std::vector<EvalValue>(local_count, make_void()),
                           .args = std::move(all_args),
                           .resume_instr = 0,
                           .is_top_level = true,
                           .result_slot = 0,
                           .ex_depth_at_entry = ex_stack_.size()});
    depth_exceeded_ = false;
    // Issue #5700: the tree walker pushes on apply. This arm covers an IR
    // body that calls a protected primitive without re-entering apply.
    struct IrPackageFrame {
        Evaluator* evaluator_ = nullptr;
        // Issue #5819: a refused push must not run the body as the caller's
        // package (fail closed, like the tree walker).
        bool exceeded = false;
        std::uint16_t frame_id = 0;
        explicit IrPackageFrame(Evaluator* evaluator, std::uint64_t closure_id) noexcept {
            if (evaluator == nullptr)
                return;
            frame_id = evaluator->package_frame_of_closure(closure_id);
            // Same package already running does not take another slot.
            const auto pushed = evaluator->push_package_frame_unless_same(frame_id);
            exceeded = pushed == Evaluator::PackagePush::DepthExceeded;
            if (pushed == Evaluator::PackagePush::Pushed)
                evaluator_ = evaluator;
        }
        ~IrPackageFrame() noexcept {
            if (evaluator_ != nullptr)
                evaluator_->pop_package_frame();
        }
        IrPackageFrame(const IrPackageFrame&) = delete;
        IrPackageFrame& operator=(const IrPackageFrame&) = delete;
    } ir_package_frame(context_.evaluator, closure_id);
    if (ir_package_frame.exceeded) {
        call_stack_.resize(base);
        Diagnostic diag{
            ErrorKind::InternalError,
            context_.evaluator->package_depth_exceeded_message(ir_package_frame.frame_id)};
        context_.evaluator->park_raised_diagnostic(diag);
        return std::unexpected(std::move(diag));
    }
    auto result = drain_call_stack(base);
    if (!result && depth_exceeded_) {
        // Issue #4620: the service's bridge (dispatch_ir_define_closure)
        // turns a call_closure failure into nullopt, so the tree-walker
        // would report "eval_flat: invalid closure" and lose the
        // reason. Park the depth message in the same channel the arity
        // error uses (#4467): eval_flat picks it up and reports the
        // real cause.
        depth_exceeded_ = false;
        set_pending_user_arity(std::format("recursion depth exceeded (>{})", ir_max_call_depth()));
    } else if (!result && context_.evaluator) {
        // Issue #4908 / #4909: same bridge, any other raised diagnostic
        // (effect-denied set-car! under Restricted + force-soa --load was
        // reported as "eval_flat: invalid closure").
        context_.evaluator->park_raised_diagnostic(result.error());
    }
    return result;
}
EvalResult IRInterpreter::call_closure_via_dispatch(std::uint64_t closure_id,
                                                    std::span<const EvalValue> args) {
    // Issue #4715: a JIT bridge call can name a closure this interpreter does
    // not own (another publish generation / binding). Hand it to the
    // service dispatcher, which resolves the owner and runs it under the
    // binding's ExecRunLock4765 (park-aware across fiber waits). A runtime
    // closure of this interpreter that the dispatcher does not own still
    // falls back to the local call below.
    if (context_.dispatch_closure_fn) {
        if (auto via = context_.dispatch_closure_fn(closure_id, args))
            return *via;
    }
    return call_closure(closure_id, args);
}
EvalResult IRInterpreter::execute_function(const IRFunction& func,
                                           std::span<const EvalValue> args) {
    if (auto blocked = ir_typed_entry_blocked_result(context_.metrics))
        return *blocked;
    // Issue #4620: frame locals are the function's own slots.
    auto local_count = func.local_count;
    std::vector<EvalValue> locals(local_count, make_void());
    std::vector<EvalValue> packed_args;
    const auto user_args = ir_pack_rest_args(func, args, context_.evaluator, &packed_args);
    ir_hot_record_call(func);
    auto result = run_function(func, locals, user_args);
    if (std::holds_alternative<EvalResult>(result))
        return std::get<EvalResult>(std::move(result));
    return std::unexpected(Diagnostic{ErrorKind::IRCorruption, "unexpected pending call"});
}
// Issue #4600 §2 (phase 2): see ir_executor.ixx header comment. Same
// frame/pop discipline as execute(): keep any frames a reentrant caller
// still owns (base = current depth), push the deopt frame, drain to base.
EvalResult IRInterpreter::resume_deopt_frame(const IRFunction& func, std::uint32_t block,
                                             std::size_t instr, std::vector<EvalValue> locals,
                                             std::span<const EvalValue> args) {
    if (auto blocked = ir_typed_entry_blocked_result(context_.metrics))
        return *blocked;
    if (func.blocks.empty())
        return std::unexpected(Diagnostic{ErrorKind::IRNoReturn, "empty function"});
    if (block >= func.blocks.size())
        return std::unexpected(
            Diagnostic{ErrorKind::IRCorruption, "deopt resume block out of range"});
    if (instr > func.blocks[block].instructions.size())
        return std::unexpected(
            Diagnostic{ErrorKind::IRCorruption, "deopt resume instr out of range"});
    // Pad with void (interpreter convention) beyond the spilled slots so
    // reads of not-yet-written slots match a fresh interpreter frame.
    const std::size_t want = static_cast<std::size_t>(func.local_count) + kBits64;
    if (locals.size() < want)
        locals.resize(want, make_void());
    const auto base = call_stack_.size();
    call_stack_.push_back({.func = &func,
                           .current_block = block,
                           .locals = std::move(locals),
                           .args = std::vector<EvalValue>(args.begin(), args.end()),
                           .resume_instr = instr,
                           .is_top_level = true,
                           .result_slot = 0,
                           .ex_depth_at_entry = ex_stack_.size()});
    return drain_call_stack(base);
}
namespace {
    struct IrFlow {
        enum class Kind { Fall, Cont, Next, Ret };
        Kind kind = Kind::Fall;
        std::variant<EvalResult, PendingCall> result{};
        static IrFlow fall() { return {}; }
        static IrFlow cont() {
            IrFlow f;
            f.kind = Kind::Cont;
            return f;
        }
        static IrFlow next() {
            IrFlow f;
            f.kind = Kind::Next;
            return f;
        }
        template <class T> static IrFlow ret_eval(T&& v) {
            IrFlow f;
            f.kind = Kind::Ret;
            f.result.emplace<EvalResult>(std::forward<T>(v));
            return f;
        }
        static IrFlow ret_pending(PendingCall call) {
            IrFlow f;
            f.kind = Kind::Ret;
            f.result.emplace<PendingCall>(std::move(call));
            return f;
        }
    };
    const char* ir_num_op_name(IROpcode op) {
        switch (op) {
            case IROpcode::Add:
                return "+";
            case IROpcode::Sub:
                return "-";
            case IROpcode::Mul:
                return "*";
            case IROpcode::Div:
                return "/";
            case IROpcode::Eq:
                return "=";
            case IROpcode::Lt:
                return "<";
            case IROpcode::Gt:
                return ">";
            case IROpcode::Le:
                return "<=";
            case IROpcode::Ge:
                return ">=";
            default:
                return "number";
        }
    }
    bool operand_is_number(const types::EvalValue& v) {
        return is_int(v) || is_float(v);
    }
    std::size_t ir_bad_operand_index(const types::EvalValue& a, const types::EvalValue& b) {
        return operand_is_number(a) ? std::size_t{2} : std::size_t{1};
    }
    std::uint8_t fb_lat(const EvalValue& v) {
        if (is_int(v))
            return feedback::kFixnum;
        if (is_float(v))
            return feedback::kFloat;
        return feedback::kOther;
    }
    feedback::ValueSample fb_value_sample(const EvalValue& v,
                                          const aura::compiler::Evaluator* ev) noexcept {
        feedback::ValueSample sample;
        if (is_int(v)) {
            sample.kind = feedback::kValKindFixnum;
            sample.word = static_cast<std::uint64_t>(v.val);
            return sample;
        }
        if (is_bool(v)) {
            sample.kind = feedback::kValKindBool;
            sample.word = static_cast<std::uint64_t>(v.val);
            return sample;
        }
        if (types::is_symbol(v)) {
            sample.kind = feedback::kValKindSymbol;
            sample.word = static_cast<std::uint64_t>(v.val);
            return sample;
        }
        if (is_string(v) && ev != nullptr) {
            const auto& text = ev->string_at(as_string_idx(v));
            if (text.size() <= feedback::kMaxValueStringLen) {
                std::uint64_t h = ::aura::compiler::hash::kFnvOffsetBasis;
                for (char ch : text) {
                    h ^= static_cast<unsigned char>(ch);
                    h *= ::aura::compiler::hash::kFnvPrime;
                }
                sample.kind = feedback::kValKindShortString;
                sample.word = h;
                sample.len = static_cast<std::uint16_t>(text.size());
            }
        }
        return sample;
    }
    feedback::CallTarget ir_feedback_call_target(std::uint32_t target_id,
                                                 const aura::ir::IRFunction& callee) noexcept {
        feedback::CallTarget target;
        target.id = target_id;
        target.unit = hotness::UnitKey{callee.hot_source_id, callee.hot_define_sym,
                                       callee.hot_source_node, callee.hot_body_id};
        std::string_view define_name = callee.name;
        if (auto hash = define_name.find('#'); hash != std::string_view::npos)
            define_name = define_name.substr(0, hash);
        if (!define_name.empty() && define_name != "__lambda__" && define_name != "__top__" &&
            define_name != "__self_placeholder__" && !define_name.starts_with("__")) {
            auto* word = ::aura::compiler::jit_assume::DefineVersions::instance().word(define_name);
            target.version_cell = &word->v;
            target.define_version = word->v.load(std::memory_order_acquire);
        }
        return target;
    }
    // Issue #5933: name the runtime shape a typed boundary saw. The
    // CastOp blame path used to print a generic "unknown" and then
    // replace the value with 0; the message must name both sides.
    const char* ir_value_type_name(const EvalValue& v) {
        if (is_int(v))
            return "Int";
        if (is_float(v))
            return "Float";
        if (is_string(v))
            return "String";
        if (is_bool(v))
            return "Bool";
        if (is_void(v))
            return "Void";
        if (is_pair(v))
            return "Pair";
        if (is_vector(v))
            return "Vector";
        if (is_closure(v))
            return "Closure";
        if (is_primitive(v))
            return "Primitive";
        if (is_hash(v))
            return "Hash";
        if (is_error(v))
            return "Error";
        return "Value";
    }
    // Issue #5933: format the blame location carried by CastOp ops[3]
    // (line << 16 | col). 0 means the lowering had no source span.
    std::string ir_cast_blame_suffix(std::uint32_t blame_loc) {
        if (blame_loc == 0)
            return {};
        auto line = (blame_loc >> kBits16) & 0xFFFFu;
        auto col = blame_loc & 0xFFFFu;
        return std::format(" at {}:{}", line, col);
    }
    // Issue #5933: a full numeric string, not a prefix. `std::stoll`
    // accepted "12abc" and the old conversion silently produced 12 (or 0
    // on failure); the checked boundary only accepts what `string->number`
    // would.
    bool ir_parse_int_text(std::string_view text, std::int64_t& out) {
        if (text.empty())
            return false;
        auto first = text.data();
        auto last = first + text.size();
        auto res = std::from_chars(first, last, out);
        return res.ec == std::errc{} && res.ptr == last;
    }
    bool ir_parse_float_text(std::string_view text, double& out) {
        if (text.empty())
            return false;
        auto first = text.data();
        auto last = first + text.size();
        auto res = std::from_chars(first, last, out);
        return res.ec == std::errc{} && res.ptr == last;
    }
    // References to the interpreter state run_function is stepping. The
    // references are the private members; the pointer-to-member for the
    // effect-deny diagnostic is formed inside the member function.
    struct IrFnState {
        using Deny = std::optional<Diagnostic> (IRInterpreter::*)(const EvalValue&) const;
        IRInterpreter& self;
        Deny deny;
        const aura::ir::IRModule& module;
        IRContext& context;
        CompilerMetrics* metrics;
        bool strict_mode;
        std::deque<ExecFrame>& call_stack;
        std::vector<ExHandler>& ex_stack;
        std::unordered_map<std::uint64_t, IRClosure>& runtime_closures;
        std::unordered_set<std::uint64_t>& runtime_minted_ids;
        std::unordered_map<std::uint32_t, std::uint64_t>& empty_env_closure_by_func;
        std::unordered_map<std::uint32_t, EvalValue>& const_string_cache;
        std::unordered_map<std::uint32_t, EvalValue>& const_keyword_cache;
        std::unordered_map<std::uint32_t, EvalValue>& const_symbol_cache;
        std::vector<std::vector<std::uint8_t>>& escape_maps;
        std::uint64_t& next_linear_id;
        std::vector<EvalValue>& cell_heap;
        std::uint64_t& next_cell_id;
        bool& in_runtime_call;
        std::uint32_t& allocs_since_reclaim;
        const IRFunction* func = nullptr;
        std::vector<EvalValue>* locals = nullptr;
        std::int64_t coerce_i(const types::EvalValue& v) const {
            if (is_int(v))
                return as_int(v);
            if (is_float(v))
                return static_cast<std::int64_t>(as_float(v));
            return 0;
        }
        double coerce_f(const types::EvalValue& v) const {
            if (is_float(v))
                return as_float(v);
            if (is_int(v))
                return static_cast<double>(as_int(v));
            return 0.0;
        }
        std::string_view string_text_of(const types::EvalValue& v) const {
            if (!is_string(v))
                return {};
            const auto idx = as_string_idx(v);
            auto& prim_heap = context.primitives.string_heap();
            if (idx < prim_heap.size())
                return prim_heap[idx];
            return {};
        }
        bool store_num_mismatch(std::uint32_t slot, const types::EvalValue& v, std::string_view op,
                                std::size_t arg_index, const IRInstruction* at) const {
            if (is_error(v) && !is_string(v)) {
                (*locals)[slot] = v;
                return true;
            }
            auto detail = aura::compiler::pure::numeric_type_mismatch_detail(v, string_text_of(v));
            detail += aura::compiler::pure::numeric_type_mismatch_op_suffix(op, arg_index);
            if (!is_error(v) &&
                !(context.evaluator && context.evaluator->require_failure_is_diagnostic()))
                std::println(std::cerr, "error: {}", detail);
            if (!context.evaluator)
                return false;
            (*locals)[slot] = context.evaluator->make_arith_type_error(detail);
            ir_note_producer(at, context.evaluator, &module, func, (*locals)[slot]);
            return true;
        }
    };
    // Issue #5935: ownership violations are error VALUES (catchable by
    // try/catch), never a stderr line plus 0. The message names the op and
    // the violation family; callers still bump the existing counters.
    static types::EvalValue linear_violation_error(IrFnState& st, std::string msg) {
        if (st.context.evaluator)
            return st.context.evaluator->make_typed_error(msg, aura::diag::ErrorKind::TypeError);
        return types::make_error(0);
    }
    static IrFlow ir_exec_arith(IrFnState& st, const IRFunction& func,
                                std::vector<EvalValue>& locals, const IRInstruction& instr,
                                std::uint32_t& current, std::size_t ii, feedback::Recorder& fb) {
        auto& ops = instr.operands;
        auto& a = locals[ops[1]];
        auto& b = locals[ops[2]];
        // Issue #4461: integer zero stores an error value and continues.
        // No evaluator (bare executor) keeps the diagnostic. Never 0.
        auto int_div_zero = [&]() -> bool {
            if (!st.context.evaluator)
                return false;
            locals[ops[0]] = st.context.evaluator->make_div_zero_error();
            return true;
        };
        // Issue #2259: pure tag tests (zero atomic) + dual-fixnum
        // fast path — single expected branch for pure arithmetic.
        const bool a_int = is_int(a);
        const bool b_int = is_int(b);
        if (a_int && b_int) {
            const auto ai = as_int(a);
            const auto bi = as_int(b);
            switch (instr.opcode) {
                case IROpcode::Add:
                case IROpcode::Sub:
                case IROpcode::Mul: {
                    // Issue #4462: checked int64, then the fixnum domain.
                    // A result in [2^62, 2^63) or at/below the float bias
                    // promotes. Signed overflow is not a wrapped integer.
                    std::int64_t next = 0;
                    const bool ov =
                        instr.opcode == IROpcode::Add   ? __builtin_add_overflow(ai, bi, &next)
                        : instr.opcode == IROpcode::Sub ? __builtin_sub_overflow(ai, bi, &next)
                                                        : __builtin_mul_overflow(ai, bi, &next);
                    if (ov || !fits_fixnum(next)) {
                        // Issue #4482 / #5558: fixnum overflow is an error,
                        // not a float, and the cause names the overflow.
                        locals[ops[0]] = st.context.evaluator
                                             ? st.context.evaluator->make_fixnum_overflow_error()
                                             : types::make_error(0);
                    } else {
                        locals[ops[0]] = make_int(next);
                    }
                    break;
                }
                case IROpcode::Div: {
                    if (bi == 0) {
                        if (int_div_zero())
                            break;
                        return IrFlow::ret_eval(std::unexpected(
                            Diagnostic{ErrorKind::DivisionByZero, "division by zero"}
                                .with_suggestion("use a non-zero denominator")));
                    }
                    locals[ops[0]] = make_int(ai / bi);
                    break;
                }
                default:
                    break;
            }
            return IrFlow::cont();
        }
        // Issue #4463: a bool, string, pair, or vector is not an operand.
        if (!operand_is_number(a) || !operand_is_number(b)) {
            const auto& bad = operand_is_number(a) ? b : a;
            // Issue #4855: name the operation and the failing operand.
            const auto bad_index = ir_bad_operand_index(a, b);
            if (!st.store_num_mismatch(ops[0], bad, ir_num_op_name(instr.opcode), bad_index,
                                       &instr)) {
                return IrFlow::ret_eval(std::unexpected(Diagnostic{
                    ErrorKind::TypeError, aura::compiler::pure::numeric_type_mismatch_detail(
                                              bad, st.string_text_of(bad)) +
                                              aura::compiler::pure::numeric_type_mismatch_op_suffix(
                                                  ir_num_op_name(instr.opcode), bad_index)}));
            }
            return IrFlow::cont();
        }
        const bool fl = is_float(a) || is_float(b);
        switch (instr.opcode) {
            case IROpcode::Add:
            case IROpcode::Sub:
            case IROpcode::Mul: {
                if (fl) {
                    const double da = st.coerce_f(a);
                    const double db = st.coerce_f(b);
                    const double dr = instr.opcode == IROpcode::Add   ? da + db
                                      : instr.opcode == IROpcode::Sub ? da - db
                                                                      : da * db;
                    locals[ops[0]] = make_float(dr);
                    break;
                }
                const auto x = st.coerce_i(a);
                const auto y = st.coerce_i(b);
                std::int64_t next = 0;
                const bool ov = instr.opcode == IROpcode::Add ? __builtin_add_overflow(x, y, &next)
                                : instr.opcode == IROpcode::Sub
                                    ? __builtin_sub_overflow(x, y, &next)
                                    : __builtin_mul_overflow(x, y, &next);
                if (ov || !fits_fixnum(next)) {
                    // Issue #4482 / #5558: same overflow error as the fast path.
                    locals[ops[0]] = st.context.evaluator
                                         ? st.context.evaluator->make_fixnum_overflow_error()
                                         : types::make_error(0);
                } else {
                    locals[ops[0]] = make_int(next);
                }
                break;
            }
            case IROpcode::Div: {
                if (fl) {
                    // Issue #4461: IEEE. 1.0/0.0 is +inf, 0.0/0.0 is nan.
                    locals[ops[0]] = make_float(st.coerce_f(a) / st.coerce_f(b));
                } else {
                    auto y = st.coerce_i(b);
                    if (y == 0) {
                        if (!int_div_zero())
                            return IrFlow::ret_eval(std::unexpected(
                                Diagnostic{ErrorKind::DivisionByZero, "division by zero"}
                                    .with_suggestion("use a non-zero denominator")));
                    } else {
                        locals[ops[0]] = make_int(st.coerce_i(a) / y);
                    }
                }
                break;
            }
            default:
                break;
        }
        // Issue #4568: operand lattice + overflow hint. Off after warmup.
        if (fb.on) {
            const bool ov =
                operand_is_number(a) && operand_is_number(b) && is_error(locals[ops[0]]);
            feedback::note_arith(fb.row,
                                 feedback::site_of(fb, {current, static_cast<std::uint32_t>(ii)}),
                                 {fb_lat(a), fb_lat(b)}, ov);
        }
        return IrFlow::cont(); // next instruction
    }
    static IrFlow ir_exec_const(IrFnState& st, const IRFunction& func,
                                std::vector<EvalValue>& locals, std::span<const EvalValue> args,
                                const IRInstruction& instr, std::uint32_t& current, std::size_t ii,
                                feedback::Recorder& fb) {
        auto& ops = instr.operands;
        switch (instr.opcode) {
            case IROpcode::ConstI64: {
                std::int64_t val = (static_cast<std::int64_t>(ops[2]) << kBits32) | ops[1];
                // Issue #4462: a literal outside the fixnum domain is a float.
                locals[ops[0]] = make_int_or_promote(val);
                break;
            }
            case IROpcode::ConstF64: {
                std::uint64_t bits = static_cast<std::uint64_t>(ops[1]) |
                                     (static_cast<std::uint64_t>(ops[2]) << kBits32);
                double val = std::bit_cast<double>(bits);
                locals[ops[0]] = make_float(val);
                break;
            }
            case IROpcode::ConstString: {
                // Issue #2573: intern by module string_pool index.
                // Previously every execution pushed a new copy into
                // prim_heap + string_heap_ → O(iterations) growth for
                // (display "lit") in IR-path loops. Same pool index ⇒
                // same content for this st.module; reuse first materialize.
                // Issue #4321: operands[2]==1 is a keyword literal.
                const std::uint32_t pool_idx = ops[1];
                // Issue #4727: operands[2]==2 is a symbol atom (the
                // tree-walker's datum shape); 1 is a keyword. Both intern
                // by NAME, which is what makes identity survive the pool
                // that produced the text.
                if (ops[2] == 2) {
                    if (auto cit = st.const_symbol_cache.find(pool_idx);
                        cit != st.const_symbol_cache.end()) {
                        locals[ops[0]] = cit->second;
                        break;
                    }
                    EvalValue val = make_void();
                    if (st.context.evaluator) {
                        std::string_view content;
                        if (pool_idx < st.module.string_pool.size())
                            content = st.module.string_pool[pool_idx];
                        val = st.context.evaluator->intern_symbol(content);
                    }
                    st.const_symbol_cache.emplace(pool_idx, val);
                    locals[ops[0]] = val;
                    break;
                }
                if (ops[2] != 0) {
                    if (auto cit = st.const_keyword_cache.find(pool_idx);
                        cit != st.const_keyword_cache.end()) {
                        locals[ops[0]] = cit->second;
                        break;
                    }
                    EvalValue val = make_void();
                    if (st.context.evaluator) {
                        std::string_view content;
                        if (pool_idx < st.module.string_pool.size())
                            content = st.module.string_pool[pool_idx];
                        val = st.context.evaluator->intern_keyword(content);
                    }
                    st.const_keyword_cache.emplace(pool_idx, val);
                    locals[ops[0]] = val;
                    break;
                }
                // A string literal that is the empty string is immutable and
                // has exactly one representation in the evaluator heap: slot 0
                // (minted at evaluator construction, never reclaimed). Sharing
                // it avoids minting a fresh reclaimable empty slot for every
                // evaluation; a reclaim/GC between the mint and the use could
                // otherwise recycle that slot and turn the value into arbitrary
                // later text (#5431).
                if (pool_idx < st.module.string_pool.size() &&
                    st.module.string_pool[pool_idx].empty()) {
                    locals[ops[0]] = make_string(0);
                    break;
                }
                if (auto cit = st.const_string_cache.find(pool_idx);
                    cit != st.const_string_cache.end()) {
                    // Issue #4608: the reclaim may have released the
                    // slot (and the next mint re-used it) — validate
                    // the content before handing the cached value out
                    // and re-materialize when it changed. (The IR's
                    // own sweep keeps the cache in its roots; a
                    // tree-walker sweep nested inside this IR run
                    // does not see it.)
                    auto& prim_heap = st.context.primitives.string_heap();
                    const std::string content = (pool_idx < st.module.string_pool.size())
                                                    ? st.module.string_pool[pool_idx]
                                                    : std::string{};
                    const auto cached_idx = as_string_idx(cit->second);
                    if (cached_idx < prim_heap.size() && prim_heap[cached_idx] == content) {
                        locals[ops[0]] = cit->second;
                        break;
                    }
                    const auto fresh = prim_heap.mint(content);
                    cit->second = make_string(fresh);
                    locals[ops[0]] = cit->second;
                    break;
                }
                // First hit: materialize the literal in the evaluator's
                // string heap — the only string store (Issue #4608: the
                // IR keeps no index-parallel mirror, so a reclaimed and
                // re-used slot can never leave a stale copy behind).
                auto& prim_heap = st.context.primitives.string_heap();
                const std::string content = (pool_idx < st.module.string_pool.size())
                                                ? st.module.string_pool[pool_idx]
                                                : std::string{};
                // Issue #4543: the evaluator heap only grows via mint()
                // (locked, returns the real index).
                const auto idx = prim_heap.mint(content);
                auto val = make_string(idx);
                st.const_string_cache.emplace(pool_idx, val);
                locals[ops[0]] = val;
                break;
            }
            case IROpcode::Local:
                // Issue #4588: operands[2]==1 unwraps an Error to the
                // cause the tree walker binds in catch. The flag is
                // outside Local's operand_count, so DCE does not
                // treat it as a slot. A plain copy leaves it 0.
                if (ops[2] == 1 && st.context.evaluator)
                    locals[ops[0]] = st.context.evaluator->error_cause_value(locals[ops[1]]);
                else
                    locals[ops[0]] = locals[ops[1]];
                break;
            case IROpcode::Arg: {
                // Issue #4568/#6026: user-arg lattice + value profile.
                const EvalValue& av = ops[1] < args.size() ? args[ops[1]] : make_void();
                const auto lat = fb_lat(av);
                const auto sample = fb_value_sample(av, st.context.evaluator);
                if (fb.on)
                    feedback::note_arg(
                        fb.row, feedback::site_of(fb, {current, static_cast<std::uint32_t>(ii)}),
                        {ops[1], fb.free_count, lat}, &sample);
                else if (fb.arg_row)
                    feedback::note_arg_profile(fb.arg_row, {ops[1], fb.free_count, lat}, &sample);
                // Issue #4439: bind the caller value unchanged. A negative
                // fixnum is that integer. Define and let emit NewCell, and
                // st.next_cell_id starts at 1, so one cell makes
                // st.cell_heap.size()==2. Treating make_int(-(slot+1)) as a
                // cell loaded locals[slot], still void, and bound logical
                // -1 and -2 as (). Cell captures arrive via Capture.
                if (ops[1] < args.size())
                    locals[ops[0]] = args[ops[1]];
                else
                    locals[ops[0]] = make_void();
                break;
            }
            default:
                break;
        }
        return IrFlow::fall();
    }
    static IrFlow ir_exec_compare(IrFnState& st, const IRFunction& func,
                                  std::vector<EvalValue>& locals, std::span<const EvalValue> args,
                                  const IRInstruction& instr, std::uint32_t& current,
                                  std::size_t ii, feedback::Recorder& fb) {
        auto& ops = instr.operands;
        switch (instr.opcode) {
            case IROpcode::Eq: {
                if (fb.on)
                    feedback::note_cmp(
                        fb.row, feedback::site_of(fb, {current, static_cast<std::uint32_t>(ii)}),
                        {fb_lat(locals[ops[1]]), fb_lat(locals[ops[2]])});
                // Content-aware equality (not just raw pointer comparison).
                // ops[3] == 1 is numeric `=` (Issue #4463). eq?/eqv? keep
                // ops[3] == 0 and stay identity.
                auto& a = locals[ops[1]];
                auto& b = locals[ops[2]];
                auto to_val = [](const EvalValue& v) -> double {
                    if (is_float(v))
                        return as_float(v);
                    if (is_int(v))
                        return static_cast<double>(as_int(v));
                    return 0.0;
                };
                if (ops[3] != 0) {
                    if (!operand_is_number(a) || !operand_is_number(b)) {
                        const auto& bad = operand_is_number(a) ? b : a;
                        // Issue #4855: name the operation and the operand.
                        const auto bad_index = ir_bad_operand_index(a, b);
                        if (!st.store_num_mismatch(ops[0], bad, ir_num_op_name(instr.opcode),
                                                   bad_index, &instr)) {
                            return IrFlow::ret_eval(std::unexpected(Diagnostic{
                                ErrorKind::TypeError,
                                aura::compiler::pure::numeric_type_mismatch_detail(
                                    bad, st.string_text_of(bad)) +
                                    aura::compiler::pure::numeric_type_mismatch_op_suffix(
                                        ir_num_op_name(instr.opcode), bad_index)}));
                        }
                        break;
                    }
                    locals[ops[0]] = make_bool(to_val(a) == to_val(b));
                    break;
                }
                // Float comparison
                if (is_float(a) || is_float(b)) {
                    locals[ops[0]] = make_bool(to_val(a) == to_val(b));
                    break;
                }
                // String comparison by content
                if (is_string(a) && is_string(b)) {
                    locals[ops[0]] =
                        make_bool(eq_str_content(a, b, st.context.primitives.string_heap()));
                    break;
                }
                // Pair/list: fall back to raw equality (no pairs_ access here)
                if (is_pair(a) && is_pair(b)) {
                    locals[ops[0]] = make_bool(a == b);
                    break;
                }
                // Default: raw EvalValue comparison
                locals[ops[0]] = make_bool(a == b);
                break;
            }
            case IROpcode::Lt:
            case IROpcode::Gt:
            case IROpcode::Le:
            case IROpcode::Ge: {
                if (fb.on)
                    feedback::note_cmp(
                        fb.row, feedback::site_of(fb, {current, static_cast<std::uint32_t>(ii)}),
                        {fb_lat(locals[ops[1]]), fb_lat(locals[ops[2]])});
                auto& a = locals[ops[1]];
                auto& b = locals[ops[2]];
                if (!operand_is_number(a) || !operand_is_number(b)) {
                    const auto& bad = operand_is_number(a) ? b : a;
                    // Issue #4855: name the operation and the operand.
                    const auto bad_index = ir_bad_operand_index(a, b);
                    if (!st.store_num_mismatch(ops[0], bad, ir_num_op_name(instr.opcode), bad_index,
                                               &instr)) {
                        return IrFlow::ret_eval(std::unexpected(
                            Diagnostic{ErrorKind::TypeError,
                                       aura::compiler::pure::numeric_type_mismatch_detail(
                                           bad, st.string_text_of(bad)) +
                                           aura::compiler::pure::numeric_type_mismatch_op_suffix(
                                               ir_num_op_name(instr.opcode), bad_index)}));
                    }
                    break;
                }
                auto to_val = [](const EvalValue& v) -> double {
                    return is_float(v) ? as_float(v) : static_cast<double>(as_int(v));
                };
                const double da = to_val(a);
                const double db = to_val(b);
                const bool cmp = instr.opcode == IROpcode::Lt   ? da < db
                                 : instr.opcode == IROpcode::Gt ? da > db
                                 : instr.opcode == IROpcode::Le ? da <= db
                                                                : da >= db;
                locals[ops[0]] = make_bool(cmp);
                break;
            }
            case IROpcode::And:
                // Issue #4491: Scheme and/or return an operand.
                locals[ops[0]] = is_truthy(locals[ops[1]]) ? locals[ops[2]] : locals[ops[1]];
                break;
            case IROpcode::Or:
                locals[ops[0]] = is_truthy(locals[ops[1]]) ? locals[ops[1]] : locals[ops[2]];
                break;
            case IROpcode::Not:
                locals[ops[0]] = make_bool(!is_truthy(locals[ops[1]]));
                break;
            default:
                break;
        }
        return IrFlow::fall();
    }
    static IrFlow ir_exec_cast(IrFnState& st, const IRFunction& func,
                               std::vector<EvalValue>& locals, std::span<const EvalValue> args,
                               const IRInstruction& instr, std::uint32_t& current, std::size_t ii,
                               feedback::Recorder& fb) {
        auto& ops = instr.operands;
        switch (instr.opcode) {
            case IROpcode::CastOp: {
                // Issue #4667: per-op readiness re-sample. The #3224
                // entry grant is entry-only: a mid-function
                // densify/steal invalidates it, so a CastOp that
                // runs after the flip is denied via the readiness
                // path instead of riding the entry-era grant. Same
                // face as the entry gate + the Move/Drop face; the
                // refusal bumps the existing
                // g_linear_fast_path_elide_blocked_production_total
                // (no new counter). Soft / Off: zero-cost.
                if (!ir_per_op_typed_entry_readiness_ok()) {
                    if (st.context.metrics)
                        st.context.metrics->linear_post_mutate_force_rollback_total.fetch_add(
                            1, std::memory_order_relaxed);
                    return IrFlow::ret_eval(std::unexpected(
                        Diagnostic{ErrorKind::TypeError, "commit-readiness-refused"}));
                }
                // CastOp: result_slot=ops[0], value_slot=ops[1], type_tag=ops[2]
                // ops[3] = blame_loc packed (line<<16)|col (or 0)
                // instr.type_id = blame_node (AST NodeId for error reporting)
                // type_tag: 0=Int, 1=String, 2=Bool, 3=Dynamic, 4=Float
                // Issue #687: identity-cast fast-path. If the
                // narrowing pass already proved source type
                // matches target type, or if the source value
                // is already of the target type at runtime,
                // skip the cast entirely (Local copy). Pre-#687
                // the interpreter always went through the
                // 7-branch switch even for identity casts,
                // costing 4-6 cycles per no-op. Matches the JIT
                // fast-path at aura_jit.cpp:1435-1438.
                if (ops[2] == 3) {
                    // Dynamic target (type_tag == 3 = passthrough).
                    // The CastOp default case is just `locals[ops[0]] = val`,
                    // so do that directly. Bumps zero-overhead_savings
                    // counter (the runtime version of the eliminated_cast_count).
                    locals[ops[0]] = locals[ops[1]];
                    if (st.metrics) {
                        st.metrics->dead_coercion_post_mutate_elim_hits_total.fetch_add(
                            1, std::memory_order_relaxed);
                        st.metrics->dead_coercion_elision_runtime_check_savings_total.fetch_add(
                            1, std::memory_order_relaxed);
                    }
                    break;
                }
                auto& val = locals[ops[1]];
                auto blame_loc = ops[3];
                // Issue #5933: type_tag values 8..15 are the strict
                // (checked, no conversion) form of 0..7. Typed parameter
                // slots and annotation boundaries lower to the strict
                // form; an explicit (cast e T) keeps the conversion tag.
                const bool strict = ops[2] >= 8;
                const std::uint32_t type_tag = strict ? ops[2] - 8 : ops[2];
                // Issue #4608: the evaluator's string heap is the only
                // string store (the IR keeps no index-parallel mirror).
                auto& prim_heap = st.context.primitives.string_heap();
                // Issue #5933: a failed check is a TypeError value that
                // names both sides and the source span. The old path
                // printed a warning and stored 0 (Int) / 0.0 (Float).
                auto cast_fail = [&](const char* expected) -> IrFlow {
                    std::string msg = std::string("runtime type mismatch: expected ") + expected +
                                      ", got " + ir_value_type_name(val) + " — blame: caller" +
                                      ir_cast_blame_suffix(blame_loc);
                    EvalValue err =
                        st.context.evaluator
                            ? st.context.evaluator->make_typed_error(msg, ErrorKind::TypeError)
                            : make_error(0);
                    locals[ops[0]] = err;
                    return IrFlow::ret_eval(std::move(err));
                };
                switch (type_tag) {
                    case 0: { // Int
                        if (is_int(val)) {
                            locals[ops[0]] = val;
                            break;
                        }
                        if (strict)
                            return cast_fail("Int");
                        if (is_string(val)) {
                            auto idx = as_string_idx(val);
                            std::int64_t parsed = 0;
                            if (idx >= prim_heap.size() ||
                                !ir_parse_int_text(prim_heap.view_at(idx), parsed))
                                return cast_fail("Int");
                            locals[ops[0]] = make_int_or_promote(parsed);
                        } else if (is_bool(val)) {
                            locals[ops[0]] = make_int(as_bool(val) ? 1 : 0);
                        } else if (is_float(val)) {
                            const double d = as_float(val);
                            if (!std::isfinite(d) || d < -9223372036854775808.0 ||
                                d >= 9223372036854775808.0)
                                return cast_fail("Int");
                            locals[ops[0]] = make_int_or_promote(static_cast<std::int64_t>(d));
                        } else {
                            return cast_fail("Int");
                        }
                        break;
                    }
                    case 1: { // String
                        if (is_string(val)) {
                            locals[ops[0]] = val;
                            break;
                        }
                        if (strict)
                            return cast_fail("String");
                        // Issue #4608: the coerced string goes into the
                        // evaluator's string heap (the only string store),
                        // so a dropped coercion is reclaimable and a
                        // re-used slot never leaves a stale copy behind.
                        if (is_int(val)) {
                            auto s = std::to_string(as_int(val));
                            locals[ops[0]] = make_string(prim_heap.mint(std::move(s)));
                        } else if (is_bool(val)) {
                            auto s = as_bool(val) ? "#t" : "#f";
                            locals[ops[0]] = make_string(prim_heap.mint(std::move(s)));
                        } else if (is_float(val)) {
                            auto s = std::to_string(as_float(val));
                            locals[ops[0]] = make_string(prim_heap.mint(std::move(s)));
                        } else {
                            return cast_fail("String");
                        }
                        break;
                    }
                    case 2: { // Bool
                        if (is_bool(val)) {
                            locals[ops[0]] = val;
                        } else if (strict) {
                            return cast_fail("Bool");
                        } else {
                            locals[ops[0]] = make_bool(is_truthy(val));
                        }
                        break;
                    }
                    case 4: { // Float
                        if (is_float(val)) {
                            locals[ops[0]] = val;
                            break;
                        }
                        if (strict)
                            return cast_fail("Float");
                        if (is_int(val)) {
                            locals[ops[0]] = make_float(static_cast<double>(as_int(val)));
                        } else if (is_string(val)) {
                            auto idx = as_string_idx(val);
                            double parsed = 0.0;
                            if (idx >= prim_heap.size() ||
                                !ir_parse_float_text(prim_heap.view_at(idx), parsed))
                                return cast_fail("Float");
                            locals[ops[0]] = make_float(parsed);
                        } else if (is_bool(val)) {
                            locals[ops[0]] = make_float(as_bool(val) ? 1.0 : 0.0);
                        } else {
                            return cast_fail("Float");
                        }
                        break;
                    }
                    default: // Dynamic / unknown: pass through
                        locals[ops[0]] = val;
                        break;
                }
                break;
            }
            default:
                break;
        }
        return IrFlow::fall();
    }
    static IrFlow ir_exec_control(IrFnState& st, const IRFunction& func,
                                  std::vector<EvalValue>& locals, std::span<const EvalValue> args,
                                  const IRInstruction& instr, std::uint32_t& current,
                                  std::size_t ii, feedback::Recorder& fb) {
        auto& ops = instr.operands;
        switch (instr.opcode) {
            case IROpcode::Branch:
                // Issue #4493: an error value in a test position (e.g.
                // (< i #f)) is not "true": the error propagates as the
                // function's result instead of running the consequent.
                if (is_error(locals[ops[0]]))
                    return IrFlow::ret_eval(locals[ops[0]]);
                {
                    const bool taken = is_truthy(locals[ops[0]]);
                    const auto dest = taken ? ops[1] : ops[2];
                    if (dest <= current)
                        ir_hot_record_backedge(func); // Issue #6025
                    if (fb.on) {
                        feedback::note_branch(
                            fb.row,
                            feedback::site_of(fb, {current, static_cast<std::uint32_t>(ii)}),
                            taken);
                        if (dest <= current)
                            feedback::note_back(fb);
                    }
                    current = dest;
                }
                return IrFlow::next();
            // Issue #61 Iter 3: lazy-deopt guard. Compares the
            // runtime shape of ops[1] against the expected
            // shape (ops[2]). Writes 1 to ops[0] on match, 0 on
            // mismatch. The branch instruction that follows the
            // guard in the IR takes the mismatch to ops[3] (the
            // generic-trampoline block).
            case IROpcode::GuardShape: {
                if (st.context.evaluator)
                    (void)st.context.evaluator->current_bridge_epoch();
                if (instr.linear_ownership_state != 0)
                    record_linear_jit_safety(st.metrics, IROpcode::GuardShape);
                // Issue #684: deopt when SoA instruction_dirty_ says stale.
                if (st.context.is_instruction_dirty_fn &&
                    (instr.linear_ownership_state != 0 || instr.narrow_evidence != 0) &&
                    st.context.is_instruction_dirty_fn(current, ii)) {
                    record_linear_runtime_safety(st.metrics, true);
                    if (st.metrics) {
                        st.metrics->deopt_count.fetch_add(1, std::memory_order_relaxed);
                        st.metrics->irsoa_cache_miss_reduction.fetch_add(1,
                                                                         std::memory_order_relaxed);
                    }
                    locals[ops[0]] = types::make_bool(false);
                    break;
                }
                auto& val = locals[ops[1]];
                auto expected = static_cast<std::uint32_t>(ops[2]);
                // Issue #149 Phase 4: when occurrence-narrowing
                // has produced the branch's type statically
                // (narrow_evidence != 0 on the GuardShape
                // instruction), trust the narrowed type over
                // the runtime shape check. This is the hit-
                // rate improvement the issue calls for: a
                // narrowed value like (number? x) → Int
                // skips the generic shape check (which would
                // say "Dynamic" and deopt) and accepts the
                // specialized path. The check is conservative
                // (only enabled when narrow_evidence is set,
                // which today is 0 at every instruction), so
                // no behavior change until lowering starts
                // populating narrow_evidence from real type
                // info (Phase 2 follow-up).
                if (instr.narrow_evidence != 0) {
                    // Narrowed: trust the inferred type
                    // implicitly. (The current interpreter
                    // doesn't track the narrowed type per-
                    // instruction; a follow-up adds a parallel
                    // type-table. For now, we just skip the
                    // shape check, accepting all narrowed
                    // values — equivalent to saying "the JIT
                    // can fast-path this".)
                    if (st.metrics) {
                        st.metrics->coercion_narrow_evidence_hits_total.fetch_add(
                            1, std::memory_order_relaxed);
                    }
                    locals[ops[0]] = types::make_bool(true);
                    break;
                }
                auto actual = runtime_shape_of(val);
                // Issue #638: enforce linear_ownership_state on
                // GuardShape when post-mutate shape may be stale.
                if (instr.linear_ownership_state != 0) {
                    record_linear_runtime_safety(st.metrics, actual != expected);
                }
                if (actual != expected) {
                    // Issue #62 Iter 1: increment the global
                    // deopt counter so --evo-explain can report it.
                    // Thread-safe via the atomic on the metrics
                    // struct.
                    if (st.metrics) {
                        st.metrics->deopt_count.fetch_add(1, std::memory_order_relaxed);
                    }
                    // Issue #744: GuardShape mismatch → speculative win lost.
                    aura::compiler::shape_jit_pass::record_speculative_win_lost();
                    // Issue #62 Iter 2: structured JSON log.
                    // Gated by AURA_OBS_LOG=1 (independent of the
                    // human-readable kDeoptTrace form).
                    const char* fn_name = "?";
                    if (st.module.functions.size() > 0 && func.id < st.module.functions.size())
                        fn_name = st.module.functions[func.id].name.c_str();
                    log_event_deopt(fn_name, expected, static_cast<std::uint32_t>(actual), ops[3]);
                    if (kDeoptTrace) {
                        // Human-readable form (legacy)
                        std::fprintf(stderr,
                                     "[deopt] %s: shape mismatch (expected=%u actual=%u) "
                                     "→ deopt to generic block %u\n",
                                     fn_name, expected, actual, ops[3]);
                    }
                }
                locals[ops[0]] =
                    (actual == expected) ? types::make_bool(true) : types::make_bool(false);
                break;
            }
            case IROpcode::Jump:
                if (ops[0] <= current)
                    ir_hot_record_backedge(func); // Issue #6025
                if (fb.on && ops[0] <= current)
                    feedback::note_back(fb);
                current = ops[0];
                return IrFlow::next();
            default:
                break;
        }
        return IrFlow::fall();
    }
    static IrFlow ir_exec_data(IrFnState& st, const IRFunction& func,
                               std::vector<EvalValue>& locals, std::span<const EvalValue> args,
                               const IRInstruction& instr, std::uint32_t& current, std::size_t ii,
                               feedback::Recorder& fb) {
        auto& ops = instr.operands;
        switch (instr.opcode) {
            case IROpcode::MakePair: {
                // Allocate pair via evaluator's cons (stores in pairs_ for
                // format_value/display to find), then also register in
                // g_pair_slots for arena/heap access by JIT runtime.
                auto pfn = st.context.primitives.lookup("cons");
                if (pfn) {
                    // Issue #5735: consult 3-tier escape map & runtime site feedback.
                    // Escape or feedback-bypassed sites bypass the request arena so
                    // always-escaping pairs allocate directly in the shared heap.
                    aura::escape::EscapeTier pair_tier = aura::escape::EscapeTier::Escape;
                    if (aura::escape::escape_enabled() && g_use_arena &&
                        func.id < st.escape_maps.size() &&
                        ops[0] < st.escape_maps[func.id].size()) {
                        pair_tier = aura::escape::tier_from_byte(st.escape_maps[func.id][ops[0]]);
                    }
                    const std::uint64_t pair_site_key =
                        aura::escape::hash_site_key(func.name, static_cast<std::uint32_t>(ii));
                    const bool bypass_arena =
                        (pair_tier == aura::escape::EscapeTier::Escape) ||
                        aura::escape::global_state().should_bypass_arena(pair_site_key);
                    if (bypass_arena) {
                        // Issue #6079: a shared pair allocated under GlobalAllocGuard
                        // must not point to still-private arena car/cdr values.
                        if ((aura_gc_barrier_load() & kAuraGcBarrierArena) != 0 &&
                            aura::req_arena::current_frame() != nullptr && st.context.evaluator) {
                            st.context.evaluator->arena_promote_value(locals[ops[1]], "pair-set");
                            st.context.evaluator->arena_promote_value(locals[ops[2]], "pair-set");
                        }
                        aura::req_arena::GlobalAllocGuard direct_shared;
                        locals[ops[0]] = (*pfn)({locals[ops[1]], locals[ops[2]]});
                    } else {
                        aura::escape::ScopedAllocSite site_guard(pair_site_key, func.name.c_str());
                        aura::escape::global_state().record_site_alloc_sampled(
                            pair_site_key, func.name, pair_tier, kBits16,
                            /*bypassed_arena=*/false);
                        locals[ops[0]] = (*pfn)({locals[ops[1]], locals[ops[2]]});
                    }
                    // Also push to shared g_pair_slots so JIT runtime + car/cdr
                    // fallback find this pair. Use arena alloc when non-escaping.
                    int64_t idx = static_cast<int64_t>(types::as_pair_idx(locals[ops[0]]));
                    const bool use_arena =
                        !bypass_arena && (pair_tier != aura::escape::EscapeTier::Escape);
                    if (pair_tier == aura::escape::EscapeTier::NoEscape && !bypass_arena) {
                        aura::escape::global_state().note_stack_replaced_alloc(1, kBits16);
                    }
                    // Only push to g_pair_slots if this is a new pair ID
                    // (cons already created it in pairs_). Ensure g_pair_slots
                    // has enough space.
                    // Issue #5518: push_back(nullptr) returns -1 when the
                    // process-wide pair id space is exhausted; the old loop
                    // ignored it and spun forever (size never grew).
                    bool slot_room = true;
                    while (idx >= static_cast<int64_t>(g_pair_slots.size())) {
                        if (g_pair_slots.push_back(nullptr) < 0) {
                            slot_room = false;
                            break;
                        }
                    }
                    if (slot_room && !g_pair_slots[idx]) {
                        if (use_arena) {
                            auto* slot = (PairSlot*)tl_arena_alloc(&g_tl_arena, sizeof(PairSlot),
                                                                   alignof(PairSlot));
                            slot->car = locals[ops[1]].val;
                            slot->cdr = locals[ops[2]].val;
                            g_pair_slots.store(static_cast<std::size_t>(idx), slot);
                        } else {
                            auto* slot =
                                static_cast<PairSlot*>(::aura::core::c_alloc(sizeof(PairSlot)));
                            slot->car = locals[ops[1]].val;
                            slot->cdr = locals[ops[2]].val;
                            g_pair_slots.store(static_cast<std::size_t>(idx), slot);
                            // Track heap allocation for process-exit
                            // cleanup (see g_owned_pair_slots_ in
                            // aura_jit_runtime.cpp). Without this,
                            // ASAN reports the slots as direct leaks
                            // at process exit since the static
                            // g_pair_slots vector only stores raw
                            // pointers, not ownership.
                            // Issue #1998 / B-024: gate push under
                            // workspace write lock. The static
                            // PairSlotCleanup destructor at
                            // aura_jit_runtime.cpp:425 iterates this
                            // vector; concurrent push_back can
                            // reallocate the backing storage and
                            // invalidate the iterator (UAF), or the
                            // push can land AFTER the destructor
                            // copied its iteration state (lost slot
                            // -> host accounting leak). Same lock
                            // pattern as aura_make_pair at line 1330+.
                            aura_lock_workspace_write();
                            {
                                // Issue #4755: the workspace hook is
                                // NOT a process-wide exclusion (it
                                // binds one Evaluator, and a write
                                // acquisition adopts a shared hold), so
                                // two fiber bodies could realloc this
                                // process-global vector at once. The
                                // registry owns its own mutex.
                                std::scoped_lock<std::mutex> owned_pairs(g_owned_pair_slots_mtx);
                                g_owned_pair_slots_.push_back(slot);
                            }
                            aura_unlock_workspace_write();
                        }
                    }
                } else {
                    locals[ops[0]] = make_void();
                }
                break;
            }
            case IROpcode::Car: {
                if (fb.on)
                    feedback::note_recv(
                        fb.row, feedback::site_of(fb, {current, static_cast<std::uint32_t>(ii)}),
                        {feedback::kKindCar,
                         is_pair(locals[ops[1]]) ? feedback::kRecvPair : feedback::kRecvOther});
                auto pfn = st.context.primitives.lookup("car");
                if (pfn) {
                    locals[ops[0]] = (*pfn)({locals[ops[1]]});
                    ir_note_producer(&instr, st.context.evaluator, &st.module, &func,
                                     locals[ops[0]]);
                } else
                    locals[ops[0]] = make_void();
                break;
            }
            case IROpcode::Cdr: {
                if (fb.on)
                    feedback::note_recv(
                        fb.row, feedback::site_of(fb, {current, static_cast<std::uint32_t>(ii)}),
                        {feedback::kKindCdr,
                         is_pair(locals[ops[1]]) ? feedback::kRecvPair : feedback::kRecvOther});
                auto pfn = st.context.primitives.lookup("cdr");
                if (pfn) {
                    locals[ops[0]] = (*pfn)({locals[ops[1]]});
                    ir_note_producer(&instr, st.context.evaluator, &st.module, &func,
                                     locals[ops[0]]);
                } else
                    locals[ops[0]] = make_void();
                break;
            }
            case IROpcode::Raise: {
                // Issue #124: unwinds to the nearest TryBegin. If
                // none is active, propagates the error up to
                // the runtime (caller will see it as an EvalResult
                // error).
                // Issue #1516: interpreter EH path participates in
                // exception coverage observability (parity with JIT).
                if (st.metrics)
                    st.metrics->interpreter_exception_ops_total.fetch_add(
                        1, std::memory_order_relaxed);
                if (st.ex_stack.empty()) {
                    return IrFlow::ret_eval(std::unexpected(
                        Diagnostic{ErrorKind::UncaughtException, "uncaught exception"}));
                }
                auto& top = st.ex_stack.back();
                // Store the cause in the handler's payload slot,
                // then jump to the handler block.
                auto cause_slot = (ops.size() > 1) ? ops[1] : 0;
                locals[top.payload_slot] =
                    (cause_slot < locals.size()) ? locals[cause_slot] : make_void();
                // The "result" slot will be filled in by the
                // handler's own IsError/Local ops. We just set
                // current (the local var in run_function's loop)
                // to the handler.
                current = top.handler_block;
                return IrFlow::cont(); // restart the dispatch loop in the new block
            }
            case IROpcode::TryBegin: {
                // ops[0] = handler_block
                // ops[1] = result_slot (where to store caught value)
                // ops[2] = payload_slot (temp slot for the cause)
                // Issue #1516: interpreter EH coverage metric.
                if (st.metrics)
                    st.metrics->interpreter_exception_ops_total.fetch_add(
                        1, std::memory_order_relaxed);
                ExHandler h;
                h.handler_block = (ops.size() > 0) ? ops[0] : 0;
                h.result_slot = (ops.size() > 1) ? ops[1] : 0;
                h.payload_slot = (ops.size() > 2) ? ops[2] : 0;
                st.ex_stack.push_back(h);
                break;
            }
            case IROpcode::TryEnd: {
                // Pop the matching TryBegin (if any). The TryEnd
                // marks the end of the try body; control flow after
                // TryEnd is the "normal" path (i.e., no exception).
                // Issue #1516: interpreter EH coverage metric.
                if (st.metrics)
                    st.metrics->interpreter_exception_ops_total.fetch_add(
                        1, std::memory_order_relaxed);
                if (!st.ex_stack.empty()) {
                    st.ex_stack.pop_back();
                }
                // ops[0] is the result slot (we copy through whatever
                // is in the matching slot if any, but for now this
                // is mostly a no-op since the try body's result was
                // already in a separate slot).
                break;
            }
                // Create an error value by calling the raise primitive
            case IROpcode::HashRef: {
                if (fb.on)
                    feedback::note_recv(
                        fb.row, feedback::site_of(fb, {current, static_cast<std::uint32_t>(ii)}),
                        {feedback::kKindHash, feedback::kRecvHash});
                auto pfn = st.context.primitives.lookup("hash-ref");
                if (pfn) {
                    auto& hash_val = locals[ops[1]];
                    auto& key_val = locals[ops[2]];
                    // Read: telemetry when an owner is wired (req=0, no
                    // Mutate). Soft/unwired keeps the raw pfn.
                    if (st.context.evaluator) {
                        locals[ops[0]] = st.context.evaluator->invoke_prim_with_telemetry(
                            "hash-ref", [&]() { return (*pfn)({hash_val, key_val}); });
                        ir_note_producer(&instr, st.context.evaluator, &st.module, &func,
                                         locals[ops[0]]);
                    } else {
                        locals[ops[0]] = (*pfn)({hash_val, key_val});
                    }
                } else {
                    locals[ops[0]] = make_void();
                }
                break;
            }
            case IROpcode::HashSet: {
                // Issue #3720: HashSet was a raw (*pfn) dual-track that
                // skipped invoke_prim_with_telemetry / require_effect.
                // Writes go through the same choke as PrimCall. Production
                // + no owner: no silent heap write (fail-closed). Soft
                // unwired keeps the historical raw pfn.
                auto pfn = st.context.primitives.lookup("hash-set!");
                EvalValue out = make_void();
                if (pfn) {
                    auto& hash_val = locals[ops[1]];
                    auto& pair_val = locals[ops[2]];
                    auto cfn = st.context.primitives.lookup("car");
                    auto dfn = st.context.primitives.lookup("cdr");
                    if (cfn && dfn) {
                        auto key = (*cfn)({pair_val});
                        auto val = (*dfn)({pair_val});
                        if (st.context.evaluator) {
                            const EvalValue hargs[] = {hash_val, key, val};
                            out = st.context.evaluator->invoke_prim_with_telemetry(
                                "hash-set!", hargs, [&]() { return (*pfn)({hash_val, key, val}); });
                        } else if (!aura::compiler::typed_audit::production_defaults_active()) {
                            (*pfn)({hash_val, key, val});
                        }
                    }
                }
                if (auto deny = (st.self.*st.deny)(out)) // #4896 (predicate empty; #4899)
                {
                    if (!deny->location.valid()) // Issue #4909
                        deny->location = ir_call_arity_loc(&instr, st.context.evaluator);
                    return IrFlow::ret_eval(std::unexpected(std::move(*deny)));
                }
                locals[ops[0]] = out;
                break;
            }
            case IROpcode::HashRemove: {
                auto pfn = st.context.primitives.lookup("hash-remove!");
                if (pfn) {
                    auto& hash_val = locals[ops[1]];
                    auto& key_val = locals[ops[2]];
                    if (st.context.evaluator) {
                        const EvalValue hargs[] = {hash_val, key_val};
                        locals[ops[0]] = st.context.evaluator->invoke_prim_with_telemetry(
                            "hash-remove!", hargs, [&]() { return (*pfn)({hash_val, key_val}); });
                    } else if (aura::compiler::typed_audit::production_defaults_active()) {
                        locals[ops[0]] = make_void();
                    } else {
                        locals[ops[0]] = (*pfn)({hash_val, key_val});
                    }
                } else {
                    locals[ops[0]] = make_void();
                }
                break;
            }
            case IROpcode::IsError: {
                // IsError: result_slot=ops[0], value_slot=ops[1]
                // Issue #1516: interpreter EH coverage (parity with JIT).
                if (st.metrics)
                    st.metrics->interpreter_exception_ops_total.fetch_add(
                        1, std::memory_order_relaxed);
                locals[ops[0]] = make_bool(is_error(locals[ops[1]]));
                break;
            }
            default:
                break;
        }
        return IrFlow::fall();
    }
    static IrFlow ir_exec_call(IrFnState& st, const IRFunction& func,
                               std::vector<EvalValue>& locals, std::span<const EvalValue> args,
                               const IRInstruction& instr, std::uint32_t& current, std::size_t ii,
                               feedback::Recorder& fb) {
        auto& ops = instr.operands;
        switch (instr.opcode) {
            case IROpcode::PrimCall: {
                // ops[0]=prim_id, ops[1]=arg_base, ops[2]=arg_count, ops[3]=result_slot
                // Issue #891: no std::string temp; stack args for small arity;
                // lookup_cstr avoids unordered_map key construction.
                // Issue #1676: route through invoke_prim_with_telemetry so
                // render-critical IR prims get the trusted fast path (and
                // metrics) — tree-walker and IR share the same dispatch tax.
                // Issue #3798: PrimCall was a raw (*pfn) dual-track that
                // skipped production fail-closed when ownerless — HashSet
                // / HashRemove (#3720) residual. Production + no owner:
                // no silent mutate-class / FFI side effects (fail-closed).
                // Soft/unwired keeps the historical raw pfn.
                auto prim_id = static_cast<PrimId>(ops[0]);
                auto arg_base = ops[1];
                auto arg_count = ops[2];
                auto result_slot = ops[3];
                EvalValue stack_args[16];
                std::vector<EvalValue> heap_args;
                std::span<const EvalValue> pargs;
                if (arg_count <= kBits16) {
                    for (std::uint32_t pi = 0; pi < arg_count; ++pi)
                        stack_args[pi] = locals[arg_base + pi];
                    pargs = std::span<const EvalValue>(stack_args, arg_count);
                } else {
                    heap_args.reserve(arg_count);
                    for (std::uint32_t pi = 0; pi < arg_count; ++pi)
                        heap_args.push_back(locals[arg_base + pi]);
                    pargs = heap_args;
                }
                EvalResult presult = make_int(0);
                auto idx = static_cast<std::size_t>(prim_id);
                if (idx < std::size(kPrimNames)) {
                    const auto pname = kPrimNames[idx];
                    auto pfn = st.context.primitives.lookup_cstr(pname);
                    if (pfn) {
                        // Issue #5735: for allocating primitives, route Escape or
                        // feedback-bypassed sites directly to shared heap bypassing arena.
                        auto invoke_prim = [&]() -> EvalResult {
                            if (st.context.evaluator) {
                                return st.context.evaluator->invoke_prim_with_telemetry(
                                    pname, pargs, [&]() { return (*pfn)(pargs); });
                            }
                            if (aura::compiler::typed_audit::production_defaults_active())
                                return make_void();
                            return (*pfn)(pargs);
                        };
                        bool prim_bypass_arena = false;
                        if (aura::escape::is_alloc_prim(ops[0]) && aura::escape::escape_enabled() &&
                            func.id < st.escape_maps.size() &&
                            result_slot < st.escape_maps[func.id].size()) {
                            const auto ptier =
                                aura::escape::tier_from_byte(st.escape_maps[func.id][result_slot]);
                            const std::uint64_t psite = aura::escape::hash_site_key(
                                func.name, static_cast<std::uint32_t>(ii));
                            const auto pr = aura::escape::global_state().route_for_site(psite);
                            prim_bypass_arena = pr == aura::escape::SiteRoute::SharedHeap ||
                                                (pr == aura::escape::SiteRoute::Default &&
                                                 ptier == aura::escape::EscapeTier::Escape);
                        }
                        if (prim_bypass_arena) {
                            // Issue #6079: promote arena-owned inputs before allocating
                            // a shared container under GlobalAllocGuard so no
                            // shared -> private edge is created.
                            if ((aura_gc_barrier_load() & kAuraGcBarrierArena) != 0 &&
                                aura::req_arena::current_frame() != nullptr &&
                                st.context.evaluator) {
                                for (const auto& arg : pargs)
                                    st.context.evaluator->arena_promote_value(arg, "mutate");
                            }
                            aura::req_arena::GlobalAllocGuard direct_shared;
                            presult = invoke_prim();
                        } else {
                            presult = invoke_prim();
                        }
                        if (aura::escape::is_alloc_prim(ops[0]) && aura::escape::escape_enabled() &&
                            func.id < st.escape_maps.size() &&
                            result_slot < st.escape_maps[func.id].size()) {
                            aura::escape::global_state().record_site_alloc_sampled(
                                aura::escape::hash_site_key(func.name,
                                                            static_cast<std::uint32_t>(ii)),
                                func.name,
                                aura::escape::tier_from_byte(st.escape_maps[func.id][result_slot]),
                                kTwentyFour, prim_bypass_arena);
                        }
                    }
                }
                if (presult) {
                    // Issue #4896: the refusal stays an error value. Statement
                    // position is reported by #4899 (emit_error_escape + file
                    // mode), not by rewriting the value into a diagnostic.
                    if (auto deny = (st.self.*st.deny)(*presult)) {
                        if (!deny->location.valid()) // Issue #4909
                            deny->location = ir_call_arity_loc(&instr, st.context.evaluator);
                        return IrFlow::ret_eval(std::unexpected(std::move(*deny)));
                    }
                    ir_note_producer(&instr, st.context.evaluator, &st.module, &func,
                                     *presult); // #4909
                    locals[result_slot] = *presult;
                }
                break;
            }
            case IROpcode::Call: {
                // Issue #252: IR path closure dispatch counter.
                // The IR has its own st.runtime_closures map
                // (not the tree-walker's closures_), so this
                // is a separate counter from apply_closure's.
                // Bump the IR-specific counter on the shared
                // CompilerMetrics (so snapshot() can sum them).
                if (st.context.metrics) {
                    st.context.metrics->closure_ir_calls.fetch_add(1, std::memory_order_relaxed);
                    st.context.metrics->closure_calls_total.fetch_add(1, std::memory_order_relaxed);
                }
                auto& callee_val = locals[ops[0]];
                auto arg_base = ops[1];
                auto arg_count = ops[2];
                std::vector<EvalValue> call_args;
                for (std::uint32_t i = 0; i < arg_count; ++i)
                    call_args.push_back(locals[arg_base + i]);
                if (is_closure(callee_val)) {
                    auto closure_id = as_closure_id(callee_val);
                    auto it = st.runtime_closures.find(closure_id);
                    if (it == st.runtime_closures.end()) {
                        // Tree-walker closure passed into IR (e.g. lambda arg
                        // to a cached define). Delegate to evaluator bridge.
                        if (st.context.evaluator) {
                            if (auto tw =
                                    st.context.evaluator->apply_closure(closure_id, call_args)) {
                                // Issue #4624: a diagnostic the closure body
                                // RAISED comes back as an error value; the IR
                                // face fails loudly with the diagnostic
                                // instead of storing the error in a local.
                                if (types::is_error(*tw)) {
                                    if (auto diag = st.context.evaluator->take_raised_diagnostic())
                                        return IrFlow::ret_eval(std::unexpected(std::move(*diag)));
                                }
                                locals[ops[3]] = *tw;
                            } else {
                                // Issue #4715 residual: route a foreign id to
                                // the service dispatcher, which resolves
                                // cross-binding ids instead of failing a live
                                // body.
                                if (st.context.dispatch_closure_fn) {
                                    if (auto via =
                                            st.context.dispatch_closure_fn(closure_id, call_args)) {
                                        locals[ops[3]] = *via;
                                        break;
                                    }
                                }
                                return IrFlow::ret_eval(std::unexpected(Diagnostic{
                                    ErrorKind::InvalidClosure, "invalid closure reference"}));
                            }
                            break;
                        }
                        return IrFlow::ret_eval(std::unexpected(
                            Diagnostic{ErrorKind::InvalidClosure, "invalid closure reference"}
                                .with_suggestion("the function was redefined (--hot-swap)")));
                    }
                    auto& closure = it->second;
                    // Issue #681 / #1513: dual-check bridge_epoch + EnvFrame.
                    if (st.context.evaluator &&
                        ir_closure_needs_safe_fallback(closure, st.context.evaluator,
                                                       st.context.metrics)) {
                        // Issue #4349: private callee stays a direct call.
                        if (closure.func_id < st.module.functions.size()) {
                            restamp_ir_call_closure(closure, st.context.evaluator,
                                                    st.context.metrics);
                        } else {
                            if (auto tw =
                                    st.context.evaluator->apply_closure(closure_id, call_args)) {
                                // Issue #4624: a diagnostic the closure body
                                // RAISED comes back as an error value; the IR
                                // face fails loudly with the diagnostic
                                // instead of storing the error in a local.
                                if (types::is_error(*tw)) {
                                    if (auto diag = st.context.evaluator->take_raised_diagnostic())
                                        return IrFlow::ret_eval(std::unexpected(std::move(*diag)));
                                }
                                locals[ops[3]] = *tw;
                            } else
                                return IrFlow::ret_eval(std::unexpected(Diagnostic{
                                    ErrorKind::InvalidClosure, "stale IR closure after mutation"}));
                            break;
                        }
                    }
                    if (closure.func_id >= st.module.functions.size())
                        return IrFlow::ret_eval(std::unexpected(
                            Diagnostic{ErrorKind::IRCorruption, "invalid closure function id"}
                                .with_suggestion("internal error: IR module corrupted")));
                    auto& callee_func = st.module.functions[closure.func_id];
                    // Issue #4467 / #6362: compare the call's user arguments to
                    // arg_count. Only under an open try (ex_stack) return a
                    // catchable RefError so try/catch intercepts it; otherwise
                    // fail with the Diagnostic (#4467 force-soa / CompilerService).
                    if (auto arity = ir_user_arity_diag(&instr, callee_func, call_args.size(),
                                                        st.context.evaluator)) {
                        if (st.context.evaluator && !st.ex_stack.empty()) {
                            (void)take_pending_user_arity();
                            locals[ops[3]] = ir_arity_error_value(*arity, st.context.evaluator);
                            break;
                        }
                        return IrFlow::ret_eval(std::unexpected(std::move(*arity)));
                    }
                    // Issue #5491: a hot body compiled by the service runs
                    // native here. The hook re-checks every argument and the
                    // self word; nullopt means interpret exactly as before.
                    if (st.context.native_func_fn) {
                        if (auto native = st.context.native_func_fn(
                                static_cast<std::uint32_t>(closure.func_id), callee_val,
                                std::span<const EvalValue>(closure.env),
                                std::span<const EvalValue>(call_args))) {
                            ir_hot_record_call(callee_func);
                            locals[ops[3]] = *native;
                            break;
                        }
                    }
                    // Issue #5421: direct IR calls need the same dotted-rest
                    // packing as call_closure / the JIT.
                    std::vector<EvalValue> packed_args;
                    const auto user_args = ir_pack_rest_args(callee_func, call_args,
                                                             st.context.evaluator, &packed_args);
                    std::vector<EvalValue> all_args;
                    for (auto& ev : closure.env)
                        all_args.push_back(ev);
                    for (auto& a : user_args)
                        all_args.push_back(a);
                    // Issue #2292: stamp call-site block + next instr so
                    // run_function resumes after the Call (not at entry).
                    // Issue #4459: a tail call replaces the frame in drain
                    // and never resumes here. Open try handlers block it.
                    bool tail = false;
                    if (!st.call_stack.empty() &&
                        st.ex_stack.size() == st.call_stack.back().ex_depth_at_entry)
                        tail = ir_call_is_tail(func, current, ii, ops[3]);
                    if (!st.call_stack.empty()) {
                        st.call_stack.back().current_block = current;
                        // instr is block.instructions[ii]; resume after this Call.
                        st.call_stack.back().resume_instr = ii + 1;
                    }
                    if (fb.on)
                        feedback::note_call_target(
                            fb.row,
                            feedback::site_of(fb, {current, static_cast<std::uint32_t>(ii)}),
                            ir_feedback_call_target(closure.func_id, callee_func));
                    if (tail && &callee_func == &func)
                        ir_hot_record_backedge(callee_func);
                    else
                        ir_hot_record_call(callee_func);
                    return IrFlow::ret_pending(
                        PendingCall{&callee_func, std::move(all_args), ops[3], tail});
                } else if (is_primitive(callee_val)) {
                    // Primitive function call — look up and invoke.
                    // Issue #1676: share invoke_prim_with_telemetry with the
                    // tree-walker so render-critical get trusted fast path.
                    // Issue #3834: Call primitive arm was a raw (*pfn) dual-track
                    // that skipped production fail-closed when ownerless —
                    // PrimCall (#3798) / HashRemove (#3720) residual. Production
                    // + no owner: no silent mutate-class / FFI side effects.
                    // Soft/unwired keeps the historical raw pfn.
                    auto slot = as_primitive_slot(callee_val);
                    auto prim_name = st.context.primitives.name_for_slot(slot);
                    auto pfn = st.context.primitives.lookup(prim_name);
                    if (pfn) {
                        if (st.context.evaluator) {
                            locals[ops[3]] = st.context.evaluator->invoke_prim_with_telemetry(
                                prim_name, call_args, [&]() { return (*pfn)(call_args); });
                            // Issue #4896: same predicate as the PrimCall arm.
                            if (auto deny = (st.self.*st.deny)(locals[ops[3]])) {
                                if (!deny->location.valid()) // Issue #4909
                                    deny->location =
                                        ir_call_arity_loc(&instr, st.context.evaluator);
                                return IrFlow::ret_eval(std::unexpected(std::move(*deny)));
                            }
                            ir_note_producer(&instr, st.context.evaluator, &st.module, &func,
                                             locals[ops[3]]); // #4909
                        } else if (aura::compiler::typed_audit::production_defaults_active()) {
                            // #3834 / #3798: production + null owner — void,
                            // zero side effects (mirror PrimCall arm).
                            locals[ops[3]] = make_void();
                        } else {
                            // Soft/Off ownerless: historical raw pfn.
                            locals[ops[3]] = (*pfn)(call_args);
                        }
                    } else {
                        locals[ops[3]] = callee_val;
                    }
                } else {
                    // Issue #4478: raise instead of the silent self-result.
                    return IrFlow::ret_eval(std::unexpected(
                        ir_cannot_call_diag(&instr, callee_val, st.context.evaluator)));
                }
                break;
            }
            default:
                break;
        }
        return IrFlow::fall();
    }
    static IrFlow ir_exec_closure(IrFnState& st, const IRFunction& func,
                                  std::vector<EvalValue>& locals, std::span<const EvalValue> args,
                                  const IRInstruction& instr, std::uint32_t& current,
                                  std::size_t ii, feedback::Recorder& fb) {
        auto& ops = instr.operands;
        switch (instr.opcode) {
            case IROpcode::Return: {
                // Issue #4899: a statement-position error value that
                // escapes the entry function is turned into a located
                // diagnostic by the service. Record the source node of
                // the statement the escape belongs to (lowering stamps
                // it on this Return) so the diagnostic points there.
                const auto& ret_val = locals[ops[0]];
                if (is_error(ret_val) && !types::is_string(ret_val) &&
                    st.context.evaluator != nullptr && instr.source_ast_node_id != 0) {
                    if (auto* rflat = st.context.evaluator->current_flat(); rflat != nullptr) {
                        const auto nid = static_cast<aura::ast::NodeId>(instr.source_ast_node_id);
                        if (nid < rflat->size()) {
                            const auto nv = rflat->get(nid);
                            st.context.evaluator->note_error_location(
                                ret_val, aura::diag::SourceLocation{
                                             nv.line == 0 ? 1u : nv.line, nv.col == 0 ? 1u : nv.col,
                                             aura::diag::source_file_for_flat(rflat)}); // #4916
                            // Issue #4899 follow-up: which top-level
                            // statement escaped the entry, so main
                            // resumes after it (a location inside an
                            // earlier define body must not re-run forms).
                            if (func.name == "__top__")
                                st.context.evaluator->note_ir_entry_escape_stmt(
                                    rflat, instr.source_ast_node_id);
                        }
                    }
                }
                return IrFlow::ret_eval(ret_val);
            }
            case IROpcode::MakeClosure: {
                // Issue #4357: reuse an empty-env closure of this function.
                // Capturing MakeClosure (ops[2] > 0) still allocates.
                if (ops[2] == 0) {
                    std::scoped_lock lk(g_empty_env_closure_mu);
                    auto reused = st.empty_env_closure_by_func.find(ops[1]);
                    if (reused != st.empty_env_closure_by_func.end()) {
                        locals[ops[0]] = make_closure(reused->second);
                        break;
                    }
                }
                auto id = st.self.mint_closure_id(); // #4764 shared cursor
                IRClosure ircl;
                ircl.func_id = ops[1];
                ircl.env = std::vector<EvalValue>(ops[2], make_void());
                // Copy bridge data from IRModule if available.
                // Issue #224 Cycle 2: shared_ptr-based bridge.
                // The copy bumps the refcount, so the closure
                // independently keeps the FlatAST alive.
                if (ops[1] < st.module.closure_bridge.size()) {
                    auto& bd = st.module.closure_bridge[ops[1]];
                    ircl.flat = bd.flat;
                    ircl.pool = bd.pool;
                    ircl.body_id = bd.body_id;
                    // Issue #223: capture the bridge's epoch so the
                    // IRClosure lifetime check can detect stale bridges.
                    ircl.bridge_epoch = bd.bridge_epoch;
                    // Issue #1616: SyntaxMarker + provenance from bridge.
                    ircl.source_marker = bd.source_marker;
                    ircl.provenance = bd.provenance;
                    if (ops[1] < st.module.functions.size())
                        ircl.params = st.module.functions[ops[1]].params;
                }
                // Prefer IRFunction.marker when bridge left marker unset.
                if (ops[1] < st.module.functions.size()) {
                    if (ircl.source_marker == 0)
                        ircl.source_marker = st.module.functions[ops[1]].marker;
                    // Also stamp from MakeClosure instruction metadata.
                    if (instr.source_marker != 0)
                        ircl.source_marker = instr.source_marker;
                    if (instr.provenance != 0)
                        ircl.provenance = instr.provenance;
                }
                if (st.context.metrics && ircl.source_marker == 1) {
                    st.context.metrics->ir_provenance_stamped_total.fetch_add(
                        1, std::memory_order_relaxed);
                    st.context.metrics->ir_closure_macro_stamped_total.fetch_add(
                        1, std::memory_order_relaxed);
                }
                // Issue #1513: stamp EnvFrame provenance for dual-check.
                // env_version captures current defuse_version_ so mutate
                // / compact that bumps defuse invalidates long-lived
                // IRClosures even when bridge_epoch was restamped.
                if (st.context.evaluator) {
                    ircl.env_version = st.context.evaluator->defuse_version();
                    // Prefer current bridge epoch when bridge table
                    // did not stamp one (legacy empty bridge slot).
                    if (ircl.bridge_epoch == 0)
                        ircl.bridge_epoch = st.context.evaluator->current_bridge_epoch();
                    // Issue #2129: stamp linear_state from MakeClosure
                    // instruction metadata, else host fingerprint.
                    std::uint8_t lin =
                        static_cast<std::uint8_t>(instr.linear_ownership_state & 0xFFu);
                    if (lin == 0)
                        lin = aura_get_aot_live_linear_state_fingerprint();
                    ircl.linear_state = lin;
                    if (lin != 0 && st.context.metrics)
                        st.context.metrics->linear_closure_state_stamp_total.fetch_add(
                            1, std::memory_order_relaxed);
                }
                st.runtime_closures[id] = std::move(ircl);
                st.self.note_runtime_closure_minted(id);
                // Issue #4450: register call-time mints for the service's
                // runtime-mint dispatch fallback (see owns_runtime_mint).
                if (st.in_runtime_call)
                    st.runtime_minted_ids.insert(id);
                if (ops[2] == 0) {
                    std::scoped_lock lk(g_empty_env_closure_mu);
                    st.empty_env_closure_by_func[ops[1]] = id;
                } else
                    ++st.allocs_since_reclaim; // #4459: capturing closure, not #4357 reuse
                locals[ops[0]] = make_closure(id);
                break;
            }
            case IROpcode::Capture: {
                if (instr.linear_ownership_state != 0)
                    record_linear_jit_safety(st.metrics, IROpcode::Capture);
                auto& closure_val = locals[ops[0]];
                if (is_closure(closure_val)) {
                    auto closure_id = as_closure_id(closure_val);
                    auto it = st.runtime_closures.find(closure_id);
                    if (it != st.runtime_closures.end() && ops[1] < it->second.env.size()) {
                        // Issue #6085 (G1): IRClosure lives on the shared heap;
                        // promote RequestArena-owned captures before storing.
                        if ((aura_gc_barrier_load() & kAuraGcBarrierArena) != 0 &&
                            aura::req_arena::current_frame() != nullptr && st.context.evaluator) {
                            st.context.evaluator->arena_promote_value(locals[ops[2]], "env-set");
                        }
                        it->second.env[ops[1]] = locals[ops[2]];
                    }
                }
                break;
            }
            case IROpcode::CaptureRef: {
                if (instr.linear_ownership_state != 0)
                    record_linear_jit_safety(st.metrics, IROpcode::CaptureRef);
                auto& closure_val = locals[ops[0]];
                if (is_closure(closure_val)) {
                    auto closure_id = as_closure_id(closure_val);
                    auto it = st.runtime_closures.find(closure_id);
                    if (it != st.runtime_closures.end() && ops[1] < it->second.env.size())
                        // Store negative offset to indicate cell reference
                        it->second.env[ops[1]] = make_int(-1 - static_cast<std::int64_t>(ops[2]));
                }
                break;
            }
            default:
                break;
        }
        return IrFlow::fall();
    }
    static IrFlow ir_exec_apply(IrFnState& st, const IRFunction& func,
                                std::vector<EvalValue>& locals, std::span<const EvalValue> args,
                                const IRInstruction& instr, std::uint32_t& current, std::size_t ii,
                                feedback::Recorder& fb) {
        auto& ops = instr.operands;
        switch (instr.opcode) {
            case IROpcode::Apply: {
                // Issue #4667: per-op readiness re-sample. The #3224
                // entry grant is entry-only: a mid-function
                // densify/steal invalidates it, so an Apply that
                // runs after the flip is denied via the readiness
                // path instead of riding the entry-era grant. Same
                // face as the entry gate + the Move/Drop face; the
                // refusal bumps the existing
                // g_linear_fast_path_elide_blocked_production_total
                // (no new counter). Soft / Off: zero-cost.
                if (!ir_per_op_typed_entry_readiness_ok()) {
                    if (st.context.metrics)
                        st.context.metrics->linear_post_mutate_force_rollback_total.fetch_add(
                            1, std::memory_order_relaxed);
                    return IrFlow::ret_eval(std::unexpected(
                        Diagnostic{ErrorKind::TypeError, "commit-readiness-refused"}));
                }
                // Issue #252: IR path closure dispatch counter
                // (same as IROpcode::Call above)
                if (st.context.metrics) {
                    st.context.metrics->closure_ir_calls.fetch_add(1, std::memory_order_relaxed);
                    st.context.metrics->closure_calls_total.fetch_add(1, std::memory_order_relaxed);
                }
                auto& closure_val = locals[ops[0]];
                auto arg_count = ops[1];
                std::vector<EvalValue> apply_args;
                for (std::uint32_t i = 0; i < arg_count; ++i)
                    apply_args.push_back(locals[ops[0] + i + 1]);
                if (is_closure(closure_val)) {
                    auto closure_id = as_closure_id(closure_val);
                    auto it = st.runtime_closures.find(closure_id);
                    if (it == st.runtime_closures.end()) {
                        if (st.context.evaluator) {
                            if (auto tw =
                                    st.context.evaluator->apply_closure(closure_id, apply_args)) {
                                // Issue #4624: a diagnostic the closure body
                                // RAISED comes back as an error value; the IR
                                // face fails loudly with the diagnostic
                                // instead of storing the error in a local.
                                if (types::is_error(*tw)) {
                                    if (auto diag = st.context.evaluator->take_raised_diagnostic())
                                        return IrFlow::ret_eval(std::unexpected(std::move(*diag)));
                                }
                                locals[ops[2]] = *tw;
                            } else if (auto arity =
                                           take_ir_apply_arity(&instr, st.context.evaluator)) {
                                if (st.context.evaluator &&
                                    arity->kind == ErrorKind::ArityMismatch &&
                                    !st.ex_stack.empty()) {
                                    locals[ops[2]] =
                                        ir_arity_error_value(*arity, st.context.evaluator);
                                    break;
                                }
                                return IrFlow::ret_eval(std::unexpected(std::move(*arity)));
                            } else
                                return IrFlow::ret_eval(std::unexpected(Diagnostic{
                                    ErrorKind::InvalidClosure, "invalid closure in apply"}));
                            break;
                        }
                        return IrFlow::ret_eval(std::unexpected(
                            Diagnostic{ErrorKind::InvalidClosure, "invalid closure in apply"}
                                .with_suggestion("the function was redefined (--hot-swap)")));
                    }
                    auto& closure = it->second;
                    if (closure.func_id >= st.module.functions.size())
                        return IrFlow::ret_eval(std::unexpected(
                            Diagnostic{ErrorKind::IRCorruption, "invalid function id in apply"}
                                .with_suggestion("internal error: IR module corrupted")));
                    auto& callee_func = st.module.functions[closure.func_id];
                    // Issue #4467 / #6362: same user-arity gate as IROpcode::Call.
                    if (auto arity = ir_user_arity_diag(&instr, callee_func, apply_args.size(),
                                                        st.context.evaluator)) {
                        if (st.context.evaluator && !st.ex_stack.empty()) {
                            (void)take_pending_user_arity();
                            locals[ops[2]] = ir_arity_error_value(*arity, st.context.evaluator);
                            break;
                        }
                        return IrFlow::ret_eval(std::unexpected(std::move(*arity)));
                    }
                    std::vector<EvalValue> packed_args;
                    const auto user_args = ir_pack_rest_args(callee_func, apply_args,
                                                             st.context.evaluator, &packed_args);
                    std::vector<EvalValue> all_args;
                    for (auto& ev : closure.env)
                        all_args.push_back(ev);
                    for (auto& a : user_args)
                        all_args.push_back(a);
                    // Issue #2292: stamp call-site block + next instr (Apply).
                    // Issue #4459: same tail-frame reuse as Call.
                    bool tail = false;
                    if (!st.call_stack.empty() &&
                        st.ex_stack.size() == st.call_stack.back().ex_depth_at_entry)
                        tail = ir_call_is_tail(func, current, ii, ops[2]);
                    if (!st.call_stack.empty()) {
                        st.call_stack.back().current_block = current;
                        // instr is block.instructions[ii]; resume after this Apply.
                        st.call_stack.back().resume_instr = ii + 1;
                    }
                    if (fb.on)
                        feedback::note_call_target(
                            fb.row,
                            feedback::site_of(fb, {current, static_cast<std::uint32_t>(ii)}),
                            ir_feedback_call_target(closure.func_id, callee_func));
                    if (tail && &callee_func == &func)
                        ir_hot_record_backedge(callee_func);
                    else
                        ir_hot_record_call(callee_func);
                    return IrFlow::ret_pending(
                        PendingCall{&callee_func, std::move(all_args), ops[2], tail});
                } else {
                    locals[ops[2]] = closure_val;
                }
                break;
            }
            default:
                break;
        }
        return IrFlow::fall();
    }
    template <class LinearHeap, class BorrowMap, class FrameBorrowMap>
    static IrFlow
    ir_exec_linear(IrFnState& st, const IRFunction& func, std::vector<EvalValue>& locals,
                   std::span<const EvalValue> args, LinearHeap& linear_heap,
                   std::unordered_set<std::uint64_t>& moved_cells, BorrowMap& borrowed_cells,
                   std::unordered_set<std::uint32_t>& frame_moved_locals,
                   FrameBorrowMap& frame_borrowed_locals, const IRInstruction& instr,
                   std::uint32_t& current, std::size_t ii, feedback::Recorder& fb) {
        // Issue #6061/#6062: decode ops[3] runtime binding target:
        //   0                    => untracked / non-variable
        //   (cell_slot + 1)      => cell_id from locals[cell_slot]
        //   (0x80000000u | slot) => per-frame local slot (parameter)
        struct LinearTarget {
            bool is_cell = false;
            bool is_local = false;
            std::uint64_t cell_id = 0;
            std::uint32_t local_slot = 0;
        };
        auto decode_target = [&](std::uint32_t enc) -> LinearTarget {
            if (enc == 0u)
                return {};
            if ((enc & 0x80000000u) != 0u) {
                return LinearTarget{false, true, 0, enc & 0x7FFFFFFFu};
            }
            const auto slot = enc - 1u;
            if (slot < locals.size() && types::is_cell(locals[slot])) {
                const auto cid = types::as_cell_id(locals[slot]) &
                                 (aura::compiler::types::kClosureIdHighBit - 1);
                return LinearTarget{true, false, cid, 0};
            }
            return {};
        };
        auto target_is_moved = [&](const LinearTarget& t) -> bool {
            if (t.is_cell)
                return moved_cells.contains(t.cell_id);
            if (t.is_local)
                return frame_moved_locals.contains(t.local_slot);
            return false;
        };
        auto target_mark_moved = [&](const LinearTarget& t) {
            if (t.is_cell)
                moved_cells.insert(t.cell_id);
            else if (t.is_local)
                frame_moved_locals.insert(t.local_slot);
        };
        auto target_has_borrow = [&](const LinearTarget& t, bool mut_only = false) -> bool {
            if (t.is_cell) {
                auto it = borrowed_cells.find(t.cell_id);
                if (it == borrowed_cells.end())
                    return false;
                return mut_only ? (it->second.mut > 0) : (it->second.imm > 0 || it->second.mut > 0);
            }
            if (t.is_local) {
                auto it = frame_borrowed_locals.find(t.local_slot);
                if (it == frame_borrowed_locals.end())
                    return false;
                return mut_only ? (it->second.mut > 0) : (it->second.imm > 0 || it->second.mut > 0);
            }
            return false;
        };
        auto target_add_borrow = [&](const LinearTarget& t, bool is_mut) {
            if (t.is_cell) {
                auto& b = borrowed_cells[t.cell_id];
                if (is_mut)
                    ++b.mut;
                else
                    ++b.imm;
            } else if (t.is_local) {
                auto& b = frame_borrowed_locals[t.local_slot];
                if (is_mut)
                    ++b.mut;
                else
                    ++b.imm;
            }
        };
        auto target_release_borrow = [&](const LinearTarget& t, bool is_mut) {
            if (t.is_cell) {
                auto it = borrowed_cells.find(t.cell_id);
                if (it != borrowed_cells.end()) {
                    if (is_mut && it->second.mut > 0)
                        --it->second.mut;
                    else if (!is_mut && it->second.imm > 0)
                        --it->second.imm;
                    if (it->second.imm == 0 && it->second.mut == 0)
                        borrowed_cells.erase(it);
                }
            } else if (t.is_local) {
                auto it = frame_borrowed_locals.find(t.local_slot);
                if (it != frame_borrowed_locals.end()) {
                    if (is_mut && it->second.mut > 0)
                        --it->second.mut;
                    else if (!is_mut && it->second.imm > 0)
                        --it->second.imm;
                    if (it->second.imm == 0 && it->second.mut == 0)
                        frame_borrowed_locals.erase(it);
                }
            }
        };
        using Entry = typename LinearHeap::value_type;
        auto& ops = instr.operands;
        // Issue #5935: a violation stores an error value in the result
        // slot so the enclosing try's IsError sees it; Drop has no result
        // slot and exits the function with the error.
        auto fail = [&](std::string msg) -> IrFlow {
            auto err = linear_violation_error(st, std::move(msg));
            if (instr.opcode == IROpcode::DropOp)
                return IrFlow::ret_eval(std::move(err));
            locals[ops[0]] = err;
            return IrFlow::cont();
        };
        switch (instr.opcode) {
            case IROpcode::LinearWrap: {
                // Wrap value in a linear container with refcount=1
                if (instr.linear_ownership_state != 0) {
                    record_linear_runtime_safety(
                        st.metrics,
                        !enforce_linear_ownership_state(instr.linear_ownership_state,
                                                        LinearOpKind::Wrap, instr.provenance, 0,
                                                        st.context.metrics, st.context.evaluator));
                }
                auto inner = locals[ops[1]];
                auto lin_id = st.next_linear_id++;
                if (linear_heap.size() <= lin_id)
                    linear_heap.resize(lin_id + 1);
                linear_heap[lin_id] = Entry{inner, 1, true};
                locals[ops[0]] = types::make_linear(lin_id);
                break;
            }
            case IROpcode::MoveOp: {
                // Issue #106: source invalidation after move (clear slot).
                // Issue #2407: Copy / non-linear source is a no-op move
                // (literal-as-Owned). Do not hard-fail Strict incomplete
                // provenance on non-linear payloads — matches interpreter
                // and AOT emit-binary elision of Move of literals.
                auto val = locals[ops[1]];
                const auto move_target = decode_target(ops[3]);
                if (target_is_moved(move_target))
                    return fail("cannot move — value already moved (double move)");
                if (target_has_borrow(move_target))
                    return fail("cannot move — value is borrowed");
                if (!types::is_linear(val)) {
                    if (instr.linear_ownership_state != 0)
                        record_linear_runtime_safety(st.metrics, false);
                    target_mark_moved(move_target);
                    locals[ops[0]] = val;
                    locals[ops[1]] = types::make_int(0);
                    break;
                }
                if (instr.linear_ownership_state != 0)
                    record_linear_jit_safety(st.metrics, IROpcode::MoveOp);
                // State-machine gate before heap check (Issue #1515 / #2103).
                // Issue #5935: consult the state precondition. The heap
                // ref_count below is the authoritative double-move /
                // borrowed check. Issue #3982: still run the version/bridge
                // half of the provenance check (with the incomplete-trail
                // strictness off, which is what refused the legal o05 move)
                // so a remount-last-zero strip forces the rollback counter.
                const bool state_ok =
                    linear_state_allows_op(instr.linear_ownership_state, LinearOpKind::Move);
                const bool provenance_ok = enforce_linear_ownership_state(
                    instr.linear_ownership_state, LinearOpKind::Move, instr.provenance, 0,
                    st.context.metrics, st.context.evaluator,
                    /*complete_provenance_required=*/false);
                // Issue #2067: pre-capture violation (always-on, not gated
                // on linear_ownership_state != 0) so the post-mutate
                // revalidate can correlate the violation with the
                // MutationBoundary under Full strategy.
                // Move ownership: decrement source refcount, pass value through
                // Runtime check: double-move detection
                // Issue #106: source invalidation. After a move,
                // the source slot is zeroed so a subsequent
                // DropOp on the source becomes a no-op (the
                // runtime's drop pair/cell/closure helpers all
                // bounds-check or check the IS_PAIR low-bit tag,
                // and 0 fails both checks). For linear values
                // the linear_heap entry is already erased /
                // ref-count-decremented above; clearing the
                // local slot makes the no-double-drop invariant
                // explicit in the IR.
                if (!state_ok || !provenance_ok) {
                    capture_linear_runtime_violation(st.metrics, 0, IROpcode::MoveOp, 0,
                                                     instr.linear_ownership_state, 1);
                    record_linear_runtime_safety(st.metrics, true);
                    return fail("cannot move — linear state / commit-readiness refused");
                }
                // Linear-typed value: consume heap entry.
                auto lin_id = types::as_linear_id(val);
                if (lin_id < linear_heap.size() && linear_heap[lin_id].live) {
                    auto& entry = linear_heap[lin_id];
                    if (entry.ref_count <= 0) {
                        if (instr.linear_ownership_state != 0)
                            capture_linear_runtime_violation(st.metrics, 0, IROpcode::MoveOp, 0,
                                                             instr.linear_ownership_state, 1);
                        record_linear_runtime_safety(st.metrics, true);
                        return fail("cannot move — value already moved (double move)");
                    }
                    if (entry.ref_count > 1) {
                        if (instr.linear_ownership_state != 0)
                            capture_linear_runtime_violation(st.metrics, 0, IROpcode::MoveOp, 0,
                                                             instr.linear_ownership_state, 1);
                        record_linear_runtime_safety(st.metrics, true);
                        return fail("cannot move — value is borrowed");
                    }
                    auto result = entry.value;
                    if (--entry.ref_count == 0)
                        entry.live = false;
                    if (instr.linear_ownership_state != 0)
                        record_linear_runtime_safety(st.metrics, false);
                    target_mark_moved(move_target);
                    locals[ops[0]] = result;
                } else {
                    if (instr.linear_ownership_state != 0)
                        capture_linear_runtime_violation(st.metrics, 0, IROpcode::MoveOp, 0,
                                                         instr.linear_ownership_state, 1);
                    record_linear_runtime_safety(st.metrics, true);
                    return fail("cannot move — value already consumed");
                }
                // Source slot is now invalid — clear it so a
                // later DropOp on this slot is a no-op.
                locals[ops[1]] = types::make_int(0);
                break;
            }
            case IROpcode::BorrowOp: {
                if (instr.linear_ownership_state != 0)
                    record_linear_jit_safety(st.metrics, IROpcode::MoveOp);
                // Issue #5935: state precondition only; the provenance
                // half refused a legal single borrow (lb/lb2). The heap
                // ref_count is the moved/borrowed authority.
                const bool state_ok =
                    linear_state_allows_op(instr.linear_ownership_state, LinearOpKind::Borrow);
                // Immutable borrow: increment refcount
                // Runtime check: use-after-move detection
                auto val = locals[ops[1]];
                const auto borrow_target = decode_target(ops[3]);
                if (target_is_moved(borrow_target))
                    return fail("cannot borrow — value already moved");
                if (target_has_borrow(borrow_target, /*mut_only=*/true))
                    return fail("cannot borrow — value is mutably borrowed");
                if (!state_ok) {
                    capture_linear_runtime_violation(st.metrics, 0, IROpcode::BorrowOp, 0,
                                                     instr.linear_ownership_state, 1);
                    record_linear_runtime_safety(st.metrics, true);
                    return fail("cannot borrow — linear state / commit-readiness refused");
                }
                if (types::is_linear(val)) {
                    auto lin_id = types::as_linear_id(val);
                    if (lin_id < linear_heap.size() && linear_heap[lin_id].live) {
                        auto& entry = linear_heap[lin_id];
                        if (entry.ref_count <= 0) {
                            if (instr.linear_ownership_state != 0)
                                capture_linear_runtime_violation(st.metrics, 0, IROpcode::BorrowOp,
                                                                 0, instr.linear_ownership_state,
                                                                 1);
                            record_linear_runtime_safety(st.metrics, true);
                            return fail("cannot borrow — value already moved");
                        } else {
                            entry.ref_count++;
                            if (instr.linear_ownership_state != 0)
                                record_linear_runtime_safety(st.metrics, false);
                            locals[ops[0]] = entry.value;
                        }
                    } else {
                        if (instr.linear_ownership_state != 0)
                            capture_linear_runtime_violation(st.metrics, 0, IROpcode::BorrowOp, 0,
                                                             instr.linear_ownership_state, 1);
                        record_linear_runtime_safety(st.metrics, true);
                        return fail("cannot borrow — value already consumed");
                    }
                } else {
                    if (instr.linear_ownership_state != 0)
                        record_linear_runtime_safety(st.metrics, false);
                    locals[ops[0]] = val;
                }
                target_add_borrow(borrow_target, /*is_mut=*/false);
                break;
            }
            case IROpcode::MutBorrowOp: {
                if (instr.linear_ownership_state != 0)
                    record_linear_jit_safety(st.metrics, IROpcode::MoveOp);
                // Issue #5935: MutBorrow needs the state precondition
                // (Owned). The per-op provenance/readiness face denied the
                // FIRST legal mut-borrow too, so this op consults the state
                // machine directly; exclusivity is enforced by the heap
                // ref_count below.
                auto val = locals[ops[1]];
                const auto mut_target = decode_target(ops[3]);
                if (target_is_moved(mut_target))
                    return fail("cannot mut-borrow — value already moved");
                if (target_has_borrow(mut_target))
                    return fail("cannot mut-borrow — value is already borrowed");
                if (!linear_state_allows_op(instr.linear_ownership_state,
                                            LinearOpKind::MutBorrow)) {
                    capture_linear_runtime_violation(st.metrics, 0, IROpcode::MutBorrowOp, 0,
                                                     instr.linear_ownership_state, 1);
                    record_linear_runtime_safety(st.metrics, true);
                    return fail("cannot mut-borrow — value is not Owned");
                }
                if (types::is_linear(val)) {
                    auto lin_id = types::as_linear_id(val);
                    if (lin_id < linear_heap.size() && linear_heap[lin_id].live) {
                        auto& entry = linear_heap[lin_id];
                        if (entry.ref_count <= 0) {
                            if (instr.linear_ownership_state != 0)
                                capture_linear_runtime_violation(st.metrics, 0,
                                                                 IROpcode::MutBorrowOp, 0,
                                                                 instr.linear_ownership_state, 1);
                            record_linear_runtime_safety(st.metrics, true);
                            return fail("cannot mut-borrow — value already moved");
                        }
                        if (entry.ref_count > 1) {
                            if (instr.linear_ownership_state != 0)
                                capture_linear_runtime_violation(st.metrics, 0,
                                                                 IROpcode::MutBorrowOp, 0,
                                                                 instr.linear_ownership_state, 1);
                            record_linear_runtime_safety(st.metrics, true);
                            return fail("cannot mut-borrow — value is already borrowed");
                        }
                        ++entry.ref_count; // exclusive borrow
                        if (instr.linear_ownership_state != 0)
                            record_linear_runtime_safety(st.metrics, false);
                        locals[ops[0]] = entry.value;
                    } else {
                        if (instr.linear_ownership_state != 0)
                            capture_linear_runtime_violation(st.metrics, 0, IROpcode::MutBorrowOp,
                                                             0, instr.linear_ownership_state, 1);
                        record_linear_runtime_safety(st.metrics, true);
                        return fail("cannot mut-borrow — value already consumed");
                    }
                } else {
                    if (instr.linear_ownership_state != 0)
                        record_linear_runtime_safety(st.metrics, false);
                    locals[ops[0]] = val;
                }
                target_add_borrow(mut_target, /*is_mut=*/true);
                break;
            }
            case IROpcode::DropOp: {
                if (instr.linear_ownership_state != 0)
                    record_linear_jit_safety(st.metrics, IROpcode::DropOp);
                // Issue #5935: same state gate as Move/Borrow; the heap
                // check below catches double drop. Issue #3982: keep the
                // version/bridge provenance half (incomplete-trail strict
                // off) so the remount strip is observed here too.
                const bool state_ok =
                    linear_state_allows_op(instr.linear_ownership_state, LinearOpKind::Drop);
                const bool provenance_ok = enforce_linear_ownership_state(
                    instr.linear_ownership_state, LinearOpKind::Drop, instr.provenance, 0,
                    st.context.metrics, st.context.evaluator,
                    /*complete_provenance_required=*/false);
                // Explicit destruct: decrement refcount, erase if zero
                // Runtime check: double-drop detection
                auto val = locals[ops[0]];
                const auto drop_target = decode_target(ops[3]);
                if (target_is_moved(drop_target))
                    return fail("cannot drop — value already moved");
                if (target_has_borrow(drop_target))
                    return fail("cannot drop — value is borrowed");
                if (!state_ok || !provenance_ok) {
                    capture_linear_runtime_violation(st.metrics, 0, IROpcode::DropOp, 0,
                                                     instr.linear_ownership_state, 1);
                    record_linear_runtime_safety(st.metrics, true);
                    return fail("cannot drop — linear state / commit-readiness refused");
                }
                if (types::is_linear(val)) {
                    auto lin_id = types::as_linear_id(val);
                    if (lin_id < linear_heap.size() && linear_heap[lin_id].live) {
                        auto& entry = linear_heap[lin_id];
                        if (entry.ref_count <= 0) {
                            if (instr.linear_ownership_state != 0)
                                capture_linear_runtime_violation(st.metrics, 0, IROpcode::DropOp, 0,
                                                                 instr.linear_ownership_state, 1);
                            record_linear_runtime_safety(st.metrics, true);
                            return fail("cannot drop — value already moved/dropped");
                        } else {
                            if (--entry.ref_count == 0)
                                entry.live = false;
                            if (instr.linear_ownership_state != 0)
                                record_linear_runtime_safety(st.metrics, false);
                        }
                    } else {
                        std::println(std::cerr, "error: double drop — value not in heap");
                        if (instr.linear_ownership_state != 0)
                            capture_linear_runtime_violation(st.metrics, 0, IROpcode::DropOp, 0,
                                                             instr.linear_ownership_state, 1);
                        record_linear_runtime_safety(st.metrics, true);
                    }
                } else if (instr.linear_ownership_state != 0) {
                    record_linear_runtime_safety(st.metrics, false);
                }
                // Issue #5947: a drop consumes the binding name; a second
                // drop or a later read is use-after-move.
                target_mark_moved(drop_target);
                break;
            }
            case IROpcode::RefCountOp: {
                // Runtime refcount operation: ops[2] = 1 for inc, 0 for dec,
                // 2 for let-exit immutable borrow release, 3 for mut-borrow release.
                auto val = locals[ops[1]];
                if (types::is_linear(val)) {
                    auto lin_id = types::as_linear_id(val);
                    if (lin_id < linear_heap.size() && linear_heap[lin_id].live) {
                        auto& entry = linear_heap[lin_id];
                        if (ops[2] == 1)
                            entry.ref_count++;
                        else if (entry.ref_count > 0)
                            entry.ref_count--;
                    }
                }
                if (ops[2] == 2 || ops[2] == 3)
                    target_release_borrow(decode_target(ops[3]), ops[2] == 3);
                locals[ops[0]] = val;
                break;
            }
            case IROpcode::ArenaPush: {
                // ArenaPush(result_slot, size, request_flag) — push frame
                if (ops[2] == 1 && st.context.evaluator) {
                    (void)st.context.evaluator->enter_request_arena();
                } else {
                    tl_arena_push(&g_tl_arena);
                }
                locals[ops[0]] = types::make_int(0);
                break;
            }
            case IROpcode::ArenaPop: {
                if (instr.linear_ownership_state != 0)
                    record_linear_jit_safety(st.metrics, IROpcode::ArenaPop);
                // ArenaPop(saved_or_result_slot, 0, request_flag) — pop frame
                if (ops[2] == 1 && st.context.evaluator) {
                    auto& res = locals[ops[0]];
                    // Promote captured environment of IR closures before exit.
                    if (is_closure(res)) {
                        const auto cid = as_closure_id(res);
                        auto it = st.runtime_closures.find(cid);
                        if (it != st.runtime_closures.end()) {
                            for (const auto& ev_cap : it->second.env) {
                                st.context.evaluator->arena_promote_value(ev_cap, "return");
                                if (is_cell(ev_cap)) {
                                    const auto cell_id =
                                        as_cell_id(ev_cap) &
                                        (aura::compiler::types::kClosureIdHighBit - 1);
                                    if (cell_id < st.cell_heap.size())
                                        st.context.evaluator->arena_promote_value(
                                            st.cell_heap[cell_id], "return");
                                }
                            }
                        }
                    }
                    if (auto* f = aura::req_arena::active_stack().raw_top())
                        res = st.context.evaluator->exit_request_arena(f, res);
                } else {
                    tl_arena_pop(&g_tl_arena);
                }
                break;
            }
            default:
                break;
        }
        return IrFlow::fall();
    }
} // namespace
struct IrResume {
    std::uint32_t current = 0;
    std::size_t resume_once = 0;
    bool have_resume = false;
};
static IrResume ir_take_resume(std::deque<ExecFrame>& call_stack, const IRFunction& func) {
    // Issue #2292: resume at the call site's block + instruction, then clear
    // the frame offset so a later re-entry does not re-apply it. If the
    // offset is past the block, the instruction loop is empty and the caller
    // falls through — correct when Call was last in its block.
    IrResume r{func.entry_block, 0, false};
    if (!call_stack.empty()) {
        auto& fr = call_stack.back();
        if (fr.current_block < func.blocks.size())
            r.current = fr.current_block;
        r.resume_once = fr.resume_instr;
        r.have_resume = true;
        fr.resume_instr = 0;
    }
    return r;
}
static feedback::Recorder ir_enter_feedback(const IRFunction& func) {
    // Issue #4568: one lookup per call. After the back-edge or entry
    // budget the row is cooled and `fb.on` stays false, so the timed
    // loop only tests that flag. Writes are relaxed atomics; no
    // ShapeProfiler lock. __top__ is the driver, not a queried define.
    feedback::Recorder fb;
    if (func.name.empty() || func.name == "__top__")
        return fb;
    if (!feedback::known_off(&func)) {
        if (feedback::fast_hit(&func))
            fb = feedback::enter_fast(&func);
        if (!fb.row) {
            feedback::EnterInfo info;
            info.key = &func;
            info.name = func.name.data();
            info.name_len = static_cast<std::uint32_t>(func.name.size());
            info.free_count = static_cast<std::uint32_t>(func.free_vars.size());
            info.arg_count = func.arg_count;
            info.nblocks = static_cast<std::uint32_t>(func.blocks.size());
            if (info.nblocks > feedback::kMaxBlocks)
                info.nblocks = feedback::kMaxBlocks;
            std::uint64_t h = ::aura::compiler::hash::kFnvOffsetBasis;
            std::uint32_t cursor = 0;
            for (std::uint32_t bi = 0; bi < func.blocks.size(); ++bi) {
                if (bi < info.nblocks)
                    info.bases[bi] = cursor;
                for (const auto& ins : func.blocks[bi].instructions) {
                    h ^= static_cast<std::uint64_t>(ins.opcode);
                    h *= ::aura::compiler::hash::kFnvPrime;
                    for (int k = 0; k < 4; ++k) {
                        h ^= ins.operands[k];
                        h *= ::aura::compiler::hash::kFnvPrime;
                    }
                    ++cursor;
                }
            }
            info.site_count = cursor;
            info.fingerprint = h;
            fb = feedback::enter_slow(info);
        }
    }
    if (!fb.row) {
        fb.arg_row = feedback::args_row(&func, func.name, func.arg_count);
        fb.free_count = static_cast<std::uint32_t>(func.free_vars.size());
    } else {
        fb.free_count = static_cast<std::uint32_t>(func.free_vars.size());
    }
    return fb;
}
static std::optional<Diagnostic> ir_result_slot_oob(const IRFunction& func,
                                                    const IRInstruction& instr,
                                                    const std::vector<EvalValue>& locals) {
    // Issue #217 Cycle 4: bounds-checked lookup_opcode. Issue #4620: the
    // frame is sized to the function's own slot count. Call / PrimCall
    // write operands[3] and Apply writes operands[2]; the opcode table's
    // has_result_slot flag only knows the operands[0] shape.
    auto& ops = instr.operands;
    if (auto* info = lookup_opcode(instr.opcode)) {
        const bool has_result = info->has_result_slot || instr.opcode == IROpcode::Call ||
                                instr.opcode == IROpcode::Apply;
        if (has_result) {
            const std::uint32_t res_op = ir_result_slot_operand(instr.opcode);
            if (ops[res_op] >= locals.size()) {
                return Diagnostic{ErrorKind::IRCorruption,
                                  std::format("{}: result slot {} out of bounds (function '{}')",
                                              info->name, ops[res_op], func.name)};
            }
        }
    }
    return std::nullopt;
}
IRInterpreter::RunResult IRInterpreter::run_function(const IRFunction& func,
                                                     std::vector<EvalValue>& locals,
                                                     std::span<const EvalValue> args) {
    if (auto blocked = ir_typed_entry_blocked_result(context_.metrics))
        return *blocked;
    if (func.blocks.empty())
        return std::unexpected(Diagnostic{ErrorKind::IRNoReturn, "empty function"}.with_suggestion(
            "the function body is empty"));
    // Issue #2292: after a nested PendingCall returns, resume at the
    // call site's block + instruction — not always entry_block with a
    // sticky resume_instr applied to every subsequent block (that leaked
    // the first completion's control flow / skipped Mul after recursive
    // Call, so fact/sum returned the base-case value).
    IrFnState st{*this,
                 &IRInterpreter::effect_deny_diagnostic,
                 module_,
                 context_,
                 metrics_,
                 strict_mode_,
                 call_stack_,
                 ex_stack_,
                 runtime_closures_,
                 runtime_minted_ids_,
                 empty_env_closure_by_func_,
                 const_string_cache_,
                 const_keyword_cache_,
                 const_symbol_cache_,
                 escape_maps_,
                 next_linear_id_,
                 cell_heap_,
                 next_cell_id_,
                 in_runtime_call_,
                 allocs_since_reclaim_};
    st.func = &func;
    st.locals = &locals;
    auto resume = ir_take_resume(call_stack_, func);
    std::uint32_t current = resume.current;
    std::size_t resume_once = resume.resume_once;
    bool have_resume = resume.have_resume;
    feedback::Recorder fb = ir_enter_feedback(func);
    std::unordered_set<std::uint32_t> frame_moved_locals;
    std::unordered_map<std::uint32_t, LinearBorrowCount> frame_borrowed_locals;
    std::uint32_t opcode_poll_n = 0;
    while (current < func.blocks.size()) {
        auto& block = func.blocks[current];
        std::size_t start_idx = 0;
        if (have_resume) {
            start_idx = resume_once;
            have_resume = false;
            resume_once = 0;
        }
        for (std::size_t ii = start_idx; ii < block.instructions.size(); ++ii) {
            auto& instr = block.instructions[ii];
            auto& ops = instr.operands;
            // Issue #3988: one poll per N opcodes. Soft/Off: helper is
            // one reject_enabled load. Production force-safepoint /
            // cancel → force_release_hold_budget_inbody (same as
            // check_gc_safepoint).
            if ((++opcode_poll_n % kHoldBudgetOpcodePollStride) == 0 &&
                aura_jit_poll_hold_budget_safepoint() != 0) {
                return std::unexpected(Diagnostic{ErrorKind::InternalError,
                                                  "hold-budget-cancel: outermost force-released"});
            }
            if ((opcode_poll_n % kHoldBudgetOpcodePollStride) == 0) {
                if (context_.evaluator)
                    context_.evaluator->release_cli_spawn_gate_on_owner_thread();
                if (aura_scheduler_fiber_preempt_poll != nullptr)
                    aura_scheduler_fiber_preempt_poll();
            }
            // Issue #4459: sweep only between instructions. The local counter
            // is a compare; the evaluator pair/vector counter is polled on
            // the same stride as the hold-budget check.
            // Issue #4474: the evaluator trigger is dynamic (live/32 from
            // the last mark, clamped) so a large live heap amortizes the
            // full-heap mark instead of paying it every 128 allocations.
            const auto reclaim_trigger = context_.evaluator
                                             ? context_.evaluator->file_heap_allocs_trigger()
                                             : kFileReclaimAllocs;
            if (allocs_since_reclaim_ >= reclaim_trigger ||
                ((opcode_poll_n % kHoldBudgetOpcodePollStride) == 0 && context_.evaluator &&
                 (context_.evaluator->file_heap_allocs_since_reclaim() >= reclaim_trigger ||
                  aura_gc_pending_reclaim())))
                maybe_reclaim_unreachable();
            // Issue #259: track type propagation coverage.
            // Bump total for every instruction; bump with_type
            // only when type_id was populated by lowering.
            // The ratio gives the propagation coverage %.
            if (context_.metrics) {
                context_.metrics->ir_instructions_total.fetch_add(1, std::memory_order_relaxed);
                if (instr.type_id != 0) {
                    context_.metrics->ir_instructions_with_type_total.fetch_add(
                        1, std::memory_order_relaxed);
                }
            }
            if (auto oob = ir_result_slot_oob(func, instr, locals))
                return std::unexpected(*oob);
            const auto oclass = opcode_class(instr.opcode);
            if (oclass == IROpcodeClass::Arith) {
                auto flow = ir_exec_arith(st, func, locals, instr, current, ii, fb);
                if (flow.kind == IrFlow::Kind::Ret) {
                    if (std::holds_alternative<PendingCall>(flow.result))
                        return std::get<PendingCall>(flow.result);
                    return std::get<EvalResult>(flow.result);
                }
                continue;
            }
            IrFlow flow;
            switch (instr.opcode) {
                case IROpcode::Nop:
                    break;
                // Arith handled above via kIROpcodeClass table (#910).
                case IROpcode::Add:
                case IROpcode::Sub:
                case IROpcode::Mul:
                case IROpcode::Div:
                    break;
                case IROpcode::Local:
                    if (!frame_moved_locals.empty() && frame_moved_locals.contains(ops[1])) {
                        locals[ops[0]] = linear_violation_error(
                            st, "use after move — linear value already consumed");
                        break;
                    }
                    flow = ir_exec_const(st, func, locals, args, instr, current, ii, fb);
                    break;
                case IROpcode::ConstI64:
                case IROpcode::ConstF64:
                case IROpcode::ConstString:
                case IROpcode::Arg:
                    flow = ir_exec_const(st, func, locals, args, instr, current, ii, fb);
                    break;
                    // Add/Sub/Mul/Div: handled by IROpcodeClass::Arith table path (#910).
                case IROpcode::Eq:
                case IROpcode::Lt:
                case IROpcode::Gt:
                case IROpcode::Le:
                case IROpcode::Ge:
                case IROpcode::And:
                case IROpcode::Or:
                case IROpcode::Not:
                    flow = ir_exec_compare(st, func, locals, args, instr, current, ii, fb);
                    break;
                case IROpcode::CastOp:
                    flow = ir_exec_cast(st, func, locals, args, instr, current, ii, fb);
                    break;
                case IROpcode::Branch:
                case IROpcode::GuardShape:
                case IROpcode::Jump:
                    flow = ir_exec_control(st, func, locals, args, instr, current, ii, fb);
                    break;
                case IROpcode::MakePair:
                case IROpcode::Car:
                case IROpcode::Cdr:
                case IROpcode::Raise:
                case IROpcode::TryBegin:
                case IROpcode::TryEnd:
                case IROpcode::HashRef:
                case IROpcode::HashSet:
                case IROpcode::HashRemove:
                case IROpcode::IsError:
                    flow = ir_exec_data(st, func, locals, args, instr, current, ii, fb);
                    break;
                case IROpcode::PrimCall:
                case IROpcode::Call:
                    flow = ir_exec_call(st, func, locals, args, instr, current, ii, fb);
                    break;
                case IROpcode::Return:
                case IROpcode::MakeClosure:
                case IROpcode::Capture:
                case IROpcode::CaptureRef:
                    flow = ir_exec_closure(st, func, locals, args, instr, current, ii, fb);
                    break;
                case IROpcode::Apply:
                    flow = ir_exec_apply(st, func, locals, args, instr, current, ii, fb);
                    break;
                case IROpcode::NewCell: {
                    const auto cell_id = alloc_cell();
                    note_reclaim_alloc(); // #4459
                    locals[ops[0]] = make_cell(cell_id);
                    break;
                }
                case IROpcode::CellSet: {
                    auto& cell_id_val = locals[ops[0]];
                    if (is_cell(cell_id_val)) {
                        // Issue #5640: a bridged OSR-handoff ref carries the
                        // high namespace bit; the interpreter index is the low part.
                        auto cell_id = as_cell_id(cell_id_val) &
                                       (aura::compiler::types::kClosureIdHighBit - 1);
                        if (cell_heap_.size() <= cell_id)
                            cell_heap_.resize(cell_id + 1, make_void());
                        // Issue #5735: escape-guided write-barrier elision!
                        // A strictly function-local NewCell (escape_map[cell] == NoEscape)
                        // cannot outlive the active request arena, so elide promotion.
                        const bool cell_is_local =
                            aura::escape::escape_enabled() && func.id < escape_maps_.size() &&
                            ops[0] < escape_maps_[func.id].size() &&
                            aura::escape::is_no_escape(escape_maps_[func.id][ops[0]]);
                        if (!cell_is_local && (aura_gc_barrier_load() & kAuraGcBarrierArena) != 0 &&
                            aura::req_arena::current_frame() != nullptr && context_.evaluator) {
                            context_.evaluator->arena_promote_value(locals[ops[1]], "global-set");
                        }
                        cell_heap_[cell_id] = locals[ops[1]];
                        if (ops[2] == 0xFFFFFFFEu) {
                            linear_moved_cells_.erase(cell_id);
                            linear_borrowed_cells_.erase(cell_id);
                        }
                    }
                    break;
                }
                case IROpcode::CellGet: {
                    auto& cell_id_val = locals[ops[1]];
                    if (is_cell(cell_id_val)) {
                        // Issue #5640: deopt spill / OSR handoff carry the
                        // bridged high bit; mask it back to the cell_heap_ index.
                        auto cell_id = as_cell_id(cell_id_val) &
                                       (aura::compiler::types::kClosureIdHighBit - 1);
                        auto stored =
                            (cell_id < cell_heap_.size()) ? cell_heap_[cell_id] : make_void();
                        // Issue #6061/#6062: per-cell moved check (never
                        // collides across calls/closures/shadowing).
                        if (linear_moved_cells_.contains(cell_id))
                            stored = linear_violation_error(
                                st, "use after move — linear value already consumed");
                        // A cell still names a linear id after Move consumed
                        // the heap entry. Reading it is a use-after-move.
                        if (is_linear(stored)) {
                            const auto lin_id = as_linear_id(stored);
                            if (lin_id >= linear_heap_.size() || !linear_heap_[lin_id].live)
                                stored = linear_violation_error(
                                    st, "use after move — linear value already consumed");
                        }
                        locals[ops[0]] = stored;
                    } else {
                        locals[ops[0]] = make_void();
                    }
                    break;
                }
                case IROpcode::TopCellLoad: {
                    if (context_.evaluator && ops[1] < context_.evaluator->cells().size())
                        locals[ops[0]] = context_.evaluator->cells()[ops[1]];
                    else
                        locals[ops[0]] = make_void();
                    break;
                }
                case IROpcode::TopCellStore: {
                    // Issue #4865: write a top-level value cell. ops[0] is
                    // the evaluator cell index (not a local slot), ops[1]
                    // is the value local.
                    if (context_.evaluator) {
                        auto& cells = context_.evaluator->cells();
                        if (ops[0] < cells.size()) {
                            // Issue #5490: keep #4789 nil-mark and #5190
                            // workspace seal semantics, and advance the
                            // generation a TW integer fast-path snapshot
                            // keys off.
                            context_.evaluator->store_cell_value(ops[0], locals[ops[1]]);
                            context_.evaluator->bump_cell_store_gen();
                        }
                    }
                    break;
                }
                case IROpcode::ConstBool: {
                    locals[ops[0]] = make_bool(ops[1] != 0);
                    break;
                }
                case IROpcode::ConstVoid: {
                    // #4502 step 4: ops[1] == 1 is the unspecified value.
                    locals[ops[0]] = ops[1] == 1 ? types::make_unspecified() : make_void();
                    break;
                }
                case IROpcode::Primitive: {
                    // Load a primitive value by slot index (#891: O(1) slot check, no name string)
                    auto prim_slot = ops[1];
                    if (context_.primitives.slot_lookup_fast(prim_slot)) {
                        locals[ops[0]] = types::make_primitive(prim_slot);
                    } else {
                        locals[ops[0]] = types::make_void();
                    }
                    break;
                }
                // ── M4 Linear ownership opcodes ────────────────────────
                // Issue #1515: when linear_ownership_state is stamped
                // (Owned/Borrowed/MutBorrowed/Moved), enforce the state
                // machine at each op site + record linear_check_pass /
                // violations once per path for production safety.
                case IROpcode::LinearWrap:
                case IROpcode::MoveOp:
                case IROpcode::BorrowOp:
                case IROpcode::MutBorrowOp:
                case IROpcode::DropOp:
                case IROpcode::RefCountOp:
                case IROpcode::ArenaPush:
                case IROpcode::ArenaPop:
                    flow = ir_exec_linear(st, func, locals, args, linear_heap_, linear_moved_cells_,
                                          linear_borrowed_cells_, frame_moved_locals,
                                          frame_borrowed_locals, instr, current, ii, fb);
                    break;
                default:
                    break;
            }
            if (flow.kind == IrFlow::Kind::Cont)
                continue;
            if (flow.kind == IrFlow::Kind::Next)
                goto next_block;
            if (flow.kind == IrFlow::Kind::Ret) {
                if (std::holds_alternative<PendingCall>(flow.result))
                    return std::get<PendingCall>(flow.result);
                return std::get<EvalResult>(flow.result);
            }
            // ── Runtime type assertion (strict mode only) ─────────
            if (strict_mode_ && instr.type_id != 0) {
                // Issue #217 Cycle 4: use lookup_opcode
                // helper for the bounds check + access.
                if (auto* info = lookup_opcode(instr.opcode); info && info->has_result_slot) {
                    auto rv =
                        check_runtime_type(instr.type_id, locals[ops[0]], std::string(info->name));
                    if (rv)
                        return std::unexpected(*rv);
                }
            }
        }
        ++current;
    next_block:;
    }
    return std::unexpected(Diagnostic{ErrorKind::IRNoReturn, "no return"}.with_suggestion(
        "all code paths must reach a return"));
}
// ── Runtime type checking implementation ─────────────────────
std::optional<aura::core::TypeTag> IRInterpreter::value_type_tag(const EvalValue& val) {
    using namespace aura::core;
    if (types::is_int(val))
        return TypeTag::INT;
    if (types::is_float(val))
        return TypeTag::FLOAT;
    if (types::is_bool(val))
        return TypeTag::BOOL;
    if (types::is_string(val))
        return TypeTag::STRING;
    if (types::is_pair(val))
        return TypeTag::PAIR;
    if (types::is_vector(val))
        return TypeTag::VECTOR;
    if (types::is_closure(val))
        return TypeTag::CLOSURE;
    if (types::is_void(val))
        return TypeTag::VOID;
    if (types::is_hash(val))
        return TypeTag::HASH;
    return std::nullopt;
}
std::optional<aura::diag::Diagnostic> IRInterpreter::check_runtime_type(std::uint32_t type_id,
                                                                        const EvalValue& val,
                                                                        std::string_view context) {
    if (!strict_mode_ || !context_.type_registry || type_id == 0)
        return std::nullopt;
    auto runtime_tag = value_type_tag(val);
    if (!runtime_tag)
        return std::nullopt; // unknown runtime type, skip
    auto expected_tid = context_.type_registry->resolve_runtime_type_id(type_id);
    if (!expected_tid.valid())
        return std::nullopt;
    auto expected_tag = context_.type_registry->tag_of(expected_tid);
    if (expected_tag == aura::core::TypeTag::DYNAMIC ||
        *runtime_tag == aura::core::TypeTag::DYNAMIC)
        return std::nullopt;
    if (*runtime_tag == expected_tag)
        return std::nullopt; // match
    return aura::diag::Diagnostic{
        aura::diag::ErrorKind::TypeError,
        std::format("runtime type mismatch in {}: expected {} got value of different type", context,
                    context_.type_registry->name_of(expected_tid))};
}
// ── Runtime reflection implementation ─────────────────────────
std::optional<ClosureSnapshot> IRInterpreter::inspect_closure(std::uint64_t closure_id) const {
    auto it = runtime_closures_.find(closure_id);
    if (it == runtime_closures_.end())
        return std::nullopt;
    auto& closure = it->second;
    std::string fname;
    if (closure.func_id < module_.functions.size())
        fname = module_.functions[closure.func_id].name;
    else
        fname = "<unknown>";
    return make_snapshot(closure_id, closure);
}
std::vector<ClosureSnapshot> IRInterpreter::list_closures() const {
    std::vector<ClosureSnapshot> result;
    result.reserve(runtime_closures_.size());
    for (auto& [id, closure] : runtime_closures_) {
        result.push_back(make_snapshot(id, closure));
    }
    return result;
}
// Helper: build ClosureSnapshot from runtime closure data
ClosureSnapshot IRInterpreter::make_snapshot(std::uint64_t id, const IRClosure& closure) const {
    std::string fname;
    std::vector<std::string> params, free_vars, param_types;
    std::string return_type = "Any";
    if (closure.func_id < module_.functions.size()) {
        auto& f = module_.functions[closure.func_id];
        fname = f.name;
        params = f.params;
        free_vars = f.free_vars;
        // Populate param_types from IR function params (M3 §8.2)
        for (auto& p : f.params) {
            param_types.push_back("Any");
        }
        // Try to get return type from the last Return instruction
        for (auto& block : f.blocks) {
            for (auto& instr : block.instructions) {
                if (instr.opcode == aura::ir::IROpcode::Return && instr.type_id != 0) {
                    if (context_.type_registry) {
                        auto tid = context_.type_registry->resolve_runtime_type_id(instr.type_id);
                        if (tid.valid())
                            return_type = std::string(context_.type_registry->name_of(tid));
                    } else {
                        return_type = "type:" + std::to_string(instr.type_id);
                    }
                }
            }
        }
    } else {
        fname = "<unknown>";
    }
    return ClosureSnapshot{.id = id,
                           .func_id = closure.func_id,
                           .func_name = std::move(fname),
                           .func_params = std::move(params),
                           .func_param_types = std::move(param_types),
                           .func_return_type = std::move(return_type),
                           .func_free_vars = std::move(free_vars),
                           .env = closure.env};
}
std::string IRInterpreter::type_of_closure(std::uint64_t closure_id) const {
    auto snap = inspect_closure(closure_id);
    if (!snap)
        return "<unknown>";
    std::string result = "(";
    for (std::size_t i = 0; i < snap->func_param_types.size(); i++) {
        if (i > 0)
            result += " ";
        result += snap->func_param_types[i];
    }
    result += " -> ";
    result += snap->func_return_type;
    result += ")";
    return result;
}
std::vector<CellSnapshot> IRInterpreter::list_cells() const {
    std::vector<CellSnapshot> result;
    result.reserve(cell_heap_.size());
    for (std::uint64_t id = 1; id < cell_heap_.size(); ++id) {
        result.push_back(CellSnapshot{.id = id, .value = cell_heap_[id]});
    }
    return result;
}
void IRInterpreter::collect_active_gc_roots(std::vector<std::int64_t>& closure_roots_out,
                                            std::uint64_t current_bridge_epoch) const {
    for (const auto& [id, ircl] : runtime_closures_) {
        // Issue #1513: skip epoch-stale closures (and those with
        // expired views) so GC root set does not pin dead closures.
        if (ircl.bridge_epoch != 0 && ircl.bridge_epoch != current_bridge_epoch)
            continue;
        if (!ircl.flat && !ircl.pool && ircl.body_id == aura::ast::NULL_NODE &&
            ircl.bridge_epoch != 0)
            continue; // expired by invalidate live-walk
        closure_roots_out.push_back(static_cast<std::int64_t>(id));
    }
}
const std::vector<EvalValue>* IRInterpreter::ir_env_thunk(void* ctx, std::uint64_t id) {
    return static_cast<const IRInterpreter*>(ctx)->ir_closure_env_for_reclaim(id);
}
const std::vector<EvalValue>* IRInterpreter::ir_closure_env_for_reclaim(std::uint64_t id) const {
    const auto it = runtime_closures_.find(id);
    if (it == runtime_closures_.end())
        return nullptr;
    return &it->second.env;
}
std::uint64_t IRInterpreter::alloc_cell() {
    if (!cell_reuse_.empty()) {
        const auto id = cell_reuse_.back();
        cell_reuse_.pop_back();
        if (id < cell_on_freelist_.size())
            cell_on_freelist_[id] = 0;
        if (cell_heap_.size() <= id)
            cell_heap_.resize(id + 1, make_void());
        cell_heap_[id] = make_void();
        linear_moved_cells_.erase(id);
        linear_borrowed_cells_.erase(id);
        return id;
    }
    const auto id = next_cell_id_++;
    if (cell_heap_.size() <= id)
        cell_heap_.resize(id + 1, make_void());
    cell_heap_[id] = make_void();
    if (cell_on_freelist_.size() <= id)
        cell_on_freelist_.resize(static_cast<std::size_t>(id) + 1, 0);
    return id;
}
void IRInterpreter::maybe_reclaim_unreachable() {
    if (reclaiming_ || !context_.evaluator)
        return;
    auto* ev = context_.evaluator;
    // Issue #5927: an IR hot loop never reaches the tree-walker visit
    // back-edge, so the process budget was never sampled there. The stride
    // caller throttles; the sample itself is one /proc read per 1024 calls.
    ev->sample_heap_budget();
    // Issue #5761: graduate a full fiber-private window (see the tree-walker
    // hook in maybe_reclaim_tw_unreachable).
    ev->maybe_graduate_fiber_private_heap();
    // Issue #4474: dynamic evaluator trigger (live/32 from the last mark,
    // clamped) — the IR-local counter keeps its own floor.
    const auto trigger = ev->file_heap_allocs_trigger();
    // Issue #5926: the tree-walker's due window also watches allocated bytes
    // and the budget-pressure sample. A few huge objects (strings, vectors,
    // JSON/ONNX payloads) stay far below the object-count trigger while RSS
    // climbs; without the byte leg the IR/JIT path never wakes the collector.
    const bool bytes_due = ev->file_heap_bytes_since_reclaim() >= ev->file_heap_bytes_trigger();
    const bool budget_due = ev->gc_budget_pressure_pending();
    if (allocs_since_reclaim_ < kFileReclaimAllocs &&
        ev->file_heap_allocs_since_reclaim() < trigger && !bytes_due && !budget_due &&
        !aura_gc_pending_reclaim())
        return;
    // Issue #5294: a channel payload decode is building a value in a C++
    // frame; its mints charged that window. Defer to the next allocation
    // outside the decode (see codec_inflight_roots.hh).
    if (codec_inflight_roots::collection_blocked())
        return;
    (void)reclaim_unreachable_now();
}
// Issue #4816: the sweep body without the allocation trigger. Called by the
// trigger above and by an explicit (gc-heap) through the ir_inflight
// reclaimer. Returns true when the mark/sweep ran, false when it stood down.
bool IRInterpreter::reclaim_unreachable_now() {
    if (reclaiming_ || !context_.evaluator)
        return false;
    auto* ev = context_.evaluator;
    // Issue #4747: a PLAIN tree-walker thread has its env frames and pins in
    // its thread-local default segment. Neither this sweep's extra_roots
    // (collect_tw_inflight_roots only adds THIS thread's walker roots plus
    // registered fiber segments) nor the registry can see them, so sweeping
    // here frees a live walker's roots: the CLI thread-backend fiber body read
    // a top-level define back as Void and then looped forever on the spliced
    // cells. Stand down exactly like the tree-walker sweep already does
    // (#2738 / #4713) and back off one trigger interval, so the skip is not
    // retried at the next instruction.
    // Issue #4768: assert the sweep gate BEFORE the stand-down read. A body
    // that starts now either shows up in that read (and this sweep stands
    // down) or waits in aura_fiber_body_enter until the release is done -
    // never both missed, so nothing is freed under a body that started
    // between the decision and the release.
    struct SweepGate {
        bool held;
        SweepGate()
            : held(aura_gc_sweep_try_begin()) {}
        ~SweepGate() {
            if (held)
                aura_gc_sweep_end();
        }
        SweepGate(const SweepGate&) = delete;
        SweepGate& operator=(const SweepGate&) = delete;
        SweepGate(SweepGate&&) = delete;
        SweepGate& operator=(SweepGate&&) = delete;
    } sweep_gate;
    if (!sweep_gate.held)
        return false;
    // Issue #4747/#5925: subtract every interpreter draining on THIS thread,
    // not just this one instance. The M:N scheduler stacks the root program's
    // suspended driver and the running fiber's driver on one worker thread;
    // ir_inflight is thread-local and collect() below gathers all of them, so
    // counting the root as "foreign" made every scheduler fiber's sweep stand
    // down for the whole run (32-fiber peak 245 MiB vs 217 MiB with reclaim
    // off). A drain on another thread is still foreign.
    const int local_ir_drivers =
        aura_scheduler_fibers_pinned() != 0 ? ir_inflight::distinct_drivers() : 1;
    const int foreign_drains = aura_ir_active_drains_total() - local_ir_drivers;
    // Issue #4768: snapshot BEFORE the stand-down read. A body that starts
    // after this line mints ids at/above the snapshot, and the sweep's
    // release keeps them instead of erasing a closure the mark never saw.
    aura_gc_sweep_publish_closure_hi(ev->closure_id_watermark());
    // Issue #4768: a thread-backend fiber body (CLI/serve) holds its live
    // values in a plain tree-walker segment of its worker thread - the
    // counters above cannot certify it while it sits in a primitive wait or
    // between frames, so it is the body counter that covers the whole body
    // lifetime. Any foreign body stands the sweep down.
    if (aura_tw_plain_walkers_other() > 0 || foreign_drains > 0 ||
        aura_fiber_bodies_running_other() > 0 || aura_fiber_spawn_starting() > 0 ||
        (aura_fiber_body_active() != 0 && aura_tw_plain_parked_now() > 0)) {
        // Issue #5729: leave the process-global request for the walker that
        // is still running: once it is alone it retries even though this
        // stand-down zeroed the allocation window.
        aura_gc_note_pending_reclaim();
        allocs_since_reclaim_ = 0;
        ev->reset_file_heap_allocs_since_reclaim();
        return false;
    }
    // Issue #4768: AURA_GC_RECLAIM_OFF disarms BOTH file-heap sweeps. The gate
    // sits HERE - after the trigger and after the stand-down checks - so the
    // skip counter it bumps means "this sweep would have run and the knob
    // stopped it", not "a sweep was called". The tree-walker sweep
    // (Evaluator::maybe_reclaim_tw_unreachable) consults the same knob at the
    // same point; before #4768 it had no gate at all, which is why every
    // control arm that used this knob still ran the walker's collector.
    if (::aura::config::raw(::aura::config::Key::AURA_GC_RECLAIM_OFF) != nullptr) {
        allocs_since_reclaim_ = 0;
        ev->reset_file_heap_allocs_since_reclaim();
        // A disarmed collector cannot serve the process-global request.
        aura_gc_clear_pending_reclaim();
        aura_gc_reclaim_off_note_ir_skip();
        return false;
    }
    // This sweep serves the process-global request. Clear at the commit point
    // (gate held, stand-down checks passed); a request that arrives while the
    // mark runs sets it again for the next walker.
    aura_gc_clear_pending_reclaim();
    struct Guard {
        bool& flag;
        explicit Guard(bool& f)
            : flag(f) {
            flag = true;
        }
        Guard(const Guard&) = delete;
        Guard& operator=(const Guard&) = delete;
        Guard(Guard&&) = delete;
        Guard& operator=(Guard&&) = delete;
        ~Guard() { flag = false; }
    } guard(reclaiming_);
    std::vector<EvalValue> roots;
    std::size_t nroots = 0;
    {
        std::scoped_lock lk(g_empty_env_closure_mu);
        nroots = empty_env_closure_by_func_.size();
    }
    for (const auto& fr : call_stack_)
        nroots += fr.locals.size() + fr.args.size();
    for (const auto& le : linear_heap_) {
        if (le.live)
            ++nroots;
    }
    roots.reserve(nroots);
    for (const auto& fr : call_stack_) {
        roots.insert(roots.end(), fr.locals.begin(), fr.locals.end());
        roots.insert(roots.end(), fr.args.begin(), fr.args.end());
    }
    for (const auto& le : linear_heap_) {
        if (le.live)
            roots.push_back(le.value);
    }
    {
        std::scoped_lock lk(g_empty_env_closure_mu);
        for (const auto& entry : empty_env_closure_by_func_)
            roots.push_back(make_closure(entry.second));
    }
    // Issue #4608: the const string caches hold string indices into
    // the evaluator's string heap. They are roots: a cached index must
    // never be released under the cache.
    for (const auto& entry : const_string_cache_)
        roots.push_back(entry.second);
    for (const auto& entry : const_keyword_cache_)
        roots.push_back(entry.second);
    // Issue #4481: absorb TW-side in-flight roots (call-env bindings,
    // pinned arg vectors, live results). This sweep fires at IR instruction
    // boundaries that can be nested inside a live TW evaluation; without
    // the TW side, runtime-created closures referenced only from TW call-env
    // pairs were treated as unreachable and erased ("cannot call: value",
    // #4481 reopen).
    ev->collect_tw_inflight_roots(roots);
    // Issue #5057 AC3: the EnvId half of the same root set. The file-mode
    // frame mark roots these Envs' parent chains and snapshot source
    // frames instead of treating every frame as a root.
    std::vector<const Env*> live_envs;
    ev->collect_tw_inflight_envs(live_envs);
    // Issue #4747: the missing direction of #4617, IR -> IR. A workspace define
    // called from another workspace define runs on that define's OWN
    // IRInterpreter (IRDefineEnvBinding), so at this instruction boundary the
    // CALLER's interpreter is suspended mid-frame on this same thread. The
    // sweep above only walks THIS interpreter's call_stack_/linear_heap_/cells,
    // so a reclaim fired here released the caller's live loop variables: rows
    // it had already built came back spliced into the callee's arguments and
    // the caller's accumulator list was re-minted underneath it (a repeated
    // call returned 24 elements instead of 22, or looped forever on the cycle).
    // The provider stack is thread-local and every drain publishes its frames
    // (#4617), so asking it here covers every suspended interpreter on this
    // thread — including this one, whose own roots are pushed twice (a
    // duplicate root is harmless; the mark is conservative).
    std::vector<std::int64_t> outer_ir_roots;
    if (ir_inflight::collect(outer_ir_roots) > 0) {
        roots.reserve(roots.size() + outer_ir_roots.size());
        for (const auto raw : outer_ir_roots)
            roots.push_back(types::EvalValue(raw));
    }
    std::vector<std::uint64_t> live_ir;
    std::vector<std::uint8_t> live_cells;
    Evaluator::FileModeReclaimView view;
    view.extra_roots = roots;
    view.live_envs = live_envs;
    view.ir_cells = cell_heap_;
    view.ir_closure_env = &IRInterpreter::ir_env_thunk;
    view.ir_ctx = this;
    view.live_ir = &live_ir;
    view.live_ir_cells = &live_cells;
    if (!ev->reclaim_file_mode_unreachable(view)) {
        // Skipped. Do not erase from an empty live set. Back off so a
        // panic window is not a reclaim attempt on every opcode.
        allocs_since_reclaim_ = 0;
        ev->reset_file_heap_allocs_since_reclaim();
        return false;
    }
    std::unordered_set<std::uint64_t> live(live_ir.begin(), live_ir.end());
    for (auto it = runtime_closures_.begin(); it != runtime_closures_.end();) {
        if (live.contains(it->first)) {
            ++it;
            continue;
        }
        runtime_minted_ids_.erase(it->first);
        note_runtime_closure_erased(it->first);
        it = runtime_closures_.erase(it);
    }
    {
        std::scoped_lock lk(g_empty_env_closure_mu);
        for (auto it = empty_env_closure_by_func_.begin();
             it != empty_env_closure_by_func_.end();) {
            if (runtime_closures_.contains(it->second))
                ++it;
            else
                it = empty_env_closure_by_func_.erase(it);
        }
    }
    if (live_cells.size() == cell_heap_.size()) {
        for (std::size_t i = 1; i < cell_heap_.size() && i < next_cell_id_; ++i) {
            const bool on = i < cell_on_freelist_.size() && cell_on_freelist_[i] != 0;
            if (live_cells[i] != 0 || on)
                continue;
            cell_heap_[i] = make_void();
            if (cell_on_freelist_.size() <= i)
                cell_on_freelist_.resize(i + 1, 0);
            cell_on_freelist_[i] = 1;
            cell_reuse_.push_back(i);
        }
    }
    allocs_since_reclaim_ = 0;
    return true;
}
} // namespace aura::compiler
// Issue #5640: OSR handoff bridge. service_exec_jit re-bases the
// interpreter's cell refs into the kClosureIdHighBit namespace and the JIT
// runtime routes those values (and IR closure ids) here. Everything runs on
// the active interpreter instance — cell_heap_ / runtime_closures_ are
// per-instance, so a different instance would resolve every capture to void.
extern "C" int aura_ir_bridge_cell_get(std::uint64_t idx, std::int64_t* out) noexcept {
    if (!out)
        return 0;
    auto* ip = aura::compiler::IRInterpreter::active_instance();
    if (!ip)
        return 0;
    if (auto value = ip->inspect_cell(idx)) {
        *out = value->val;
        return 1;
    }
    return 0;
}
extern "C" int aura_ir_bridge_cell_set(std::uint64_t idx, std::int64_t val) noexcept {
    auto* ip = aura::compiler::IRInterpreter::active_instance();
    if (!ip)
        return 0;
    return ip->store_cell(idx, aura::compiler::types::EvalValue(val)) ? 1 : 0;
}
extern "C" int aura_ir_bridge_call_closure(std::uint64_t id, const std::int64_t* args,
                                           std::uint32_t argc, std::int64_t* out) noexcept {
    if (!out || (argc != 0 && !args))
        return 0;
    auto* ip = aura::compiler::IRInterpreter::active_instance();
    if (!ip)
        return 0;
    try {
        std::vector<aura::compiler::types::EvalValue> vargs;
        vargs.reserve(argc);
        for (std::uint32_t i = 0; i < argc; ++i)
            vargs.emplace_back(args[i]);
        auto res = ip->call_closure_via_dispatch(id, vargs);
        if (!res)
            return 0;
        *out = res->val;
        return 1;
    } catch (...) {
        // [SILENCE-PRIM-#4936] the JIT ABI is noexcept: report failure as 0
        // instead of unwinding through generated code.
        return 0;
    }
}
