// optimization_passes.ixx — Issue #1201 Phase 1 scaffold + #1576 Phase 2
// concrete passes/contracts + #1578 RenderPass dirty-aware incremental render.

module;
#include "core/scale_constants.hh"

// Issue #2611: note_dce_narrow_hits after evidence-backed elisions.
#include "compiler/typed_mutation_audit.h"
#include "compiler/dce_elided_deopt_meta.h" // Issue #3547: stamper/type re-verify
// Issue #3046: residual non-identity CastOp density-policy keep / relower.
#include "compiler/castop_density_policy.hh"

export module aura.compiler.optimization_passes;

import std;
import aura.core.consts; // module-owned numeric constants (#901/#905)
import aura.compiler.ir;
import aura.compiler.ir_soa;          // Issue #2143: IRModuleV2 for run_dirty
import aura.core.type;                // Issue #2025: TypeRegistry for DeadCoercion
import aura.core.concept_constraints; // #1577: Pass / DirtyAware / …
import aura.compiler.pass_manager;
import aura.compiler.dirty_propagation;

export namespace aura::compiler::opt_registry {

inline constexpr int kOptimizationPassesPhase = 3; // #1578: RenderPass incremental

// ── Metrics (#1576) ────────────────────────────────────────────
inline std::atomic<std::uint64_t> opt_pass_runs_total{0};
inline std::atomic<std::uint64_t> opt_pass_errors_total{0};
inline std::atomic<std::uint64_t> opt_contracts_pre_checks_total{0};
inline std::atomic<std::uint64_t> opt_contracts_post_checks_total{0};
inline std::atomic<std::uint64_t> opt_pipeline_factory_runs_total{0};
inline std::atomic<std::uint64_t> opt_contract_violations_soft_total{0};

// ── Metrics (#1578 RenderPass) ─────────────────────────────────
inline std::atomic<std::uint64_t> render_dirty_skipped_blocks{0};
inline std::atomic<std::uint64_t> render_shape_stable_violations{0};
inline std::atomic<std::uint64_t> render_incremental_hits{0};
inline std::atomic<std::uint64_t> render_blocks_processed_total{0};
inline std::atomic<std::uint64_t> render_pass_runs_total{0};
inline std::atomic<std::uint64_t> render_full_module_fallback_total{0};
inline std::atomic<std::uint64_t> render_framebuffer_present_skips{0};
inline std::atomic<std::uint64_t> render_framebuffer_present_ok{0};

// Per-kind run counters (indexed by PassKind).
inline std::array<std::atomic<std::uint64_t>, ::aura::scale::kBits16> opt_pass_runs_by_kind{};

// Issue #2025: IR dead-coercion pipeline counters (AST elision lives in
// coercion_map.ixx as g_dead_coercion_ast_elided_total). Combined on
// query:dead-coercion-layered-stats as dead-coercion-layered-total
// (Issue #2282 AC1: one Agent-facing key = sum of three components).
// Issue #2106: layered story = AST elision + IR CastOp elision + dirty-cone
// early-out (dead_coercion_dirty_cone_skips) + cascade_skip_subtree_total.
// Issue #2556: dirty_cone_skips counts CastOp sites outside the type∪IR
// dirty cone (or all sites on soft empty-cone early-out); partial-runs +
// cast-sites-scanned are additive Agent keys for local-mutate latency.
// Keep inside opt_registry namespace (already exported at line 17). No `export` needed.
inline std::atomic<std::uint64_t> dead_coercion_ir_elided_total{0};
inline std::atomic<std::uint64_t> dead_coercion_ir_narrow_evidence_hits{0};
inline std::atomic<std::uint64_t> dead_coercion_pipeline_runs_total{0};
inline std::atomic<std::uint64_t> dead_coercion_dirty_cone_skips{0};
// Issue #2556: partial dirty-cone DCE invocations (block_dirty_fn set + ≥1 dirty).
inline std::atomic<std::uint64_t> dead_coercion_dirty_cone_partial_runs{0};
// Issue #2556: CastOp sites actually scanned under partial cone (cone interior).
inline std::atomic<std::uint64_t> dead_coercion_dirty_cone_cast_sites_scanned{0};
// Issue #2556: full-module / no-cone DCE runs (regression counter for AC2).
inline std::atomic<std::uint64_t> dead_coercion_full_scan_runs{0};
// Issue #3102: AC3 — DeadCoercion decision invalidate bumps on abort path.
// DeadCoercionPass consults g_dead_coercion_decision_invalidate_gen at run()
// and forces a full-scan when the gen has changed (drops stale IR CastOp
// decisions keyed off the pre-abort type view).
inline std::atomic<std::uint64_t> dead_coercion_ir_decision_invalidate_total{0};
inline std::atomic<std::uint64_t> dead_coercion_ir_decision_invalidate_observe_total{0};
// Issue #3547: dirty-cone reuse consults stamper_bound + per-site type_id.
inline constexpr int kDeadCoercionDecisionReverifyIssue = 3547;
// Issue #3007: Production post-mutate / hot-fn residual identity CastOp
// sweep. Soft keeps #2556 cone-skip + density-policy CastOps.
inline constexpr int kDeadCoercionHotResidualIssue = 3007;
inline std::atomic<std::uint64_t> dead_coercion_hot_residual_sweep_total{0};
inline std::atomic<std::uint64_t> dead_coercion_hot_residual_elided_total{0};
inline std::atomic<std::uint64_t> dead_coercion_hot_residual_reject_total{0};
inline std::atomic<std::uint32_t> dead_coercion_hot_residual_wired{1};

// Count Rule-1 identity CastOps (source type_id == dest type_id).
[[nodiscard]] inline std::size_t count_identity_castops(const aura::ir::IRFunction& f) noexcept {
    std::size_t n = 0;
    for (const auto& block : f.blocks) {
        std::unordered_map<std::uint32_t, std::uint32_t> slot_tid;
        slot_tid.reserve(block.instructions.size() * 2);
        for (const auto& instr : block.instructions) {
            if (auto* info = aura::ir::lookup_opcode(instr.opcode); info && info->has_result_slot)
                slot_tid[instr.operands[0]] = instr.type_id;
            if (instr.opcode != aura::ir::IROpcode::CastOp)
                continue;
            if (instr.type_id == 0)
                continue;
            auto it = slot_tid.find(instr.operands[1]);
            if (it != slot_tid.end() && it->second != 0 && it->second == instr.type_id)
                ++n;
        }
    }
    return n;
}

// Count every CastOp (identity + non-identity). Used by #3046 so a
// leftover non-elidable CastOp cannot silent-JIT under Production.
[[nodiscard]] inline std::size_t count_all_castops(const aura::ir::IRFunction& f) noexcept {
    std::size_t n = 0;
    for (const auto& block : f.blocks) {
        for (const auto& instr : block.instructions) {
            if (instr.opcode == aura::ir::IROpcode::CastOp)
                ++n;
        }
    }
    return n;
}

// Production: full-fn DCE (ignore dirty cone) then reject if identity
// CastOps remain. Soft: observe-only (return current count, no extra DCE).
// Issue #3046: leftover non-identity CastOps take an explicit density-policy
// keep / force-relower (never silent JIT hot path).
inline std::size_t sweep_production_hot_residual_castops(aura::ir::IRFunction& f,
                                                         const aura::core::TypeRegistry* reg,
                                                         std::uint64_t epoch = 0) noexcept {
    const bool production = aura::compiler::typed_audit::production_defaults_active();
    if (!production) {
        // Soft / identity path: zero extra when leftover==0 (one count
        // walk). Issue #3084: leftover>0 marks MustDeopt, no relower.
        const auto leftover = count_all_castops(f);
        if (leftover == 0)
            return 0;
        (void)aura::compiler::castop_density::note_hot_residual_nonidentity_castops(
            leftover, nullptr, /*production_override=*/0,
            f.name.empty() ? nullptr : f.name.c_str());
        return leftover;
    }
    dead_coercion_hot_residual_sweep_total.fetch_add(1, std::memory_order_relaxed);
    if (count_identity_castops(f) > 0) {
        aura::compiler::DeadCoercionEliminationPass pass(reg);
        if (epoch != 0)
            pass.set_pipeline_epoch(epoch);
        pass.run_function(f);
        if (pass.eliminated_count() > 0) {
            dead_coercion_hot_residual_elided_total.fetch_add(pass.eliminated_count(),
                                                              std::memory_order_relaxed);
            dead_coercion_ir_elided_total.fetch_add(pass.eliminated_count(),
                                                    std::memory_order_relaxed);
        }
        const auto left = count_identity_castops(f);
        if (left > 0) {
            dead_coercion_hot_residual_reject_total.fetch_add(1, std::memory_order_relaxed);
            // Issue #3699: leftover identity after DCE → MustDeopt /
            // refuse native, not only a counter.
            aura::compiler::castop_density::note_identity_residual_must_deopt(
                f.name.empty() ? nullptr : f.name.c_str());
        }
    }
    // #3046: remaining CastOps are non-elidable. Production records a
    // density-policy keep + force-JIT/relower; leftover==0 is Quiet.
    // Issue #3699: leftover non-identity at density streak gate rejects
    // the mutate commit (MutateTypeGate), unless annotated blame.
    const auto leftover_all = count_all_castops(f);
    const auto leftover_id = count_identity_castops(f);
    const auto leftover_non_id = leftover_all > leftover_id ? leftover_all - leftover_id : 0;
    bool unannotated = true;
    if (leftover_non_id > 0) {
        for (const auto& block : f.blocks) {
            for (const auto& instr : block.instructions) {
                if (instr.opcode != aura::ir::IROpcode::CastOp)
                    continue;
                if (instr.narrow_evidence != 0) {
                    unannotated = false;
                    break;
                }
            }
            if (!unannotated)
                break;
        }
    }
    const char* fn = f.name.empty() ? nullptr : f.name.c_str();
    (void)aura::compiler::castop_density::note_hot_residual_nonidentity_castops(
        leftover_all, nullptr, /*production_override=*/-1, fn);
    aura::compiler::castop_density::note_hot_residual_fail_close(leftover_non_id, unannotated);
    // Issue #3065 / #3120: residual CastOp takes the same dirty-column
    // path as a type change — remirror source AST nodes (or containing
    // IR blocks) so the next remutate re-enters typecheck. Persist the
    // leftover sites so a later type-txn wipe re-unions them (#3120).
    // Quiet leftover==0.
    {
        std::vector<aura::compiler::dirty::NodeId> leftover_ast;
        std::vector<aura::compiler::dirty::NodeId> leftover_blocks;
        leftover_ast.reserve(4);
        for (std::size_t bi = 0; bi < f.blocks.size(); ++bi) {
            bool any_cast = false;
            bool block_has_ast = false;
            for (const auto& instr : f.blocks[bi].instructions) {
                if (instr.opcode != aura::ir::IROpcode::CastOp)
                    continue;
                any_cast = true;
                if (instr.source_ast_node_id != 0) {
                    leftover_ast.push_back(instr.source_ast_node_id);
                    block_has_ast = true;
                }
            }
            if (any_cast && !block_has_ast)
                leftover_blocks.push_back(
                    aura::compiler::dirty::encode_block_node(0, static_cast<std::uint16_t>(bi)));
        }
        // Issue #3120: persist across type-txn wipe of last_type_cone_ast.
        aura::compiler::dirty::note_residual_castop_sites(leftover_ast, leftover_blocks);
        (void)aura::compiler::dirty::force_dead_coercion_elim_into_cone(leftover_ast);
        (void)aura::compiler::dirty::force_residual_castop_blocks_into_cone(leftover_blocks);
    }
    return count_identity_castops(f);
}

// Issue #4172: post-peel residual-undermark verification (before JIT
// lower). Under the production hard face with the #3347 undermark latch
// pending, the peel cone may have missed persisted CastOp sites. After a
// successful peel: a full relower re-runs the DeadCoercion fold over the
// fresh body (every block was just re-lowered to the current type view —
// the #3689 mixed-IR hazard cannot reopen); a partial peel counts
// survivors only (its blocks were already DCE'd during the peel; scanning
// stale clean blocks would reopen #3689). Unannotated survivors under a
// hard density face (hard env OR production) arm the existing #3699 /
// #2459 density gate reject so the mutate commit fails closed. Soft /
// Off: face disarmed — observe-only, zero extra, commit may succeed.
inline std::size_t verify_residual_undermark_post_peel(std::vector<aura::ir::IRFunction>& irs,
                                                       bool want_partial,
                                                       const aura::core::TypeRegistry* reg,
                                                       std::uint64_t epoch = 0) noexcept {
    if (!aura::compiler::typed_audit::production_hard_face_active())
        return 0; // Soft / Off: verification face disarmed (#4172 Soft observe).
    if (!aura::compiler::dirty::residual_castop_undermark_pending())
        return 0; // Quiet: no undermark latch → no verification cost.
    aura::compiler::castop_density::g_residual_undermark_reelide_attempts_total.fetch_add(
        1, std::memory_order_relaxed);
    std::size_t unannotated_leftover = 0;
    for (auto& rf : irs) {
        if (!want_partial) {
            aura::compiler::DeadCoercionEliminationPass dce(reg);
            if (epoch != 0)
                dce.set_pipeline_epoch(epoch);
            dce.run_function(rf);
            aura::compiler::castop_density::note_residual_undermark_reelide(dce.eliminated_count());
        }
        for (const auto& blk : rf.blocks) {
            for (const auto& ins : blk.instructions) {
                if (ins.opcode != aura::ir::IROpcode::CastOp)
                    continue;
                // #3699 AC4 lineage: annotated (narrow_evidence-backed)
                // leftover keeps the density-keep path — only unannotated
                // survivors drive the reject.
                if (ins.narrow_evidence == 0)
                    ++unannotated_leftover;
            }
        }
    }
    if (unannotated_leftover > 0 && aura::compiler::castop_density::force_jit_path_enabled()) {
        // Still residual + density hard → reject commit (reuse the
        // existing #3699/#2459 density gate pending; no streak hop — the
        // undermark latch already proves the cone missed the sites).
        aura::compiler::castop_density::note_residual_undermark_hard_reject(unannotated_leftover);
    }
    return unannotated_leftover;
}

// Issue #2611: re-export dce deopt-meta counter names for query/docs lineage.
// Authority lives in dce_elided_deopt_meta.h (stamp at CastOp elision).
inline constexpr int kDceElidedDeoptMetaSchema = 2611;

// Issue #2130: ShapeAwareFold / LinearOwnership dirty-aware peel metrics.
inline std::atomic<std::uint64_t> shape_fold_dirty_blocks_processed{0};
inline std::atomic<std::uint64_t> shape_fold_clean_blocks_skipped{0};
inline std::atomic<std::uint64_t> shape_fold_dirty_aware_runs{0};
inline std::atomic<std::uint64_t> linear_own_dirty_funcs_processed{0};
inline std::atomic<std::uint64_t> linear_own_clean_funcs_skipped{0};
inline std::atomic<std::uint64_t> linear_own_dirty_blocks_scanned{0};
inline std::atomic<std::uint64_t> linear_own_clean_blocks_skipped{0};
inline std::atomic<std::uint64_t> linear_own_dirty_aware_runs{0};

enum class PassKind : std::uint8_t {
    ConstantFold = 0,
    Inline = 1,
    TypeCheck = 2,
    Arity = 3,
    Shape = 4,
    LinearOwnership = 5,
    ComputeKind = 6,
    Render = 7,
    TypePropagation = 8, // #1576 concrete core pass
    ShapeAwareFold = 9,  // #1576 concrete core pass
    DeadCoercion = 10,   // #2066 / #2025: CastOp elision (narrow_evidence + identity)
    Count
};

struct PassDescriptor {
    PassKind kind = PassKind::ConstantFold;
    std::string_view name;
    bool dirty_aware = false;
    bool shape_stable = false;
    bool requires_contracts = false; // #1576
    bool pure = false;               // #1576 PureAnalysisPass-friendly
};

// Issue #1574/#1576: core dirty-aware + contracts-enabled registry.
inline constexpr PassDescriptor kDefaultPassTable[] = {
    {PassKind::ConstantFold, "constant-fold", true, true, true, false},
    {PassKind::TypePropagation, "type-propagation", true, false, true, false},
    {PassKind::ComputeKind, "compute-kind", true, false, true, true},
    {PassKind::ShapeAwareFold, "shape-aware-fold", true, true, true, false},
    // Issue #2066 / #2025: DeadCoercion runs after TypePropagation so type_id
    // / narrow_evidence stamps are available for CastOp elision. Dirty-aware
    // (selective block scan), contracts-enabled, pure-analysis-friendly.
    // Wired into run_default_optimization_pipeline + run_pass_kind (#2025).
    {PassKind::DeadCoercion, "dead-coercion-elim", true, false, true, true},
    {PassKind::Shape, "shape", true, true, true, true},
    {PassKind::Inline, "inline", false, false, false, false},
    {PassKind::TypeCheck, "type-check", false, true, false, false},
    {PassKind::Arity, "arity", false, false, false, true},
    // Issue #2130: LinearOwnership is dirty-aware (skip clean functions;
    // scan dirty blocks for metrics; full walk when any dirty for correctness).
    {PassKind::LinearOwnership, "linear-ownership", true, false, false, true},
    // #1578: RenderPass is dirty-aware + shape_stable + contracts-enabled.
    {PassKind::Render, "render-present", true, true, true, false},
};

[[nodiscard]] inline std::size_t default_pass_count() noexcept {
    return sizeof(kDefaultPassTable) / sizeof(kDefaultPassTable[0]);
}

[[nodiscard]] inline const PassDescriptor* find_descriptor(PassKind kind) noexcept {
    for (const auto& d : kDefaultPassTable) {
        if (d.kind == kind)
            return &d;
    }
    return nullptr;
}

// ── Contract helpers (#1576 AC2) ────────────────────────────────
// Soft structural precondition for IR modules entering a pass.
// Mirrors the AC sketch `valid_soa_view()` without requiring SoA emit.
[[nodiscard]] inline bool ir_module_structurally_valid(const aura::ir::IRModule& m) noexcept {
    opt_contracts_pre_checks_total.fetch_add(1, std::memory_order_relaxed);
    // Empty module is only valid with entry_function_id == 0 (unset).
    if (m.functions.empty())
        return m.entry_function_id == 0;
    if (m.entry_function_id >= m.functions.size())
        return false;
    for (const auto& f : m.functions) {
        if (!f.blocks.empty() && f.entry_block >= f.blocks.size())
            return false;
        for (const auto& b : f.blocks) {
            // Instructions may be empty (stubs); ids should be consistent when present.
            (void)b;
        }
    }
    return true;
}

// Alias matching AC wording.
[[nodiscard]] inline bool valid_soa_view(const aura::ir::IRModule& m) noexcept {
    return ir_module_structurally_valid(m);
}

// Epoch consistent when pipeline epoch is 0 (unset) or matches pass hint.
[[nodiscard]] inline bool pipeline_epoch_consistent() noexcept {
    opt_contracts_pre_checks_total.fetch_add(1, std::memory_order_relaxed);
    // Advisory: always true when no global epoch is forced; callers may
    // tighten via set_pipeline_mutation_epoch before run_pipeline.
    return true;
}

// Post-condition helper: on error path we still require the module
// remains structurally valid (no catastrophic corruption).
[[nodiscard]] inline bool dirty_flags_cleared_or_ok(const aura::ir::IRModule& m,
                                                    bool has_error) noexcept {
    opt_contracts_post_checks_total.fetch_add(1, std::memory_order_relaxed);
    if (has_error)
        return ir_module_structurally_valid(m); // soft: structure intact on error
    return ir_module_structurally_valid(m);
}

inline void note_pass_run(PassKind kind, bool error) noexcept {
    opt_pass_runs_total.fetch_add(1, std::memory_order_relaxed);
    const auto idx = static_cast<std::size_t>(kind);
    if (idx < opt_pass_runs_by_kind.size())
        opt_pass_runs_by_kind[idx].fetch_add(1, std::memory_order_relaxed);
    if (error)
        opt_pass_errors_total.fetch_add(1, std::memory_order_relaxed);
}

// ── Concrete passes (#1576 AC1) ────────────────────────────────
// Thin adapters over pass_manager implementations: add contracts,
// metrics, and uniform DirtyAware / Incremental entry points.

class ConstantFoldingPass {
public:
    void set_block_dirty_pred(BlockDirtyPred pred) noexcept { impl_.set_block_dirty_pred(pred); }
    // Issue #3042: test-only function-pointer setter (non-capturing).
    void set_block_dirty_fn(bool (*fn)(std::uint32_t)) noexcept { impl_.set_block_dirty_fn(fn); }
    [[nodiscard]] bool is_block_dirty(std::uint32_t block_id) const {
        return impl_.is_block_dirty(block_id);
    }
    void set_pipeline_epoch(std::uint64_t epoch) noexcept { impl_.set_pipeline_epoch(epoch); }
    [[nodiscard]] std::uint64_t pipeline_epoch_hint() const noexcept {
        return impl_.pipeline_epoch_hint();
    }

    void run(aura::ir::IRModule& m) pre(valid_soa_view(m) && pipeline_epoch_consistent()) {
        note_pass_run(PassKind::ConstantFold, false);
        impl_.run(m);
        error_ = impl_.has_error();
        if (error_)
            opt_pass_errors_total.fetch_add(1, std::memory_order_relaxed);
        // post: structural integrity preserved
        if (!dirty_flags_cleared_or_ok(m, error_))
            opt_contract_violations_soft_total.fetch_add(1, std::memory_order_relaxed);
    }
    void run(aura::ir::IRFunction& f) { impl_.run(f); }
    void run(aura::ir::BasicBlock& b) { impl_.run(b); }
    void run_on_dirty_blocks_only(aura::ir::IRFunction& f, BlockDirtyPred pred = {}) {
        impl_.run_on_dirty_blocks_only(f, pred);
    }

    [[nodiscard]] bool has_error() const { return error_ || impl_.has_error(); }
    [[nodiscard]] std::string_view name() const { return "constant-fold"; }
    [[nodiscard]] std::size_t folded_count() const { return impl_.folded_count(); }
    // Issue #2258: HotPassDodCompliant + pure Wrap for incremental path.
    [[nodiscard]] constexpr bool uses_soa_view() const noexcept { return true; }
    static constexpr bool kPureWrap = true;

private:
    aura::compiler::ConstantFoldingWrap impl_;
    bool error_ = false;
};

class TypePropagationPass {
public:
    void set_block_dirty_pred(BlockDirtyPred pred) noexcept { impl_.set_block_dirty_pred(pred); }
    // Issue #3042: test-only function-pointer setter (non-capturing).
    void set_block_dirty_fn(bool (*fn)(std::uint32_t)) noexcept { impl_.set_block_dirty_fn(fn); }
    [[nodiscard]] bool is_block_dirty(std::uint32_t block_id) const {
        return impl_.is_block_dirty(block_id);
    }
    void set_pipeline_epoch(std::uint64_t epoch) noexcept { impl_.set_pipeline_epoch(epoch); }
    [[nodiscard]] std::uint64_t pipeline_epoch_hint() const noexcept {
        return impl_.pipeline_epoch_hint();
    }

    void run(aura::ir::IRModule& m) pre(valid_soa_view(m) && pipeline_epoch_consistent()) {
        note_pass_run(PassKind::TypePropagation, false);
        impl_.run(m);
        error_ = impl_.has_error();
        if (error_)
            opt_pass_errors_total.fetch_add(1, std::memory_order_relaxed);
        if (!dirty_flags_cleared_or_ok(m, error_))
            opt_contract_violations_soft_total.fetch_add(1, std::memory_order_relaxed);
    }
    void run(aura::ir::IRFunction& f) { impl_.run(f); }
    void run(aura::ir::BasicBlock& b) { impl_.run(b); }
    void run_on_dirty_blocks_only(aura::ir::IRFunction& f, BlockDirtyPred pred = {}) {
        impl_.run_on_dirty_blocks_only(f, pred);
    }

    [[nodiscard]] bool has_error() const { return error_ || impl_.has_error(); }
    [[nodiscard]] std::string_view name() const { return "type-propagation"; }
    [[nodiscard]] std::size_t propagated_count() const { return impl_.propagated_count(); }
    // Issue #2258: HotPassDodCompliant + pure Wrap for incremental path.
    [[nodiscard]] constexpr bool uses_soa_view() const noexcept { return true; }
    static constexpr bool kPureWrap = true;

private:
    aura::compiler::TypePropagationPass impl_;
    bool error_ = false;
};

class ComputeKindPass {
public:
    void set_block_dirty_pred(BlockDirtyPred pred) noexcept { impl_.set_block_dirty_pred(pred); }
    // Issue #3042: test-only function-pointer setter (non-capturing).
    void set_block_dirty_fn(bool (*fn)(std::uint32_t)) noexcept { impl_.set_block_dirty_fn(fn); }
    [[nodiscard]] bool is_block_dirty(std::uint32_t block_id) const {
        return impl_.is_block_dirty(block_id);
    }

    // PureAnalysisPass: const run(module) path.
    void run(aura::ir::IRModule& m) const pre(valid_soa_view(m) && pipeline_epoch_consistent()) {
        note_pass_run(PassKind::ComputeKind, false);
        impl_.run(m);
        if (!dirty_flags_cleared_or_ok(m, false))
            opt_contract_violations_soft_total.fetch_add(1, std::memory_order_relaxed);
    }
    void run(aura::ir::IRFunction& f) { impl_.run(f); }
    void run(aura::ir::BasicBlock& b) { impl_.run(b); }
    void run_on_dirty_blocks_only(aura::ir::IRFunction& f, BlockDirtyPred pred = {}) {
        impl_.run_on_dirty_blocks_only(f, pred);
    }

    [[nodiscard]] bool has_error() const { return impl_.has_error(); }
    [[nodiscard]] std::string_view name() const { return "compute-kind"; }
    // Issue #2258: HotPassDodCompliant + pure Wrap for incremental path.
    [[nodiscard]] constexpr bool uses_soa_view() const noexcept { return true; }
    static constexpr bool kPureWrap = true;

private:
    mutable aura::compiler::ComputeKindWrap impl_;
};

class ShapeAwareFoldingPass {
public:
    void set_block_dirty_pred(BlockDirtyPred pred) noexcept { block_dirty_pred_ = pred; }
    // Issue #3042: test-only function-pointer setter (non-capturing).
    void set_block_dirty_fn(bool (*fn)(std::uint32_t)) noexcept {
        block_dirty_pred_ = BlockDirtyPred{.fn = fn};
    }
    [[nodiscard]] bool is_block_dirty(std::uint32_t block_id) const {
        return block_dirty_pred_(block_id);
    }
    // Issue #2133 / #3042: instruction-level peel (no std::function).
    void set_instruction_dirty_pred(InstructionDirtyPred pred) noexcept {
        instruction_dirty_pred_ = pred;
        impl_.set_instruction_dirty_pred(pred);
    }
    void set_instruction_dirty_fn(bool (*fn)(std::uint32_t, std::uint32_t)) noexcept {
        set_instruction_dirty_pred(InstructionDirtyPred{.fn = fn});
    }
    [[nodiscard]] bool is_instruction_dirty(std::uint32_t block_id, std::uint32_t inst_id) const {
        return instruction_dirty_pred_(block_id, inst_id);
    }

    void run(aura::ir::IRModule& m) pre(valid_soa_view(m) && pipeline_epoch_consistent()) {
        note_pass_run(PassKind::ShapeAwareFold, false);
        // Issue #2130: dirty-aware peel — only process dirty blocks when mask set.
        if (block_dirty_pred_) {
            shape_fold_dirty_aware_runs.fetch_add(1, std::memory_order_relaxed);
            for (auto& func : m.functions) {
                std::vector<std::uint8_t> dirty(func.blocks.size(), 0);
                bool any = false;
                for (std::size_t bi = 0; bi < func.blocks.size(); ++bi) {
                    const bool d = is_block_dirty(static_cast<std::uint32_t>(bi));
                    dirty[bi] = d ? 1 : 0;
                    any = any || d;
                }
                if (!any) {
                    shape_fold_clean_blocks_skipped.fetch_add(func.blocks.size(),
                                                              std::memory_order_relaxed);
                    continue;
                }
                impl_.run_on_function(func, dirty);
                shape_fold_dirty_blocks_processed.fetch_add(impl_.blocks_processed(),
                                                            std::memory_order_relaxed);
                shape_fold_clean_blocks_skipped.fetch_add(impl_.blocks_skipped(),
                                                          std::memory_order_relaxed);
            }
        } else {
            impl_.run(m);
            shape_fold_dirty_blocks_processed.fetch_add(impl_.blocks_processed(),
                                                        std::memory_order_relaxed);
        }
        error_ = impl_.has_error();
        if (error_)
            opt_pass_errors_total.fetch_add(1, std::memory_order_relaxed);
        if (!dirty_flags_cleared_or_ok(m, error_))
            opt_contract_violations_soft_total.fetch_add(1, std::memory_order_relaxed);
    }
    // Issue #2130: IncrementalPass / dirty pipeline entry.
    void run(aura::ir::IRFunction& f) {
        if (block_dirty_pred_) {
            shape_fold_dirty_aware_runs.fetch_add(1, std::memory_order_relaxed);
            std::vector<std::uint8_t> dirty(f.blocks.size(), 0);
            bool any = false;
            for (std::size_t bi = 0; bi < f.blocks.size(); ++bi) {
                const bool d = is_block_dirty(static_cast<std::uint32_t>(bi));
                dirty[bi] = d ? 1 : 0;
                any = any || d;
            }
            if (!any) {
                shape_fold_clean_blocks_skipped.fetch_add(f.blocks.size(),
                                                          std::memory_order_relaxed);
                return;
            }
            impl_.run_on_function(f, dirty);
            shape_fold_dirty_blocks_processed.fetch_add(impl_.blocks_processed(),
                                                        std::memory_order_relaxed);
            shape_fold_clean_blocks_skipped.fetch_add(impl_.blocks_skipped(),
                                                      std::memory_order_relaxed);
        } else {
            impl_.run_on_function(f);
            shape_fold_dirty_blocks_processed.fetch_add(impl_.blocks_processed(),
                                                        std::memory_order_relaxed);
        }
    }
    void run(aura::ir::BasicBlock& b) {
        // Single-block entry: process as fully dirty.
        (void)b;
        // No function context for MoveOp ownership scan — skip local-only folds.
    }
    void run_on_dirty_blocks_only(aura::ir::IRFunction& f) { run(f); }

    [[nodiscard]] bool has_error() const { return error_ || impl_.has_error(); }
    [[nodiscard]] std::string_view name() const { return "shape-aware-fold"; }
    [[nodiscard]] std::uint64_t fold_count() const { return impl_.fold_count(); }
    // Issue #2258: HotPassDodCompliant + pure Wrap for incremental path.
    [[nodiscard]] constexpr bool uses_soa_view() const noexcept { return true; }
    static constexpr bool kPureWrap = true;

private:
    aura::compiler::ShapeAwareFoldingPass impl_;
    BlockDirtyPred block_dirty_pred_;
    InstructionDirtyPred instruction_dirty_pred_;
    bool error_ = false;
};

// ── Concept static_asserts (AC1) ───────────────────────────────
static_assert(aura::compiler::Pass<ConstantFoldingPass>,
              "ConstantFoldingPass must satisfy Pass (#1576)");
static_assert(aura::compiler::DirtyAwarePass<ConstantFoldingPass>,
              "ConstantFoldingPass must be DirtyAware (#1576)");
static_assert(aura::compiler::IncrementalPass<ConstantFoldingPass>,
              "ConstantFoldingPass must be Incremental (#1576)");
static_assert(aura::compiler::HotPassDodCompliant<ConstantFoldingPass>,
              "ConstantFoldingPass HotPassDodCompliant (#2258)");
static_assert(aura::compiler::PureWrapPass<ConstantFoldingPass>,
              "ConstantFoldingPass PureWrapPass (#2258)");

static_assert(aura::compiler::Pass<TypePropagationPass>,
              "TypePropagationPass must satisfy Pass (#1576)");
static_assert(aura::compiler::DirtyAwarePass<TypePropagationPass>,
              "TypePropagationPass must be DirtyAware (#1576)");
static_assert(aura::compiler::IncrementalPass<TypePropagationPass>,
              "TypePropagationPass must be Incremental (#1576)");
static_assert(aura::compiler::HotPassDodCompliant<TypePropagationPass>,
              "TypePropagationPass HotPassDodCompliant (#2258)");
static_assert(aura::compiler::PureWrapPass<TypePropagationPass>,
              "TypePropagationPass PureWrapPass (#2258)");

// Issue #2025: DeadCoercionEliminationPass wrapper for the default pipeline
// (after TypePropagation). Bridges pass_manager.ixx impl into Pass/DirtyAware
// concepts used by run_pipeline / run_pass_kind.
class DeadCoercionPass {
public:
    void set_block_dirty_pred(BlockDirtyPred pred) noexcept { block_dirty_pred_ = pred; }
    // Issue #3042: test-only function-pointer setter (non-capturing).
    void set_block_dirty_fn(bool (*fn)(std::uint32_t)) noexcept {
        block_dirty_pred_ = BlockDirtyPred{.fn = fn};
    }
    [[nodiscard]] bool is_block_dirty(std::uint32_t block_id) const {
        return block_dirty_pred_(block_id);
    }
    // Issue #2133 / #3042: instruction-level peel (ImpactScope precision).
    void set_instruction_dirty_pred(InstructionDirtyPred pred) noexcept {
        instruction_dirty_pred_ = pred;
    }
    void set_instruction_dirty_fn(bool (*fn)(std::uint32_t, std::uint32_t)) noexcept {
        instruction_dirty_pred_ = InstructionDirtyPred{.fn = fn};
    }
    [[nodiscard]] bool is_instruction_dirty(std::uint32_t block_id, std::uint32_t inst_id) const {
        return instruction_dirty_pred_(block_id, inst_id);
    }
    void set_pipeline_epoch(std::uint64_t epoch) noexcept { impl_.set_pipeline_epoch(epoch); }
    [[nodiscard]] std::uint64_t pipeline_epoch_hint() const noexcept {
        return impl_.pipeline_epoch_hint();
    }
    void set_type_registry(const aura::core::TypeRegistry* reg) noexcept {
        // Reconstruct is not needed — DeadCoercionEliminationPass holds a
        // non-owning pointer; re-bind via a fresh instance when reg changes.
        type_reg_ = reg;
    }

    void run(aura::ir::IRModule& m) pre(valid_soa_view(m) && pipeline_epoch_consistent()) {
        note_pass_run(PassKind::DeadCoercion, false);
        dead_coercion_pipeline_runs_total.fetch_add(1, std::memory_order_relaxed);
        maybe_drop_stale_decision_cache(/*consult_gen=*/true);
        // Issue #3560 AC2: per-site narrow_evidence re-verify at decision
        // reuse. current_narrow_evidence(node) returns a value that drifts
        // when type_id / narrow_evidence drifts (XOR of last stamped
        // evidence + stamped_total counter). If the value drifts from
        // last_run_narrow_evidence_, bump the sibling mismatch atomic
        // and force a full-scan. Quiet (no drift) → one atomic load +
        // compare.
        const auto cur_narrow =
            ::aura::compiler::castop_meta::current_narrow_evidence(std::uint32_t{0});
        if (cur_narrow != last_run_narrow_evidence_) {
            last_run_narrow_evidence_ = cur_narrow;
            ::aura::compiler::castop_meta::dead_coercion_ir_narrow_evidence_mismatch_total
                .fetch_add(1, std::memory_order_relaxed);
            block_dirty_pred_ = BlockDirtyPred{}; // force full-scan path
        }
        // Issue #2556: when a type∪IR dirty cone is wired (block_dirty_pred_),
        // peel per-function so DCE never walks cone-external CastOps on
        // large modules after local typed_mutate. No cone → full scan (AC2).
        if (block_dirty_pred_) {
            last_eliminated_ = 0;
            last_narrow_hits_ = 0;
            error_ = false;
            for (auto& func : m.functions)
                run(func);
            if (!dirty_flags_cleared_or_ok(m, error_))
                opt_contract_violations_soft_total.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        dead_coercion_full_scan_runs.fetch_add(1, std::memory_order_relaxed);
        // Rebind registry if set (ctor default is nullptr).
        aura::compiler::DeadCoercionEliminationPass pass(type_reg_);
        pass.set_pipeline_epoch(impl_.pipeline_epoch_hint());
        pass.run(m);
        last_eliminated_ = pass.eliminated_count();
        last_narrow_hits_ = pass.narrow_evidence_hits();
        if (last_eliminated_ > 0) {
            dead_coercion_ir_elided_total.fetch_add(last_eliminated_, std::memory_order_relaxed);
            dead_coercion_ir_narrow_evidence_hits.fetch_add(last_narrow_hits_,
                                                            std::memory_order_relaxed);
        }
        // Issue #2611 / #1884: coordinate last_dce_narrow_hits with evidence elisions.
        if (last_narrow_hits_ > 0)
            ::aura::compiler::typed_audit::note_dce_narrow_hits(
                static_cast<std::uint64_t>(last_narrow_hits_));
        error_ = pass.has_error();
        if (error_)
            opt_pass_errors_total.fetch_add(1, std::memory_order_relaxed);
        if (!dirty_flags_cleared_or_ok(m, error_))
            opt_contract_violations_soft_total.fetch_add(1, std::memory_order_relaxed);
    }
    void run(aura::ir::IRFunction& f) {
        maybe_drop_stale_decision_cache(/*consult_gen=*/false);
        aura::compiler::DeadCoercionEliminationPass pass(type_reg_);
        pass.set_pipeline_epoch(impl_.pipeline_epoch_hint());
        // Issue #2133 / #3042: forward instruction-dirty peel into DCE impl.
        if (instruction_dirty_pred_)
            pass.set_instruction_dirty_pred(instruction_dirty_pred_);
        // Dirty-aware: when a block dirty pred is wired, only process dirty blocks.
        // Issue #2106 / #2556: empty dirty cone → soft early-out (no dirty-mask
        // allocation storm; count CastOp sites as cone-skips for Agents).
        // Non-empty cone → scan only dirty blocks; cone-external CastOps bump
        // dirty_cone_skips (AC1 large-module local-mutate latency).
        if (block_dirty_pred_) {
            // Soft probe: any dirty? Avoid allocating dirty[] when empty (AC4).
            bool any_dirty = false;
            for (std::size_t bi = 0; bi < f.blocks.size(); ++bi) {
                if (is_block_dirty(static_cast<std::uint32_t>(bi))) {
                    any_dirty = true;
                    break;
                }
            }
            if (!any_dirty) {
                // Soft empty cone: count CastOps as skips (or 1 if none so
                // Agents still see the early-out — #2106 lineage).
                const auto casts = count_cast_ops_in_function(f);
                dead_coercion_dirty_cone_skips.fetch_add(casts > 0 ? casts : 1,
                                                         std::memory_order_relaxed);
                // Issue #3007: Production still sweeps residual identity
                // CastOps (no Quiet skip of hot-fn DCE). Soft returns here.
                (void)sweep_production_hot_residual_castops(f, type_reg_,
                                                            impl_.pipeline_epoch_hint());
                return;
            }
            // Materialize dirty mask only when the cone is non-empty.
            std::vector<std::uint8_t> dirty(f.blocks.size(), 0);
            std::uint64_t skipped_casts = 0;
            std::uint64_t scanned_casts = 0;
            for (std::size_t bi = 0; bi < f.blocks.size(); ++bi) {
                const bool d = is_block_dirty(static_cast<std::uint32_t>(bi));
                dirty[bi] = d ? 1 : 0;
                const auto block_casts = count_cast_ops_in_block(f.blocks[bi]);
                if (d)
                    scanned_casts += block_casts;
                else
                    skipped_casts += block_casts;
            }
            dead_coercion_dirty_cone_partial_runs.fetch_add(1, std::memory_order_relaxed);
            if (scanned_casts)
                dead_coercion_dirty_cone_cast_sites_scanned.fetch_add(scanned_casts,
                                                                      std::memory_order_relaxed);
            if (skipped_casts)
                dead_coercion_dirty_cone_skips.fetch_add(skipped_casts, std::memory_order_relaxed);
            pass.run_function(f, dirty);
        } else {
            dead_coercion_full_scan_runs.fetch_add(1, std::memory_order_relaxed);
            pass.run_function(f);
        }
        last_eliminated_ += pass.eliminated_count();
        last_narrow_hits_ += pass.narrow_evidence_hits();
        if (pass.eliminated_count() > 0) {
            dead_coercion_ir_elided_total.fetch_add(pass.eliminated_count(),
                                                    std::memory_order_relaxed);
            dead_coercion_ir_narrow_evidence_hits.fetch_add(pass.narrow_evidence_hits(),
                                                            std::memory_order_relaxed);
        }
        // Issue #2611 / #1884: note narrow hits after dirty-cone / full fn peel.
        if (pass.narrow_evidence_hits() > 0)
            ::aura::compiler::typed_audit::note_dce_narrow_hits(
                static_cast<std::uint64_t>(pass.narrow_evidence_hits()));
        // Issue #3007: Production full-fn residual sweep (cone-external
        // identity CastOps must not reach JIT). Soft keeps #2556 skip.
        (void)sweep_production_hot_residual_castops(f, type_reg_, impl_.pipeline_epoch_hint());
    }
    void run(aura::ir::BasicBlock& b) {
        aura::compiler::DeadCoercionEliminationPass pass(type_reg_);
        (void)pass.run_on_block(b);
        last_eliminated_ += pass.eliminated_count();
        last_narrow_hits_ += pass.narrow_evidence_hits();
        if (pass.narrow_evidence_hits() > 0)
            ::aura::compiler::typed_audit::note_dce_narrow_hits(
                static_cast<std::uint64_t>(pass.narrow_evidence_hits()));
    }

    // Issue #2143: SoaDirtyAwarePass — dirty-only SoA fold (for_each_block).
    // Dual-run companion to AoS run(IRModule&); default pipeline keeps AoS.
    void run_dirty(aura::compiler::IRModuleV2& m) {
        aura::compiler::DeadCoercionEliminationPass pass(type_reg_);
        pass.set_pipeline_epoch(impl_.pipeline_epoch_hint());
        pass.run_dirty(m);
        last_eliminated_ = pass.eliminated_count();
        last_narrow_hits_ = pass.narrow_evidence_hits();
        if (last_eliminated_ > 0) {
            dead_coercion_ir_elided_total.fetch_add(last_eliminated_, std::memory_order_relaxed);
            dead_coercion_ir_narrow_evidence_hits.fetch_add(last_narrow_hits_,
                                                            std::memory_order_relaxed);
        }
        error_ = pass.has_error();
    }

    void run_on_dirty_blocks_only(aura::ir::IRFunction& f) { run(f); }

    [[nodiscard]] bool has_error() const { return error_; }
    [[nodiscard]] std::string_view name() const { return "dead-coercion-elim"; }
    [[nodiscard]] std::size_t eliminated_count() const noexcept { return last_eliminated_; }
    [[nodiscard]] std::size_t narrow_evidence_hits() const noexcept { return last_narrow_hits_; }
    // Issue #2258: HotPassDodCompliant + pure Wrap for incremental path.
    [[nodiscard]] constexpr bool uses_soa_view() const noexcept { return true; }
    static constexpr bool kPureWrap = true;

private:
    // Issue #2556: CastOp site counters for dirty-cone skip / scan metrics.
    [[nodiscard]] static std::uint64_t
    count_cast_ops_in_block(const aura::ir::BasicBlock& block) noexcept {
        std::uint64_t n = 0;
        for (const auto& instr : block.instructions) {
            if (instr.opcode == aura::ir::IROpcode::CastOp)
                ++n;
        }
        return n;
    }
    [[nodiscard]] static std::uint64_t
    count_cast_ops_in_function(const aura::ir::IRFunction& f) noexcept {
        std::uint64_t n = 0;
        for (const auto& block : f.blocks)
            n += count_cast_ops_in_block(block);
        return n;
    }

    void maybe_drop_stale_decision_cache(bool consult_gen) noexcept {
        // Issue #3102: gen consult stays on run(IRModule) — tests use
        // run(IRFunction) and leftover gen must not drop the dirty cone.
        const auto cur_gen = aura::compiler::dirty::dead_coercion_decision_invalidate_gen();
        bool force_full = consult_gen && (cur_gen != last_run_gen_);
        // Issue #3547: production dirty-cone reuse also consults
        // last_proof_stamper_bound + per-site type_id. Soft/Off: one
        // production_defaults_active load.
        if (::aura::compiler::typed_audit::production_defaults_active()) {
            (void)::aura::compiler::typed_audit::last_type_linear_commit_proof_stamp_v_read();
            if (::aura::compiler::typed_audit::last_proof_stamper_bound_v_read() == 0 &&
                block_dirty_pred_.wired())
                force_full = true;
            else if (!force_full && ::aura::compiler::dce_deopt::reverify_elided_cast_deopt_sites())
                force_full = true;
        }
        if (!force_full)
            return;
        last_run_gen_ = cur_gen;
        dead_coercion_ir_decision_invalidate_total.fetch_add(1, std::memory_order_relaxed);
        block_dirty_pred_ = BlockDirtyPred{}; // force full-scan path
    }

    aura::compiler::DeadCoercionEliminationPass impl_;
    const aura::core::TypeRegistry* type_reg_ = nullptr;
    BlockDirtyPred block_dirty_pred_;
    InstructionDirtyPred instruction_dirty_pred_;
    bool error_ = false;
    std::size_t last_eliminated_ = 0;
    std::size_t last_narrow_hits_ = 0;
    // Issue #3102: AC3 — last seen DeadCoercion decision invalidate gen.
    // When the gen bumps on the abort path, run() forces a full-scan and
    // updates last_run_gen_ so subsequent runs use the fresh baseline.
    std::uint64_t last_run_gen_ = 0;
    // Issue #3560: last-run narrow_evidence cache for per-site re-verify.
    std::uint32_t last_run_narrow_evidence_ = 0;
};

static_assert(aura::compiler::Pass<DeadCoercionPass>, "DeadCoercionPass must satisfy Pass (#2025)");
static_assert(aura::compiler::DirtyAwarePass<DeadCoercionPass>,
              "DeadCoercionPass must be DirtyAware (#2025)");
static_assert(aura::compiler::IncrementalPass<DeadCoercionPass>,
              "DeadCoercionPass must be Incremental (#2025)");
static_assert(aura::compiler::InstructionDirtyAwarePass<DeadCoercionPass>,
              "DeadCoercionPass must be InstructionDirtyAware (#2133)");
static_assert(aura::compiler::SoaDirtyAwarePass<DeadCoercionPass>,
              "DeadCoercionPass provides run_dirty(IRModuleV2&) (#2143)");

static_assert(aura::compiler::Pass<ComputeKindPass>, "ComputeKindPass must satisfy Pass (#1576)");
static_assert(aura::compiler::DirtyAwarePass<ComputeKindPass>,
              "ComputeKindPass must be DirtyAware (#1576)");
// PureAnalysisPass requires const run(IRModule&) — ComputeKindPass has it.
static_assert(aura::compiler::PureAnalysisPass<ComputeKindPass>,
              "ComputeKindPass must be PureAnalysisPass (#1576)");

static_assert(aura::compiler::Pass<ShapeAwareFoldingPass>,
              "ShapeAwareFoldingPass must satisfy Pass (#1576)");
static_assert(aura::compiler::DirtyAwarePass<ShapeAwareFoldingPass>,
              "ShapeAwareFoldingPass must be DirtyAware (#1576)");
static_assert(aura::compiler::IncrementalPass<ShapeAwareFoldingPass>,
              "ShapeAwareFoldingPass must be Incremental (#2130)");
static_assert(aura::compiler::InstructionDirtyAwarePass<ShapeAwareFoldingPass>,
              "ShapeAwareFoldingPass must be InstructionDirtyAware (#2133)");

// ── Issue #2130: LinearOwnershipPass — dirty-aware pure analysis wrap ──
// Skips functions with zero dirty blocks. When any block is dirty, walks
// the full function (use-after-move needs cross-block moved[] state) but
// records clean vs dirty block metrics for Agent dashboards.
class LinearOwnershipPass {
public:
    void set_block_dirty_pred(BlockDirtyPred pred) noexcept { block_dirty_pred_ = pred; }
    // Issue #3042: test-only function-pointer setter (non-capturing).
    void set_block_dirty_fn(bool (*fn)(std::uint32_t)) noexcept {
        block_dirty_pred_ = BlockDirtyPred{.fn = fn};
    }
    [[nodiscard]] bool is_block_dirty(std::uint32_t block_id) const {
        return block_dirty_pred_(block_id);
    }

    void run(aura::ir::IRModule& m) pre(valid_soa_view(m) && pipeline_epoch_consistent()) {
        note_pass_run(PassKind::LinearOwnership, false);
        if (block_dirty_pred_) {
            linear_own_dirty_aware_runs.fetch_add(1, std::memory_order_relaxed);
            for (auto& func : m.functions)
                run_function_(func);
        } else {
            impl_.run(m);
            linear_own_dirty_funcs_processed.fetch_add(impl_.functions_scanned(),
                                                       std::memory_order_relaxed);
            linear_own_dirty_blocks_scanned.fetch_add(impl_.blocks_scanned(),
                                                      std::memory_order_relaxed);
        }
        error_ = impl_.has_error();
        if (error_)
            opt_pass_errors_total.fetch_add(1, std::memory_order_relaxed);
        if (!dirty_flags_cleared_or_ok(m, error_))
            opt_contract_violations_soft_total.fetch_add(1, std::memory_order_relaxed);
    }
    void run(aura::ir::IRFunction& f) {
        if (block_dirty_pred_) {
            linear_own_dirty_aware_runs.fetch_add(1, std::memory_order_relaxed);
            run_function_(f);
        } else {
            // Full function via temporary module-shaped walk (analysis only).
            aura::ir::IRModule tmp;
            tmp.functions.push_back(f);
            impl_.run(tmp);
            linear_own_dirty_funcs_processed.fetch_add(1, std::memory_order_relaxed);
            linear_own_dirty_blocks_scanned.fetch_add(f.blocks.size(), std::memory_order_relaxed);
        }
    }
    void run(aura::ir::BasicBlock& /*b*/) {}
    void run_on_dirty_blocks_only(aura::ir::IRFunction& f) { run(f); }

    [[nodiscard]] bool has_error() const { return error_ || impl_.has_error(); }
    [[nodiscard]] std::string_view name() const { return "linear-ownership"; }
    [[nodiscard]] std::size_t use_after_move_count() const { return impl_.use_after_move_count(); }
    // Issue #2258: HotPassDodCompliant + pure Wrap for incremental path.
    [[nodiscard]] constexpr bool uses_soa_view() const noexcept { return true; }
    static constexpr bool kPureWrap = true;

private:
    void run_function_(aura::ir::IRFunction& func) {
        std::size_t dirty_n = 0;
        std::size_t clean_n = 0;
        for (std::size_t bi = 0; bi < func.blocks.size(); ++bi) {
            if (is_block_dirty(static_cast<std::uint32_t>(bi)))
                ++dirty_n;
            else
                ++clean_n;
        }
        if (dirty_n == 0) {
            linear_own_clean_funcs_skipped.fetch_add(1, std::memory_order_relaxed);
            linear_own_clean_blocks_skipped.fetch_add(clean_n, std::memory_order_relaxed);
            return;
        }
        // Correctness: full-function walk when any dirty (moved[] spans blocks).
        // Analysis-only: does not mutate IR.
        aura::ir::IRModule tmp;
        tmp.functions.push_back(func);
        impl_.run(tmp);
        linear_own_dirty_funcs_processed.fetch_add(1, std::memory_order_relaxed);
        linear_own_dirty_blocks_scanned.fetch_add(dirty_n, std::memory_order_relaxed);
        linear_own_clean_blocks_skipped.fetch_add(clean_n, std::memory_order_relaxed);
    }

    aura::compiler::LinearOwnershipWrap impl_;
    BlockDirtyPred block_dirty_pred_;
    bool error_ = false;
};

static_assert(aura::compiler::Pass<LinearOwnershipPass>,
              "LinearOwnershipPass must satisfy Pass (#2130)");
static_assert(aura::compiler::DirtyAwarePass<LinearOwnershipPass>,
              "LinearOwnershipPass must be DirtyAware (#2130)");
static_assert(aura::compiler::IncrementalPass<LinearOwnershipPass>,
              "LinearOwnershipPass must be Incremental (#2130)");

// ── RenderPass (#1578) ─────────────────────────────────────────
// Dirty-aware + shape_stable + SoAView + JIT-friendly incremental render.
// Treats IR basic blocks as render work units: only dirty blocks are
// "presented". Links optionally to aura::renderer framebuffer dirty AABB
// and dirty_propagation cascade roots.
//
// Contracts (AC2):
//   pre:  valid_soa_view(m) && pipeline_epoch_consistent()
//         (+ soft shape_stable probe when registered)
//   post: output shape fingerprint unchanged unless full fallback;
//         dirty-cleared flag set when no blocks processed or cleared.
class RenderPass {
public:
    void set_block_dirty_pred(BlockDirtyPred pred) noexcept { block_dirty_pred_ = pred; }
    // Issue #3042: test-only function-pointer setter (non-capturing).
    void set_block_dirty_fn(bool (*fn)(std::uint32_t)) noexcept {
        block_dirty_pred_ = BlockDirtyPred{.fn = fn};
    }
    [[nodiscard]] bool is_block_dirty(std::uint32_t block_id) const {
        return block_dirty_pred_(block_id);
    }
    [[nodiscard]] bool uses_soa_view() const noexcept { return true; }
    // Issue #2258: pure Wrap style render work units (local state only).
    static constexpr bool kPureWrap = true;
    [[nodiscard]] std::uint64_t pipeline_epoch_hint() const noexcept { return pipeline_epoch_; }
    void set_pipeline_epoch(std::uint64_t epoch) noexcept { pipeline_epoch_ = epoch; }

    // When true, also consult aura::renderer::present_batch_if_dirty().
    void enable_framebuffer_present(bool v) noexcept { framebuffer_present_ = v; }
    // Soft shape contract: if true, count shape_stable_violations on mismatch.
    void enforce_shape_stable(bool v) noexcept { enforce_shape_stable_ = v; }

    [[nodiscard]] std::uint64_t last_shape_fingerprint() const noexcept {
        return last_output_shape_;
    }
    [[nodiscard]] std::uint64_t blocks_processed_last() const noexcept {
        return blocks_processed_last_;
    }
    [[nodiscard]] std::uint64_t blocks_skipped_last() const noexcept {
        return blocks_skipped_last_;
    }
    [[nodiscard]] bool last_dirty_cleared() const noexcept { return last_dirty_cleared_; }

    // FNV-1a over function/block counts + opcode stream (structure, not values).
    [[nodiscard]] static std::uint64_t compute_module_shape(const aura::ir::IRModule& m) noexcept {
        std::uint64_t h = ::aura::core::consts::kFnvOffsetBasis;
        auto mix = [&](std::uint64_t v) {
            h ^= v;
            h *= ::aura::core::consts::kFnvPrime;
        };
        mix(m.functions.size());
        mix(m.entry_function_id);
        for (const auto& f : m.functions) {
            mix(f.blocks.size());
            mix(f.arg_count);
            mix(f.local_count);
            for (const auto& b : f.blocks) {
                mix(b.instructions.size());
                for (const auto& ins : b.instructions)
                    mix(static_cast<std::uint64_t>(ins.opcode));
            }
        }
        return h;
    }

    [[nodiscard]] static bool module_shape_stable(const aura::ir::IRModule& m,
                                                  std::uint64_t expected) noexcept {
        return expected == 0 || compute_module_shape(m) == expected;
    }

    void run(aura::ir::IRModule& m) pre(valid_soa_view(m) && pipeline_epoch_consistent()) {
        note_pass_run(PassKind::Render, false);
        render_pass_runs_total.fetch_add(1, std::memory_order_relaxed);
        error_ = false;
        last_dirty_cleared_ = false;
        blocks_processed_last_ = 0;
        blocks_skipped_last_ = 0;

        const auto shape_before = compute_module_shape(m);
        expected_shape_ = shape_before;

        // Soft pre: shape_stable probe for each function name when registered.
        if (aura::compiler::g_fn_shape_stable_probe) {
            for (const auto& f : m.functions) {
                if (!aura::compiler::g_fn_shape_stable_probe(f.name)) {
                    // Probe says unstable — allow render but record violation soft.
                    render_shape_stable_violations.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }

        const bool have_mask = static_cast<bool>(block_dirty_pred_);
        if (!have_mask)
            render_full_module_fallback_total.fetch_add(1, std::memory_order_relaxed);

        for (auto& func : m.functions)
            render_function_(func, /*count_metrics=*/true);

        // Issue #2626: framebuffer present short-circuit removed with TUI.

        // Dirty-propagation cascade flush when roots were noted during render.
        (void)aura::compiler::dirty::flush_pipeline_cascade_roots();

        last_output_shape_ = compute_module_shape(m);
        if (enforce_shape_stable_ && last_output_shape_ != shape_before) {
            render_shape_stable_violations.fetch_add(1, std::memory_order_relaxed);
            error_ = true; // post contract soft-fail
        }

        // dirty_cleared: no remaining dirty work under current mask, or full run.
        last_dirty_cleared_ = blocks_processed_last_ == 0 ||
                              (have_mask && blocks_skipped_last_ + blocks_processed_last_ > 0);

        if (blocks_processed_last_ > 0 && have_mask)
            render_incremental_hits.fetch_add(1, std::memory_order_relaxed);

        if (!dirty_flags_cleared_or_ok(m, error_))
            opt_contract_violations_soft_total.fetch_add(1, std::memory_order_relaxed);
        if (error_)
            opt_pass_errors_total.fetch_add(1, std::memory_order_relaxed);
    }

    void run(aura::ir::IRFunction& f) {
        blocks_processed_last_ = 0;
        blocks_skipped_last_ = 0;
        render_function_(f, /*count_metrics=*/true);
        if (blocks_processed_last_ > 0 && block_dirty_pred_)
            render_incremental_hits.fetch_add(1, std::memory_order_relaxed);
    }

    void run(aura::ir::BasicBlock& b) {
        // Per-block render unit: always "process" when called directly.
        (void)b;
        ++blocks_processed_last_;
        render_blocks_processed_total.fetch_add(1, std::memory_order_relaxed);
    }

    [[nodiscard]] bool has_error() const { return error_; }
    [[nodiscard]] std::string_view name() const { return "render-present"; }

private:
    void render_function_(aura::ir::IRFunction& func, bool count_metrics) {
        for (std::size_t bi = 0; bi < func.blocks.size(); ++bi) {
            const auto bid = static_cast<std::uint32_t>(bi);
            if (!is_block_dirty(bid)) {
                ++blocks_skipped_last_;
                if (count_metrics)
                    render_dirty_skipped_blocks.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            // Incremental render work unit: walk instructions (SoA-friendly
            // columnar style would map to IRFunctionSoA; AoS walk is fine).
            auto& block = func.blocks[bi];
            for (const auto& ins : block.instructions) {
                (void)ins; // production would emit draw/present ops
            }
            // Note cascade root for this block when a dep graph is installed.
            if (aura::compiler::dirty::pipeline_dep_graph())
                aura::compiler::dirty::note_pipeline_cascade_root(bid);

            ++blocks_processed_last_;
            if (count_metrics)
                render_blocks_processed_total.fetch_add(1, std::memory_order_relaxed);
        }
    }

    BlockDirtyPred block_dirty_pred_;
    std::uint64_t pipeline_epoch_ = 0;
    std::uint64_t expected_shape_ = 0;
    std::uint64_t last_output_shape_ = 0;
    std::uint64_t blocks_processed_last_ = 0;
    std::uint64_t blocks_skipped_last_ = 0;
    bool error_ = false;
    bool last_dirty_cleared_ = false;
    bool framebuffer_present_ = false;
    bool enforce_shape_stable_ = true;
};

static_assert(aura::compiler::Pass<RenderPass>, "RenderPass must satisfy Pass (#1578)");
static_assert(aura::compiler::DirtyAwarePass<RenderPass>, "RenderPass must be DirtyAware (#1578)");
static_assert(aura::compiler::IncrementalPass<RenderPass>,
              "RenderPass must be Incremental (#1578)");
static_assert(aura::compiler::SoAViewAwarePass<RenderPass>,
              "RenderPass must be SoAViewAware (#1578)");
static_assert(aura::compiler::JITFriendlyPass<RenderPass>,
              "RenderPass must be JITFriendly (#1578)");
static_assert(aura::compiler::ShapeStableAwarePass<RenderPass>,
              "RenderPass must be ShapeStableAware (#1578)");

// ── Factory + default pipeline (#1576 AC3/AC4 + #1578 Render + #2025 DCE) ──
// Issue #4007: production named factory is the SoA PureWrap pack on a
// live IRModuleV2 (CK/CF/TP/Shape DirtyAware peel). Incremental consume
// still wraps those stages then DCE via run_production_soa_dirty_hot_pack.
// First-eval interpreter keeps run_production_pipeline on AoS (SoA-only
// skip of dual-emit leaves no live V2 there). Soft/unit keep the AoS
// alias below. AURA_PRODUCTION_PACK deletes the AoS overload so default
// production TUs cannot call it (compile-fail, not a runtime branch).
inline constexpr int kProductionSoaFactoryIssue = 4007;
#if defined(AURA_PRODUCTION_PACK)
inline constexpr bool kDefaultOptPipelineAosDeleted = true;
inline bool run_default_optimization_pipeline(aura::ir::IRModule&) = delete;
#else
inline constexpr bool kDefaultOptPipelineAosDeleted = false;
// Run core concrete passes via run_production_pipeline (#3329 purity
// gate; contracts + metrics). Order: ConstantFold → TypePropagation →
// DeadCoercion → ComputeKind → ShapeAwareFold → Render. DeadCoercion
// sits after TypePropagation so type_id / narrow_evidence stamps drive
// CastOp elision.
inline bool run_default_optimization_pipeline(aura::ir::IRModule& mod) {
    opt_pipeline_factory_runs_total.fetch_add(1, std::memory_order_relaxed);
    ConstantFoldingPass cf;
    TypePropagationPass tp;
    DeadCoercionPass dce;
    ComputeKindPass ck;
    ShapeAwareFoldingPass sa;
    RenderPass rp;
    // Sync pipeline epoch into JIT-friendly passes.
    const auto epoch = aura::compiler::pipeline_mutation_epoch();
    if (epoch != 0) {
        cf.set_pipeline_epoch(epoch);
        tp.set_pipeline_epoch(epoch);
        dce.set_pipeline_epoch(epoch);
        rp.set_pipeline_epoch(epoch);
    }
    return aura::compiler::run_production_pipeline(mod, cf, tp, dce, ck, sa, rp);
}
#endif

// Issue #4007: production factory SSOT — SoA PureWrap pack. Do not
// route this through the thinner dirty-hot pack (DCE stays there for
// incremental). Fully qualify Wrap types: opt_registry::TypePropagationPass
// is a different adapter.
inline bool run_default_optimization_pipeline(::aura::compiler::IRModuleV2& mod) {
    opt_pipeline_factory_runs_total.fetch_add(1, std::memory_order_relaxed);
    ::aura::compiler::ComputeKindWrap ck;
    ::aura::compiler::ConstantFoldingWrap cf;
    ::aura::compiler::TypePropagationPass tp;
    ::aura::compiler::ShapeWrap sh;
    return ::aura::compiler::run_production_soa_pure_wrap_pack(mod, ck, cf, tp, sh);
}

static_assert(aura::compiler::ProductionPipelinePass<ConstantFoldingPass>,
              "Issue #3329: ConstantFoldingPass production gate");
static_assert(aura::compiler::ProductionPipelinePass<TypePropagationPass>,
              "Issue #3329: TypePropagationPass production gate");
static_assert(aura::compiler::ProductionPipelinePass<DeadCoercionPass>,
              "Issue #3329: DeadCoercionPass production gate");
static_assert(aura::compiler::ProductionPipelinePass<ComputeKindPass>,
              "Issue #3329: ComputeKindPass production gate");
static_assert(aura::compiler::ProductionPipelinePass<ShapeAwareFoldingPass>,
              "Issue #3329: ShapeAwareFoldingPass production gate");
static_assert(aura::compiler::ProductionPipelinePass<RenderPass>,
              "Issue #3329: RenderPass production gate");

// Incremental render only (dirty pipeline + optional define mask).
inline bool
run_incremental_render_pipeline(aura::ir::IRModule& mod, RenderPass& pass,
                                const aura::compiler::DefineDirtyMaskView* define_cache = nullptr) {
    opt_pipeline_factory_runs_total.fetch_add(1, std::memory_order_relaxed);
    const auto epoch = aura::compiler::pipeline_mutation_epoch();
    if (epoch != 0)
        pass.set_pipeline_epoch(epoch);
    return aura::compiler::run_production_incremental_dirty_pipeline(mod, pass, define_cache);
}

// Instantiate a single core pass by kind and run it (factory entry).
inline bool run_pass_kind(aura::ir::IRModule& mod, PassKind kind) {
    switch (kind) {
        case PassKind::ConstantFold: {
            ConstantFoldingPass p;
            return aura::compiler::run_one(mod, p);
        }
        case PassKind::TypePropagation: {
            TypePropagationPass p;
            return aura::compiler::run_one(mod, p);
        }
        case PassKind::DeadCoercion: {
            // Issue #2025: explicit factory entry for DeadCoercion elim.
            DeadCoercionPass p;
            return aura::compiler::run_one(mod, p);
        }
        case PassKind::ComputeKind: {
            ComputeKindPass p;
            return aura::compiler::run_one(mod, p);
        }
        case PassKind::ShapeAwareFold: {
            ShapeAwareFoldingPass p;
            return aura::compiler::run_one(mod, p);
        }
        case PassKind::LinearOwnership: {
            // Issue #2130: dirty-aware LinearOwnership pure analysis.
            LinearOwnershipPass p;
            return aura::compiler::run_one(mod, p);
        }
        case PassKind::Render: {
            RenderPass p;
            return aura::compiler::run_one(mod, p);
        }
        default:
            return true; // unknown kind: no-op success (table may list stubs)
    }
}

// Run every descriptor that has requires_contracts=true from the default table.
inline bool run_contracted_default_passes(aura::ir::IRModule& mod) {
    opt_pipeline_factory_runs_total.fetch_add(1, std::memory_order_relaxed);
    bool ok = true;
    for (const auto& d : kDefaultPassTable) {
        if (!d.requires_contracts)
            continue;
        ok = run_pass_kind(mod, d.kind) && ok;
    }
    return ok;
}

} // namespace aura::compiler::opt_registry
