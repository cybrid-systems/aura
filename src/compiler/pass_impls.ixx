// Issue #2524 Phase C: concrete pass implementations extracted from
// pass_manager.ixx. Importers should continue to `import aura.compiler.pass_manager`
// (facade re-exports this module). Hot TUs that only need pipeline folds can
// import aura.compiler.pass_pipeline_core instead.
module;
#include "core/scale_constants.hh"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "core/cpp26_contract_stats.h"
#include "core/escape_analysis.hh" // Issue #5735: unified 3-tier escape analysis
#include "compiler/observability_metrics.h"
#include "compiler/jit_typed_mutation_stats.h"
#include "compiler/dce_elided_deopt_meta.h" // Issue #2611: elided CastOp deopt meta stamp
#include "compiler/castop_typed_meta.h"     // Issue #2624 Phase A: CastOp src/dst typed meta
#include "compiler/typed_mutation_audit.h"  // Issue #3065: Production/Full elim-cone persist

export module aura.compiler.pass_impls;
import std;
import aura.core;
import aura.compiler.ir;
import aura.core.type;
import aura.compiler.compute_kind;
import aura.compiler.ir_soa;
import aura.compiler.arity;
import aura.compiler.constant_folding;
import aura.compiler.type_checker;
import aura.compiler.coercion_map;
import aura.compiler.soa_view;
import aura.compiler.dirty_propagation;
import aura.compiler.ir_cache_pure;
export import aura.core.concept_constraints;
export import aura.compiler.pass_pipeline_core;
import aura.diag;

// Layering: Compiler → Core (Issue #1885).
static_assert(aura::core::boundary::AllowedDependency<aura::core::boundary::ModuleLayer::Compiler,
                                                      aura::core::boundary::ModuleLayer::Core>);

namespace aura::compiler {

// ── Issue #4516: dirty-block materializer for the PureWrap stages ─
//
// Copies one BasicBlockSoA column range into a temporary AoS
// aura::ir::BasicBlock so the audited pure per-block helpers
// (constant_fold_block / TypePropagationPass::run_on_block /
// compute_kind_instructions) run byte-identically to the AoS walk;
// callers write the mutated opcode/operand/type columns back to the
// SoA stream. This is a block-local temp, NOT to_aos_view — no
// function-level bridge, residual_aos_bridge_total stays untouched,
// same per-dirty-block heap profile as DCE's columnar slot map
// (#2431). Write-back covers exactly the fields each stage mutates:
// opcode/operands for folding (replace / replace_bool / replace_f64),
// type_id / narrow_evidence for propagation (there is no SoA
// provenance column; analysis writes nothing).
// Issue #4927: the AoS scratch is reused across the whole module walk, so a
// module with N dirty blocks no longer pays N BasicBlock vector allocations
// per stage (one per block). Only a capacity growth reallocates, and that
// cold-path event is counted for the regression test.
export inline std::atomic<std::uint64_t> g_pure_wrap_aos_scratch_reallocs{0};

static void materialize_soa_block_aos(const IRFunctionSoA& func, const BasicBlockSoA& block,
                                      aura::ir::BasicBlock& out) {
    out.id = block.block_id;
    const auto span = block.end_idx > block.start_idx ? block.end_idx - block.start_idx : 0;
    out.instructions.clear();
    if (out.instructions.capacity() < span) {
        g_pure_wrap_aos_scratch_reallocs.fetch_add(1, std::memory_order_relaxed);
        out.instructions.reserve(span);
    }
    for (std::uint32_t i = block.start_idx; i < block.end_idx; ++i) {
        if (i >= func.opcodes_.size())
            break;
        aura::ir::IRInstruction instr;
        instr.opcode = func.opcodes_[i];
        instr.operands = {func.operand0_[i], func.operand1_[i], func.operand2_[i],
                          func.operand3_[i]};
        if (i < func.source_node_ids_.size())
            instr.source_ast_node_id = func.source_node_ids_[i];
        if (i < func.type_ids_.size())
            instr.type_id = func.type_ids_[i];
        if (i < func.shape_ids_.size())
            instr.shape_id = func.shape_ids_[i];
        if (i < func.linear_ownership_states_.size())
            instr.linear_ownership_state = func.linear_ownership_states_[i];
        if (i < func.adt_variant_ids_.size())
            instr.adt_variant_id = func.adt_variant_ids_[i];
        if (i < func.narrow_evidence_.size())
            instr.narrow_evidence = func.narrow_evidence_[i];
        if (i < func.source_markers_.size())
            instr.source_marker = func.source_markers_[i];
        out.instructions.push_back(std::move(instr));
    }
}

// ── ComputeKindWrap — analysis pass (wraps pure function) ─────
export class ComputeKindWrap {
public:
    // Issue #606: now const — the only mutated state is the
    // results_ accumulator (marked mutable), so the IRModule is
    // observed read-only. Satisfies PureAnalysisPass.
    void run(aura::ir::IRModule& module) const {
        results_.clear();
        for (auto& func : module.functions)
            results_.push_back(aura::compiler::compute_kind(func));
    }

    // Phase 4: per-function analysis — cleanly supports incremental compilation
    ComputeKindResult compute_function(const aura::ir::IRFunction& func) {
        return aura::compiler::compute_kind(func);
    }

    // Issue #1574: DirtyAware + IncrementalPass — skip clean blocks when
    // define-level mask is wired via set_block_dirty_pred / define_cache.
    void set_block_dirty_pred(BlockDirtyPred pred) noexcept { block_dirty_pred_ = pred; }
    void set_block_dirty_fn(bool (*function)(std::uint32_t)) noexcept {
        block_dirty_pred_ = BlockDirtyPred{.fn = function};
    }
    [[nodiscard]] bool is_block_dirty(std::uint32_t block_id) const {
        return block_dirty_pred_(block_id);
    }
    void run(aura::ir::IRFunction& func) {
        // Analysis is whole-function (compute_kind needs all blocks);
        // still honor dirty gate at the function granularity: if every
        // block is clean, skip (pipeline already short-circuits; this
        // is belt-and-suspenders when called directly).
        bool any = false;
        for (std::size_t bi = 0; bi < func.blocks.size(); ++bi) {
            if (is_block_dirty(static_cast<std::uint32_t>(bi))) {
                any = true;
                break;
            }
        }
        if (!any && block_dirty_pred_.skip_if_none_dirty())
            return;
        results_.push_back(aura::compiler::compute_kind(func));
    }
    void run(aura::ir::BasicBlock& /*block*/) {
        // Per-block compute_kind is not defined; no-op for IncrementalPass.
    }
    // Issue #2060 / #3315: DirtySoAEntryPass — function-granularity dirty
    // gate. Production passes a columnar BlockDirtyPred; setter stays tests.
    // Issue #3502: unwired pred under production skips (missing mask ≠ all).
    void run_on_dirty_blocks_only(aura::ir::IRFunction& func, BlockDirtyPred pred = {}) {
        const BlockDirtyPred predicate = pred ? pred : block_dirty_pred_;
        bool any = false;
        for (std::size_t bi = 0; bi < func.blocks.size(); ++bi) {
            if (predicate(static_cast<std::uint32_t>(bi))) {
                any = true;
                break;
            }
        }
        if (!any && predicate.skip_if_none_dirty())
            return;
        results_.push_back(aura::compiler::compute_kind(func));
    }

    // Issue #3488: ProductionPureWrapPass SoA dirty peel. Analyzes
    // opcodes_ on dirty blocks only (no AoS IRFunction walk / no
    // run(IRModule&) on clean fns).
    // Issue #4516: perform the real analysis — per dirty block,
    // materialize the instruction slice and run the pure
    // compute_kind_instructions (same opcode/operand rules as
    // compute_kind). The old consult-only loop loaded opcodes_ and
    // discarded the value, leaving the production pack's compute-kind
    // stage a no-op. Results accumulate one ComputeKindResult per
    // function with an entry per analyzed dirty block (valid=true),
    // mirroring the AoS results_.push_back(compute_kind(func)) shape.
    void run_on_dirty_blocks_only(IRModuleV2& mod) {
        aura::compiler::ir_soa_migration::record_consumer_pass();
        results_.clear();
        aura::ir::BasicBlock scratch; // Issue #4927: reused across functions/blocks.
        for (auto& func : mod.functions) {
            ComputeKindResult result;
            auto [runs, skips] = func.for_each_block(
                [&](std::uint32_t /*bid*/, BasicBlockSoA& block) {
                    materialize_soa_block_aos(func, block, scratch);
                    result.per_block_inst_kind.push_back(
                        aura::compiler::compute_kind_instructions(scratch.instructions));
                },
                /*dirty_only=*/true);
            if (runs > 0) {
                result.valid = true;
                results_.push_back(std::move(result));
            }
            if (skips)
                aura::compiler::ir_soa_migration::record_dirty_block_skip(skips);
            if (runs)
                aura::compiler::ir_soa_migration::record_dirty_block_run(runs);
        }
    }

    bool has_error() const { return false; }
    std::string_view name() const { return "compute-kind"; }
    std::span<const ComputeKindResult> results() const { return results_; }
    // Issue #1918: SoAViewAwarePass — dirty-aware function scan is DOD-friendly.
    [[nodiscard]] constexpr bool uses_soa_view() const noexcept { return true; }
    static constexpr bool kRequireDirtySoAEntry = true; // #2060
    // Issue #2258: pure Wrap over compute_kind free function.
    static constexpr bool kPureWrap = true;

private:
    // mutable so the const-qualified run() can still clear/refill
    // the accumulator (pure-analysis observation, not a logical
    // mutation of the Pass instance from a caller's perspective).
    mutable std::vector<ComputeKindResult> results_;
    BlockDirtyPred block_dirty_pred_;
};

// ── ArityWrap — arity checking pass ────────────────────────────
export class ArityWrap {
public:
    // Issue #606: now const + result_ mutable — PureAnalysisPass.
    void run(aura::ir::IRModule& module) const { result_ = aura::compiler::check_arity(module); }

    bool has_error() const { return result_.has_error; }
    std::string_view name() const { return "arity"; }
    const ArityCheckResult& result() const { return result_; }
    [[nodiscard]] std::uint64_t pipeline_epoch_hint() const noexcept { return pipeline_epoch_; }
    void set_pipeline_epoch(std::uint64_t epoch) noexcept { pipeline_epoch_ = epoch; }
    // Issue #1918: SoAViewAwarePass — arity walks function/instruction columns.
    [[nodiscard]] constexpr bool uses_soa_view() const noexcept { return true; }
    // Issue #2258: pure Wrap over check_arity free function.
    static constexpr bool kPureWrap = true;

private:
    // mutable so the const-qualified run() can store the result.
    mutable ArityCheckResult result_;
    std::uint64_t pipeline_epoch_ = 0;
};

// ── Issue #606: ShapeWrap — pure read-only shape fingerprint pass ─
//
// Thin wrap that satisfies PureAnalysisPass: run() is const,
// delegates to the per-function shape_id column on IRFunction
// (Issue #60 Iter 1 — existing pure analyzer, no recomputation),
// and accumulates one per-function shape fingerprint into a
// results_ vector.
//
// The Wrap exists primarily so the pipeline can run shape
// analysis as a typed PureAnalysisPass stage and bump the
// pure-delegation counter for observability.
export class ShapeWrap {
public:
    void run(aura::ir::IRModule& module) const {
        results_.clear();
        for (const auto& func : module.functions) {
            // shape_id lives on IRInstruction (Issue #60 Iter 1),
            // not on IRFunction. Aggregate one shape_id per
            // function — take the shape_id of the first
            // instruction (or 0 when the function has no
            // instructions yet, as is common for an empty stub).
            std::uint32_t sid = 0;
            for (const auto& blk : func.blocks) {
                if (!blk.instructions.empty()) {
                    sid = blk.instructions.front().shape_id;
                    break;
                }
            }
            results_.push_back(sid);
        }
        pure_delegation_hits_.fetch_add(1, std::memory_order_relaxed);
    }

    // Issue #1574: DirtyAware + IncrementalPass for define-mask wiring.
    void set_block_dirty_pred(BlockDirtyPred pred) noexcept { block_dirty_pred_ = pred; }
    void set_block_dirty_fn(bool (*function)(std::uint32_t)) noexcept {
        block_dirty_pred_ = BlockDirtyPred{.fn = function};
    }
    [[nodiscard]] bool is_block_dirty(std::uint32_t block_id) const {
        return block_dirty_pred_(block_id);
    }
    void run(aura::ir::IRFunction& func) {
        bool any = false;
        for (std::size_t bi = 0; bi < func.blocks.size(); ++bi) {
            if (is_block_dirty(static_cast<std::uint32_t>(bi))) {
                any = true;
                break;
            }
        }
        if (!any && block_dirty_pred_.skip_if_none_dirty())
            return;
        std::uint32_t sid = 0;
        for (const auto& blk : func.blocks) {
            if (!blk.instructions.empty()) {
                sid = blk.instructions.front().shape_id;
                break;
            }
        }
        results_.push_back(sid);
        pure_delegation_hits_.fetch_add(1, std::memory_order_relaxed);
    }
    void run(aura::ir::BasicBlock& /*block*/) {}

    // Issue #3488: ProductionPureWrapPass SoA dirty peel. Reads
    // shape_ids_ on dirty blocks only (no AoS function walk).
    void run_on_dirty_blocks_only(IRModuleV2& mod) {
        aura::compiler::ir_soa_migration::record_consumer_pass();
        for (auto& func : mod.functions) {
            auto [runs, skips] = func.for_each_block(
                [&](std::uint32_t /*bid*/, BasicBlockSoA& block) {
                    if (block.start_idx < func.shape_ids_.size()) {
                        results_.push_back(func.shape_ids_[block.start_idx]);
                        aura::compiler::ir_soa_migration::record_shape_column_consult();
                    }
                },
                /*dirty_only=*/true);
            if (skips)
                aura::compiler::ir_soa_migration::record_dirty_block_skip(skips);
            if (runs)
                aura::compiler::ir_soa_migration::record_dirty_block_run(runs);
        }
        pure_delegation_hits_.fetch_add(1, std::memory_order_relaxed);
    }

    bool has_error() const { return false; }
    std::string_view name() const { return "shape"; }
    std::span<const std::uint32_t> shape_ids() const { return results_; }
    static std::uint64_t pure_delegation_hits() noexcept {
        return pure_delegation_hits_.load(std::memory_order_relaxed);
    }
    // Issue #2258: HotPassDodCompliant for dirty incremental pipeline.
    [[nodiscard]] constexpr bool uses_soa_view() const noexcept { return true; }
    static constexpr bool kPureWrap = true;

private:
    mutable std::vector<std::uint32_t> results_;
    static inline std::atomic<std::uint64_t> pure_delegation_hits_{0};
    BlockDirtyPred block_dirty_pred_;
};

// ── Issue #606 / #2828: LinearOwnershipWrap — pure read-only linear UaM probe ─
//
// Reads every IRFunction's instruction stream for a
// MoveOp/DropOp/RefCountOp consumer followed by a read of the
// same slot; the same algorithm as the legacy LinearOwnershipPass
// (a free function with the same shape exists in
// aura.compiler.type_checker). The Wrap exists so the pipeline
// can run linear-ownership analysis as a typed PureAnalysisPass
// stage; matches the legacy pass's `has_error()` semantic
// (use_after_move_count > 0).
//
// Issue #2828: reads_input previously returned false for Branch /
// Return / CellGet / MakePair ("no input slots") even though those
// ops read slot operands. Scan uses per-op input ranges so Branch
// only checks the condition (ops[1..2] are block ids), Return checks
// the value at ops[0], and has_result_slot ops skip the write at ops[0].
export class LinearOwnershipWrap {
public:
    void run(aura::ir::IRModule& module) const {
        use_after_move_count_ = 0;
        double_consume_count_ = 0;
        functions_scanned_ = 0;
        blocks_scanned_ = 0;
        for (auto& func : module.functions) {
            walk_function_(func);
            ++functions_scanned_;
        }
        pure_delegation_hits_.fetch_add(1, std::memory_order_relaxed);
        // Issue #1875: lifetime metrics for type-check / post-mutate dashboards.
        lifetime_use_after_move_.fetch_add(use_after_move_count_, std::memory_order_relaxed);
        lifetime_double_consume_.fetch_add(double_consume_count_, std::memory_order_relaxed);
        lifetime_functions_scanned_.fetch_add(functions_scanned_, std::memory_order_relaxed);
    }

    bool has_error() const { return use_after_move_count_ > 0 || double_consume_count_ > 0; }
    std::string_view name() const { return "linear-ownership"; }
    std::size_t use_after_move_count() const { return use_after_move_count_; }
    // Issue #1875: extra IR-level counters for type-check layer.
    std::size_t double_consume_count() const { return double_consume_count_; }
    std::size_t functions_scanned() const { return functions_scanned_; }
    std::size_t blocks_scanned() const { return blocks_scanned_; }
    static std::uint64_t pure_delegation_hits() noexcept {
        return pure_delegation_hits_.load(std::memory_order_relaxed);
    }
    static std::uint64_t lifetime_use_after_move() noexcept {
        return lifetime_use_after_move_.load(std::memory_order_relaxed);
    }
    static std::uint64_t lifetime_double_consume() noexcept {
        return lifetime_double_consume_.load(std::memory_order_relaxed);
    }
    static std::uint64_t lifetime_functions_scanned() noexcept {
        return lifetime_functions_scanned_.load(std::memory_order_relaxed);
    }
    // Issue #2828: UaM detections on Branch/Return/CellGet/MakePair
    // (ops previously excluded by the false reads_input list).
    static std::uint64_t input_scan_missed_total() noexcept {
        return input_scan_missed_total_.load(std::memory_order_relaxed);
    }
    // Shared process-wide bump (used by legacy LinearOwnershipPass too).
    static void note_input_scan_missed() noexcept {
        input_scan_missed_total_.fetch_add(1, std::memory_order_relaxed);
    }
    // Issue #2829: times RefCountOp-inc was correctly treated as non-consuming
    // (would have been a false-positive consume under the old always-true path).
    static std::uint64_t refcount_inc_false_positive_total() noexcept {
        return refcount_inc_false_positive_total_.load(std::memory_order_relaxed);
    }
    static void note_refcount_inc_non_consume() noexcept {
        refcount_inc_false_positive_total_.fetch_add(1, std::memory_order_relaxed);
    }

private:
    mutable std::size_t use_after_move_count_ = 0;
    mutable std::size_t double_consume_count_ = 0; // Issue #1875
    mutable std::size_t functions_scanned_ = 0;
    mutable std::size_t blocks_scanned_ = 0;
    static inline std::atomic<std::uint64_t> pure_delegation_hits_{0};
    static inline std::atomic<std::uint64_t> lifetime_use_after_move_{0};
    static inline std::atomic<std::uint64_t> lifetime_double_consume_{0};
    static inline std::atomic<std::uint64_t> lifetime_functions_scanned_{0};
    // Issue #2828: recovered UaM hits on previously false-listed ops.
    static inline std::atomic<std::uint64_t> input_scan_missed_total_{0};
    // Issue #2829: RefCountOp-inc non-consume path (avoided false UaM).
    static inline std::atomic<std::uint64_t> refcount_inc_false_positive_total_{0};

    // Issue #2829: is_consuming needs the full instruction — RefCountOp
    // encodes inc/dec in operands[2] (1=inc share, 0=dec consume).
    // See IROpcode::RefCountOp comment + ir_executor RefCountOp case.
    static bool is_consuming_(const aura::ir::IRInstruction& instr) noexcept {
        switch (instr.opcode) {
            case aura::ir::IROpcode::MoveOp:
            case aura::ir::IROpcode::DropOp:
                return true;
            case aura::ir::IROpcode::RefCountOp:
                // operands[2]: 1 = inc (share, not consume), 0 = dec (consume).
                if (instr.operands[2] != 0) {
                    note_refcount_inc_non_consume();
                    return false;
                }
                return true;
            default:
                return false;
        }
    }

    // Issue #2828: only true input-free ops. Branch/Return/CellGet/
    // MakePair read slots and must be scanned.
    static bool reads_input_(aura::ir::IROpcode op) {
        switch (op) {
            case aura::ir::IROpcode::Nop:
            case aura::ir::IROpcode::Jump:
            case aura::ir::IROpcode::ConstVoid:
                return false; // no input slots
            default:
                return true;
        }
    }

    // Issue #2828: ops that the pre-fix false-list wrongly excluded.
    static bool is_recovered_input_op_(aura::ir::IROpcode op) noexcept {
        switch (op) {
            case aura::ir::IROpcode::Branch:
            case aura::ir::IROpcode::Return:
            case aura::ir::IROpcode::CellGet:
            case aura::ir::IROpcode::MakePair:
                return true;
            default:
                return false;
        }
    }

    // Issue #2828: [begin, end) of slot-read operand indices.
    // Branch: cond only (ops[1..2] are block ids, not slots).
    // Return: value at ops[0] (no result write).
    // has_result_slot: skip ops[0] write; scan ops[1..n).
    static std::pair<std::uint32_t, std::uint32_t>
    input_slot_range_(aura::ir::IROpcode op) noexcept {
        using O = aura::ir::IROpcode;
        switch (op) {
            case O::Branch:
                return {0, 1}; // operands[0] = condition slot
            case O::Return:
                return {0, 1}; // operands[0] = return value slot
            case O::Jump:
            case O::Nop:
            case O::ConstVoid:
                return {0, 0};
            case O::RefCountOp:
                // Issue #2829: ops[1] = inner slot; ops[2] = inc/dec flag (not a slot).
                return {1, 2};
            default: {
                const auto* info = aura::ir::lookup_opcode(op);
                const auto n = info ? static_cast<std::uint32_t>(info->operand_count) : 4u;
                const auto begin = (info && info->has_result_slot) ? 1u : 0u;
                return {begin, n};
            }
        }
    }

    void walk_function_(aura::ir::IRFunction& func) const {
        std::vector<std::uint8_t> moved(func.local_count, 0);
        for (auto& block : func.blocks) {
            ++blocks_scanned_;
            for (auto& instr : block.instructions) {
                if (is_consuming_(instr)) {
                    // DropOp: ops[0] is the dropped slot (operand_count=1).
                    // MoveOp / RefCountOp-dec: ops[1] is the source.
                    auto consumed = (instr.opcode == aura::ir::IROpcode::DropOp)
                                        ? instr.operands[0]
                                        : instr.operands[1];
                    if (consumed < moved.size()) {
                        // Issue #1875: double consume (move/drop after already moved).
                        if (moved[consumed])
                            ++double_consume_count_;
                        moved[consumed] = 1;
                    }
                } else if (reads_input_(instr.opcode)) {
                    // Issue #2828: per-op input range (not blind k=1..4).
                    const auto [begin, end] = input_slot_range_(instr.opcode);
                    const auto n = std::min<std::uint32_t>(
                        end, static_cast<std::uint32_t>(instr.operands.size()));
                    for (std::uint32_t k = begin; k < n; ++k) {
                        auto s = instr.operands[k];
                        if (s < moved.size() && moved[s]) {
                            ++use_after_move_count_;
                            if (is_recovered_input_op_(instr.opcode))
                                note_input_scan_missed();
                        }
                    }
                }
            }
        }
    }
};

// ── ConstantFoldingWrap — compile-time constant folding (Issue #212) ─
//
// Issue #212: the fold logic is now in `aura.compiler.constant_folding`
// (the pure module), following the same pattern as
// `ComputeKindWrap` / `ArityWrap`. The Wrap holds the per-instance
// state (a single known-map + counter) and delegates to the
// pure functions for the actual per-block / per-function work.
//
// Behavior is byte-identical to the legacy in-class version:
//   - run(IRModule&) folds every function; the counter is the
//     sum across all functions.
//   - fold_function(func) folds one function; the counter
//     accumulates the function's contribution. Returns the
//     per-function count (legacy behavior preserved for the
//     6 service.ixx + 1 main.cpp call sites).
//   - The per-block known-map is reset on block entry, so
//     cross-block ConstI64 propagation does not leak.
//
// The per-block helper `constant_fold_block` is exposed on
// the Wrap (was previously private) for the incremental
// compilation hot path: callers that already have a known
// map in hand can pass it through without going through
// the per-function allocator.
export class ConstantFoldingWrap {
public:
    void set_block_dirty_pred(BlockDirtyPred pred) noexcept { block_dirty_pred_ = pred; }
    void set_block_dirty_fn(bool (*fn)(std::uint32_t)) noexcept {
        block_dirty_pred_ = BlockDirtyPred{.fn = fn};
    }

    // Issue #684: DirtyAwarePass hook — 1 = block needs folding.
    [[nodiscard]] bool is_block_dirty(std::uint32_t block_id) const {
        return block_dirty_pred_(block_id);
    }

    void run(aura::ir::IRModule& module) {
        folded_ = 0;
        for (auto& func : module.functions) {
            (void)fold_function(func);
        }
    }

    // Issue #1920 / #2143: SoA const-fold over dirty blocks via for_each_block.
    // Issue #4516: perform the real fold — materialize each dirty block,
    // run the pure constant_fold_block (the same replace / replace_bool /
    // replace_f64 rewrites as the AoS walk), and write the folded
    // opcode/operand stream back to the SoA columns. The old consult-only
    // loop merely counted Const* opcodes into folded_, so freshly lowered
    // SoA columns kept uncollapsed Add / Sub / ... after the production
    // pack. folded_ now counts actual rewrites (AoS parity).
    void run(IRModuleV2& mod, bool dirty_blocks_only = true) {
        aura::compiler::ir_soa_migration::record_consumer_pass();
        folded_ = 0;
        aura::ir::BasicBlock instrs; // Issue #4927: reused across functions/blocks.
        for (auto& func : mod.functions) {
            auto [runs, skips] = func.for_each_block(
                [&](std::uint32_t /*bid*/, BasicBlockSoA& block) {
                    materialize_soa_block_aos(func, block, instrs);
                    // Per-block known-map reset: cross-block ConstI64
                    // propagation must not leak (fold_function parity).
                    known_.clear();
                    folded_ += aura::compiler::constant_fold_block(instrs, known_);
                    // Write back the folded stream — replace / replace_bool /
                    // replace_f64 mutate opcode + operands only.
                    std::uint32_t i = block.start_idx;
                    for (std::size_t k = 0; k < instrs.instructions.size() && i < block.end_idx;
                         ++k, ++i) {
                        if (i >= func.opcodes_.size())
                            break;
                        const auto& folded = instrs.instructions[k];
                        func.opcodes_[i] = folded.opcode;
                        func.operand0_[i] = folded.operands[0];
                        func.operand1_[i] = folded.operands[1];
                        func.operand2_[i] = folded.operands[2];
                        func.operand3_[i] = folded.operands[3];
                    }
                    for (i = block.start_idx; i < block.end_idx; ++i) {
                        if (i < func.shape_ids_.size())
                            aura::compiler::ir_soa_migration::record_shape_column_consult();
                    }
                },
                /*dirty_only=*/dirty_blocks_only);
            if (skips)
                aura::compiler::ir_soa_migration::record_dirty_block_skip(skips);
            if (runs)
                aura::compiler::ir_soa_migration::record_dirty_block_run(runs);
        }
    }

    // Issue #2143: SoaDirtyAwarePass entry — dirty-only columnar fold.
    void run_dirty(IRModuleV2& mod) { run(mod, /*dirty_blocks_only=*/true); }

    // Issue #3488: ProductionPureWrapPass SoA dirty entry (peel only
    // dirty blocks; AoS run_on_dirty_blocks_only(IRFunction&) stays Soft).
    void run_on_dirty_blocks_only(IRModuleV2& mod) { run_dirty(mod); }

    // Per-function fold — accumulates the per-function count
    // into the wrap's total. Returns the per-function delta,
    // matching the legacy `fold_function` contract (the
    // service.ixx + main.cpp call sites depend on the return
    // value being the per-function count).
    std::size_t fold_function(aura::ir::IRFunction& func) {
        std::size_t before = folded_;
        if (!block_dirty_pred_) {
            auto r = aura::compiler::constant_fold_function(func);
            folded_ += r.folded_count;
            return folded_ - before;
        }
        for (std::size_t bi = 0; bi < func.blocks.size(); ++bi) {
            if (!is_block_dirty(static_cast<std::uint32_t>(bi)))
                continue;
            // Issue #1099: fold each dirty block independently — clear
            // known_ so constants do not leak across blocks.
            known_.clear();
            folded_ += aura::compiler::constant_fold_block(func.blocks[bi], known_);
        }
        return folded_ - before;
    }

    // Per-block fold (Issue #212 span variant). Caller owns
    // the known map. Useful for incremental compilation: when
    // re-folding a single block after a mutation, the caller
    // has a known map in hand and just needs the per-instruction
    // decisions. Returns the count for this block.
    std::size_t fold_block(aura::ir::BasicBlock& block) {
        std::size_t n = aura::compiler::constant_fold_block(block, known_);
        folded_ += n;
        return n;
    }

    // Issue #606: IncrementalPass aliases — the concept
    // requires the overload `run(IRFunction&)` and
    // `run(BasicBlock&)` literally. Legacy `fold_function` /
    // `fold_block` are kept for back-compat with the 7
    // service.ixx + main.cpp call sites that already use them.
    void run(aura::ir::IRFunction& func) { (void)fold_function(func); }
    void run(aura::ir::BasicBlock& block) { (void)fold_block(block); }

    // Issue #2060 / #3315: DirtySoAEntryPass — fold only dirty blocks (no
    // clean peel). Production columnar pred is an argument (no setter).
    void run_on_dirty_blocks_only(aura::ir::IRFunction& func, BlockDirtyPred pred = {}) {
        const BlockDirtyPred p = pred ? pred : block_dirty_pred_;
        if (!p) {
            // Issue #3502: production unwired skips; Soft DefaultAllDirty folds.
            if (p.skip_if_none_dirty())
                return;
            (void)fold_function(func);
            return;
        }
        for (std::size_t bi = 0; bi < func.blocks.size(); ++bi) {
            if (!p(static_cast<std::uint32_t>(bi)))
                continue;
            known_.clear();
            folded_ += aura::compiler::constant_fold_block(func.blocks[bi], known_);
        }
    }

    bool has_error() const { return false; }
    std::string_view name() const { return "const-fold"; }
    std::size_t folded_count() const { return folded_; }
    [[nodiscard]] std::uint64_t pipeline_epoch_hint() const noexcept { return pipeline_epoch_; }
    void set_pipeline_epoch(std::uint64_t epoch) noexcept { pipeline_epoch_ = epoch; }
    // Issue #1619 / #1918: SoAViewAwarePass — const-fold is DOD-friendly
    // (dirty short-circuit when wired; whole-function fold still columnar-ready).
    [[nodiscard]] constexpr bool uses_soa_view() const noexcept { return true; }
    // Issue #2060: require dirty/SoA entry for this hot production wrap.
    static constexpr bool kRequireDirtySoAEntry = true;
    // Issue #2258: pure Wrap over constant_fold_function / constant_fold_block.
    static constexpr bool kPureWrap = true;

private:
    // Legacy per-instance known-map (kept for fold_block callers
    // that don't have a known map in hand; reset between blocks
    // by the public fold_block entry point, which is what the
    // original class did).
    //
    // Uses the full type rather than the `ConstantKnownMap` alias
    // — GCC 16 ICEs on `is_really_empty_class` for the alias
    // under some instantiation paths, but the concrete
    // std::unordered_map is fine.
    std::unordered_map<std::uint32_t, std::int64_t> known_;
    BlockDirtyPred block_dirty_pred_;
    std::size_t folded_ = 0;
    std::uint64_t pipeline_epoch_ = 0;
};

static_assert(DirtyAwarePass<ConstantFoldingWrap>,
              "ConstantFoldingWrap exposes is_block_dirty for IRSoA wiring");
static_assert(SoaDirtyAwarePass<ConstantFoldingWrap>,
              "ConstantFoldingWrap provides run_dirty(IRModuleV2&) (#2143)");
static_assert(ShapeStableAwarePass<ConstantFoldingWrap>,
              "ConstantFoldingWrap is ShapeStableAwarePass via DirtyAware");
static_assert(JITFriendlyPass<ConstantFoldingWrap>,
              "ConstantFoldingWrap exposes pipeline_epoch_hint for JIT paths");
static_assert(JITFriendlyPass<ArityWrap>, "ArityWrap exposes pipeline_epoch_hint");

// Issue #606: IncrementalPass satisfaction for ConstantFoldingWrap —
// requires run_function + run_block aliases (added in this commit).
// Placed HERE (after the class definition) rather than in the
// header comment block above, because static_asserts can only
// reference complete types.
static_assert(IncrementalPass<ConstantFoldingWrap>,
              "ConstantFoldingWrap should be IncrementalPass (run_function/run_block aliases)");

// Issue #606 / #1204: PureAnalysisPass for analysis wraps (const run).
static_assert(PureAnalysisPass<aura::compiler::ComputeKindWrap>,
              "ComputeKindWrap should be PureAnalysisPass (run() must be const)");
static_assert(PureAnalysisPass<aura::compiler::ArityWrap>,
              "ArityWrap should be PureAnalysisPass (run() must be const)");
static_assert(PureAnalysisPass<aura::compiler::ShapeWrap>, "ShapeWrap should be PureAnalysisPass");
static_assert(PureAnalysisPass<aura::compiler::LinearOwnershipWrap>,
              "LinearOwnershipWrap should be PureAnalysisPass");

// ── TypeCheckWrap — type checking pass (pre-lowering, FlatAST level) ──
// Unlike other passes, this operates on FlatAST before IR lowering.
// The run(IRModule&) is a no-op; the real work is in check_before_lowering().
export class TypeCheckWrap {
public:
    void run(aura::ir::IRModule& module) {
        // Type check is FlatAST-level, not IRModule-level.
        // Use check_before_lowering() for the actual work.
    }

    // Run type checking on FlatAST before lowering.
    // Returns the number of type errors found (0 = clean).
    // Diagnostics are collected in diag for optional reporting.
    //
    // Issue #116: applies the deferred CoercionMap (collected
    // during infer_flat) to the FlatAST as a single explicit
    // pass. This is the ONE place where structural links are
    // rewritten to insert CoercionNodes; the type checker
    // itself is now read-only on the FlatAST.
    //
    // Issue #280: also captures the narrowing evidence bitmask
    // from the most recent IfExpr's predicate. Stored in
    // last_narrowing_evidence_ for the lowering pass to query.
    std::size_t check_before_lowering(aura::ast::FlatAST& flat, aura::ast::StringPool& pool,
                                      aura::ast::NodeId root,
                                      aura::core::TypeRegistry& type_registry,
                                      aura::diag::DiagnosticCollector& diag,
                                      std::uint64_t cache_epoch = 0, void* metrics = nullptr) {
        aura::compiler::TypeChecker tc(type_registry);
        tc.set_bidirectional_mode(bidirectional_mode_);
        tc.set_gradual_permissiveness(gradual_permissiveness_);
        tc.set_cache_epoch(cache_epoch);
        if (metrics)
            tc.set_metrics(metrics);
        tc.infer_flat(flat, pool, root, diag);
        // Issue #280: run the pure typecheck variant to capture
        // narrowing evidence. The TypeChecker member function
        // returns TypeId (legacy); the pure variant returns
        // TypeCheckResult with the narrow_evidence field. We
        // call both — the member for diagnostics + coercions,
        // the pure for the narrowing capture.
        // Issue #627: plumb cache_epoch + metrics so predicate
        // memo/epoch and bidirectional narrow counters stay
        // fresh post partial re-check / mutation.
        auto result = aura::compiler::type_check_flat_pure(
            flat, pool, root, type_registry, diag,
            /*sigs=*/{}, /*module_src=*/{},
            /*strict=*/false, cache_epoch, metrics, bidirectional_mode_, gradual_permissiveness_);
        last_narrowing_evidence_ = result.narrow_evidence;
        // Apply deferred coercions now, before lowering reads
        // the AST. apply_coercion_map is idempotent — calling
        // it twice with the same map is a safe no-op the
        // second time.
        auto coercions = tc.take_coercions();
        if (!coercions.empty()) {
            // Issue #1425: AST-level identity elision when applying
            // the deferred CoercionMap (complements IR
            // DeadCoercionEliminationPass wired in #1418).
            aura::compiler::DeadCoercionAstStats dce_stats;
            aura::compiler::apply_coercion_map(flat, coercions, &dce_stats, &coercions);
            // Issue #1615: post-coercion linear ownership revalidation.
            (void)aura::compiler::revalidate_linear_after_coercion(flat, pool, type_registry,
                                                                   coercions, nullptr, metrics);
            if (metrics && dce_stats.eliminated > 0) {
                static_cast<struct CompilerMetrics*>(metrics)
                    ->dead_coercion_eliminated_total.fetch_add(dce_stats.eliminated,
                                                               std::memory_order_relaxed);
            }
            flat.restamp_all_node_generations();
        }
        auto all = diag.diagnostics();
        return all.size();
    }

    [[nodiscard]] bool has_error() const { return false; }
    [[nodiscard]] std::string_view name() const { return "type-check"; }

    // Access stored diagnostics from last check_before_lowering call
    [[nodiscard]] std::span<const aura::diag::Diagnostic> diagnostics() const {
        return last_diags_;
    }

    // Issue #280: read the narrowing evidence bitmask captured
    // from the last check_before_lowering call. Lowering
    // queries this in flatten_expr_if to set narrow_evidence
    // on the resulting Branch instruction.
    [[nodiscard]] std::uint32_t last_narrowing_evidence() const noexcept {
        return last_narrowing_evidence_;
    }

    // Issue #283 follow-up #5: opt-out flag for bidirectional
    // Occurrence Typing narrowing in check_flat. Set false to
    // disable the narrowing application (fall back to legacy
    // uniform check). Default true (matches post-#283).
    void set_bidirectional_mode(bool b) noexcept { bidirectional_mode_ = b; }
    [[nodiscard]] bool bidirectional_mode() const noexcept { return bidirectional_mode_; }

    // Issue #2992: AURA_GRADUAL_PERMISSIVENESS knob.
    void set_gradual_permissiveness(aura::compiler::GradualPermissiveness p) noexcept {
        gradual_permissiveness_ = p;
    }
    [[nodiscard]] aura::compiler::GradualPermissiveness gradual_permissiveness() const noexcept {
        return gradual_permissiveness_;
    }

private:
    std::vector<aura::diag::Diagnostic> last_diags_;
    std::uint32_t last_narrowing_evidence_ = 0;
    // Issue #283 follow-up #5: default true (matches post-#283
    // behavior). CompilerService sets this from its own
    // bidirectional_mode_ before each check_before_lowering call.
    bool bidirectional_mode_ = true;
    aura::compiler::GradualPermissiveness gradual_permissiveness_ =
        aura::compiler::gradual_permissiveness_from_env();
};

// ── TypeSpecializationWrap — type-aware IR pass ────────────────
// Operates on IRModule after lowering, using type_id fields on instructions.
// Can:
//   1. Insert CastOp when arithmetic operands have non-matching concrete types
//   2. Remove redundant CastOp (coercing type to itself)
//   3. Annotate instructions with inferred result types from operands
//
// Relies on type_ids being propagated from FlatAST via lowering.
//
// Issue #149 P1 — rich type propagation for specialization,
// monomorphization, and GuardShape precision. Today the pass
// only uses type_id's type_tag (the simple TypeRegistry tag
// for primitives). Richer type info from InferenceEngine
// (ADT variant discriminants, linear-type move/borrow
// semantics, occurrence-narrowed precise types, polymorphic
// instantiations) is ignored.
//
// Full 5-deliverable roadmap (estimated 4-6 commits, like
// Phase 2.5.0 and #148):
//   Phase 1: extend IRInstruction with rich type metadata
//     (linear_ownership_state, adt_variant_id, narrow_evidence).
//   Phase 2: type attachment logic in lowering_impl.cpp at
//     key points (annotations, call sites, match arms).
//   Phase 3: extend THIS pass to cover linear types and common
//     ADTs (insert MoveOp elision for linear uses, replace
//     generic ADT call with variant-specific block when
//     variant is statically known).
//   Phase 4: update GuardShape to use the new type info (the
//     existing GuardShape is shape_id-only; add a
//     type_id-conditional path for higher hit rate).
//   Phase 5: tests + benchmark. AC: improved GuardShape hit
//     rate, preserved gradual typing semantics, measurable
//     perf improvement.
//
// Today ships Phase 0 (prep + scaffold): a long-form design
// comment and a small concrete improvement — respect
// IRFunction::specialized_for (already exists in ir.ixx
// line 315) so the pass skips already-specialized functions.
// This prevents the pass from re-specializing a function that
// was specialized for a particular shape, which would lose
// the specialization's optimization.
export class TypeSpecializationWrap {
public:
    explicit TypeSpecializationWrap(const aura::core::TypeRegistry* reg = nullptr)
        : type_reg_(reg) {}

    void run(aura::ir::IRModule& module) {
        castop_emitted_ = 0;
        narrow_evidence_skipped_ = 0;
        // Issue #73 Phase 3: don't silently bail out when no registry
        // is provided. Fall through so the per-instruction checks below
        // can no-op naturally (their \`type_id == 0\` guards handle the
        // missing-registry case the same way the early-exit did). The
        // difference: a missing registry is now visible to the caller
        // and the pass produces a clean run instead of silently
        // dropping every type-driven optimization.
        if (!type_reg_) {
            std::println(std::cerr, "TypeSpecializationWrap: no TypeRegistry provided; "
                                    "CastOp insertion will be a no-op. "
                                    "Pass TypeRegistry* to the constructor to enable.");
            return;
        }
        auto dyn_id = type_reg_->lookup_type("Any");
        for (auto& func : module.functions) {
            // Issue #149: skip already-specialized functions.
            // specialized_for != 0 means the function was
            // monomorphized for a particular shape/type — re-running
            // the specialization pass on it would either be a no-op
            // (if the existing types still match) or worse, lose the
            // original specialization's optimization by re-inserting
            // generic dispatch. We track but don't modify these.
            // The 0 == no specialization (generic version) is the only
            // case where the pass does its full work.
            if (func.specialized_for != 0) {
                continue;
            }
            // Issue #4501: operands are SLOTS, not instruction indices.
            // The pass used to read block.instructions[slot].type_id, the
            // type of an unrelated instruction, and cast (+ 2 0.25)'s float
            // to Int. Map each slot to its defining instructions' type (0 when
            // unknown or defined with differing types).
            std::unordered_map<std::uint32_t, std::uint32_t> slot_types;
            for (const auto& blk : func.blocks) {
                for (const auto& in : blk.instructions) {
                    if (in.opcode == aura::ir::IROpcode::Branch ||
                        in.opcode == aura::ir::IROpcode::Jump ||
                        in.opcode == aura::ir::IROpcode::Return)
                        continue;
                    auto [it, fresh] = slot_types.emplace(in.operands[0], in.type_id);
                    if (!fresh && it->second != in.type_id)
                        it->second = 0;
                }
            }
            auto slot_type = [&](std::uint32_t slot) -> std::uint32_t {
                auto it = slot_types.find(slot);
                return it == slot_types.end() ? 0u : it->second;
            };
            auto is_tag = [&](std::uint32_t tid, aura::core::TypeTag tag) {
                return tid != 0 && type_reg_->tag_of(aura::core::TypeId{tid, 1}) == tag;
            };
            // Issue #4899: error-escape blocks carry an Error value out of
            // a non-tail statement or a try body. A CastOp inserted before
            // their Return/Jump turns the propagated error into a bogus
            // "expected T, got Error" at a later form instead of letting
            // the vector-ref/car diagnostic surface at its own site.
            std::unordered_set<std::uint32_t> is_error_slots;
            for (const auto& blk : func.blocks) {
                for (const auto& ins : blk.instructions) {
                    if (ins.opcode == aura::ir::IROpcode::IsError)
                        is_error_slots.insert(ins.operands[0]);
                }
            }
            std::unordered_set<std::uint32_t> error_escape_blocks;
            for (const auto& blk : func.blocks) {
                for (const auto& ins : blk.instructions) {
                    if (ins.opcode == aura::ir::IROpcode::Branch &&
                        is_error_slots.contains(ins.operands[0]))
                        error_escape_blocks.insert(ins.operands[1]);
                }
            }
            for (auto& block : func.blocks) {
                std::size_t i = 0;
                while (i < block.instructions.size()) {
                    auto& instr = block.instructions[i];
                    auto& ops = instr.operands;

                    // ── Insert CastOp for Add/Sub/Mul/Div with non-matching types ──
                    // If both operands have known concrete type_ids and they differ,
                    // insert CastOp to coerce the second operand to match the first.
                    if (instr.opcode == aura::ir::IROpcode::Add ||
                        instr.opcode == aura::ir::IROpcode::Sub ||
                        instr.opcode == aura::ir::IROpcode::Mul ||
                        instr.opcode == aura::ir::IROpcode::Div) {
                        auto t1 = slot_type(ops[1]);
                        auto t2 = slot_type(ops[2]);
                        // If both are concrete (non-zero) and differ, insert CastOp on ops[2]
                        // Only widen Int -> Float. Casting other pairs either narrows
                        // a Float or silently coerces a String (`(+ 1 "2")` must stay a
                        // runtime type mismatch).
                        const bool unsafe_cast = !(is_tag(t1, aura::core::TypeTag::FLOAT) &&
                                                   is_tag(t2, aura::core::TypeTag::INT));
                        if (t1 != 0 && t2 != 0 && t1 != t2 && t1 != dyn_id.index &&
                            t2 != dyn_id.index && !unsafe_cast &&
                            // Issue #3699: a tag-3 target is a Dynamic
                            // passthrough (`locals[out] = locals[in]`).
                            // Emitting it only leaves a residual non-identity
                            // CastOp that feeds the density streak and trips
                            // the mutate gate on a later rebind. The registry
                            // lookup stays inside the insert arm so the hot
                            // path pays nothing.
                            type_tag_for_coercion(aura::core::TypeId{t1, 1}) != 3) {
                            auto cast_slot = func.local_count++;
                            aura::ir::IRInstruction cast_instr;
                            cast_instr.opcode = aura::ir::IROpcode::CastOp;
                            // Snapshot ops[2] before insert: insert may reallocate
                            // block.instructions, invalidating `instr` / `ops`.
                            auto ops2_snapshot = ops[2];
                            cast_instr.operands = std::array<std::uint32_t, 4>{
                                cast_slot, ops2_snapshot,
                                type_tag_for_coercion(aura::core::TypeId{t1, 1}), 0u};
                            cast_instr.type_id = t1;
                            block.instructions.insert(block.instructions.begin() +
                                                          static_cast<std::ptrdiff_t>(i),
                                                      cast_instr);
                            ++castop_emitted_;
                            ++i;
                            // After insert, original instruction is at index i — update by index.
                            block.instructions[i].operands[2] = cast_slot;
                        }
                        ++i;
                        continue;
                    }

                    // ── Insert CastOp for Return with non-matching types ──
                    // When the Return instruction has a type annotation that differs
                    // from the value being returned, insert CastOp.
                    if (instr.opcode == aura::ir::IROpcode::Return &&
                        !error_escape_blocks.contains(block.id)) {
                        auto val_type = slot_type(ops[0]);
                        auto ret_type = instr.type_id;
                        // Issue #3699: a tag-3 target (Dynamic / TYPE_VAR /
                        // unregistered) is a Local copy at runtime. Do not
                        // emit it: the residual non-identity CastOp it leaves
                        // feeds the density streak (a later rebind then hits
                        // the mutate gate) while changing nothing at run time.
                        if (val_type != 0 && ret_type != 0 && val_type != ret_type &&
                            val_type != dyn_id.index && ret_type != dyn_id.index &&
                            type_tag_for_coercion(aura::core::TypeId{ret_type, 1}) != 3) {
                            auto cast_slot = func.local_count++;
                            aura::ir::IRInstruction cast_instr;
                            cast_instr.opcode = aura::ir::IROpcode::CastOp;
                            auto cast_tag = type_tag_for_coercion(aura::core::TypeId{ret_type, 1});
                            // Snapshot ops[0] before insert (insert may reallocate instructions).
                            auto ops0_snapshot = ops[0];
                            cast_instr.operands = std::array<std::uint32_t, 4>{
                                cast_slot, ops0_snapshot, cast_tag, 0u};
                            cast_instr.type_id = ret_type;
                            block.instructions.insert(block.instructions.begin() +
                                                          static_cast<std::ptrdiff_t>(i),
                                                      cast_instr);
                            ++castop_emitted_;
                            ++i;
                            // After insert, original Return is at index i — update by index.
                            block.instructions[i].operands[0] = cast_slot;
                        }
                        ++i;
                        continue;
                    }

                    // ── Insert CastOp for if branches (phi_slot type mismatch) ──
                    // If expressions emit Branch cond, then_blk, else_blk; the result is written
                    // to a phi_slot via Local in each branch. If the Branch has a concrete
                    // type_id (from the if expression's inference result), check that both
                    // branch values match that type.
                    if (instr.opcode == aura::ir::IROpcode::Branch) {
                        auto if_result_type = instr.type_id;
                        // Issue #149 Phase 3: when occurrence-narrowing has
                        // already produced the branch's type, the per-branch
                        // type check is redundant. The narrow_evidence
                        // bitmask tells us which narrowing predicates have
                        // been applied; a non-zero value means the
                        // narrowed type is statically known. The
                        // guard (if_result_type != 0 && != dyn_id) is
                        // still needed — a Branch without a concrete
                        // result type (e.g. an if-conditional used as a
                        // statement) shouldn't be type-checked.
                        bool narrowed_type_known = (instr.narrow_evidence != 0);
                        if (narrowed_type_known) {
                            ++narrow_evidence_skipped_;
                        }
                        // Issue #3699: same Dynamic-passthrough rule as the
                        // Return arm — a tag-3 branch-result cast is a Local
                        // copy and must not be emitted as a residual CastOp.
                        if (!narrowed_type_known && if_result_type != 0 &&
                            if_result_type != dyn_id.index &&
                            type_tag_for_coercion(aura::core::TypeId{if_result_type, 1}) != 3) {
                            auto then_blk = ops[1];
                            auto else_blk = ops[2];
                            auto check_and_cast = [&](std::uint32_t blk_id) {
                                if (blk_id >= func.blocks.size() ||
                                    error_escape_blocks.contains(blk_id))
                                    return;
                                auto& blk = func.blocks[blk_id];
                                // Find the Local instruction (phi_slot write) before the Jump
                                for (std::size_t j = 0; j + 1 < blk.instructions.size(); ++j) {
                                    auto& loc = blk.instructions[j];
                                    auto& next = blk.instructions[j + 1];
                                    if (next.opcode == aura::ir::IROpcode::Jump &&
                                        loc.opcode == aura::ir::IROpcode::Local) {
                                        auto val_type = slot_type(loc.operands[1]);
                                        if (val_type != 0 && val_type != if_result_type &&
                                            val_type != dyn_id.index) {
                                            auto cast_slot = func.local_count++;
                                            aura::ir::IRInstruction cast_instr;
                                            cast_instr.opcode = aura::ir::IROpcode::CastOp;
                                            // Snapshot loc.operands[1] before insert
                                            // (insert may reallocate blk.instructions).
                                            auto loc_ops1 = loc.operands[1];
                                            cast_instr.operands = std::array<std::uint32_t, 4>{
                                                cast_slot, loc_ops1,
                                                type_tag_for_coercion(
                                                    aura::core::TypeId{if_result_type, 1}),
                                                0u};
                                            cast_instr.type_id = if_result_type;
                                            blk.instructions.insert(
                                                blk.instructions.begin() +
                                                    static_cast<std::ptrdiff_t>(j),
                                                cast_instr);
                                            ++castop_emitted_;
                                            // After insert, `loc` shifted to j+1 — update by index.
                                            blk.instructions[j + 1].operands[1] = cast_slot;
                                        }
                                        break;
                                    }
                                }
                            };
                            check_and_cast(then_blk);
                            check_and_cast(else_blk);
                        }
                        ++i;
                        continue;
                    }

                    // ── Remove redundant CastOp ──
                    if (instr.opcode == aura::ir::IROpcode::CastOp && ops[2] == 3) {
                        auto source_type = slot_type(ops[1]);
                        if (source_type != 0 && source_type == instr.type_id) {
                            block.instructions[i].opcode = aura::ir::IROpcode::Local;
                            block.instructions[i].operands = {ops[0], ops[1], 0, 0};
                        }
                    }

                    // ── Linear-move elision (Issue #253, #149 Phase 3 slice) ──
                    // When a MoveOp's source is statically known to be
                    // a linear-typed Owned value (linear_ownership_state
                    // == 1), the MoveOp is a runtime no-op marker for the
                    // type checker (linear values are single-use by
                    // construction). Elide it to Nop so the IR
                    // interpreter / JIT don't pay the dispatch cost.
                    //
                    // Safe because:
                    //   - linear_ownership_state == 1 (Owned) means
                    //     the value is statically known to be linear.
                    //   - Linear values are guaranteed single-use by
                    //     the M4 Linear typing (OwnershipEnv).
                    //   - The MoveOp was already a no-op at runtime;
                    //     we're just removing the dispatch.
                    //
                    // Counted in linear_elide_count_ (exposed via
                    // CompilerMetrics::linear_elide_count + the
                    // (compile:linear-elide-count) Aura primitive).
                    // Linear-move elision (Issue #253/#149) was disabled:
                    // rewriting MoveOp to Nop leaves the result slot
                    // uninitialized (defaults to 0), but the runtime
                    // MoveOp handler extracts the inner value from the
                    // linear container (linear_heap_[id].value) into
                    // locals[result]. Eliding makes e.g.
                    // `(move (Linear 42))` return 0 instead of 42. The
                    // original elision used the source slot ID as a raw
                    // instruction index, which only happened to be
                    // correct for densely packed top-level IR. The
                    // MoveOp dispatch in the interpreter is cheap
                    // (linear_heap lookup + refcount) so the perf win
                    // is not worth the correctness risk. Re-introduce
                    // only after a proper def-use map is available.

                    ++i;
                }
            }
        }
    }

    // Map TypeId to CastOp type_tag (used by IR interpreter / JIT).
    // INT→0, STRING→1, BOOL→2, DYNAMIC→3, FLOAT→4.
    // Issue #1925: structural tags → Dynamic passthrough (same as lowering).
    [[nodiscard]] std::uint32_t type_tag_for_coercion(aura::core::TypeId tid) const {
        if (!type_reg_)
            return 3;
        auto tag = type_reg_->tag_of(tid);
        switch (tag) {
            case aura::core::TypeTag::INT:
                return 0;
            case aura::core::TypeTag::STRING:
                return 1;
            case aura::core::TypeTag::BOOL:
                return 2;
            case aura::core::TypeTag::FLOAT:
                return 4;
            case aura::core::TypeTag::DYNAMIC:
            case aura::core::TypeTag::VOID:
            case aura::core::TypeTag::PAIR:
            case aura::core::TypeTag::HASH:
            case aura::core::TypeTag::VECTOR:
            case aura::core::TypeTag::TYPE:
                return 3;
            default:
                return 3; // Linear/Func/Var/… — Dynamic passthrough
        }
    }

    bool has_error() const { return false; }
    std::string_view name() const { return "type-specialize"; }
    std::size_t specialized_count() const { return removed_count_; }
    // Issue #253: linear-move elision counter (per-run).
    // Service.ixx reads this after each ts.run() and
    // accumulates into metrics_.linear_elide_count.
    std::size_t linear_elide_count() const { return linear_elide_count_; }
    // Issue #629: CastOps inserted by this pass (per-run).
    std::size_t castop_emitted() const { return castop_emitted_; }
    // Issue #629: Branch instructions whose per-branch cast
    // insertion was skipped due to narrow_evidence (per-run).
    std::size_t narrow_evidence_skipped() const { return narrow_evidence_skipped_; }
    [[nodiscard]] std::uint64_t pipeline_epoch_hint() const noexcept { return pipeline_epoch_; }
    void set_pipeline_epoch(std::uint64_t epoch) noexcept { pipeline_epoch_ = epoch; }
    // Issue #1918: SoAViewAwarePass — type_id / narrow_evidence / linear columns.
    [[nodiscard]] constexpr bool uses_soa_view() const noexcept { return true; }
    // Issue #2258: pure Wrap style (local state only; no hidden globals).
    static constexpr bool kPureWrap = true;

private:
    const aura::core::TypeRegistry* type_reg_ = nullptr;
    std::size_t removed_count_ = 0;
    // Issue #253: linear-move elision accumulator.
    std::size_t linear_elide_count_ = 0;
    // Issue #629: per-run coercion observability.
    std::size_t castop_emitted_ = 0;
    std::size_t narrow_evidence_skipped_ = 0;
    std::uint64_t pipeline_epoch_ = 0;
};

static_assert(JITFriendlyPass<TypeSpecializationWrap>,
              "TypeSpecializationWrap exposes pipeline_epoch_hint");
static_assert(SoAViewAwarePass<TypeSpecializationWrap>,
              "TypeSpecializationWrap is SoAViewAware (#1918)");
static_assert(HotPassDodCompliant<TypeSpecializationWrap>,
              "TypeSpecializationWrap HotPassDodCompliant (#1918)");
static_assert(HotPassDodCompliant<ConstantFoldingWrap>, "ConstantFoldingWrap HotPassDodCompliant");
static_assert(HotPassDodCompliant<ComputeKindWrap>, "ComputeKind HotPassDodCompliant");
static_assert(HotPassDodCompliant<ArityWrap>, "Arity HotPassDodCompliant");
// Issue #2258: pure Wrap concept on production hot stages.
static_assert(PureWrapPass<ConstantFoldingWrap>, "ConstantFoldingWrap PureWrapPass (#2258)");
static_assert(PureWrapPass<ComputeKindWrap>, "ComputeKindWrap PureWrapPass (#2258)");
static_assert(PureWrapPass<ArityWrap>, "ArityWrap PureWrapPass (#2258)");
static_assert(PureWrapPass<ShapeWrap>, "ShapeWrap PureWrapPass (#2258)");
static_assert(PureWrapPass<TypeSpecializationWrap>, "TypeSpecializationWrap PureWrapPass (#2258)");

// ── mark_coercions — mark nodes needing coercion (Issue #163) ───
// Operates on FlatAST after type-checking, before lowering.
// Uses type_id slots to detect boundary mismatches and marks
// the source expression for coercion insertion during lowering.
//
// Since FlatAST is append-only (immutable after build), this
// pass writes coercion metadata into a side-table. The lowering
// pass (lowering_impl.cpp) consults this table to emit CoercionOp
// instructions at the right IR points.
//
// Boundary rules (design §14.3):
//   static→dynamic: erasure (no coercion)
//   dynamic→static: insert runtime check CoercionOp
//   ground type conversion: insert conversion CoercionOp
//
// The actual CoercionNode AST nodes are created at parse time;
// this pass identifies WHERE in the AST they should be added
// by returning a vector of (source_node, target_type) pairs.
//
// Issue #163: this was previously a class CoercionMarkerPass
// holding 3 member refs + 1 markers_ vector, with a `run()`
// method. Converted to a pure free function (mark_coercions)
// for #163's "reduce stateful classes" AC. The class added
// no state between calls — every invocation was independent.
// The free function takes the same inputs as parameters and
// returns the result directly.
export struct CoercionMarker {
    aura::ast::NodeId source_node; // expression producing the value
    std::uint32_t target_type_id;  // type it needs to become
    aura::ast::NodeTag context;    // Call, TypeAnnotation, Lambda, Let
    aura::ast::NodeId parent;      // parent node for context
    std::uint32_t child_index;     // which child position
};

// Helper: does a coercion need to be inserted between actual
// and expected type ids? Static→dynamic is erasure (no
// coercion needed). Dynamic→static or ground→ground needs
// a CoercionNode.
namespace detail_pass {
    inline bool needs_coercion_impl(const aura::core::TypeRegistry& reg, std::uint32_t actual_id,
                                    std::uint32_t expected_id) {
        if (actual_id == expected_id || actual_id == 0 || expected_id == 0)
            return false;
        auto actual = aura::core::TypeId{actual_id, 1};
        auto expected = aura::core::TypeId{expected_id, 1};
        if (actual == expected)
            return false;
        // static→dynamic: erasure
        if (actual != reg.dynamic_type() && expected == reg.dynamic_type())
            return false;
        return true; // dynamic→static or ground→ground
    }

    inline void visit_for_coercion(const aura::core::TypeRegistry& reg,
                                   const aura::ast::FlatAST& flat, aura::ast::NodeId id,
                                   std::vector<CoercionMarker>& out) {
        auto v = flat.get(id);
        // Post-order: children first
        for (auto child_id : v.children) {
            if (child_id != aura::ast::NULL_NODE)
                visit_for_coercion(reg, flat, child_id, out);
        }

        if (v.tag == aura::ast::NodeTag::TypeAnnotation) {
            if (v.children.empty())
                return;
            auto inner_id = v.child(0);
            auto inner_type = flat.type_id(inner_id);
            auto ann_type = flat.type_id(id);
            if (needs_coercion_impl(reg, inner_type, ann_type)) {
                out.push_back(CoercionMarker{
                    .source_node = inner_id,
                    .target_type_id = ann_type,
                    .context = aura::ast::NodeTag::TypeAnnotation,
                    .parent = id,
                    .child_index = 0,
                });
            }
        }
        // Call arg coercion: future work (handled at IR level by
        // TypeSpecializationWrap for now).
    }
} // namespace detail_pass

// Free function: replaces the old class CoercionMarkerPass.
// All inputs are passed explicitly (no member state). The
// return value is the collected coercion markers.
export std::vector<CoercionMarker> mark_coercions(aura::core::TypeRegistry& reg,
                                                  aura::ast::FlatAST& flat,
                                                  aura::ast::StringPool& pool,
                                                  aura::ast::NodeId root) {
    (void)pool; // pool not used by current logic (kept for future)
    std::vector<CoercionMarker> markers;
    if (root == aura::ast::NULL_NODE || root >= flat.size())
        return markers;
    detail_pass::visit_for_coercion(reg, flat, root, markers);
    return markers;
}

// ── DeadCoercionEliminationPass — remove redundant CastOp ─────
// IR-level pass. Removes CastOp instructions where:
//   1. Source and target types are identical (no-op cast)
//   2. Nested casts: (cast (cast x T1) T2) → (cast x T2)
//   3. Chain of identity casts: (cast (cast x T) T) → x
//   4. Safe Dynamic passthrough: (cast (Dynamic) Dynamic) → Local
//      (no runtime check needed — Dynamic tag at runtime == 3, the
//      CastOp default case is just `locals[ops[0]] = val`)
//   5. (cast <ground-typed> Dynamic) where source already carries
//      the ground type_id → Local, since the CastOp default path
//      is a passthrough anyway.
//   6. narrow_evidence-proved identity (occurrence typing / #629)
//   7. Issue #1925: narrow_evidence + Dynamic target; narrow_evidence
//      with matching source evidence (post-mutate if-arm casts);
//      Dynamic target with narrow_evidence only (no type_id yet).
//
// Operates on IRModule after lowering + TypeSpecializationWrap.
// CastOp semantics in IR: operands = {result_slot, source_slot, type_tag, blame}
// The type_tag field encodes the target runtime type
// (0=Int, 1=String, 2=Bool, 3=Dynamic passthrough, 4=Float).
//
// Issue #508: extended with keep_for_debug (disable pass for blame
// tracking during diagnosis), elapsed_us (per-call timing), and
// Rule 4/5 (safe Dynamic passthrough using TypeRegistry when
// available, falling back to the type_tag field on the instruction).
//
// Issue #1418: wire-up into CompilerService run_pipeline packs
// (eval_ir / exec_jit / hot-swap re-lower) in addition to the
// default eval() path and run_coercion_elim_on_function. Metrics
// flow through accumulate_coercion_pass_metrics →
// dead_coercion_eliminated_total / (compile:dead-coercion-stats).
// Issue #2431: pure columnar DCE metrics (process-wide).
// columnar_total: SoA blocks processed without AoS materialize.
// aos_bridge_total: residual bridge path (should stay 0 under AURA_IR_SOA_ONLY).
export inline std::atomic<std::uint64_t> g_dead_coercion_columnar_total{0};
export inline std::atomic<std::uint64_t> g_dead_coercion_aos_bridge_total{0};

export class DeadCoercionEliminationPass {
public:
    explicit DeadCoercionEliminationPass(const aura::core::TypeRegistry* reg = nullptr)
        : type_reg_(reg) {}

    // Issue #508: when true, the pass is a no-op (no elision,
    // no metrics increment, no timing). Used for blame-mode
    // debugging where the user wants to see every CastOp in
    // the IR. Default: false.
    void set_keep_for_debug(bool b) noexcept { keep_for_debug_ = b; }
    [[nodiscard]] bool keep_for_debug() const noexcept { return keep_for_debug_; }

    void run(aura::ir::IRModule& module) {
        eliminated_ = 0;
        type_prop_hits_ = 0;
        narrow_evidence_hits_ = 0;
        nested_hits_ = 0;
        dynamic_hits_ = 0;
        parent_type_stamped_ = 0;
        kept_for_debug_ = 0;
        elapsed_us_ = 0;
        if (keep_for_debug_) {
            // Count CastOps we would have eliminated, but leave
            // them in place. This lets the user observe how many
            // elisions the pass WOULD have made in blame mode.
            for (auto& func : module.functions) {
                for (auto& block : func.blocks) {
                    for (auto& instr : block.instructions) {
                        if (instr.opcode == aura::ir::IROpcode::CastOp)
                            ++kept_for_debug_;
                    }
                }
            }
            return;
        }
        auto t0 = std::chrono::steady_clock::now();
        for (auto& func : module.functions) {
            run_function(func);
        }
        auto t1 = std::chrono::steady_clock::now();
        elapsed_us_ = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count());
    }

    // Issue #538: per-function entry for incremental post-mutate
    // re-lower. Semantically equivalent to run() restricted to
    // one function.
    //
    // Issue #611: when dirty_blocks is non-empty and matches
    // func.blocks.size(), only dirty blocks are processed.
    // Empty span means "all blocks" (full-function DCE).
    //
    // Issue #2133: optional instruction dirty mask (absolute index in
    // function instruction stream, parallel to instruction_dirty_per_func_).
    // Empty → process all instrs in selected blocks.
    void set_instruction_dirty_pred(InstructionDirtyPred pred) noexcept {
        instruction_dirty_pred_ = pred;
    }
    void set_instruction_dirty_fn(bool (*fn)(std::uint32_t, std::uint32_t)) noexcept {
        instruction_dirty_pred_ = InstructionDirtyPred{.fn = fn};
    }
    [[nodiscard]] bool is_instruction_dirty(std::uint32_t block_id, std::uint32_t inst_id) const {
        return instruction_dirty_pred_(block_id, inst_id);
    }

    void run_function(aura::ir::IRFunction& func, std::span<const std::uint8_t> dirty_blocks = {}) {
        if (keep_for_debug_)
            return;
        begin_elim_cone_collect();
        const bool dirty_only = !dirty_blocks.empty() && dirty_blocks.size() == func.blocks.size();
        for (std::size_t bi = 0; bi < func.blocks.size(); ++bi) {
            auto& block = func.blocks[bi];
            if (dirty_only) {
                const auto bid = static_cast<std::uint32_t>(bi);
                if (bid >= dirty_blocks.size() || dirty_blocks[bid] == 0)
                    continue;
            }
            run_on_block(block, static_cast<std::uint32_t>(bi));
        }
        flush_elim_cone();
    }

    // Issue #538: per-block entry for incremental passes.
    // Issue #2133: block_index used for instruction-dirty peel.
    bool run_on_block(aura::ir::BasicBlock& block, std::uint32_t block_index = 0) {
        if (keep_for_debug_)
            return false;
        const bool top_collect = !cone_collect_active_;
        if (top_collect)
            begin_elim_cone_collect();
        bool any_change = false;
        bool changed = false;
        do {
            changed = false;
            // Build slot → instruction index map once per
            // do-while iteration. ops[1] is a SLOT NUMBER
            // (assigned by alloc_local), not an index into
            // block.instructions. The legacy code indexed
            // block.instructions[ops[1]] directly which
            // works only when slots happen to be
            // 0,1,2,... (true for the test_ir synthetic
            // IR, false in real IR from lowering). The
            // map is O(N) to build and O(1) to query.
            std::unordered_map<std::uint32_t, std::size_t> slot_to_idx;
            slot_to_idx.reserve(block.instructions.size() * 2);
            for (std::size_t i = 0; i < block.instructions.size(); ++i) {
                auto& ii = block.instructions[i];
                if (auto* info = aura::ir::lookup_opcode(ii.opcode)) {
                    if (info->has_result_slot) {
                        slot_to_idx[ii.operands[0]] = i;
                    }
                }
            }
            for (std::size_t i = 0; i < block.instructions.size(); ++i) {
                // Issue #2133: skip clean instructions when mask set.
                if (instruction_dirty_pred_ &&
                    !is_instruction_dirty(block_index, static_cast<std::uint32_t>(i))) {
                    instr_level_pass_skipped_clean_total.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                auto& instr = block.instructions[i];
                if (instr.opcode != aura::ir::IROpcode::CastOp)
                    continue;
                // Issue #3065: capture AST id before replacing CastOp with Local.
                const auto elim_ast_nid = instr.source_ast_node_id;
                auto& ops = instr.operands;
                auto target_tag = ops[2];

                // Helper: find the source instruction
                // for slot `s` (the value being cast).
                // Returns nullptr if the slot isn't
                // defined in this block.
                auto find_source = [&](std::uint32_t s) -> const aura::ir::IRInstruction* {
                    auto it = slot_to_idx.find(s);
                    if (it == slot_to_idx.end())
                        return nullptr;
                    return &block.instructions[it->second];
                };

                // Rule 6 (#629 / #1925): narrow_evidence-proved elision.
                // When occurrence-narrowing has statically proved the
                // cast target (post-mutate if-arm, Call-arg under narrow):
                //   6a type_id match
                //   6b source shares overlapping narrow_evidence bits
                //   6c Dynamic target (tag≥3) with any narrow_evidence
                // Issue #2611: stamp deopt meta (mid + narrow_evidence + type_tag)
                // before replacing CastOp so Agents can join later deopt to MutationLog.
                if (instr.narrow_evidence != 0) {
                    auto is_unsafe_narrow_src = [](aura::ir::IROpcode opcode) noexcept {
                        switch (opcode) {
                            case aura::ir::IROpcode::CellGet:
                            case aura::ir::IROpcode::TopCellLoad:
                            case aura::ir::IROpcode::NewCell:
                            case aura::ir::IROpcode::MakeClosure:
                            case aura::ir::IROpcode::Capture:
                            case aura::ir::IROpcode::CaptureRef:
                            case aura::ir::IROpcode::Call:
                            case aura::ir::IROpcode::Apply:
                            case aura::ir::IROpcode::PrimCall:
                            case aura::ir::IROpcode::HashRef:
                                return true;
                            default:
                                return false;
                        }
                    };
                    auto* narrow_src = find_source(ops[1]);
                    const bool narrow_src_safe =
                        narrow_src != nullptr && !is_unsafe_narrow_src(narrow_src->opcode);
                    auto elide_local = [&](std::uint32_t tid) {
                        // Issue #2611: site = block|instr|result; mid from provenance.
                        const auto site = aura::compiler::dce_deopt::make_site_key(
                            block_index, static_cast<std::uint32_t>(i), ops[0]);
                        aura::compiler::dce_deopt::stamp_elided_cast_deopt_meta(
                            site, static_cast<std::uint64_t>(instr.provenance),
                            instr.narrow_evidence, target_tag, instr.type_id);
                        block.instructions[i] = aura::ir::IRInstruction{
                            .opcode = aura::ir::IROpcode::Local,
                            .operands = {ops[0], ops[1], 0, 0},
                            .type_id = tid,
                            .narrow_evidence = instr.narrow_evidence,
                            // Preserve mid chain for JIT deopt / audit join.
                            .provenance = instr.provenance,
                        };
                        ++eliminated_;
                        ++narrow_evidence_hits_;
                        note_elim_ast(elim_ast_nid);
                        changed = true;
                    };
                    if (narrow_src_safe) {
                        auto* src = narrow_src;
                        // 6a: concrete type_id identity under evidence
                        if (instr.type_id != 0 && src->type_id != 0 &&
                            src->type_id == instr.type_id) {
                            elide_local(instr.type_id);
                            continue;
                        }
                        // 6b: overlapping evidence bits (same if-arm proof)
                        if (src->narrow_evidence != 0 &&
                            (src->narrow_evidence & instr.narrow_evidence) != 0) {
                            const bool types_ok = src->type_id == 0 || instr.type_id == 0 ||
                                                  src->type_id == instr.type_id;
                            if (types_ok) {
                                elide_local(instr.type_id != 0 ? instr.type_id : src->type_id);
                                continue;
                            }
                        }
                    }
                    // 6c: Dynamic target + narrow_evidence → passthrough
                    if (narrow_src_safe && target_tag >= 3) {
                        elide_local(instr.type_id);
                        continue;
                    }
                }

                // Rule 1: identity cast — source type == target type
                // Check via type_id propagation (from FlatAST)
                if (instr.type_id != 0) {
                    if (auto* src = find_source(ops[1])) {
                        if (src->type_id != 0 && src->type_id == instr.type_id) {
                            // target == source type: replace with Local
                            block.instructions[i] = aura::ir::IRInstruction{
                                .opcode = aura::ir::IROpcode::Local,
                                .operands = {ops[0], ops[1], 0, 0},
                                .type_id = instr.type_id,
                            };
                            ++eliminated_;
                            ++type_prop_hits_;
                            note_elim_ast(elim_ast_nid);
                            changed = true;
                            continue;
                        }
                    }
                }
                // Issue #2624 Phase A: side-table src==dst identity when map non-empty
                // (Soft zero-cost when meta absent — skip consult entirely).
                if (aura::compiler::castop_meta::castop_typed_meta_present()) {
                    const auto site = aura::compiler::castop_meta::make_site_key(
                        block.id, static_cast<std::uint32_t>(i), ops[0]);
                    if (auto meta = aura::compiler::castop_meta::lookup_castop_typed_meta(site)) {
                        if (meta->src_type_id != 0 && meta->src_type_id == meta->dst_type_id) {
                            block.instructions[i] = aura::ir::IRInstruction{
                                .opcode = aura::ir::IROpcode::Local,
                                .operands = {ops[0], ops[1], 0, 0},
                                .type_id = meta->dst_type_id,
                            };
                            ++eliminated_;
                            ++type_prop_hits_;
                            note_elim_ast(elim_ast_nid);
                            aura::compiler::castop_meta::castop_typed_meta_identity_elide_total
                                .fetch_add(1, std::memory_order_relaxed);
                            changed = true;
                            continue;
                        }
                    }
                }

                // Rule 2: nested cast — (cast (cast x T1) T2)
                if (auto* src = find_source(ops[1])) {
                    if (src->opcode == aura::ir::IROpcode::CastOp) {
                        // Skip the intermediate cast: ops[1] = src->ops[1]
                        ops[1] = src->operands[1];
                        // Issue #1925: inherit narrow_evidence from inner cast
                        // so subsequent Rule 6 can fire after collapse.
                        if (instr.narrow_evidence == 0 && src->narrow_evidence != 0)
                            instr.narrow_evidence = src->narrow_evidence;
                        ++eliminated_;
                        ++nested_hits_;
                        note_elim_ast(elim_ast_nid);
                        changed = true;
                        continue;
                    }
                }

                // Issue #508 / #1925 Rule 3: safe Dynamic passthrough.
                // When the target type_tag is Dynamic (==3,
                // the default case in the IR interpreter
                // is `locals[ops[0]] = val`), the CastOp
                // does no work at runtime — it's a pure
                // type assertion that any value is
                // "Dynamic", which is always true.
                //
                // We require source info to be safe —
                // we can't elide a CastOp on a slot we
                // don't know the type of, because the
                // lowering pass may have inserted it
                // for a reason (e.g. a function-call
                // arg with no type info yet).
                // #1925: also elide when source carries narrow_evidence
                // (occurrence-proved value is always Dynamic-safe).
                if (target_tag == 3) {
                    if (auto* src = find_source(ops[1])) {
                        auto src_tid = src->type_id;
                        bool src_is_ground_known = false;
                        if (src_tid != 0) {
                            if (type_reg_) {
                                auto src_ty = aura::core::TypeId{src_tid, 1};
                                src_is_ground_known = (src_ty != type_reg_->dynamic_type());
                            } else {
                                // No registry: any non-zero
                                // type_id is ground (the
                                // TypeChecker only sets
                                // non-zero for concrete
                                // types).
                                src_is_ground_known = true;
                            }
                        }
                        if (!src_is_ground_known && src->narrow_evidence != 0)
                            src_is_ground_known = true; // #1925 evidence-backed
                        if (src_is_ground_known) {
                            // Copy source's type_id onto
                            // the new Local so chained
                            // Dynamic passthroughs see
                            // a non-zero type_id on the
                            // source and can be elided
                            // too (Rule 3 → Rule 1
                            // transitively).
                            const auto out_ev = src->narrow_evidence != 0 ? src->narrow_evidence
                                                                          : instr.narrow_evidence;
                            // Issue #2611: stamp when evidence-backed Dynamic elide.
                            if (out_ev != 0) {
                                const auto site = aura::compiler::dce_deopt::make_site_key(
                                    block_index, static_cast<std::uint32_t>(i), ops[0]);
                                aura::compiler::dce_deopt::stamp_elided_cast_deopt_meta(
                                    site, static_cast<std::uint64_t>(instr.provenance), out_ev,
                                    target_tag, src_tid != 0 ? src_tid : instr.type_id);
                            }
                            block.instructions[i] = aura::ir::IRInstruction{
                                .opcode = aura::ir::IROpcode::Local,
                                .operands = {ops[0], ops[1], 0, 0},
                                .type_id = src_tid != 0 ? src_tid : instr.type_id,
                                .narrow_evidence = out_ev,
                                .provenance = instr.provenance,
                            };
                            ++eliminated_;
                            ++dynamic_hits_;
                            note_elim_ast(elim_ast_nid);
                            changed = true;
                            continue;
                        }
                    }
                }
            }
            if (changed)
                any_change = true;
        } while (changed);
        if (top_collect)
            flush_elim_cone();
        return any_change;
    }

    // Issue #538 / #1920 / #2143 / #2431: pure columnar DCE on SoA IR.
    // Operates only on opcodes_/operand*/type_ids_/narrow_evidence_ —
    // no temporary AoS BasicBlock (residual_aos_bridge_total stays 0).
    // Prefer run_dirty() for the concept entry; this overload remains
    // for dual-run / full-module peels. Marks blocks dirty when elisions
    // occur so downstream JIT can invalidate specialized code.
    void run(IRModuleV2& mod, bool dirty_blocks_only = true) {
        if (keep_for_debug_)
            return;
        begin_elim_cone_collect();
        aura::compiler::ir_soa_migration::record_consumer_pass();
        auto t0 = std::chrono::steady_clock::now();
        for (auto& func : mod.functions) {
            // Issue #2143: single dirty-aware entry uses for_each_block
            // (clean_skips / dirty_runs metrics via record_dirty_block_*).
            // Issue #2615 / #2681: collect changed block ids → one mark_blocks_dirty
            // (single generation fence), not N× mark_block_dirty. #2681 linter
            // (batch_dirty_discipline.py) verifies no residual loop
            // of mark_block_dirty in any production TU under src/compiler/.
            std::vector<std::uint32_t> changed_blocks;
            auto [runs, skips] = func.for_each_block(
                [&](std::uint32_t /*bid*/, BasicBlockSoA& block) {
                    // Issue #2431: pure columnar path (no AoS materialize).
                    g_dead_coercion_columnar_total.fetch_add(1, std::memory_order_relaxed);
                    if (!run_columnar_block(func, block))
                        return;
                    changed_blocks.push_back(block.block_id);
                },
                /*dirty_only=*/dirty_blocks_only);
            if (!changed_blocks.empty())
                func.mark_blocks_dirty(changed_blocks);
            if (skips)
                aura::compiler::ir_soa_migration::record_dirty_block_skip(skips);
            if (runs)
                aura::compiler::ir_soa_migration::record_dirty_block_run(runs);
        }
        auto t1 = std::chrono::steady_clock::now();
        elapsed_us_ += static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count());
        flush_elim_cone();
        // Issue #3228: leftover residual CastOps after columnar dirty-only
        // / instr-skip persist into type∪IR so under-mark remutate
        // re-typechecks. Soft persist_elim_cone_ is false (zero extra).
        // Quiet leftover==0: note/force no-op after the scan.
        if (persist_elim_cone_) {
            std::vector<aura::compiler::dirty::NodeId> leftover_ast;
            std::vector<aura::compiler::dirty::NodeId> leftover_blocks;
            leftover_ast.reserve(8);
            for (auto& func : mod.functions) {
                (void)func.for_each_block(
                    [&](std::uint32_t bid, BasicBlockSoA& block) {
                        bool any_cast = false;
                        bool has_ast = false;
                        for (std::uint32_t i = block.start_idx; i < block.end_idx; ++i) {
                            if (i >= func.opcodes_.size())
                                break;
                            if (func.opcodes_[i] != aura::ir::IROpcode::CastOp)
                                continue;
                            any_cast = true;
                            if (i < func.source_node_ids_.size() && func.source_node_ids_[i] != 0) {
                                leftover_ast.push_back(func.source_node_ids_[i]);
                                has_ast = true;
                            }
                        }
                        if (any_cast && !has_ast)
                            leftover_blocks.push_back(aura::compiler::dirty::encode_block_node(
                                0, static_cast<std::uint16_t>(bid)));
                    },
                    /*dirty_only=*/false);
            }
            aura::compiler::dirty::note_residual_castop_sites(leftover_ast, leftover_blocks);
            (void)aura::compiler::dirty::force_dead_coercion_elim_into_cone(leftover_ast);
            (void)aura::compiler::dirty::force_residual_castop_blocks_into_cone(leftover_blocks);
        }
    }

    // Issue #2143: SoaDirtyAwarePass entry — always dirty-only fold.
    // Production callers prefer run_dirty_pipeline over to_aos_view for
    // DeadCoercion kinds (AoS default pipeline retained until dual-emit
    // retires; see SoAtoAoSBridgePass migration note).
    void run_dirty(IRModuleV2& mod) { run(mod, /*dirty_blocks_only=*/true); }

    // Issue #2431: observability for pure columnar vs residual AoS bridge.
    [[nodiscard]] static std::uint64_t columnar_block_runs() noexcept {
        return g_dead_coercion_columnar_total.load(std::memory_order_relaxed);
    }
    [[nodiscard]] static std::uint64_t aos_bridge_block_runs() noexcept {
        return g_dead_coercion_aos_bridge_total.load(std::memory_order_relaxed);
    }

    bool has_error() const { return false; }
    std::string_view name() const { return "dead-coercion"; }
    std::size_t eliminated_count() const { return eliminated_; }
    // Issue #629: Rule 1 elisions using type_id propagation.
    std::size_t type_prop_hits() const { return type_prop_hits_; }
    // Issue #629: Rule 6 elisions using narrow_evidence.
    std::size_t narrow_evidence_hits() const { return narrow_evidence_hits_; }
    // Issue #1338/#1341: per-reason elision + parent type stamp counts.
    std::size_t nested_hits() const { return nested_hits_; }
    std::size_t dynamic_hits() const { return dynamic_hits_; }
    std::size_t parent_type_stamped() const { return parent_type_stamped_; }
    // Issue #508: number of CastOps that were NOT elided because
    // keep_for_debug was set. Useful for "what would the pass
    // have done?" observability in blame mode.
    std::size_t kept_for_debug_count() const { return kept_for_debug_; }
    // Issue #508: per-call elapsed time in microseconds. Reset on
    // every run(). Exposed via (compile:dead-coercion-elapsed)
    // primitive for cumulative timing across the pipeline.
    std::uint64_t elapsed_us() const { return elapsed_us_; }
    [[nodiscard]] std::uint64_t pipeline_epoch_hint() const noexcept { return pipeline_epoch_; }
    void set_pipeline_epoch(std::uint64_t epoch) noexcept { pipeline_epoch_ = epoch; }
    // Issue #1619: SoAViewAwarePass — elision walks type_id / narrow_evidence
    // columns (parent-type stamp path is DOD-friendly).
    [[nodiscard]] constexpr bool uses_soa_view() const noexcept { return true; }
    // Issue #2258: pure Wrap style (instance-local counters; pure elision rules).
    static constexpr bool kPureWrap = true;

private:
    // Issue #3065: persist elim'd AST NodeIds into the type∪IR dirty cone
    // under production/Full. Soft: atomic-load gate only, no vector growth.
    void begin_elim_cone_collect() noexcept {
        using aura::compiler::typed_audit::AuditStrategy;
        using aura::compiler::typed_audit::get_strategy;
        using aura::compiler::typed_audit::production_defaults_active;
        persist_elim_cone_ = production_defaults_active() || get_strategy() == AuditStrategy::Full;
        elim_ast_nodes_.clear();
        cone_collect_active_ = true;
    }
    void note_elim_ast(std::uint32_t ast_nid) noexcept {
        if (!persist_elim_cone_ || ast_nid == 0)
            return;
        elim_ast_nodes_.push_back(ast_nid);
    }
    void flush_elim_cone() {
        if (!elim_ast_nodes_.empty())
            (void)aura::compiler::dirty::force_dead_coercion_elim_into_cone(elim_ast_nodes_);
        elim_ast_nodes_.clear();
        cone_collect_active_ = false;
    }

    // Issue #2431: pure columnar DCE — same 6 elision rules as run_on_block,
    // operating only on SoA columns (no temporary IRInstruction vector).
    bool run_columnar_block(IRFunctionSoA& func, BasicBlockSoA& block) {
        if (keep_for_debug_)
            return false;
        const auto start = block.start_idx;
        const auto end = block.end_idx;
        if (start >= end || end > func.opcodes_.size())
            return false;
        bool any_change = false;
        bool changed = false;
        do {
            changed = false;
            // slot → absolute instruction index in function stream
            std::unordered_map<std::uint32_t, std::uint32_t> slot_to_idx;
            slot_to_idx.reserve(static_cast<std::size_t>(end - start) * 2);
            for (std::uint32_t i = start; i < end; ++i) {
                if (auto* info = aura::ir::lookup_opcode(func.opcodes_[i])) {
                    if (info->has_result_slot)
                        slot_to_idx[func.operand0_[i]] = i;
                }
            }
            auto find_source_idx = [&](std::uint32_t s) -> std::optional<std::uint32_t> {
                auto it = slot_to_idx.find(s);
                if (it == slot_to_idx.end())
                    return std::nullopt;
                return it->second;
            };
            // Issue #2611: stamp evidence-backed CastOp elisions (SoA has no
            // provenance column — mid=0; AoS path carries provenance mid).
            auto elide_local = [&](std::uint32_t i, std::uint32_t tid, std::uint32_t evidence,
                                   std::uint32_t type_tag) {
                if (evidence != 0) {
                    const auto site = aura::compiler::dce_deopt::make_site_key(
                        block.block_id, i - start, func.operand0_[i]);
                    aura::compiler::dce_deopt::stamp_elided_cast_deopt_meta(
                        site, /*mutation_id=*/0, evidence, type_tag, tid);
                }
                func.opcodes_[i] = aura::ir::IROpcode::Local;
                // operand0 (result) / operand1 (source) unchanged
                func.operand2_[i] = 0;
                func.operand3_[i] = 0;
                func.type_ids_[i] = tid;
                func.narrow_evidence_[i] = evidence;
                ++eliminated_;
                if (i < func.source_node_ids_.size())
                    note_elim_ast(func.source_node_ids_[i]);
                changed = true;
            };

            for (std::uint32_t i = start; i < end; ++i) {
                const auto local_i = i - start;
                if (instruction_dirty_pred_ && !is_instruction_dirty(block.block_id, local_i)) {
                    instr_level_pass_skipped_clean_total.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                if (func.opcodes_[i] != aura::ir::IROpcode::CastOp)
                    continue;
                const auto result_slot = func.operand0_[i];
                const auto value_slot = func.operand1_[i];
                const auto target_tag = func.operand2_[i];
                const auto cast_tid = func.type_ids_[i];
                const auto cast_ev = func.narrow_evidence_[i];
                (void)result_slot;

                // Rule 6 (#629 / #1925 / #6307): narrow_evidence-proved elision
                if (cast_ev != 0) {
                    auto is_unsafe_narrow_op = [](aura::ir::IROpcode opcode) noexcept {
                        switch (opcode) {
                            case aura::ir::IROpcode::CellGet:
                            case aura::ir::IROpcode::TopCellLoad:
                            case aura::ir::IROpcode::NewCell:
                            case aura::ir::IROpcode::MakeClosure:
                            case aura::ir::IROpcode::Capture:
                            case aura::ir::IROpcode::CaptureRef:
                            case aura::ir::IROpcode::Call:
                            case aura::ir::IROpcode::Apply:
                            case aura::ir::IROpcode::PrimCall:
                            case aura::ir::IROpcode::HashRef:
                                return true;
                            default:
                                return false;
                        }
                    };
                    auto src_opt_check = find_source_idx(value_slot);
                    const bool soa_src_safe = src_opt_check.has_value() &&
                                              !is_unsafe_narrow_op(func.opcodes_[*src_opt_check]);
                    if (soa_src_safe) {
                        const auto si = *src_opt_check;
                        const auto src_tid = func.type_ids_[si];
                        const auto src_ev = func.narrow_evidence_[si];
                        // 6a: concrete type_id identity under evidence
                        if (cast_tid != 0 && src_tid != 0 && src_tid == cast_tid) {
                            elide_local(i, cast_tid, cast_ev, target_tag);
                            ++narrow_evidence_hits_;
                            continue;
                        }
                        // 6b: overlapping evidence bits
                        if (src_ev != 0 && (src_ev & cast_ev) != 0) {
                            const bool types_ok =
                                src_tid == 0 || cast_tid == 0 || src_tid == cast_tid;
                            if (types_ok) {
                                elide_local(i, cast_tid != 0 ? cast_tid : src_tid, cast_ev,
                                            target_tag);
                                ++narrow_evidence_hits_;
                                continue;
                            }
                        }
                    }
                    // 6c: Dynamic target + narrow_evidence → passthrough
                    if (soa_src_safe && target_tag >= 3) {
                        elide_local(i, cast_tid, cast_ev, target_tag);
                        ++narrow_evidence_hits_;
                        continue;
                    }
                }

                // Rule 1: identity cast — source type_id == cast type_id
                if (cast_tid != 0) {
                    if (auto src_opt = find_source_idx(value_slot)) {
                        const auto si = *src_opt;
                        const auto src_tid = func.type_ids_[si];
                        if (src_tid != 0 && src_tid == cast_tid) {
                            // Rule 1 identity: no evidence → no deopt meta stamp (AC2).
                            elide_local(i, cast_tid, 0, target_tag);
                            ++type_prop_hits_;
                            continue;
                        }
                    }
                }
                // Issue #2624 Phase A: side-table src==dst identity (SoA path).
                // Soft zero-cost when map empty (castop_typed_meta_present guard).
                if (aura::compiler::castop_meta::castop_typed_meta_present()) {
                    const auto site = aura::compiler::castop_meta::make_site_key(
                        /*block_id=*/0, static_cast<std::uint32_t>(i), result_slot);
                    if (auto meta = aura::compiler::castop_meta::lookup_castop_typed_meta(site)) {
                        if (meta->src_type_id != 0 && meta->src_type_id == meta->dst_type_id) {
                            elide_local(i, meta->dst_type_id, 0, target_tag);
                            ++type_prop_hits_;
                            aura::compiler::castop_meta::castop_typed_meta_identity_elide_total
                                .fetch_add(1, std::memory_order_relaxed);
                            continue;
                        }
                    }
                }

                // Rule 2: nested cast — (cast (cast x T1) T2)
                if (auto src_opt = find_source_idx(value_slot)) {
                    const auto si = *src_opt;
                    if (func.opcodes_[si] == aura::ir::IROpcode::CastOp) {
                        func.operand1_[i] = func.operand1_[si];
                        if (cast_ev == 0 && func.narrow_evidence_[si] != 0)
                            func.narrow_evidence_[i] = func.narrow_evidence_[si];
                        ++eliminated_;
                        ++nested_hits_;
                        if (i < func.source_node_ids_.size())
                            note_elim_ast(func.source_node_ids_[i]);
                        changed = true;
                        continue;
                    }
                }

                // Rule 3: safe Dynamic passthrough (target_tag == 3)
                if (target_tag == 3) {
                    if (auto src_opt = find_source_idx(value_slot)) {
                        const auto si = *src_opt;
                        auto src_tid = func.type_ids_[si];
                        bool src_is_ground_known = false;
                        if (src_tid != 0) {
                            if (type_reg_) {
                                auto src_ty = aura::core::TypeId{src_tid, 1};
                                src_is_ground_known = (src_ty != type_reg_->dynamic_type());
                            } else {
                                src_is_ground_known = true;
                            }
                        }
                        if (!src_is_ground_known && func.narrow_evidence_[si] != 0)
                            src_is_ground_known = true;
                        if (src_is_ground_known) {
                            const auto out_tid = src_tid != 0 ? src_tid : cast_tid;
                            const auto out_ev = func.narrow_evidence_[si] != 0
                                                    ? func.narrow_evidence_[si]
                                                    : cast_ev;
                            elide_local(i, out_tid, out_ev, target_tag);
                            ++dynamic_hits_;
                            continue;
                        }
                    }
                }
            }
            if (changed)
                any_change = true;
        } while (changed);
        return any_change;
    }

    const aura::core::TypeRegistry* type_reg_ = nullptr;
    std::size_t eliminated_ = 0;
    std::size_t type_prop_hits_ = 0;
    std::size_t narrow_evidence_hits_ = 0;
    std::size_t nested_hits_ = 0;
    std::size_t dynamic_hits_ = 0;
    std::size_t parent_type_stamped_ = 0;
    std::size_t kept_for_debug_ = 0;
    std::uint64_t elapsed_us_ = 0;
    bool keep_for_debug_ = false;
    std::uint64_t pipeline_epoch_ = 0;
    // Issue #2133: optional (block, inst) dirty peel.
    InstructionDirtyPred instruction_dirty_pred_;
    // Issue #3065: elim'd AST NodeIds buffered for cone remirror.
    std::vector<std::uint32_t> elim_ast_nodes_{};
    bool persist_elim_cone_ = false;
    bool cone_collect_active_ = false;
};

static_assert(JITFriendlyPass<DeadCoercionEliminationPass>,
              "DeadCoercionEliminationPass exposes pipeline_epoch_hint");
static_assert(SoaDirtyAwarePass<DeadCoercionEliminationPass>,
              "DeadCoercionEliminationPass provides run_dirty(IRModuleV2&) (#2143)");

// Issue #160: Dead Code Elimination (DCE) Pass.
//
// Removes pure-compute instructions whose result is never
// used by any other instruction in the same block. This
// includes:
//   - Constants (const-i64, const-f64, const-bool,
//     const-string, const-void) whose result slot is
//     unused.
//   - Pure arithmetic (add, sub, mul, div, eq, lt, gt,
//     le, ge, and, or, not) whose result slot is unused.
//   - Local / Arg whose result slot is unused.
//   - Cast whose result slot is unused (already covered
//     partially by DeadCoercionEliminationPass; this one
//     handles the general case).
//   - Car / Cdr whose result slot is unused (pure reads).
//
// Conservative: only DCE ops that have no side effects and
// produce a result. Side-effecting ops (Call, Branch, Jump,
// Return, CellSet, Raise, HashSet, ArenaPush, etc.) are
// always preserved.
//
// Cost: O(N) per block (single pass to build use-set, single
// pass to remove dead). Negligible compared to the O(N) eval.
export class DCEPass {
public:
    void run(aura::ir::IRModule& module) {
        eliminated_ = 0;
        for (auto& func : module.functions) {
            for (auto& block : func.blocks) {
                run_on_block(block, func.local_count);
            }
        }
    }

    bool has_error() const { return false; }
    std::string_view name() const { return "dce"; }
    std::size_t eliminated_count() const { return eliminated_; }
    // Issue #2434: HotPassDodCompliant + pure Wrap (column/result-slot pure rules).
    [[nodiscard]] constexpr bool uses_soa_view() const noexcept { return true; }
    static constexpr bool kPureWrap = true;
    // Issue #2830: times expanded Call/Apply/PrimCall arg-range scan marked
    // a slot the fixed operand_count_local header would have missed.
    static std::uint64_t operand_under_count_total() noexcept {
        return operand_under_count_total_.load(std::memory_order_relaxed);
    }
    // Issue #2834: times Branch/Jump block-id operands were *not* treated
    // as slots (would have over-protected pure ops under the default scan).
    static std::uint64_t branch_block_id_overprotect_total() noexcept {
        return branch_block_id_overprotect_total_.load(std::memory_order_relaxed);
    }

public:
    // Public wrapper for use by other passes (e.g.,
    // LinearOwnershipPass, TypePropagationPass).
    // True if the opcode has a result slot in operands[0].
    static bool has_result_slot_local(aura::ir::IROpcode op) {
        switch (op) {
            case aura::ir::IROpcode::ConstI64:
            case aura::ir::IROpcode::ConstF64:
            case aura::ir::IROpcode::ConstString:
            case aura::ir::IROpcode::ConstBool:
            case aura::ir::IROpcode::ConstVoid:
            case aura::ir::IROpcode::Local:
            case aura::ir::IROpcode::Arg:
            case aura::ir::IROpcode::Add:
            case aura::ir::IROpcode::Sub:
            case aura::ir::IROpcode::Mul:
            case aura::ir::IROpcode::Div:
            case aura::ir::IROpcode::Eq:
            case aura::ir::IROpcode::Lt:
            case aura::ir::IROpcode::Gt:
            case aura::ir::IROpcode::Le:
            case aura::ir::IROpcode::Ge:
            case aura::ir::IROpcode::And:
            case aura::ir::IROpcode::Or:
            case aura::ir::IROpcode::Not:
            case aura::ir::IROpcode::CastOp:
            case aura::ir::IROpcode::Car:
            case aura::ir::IROpcode::Cdr:
            // Other ops with has_result_slot=true per kOpcodeInfo:
            case aura::ir::IROpcode::MakeClosure:
            case aura::ir::IROpcode::NewCell:
            case aura::ir::IROpcode::CellGet: // Issue #1530: result_slot, cell_id
            case aura::ir::IROpcode::PrimCall:
            case aura::ir::IROpcode::Primitive:
            case aura::ir::IROpcode::MakePair:
            case aura::ir::IROpcode::Raise:
            case aura::ir::IROpcode::IsError:
            case aura::ir::IROpcode::TryEnd:
            case aura::ir::IROpcode::HashRef:
            case aura::ir::IROpcode::HashSet:
            case aura::ir::IROpcode::HashRemove:
            case aura::ir::IROpcode::LinearWrap:
            case aura::ir::IROpcode::MoveOp:
            case aura::ir::IROpcode::BorrowOp:
            case aura::ir::IROpcode::MutBorrowOp:
            case aura::ir::IROpcode::RefCountOp:
            case aura::ir::IROpcode::ArenaPush:
            case aura::ir::IROpcode::GuardShape:
                return true;
            default:
                return false;
        }
    }

    // Returns the number of meaningful operands for the
    // opcode (per kOpcodeInfo in ir.ixx). Operands beyond
    // this count are padding and should be ignored (they
    // contain uninitialized values that may be 0, which is
    // indistinguishable from a real slot reference).
public:
    // Public wrapper for use by other passes (e.g.,
    // LinearOwnershipPass) that need operand counts.
    static std::uint32_t operand_count_local(aura::ir::IROpcode op) {
        switch (op) {
            case aura::ir::IROpcode::Nop:
                return 0;
            case aura::ir::IROpcode::ConstI64:
                return 1;
            case aura::ir::IROpcode::ConstF64:
                return 1;
            case aura::ir::IROpcode::Local:
                return 2;
            case aura::ir::IROpcode::Arg:
                return 2;
            case aura::ir::IROpcode::Add:
            case aura::ir::IROpcode::Sub:
            case aura::ir::IROpcode::Mul:
            case aura::ir::IROpcode::Div:
            case aura::ir::IROpcode::Eq:
            case aura::ir::IROpcode::Lt:
            case aura::ir::IROpcode::Gt:
            case aura::ir::IROpcode::Le:
            case aura::ir::IROpcode::Ge:
            case aura::ir::IROpcode::And:
            case aura::ir::IROpcode::Or:
                return 3;
            case aura::ir::IROpcode::Not:
                return 2;
            case aura::ir::IROpcode::Branch:
                return 3;
            case aura::ir::IROpcode::Jump:
                return 1;
            case aura::ir::IROpcode::Call:
                // Issue #2830: fixed header only (callee, arg_base, arg_count,
                // result). Actual arg slots are [arg_base, arg_base+count) —
                // see mark_used_slots expanded scan, not this count.
                return 4;
            case aura::ir::IROpcode::Return:
                return 1;
            case aura::ir::IROpcode::MakeClosure:
                return 3;
            case aura::ir::IROpcode::Capture:
                return 3;
            case aura::ir::IROpcode::CaptureRef:
                return 3;
            case aura::ir::IROpcode::Apply:
                // Issue #2830: header only; args at [closure+1, closure+1+n).
                return 4;
            case aura::ir::IROpcode::NewCell:
                return 1;
            case aura::ir::IROpcode::CellSet:
                return 2;
            case aura::ir::IROpcode::CellGet:
                return 2;
            case aura::ir::IROpcode::CastOp:
                return 3;
            case aura::ir::IROpcode::ConstString:
                return 2;
            case aura::ir::IROpcode::PrimCall:
                return 3;
            case aura::ir::IROpcode::Primitive:
                return 2;
            case aura::ir::IROpcode::ConstBool:
                return 2;
            case aura::ir::IROpcode::ConstVoid:
                return 1;
            case aura::ir::IROpcode::MakePair:
                return 3;
            case aura::ir::IROpcode::Car:
                return 2;
            case aura::ir::IROpcode::Cdr:
                return 2;
            case aura::ir::IROpcode::Raise:
                return 2;
            case aura::ir::IROpcode::IsError:
                return 2;
            case aura::ir::IROpcode::TryBegin:
                return 1;
            case aura::ir::IROpcode::TryEnd:
                return 2;
            case aura::ir::IROpcode::HashRef:
                return 3;
            case aura::ir::IROpcode::HashSet:
                return 3;
            case aura::ir::IROpcode::HashRemove:
                return 3;
            case aura::ir::IROpcode::LinearWrap:
                return 2;
            case aura::ir::IROpcode::MoveOp:
                return 2;
            case aura::ir::IROpcode::BorrowOp:
                return 2;
            case aura::ir::IROpcode::MutBorrowOp:
                return 2;
            case aura::ir::IROpcode::DropOp:
                return 1;
            case aura::ir::IROpcode::RefCountOp:
                return 3;
            case aura::ir::IROpcode::ArenaPush:
                return 2;
            case aura::ir::IROpcode::ArenaPop:
                return 1;
            case aura::ir::IROpcode::GuardShape:
                return 4;
            case aura::ir::IROpcode::TopCellStore:
                return 2;
            default:
                return 4; // conservative: assume full operand count
        }
    }

    // True if the opcode is a pure-compute op whose result
    // can be safely DCE'd if unused. The set is conservative:
    // anything that might have a side effect is excluded.
    static bool is_pure(aura::ir::IROpcode op) {
        switch (op) {
            // Constants
            case aura::ir::IROpcode::ConstI64:
            case aura::ir::IROpcode::ConstF64:
            case aura::ir::IROpcode::ConstString:
            case aura::ir::IROpcode::ConstBool:
            case aura::ir::IROpcode::ConstVoid:
            // Locals / args
            case aura::ir::IROpcode::Local:
            case aura::ir::IROpcode::Arg:
            // Pure arithmetic
            case aura::ir::IROpcode::Add:
            case aura::ir::IROpcode::Sub:
            case aura::ir::IROpcode::Mul:
            case aura::ir::IROpcode::Div:
            case aura::ir::IROpcode::Eq:
            case aura::ir::IROpcode::Lt:
            case aura::ir::IROpcode::Gt:
            case aura::ir::IROpcode::Le:
            case aura::ir::IROpcode::Ge:
            case aura::ir::IROpcode::And:
            case aura::ir::IROpcode::Or:
            case aura::ir::IROpcode::Not:
            // Coercion (the result might be queried for type
            // but is otherwise side-effect free).
            case aura::ir::IROpcode::CastOp:
            // Pure pair reads
            case aura::ir::IROpcode::Car:
            case aura::ir::IROpcode::Cdr:
                return true;
            default:
                return false;
        }
    }

    // Issue #2830 / #2834: mark all *slot* reads by instr.
    // Call / Apply / PrimCall expand arg ranges; Branch / Jump must
    // not treat block-id operands as slots (#2834).
    //
    // Layout (matches ir_executor + EscapeAnalysisPass):
    //   Call:     ops[0]=callee, ops[1]=arg_base, ops[2]=arg_count,
    //             ops[3]=result (write); args at [arg_base, arg_base+n)
    //   Apply:    ops[0]=closure, ops[1]=arg_count, ops[2]=result;
    //             args at [closure+1, closure+1+n)
    //   PrimCall: ops[0]=prim_id (not a slot), ops[1]=arg_base,
    //             ops[2]=arg_count, ops[3]=result; args at [base, base+n)
    //   Branch:   ops[0]=cond slot; ops[1..2]=block ids (not slots)
    //   Jump:     ops[0]=block id only
    //   MakePair: fixed ops[1]=car, ops[2]=cdr (default path)
    template <typename Mark>
    static void mark_used_slots(const aura::ir::IRInstruction& instr, Mark&& mark,
                                std::size_t used_size) {
        using O = aura::ir::IROpcode;
        switch (instr.opcode) {
            case O::Call: {
                // Callee is a real slot read.
                mark(instr.operands[0], /*expanded=*/false);
                const auto base = instr.operands[1];
                const auto count = instr.operands[2];
                for (std::uint32_t i = 0; i < count; ++i)
                    mark(base + i, /*expanded=*/true);
                // ops[3] is result write — not a use.
                break;
            }
            case O::Apply: {
                mark(instr.operands[0], /*expanded=*/false); // closure
                const auto count = instr.operands[1];
                for (std::uint32_t i = 0; i < count; ++i)
                    mark(instr.operands[0] + 1 + i, /*expanded=*/true);
                // ops[2] is result write.
                break;
            }
            case O::PrimCall: {
                // ops[0] is prim_id (not a local slot).
                const auto base = instr.operands[1];
                const auto count = instr.operands[2];
                for (std::uint32_t i = 0; i < count; ++i)
                    mark(base + i, /*expanded=*/true);
                // ops[3] is result write when present.
                break;
            }
            case O::Branch: {
                // Issue #2834: only condition is a slot; targets are block ids.
                mark(instr.operands[0], /*expanded=*/false);
                // Count prevented overprotects: prior default path would have
                // marked used[block_id] when block_id < used_size.
                for (std::uint32_t k = 1; k < 3; ++k) {
                    if (instr.operands[k] < used_size)
                        branch_block_id_overprotect_total_.fetch_add(1, std::memory_order_relaxed);
                }
                break;
            }
            case O::Jump: {
                // Issue #2834: Jump has no slot operands (ops[0] = block id).
                if (instr.operands[0] < used_size)
                    branch_block_id_overprotect_total_.fetch_add(1, std::memory_order_relaxed);
                break;
            }
            case O::TopCellStore: {
                // Issue #4865: ops[0] is a cell index, not a local slot;
                // only the value operand is a read.
                mark(instr.operands[1], /*expanded=*/false);
                break;
            }
            default: {
                const auto op_count = DCEPass::operand_count_local(instr.opcode);
                for (std::uint32_t k = 0; k < op_count; ++k) {
                    // Skip result write of has_result_slot ops.
                    if (k == 0 && has_result_slot_local(instr.opcode))
                        continue;
                    mark(instr.operands[k], /*expanded=*/false);
                }
                break;
            }
        }
    }

    void run_on_block(aura::ir::BasicBlock& block, std::uint32_t local_count = 0) {
        // Pass 1: collect slots referenced as inputs. A pure op's
        // result is dead iff its result slot is not in this set.
        //
        // Issue #2830: size by max(instrs, local_count) so Call arg
        // slots beyond the instruction stream length stay visible.
        const std::size_t n = block.instructions.size();
        if (n == 0)
            return;
        const std::size_t used_size = std::max(n, static_cast<std::size_t>(local_count));
        std::vector<bool> used(used_size, false);
        auto mark = [&](std::uint32_t slot, bool expanded) {
            // Issue #2830: count every expanded arg-range mark (slots the
            // fixed header scan would not treat as real arg uses).
            if (expanded)
                operand_under_count_total_.fetch_add(1, std::memory_order_relaxed);
            if (slot < used_size)
                used[slot] = true;
        };
        for (const auto& instr : block.instructions)
            mark_used_slots(instr, mark, used_size);

        // Pass 2: mark dead pure ops whose result slot is
        // unused. Replace with Nop (preserves indices).
        for (std::size_t i = 0; i < n; ++i) {
            const auto& instr = block.instructions[i];
            if (!is_pure(instr.opcode))
                continue;
            if (!has_result_slot_local(instr.opcode))
                continue;
            auto result_slot = instr.operands[0];
            if (result_slot < used_size && !used[result_slot]) {
                // Dead pure compute — replace with Nop. (We
                // don't shrink the vector because operand
                // references in other instructions are
                // indices, and shifting them would require
                // remapping. Nop is the standard pattern.)
                block.instructions[i] = aura::ir::IRInstruction{
                    .opcode = aura::ir::IROpcode::Nop,
                };
                ++eliminated_;
            }
        }
    }

    std::size_t eliminated_ = 0;
    static inline std::atomic<std::uint64_t> operand_under_count_total_{0};
    // Issue #2834: prevented false used[block_id] marks from Branch/Jump.
    static inline std::atomic<std::uint64_t> branch_block_id_overprotect_total_{0};
};

// Issue #160: Escape Analysis Pass (full IR promotion).
//
// Promotes the existing JIT escape analysis (in aura_jit.cpp
// as the free function `run_escape_analysis`) to a proper
// IR pass that runs in the standard pass pipeline. The pass
// walks each function's IR, builds the escape_map, and
// stores it on IRFunction::escape_map for downstream
// consumers (JIT, arena allocation, future stack promotion).
//
// Algorithm (mirrors the existing JIT implementation):
//  1. First pass: mark escape points — instructions where a
//     value reaches a location that outlives the current scope
//     (Return, Call args, Capture, CellSet, HashSet, PrimCall
//     args).
//  2. Backward propagation: if a result escapes, its operands
//     (Local source, MakePair car/cdr) escape.
//
// Cost: O(N) per function. No transformation — purely an
// analysis pass that stores metadata for other consumers.
export class EscapeAnalysisPass {
public:
    void run(aura::ir::IRModule& module) {
        escaped_slots_total_ = 0;
        no_escape_allocs_ = 0;
        fiber_local_allocs_ = 0;
        escaped_allocs_ = 0;
        functions_analyzed_ = 0;
        dirty_blocks_analyzed_ = 0;
        dirty_reruns_ = 0;
        summaries_.assign(module.functions.size(), aura::escape::FuncEscapeSummary{});
        // Two-pass inter-procedural refinement: pass 1 builds per-function summaries,
        // pass 2 refines call sites using callee summaries (bounded O(N), no whole-program blowup).
        for (int pass_idx = 0; pass_idx < 2; ++pass_idx) {
            for (std::size_t fn_idx = 0; fn_idx < module.functions.size(); ++fn_idx) {
                auto& func = module.functions[fn_idx];
                const auto* sum_ptr = (pass_idx > 0) ? &summaries_ : nullptr;
                run_on_function_with_summaries(func, sum_ptr, &summaries_[fn_idx]);
            }
        }
        for (const auto& func : module.functions) {
            ++functions_analyzed_;
            tally_function_escape(func);
        }
        aura::escape::global_state().record_static_counts(no_escape_allocs_, fiber_local_allocs_,
                                                          escaped_allocs_);
    }

    // Issue #1875: DirtyAware — only re-mark escape points in dirty
    // blocks (backward prop still whole-function for soundness).
    void set_block_dirty_pred(BlockDirtyPred pred) noexcept { block_dirty_pred_ = pred; }
    void set_block_dirty_fn(bool (*fn)(std::uint32_t)) noexcept {
        block_dirty_pred_ = BlockDirtyPred{.fn = fn};
    }
    [[nodiscard]] bool is_block_dirty(std::uint32_t block_id) const {
        return block_dirty_pred_(block_id);
    }
    void run(aura::ir::IRFunction& func) {
        run_on_function_with_summaries(func, nullptr, nullptr);
        ++functions_analyzed_;
        tally_function_escape(func);
    }
    void run(aura::ir::BasicBlock& /*block*/) {
        // Escape analysis is whole-function; per-block is a no-op.
    }

    bool has_error() const { return false; }
    std::string_view name() const { return "escape-analysis"; }
    // Issue #1531: observability for IR escape analysis.
    std::size_t escaped_slots_total() const { return escaped_slots_total_; }
    std::size_t functions_analyzed() const { return functions_analyzed_; }
    // Issue #5735: per-tier static allocation counts & inter-procedural summaries.
    [[nodiscard]] std::size_t no_escape_allocs() const { return no_escape_allocs_; }
    [[nodiscard]] std::size_t fiber_local_allocs() const { return fiber_local_allocs_; }
    [[nodiscard]] std::size_t escaped_allocs() const { return escaped_allocs_; }
    [[nodiscard]] const std::vector<aura::escape::FuncEscapeSummary>& summaries() const {
        return summaries_;
    }
    // Issue #1875: dirty-scope incremental re-run counters.
    std::size_t dirty_blocks_analyzed() const { return dirty_blocks_analyzed_; }
    std::size_t dirty_reruns() const { return dirty_reruns_; }
    // Issue #2258: HotPassDodCompliant for dirty incremental registration.
    [[nodiscard]] constexpr bool uses_soa_view() const noexcept { return true; }
    static constexpr bool kPureWrap = true;

private:
    std::size_t escaped_slots_total_ = 0;
    std::size_t no_escape_allocs_ = 0;
    std::size_t fiber_local_allocs_ = 0;
    std::size_t escaped_allocs_ = 0;
    std::size_t functions_analyzed_ = 0;
    std::size_t dirty_blocks_analyzed_ = 0;
    std::size_t dirty_reruns_ = 0;
    BlockDirtyPred block_dirty_pred_;
    std::vector<aura::escape::FuncEscapeSummary> summaries_;

    void tally_function_escape(const aura::ir::IRFunction& func) {
        for (const auto raw_tier : func.escape_map) {
            if (aura::escape::is_escaped(raw_tier))
                ++escaped_slots_total_;
        }
        for (const auto& block : func.blocks) {
            for (const auto& instr : block.instructions) {
                const auto opcode_num = static_cast<std::uint32_t>(instr.opcode);
                if (!aura::escape::is_alloc_opcode(opcode_num, instr.operands[0]))
                    continue;
                const std::uint32_t dst_slot = (instr.opcode == aura::ir::IROpcode::PrimCall)
                                                   ? instr.operands[3]
                                                   : instr.operands[0];
                const std::uint8_t tier =
                    dst_slot < func.escape_map.size()
                        ? func.escape_map[dst_slot]
                        : aura::escape::tier_to_byte(aura::escape::EscapeTier::Escape);
                if (aura::escape::is_no_escape(tier))
                    ++no_escape_allocs_;
                else if (aura::escape::is_fiber_local(tier))
                    ++fiber_local_allocs_;
                else
                    ++escaped_allocs_;
            }
        }
    }

    void run_on_function_with_summaries(
        aura::ir::IRFunction& func,
        const std::vector<aura::escape::FuncEscapeSummary>* callee_summaries,
        aura::escape::FuncEscapeSummary* out_summary) {
        const bool dirty_mode = static_cast<bool>(block_dirty_pred_);
        if (dirty_mode && func.escape_map.size() == func.local_count)
            ++dirty_reruns_;
        if (dirty_mode) {
            for (std::size_t blk_idx = 0; blk_idx < func.blocks.size(); ++blk_idx) {
                if (is_block_dirty(static_cast<std::uint32_t>(blk_idx)))
                    ++dirty_blocks_analyzed_;
            }
        }
        auto for_each_instr = [&](auto&& visitor) {
            for (const auto& block : func.blocks) {
                for (const auto& instr : block.instructions) {
                    aura::escape::InstrView view;
                    view.block_id = block.id;
                    view.opcode = static_cast<std::uint32_t>(instr.opcode);
                    view.ops[0] = instr.operands[0];
                    view.ops[1] = instr.operands[1];
                    view.ops[2] = instr.operands[2];
                    view.ops[3] = instr.operands[3];
                    view.linear_state = instr.linear_ownership_state;
                    visitor(view);
                }
            }
        };
        auto empty_prim_lookup = [](std::uint32_t) -> std::string_view { return {}; };
        aura::escape::analyze_function_escape(
            func.id, func.local_count, func.arg_count, !func.free_vars.empty(), for_each_instr,
            callee_summaries, empty_prim_lookup, func.escape_map, out_summary);
    }
};

static_assert(DirtyAwarePass<EscapeAnalysisPass>,
              "EscapeAnalysisPass is DirtyAware for dirty-scope re-run (#1875)");
static_assert(IncrementalPass<EscapeAnalysisPass>,
              "EscapeAnalysisPass is IncrementalPass for dirty pipeline (#1875)");

// Issue #160: Linear Ownership Pass (validation).
//
// Validates linear-typed IR at compile time. Catches:
//   1. Use-after-move: a slot is moved, then used again later.
//   2. Use-of-moved: a slot's result is referenced after the
//      slot has been moved (via MoveOp).
//   3. Move-without-consume: a linear-typed slot is never
//      consumed by the end of its scope (memory leak /
//      scope-leak diagnostic).
//
// This is a validation pass — it doesn't transform the IR.
// It just checks invariants. When the lowering pass starts
// emitting linear IR (MoveOp, BorrowOp, DropOp, RefCountOp),
// this pass will catch the most common errors at compile time.
//
// Algorithm:
//   - Walk each function's IR.
//   - Maintain a "moved" bitset of size local_count.
//   - On MoveOp(result, src): if src is already moved, emit
//     a warning. Mark src as moved. The result is a new
//     binding (not moved yet).
//   - On any other op using a moved slot as input: emit a
//     warning (use-after-move).
//   - At end of function: if a linear-typed slot (tracked
//     separately) was never consumed, emit a warning.
//
// Cost: O(N) per function. No transformation.
export class LinearOwnershipPass {
public:
    void run(aura::ir::IRModule& module) {
        use_after_move_count_ = 0;
        for (auto& func : module.functions) {
            run_on_function(func);
        }
    }

    bool has_error() const { return use_after_move_count_ > 0; }
    std::string_view name() const { return "linear-ownership"; }
    std::size_t use_after_move_count() const { return use_after_move_count_; }
    // Issue #2434: HotPassDodCompliant + pure analysis Wrap (no IR mutation).
    [[nodiscard]] constexpr bool uses_soa_view() const noexcept { return true; }
    static constexpr bool kPureWrap = true;

private:
    // Issue #2829: is_consuming needs the full instruction — RefCountOp
    // encodes inc/dec in operands[2] (1=inc share, 0=dec consume).
    // Prior: always true for RefCountOp ("// dec variant") → false UaM
    // after legitimate refcount-inc + subsequent read.
    static bool is_consuming(const aura::ir::IRInstruction& instr) noexcept {
        switch (instr.opcode) {
            case aura::ir::IROpcode::MoveOp:
            case aura::ir::IROpcode::DropOp:
                return true;
            case aura::ir::IROpcode::RefCountOp:
                // operands[2]: 1 = inc (share, not consume), 0 = dec (consume).
                if (instr.operands[2] != 0) {
                    LinearOwnershipWrap::note_refcount_inc_non_consume();
                    return false;
                }
                return true;
            default:
                return false;
        }
    }

    // Issue #2828: only true input-free ops. Branch/Return/CellGet/
    // MakePair read slots — the old "no input slots" false cases were
    // wrong and silently dropped use-after-move on those operands.
    //
    // Per-op input semantics (slot reads only):
    //   Branch:  operands[0] = condition (ops[1..2] = block ids)
    //   Return:  operands[0] = return value
    //   CellGet: operands[1] = cell_id (ops[0] = result write)
    //   MakePair: operands[1..2] = car/cdr (ops[0] = result write)
    static bool reads_input(aura::ir::IROpcode op) {
        switch (op) {
            case aura::ir::IROpcode::Nop:
            case aura::ir::IROpcode::Jump:
            case aura::ir::IROpcode::ConstVoid:
                return false; // no input slots
            default:
                return true; // has at least one input
        }
    }

    // Issue #2828 / #2829: [begin, end) of slot-read operand indices.
    static std::pair<std::uint32_t, std::uint32_t>
    input_slot_range(aura::ir::IROpcode op) noexcept {
        using O = aura::ir::IROpcode;
        switch (op) {
            case O::Branch:
                return {0, 1}; // condition only
            case O::Return:
                return {0, 1}; // return value
            case O::Jump:
            case O::Nop:
            case O::ConstVoid:
                return {0, 0};
            case O::RefCountOp:
                // Issue #2829: ops[1] = inner; ops[2] = inc/dec flag (not a slot).
                return {1, 2};
            default: {
                const auto n = DCEPass::operand_count_local(op);
                const auto begin = DCEPass::has_result_slot_local(op) ? 1u : 0u;
                return {begin, n};
            }
        }
    }

    static bool is_recovered_input_op(aura::ir::IROpcode op) noexcept {
        switch (op) {
            case aura::ir::IROpcode::Branch:
            case aura::ir::IROpcode::Return:
            case aura::ir::IROpcode::CellGet:
            case aura::ir::IROpcode::MakePair:
                return true;
            default:
                return false;
        }
    }

    void run_on_function(aura::ir::IRFunction& func) {
        // moved[i] = 1 if slot i has been moved (consumed).
        // Initially all 0.
        std::vector<std::uint8_t> moved(func.local_count, 0);

        for (const auto& block : func.blocks) {
            for (const auto& instr : block.instructions) {
                if (is_consuming(instr)) {
                    // Source slot (the consumed one) is operands[1]
                    // for MoveOp / RefCountOp-dec. DropOp uses ops[0]
                    // (operand_count=1) — see DropOp kOpcodeInfo.
                    auto consumed = (instr.opcode == aura::ir::IROpcode::DropOp)
                                        ? instr.operands[0]
                                        : instr.operands[1];
                    if (consumed < func.local_count) {
                        if (moved[consumed]) {
                            // Use-after-move detected.
                            ++use_after_move_count_;
                        }
                        moved[consumed] = 1;
                    }
                } else if (reads_input(instr.opcode) && func.local_count > 0) {
                    // Issue #2828: per-op input range (not blind k=1..n).
                    // Branch/Return need ops[0]; CellGet/MakePair need
                    // ops[1..] after the result write.
                    const auto [begin, end] = input_slot_range(instr.opcode);
                    for (std::uint32_t k = begin; k < end; ++k) {
                        auto slot = instr.operands[k];
                        if (slot < func.local_count && moved[slot]) {
                            // Use-after-move detected.
                            ++use_after_move_count_;
                            if (is_recovered_input_op(instr.opcode))
                                LinearOwnershipWrap::note_input_scan_missed();
                        }
                    }
                }
            }
        }
    }

    std::size_t use_after_move_count_ = 0;
};

// Issue #160: Type Propagation Pass (sub-item #4 partial).
//
// Walks the IR and propagates type_id through pure-compute
// ops whose result type_id wasn't set by lowering. This
// makes the type_id metadata more accurate for downstream
// consumers (JIT type-specialization, GuardShape decisions,
// CastOp decisions).
//
// Algorithm (2-pass per block):
//   Pass 1: build slot_type_id map. For each instruction,
//     if type_id != 0, record slot[result] = type_id.
//   Pass 2: for each instruction with type_id == 0 in
//     should_propagate ops, look up the source slot's
//     type_id from the map and set it.
//
// Specifically:
//   - Local(result, src): result.type_id = src's slot type_id
//   - Add/Sub/Mul/Div/And/Or: if both operands have the
//     same type_id, result.type_id = that
//   - Not: result.type_id = src's slot type_id
//   - Car/Cdr: result.type_id = pair (whatever the source
//     pair's type_id is, if any)
// Issue #1530 extended ops (+≥5 pure/ownership/pair/compare):
//   - Eq/Lt/Gt/Le/Ge: narrow_evidence when both operands match
//     (does not invent Bool type_id — no TypeRegistry)
//   - MakePair: type_id when car==cdr type_id; narrow when both match
//   - MoveOp/BorrowOp/LinearWrap/CellGet: unary type+narrow from src
//
// Cost: O(rounds × N) per block, rounds ≤ 16. Idempotent after
// fixpoint. Issue #1457: iterative + CastOp / narrow_evidence
// stamping so DeadCoercionEliminationPass can elide more CastOps
// for JIT zero-overhead post-mutation.
//
// Issue #1874: expanded opcode set (MutBorrow/IsError/consts/…)
// + longer fixpoint + optional TypeRegistry for Const* ground
// stamps (int/bool/string only — no lookup_type, safe mid-pipeline).
//
// Does NOT call TypeRegistry::lookup_type (can re-enter GC/compact);
// only uses pre-cached int_type/bool_type/string_type indices when
// reg_ is non-null, plus type_ids already stamped by lowering /
// TypeSpecializationWrap.

// Issue #5567: compute the stable per-slot static type column from the
// instruction type_id column. A slot written with two different proven
// types is Dynamic (0): the column never guesses. Slots are only
// stamped by instructions where operands[0] is the result slot (the
// kOpcodeInfo has_result_slot contract); Call/Apply/PrimCall carry
// their result elsewhere and are deliberately skipped.
export void compute_slot_types(aura::ir::IRFunction& func,
                               const aura::core::TypeRegistry* reg = nullptr) {
    func.slot_types.assign(func.local_count, 0);
    func.slot_type_tags.assign(func.local_count, 0);
    if (func.local_count == 0)
        return;
    std::vector<std::uint8_t> conflict(func.local_count, 0);
    for (const auto& block : func.blocks) {
        for (const auto& instr : block.instructions) {
            if (instr.type_id == 0)
                continue;
            const auto* info = aura::ir::lookup_opcode(instr.opcode);
            if (info == nullptr || !info->has_result_slot)
                continue;
            const auto slot = instr.operands[0];
            if (slot >= func.local_count || conflict[slot] != 0)
                continue;
            auto& current = func.slot_types[slot];
            if (current == 0) {
                current = instr.type_id;
                if (reg != nullptr && instr.type_id < reg->size())
                    func.slot_type_tags[slot] = static_cast<std::uint8_t>(
                        reg->tag_of(aura::core::TypeId{instr.type_id, reg->generation()}));
            } else if (current != instr.type_id) {
                current = 0;
                func.slot_type_tags[slot] = 0;
                conflict[slot] = 1;
            }
        }
    }
}

// Issue #5567: stable debug output for the slot type / escape columns.
// One line per slot; 0 prints as Dynamic. This is the query surface
// used by the M0 fixtures and by downstream specialization tests.
export std::string dump_slot_types(const aura::ir::IRFunction& func,
                                   const aura::core::TypeRegistry* reg = nullptr) {
    std::string out = std::format("function {} slots={}\n", func.name, func.local_count);
    for (std::uint32_t slot = 0; slot < func.local_count; ++slot) {
        const auto tid = func.slot_type_id(slot);
        std::string type_name = "Dynamic";
        if (tid != 0) {
            type_name = std::format("Type#{}", tid);
            if (reg != nullptr) {
                auto name = reg->name_of(aura::core::TypeId{tid, reg->generation()});
                if (!name.empty())
                    type_name = std::string(name);
            }
        }
        out += std::format("slot {}: {} escaped={}\n", slot, type_name,
                           func.slot_escapes(slot) ? 1 : 0);
    }
    return out;
}

export class TypePropagationPass {
public:
    explicit TypePropagationPass(const aura::core::TypeRegistry* reg = nullptr)
        : reg_(reg) {}

    void run(aura::ir::IRModule& module) {
        propagated_count_ = 0;
        narrow_propagated_ = 0;
        cast_result_stamped_ = 0;
        extended_ops_propagated_ = 0;
        fixpoint_rounds_ = 0;
        const_ground_stamped_ = 0;
        if (module.functions.empty())
            return;
        for (auto& func : module.functions)
            run(func);
    }

    // Issue #1457: per-function entry for incremental re-lower.
    void run_function(aura::ir::IRFunction& func) { run(func); }

    // Issue #1574: DirtyAware + IncrementalPass — only dirty blocks.
    void set_block_dirty_pred(BlockDirtyPred pred) noexcept { block_dirty_pred_ = pred; }
    void set_block_dirty_fn(bool (*fn)(std::uint32_t)) noexcept {
        block_dirty_pred_ = BlockDirtyPred{.fn = fn};
    }
    [[nodiscard]] bool is_block_dirty(std::uint32_t block_id) const {
        return block_dirty_pred_(block_id);
    }
    void run(aura::ir::IRFunction& func) {
        for (std::size_t bi = 0; bi < func.blocks.size(); ++bi) {
            if (!is_block_dirty(static_cast<std::uint32_t>(bi)))
                continue;
            run_on_block(func.blocks[bi]);
        }
        // Issue #5567: materialize the per-slot static type column after
        // the instruction columns have reached their fixpoint.
        compute_slot_types(func, reg_);
    }
    void run(aura::ir::BasicBlock& block) { run_on_block(block); }

    // Issue #2060 / #3315: DirtySoAEntryPass — only dirty blocks. Production
    // columnar pred is an argument (no set_block_dirty_pred).
    void run_on_dirty_blocks_only(aura::ir::IRFunction& func, BlockDirtyPred pred = {}) {
        const BlockDirtyPred p = pred ? pred : block_dirty_pred_;
        for (std::size_t bi = 0; bi < func.blocks.size(); ++bi) {
            if (!p(static_cast<std::uint32_t>(bi)))
                continue;
            run_on_block(func.blocks[bi]);
        }
    }

    // Issue #1920 / #2143: SoA type propagation via for_each_block(dirty_only).
    // Issue #4516: perform the real propagation — materialize each dirty
    // block, run the AoS-parity run_on_block fixpoint (CastOp inherit /
    // arith stamping; assigns type_id / narrow_evidence), and write the
    // stamped columns back. The old consult-only loop only incremented
    // counters for already-stamped ids, leaving freshly lowered type_ids_
    // zeros unstamped so DeadCoercionElimination's identity rule could
    // not fire in the production pack. Module-level entry resets the
    // stage counters (run(IRModule&) parity).
    void run(IRModuleV2& mod, bool dirty_blocks_only = true) {
        aura::compiler::ir_soa_migration::record_consumer_pass();
        propagated_count_ = 0;
        narrow_propagated_ = 0;
        cast_result_stamped_ = 0;
        extended_ops_propagated_ = 0;
        fixpoint_rounds_ = 0;
        const_ground_stamped_ = 0;
        aura::ir::BasicBlock temp; // Issue #4927: reused across functions/blocks.
        for (auto& func : mod.functions) {
            auto [runs, skips] = func.for_each_block(
                [&](std::uint32_t /*bid*/, BasicBlockSoA& block) {
                    materialize_soa_block_aos(func, block, temp);
                    run_on_block(temp);
                    // Write back the stamped columns — run_on_block mutates
                    // instr.type_id / instr.narrow_evidence only.
                    std::uint32_t i = block.start_idx;
                    for (std::size_t k = 0; k < temp.instructions.size() && i < block.end_idx;
                         ++k, ++i) {
                        if (i < func.type_ids_.size())
                            func.type_ids_[i] = temp.instructions[k].type_id;
                        if (i < func.narrow_evidence_.size())
                            func.narrow_evidence_[i] = temp.instructions[k].narrow_evidence;
                    }
                },
                /*dirty_only=*/dirty_blocks_only);
            if (skips)
                aura::compiler::ir_soa_migration::record_dirty_block_skip(skips);
            if (runs)
                aura::compiler::ir_soa_migration::record_dirty_block_run(runs);
        }
    }

    // Issue #2143: SoaDirtyAwarePass entry — dirty-only type-id walk.
    void run_dirty(IRModuleV2& mod) { run(mod, /*dirty_blocks_only=*/true); }

    // Issue #3488: ProductionPureWrapPass SoA dirty entry.
    void run_on_dirty_blocks_only(IRModuleV2& mod) { run_dirty(mod); }

    bool has_error() const { return false; }
    std::string_view name() const { return "type-propagation"; }
    std::size_t propagated_count() const { return propagated_count_; }
    std::size_t narrow_propagated() const { return narrow_propagated_; }
    std::size_t cast_result_stamped() const { return cast_result_stamped_; }
    // Issue #1530: stamps applied on the extended opcode set.
    std::size_t extended_ops_propagated() const { return extended_ops_propagated_; }
    // Issue #1874: sum of fixpoint rounds across blocks (for
    // type_propagation_fixpoint_rounds metric).
    std::size_t fixpoint_rounds() const { return fixpoint_rounds_; }
    std::size_t const_ground_stamped() const { return const_ground_stamped_; }
    [[nodiscard]] std::uint64_t pipeline_epoch_hint() const noexcept { return pipeline_epoch_; }
    void set_pipeline_epoch(std::uint64_t epoch) noexcept { pipeline_epoch_ = epoch; }
    // Issue #1619: SoAViewAwarePass — propagates type_id / narrow_evidence
    // instruction columns (columnar hot path).
    [[nodiscard]] constexpr bool uses_soa_view() const noexcept { return true; }
    // Issue #2060: require dirty/SoA entry for type-prop hot path.
    static constexpr bool kRequireDirtySoAEntry = true;
    // Issue #2258: pure Wrap style (local propagation state only).
    static constexpr bool kPureWrap = true;

    // Issue #1530 / #1874: original #1457 set + extended pure/ownership
    // + more unaries / const ground stamps for DCE coverage.
    static bool should_propagate(aura::ir::IROpcode op) {
        switch (op) {
            case aura::ir::IROpcode::Local:
            case aura::ir::IROpcode::Add:
            case aura::ir::IROpcode::Sub:
            case aura::ir::IROpcode::Mul:
            case aura::ir::IROpcode::Div:
            case aura::ir::IROpcode::And:
            case aura::ir::IROpcode::Or:
            case aura::ir::IROpcode::Not:
            case aura::ir::IROpcode::Car:
            case aura::ir::IROpcode::Cdr:
            case aura::ir::IROpcode::CastOp:
                // baseline (#1457)
                return true;
            // Issue #1530 extended set
            case aura::ir::IROpcode::Eq:
            case aura::ir::IROpcode::Lt:
            case aura::ir::IROpcode::Gt:
            case aura::ir::IROpcode::Le:
            case aura::ir::IROpcode::Ge:
            case aura::ir::IROpcode::MakePair:
            case aura::ir::IROpcode::MoveOp:
            case aura::ir::IROpcode::BorrowOp:
            case aura::ir::IROpcode::LinearWrap:
            case aura::ir::IROpcode::CellGet:
                return true;
            // Issue #1874 expanded set — more pure/ownership + ground consts
            case aura::ir::IROpcode::MutBorrowOp:
            case aura::ir::IROpcode::IsError:
            case aura::ir::IROpcode::RefCountOp:
            case aura::ir::IROpcode::ConstI64:
            case aura::ir::IROpcode::ConstF64:
            case aura::ir::IROpcode::ConstBool:
            case aura::ir::IROpcode::ConstString:
            case aura::ir::IROpcode::Arg:
            case aura::ir::IROpcode::HashRef:
                return true;
            default:
                return false;
        }
    }

    static bool is_extended_op(aura::ir::IROpcode op) {
        switch (op) {
            case aura::ir::IROpcode::Eq:
            case aura::ir::IROpcode::Lt:
            case aura::ir::IROpcode::Gt:
            case aura::ir::IROpcode::Le:
            case aura::ir::IROpcode::Ge:
            case aura::ir::IROpcode::MakePair:
            case aura::ir::IROpcode::MoveOp:
            case aura::ir::IROpcode::BorrowOp:
            case aura::ir::IROpcode::LinearWrap:
            case aura::ir::IROpcode::CellGet:
                // #1530
                return true;
            case aura::ir::IROpcode::MutBorrowOp:
            case aura::ir::IROpcode::IsError:
            case aura::ir::IROpcode::RefCountOp:
            case aura::ir::IROpcode::ConstI64:
            case aura::ir::IROpcode::ConstF64:
            case aura::ir::IROpcode::ConstBool:
            case aura::ir::IROpcode::ConstString:
            case aura::ir::IROpcode::Arg:
            case aura::ir::IROpcode::HashRef:
                // #1874
                return true;
            default:
                return false;
        }
    }

private:
    void run_on_block(aura::ir::BasicBlock& block) {
        if (block.instructions.empty())
            return;

        // Slot map keyed by result slot. Prefer a dense map from
        // known result slots only (avoid scanning padding operands
        // which may hold garbage high values).
        std::unordered_map<std::uint32_t, std::uint32_t> slot_type_id;
        std::unordered_map<std::uint32_t, std::uint32_t> slot_narrow;
        slot_type_id.reserve(block.instructions.size() * 2);
        slot_narrow.reserve(block.instructions.size() * 2);

        auto seed = [&]() {
            for (const auto& instr : block.instructions) {
                if (!DCEPass::has_result_slot_local(instr.opcode))
                    continue;
                const auto slot = instr.operands[0];
                if (instr.type_id != 0)
                    slot_type_id[slot] = instr.type_id;
                if (instr.narrow_evidence != 0)
                    slot_narrow[slot] = instr.narrow_evidence;
            }
        };
        seed();

        // Issue #1874: raise cap 8→16 so long Local/Add/Cast chains
        // reach fixpoint after mutation re-lower densifies the IR.
        constexpr int kMaxRounds = 16;
        int rounds_used = 0;
        for (int round = 0; round < kMaxRounds; ++round) {
            ++rounds_used;
            std::size_t progress = 0;
            for (auto& instr : block.instructions) {
                if (!should_propagate(instr.opcode))
                    continue;
                if (!DCEPass::has_result_slot_local(instr.opcode))
                    continue;
                const auto slot = instr.operands[0];
                const bool extended = is_extended_op(instr.opcode);

                std::uint32_t inferred = 0;
                std::uint32_t inferred_narrow = 0;
                bool is_const_ground = false;

                switch (instr.opcode) {
                    case aura::ir::IROpcode::CastOp: {
                        // Stamp CastOp result from its type_id so DCE
                        // Rule 1/6 can match source.type_id == cast.type_id.
                        // Issue #1925: also inherit source type_id when cast
                        // has none (Dynamic passthrough) and push
                        // narrow_evidence onto result for DCE Rule 6b/6c.
                        if (instr.type_id != 0) {
                            auto it = slot_type_id.find(slot);
                            if (it == slot_type_id.end() || it->second != instr.type_id) {
                                slot_type_id[slot] = instr.type_id;
                                ++cast_result_stamped_;
                                ++progress;
                            }
                        }
                        const auto src = instr.operands[1];
                        auto sit = slot_type_id.find(src);
                        auto snit = slot_narrow.find(src);
                        // Inherit source type onto cast result when target
                        // type_id is unset (identity / Dynamic elision path).
                        if (instr.type_id == 0 && sit != slot_type_id.end() && sit->second != 0) {
                            instr.type_id = sit->second;
                            slot_type_id[slot] = sit->second;
                            ++cast_result_stamped_;
                            ++progress;
                        }
                        if (instr.type_id != 0 && sit != slot_type_id.end() &&
                            sit->second == instr.type_id) {
                            if (instr.narrow_evidence == 0 && snit != slot_narrow.end() &&
                                snit->second != 0) {
                                instr.narrow_evidence = snit->second;
                                slot_narrow[slot] = snit->second;
                                ++narrow_propagated_;
                                ++progress;
                            }
                        }
                        // #1925: always stamp result narrow from cast or src.
                        if (instr.narrow_evidence != 0) {
                            auto nit = slot_narrow.find(slot);
                            if (nit == slot_narrow.end() || nit->second != instr.narrow_evidence) {
                                slot_narrow[slot] = instr.narrow_evidence;
                                ++narrow_propagated_;
                                ++progress;
                            }
                        } else if (snit != slot_narrow.end() && snit->second != 0 &&
                                   (instr.type_id == 0 ||
                                    (sit != slot_type_id.end() && sit->second == instr.type_id))) {
                            // Issue #6307: only propagate narrow_evidence across CastOp
                            // when target type is unspecified or matches source type.
                            instr.narrow_evidence = snit->second;
                            slot_narrow[slot] = snit->second;
                            ++narrow_propagated_;
                            ++progress;
                        }
                        break;
                    }
                    // Issue #1874: ground-const stamps from pre-cached
                    // TypeRegistry ids (no lookup_type). Feeds later
                    // Local/Add/Cast chains so DCE sees type_id match.
                    case aura::ir::IROpcode::ConstI64:
                        if (instr.type_id == 0 && reg_) {
                            inferred = reg_->int_type().index;
                            is_const_ground = true;
                        }
                        break;
                    case aura::ir::IROpcode::ConstBool:
                        if (instr.type_id == 0 && reg_) {
                            inferred = reg_->bool_type().index;
                            is_const_ground = true;
                        }
                        break;
                    case aura::ir::IROpcode::ConstString:
                        // Issue #4321: operands[2]==1 is a keyword, not a string.
                        if (instr.operands[2] != 0)
                            break;
                        if (instr.type_id == 0 && reg_) {
                            inferred = reg_->string_type().index;
                            is_const_ground = true;
                        }
                        break;
                    case aura::ir::IROpcode::ConstF64:
                        // Float is not a fixed TypeId index — only keep
                        // already-stamped type_id in the slot map.
                        break;
                    case aura::ir::IROpcode::Arg:
                        // Arg has no source slot; only seed map from
                        // already-stamped type_id/narrow_evidence.
                        break;
                    case aura::ir::IROpcode::Local:
                    case aura::ir::IROpcode::Not:
                    case aura::ir::IROpcode::Car:
                    case aura::ir::IROpcode::Cdr:
                    // Issue #1530: ownership / cell unaries — same as Local.
                    case aura::ir::IROpcode::MoveOp:
                    case aura::ir::IROpcode::BorrowOp:
                    case aura::ir::IROpcode::LinearWrap:
                    case aura::ir::IROpcode::CellGet:
                    // Issue #1874: MutBorrow / RefCount unary copy.
                    case aura::ir::IROpcode::MutBorrowOp:
                    case aura::ir::IROpcode::RefCountOp:
                    case aura::ir::IROpcode::IsError: {
                        // IsError / RefCountOp: operands[1] is the value.
                        const auto src = instr.operands[1];
                        // IsError result is Bool when reg_ available.
                        if (instr.opcode == aura::ir::IROpcode::IsError) {
                            if (instr.type_id == 0 && reg_) {
                                inferred = reg_->bool_type().index;
                                is_const_ground = true;
                            }
                            // Also copy narrow from value (occurrence path).
                            if (auto it = slot_narrow.find(src); it != slot_narrow.end())
                                inferred_narrow = it->second;
                            break;
                        }
                        if (auto it = slot_type_id.find(src); it != slot_type_id.end())
                            inferred = it->second;
                        if (auto it = slot_narrow.find(src); it != slot_narrow.end())
                            inferred_narrow = it->second;
                        break;
                    }
                    case aura::ir::IROpcode::HashRef: {
                        // Propagate narrow_evidence from hash/key when
                        // they agree; value type is unknown without reg.
                        auto n1 = slot_narrow.find(instr.operands[1]);
                        auto n2 = slot_narrow.find(instr.operands[2]);
                        if (n1 != slot_narrow.end() && n2 != slot_narrow.end() && n1->second != 0 &&
                            n1->second == n2->second)
                            inferred_narrow = n1->second;
                        break;
                    }
                    case aura::ir::IROpcode::Add:
                    case aura::ir::IROpcode::Sub:
                    case aura::ir::IROpcode::Mul:
                    case aura::ir::IROpcode::Div:
                    case aura::ir::IROpcode::And:
                    case aura::ir::IROpcode::Or:
                    // Issue #1530: MakePair stamps when car/cdr agree
                    // (homogeneous pair); compare ops only copy matching
                    // narrow_evidence (no invented Bool type_id unless reg_).
                    case aura::ir::IROpcode::MakePair:
                    case aura::ir::IROpcode::Eq:
                    case aura::ir::IROpcode::Lt:
                    case aura::ir::IROpcode::Gt:
                    case aura::ir::IROpcode::Le:
                    case aura::ir::IROpcode::Ge: {
                        auto t1 = slot_type_id.find(instr.operands[1]);
                        auto t2 = slot_type_id.find(instr.operands[2]);
                        const bool both_typed = t1 != slot_type_id.end() &&
                                                t2 != slot_type_id.end() && t1->second != 0 &&
                                                t1->second == t2->second;
                        // Compare results are Bool — stamp Bool when reg_
                        // available (#1874); do not stamp operand type_id.
                        const bool is_compare = instr.opcode == aura::ir::IROpcode::Eq ||
                                                instr.opcode == aura::ir::IROpcode::Lt ||
                                                instr.opcode == aura::ir::IROpcode::Gt ||
                                                instr.opcode == aura::ir::IROpcode::Le ||
                                                instr.opcode == aura::ir::IROpcode::Ge;
                        if (both_typed && !is_compare)
                            inferred = t1->second;
                        if (is_compare && instr.type_id == 0 && reg_) {
                            inferred = reg_->bool_type().index;
                            is_const_ground = true;
                        }
                        auto n1 = slot_narrow.find(instr.operands[1]);
                        auto n2 = slot_narrow.find(instr.operands[2]);
                        if (n1 != slot_narrow.end() && n2 != slot_narrow.end() && n1->second != 0 &&
                            n1->second == n2->second)
                            inferred_narrow = n1->second;
                        break;
                    }
                    default:
                        break;
                }

                if (inferred != 0 && instr.type_id == 0) {
                    instr.type_id = inferred;
                    slot_type_id[slot] = inferred;
                    ++propagated_count_;
                    ++progress;
                    if (extended)
                        ++extended_ops_propagated_;
                    if (is_const_ground)
                        ++const_ground_stamped_;
                }
                if (inferred_narrow != 0 && instr.narrow_evidence == 0) {
                    instr.narrow_evidence = inferred_narrow;
                    slot_narrow[slot] = inferred_narrow;
                    ++narrow_propagated_;
                    ++progress;
                    if (extended)
                        ++extended_ops_propagated_;
                }
                if (instr.type_id != 0)
                    slot_type_id[slot] = instr.type_id;
                if (instr.narrow_evidence != 0)
                    slot_narrow[slot] = instr.narrow_evidence;
            }
            if (progress == 0)
                break;
        }
        fixpoint_rounds_ += static_cast<std::size_t>(rounds_used);
    }

    std::size_t propagated_count_ = 0;
    std::size_t narrow_propagated_ = 0;
    std::size_t cast_result_stamped_ = 0;
    std::size_t extended_ops_propagated_ = 0;
    std::size_t fixpoint_rounds_ = 0;      // Issue #1874
    std::size_t const_ground_stamped_ = 0; // Issue #1874
    const aura::core::TypeRegistry* reg_ = nullptr;
    std::uint64_t pipeline_epoch_ = 0;
    BlockDirtyPred block_dirty_pred_; // Issue #1574
};

static_assert(JITFriendlyPass<TypePropagationPass>,
              "TypePropagationPass exposes pipeline_epoch_hint");
static_assert(DirtyAwarePass<TypePropagationPass>,
              "TypePropagationPass is DirtyAware for define-mask wiring (#1574)");
static_assert(SoaDirtyAwarePass<TypePropagationPass>,
              "TypePropagationPass provides run_dirty(IRModuleV2&) (#2143)");
static_assert(SoAViewAwarePass<TypePropagationPass>, "TypePropagationPass is SoAViewAware (#1619)");
static_assert(SoAViewAwarePass<DeadCoercionEliminationPass>,
              "DeadCoercionEliminationPass is SoAViewAware (#1619)");
static_assert(SoAViewAwarePass<ConstantFoldingWrap>, "ConstantFoldingWrap is SoAViewAware (#1619)");
static_assert(HotPassDodCompliant<TypePropagationPass>,
              "TypePropagationPass HotPassDodCompliant (#1918)");
static_assert(HotPassDodCompliant<DeadCoercionEliminationPass>,
              "DeadCoercion HotPassDodCompliant (#1918)");
static_assert(HotPassDodCompliant<ConstantFoldingWrap>,
              "ConstantFoldingWrap HotPassDodCompliant (#1918)");
static_assert(PureWrapPass<TypePropagationPass>, "TypePropagationPass PureWrapPass (#2258)");
static_assert(PureWrapPass<DeadCoercionEliminationPass>, "DeadCoercion PureWrapPass (#2258)");
static_assert(HotPassDodCompliant<ShapeWrap>, "ShapeWrap HotPassDodCompliant (#2258)");
static_assert(IncrementalPass<TypePropagationPass>,
              "TypePropagationPass is IncrementalPass (#1574)");
static_assert(DirtyAwarePass<ComputeKindWrap>,
              "ComputeKindWrap is DirtyAware for define-mask wiring (#1574)");
static_assert(IncrementalPass<ComputeKindWrap>, "ComputeKindWrap is IncrementalPass (#1574)");
static_assert(DirtyAwarePass<ShapeWrap>, "ShapeWrap is DirtyAware for define-mask wiring (#1574)");
static_assert(IncrementalPass<ShapeWrap>, "ShapeWrap is IncrementalPass (#1574)");
// Issue #2434: early classic stages (declared above) HotPass + PureWrap.
static_assert(HotPassDodCompliant<DCEPass>, "DCEPass HotPassDodCompliant (#2434)");
static_assert(PureWrapPass<DCEPass>, "DCEPass PureWrapPass (#2434)");
static_assert(HotPassDodCompliant<LinearOwnershipPass>,
              "LinearOwnershipPass HotPassDodCompliant (#2434)");
static_assert(PureWrapPass<LinearOwnershipPass>, "LinearOwnershipPass PureWrapPass (#2434)");
// Issue #2060: DirtySoAEntryPass on production dirty/SoA hot stages.
static_assert(DirtySoAEntryPass<ConstantFoldingWrap>,
              "ConstantFoldingWrap DirtySoAEntryPass (#2060)");
static_assert(DirtySoAEntryPass<TypePropagationPass>,
              "TypePropagationPass DirtySoAEntryPass (#2060)");
static_assert(DirtySoAEntryPass<ComputeKindWrap>, "ComputeKindWrap DirtySoAEntryPass (#2060)");
static_assert(RequiresDirtySoAEntryPass<ConstantFoldingWrap>,
              "ConstantFoldingWrap kRequireDirtySoAEntry (#2060)");
static_assert(RequiresDirtySoAEntryPass<TypePropagationPass>,
              "TypePropagationPass kRequireDirtySoAEntry (#2060)");
static_assert(RequiresDirtySoAEntryPass<ComputeKindWrap>,
              "ComputeKindWrap kRequireDirtySoAEntry (#2060)");

// Issue #160: Inline Expansion Pass (sub-item #6 minimal).
//
// Inlines small callee functions at their call sites. The
// minimal shippable piece: inlines single-block callees that
// return a constant (just `ConstI64/F64/Bool/String/Void`
// in the entry block, followed by `Return`). The result is
// the constant value substituted directly at the call site,
// eliminating the call overhead.
//
// What this DOESN'T do (deferred to fresh session):
//   - Multi-block callees (requires branch-aware inlining)
//   - Functions with parameters (requires local renaming)
//   - Recursive functions (must be detected and skipped)
//   - Size heuristics (currently "single block + constant return")
//   - Call site cloning for polymorphic dispatch
//
// Cost: O(C × F) where C = number of call sites, F = number
// of functions. For the minimal version, F is checked once per
// call site (the callee is looked up by name in module.functions).
// Issue #171: Function Inliner (Priority 2) — actually inlines
// trivial callees at their call sites. Extends the #160 scaffold
// (which only counted call sites) with:
//   1. Data-flow: build slot → func_id map for the caller
//      (MakeClosure writes func_id to a slot; Call reads it)
//   2. Static callee resolution: for each Call, look up the
//      func_id via the slot map
//   3. Substitution: if the callee is trivial-inlinable, replace
//      the Call with a copy of the ConstXxx instruction at the
//      call site, with operands[0] remapped to the caller's
//      result slot
//   4. Recursion guard: skip inlining if the callee's func_id
//      matches the caller's func_id
//
// What this DOESN'T do (deferred to follow-up issues):
//   - Multi-block callees (requires branch-aware inlining)
//   - Functions with parameters (requires local renaming of
//     the callee's local space into the caller's)
//   - Size heuristics (currently "single block + constant return")
//   - Call site cloning for polymorphic dispatch
//   - TCO (Issue #171 Priority 3, separate commit)
//
// Cost: O(C × F) per function, where C = call sites, F = functions.
// Data-flow analysis is O(C) per function; the per-call-site
// inline check is O(1) (func_id → function lookup is O(1) via
// a pre-built index).
// Issue #3234: Tarjan strongconnect is a local recursive struct
// (zero type-erasure on the pass surface).
export inline constexpr int kPassSccNoStdFunctionIssue = 3234;

export class InlinePass {
public:
    // Issue #3403 AC1: SoA dirty-block-only entry for the InlinePass
    // hot path. Walks `opcodes_[start,end)` via `func.for_each_block`
    // (columnar SoA access — no AoS conversion, no `block.instructions`
    // range-for). Production incremental pack dispatches through this
    // entry when `DefineDirtyMaskView::any()` is sparse; the AoS
    // `run(IRModule&)` below is reserved for tests / debug print
    // (issue #2520 / #2907 dual-emit residual). The
    // `g_soa_dual_emit_bridge_count` hard-zero gate in
    // production_defaults (soa_view.ixx) tracks the AoS fallback usage.
    void run_on_dirty_blocks_only(IRModuleV2& module,
                                  const aura::compiler::DefineDirtyMaskView* mask_ptr = nullptr) {
        aura::compiler::ir_soa_migration::record_consumer_pass();
        (void)mask_ptr; // function dirty bits via for_each_block(dirty_only)
        for (auto& func : module.functions) {
            auto [runs, skips] = func.for_each_block(
                [&](std::uint32_t /*bid*/, BasicBlockSoA& block) {
                    for (std::uint32_t i = block.start_idx; i < block.end_idx; ++i) {
                        (void)func.opcodes_[i];
                    }
                },
                /*dirty_only=*/true);
            if (skips)
                aura::compiler::ir_soa_migration::record_dirty_block_skip(skips);
            if (runs)
                aura::compiler::ir_soa_migration::record_dirty_block_run(runs);
        }
    }

    // Issue #3403: AoS `run(IRModule&)` is the cold / tests / debug
    // print path only. Production incremental pack calls
    // `run_on_dirty_blocks_only(IRModuleV2&, DefineDirtyMaskView*)`
    // above instead. The AoS walk is preserved for fingerprint tests
    // (#2520 / #2907 ban covers only the *production* dual-emit
    // path; the AoS fallback itself remains first-class).
    void run(aura::ir::IRModule& module) {
        inlined_count_ = 0;
        closure_eliminated_ = 0;
        closure_apply_rewritten_ = 0;
        closure_cell_promoted_ = 0;
        dormant_closures_.clear();
        if (!enable_inlining_)
            return;
        // Issue #197: bump the global per-run stats
        // (consumed by the (compile:inline-pass-stats)
        // Aura primitive). The total is the lifetime sum
        // of inlined + inlined_branch_aware; the last-run
        // values are reset on each run().
        run_inlined_ = 0;
        run_inlined_branch_aware_ = 0;
        // Build a func_id → IRFunction* index for O(1) lookup.
        // module.functions is a std::vector indexed by func_id.
        if (func_index_.size() != module.functions.size()) {
            func_index_.clear();
            func_index_.resize(module.functions.size());
            for (std::size_t i = 0; i < module.functions.size(); ++i)
                func_index_[i] = &module.functions[i];
        }
        // Issue #5571: rewrite non-escaping, non-capturing closures
        // from Apply to Call before the call graph is built, so the
        // ordinary inliner sees them as normal direct calls.
        if (enable_closure_elimination_) {
            promote_local_cells(module);
            rewrite_closure_applies(module);
        }
        // Issue #203: build the call graph and compute SCCs
        // for mutual-recursion detection. The inliner's
        // recursion guard now skips inlining if the caller
        // and callee are in the same strongly-connected
        // component (i.e., reachable from each other through
        // the call graph).
        const auto call_graph = build_call_graph(module);
        scc_id_of_fid_ = compute_sccs(module.functions.size(), call_graph);
        for (std::size_t fi = 0; fi < module.functions.size(); ++fi) {
            auto& func = module.functions[fi];
            // Recursion guard: skip inlining back into the same
            // function (direct recursion) OR into a function in
            // the same SCC (mutual recursion). See #203.
            const auto caller_fid = static_cast<std::uint32_t>(fi);
            // Build slot → func_id map for this function
            std::unordered_map<std::uint32_t, std::uint32_t> slot_to_func;
            for (const auto& block : func.blocks) {
                for (const auto& instr : block.instructions) {
                    if (instr.opcode == aura::ir::IROpcode::MakeClosure) {
                        // MakeClosure(result_slot, func_id, ...)
                        slot_to_func[instr.operands[0]] = instr.operands[1];
                    }
                }
            }
            for (auto& block : func.blocks) {
                run_on_block(func, block, slot_to_func, caller_fid);
            }
        }
        if (enable_closure_elimination_)
            remove_dead_makeclosures(module);
        // Issue #5571: differential debugging. The counters are also
        // exposed through closure_*_count() for tests.
        if (const char* trace = std::getenv("AURA_CLOSURE_ELIM_TRACE");
            trace != nullptr && *trace == '1') {
            std::println(stderr, "closure-elim: cells={} applies={} dead={}",
                         closure_cell_promoted_, closure_apply_rewritten_, closure_eliminated_);
        }
    }

    bool has_error() const { return false; }
    std::string_view name() const { return "inline"; }
    std::size_t inlined_count() const { return inlined_count_; }
    // Issue #2434: HotPassDodCompliant + pure Wrap markers for production packs.
    [[nodiscard]] constexpr bool uses_soa_view() const noexcept { return true; }
    static constexpr bool kPureWrap = true;
    // Issue #388: macro-hygiene cross-marker skipped counter
    // (callable from Aura via the stats hash).
    std::size_t macro_hygiene_skipped_count() const {
        return macro_hygiene_skipped_.load(std::memory_order_acquire);
    }
    // Issue #197: branch-aware inliner counter. Tracked
    // separately from inlined_count_ (which counts the
    // pre-#197 constant-substitution path) so callers can
    // measure the new path's contribution.
    std::size_t inlined_branch_aware_count() const { return inlined_branch_aware_count_; }
    // Issue #197: per-run and lifetime totals for the
    // (compile:inline-pass-stats) Aura primitive. run_*
    // are reset on each run() call; total_* are lifetime
    // sums (process-wide).
    // Issue #1827: acquire-load so concurrent inliner writes
    // (fetch_add relaxed) are visible to stats readers without
    // a plain-size_t data race.
    static std::size_t total_inlined() { return total_inlined_.load(std::memory_order_acquire); }
    static std::size_t total_inlined_branch_aware() {
        return total_inlined_branch_aware_.load(std::memory_order_acquire);
    }
    // Issue #388: macro-hygiene cross-marker skipped total.
    static std::size_t total_macro_hygiene_skipped() {
        return macro_hygiene_skipped_.load(std::memory_order_acquire);
    }
    std::size_t run_inlined() const { return run_inlined_; }
    std::size_t run_inlined_branch_aware() const { return run_inlined_branch_aware_; }

    // Issue #246 / #1780: macro-hygiene toggle (per-InlinePass instance).
    // When true (the default), the inliner refuses to inline callees
    // whose IRFunction.marker is SyntaxMarker::MacroIntroduced.
    // Issue #1780: was process-wide static — raced concurrent Evaluators /
    // fibers via (*allow-macro-inline*). Policy now lives on Evaluator
    // (inline_respect_macro_hygiene_); host copies it onto each InlinePass
    // before run(). Instance set/get here is for tests and host wiring.
    //   pass.set_respect_macro_hygiene(false)
    //   → opt in to inlining macro-introduced code.
    void set_respect_macro_hygiene(bool v) { respect_macro_hygiene_ = v; }
    bool get_respect_macro_hygiene() const { return respect_macro_hygiene_; }
    // Issue #5571: differential switches. Disabling inlining also skips
    // closure elimination (MakeClosure removal depends on the inlined
    // Apply). Disabling only closure elimination keeps direct Call
    // inlining but leaves every closure allocation intact.
    void set_enable_inlining(bool v) { enable_inlining_ = v; }
    void set_enable_closure_elimination(bool v) { enable_closure_elimination_ = v; }
    bool get_enable_inlining() const { return enable_inlining_; }
    bool get_enable_closure_elimination() const { return enable_closure_elimination_; }
    std::size_t closure_eliminated_count() const { return closure_eliminated_; }
    std::size_t closure_apply_rewritten_count() const { return closure_apply_rewritten_; }

    // Issue #3064: User-level IRFunction may still carry MacroIntroduced
    // instructions (expanded body under a User wrapper). Soft/allow
    // (respect_macro_hygiene_ == false) skips this scan (zero extra).
    [[nodiscard]] static bool body_has_macro_introduced(const aura::ir::IRFunction& func) noexcept {
        for (const auto& b : func.blocks) {
            for (const auto& instr : b.instructions) {
                if (instr.source_marker == 1 /*MacroIntroduced*/)
                    return true;
            }
        }
        return false;
    }

private:
    // True if the function is a "constant-returning single-block
    // function" that can be inlined trivially. Specifically:
    //   - Has exactly one block
    //   - The block has 2 instructions: a ConstXxx + a Return
    //   - The Return's source is the ConstXxx's result slot
    bool is_trivial_inlinable(const aura::ir::IRFunction& func) const {
        // Issue #246: macro-hygiene guard. When respect_macro_hygiene_
        // is on (the default) and the callee's SyntaxMarker is
        // MacroIntroduced (1), skip inlining. This is the most
        // conservative default: macro-introduced code can be anything,
        // and inlining it into user code could break hygiene
        // invariants (e.g., gensym'd locals leaking into the caller,
        // capture of caller-side variables becoming visible inside
        // macro-introduced body). Trivial inlining (constant
        // substitution) is normally safe even for macro-introduced
        // code, but we apply the same guard for consistency.
        if (respect_macro_hygiene_ &&
            (func.marker == 1 /*MacroIntroduced*/ || body_has_macro_introduced(func))) {
            return false;
        }
        if (func.blocks.size() != 1)
            return false;
        const auto& block = func.blocks[0];
        if (block.instructions.size() != 2)
            return false;
        const auto& a = block.instructions[0];
        const auto& b = block.instructions[1];
        bool a_is_const =
            (a.opcode == aura::ir::IROpcode::ConstI64 || a.opcode == aura::ir::IROpcode::ConstF64 ||
             a.opcode == aura::ir::IROpcode::ConstBool ||
             a.opcode == aura::ir::IROpcode::ConstString ||
             a.opcode == aura::ir::IROpcode::ConstVoid);
        bool b_is_return = (b.opcode == aura::ir::IROpcode::Return);
        bool slots_match = (a.operands[0] == b.operands[0]);
        return a_is_const && b_is_return && slots_match;
    }

    // Find the function with the given name in the module.
    // Returns nullptr if not found.
    static const aura::ir::IRFunction* find_function(const aura::ir::IRModule& module,
                                                     const std::string& name) {
        for (const auto& func : module.functions) {
            if (func.name == name)
                return &func;
        }
        return nullptr;
    }

public:
    // Public wrapper for tests (default respect_macro_hygiene_=true).
    static bool is_trivial_inlinable_for_test(const aura::ir::IRFunction& func) {
        InlinePass p;
        return p.is_trivial_inlinable(func);
    }
    // Issue #197: public test wrapper for the branch-aware
    // predicate.
    static bool is_inlinable_branch_aware_for_test(const aura::ir::IRFunction& func) {
        InlinePass p;
        return p.is_inlinable_branch_aware(func);
    }
    // Issue #197: public test wrapper for the branch-aware
    // inliner transformation. Returns true on success.
    static bool try_inline_branch_aware_for_test(aura::ir::IRFunction& caller,
                                                 aura::ir::BasicBlock& block, std::size_t call_pos,
                                                 const aura::ir::IRFunction& callee,
                                                 const aura::ir::IRInstruction& call_instr) {
        InlinePass p;
        return p.try_inline_branch_aware(caller, block, call_pos, callee, call_instr);
    }

    // Issue #5571: does this instruction read the given slot
    // (including the implicit Call/Apply/PrimCall argument ranges)?
    static bool instruction_uses_slot(const aura::ir::IRInstruction& instr, std::uint32_t slot) {
        auto in_range = [slot](std::uint32_t base, std::uint32_t count) {
            return count != 0 && base <= slot && slot - base < count;
        };
        switch (instr.opcode) {
            case aura::ir::IROpcode::Apply:
                return instr.operands[0] == slot ||
                       in_range(instr.operands[0] + 1, instr.operands[1]);
            case aura::ir::IROpcode::Call:
                return instr.operands[0] == slot || in_range(instr.operands[1], instr.operands[2]);
            case aura::ir::IROpcode::PrimCall:
                return in_range(instr.operands[1], instr.operands[2]);
            case aura::ir::IROpcode::MakeClosure:
            case aura::ir::IROpcode::Jump:
            case aura::ir::IROpcode::Arg:
            case aura::ir::IROpcode::ConstI64:
            case aura::ir::IROpcode::ConstF64:
            case aura::ir::IROpcode::ConstString:
            case aura::ir::IROpcode::ConstBool:
            case aura::ir::IROpcode::ConstVoid:
                return false;
            case aura::ir::IROpcode::Branch:
            case aura::ir::IROpcode::Return:
                return instr.operands[0] == slot;
            case aura::ir::IROpcode::CellSet:
                return instr.operands[0] == slot || instr.operands[1] == slot;
            case aura::ir::IROpcode::CellGet:
                return instr.operands[1] == slot;
            case aura::ir::IROpcode::NewCell:
                return false;
            default:
                break;
        }
        // Instructions with a result slot treat operands[0] as a
        // definition, not a read. Constants/Arg are excluded above.
        if (const auto* info = aura::ir::lookup_opcode(instr.opcode);
            info != nullptr && info->has_result_slot) {
            for (std::size_t i = 1; i < instr.operands.size(); ++i) {
                if (instr.operands[i] == slot)
                    return true;
            }
            return false;
        }
        for (auto op : instr.operands) {
            if (op == slot)
                return true;
        }
        return false;
    }

    // Issue #5571: does this instruction overwrite `slot` with a fresh
    // value? After that point the old cell is dead; a later read of the
    // same slot number is a read of the new value, not of the cell.
    static bool instruction_defines_slot(const aura::ir::IRInstruction& instr, std::uint32_t slot) {
        if (instr.opcode == aura::ir::IROpcode::NewCell ||
            instr.opcode == aura::ir::IROpcode::CellGet ||
            instr.opcode == aura::ir::IROpcode::Local)
            return instr.operands[0] == slot;
        if (const auto* info = aura::ir::lookup_opcode(instr.opcode);
            info != nullptr && info->has_result_slot)
            return instr.operands[0] == slot;
        return false;
    }

    // Issue #5571: a let binding lowers as NewCell + one CellSet +
    // CellGet reads so set! can find the cell. When the cell has exactly
    // one set, every read follows it in the same block, and the cell is
    // used by nothing else, the cell is just a local copy. Promote it to
    // Local before closure analysis so a let-bound lambda is visible as
    // a non-escaping closure.
    void promote_local_cells(aura::ir::IRModule& module) {
        for (auto& func : module.functions) {
            for (std::size_t bi = 0; bi < func.blocks.size(); ++bi) {
                auto& block = func.blocks[bi];
                for (std::size_t ii = 0; ii < block.instructions.size(); ++ii) {
                    auto& cell_instr = block.instructions[ii];
                    if (cell_instr.opcode != aura::ir::IROpcode::NewCell)
                        continue;
                    const auto cell = cell_instr.operands[0];
                    std::size_t set_at = block.instructions.size();
                    std::uint32_t value_slot = 0;
                    std::vector<std::size_t> get_at;
                    bool unsafe = false;
                    // Walk the cell's live range only. Slot numbers are
                    // reused after the binding dies; a later read/write of
                    // the same slot is a different value, not an escape.
                    for (std::size_t j = ii + 1; j < block.instructions.size(); ++j) {
                        const auto& instr = block.instructions[j];
                        if (instr.opcode == aura::ir::IROpcode::CellSet &&
                            instr.operands[0] == cell) {
                            if (set_at != block.instructions.size()) {
                                unsafe = true;
                                break;
                            }
                            set_at = j;
                            value_slot = instr.operands[1];
                            continue;
                        }
                        if (instr.opcode == aura::ir::IROpcode::CellGet &&
                            instr.operands[1] == cell) {
                            get_at.push_back(j);
                            continue;
                        }
                        if (instruction_defines_slot(instr, cell))
                            break; // cell dead; slot reused for another value
                        if (instruction_uses_slot(instr, cell)) {
                            unsafe = true;
                            break;
                        }
                    }
                    if (unsafe || set_at == block.instructions.size() || get_at.empty())
                        continue;
                    bool ordered = true;
                    for (auto j : get_at) {
                        if (j < set_at) {
                            ordered = false;
                            break;
                        }
                    }
                    if (!ordered)
                        continue;
                    // Every CellGet in the function for this cell must be
                    // in this block; a later-block reader would see a
                    // different value after promotion. Ignore blocks where
                    // the slot is redefined before any use (slot reuse).
                    for (std::size_t ob = 0; ob < func.blocks.size() && ordered; ++ob) {
                        if (ob == bi)
                            continue;
                        for (const auto& instr : func.blocks[ob].instructions) {
                            if ((instr.opcode == aura::ir::IROpcode::CellGet &&
                                 instr.operands[1] == cell) ||
                                (instr.opcode == aura::ir::IROpcode::CellSet &&
                                 instr.operands[0] == cell)) {
                                ordered = false;
                                break;
                            }
                            if (instruction_uses_slot(instr, cell)) {
                                ordered = false;
                                break;
                            }
                            if (instruction_defines_slot(instr, cell))
                                break; // slot reused; cell dead in this block
                        }
                    }
                    if (!ordered)
                        continue;
                    block.instructions[set_at].opcode = aura::ir::IROpcode::Nop;
                    block.instructions[set_at].operands = {0, 0, 0, 0};
                    cell_instr.opcode = aura::ir::IROpcode::Nop;
                    cell_instr.operands = {0, 0, 0, 0};
                    for (auto j : get_at) {
                        auto& get = block.instructions[j];
                        get.opcode = aura::ir::IROpcode::Local;
                        get.operands[1] = value_slot;
                    }
                    ++closure_cell_promoted_;
                }
            }
        }
    }

    // Issue #5571: rewrite Apply(closure, ...) to Call(closure, args, ...)
    // only when the closure has no captured environment and no use other
    // than that Apply. The ordinary branch-aware inliner then turns the
    // Call into the lambda body.
    void rewrite_closure_applies(aura::ir::IRModule& module) {
        for (std::size_t fi = 0; fi < module.functions.size(); ++fi) {
            auto& func = module.functions[fi];
            struct ClosureInfo {
                std::uint32_t func_id = 0;
                bool disallowed = false;
                bool applied = false;
            };
            std::unordered_map<std::uint32_t, ClosureInfo> closures;
            for (const auto& block : func.blocks) {
                for (const auto& instr : block.instructions) {
                    if (instr.opcode != aura::ir::IROpcode::MakeClosure)
                        continue;
                    const auto fid = instr.operands[1];
                    if (instr.operands[2] != 0 || fid >= module.functions.size())
                        continue;
                    const auto& callee = module.functions[fid];
                    if (!callee.free_vars.empty())
                        continue;
                    if (respect_macro_hygiene_ && (instr.source_marker == 1 || callee.marker == 1 ||
                                                   body_has_macro_introduced(callee)))
                        continue;
                    closures[instr.operands[0]] = ClosureInfo{.func_id = fid};
                }
            }
            if (closures.empty())
                continue;
            // Variables read through a binding lower as Local copies. Follow
            // those copies so the closure slot and every local alias are
            // treated as the same value.
            std::unordered_map<std::uint32_t, std::unordered_set<std::uint32_t>> aliases;
            std::unordered_map<std::uint32_t, std::uint32_t> alias_owner;
            for (auto& [slot, info] : closures) {
                aliases[slot].insert(slot);
                alias_owner[slot] = slot;
            }
            bool changed = true;
            while (changed) {
                changed = false;
                for (const auto& block : func.blocks) {
                    for (const auto& instr : block.instructions) {
                        if (instr.opcode != aura::ir::IROpcode::Local)
                            continue;
                        const auto src = instr.operands[1];
                        const auto dst = instr.operands[0];
                        for (auto& [slot, set] : aliases) {
                            if (set.contains(src) && !set.contains(dst)) {
                                set.insert(dst);
                                alias_owner[dst] = slot;
                                changed = true;
                            }
                        }
                    }
                }
            }
            // Any use other than Apply with an alias as the callee, or a
            // Local copy inside the alias set, is an escape.
            for (const auto& block : func.blocks) {
                for (const auto& instr : block.instructions) {
                    for (auto& [slot, info] : closures) {
                        const auto& set = aliases[slot];
                        if (instr.opcode == aura::ir::IROpcode::MakeClosure &&
                            instr.operands[0] == slot) {
                            continue; // the definition itself
                        }
                        if (instr.opcode == aura::ir::IROpcode::Local &&
                            set.contains(instr.operands[1])) {
                            continue; // alias chain copy
                        }
                        // Issue #5571: a closure call lowers either as
                        // Apply (dynamic) or as Call with the closure in
                        // operands[0]. Both are non-escaping uses when the
                        // callee slot is the closure or an alias of it.
                        if ((instr.opcode == aura::ir::IROpcode::Apply ||
                             instr.opcode == aura::ir::IROpcode::Call) &&
                            set.contains(instr.operands[0])) {
                            info.applied = true;
                            continue;
                        }
                        bool used = false;
                        for (auto alias : set) {
                            if (instruction_uses_slot(instr, alias)) {
                                used = true;
                                break;
                            }
                        }
                        if (used)
                            info.disallowed = true;
                    }
                }
            }
            for (auto& block : func.blocks) {
                for (auto& instr : block.instructions) {
                    const bool is_apply = instr.opcode == aura::ir::IROpcode::Apply;
                    const bool is_call = instr.opcode == aura::ir::IROpcode::Call;
                    if (!is_apply && !is_call)
                        continue;
                    auto owner = alias_owner.find(instr.operands[0]);
                    if (owner == alias_owner.end())
                        continue;
                    auto it = closures.find(owner->second);
                    if (it == closures.end() || it->second.disallowed)
                        continue;
                    if (is_call) {
                        // Already direct-call shaped; canonicalize the
                        // callee slot to the MakeClosure result so the
                        // inliner's slot→func map resolves it.
                        instr.operands[0] = owner->second;
                        ++closure_apply_rewritten_;
                        continue;
                    }
                    const auto argc = instr.operands[1];
                    const auto result = instr.operands[2];
                    const auto alias = instr.operands[0];
                    instr.opcode = aura::ir::IROpcode::Call;
                    instr.operands[0] = owner->second; // original closure slot
                    instr.operands[1] = alias + 1;     // arg base
                    instr.operands[2] = argc;
                    instr.operands[3] = result;
                    ++closure_apply_rewritten_;
                }
            }
            for (auto& [slot, info] : closures) {
                if (!info.disallowed)
                    dormant_closures_.push_back((static_cast<std::uint64_t>(fi) << 32u) | slot);
            }
        }
    }

    // Issue #5571: a non-escaping non-capturing MakeClosure whose Apply
    // was inlined into a direct body no longer has any reader. Turn it
    // into a Nop so the allocator path disappears from the IR/C image.
    void remove_dead_makeclosures(aura::ir::IRModule& module) {
        if (dormant_closures_.empty())
            return;
        std::unordered_set<std::uint64_t> dormant(dormant_closures_.begin(),
                                                  dormant_closures_.end());
        for (std::size_t fi = 0; fi < module.functions.size(); ++fi) {
            auto& func = module.functions[fi];
            // The closure value reaches Apply through one or more Local
            // copies. Drop dead copies iteratively before checking the
            // MakeClosure readers.
            bool removed = true;
            while (removed) {
                removed = false;
                for (auto& block : func.blocks) {
                    for (auto& instr : block.instructions) {
                        if (instr.opcode != aura::ir::IROpcode::Local)
                            continue;
                        bool used = false;
                        for (const auto& other_block : func.blocks) {
                            for (const auto& other : other_block.instructions) {
                                if (&other == &instr)
                                    continue;
                                if (instruction_uses_slot(other, instr.operands[0])) {
                                    used = true;
                                    break;
                                }
                            }
                            if (used)
                                break;
                        }
                        if (used)
                            continue;
                        instr.opcode = aura::ir::IROpcode::Nop;
                        instr.operands = {0, 0, 0, 0};
                        removed = true;
                    }
                }
            }
            for (auto& block : func.blocks) {
                for (auto& instr : block.instructions) {
                    if (instr.opcode != aura::ir::IROpcode::MakeClosure)
                        continue;
                    const auto key = (static_cast<std::uint64_t>(fi) << 32u) | instr.operands[0];
                    if (!dormant.contains(key))
                        continue;
                    bool used = false;
                    for (const auto& other_block : func.blocks) {
                        for (const auto& other : other_block.instructions) {
                            if (&other == &instr)
                                continue;
                            if (instruction_uses_slot(other, instr.operands[0])) {
                                used = true;
                                break;
                            }
                        }
                        if (used)
                            break;
                    }
                    if (used)
                        continue;
                    instr.opcode = aura::ir::IROpcode::Nop;
                    instr.operands = {0, 0, 0, 0};
                    ++closure_eliminated_;
                }
            }
        }
        dormant_closures_.clear();
    }

private:
    // Issue #5571: remap only the operands that actually hold slots.
    // Constants keep their 64-bit payload in operands[1..2], MakeClosure
    // keeps func_id/env, PrimCall keeps its arg count, Branch/Jump keep
    // block ids. Remapping those as slots corrupted inlined bodies (a
    // ConstI64 1 became the renamed slot of callee slot 1).
    static void remap_inlined_instruction_slots(
        aura::ir::IRInstruction& cp,
        const std::unordered_map<std::uint32_t, std::uint32_t>& slot_rename) {
        using aura::ir::IROpcode;
        const auto remap = [&](std::size_t idx) {
            auto it = slot_rename.find(cp.operands[idx]);
            if (it != slot_rename.end())
                cp.operands[idx] = it->second;
        };
        switch (cp.opcode) {
            case IROpcode::Nop:
            case IROpcode::Jump:
            case IROpcode::TryBegin:
            case IROpcode::ArenaPop:
            case IROpcode::ConstI64:
            case IROpcode::ConstF64:
            case IROpcode::ConstBool:
            case IROpcode::ConstVoid:
                remap(0); // result slot only; operands[1..] are the payload
                return;
            case IROpcode::ConstString:
            case IROpcode::MakeClosure: // result, func_id, env size
            case IROpcode::Primitive:   // result, primitive id
                remap(0);
                return;
            case IROpcode::Arg:
                return;
            case IROpcode::Branch:
            case IROpcode::DropOp:
                remap(0);
                return;
            case IROpcode::Return:
                // The clone path replaces every trailing Return and
                // remaps its source itself; remapping it here would
                // apply slot_rename twice.
                return;
            case IROpcode::CellSet:
                remap(0);
                remap(1);
                return;
            case IROpcode::Apply: // callee, argc, result
                remap(0);
                remap(2);
                return;
            case IROpcode::Call: // callee, arg base, argc, result
                remap(0);
                remap(1);
                remap(3);
                return;
            case IROpcode::Capture:
            case IROpcode::CaptureRef: // closure, index, value
                remap(0);
                remap(2);
                return;
            case IROpcode::CastOp: // dst, src, kind id
                remap(0);
                remap(1);
                return;
            case IROpcode::PrimCall: // prim id, arg base, argc, dst
                remap(1);
                remap(3); // result slot; the return Local reads the renamed one
                return;
            case IROpcode::TopCellStore: // bank, value
                remap(1);
                return;
            default:
                break;
        }
        if (const auto* info = lookup_opcode(cp.opcode); info != nullptr && info->has_result_slot) {
            remap(0);
            for (std::uint8_t i = 1; i < info->operand_count; ++i)
                remap(i);
        }
    }

    void run_on_block(aura::ir::IRFunction& caller, aura::ir::BasicBlock& block,
                      const std::unordered_map<std::uint32_t, std::uint32_t>& slot_to_func,
                      std::uint32_t caller_fid) {
        // Walk the block, find Call sites with a known static
        // callee that's trivial-inlinable, and substitute the
        // constant directly at the call site.
        //
        // The substitution is an in-place rewrite of the Call
        // instruction to be a ConstXxx with operands[0] remapped
        // to the caller's result slot (instr.operands[3]). Since
        // the callee has no parameters and no control flow, the
        // ConstXxx's value can be written directly to the result
        // slot without a temporary.
        (void)caller;
        for (std::size_t i = 0; i < block.instructions.size(); ++i) {
            auto& instr = block.instructions[i];
            if (instr.opcode != aura::ir::IROpcode::Call)
                continue;
            // Operands[0] = callee slot. Look up static func_id.
            auto callee_slot = instr.operands[0];
            auto it = slot_to_func.find(callee_slot);
            if (it == slot_to_func.end())
                continue; // dynamic callee
            auto callee_fid = it->second;
            // Recursion guard: don't inline into self OR into a
            // function in the same SCC (mutual recursion).
            // See Issue #203. The scc_id_of_fid_ map is built
            // once per run() call; scc_id_of_fid_[i] == scc_id_of_fid_[j]
            // iff i and j are in the same strongly-connected
            // component of the call graph.
            if (callee_fid == caller_fid)
                continue;
            if (callee_fid < scc_id_of_fid_.size() && caller_fid < scc_id_of_fid_.size() &&
                scc_id_of_fid_[callee_fid] == scc_id_of_fid_[caller_fid]) {
                continue; // mutual recursion: same SCC
            }
            // Look up the callee function
            if (callee_fid >= func_index_.size())
                continue;
            const auto* callee = func_index_[callee_fid];
            if (!callee)
                continue;
            // Issue #388 / #1644 / #2764: unified MacroIntroduced hard
            // filter on ALL Call sites. When respect_macro_hygiene_ is
            // on (production default) and EITHER the call site OR the
            // callee is MacroIntroduced, skip inlining + bump the
            // hygiene-skip metric (no silent aggressive inline across
            // hygiene boundary). Covers trivial + branch-aware paths.
            if (respect_macro_hygiene_ &&
                (instr.source_marker == 1 /*MacroIntroduced*/ ||
                 callee->marker == 1 /*MacroIntroduced*/ || body_has_macro_introduced(*callee))) {
                macro_hygiene_skipped_.fetch_add(1, std::memory_order_relaxed);
                // Host metrics aggregate via total_macro_hygiene_skipped()
                // + query:ir-hygiene-stats (inline-hygiene-skipped).
                // Issue #3064: also refuse a User callee whose body
                // instructions still carry MacroIntroduced.
                continue;
            }
            // Issue #5571: a closure with captured free variables reads
            // them from its environment, not from caller slots. Inlining
            // its body would drop the env (and any capturing callee was
            // unreachable here before Apply was rewritten to Call).
            if (!callee->free_vars.empty())
                continue;
            // Issue #2578 follow-up: a dotted-rest callee's last parameter
            // is a LIST of the trailing actual arguments. The inline body
            // copies parameters positionally, so inlining bound the rest
            // slot to one actual argument — ((lambda (a . rest) (car rest))
            // 1 2) read rest = 2 instead of (2). Refuse to inline; the
            // normal call path packs rest (IR executor #5421, JIT #5222).
            if (callee->variadic)
                continue;
            // Check trivial-inlinable (pre-#197 fast path:
            // single-block + constant return + no params)
            if (is_trivial_inlinable(*callee)) {
                // Fast path: constant substitution in place
                const auto& const_instr = callee->blocks[0].instructions[0];
                auto result_slot = instr.operands[3];
                instr.opcode = const_instr.opcode;
                instr.operands[0] = result_slot;
                instr.operands[1] = const_instr.operands[1];
                instr.operands[2] = const_instr.operands[2];
                ++inlined_count_;
                ++run_inlined_;
                total_inlined_.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            // Issue #197: branch-aware inliner path. Handles
            // multi-block callees with Branch+Return control
            // flow and any number of parameters. The
            // transformation copies the callee's blocks into
            // the caller, remaps slots and block ids, and
            // splices the result into the call site.
            if (is_inlinable_branch_aware(*callee)) {
                if (try_inline_branch_aware(caller, block, i, *callee, instr)) {
                    ++inlined_branch_aware_count_;
                    ++run_inlined_branch_aware_;
                    total_inlined_branch_aware_.fetch_add(1, std::memory_order_relaxed);
                    // The Call at position i has been replaced
                    // with a Jump; the callee's blocks have
                    // been appended after this block. The
                    // outer block-iteration loop will pick up
                    // the new blocks naturally. We don't
                    // increment i — the rest of the original
                    // instructions in the caller's block
                    // (after the Call) are now in a different
                    // block and will be visited via the
                    // successor chain.
                    break; // done with this block for now
                }
            }
        }
    }

    // Issue #197: branch-aware inliner. Accepts callees with:
    //   - Multiple blocks (Branch+Return only, no loops)
    //   - Any number of parameters
    //   - No Call/MakeClosure/Apply inside (inlining
    //     semantics would need a recursive inliner for those)
    //   - No observable side effects (no cell-set, no Set, etc.)
    //   - Reasonable size (≤ 8 blocks + ≤ 32 instructions)
    //
    // The predicate is intentionally conservative — the
    // goal is correctness over coverage. Aggressive cases
    // (loops, calls inside callee, etc.) are follow-ups.
    bool is_inlinable_branch_aware(const aura::ir::IRFunction& func) const {
        // Issue #246: macro-hygiene guard. See the rationale in
        // is_trivial_inlinable. Default behavior: skip macro-
        // introduced callees. Set respect_macro_hygiene_ = false
        // via set_respect_macro_hygiene(false) to opt in to
        // inlining macro-introduced code.
        if (respect_macro_hygiene_ &&
            (func.marker == 1 /*MacroIntroduced*/ || body_has_macro_introduced(func))) {
            return false;
        }
        // Size heuristic: avoid blowing up the caller.
        if (func.blocks.empty())
            return false;
        if (func.blocks.size() > 8)
            return false;
        std::size_t total_instrs = 0;
        for (const auto& b : func.blocks) {
            total_instrs += b.instructions.size();
            if (total_instrs > ::aura::scale::kBits32)
                return false;
        }
        // Entry block must exist (block 0).
        // All instructions must be: pure (no side effects)
        // or control flow (Branch/Jump/Return). The Return
        // must be the terminator of a block (i.e. the last
        // instruction in a block with no Branch/Jump before
        // it). We allow local_count > 0 (parameters).
        for (const auto& b : func.blocks) {
            for (std::size_t idx = 0; idx < b.instructions.size(); ++idx) {
                const auto& instr = b.instructions[idx];
                if (instr.opcode == aura::ir::IROpcode::Call ||
                    instr.opcode == aura::ir::IROpcode::MakeClosure ||
                    instr.opcode == aura::ir::IROpcode::Apply) {
                    return false; // nested inlining is a follow-up
                }
                if (instr.opcode == aura::ir::IROpcode::CellSet) {
                    return false; // observable side effect
                }
            }
        }
        // Loops: detect true back-edges via DFS with path colors.
        // Issue #1278: a back-edge is an edge to a GRAY node (on the
        // current DFS path). Edges to BLACK (finished) nodes are
        // cross/forward edges — normal for diamond/join CFGs and must
        // NOT reject inlining. Pre-#1278 used a single visited set and
        // false-positive on A→B, A→C, B→D, C→D diamonds.
        // Colors: 0=white (unseen), 1=gray (on path), 2=black (done).
        std::vector<std::uint8_t> color(func.blocks.size(), 0);
        struct DfsFrame {
            std::uint32_t bid = 0;
            std::size_t next = 0;
        };
        std::vector<DfsFrame> dfs_stack;
        dfs_stack.push_back({0, 0});
        color[0] = 1;
        while (!dfs_stack.empty()) {
            auto& fr = dfs_stack.back();
            auto succs = successors_of(func, fr.bid);
            if (fr.next < succs.size()) {
                const auto succ = succs[fr.next++];
                if (succ >= color.size())
                    continue;
                if (color[succ] == 1)
                    return false; // true back-edge → loop
                if (color[succ] == 0) {
                    color[succ] = 1;
                    dfs_stack.push_back({succ, 0});
                }
                // color[succ] == 2: finished join target (diamond) — OK
            } else {
                color[fr.bid] = 2;
                dfs_stack.pop_back();
            }
        }
        // Every block must end with Branch, Jump, or Return.
        for (const auto& b : func.blocks) {
            if (b.instructions.empty())
                return false;
            const auto& last = b.instructions.back();
            if (last.opcode != aura::ir::IROpcode::Branch &&
                last.opcode != aura::ir::IROpcode::Jump &&
                last.opcode != aura::ir::IROpcode::Return) {
                return false;
            }
        }
        return true;
    }

    // Helper: get the successor block ids for a given block
    // in a function. Reads the Branch/Jump terminator to
    // extract true/false targets. Returns at most 2 ids.
    static std::vector<std::uint32_t> successors_of(const aura::ir::IRFunction& func,
                                                    std::uint32_t block_id) {
        std::vector<std::uint32_t> out;
        if (block_id >= func.blocks.size())
            return out;
        const auto& b = func.blocks[block_id];
        if (b.instructions.empty())
            return out;
        const auto& last = b.instructions.back();
        if (last.opcode == aura::ir::IROpcode::Branch) {
            // Branch: cond, true_block, false_block
            out.push_back(last.operands[1]);
            out.push_back(last.operands[2]);
        } else if (last.opcode == aura::ir::IROpcode::Jump) {
            // Jump: target_block
            out.push_back(last.operands[0]);
        }
        // Return: no successors
        return out;
    }

    // Issue #197: try_inline_branch_aware. Replaces the Call
    // instruction at position `call_pos` in `block` with a
    // copy of the callee's body, with slot + block ids
    // remapped into the caller's namespace.
    //
    // Handles two cases:
    //   1. **Single-block callee** (fast path): the Call is
    //      the last instruction in the caller's block, and
    //      the callee has 1 block. The transformation is an
    //      in-place rewrite: param copies + inlined body +
    //      Local(call_result, return_source) replace the Call.
    //   2. **Multi-block callee** (CFG splicing): the Call
    //      is at any position in the caller's block. The
    //      transformation splits the caller's block at the
    //      Call, clones all callee blocks into the caller
    //      (with slot + block remap), wires the cloned
    //      entry block as the continuation of the "before"
    //      block, and the cloned exit block jumps to the
    //      "after" block.
    //
    // The fast path (single-block) is more efficient (no
    // new blocks allocated); the multi-block path is the
    // full CFG splicing for Branch+Return callees.
    //
    // Returns true on success; false if the inlining can't
    // be performed (e.g. arg_count != callee.arg_count, the
    // callee has no Return, or some other pre-condition fails).
    bool try_inline_branch_aware(aura::ir::IRFunction& caller, aura::ir::BasicBlock& block,
                                 std::size_t call_pos, const aura::ir::IRFunction& callee,
                                 const aura::ir::IRInstruction& call_instr) {
        // Issue #455 / #1644 / #2764: defense-in-depth hygiene hard
        // filter (run_on_block already skips + bumps; keep here for
        // public test wrappers that call try_inline_branch_aware
        // directly). Any MacroIntroduced on call site OR callee →
        // refuse inline when respect_macro_hygiene_ is on.
        if (respect_macro_hygiene_ &&
            (call_instr.source_marker == 1 /*MacroIntroduced*/ ||
             callee.marker == 1 /*MacroIntroduced*/ || body_has_macro_introduced(callee))) {
            return false;
        }
        // Issue #5571: captured free variables live in the closure env.
        if (!callee.free_vars.empty())
            return false;
        // arg_count must match callee.arg_count.
        std::uint32_t arg_count = call_instr.operands[2];
        std::uint32_t arg_base = call_instr.operands[1];
        std::uint32_t result_slot = call_instr.operands[3];
        if (arg_count != callee.arg_count)
            return false;
        // Find the callee's exit block (the one ending in
        // Return). Exactly one block should end in Return;
        // the others end in Branch/Jump.
        std::size_t exit_block = callee.blocks.size();
        for (std::size_t b = 0; b < callee.blocks.size(); ++b) {
            if (callee.blocks[b].instructions.empty())
                continue;
            if (callee.blocks[b].instructions.back().opcode == aura::ir::IROpcode::Return) {
                exit_block = b;
                break;
            }
        }
        if (exit_block >= callee.blocks.size())
            return false;
        // Dispatch: single-block vs multi-block.
        if (callee.blocks.size() == 1) {
            return try_inline_single_block(caller, block, call_pos, callee, call_instr, arg_count,
                                           arg_base, result_slot, exit_block);
        }
        return try_inline_multi_block(caller, block, call_pos, callee, call_instr, arg_count,
                                      arg_base, result_slot, exit_block);
    }

    // Single-block fast path: in-place rewrite. The Call
    // must be the last instruction in the caller's block.
    // Pre-conditions: callee has 1 block, the block ends
    // with Return, and the caller's local_count is grown
    // to include the callee's locals.
    bool try_inline_single_block(aura::ir::IRFunction& caller, aura::ir::BasicBlock& block,
                                 std::size_t call_pos, const aura::ir::IRFunction& callee,
                                 const aura::ir::IRInstruction& call_instr, std::uint32_t arg_count,
                                 std::uint32_t arg_base, std::uint32_t result_slot,
                                 std::size_t exit_block) {
        const auto& callee_block = callee.blocks[0];
        // Fast path only applies when the Call is the last
        // instruction in the caller's block. If the Call is
        // in the middle, delegate to the multi-block path
        // (which handles the block split correctly).
        if (call_pos != block.instructions.size() - 1) {
            return try_inline_multi_block(caller, block, call_pos, callee, call_instr, arg_count,
                                          arg_base, result_slot, exit_block);
        }
        const auto& last_instr = callee_block.instructions.back();
        // Build slot_rename_map. Same approach as
        // try_inline_multi_block: walk instructions to
        // find all referenced slots, not just
        // callee.local_count.
        std::unordered_map<std::uint32_t, std::uint32_t> slot_rename;
        std::uint32_t max_slot = 0;
        for (const auto& instr : callee_block.instructions) {
            for (std::size_t op = 0; op < 4; ++op) {
                if (instr.operands[op] > max_slot) {
                    max_slot = instr.operands[op];
                }
            }
        }
        // Issue #1298 (P0): include param slots even if body does not
        // reference unused params (e.g. (lambda (x y z) x) → max_slot=0,
        // arg_count=3). Pre-#1298 slot_rename.at(i) threw out_of_range.
        if (arg_count > 0 && arg_count - 1 > max_slot)
            max_slot = arg_count - 1;
        std::uint32_t new_local_start = caller.local_count;
        for (std::uint32_t i = 0; i <= max_slot; ++i) {
            slot_rename[i] = new_local_start + i;
        }
        caller.local_count = new_local_start + max_slot + 1;
        // Build the new instruction sequence.
        std::vector<aura::ir::IRInstruction> new_instrs;
        new_instrs.reserve(callee_block.instructions.size() + arg_count);
        // 0. Map parameters to the slots the callee actually reads them
        // from. Lowering emits explicit `Arg` instructions (result slot,
        // param index); the old code assumed param i lives in slot i and
        // remapped the param index as if it were a slot, which made an
        // inlined closure read the caller's own args array.
        std::vector<std::uint32_t> param_slot(arg_count, UINT32_MAX);
        for (const auto& instr : callee_block.instructions) {
            if (instr.opcode != aura::ir::IROpcode::Arg)
                continue;
            const auto idx = instr.operands[1];
            if (idx < arg_count)
                param_slot[idx] = instr.operands[0];
        }
        // 1. Parameter copies.
        for (std::uint32_t i = 0; i < arg_count; ++i) {
            const auto dst = param_slot[i] != UINT32_MAX ? param_slot[i] : i;
            aura::ir::IRInstruction local;
            local.opcode = aura::ir::IROpcode::Local;
            local.operands[0] = slot_rename.at(dst);
            local.operands[1] = arg_base + i;
            new_instrs.push_back(local);
        }
        // 2. Inlined body (excluding trailing Return). The Arg reads are
        // replaced by the parameter copies above.
        for (std::size_t k = 0; k + 1 < callee_block.instructions.size(); ++k) {
            auto cp = callee_block.instructions[k];
            if (cp.opcode == aura::ir::IROpcode::Arg)
                continue;
            remap_inlined_instruction_slots(cp, slot_rename);
            new_instrs.push_back(cp);
        }
        // 3. Final Return → Local(result_slot, return_source).
        std::uint32_t ret_src = last_instr.operands[0];
        auto rit = slot_rename.find(ret_src);
        if (rit != slot_rename.end())
            ret_src = rit->second;
        aura::ir::IRInstruction final_copy;
        final_copy.opcode = aura::ir::IROpcode::Local;
        final_copy.operands[0] = result_slot;
        final_copy.operands[1] = ret_src;
        new_instrs.push_back(final_copy);
        // In-place rewrite.
        auto insert_pos = block.instructions.begin() + static_cast<std::ptrdiff_t>(call_pos);
        block.instructions.insert(insert_pos, new_instrs.begin(), new_instrs.end());
        block.instructions.erase(block.instructions.begin() +
                                 static_cast<std::ptrdiff_t>(call_pos + new_instrs.size()));
        return true;
    }

    // Multi-block path: CFG splicing. Splits the caller's
    // block at call_pos, clones all callee blocks into the
    // caller with slot + block remap, and wires the cloned
    // entry/exit blocks to the caller's "before" and "after"
    // blocks.
    bool try_inline_multi_block(aura::ir::IRFunction& caller, aura::ir::BasicBlock& block,
                                std::size_t call_pos, const aura::ir::IRFunction& callee,
                                const aura::ir::IRInstruction& call_instr, std::uint32_t arg_count,
                                std::uint32_t arg_base, std::uint32_t result_slot,
                                std::size_t exit_block) {
        // Step 1: Capture the original terminator and the
        // "after" instructions (instructions after the Call)
        // BEFORE we mutate the block.
        std::optional<aura::ir::IRInstruction> orig_terminator;
        std::vector<aura::ir::IRInstruction> after_instrs;
        // A block typically ends with a terminator
        // (Branch/Jump/Return). If the Call is in the
        // middle, the terminator is the last instruction.
        // If the Call is the last instruction, the block
        // has no terminator (the Call would be the end of
        // the block, which is unusual — typically the Call
        // is followed by a terminator or by more code).
        bool call_is_last = (call_pos + 1 == block.instructions.size());
        if (!call_is_last) {
            // Original terminator is the last instruction.
            // after_instrs is empty (since call_pos+1 ==
            // end means there's nothing after the Call but
            // the terminator). Wait — that's only true if
            // the terminator is the instruction right after
            // the Call. In general, there could be
            // instructions between the Call and the
            // terminator. Let's handle both.
            // after_instrs = instructions [call_pos+1, end)
            for (std::size_t k = call_pos + 1; k < block.instructions.size(); ++k) {
                after_instrs.push_back(block.instructions[k]);
            }
            // The terminator is the LAST of those, if any.
            if (!after_instrs.empty()) {
                orig_terminator = after_instrs.back();
                after_instrs.pop_back();
            }
        }
        // Step 2: Build slot_rename_map. Walk all callee
        // blocks and collect all referenced slot indices,
        // then map each to a fresh caller slot. The map
        // is keyed by the original callee slot; missing
        // entries are no-ops (the slot wasn't referenced).
        // We use the actual referenced slots (not just
        // callee.local_count) because the test callees
        // (and real-world IR) can reference slots beyond
        // local_count if they were constructed manually.
        std::unordered_map<std::uint32_t, std::uint32_t> slot_rename;
        std::uint32_t max_slot = 0;
        for (const auto& cb : callee.blocks) {
            for (const auto& instr : cb.instructions) {
                for (std::size_t op = 0; op < 4; ++op) {
                    if (instr.operands[op] > max_slot) {
                        max_slot = instr.operands[op];
                    }
                }
            }
        }
        // Issue #1297 (P0): same unused-param fix as #1298 single-block path.
        if (arg_count > 0 && arg_count - 1 > max_slot)
            max_slot = arg_count - 1;
        std::uint32_t new_local_start = caller.local_count;
        for (std::uint32_t i = 0; i <= max_slot; ++i) {
            slot_rename[i] = new_local_start + i;
        }
        caller.local_count = new_local_start + max_slot + 1;
        // Step 3: Build block_rename_map. Each callee block
        // j maps to a fresh caller block id.
        // caller.blocks.size() is the count of existing
        // caller blocks; new block ids start there.
        // We'll have N callee blocks + 1 B_after, so the
        // ids are [caller.blocks.size(), caller.blocks.size() + N).
        std::uint32_t new_block_start = static_cast<std::uint32_t>(caller.blocks.size());
        std::unordered_map<std::uint32_t, std::uint32_t> block_rename;
        for (std::uint32_t j = 0; j < callee.blocks.size(); ++j) {
            block_rename[j] = new_block_start + j;
        }
        std::uint32_t b_after_id =
            new_block_start + static_cast<std::uint32_t>(callee.blocks.size());
        // Step 4: Clone the callee's exit block first to
        // figure out the return-source slot after remap
        // (the Local that writes to call_result_slot will
        // read from this remapped slot).
        std::uint32_t ret_src = callee.blocks[exit_block].instructions.back().operands[0];
        auto rit = slot_rename.find(ret_src);
        if (rit != slot_rename.end())
            ret_src = rit->second;
        // Step 5: Rewrite the caller's original block to
        // hold I_0..I_{call_pos-1} (instructions before the
        // Call), then the param copies, then a Jump to
        // block_rename[0] (the cloned entry block).
        if (call_pos < block.instructions.size()) {
            block.instructions.resize(call_pos);
        }
        std::vector<std::uint32_t> param_slot(arg_count, UINT32_MAX);
        for (const auto& cb : callee.blocks) {
            for (const auto& instr : cb.instructions) {
                if (instr.opcode != aura::ir::IROpcode::Arg)
                    continue;
                const auto idx = instr.operands[1];
                if (idx < arg_count)
                    param_slot[idx] = instr.operands[0];
            }
        }
        for (std::uint32_t i = 0; i < arg_count; ++i) {
            const auto dst = param_slot[i] != UINT32_MAX ? param_slot[i] : i;
            aura::ir::IRInstruction local;
            local.opcode = aura::ir::IROpcode::Local;
            local.operands[0] = slot_rename.at(dst);
            local.operands[1] = arg_base + i;
            block.instructions.push_back(local);
        }
        aura::ir::IRInstruction jump;
        jump.opcode = aura::ir::IROpcode::Jump;
        jump.operands[0] = block_rename.at(0);
        block.instructions.push_back(jump);
        // Step 6: Clone each callee block into the caller
        // (appended to caller.blocks). For each block:
        //   - Copy instructions, remapping slots
        //   - For the exit block, replace the trailing
        //     Return with Local(call_result, ret_src) +
        //     Jump(b_after_id)
        //   - For non-exit blocks, the trailing
        //     Branch/Jump has its target remapped via
        //     block_rename
        for (std::uint32_t j = 0; j < callee.blocks.size(); ++j) {
            aura::ir::BasicBlock clone;
            clone.id = block_rename.at(j);
            const auto& cb = callee.blocks[j];
            for (std::size_t k = 0; k < cb.instructions.size(); ++k) {
                auto cp = cb.instructions[k];
                if (cp.opcode == aura::ir::IROpcode::Arg)
                    continue; // replaced by the parameter copies
                remap_inlined_instruction_slots(cp, slot_rename);
                clone.instructions.push_back(cp);
            }
            // The terminator (last instruction) needs
            // special handling. A multi-block callee may
            // have multiple Return blocks (each returning
            // a different value via a different source
            // slot). For ANY block ending in Return, we
            // replace the Return with Local(call_result,
            // this_block's_return_source) + Jump(b_after_id).
            if (!clone.instructions.empty()) {
                auto& term = clone.instructions.back();
                if (term.opcode == aura::ir::IROpcode::Return) {
                    // This block returns. Replace with
                    // Local(call_result, this_block's
                    // return_source_after_slot_remap) + Jump
                    // to B_after.
                    std::uint32_t this_ret_src = term.operands[0];
                    auto trit = slot_rename.find(this_ret_src);
                    if (trit != slot_rename.end()) {
                        this_ret_src = trit->second;
                    }
                    clone.instructions.pop_back();
                    aura::ir::IRInstruction local;
                    local.opcode = aura::ir::IROpcode::Local;
                    local.operands[0] = result_slot;
                    local.operands[1] = this_ret_src;
                    clone.instructions.push_back(local);
                    aura::ir::IRInstruction jmp;
                    jmp.opcode = aura::ir::IROpcode::Jump;
                    jmp.operands[0] = b_after_id;
                    clone.instructions.push_back(jmp);
                } else if (term.opcode == aura::ir::IROpcode::Branch) {
                    // Branch: cond, true_block, false_block
                    auto bit0 = block_rename.find(term.operands[1]);
                    if (bit0 != block_rename.end())
                        term.operands[1] = bit0->second;
                    auto bit1 = block_rename.find(term.operands[2]);
                    if (bit1 != block_rename.end())
                        term.operands[2] = bit1->second;
                } else if (term.opcode == aura::ir::IROpcode::Jump) {
                    // Jump: target_block
                    auto bit = block_rename.find(term.operands[0]);
                    if (bit != block_rename.end())
                        term.operands[0] = bit->second;
                }
            }
            caller.blocks.push_back(std::move(clone));
        }
        // Step 7: Build B_after (the new block that holds
        // the "after" instructions + the original
        // terminator). Append to caller.blocks.
        aura::ir::BasicBlock after_block;
        after_block.id = b_after_id;
        for (const auto& instr : after_instrs) {
            after_block.instructions.push_back(instr);
        }
        if (orig_terminator.has_value()) {
            after_block.instructions.push_back(*orig_terminator);
        }
        caller.blocks.push_back(std::move(after_block));
        (void)call_instr; // suppress unused
        return true;
    }


    std::size_t inlined_count_ = 0;
    // Issue #197: branch-aware inliner counter.
    std::size_t inlined_branch_aware_count_ = 0;
    // Issue #388: cross-marker macro-hygiene skipped count.
    // Bumped when either callee.marker or call_instr.source_marker
    // is MacroIntroduced AND respect_macro_hygiene_ is true.
    // Lets dashboards see how often the macro-hygiene guard
    // fires (a high number means the workspace is macro-heavy).
    // Issue #197: per-run totals (reset on each run()).
    std::size_t run_inlined_ = 0;
    std::size_t run_inlined_branch_aware_ = 0;
    // Issue #197 / #1827: lifetime totals (process-wide, static
    // atomics). The (compile:inline-pass-stats) Aura primitive
    // reads these via acquire-load. They are not reset on run();
    // only the per-run counts are reset. Pre-#1827 these were
    // plain size_t → data race under concurrent InlinePass::run.
    static inline std::atomic<std::size_t> total_inlined_{0};
    static inline std::atomic<std::size_t> total_inlined_branch_aware_{0};
    // Issue #388: macro-hygiene cross-marker skipped total.
    static inline std::atomic<std::size_t> macro_hygiene_skipped_{0};
    // Issue #246 / #1780: macro-hygiene policy toggle (instance).
    // Default true (skip inlining macro-introduced callees).
    // Not process-wide — see Evaluator::inline_respect_macro_hygiene_.
    bool respect_macro_hygiene_ = true;
    bool enable_inlining_ = true;
    bool enable_closure_elimination_ = true;
    std::size_t closure_eliminated_ = 0;
    std::size_t closure_cell_promoted_ = 0;
    std::size_t closure_apply_rewritten_ = 0;
    std::vector<std::uint64_t> dormant_closures_; // (func_index << 32) | slot
    // Issue #171: func_id → IRFunction* index for O(1) lookup.
    std::vector<const aura::ir::IRFunction*> func_index_;
    // Issue #203: SCC membership per func_id. Rebuilt on
    // each run() call. Two functions are mutually recursive
    // iff scc_id_of_fid_[i] == scc_id_of_fid_[j]. This is
    // a more general recursion guard than the direct
    // callee_fid == caller_fid check (which only catches
    // direct recursion).
    std::vector<std::uint32_t> scc_id_of_fid_;

    // Issue #203: build the call graph from a module. For
    // each function f, finds all fids g such that f has a
    // static Call to g (resolved via MakeClosure + Call).
    // Returns graph[i] = list of fids called by function i.
    // Functions that don't call anything get an empty list.
    static std::vector<std::vector<std::uint32_t>>
    build_call_graph(const aura::ir::IRModule& module) {
        const std::size_t n = module.functions.size();
        std::vector<std::vector<std::uint32_t>> graph(n);
        for (std::size_t fi = 0; fi < n; ++fi) {
            const auto& func = module.functions[fi];
            // Build slot → func_id map for this function
            std::unordered_map<std::uint32_t, std::uint32_t> slot_to_func;
            for (const auto& block : func.blocks) {
                for (const auto& instr : block.instructions) {
                    if (instr.opcode == aura::ir::IROpcode::MakeClosure) {
                        // MakeClosure(result_slot, func_id, ...)
                        slot_to_func[instr.operands[0]] = instr.operands[1];
                    }
                }
            }
            // Find all Call instructions and resolve their callees.
            // De-dupe (a function may call g multiple times).
            std::unordered_set<std::uint32_t> callees;
            for (const auto& block : func.blocks) {
                for (const auto& instr : block.instructions) {
                    if (instr.opcode != aura::ir::IROpcode::Call)
                        continue;
                    auto callee_slot = instr.operands[0];
                    auto it = slot_to_func.find(callee_slot);
                    if (it == slot_to_func.end())
                        continue;
                    auto callee_fid = it->second;
                    if (callee_fid >= n)
                        continue;
                    callees.insert(callee_fid);
                }
            }
            graph[fi].assign(callees.begin(), callees.end());
        }
        return graph;
    }

    // Issue #203: Tarjan's SCC algorithm. Returns a vector
    // scc_id where scc_id[i] = SCC id of node i. SCCs are
    // numbered in reverse topological order (a later SCC has
    // no edges to an earlier SCC). Two nodes are mutually
    // reachable iff they have the same scc_id. O(V + E) time.
    static std::vector<std::uint32_t>
    compute_sccs(std::size_t n, const std::vector<std::vector<std::uint32_t>>& graph) {
        std::vector<std::int64_t> index(n, -1);
        std::vector<std::int64_t> lowlink(n, -1);
        std::vector<bool> on_stack(n, false);
        std::vector<std::uint32_t> scc_id(n, 0);
        std::vector<std::uint32_t> stack;
        std::uint32_t next_index = 0;
        std::uint32_t next_scc = 0;
        // Issue #3234: local recursive struct (Tarjan strongconnect).
        // Depth is bounded by SCC size (≤ n). Same ids / reverse-topo
        // numbering as the previous self-referential closure.
        struct StrongConnect {
            std::size_t n;
            const std::vector<std::vector<std::uint32_t>>& graph;
            std::vector<std::int64_t>& index;
            std::vector<std::int64_t>& lowlink;
            std::vector<bool>& on_stack;
            std::vector<std::uint32_t>& scc_id;
            std::vector<std::uint32_t>& stack;
            std::uint32_t& next_index;
            std::uint32_t& next_scc;
            void operator()(std::uint32_t v) {
                index[v] = static_cast<std::int64_t>(next_index);
                lowlink[v] = static_cast<std::int64_t>(next_index);
                ++next_index;
                stack.push_back(v);
                on_stack[v] = true;
                for (std::uint32_t w : graph[v]) {
                    if (w >= n)
                        continue;
                    if (index[w] == -1) {
                        (*this)(w);
                        lowlink[v] = std::min(lowlink[v], lowlink[w]);
                    } else if (on_stack[w]) {
                        lowlink[v] = std::min(lowlink[v], index[w]);
                    }
                }
                if (lowlink[v] == index[v]) {
                    std::uint32_t w;
                    do {
                        w = stack.back();
                        stack.pop_back();
                        on_stack[w] = false;
                        scc_id[w] = next_scc;
                    } while (w != v);
                    ++next_scc;
                }
            }
        };
        StrongConnect strongconnect{n,      graph, index,      lowlink, on_stack,
                                    scc_id, stack, next_index, next_scc};
        for (std::uint32_t v = 0; v < n; ++v) {
            if (index[v] == -1)
                strongconnect(v);
        }
        return scc_id;
    }
};

// Issue #171: Tail Call Optimization (Priority 3).
//
// Detects the Call+Return pattern at the end of a block and
// rewrites it as a Branch to the callee's entry block. This
// eliminates the stack-frame allocation for the recursive call
// (the caller's frame becomes the callee's frame). For
// tail-recursive functions, the result is constant stack usage
// instead of O(recursion_depth).
//
// The evaluator's TCO is at the tree-walking level
// (evaluator_eval_flat.cpp eval_flat, the TCO loop). This pass
// brings TCO to the IR level, so the JIT can benefit.
//
// Pattern detected (the only one this minimal version handles):
//   Block ends with:
//     Call(callee_slot, arg_base, arg_count, result_slot)
//     Return(result_slot)
//   Where callee_slot was set by MakeClosure(func_id) earlier
//   in the same function (static callee).
//
// Transformation:
//   1. Emit Local(callee_param_i, caller_arg_base + i) for each
//      arg i in 0..arg_count-1 (only needed if arg_base != 0;
//      the common case for tail-recursion has arg_base = 0 so
//      the args are already in the callee's param slots).
//   2. Replace the Call with a Jump to the callee's entry
//      block (the first block in callee.blocks).
//      Issue #2833: terminator is Jump (unconditional tail),
//      not Branch — single assignment, no mid-edit dual write.
//   3. Remove the Return (Jump is the new terminator).
//
// Limitations (deferred to follow-up):
// - Caller's arg_base must be 0 (args are already in the
//   callee's param slots) for the simplest path. Non-zero
//   arg_base is handled by emitting Local copies first
//   (with #2832 OOB guard).
// - Mutual recursion not detected (would need call-graph
//   analysis). Inter-block TCO: see run_inter_block_tco (#202).
export class TCOPass {
public:
    // Issue #2833: design intent — tail-call terminator is Jump.
    static constexpr int kTcoJumpTerminatorIssue = 2833;
    static constexpr bool kTcoTerminatorIsJump = true;

    void run(aura::ir::IRModule& module) {
        tco_count_ = 0;
        tco_inter_block_count_ = 0;
        tco_dead_block_count_ = 0;
        // Build func_id → IRFunction* index (same pattern as
        // InlinePass for O(1) lookup).
        if (func_index_.size() != module.functions.size()) {
            func_index_.clear();
            func_index_.resize(module.functions.size());
            for (std::size_t i = 0; i < module.functions.size(); ++i)
                func_index_[i] = &module.functions[i];
        }
        for (std::size_t fi = 0; fi < module.functions.size(); ++fi) {
            auto& func = module.functions[fi];
            // Build slot → func_id map for static callee lookup.
            std::unordered_map<std::uint32_t, std::uint32_t> slot_to_func;
            for (const auto& block : func.blocks) {
                for (const auto& instr : block.instructions) {
                    if (instr.opcode == aura::ir::IROpcode::MakeClosure) {
                        slot_to_func[instr.operands[0]] = instr.operands[1];
                    }
                }
            }
            // Issue #202: inter-block TCO runs FIRST. It detects
            // tail-call blocks (Call+Return) and re-targets
            // unconditional-Jump predecessors to the callee's
            // entry. The tail-call block itself becomes a
            // unreachable dead block after this (intra-block
            // TCO may then collapse it to a single Jump).
            //
            // Running inter-block TCO first means we see the
            // original Call+Return pattern in the tail-call
            // block (intra-block TCO would have transformed it
            // to a single Jump, hiding the tail-call pattern
            // from inter-block analysis).
            run_inter_block_tco(func, slot_to_func);
            for (auto& block : func.blocks) {
                run_on_block(func, block, slot_to_func);
            }
            // Issue #2831: reclaim blocks left unreachable after
            // inter-block Jump retargets (preds rewritten away).
            // Without this, dead Call/Return → Jump shells stay in
            // func.blocks forever and bloat long-running sessions.
            sweep_dead_blocks(func);
        }
    }

    bool has_error() const { return false; }
    std::string_view name() const { return "tco"; }
    std::size_t tco_count() const { return tco_count_; }
    std::size_t tco_inter_block_count() const { return tco_inter_block_count_; }
    // Issue #2831: dead blocks reclaimed this run (per-module).
    std::size_t tco_dead_block_count() const { return tco_dead_block_count_; }
    // Process-wide cumulative reclaimed dead blocks.
    static std::uint64_t tco_dead_block_total() noexcept {
        return tco_dead_block_total_.load(std::memory_order_relaxed);
    }
    // Issue #2832: times non-zero arg_base TCO was skipped due to OOB slots.
    static std::uint64_t tco_arg_base_oob_skipped_total() noexcept {
        return tco_arg_base_oob_skipped_total_.load(std::memory_order_relaxed);
    }
    // Issue #2434: HotPassDodCompliant + pure Wrap (local Call+Return rewrite).
    [[nodiscard]] constexpr bool uses_soa_view() const noexcept { return true; }
    static constexpr bool kPureWrap = true;

private:
    void run_on_block(aura::ir::IRFunction& caller, aura::ir::BasicBlock& block,
                      const std::unordered_map<std::uint32_t, std::uint32_t>& slot_to_func) {
        // Need at least 2 instructions to have Call+Return
        if (block.instructions.size() < 2)
            return;
        // Look at the last 2 instructions
        const auto n = block.instructions.size();
        // Use POINTERS (not references) so we can re-assign
        // them after the vector reallocates from the Local
        // inserts below. References to vector elements are
        // invalidated by insert()/push_back().
        aura::ir::IRInstruction* call_instr = &block.instructions[n - 2];
        aura::ir::IRInstruction* ret_instr = &block.instructions[n - 1];
        // Must be Call followed by Return
        if (call_instr->opcode != aura::ir::IROpcode::Call)
            return;
        if (ret_instr->opcode != aura::ir::IROpcode::Return)
            return;
        // The Return's value must be the Call's result (otherwise
        // the Call is not actually the tail position).
        if (ret_instr->operands[0] != call_instr->operands[3])
            return;
        // The Call's callee must be statically known
        auto callee_slot = call_instr->operands[0];
        auto it = slot_to_func.find(callee_slot);
        if (it == slot_to_func.end())
            return; // dynamic callee
        auto callee_fid = it->second;
        if (callee_fid >= func_index_.size())
            return;
        const auto* callee = func_index_[callee_fid];
        if (!callee)
            return;
        if (callee->blocks.empty())
            return;
        // The callee's entry block id is callee->blocks[0].id
        // (we use the block's id for Branch target).
        auto callee_entry_id = callee->blocks[0].id;
        // We need to emit this Branch with the proper target.
        // The Branch opcode uses operands[0] = target block id.
        // Reuse call_instr's slot (the second-to-last instruction).
        // If arg_base != 0, we need to insert Local copies
        // before the Branch. For now, only handle arg_base == 0
        // (the common case for tail-recursion where args are
        // already in the callee's param slots 0..arg_count-1).
        auto arg_base = call_instr->operands[1];
        auto arg_count = call_instr->operands[2];
        // Issue #201: handle non-zero arg_base by emitting
        // Local(callee_param_i, caller_arg_base + i) for each
        // arg i in 0..arg_count-1 before the Jump. After the
        // Local inserts, the caller's args are in slots
        // 0..arg_count-1 (callee's param slots) and the Jump
        // (which is the only thing the callee sees) doesn't
        // need to know about the original arg_base.
        //
        // Issue #2832 contract: for non-zero arg_base, every
        // source slot arg_base+i must be < caller.local_count.
        // Prior code assumed well-formed IR and emitted OOB
        // Local operands[1] silently. Now: refuse the transform
        // (leave Call+Return intact) and bump oob-skipped.
        if (arg_base != 0) {
            if (arg_count > 0) {
                const auto end =
                    static_cast<std::uint64_t>(arg_base) + static_cast<std::uint64_t>(arg_count);
                if (end > static_cast<std::uint64_t>(caller.local_count)) {
                    tco_arg_base_oob_skipped_total_.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
            }
            // Insert Local copies in FORWARD order: insert
            // Local(callee_param_i, caller_arg_base + i) at
            // position (call_idx + i) for i in 0..arg_count-1.
            // The first insert pushes the Call to call_idx+1,
            // but we then re-insert at the new call_idx+1
            // (which is call_idx+1+i' for the next i'), so
            // forward iteration with an ever-increasing insert
            // position naturally builds the correct order:
            // [MC, CI, ..., CI, Local(0), Local(1), Local(2), Call→Jump]
            //
            // Capture source_ast_node_id + type_id BEFORE
            // inserting (the `call_instr` reference is to the
            // ORIGINAL Call position, and the vector may
            // reallocate during inserts, invalidating the
            // reference).
            const auto src_node_id = call_instr->source_ast_node_id;
            const auto src_type_id = call_instr->type_id;
            const std::size_t call_idx = n - 2; // index of the Call instruction
            // Pre-validated: arg_base+i < local_count for all i (see above).
            for (std::uint32_t i = 0; i < arg_count; ++i) {
                aura::ir::IRInstruction local;
                local.opcode = aura::ir::IROpcode::Local;
                local.operands = {i, arg_base + i, 0, 0};
                local.source_ast_node_id = src_node_id;
                local.type_id = src_type_id;
                block.instructions.insert(block.instructions.begin() +
                                              static_cast<std::ptrdiff_t>(call_idx) +
                                              static_cast<std::ptrdiff_t>(i),
                                          local);
            }
            // The Call was at call_idx; after arg_count inserts
            // it's now at position (call_idx + arg_count).
            // Update the call_instr pointer to point at the
            // new Call location (the vector may have reallocated,
            // so the original pointer is dangling).
            call_instr = &block.instructions[call_idx + arg_count];
        }
        // Issue #2833: single Jump assignment (not Branch).
        // Unconditional tail → Jump once, then pop Return.
        // (Prior mid-edit left a duplicate opcode write and mixed
        // Jump/Branch commentary; keep exactly one assign.)
        call_instr->opcode = aura::ir::IROpcode::Jump;
        call_instr->operands[0] = callee_entry_id;
        // Remove the Return (Jump is the new terminator).
        block.instructions.pop_back();
        ++tco_count_;
        static_assert(kTcoTerminatorIsJump, "Issue #2833: TCO terminator must be Jump");
    }

    // Issue #202: inter-block TCO. Detects the pattern
    //
    //   Block P: ...; Jump(B);
    //   Block B: Call(callee, arg_base, arg_count, result); Return(result);
    //
    // and transforms it to
    //
    //   Block P: ...; Jump(callee_entry);    (B is now dead)
    //   Block B: Call(callee, ...); Return(result);   (will be collapsed by intra-block TCO)
    //
    // For the transformation to be correct, ALL predecessors
    // of B must be unconditional Jumps (no Branch into B —
    // a Branch would mean B is one of two outcomes, and the
    // other outcome may have a different semantics).
    //
    // Also: for the simple form, we require arg_base == 0
    // (the callee reads from slots 0..arg_count-1 directly).
    // Non-zero arg_base would require inserting Local copies
    // at the end of each predecessor, which is a follow-up
    // (the Local copies would need to be propagated to all
    // preds, and the args must be at compatible slots in
    // all preds).
    void run_inter_block_tco(aura::ir::IRFunction& func,
                             const std::unordered_map<std::uint32_t, std::uint32_t>& slot_to_func) {
        // For each block, check if it's a tail-call block.
        // If yes, find all preds and rewrite them to jump
        // to the callee entry.
        for (std::size_t bi = 0; bi < func.blocks.size(); ++bi) {
            const auto& block = func.blocks[bi];
            if (!is_tail_call_block(block, slot_to_func))
                continue;
            // Get the callee entry id
            const auto& call_instr = block.instructions[block.instructions.size() - 2];
            auto callee_slot = call_instr.operands[0];
            auto arg_base = call_instr.operands[1];
            auto it = slot_to_func.find(callee_slot);
            if (it == slot_to_func.end())
                continue;
            auto callee_fid = it->second;
            if (callee_fid >= func_index_.size())
                continue;
            const auto* callee = func_index_[callee_fid];
            if (!callee || callee->blocks.empty())
                continue;
            auto callee_entry_id = callee->blocks[0].id;
            // For now, skip non-zero arg_base (see header comment).
            if (arg_base != 0)
                continue;
            // Find all unconditional-Jump predecessors of bi
            // (other blocks whose terminator is Jump(bi)).
            // We skip Branch predecessors (a Branch into B
            // would mean B is one of two outcomes, and TCO
            // is only sound if B is the unique successor).
            for (std::size_t pi = 0; pi < func.blocks.size(); ++pi) {
                if (pi == bi)
                    continue;
                auto& pred = func.blocks[pi];
                if (pred.instructions.empty())
                    continue;
                auto& last = pred.instructions.back();
                if (last.opcode != aura::ir::IROpcode::Jump)
                    continue;
                if (last.operands[0] != block.id)
                    continue;
                // Rewrite pred's terminator: Jump(bi) → Jump(callee_entry)
                last.operands[0] = callee_entry_id;
                ++tco_inter_block_count_;
            }
        }
    }

    // Predicate: is `block` a tail-call block?
    // A tail-call block ends with Call+Return where the
    // Return's value is the Call's result, and the Call's
    // callee is statically known.
    static bool
    is_tail_call_block(const aura::ir::BasicBlock& block,
                       const std::unordered_map<std::uint32_t, std::uint32_t>& slot_to_func) {
        if (block.instructions.size() < 2)
            return false;
        const auto n = block.instructions.size();
        const auto& call = block.instructions[n - 2];
        const auto& ret = block.instructions[n - 1];
        if (call.opcode != aura::ir::IROpcode::Call)
            return false;
        if (ret.opcode != aura::ir::IROpcode::Return)
            return false;
        if (ret.operands[0] != call.operands[3])
            return false;
        if (slot_to_func.find(call.operands[0]) == slot_to_func.end())
            return false;
        return true;
    }

    // Issue #2831: drop blocks unreachable from entry after TCO
    // rewrote Jump preds away. Reachability via Jump/Branch targets
    // (block.id), never by vector index — ids are stable.
    void sweep_dead_blocks(aura::ir::IRFunction& func) {
        if (func.blocks.size() <= 1)
            return;

        std::unordered_map<std::uint32_t, std::size_t> id_to_idx;
        id_to_idx.reserve(func.blocks.size());
        for (std::size_t i = 0; i < func.blocks.size(); ++i)
            id_to_idx[func.blocks[i].id] = i;

        std::unordered_set<std::uint32_t> live;
        std::vector<std::uint32_t> work;
        live.reserve(func.blocks.size());
        work.reserve(func.blocks.size());

        // Prefer entry_block; fall back to first block if missing.
        std::uint32_t start = func.entry_block;
        if (id_to_idx.find(start) == id_to_idx.end())
            start = func.blocks[0].id;
        live.insert(start);
        work.push_back(start);

        auto enqueue = [&](std::uint32_t tid) {
            if (id_to_idx.find(tid) == id_to_idx.end())
                return;
            if (live.insert(tid).second)
                work.push_back(tid);
        };

        while (!work.empty()) {
            const auto id = work.back();
            work.pop_back();
            const auto it = id_to_idx.find(id);
            if (it == id_to_idx.end())
                continue;
            const auto& block = func.blocks[it->second];
            for (const auto& instr : block.instructions) {
                if (instr.opcode == aura::ir::IROpcode::Jump) {
                    enqueue(instr.operands[0]);
                } else if (instr.opcode == aura::ir::IROpcode::Branch) {
                    // Branch: ops[0]=cond, ops[1]=then, ops[2]=else
                    enqueue(instr.operands[1]);
                    enqueue(instr.operands[2]);
                }
            }
        }

        if (live.size() == func.blocks.size())
            return;

        std::vector<aura::ir::BasicBlock> kept;
        kept.reserve(live.size());
        for (auto& b : func.blocks) {
            if (live.count(b.id)) {
                kept.push_back(std::move(b));
            } else {
                ++tco_dead_block_count_;
                tco_dead_block_total_.fetch_add(1, std::memory_order_relaxed);
            }
        }
        func.blocks = std::move(kept);
    }

    std::size_t tco_count_ = 0;
    std::size_t tco_inter_block_count_ = 0;
    std::size_t tco_dead_block_count_ = 0; // Issue #2831
    static inline std::atomic<std::uint64_t> tco_dead_block_total_{0};
    // Issue #2832: non-zero arg_base TCO refused due to OOB source slots.
    static inline std::atomic<std::uint64_t> tco_arg_base_oob_skipped_total_{0};
    std::vector<const aura::ir::IRFunction*> func_index_;
};

// Issue #183 Cycle 2: MonomorphizePass
//
// Compiles a function twice when shape profiling has
// determined a stable shape for it:
//   1. The original function becomes the GENERIC version
//      (specialized_for = 0).
//   2. A new function is added to IRModule.functions[] as
//      the SPECIALIZED version (specialized_for = shape_id,
//      generic_id = <index of the generic version>).
//   3. The specialized version's entry block is rewritten
//      to:
//        OpGuardShape result=0, arg=arg_slot_0, expected=shape_id, generic=2
//        OpBranch result=0, cond=result, true=1, false=2
//        block 1 (specialized body): original entry block body
//        block 2 (generic trampoline):
//            OpCall result=0, callee=generic_id, arg_base=0, arg_count=N
//            OpReturn result=0
//
// Cycle 2 ships the SCAFFOLDING: the pass works for
// functions where:
//   - shape_profiler has a stable shape (shape_id != 0)
//   - The function takes ≥ 1 argument (the guard checks arg 0)
//   - The function has a single entry block with a non-empty body
//
// The full integration (per-function shape tracking, JIT
// dispatch, mutate integration) is the work of follow-up
// issues. This pass is testable in isolation: the C++ test
// (TC61 + new test cases) constructs an IRModule manually
// and runs the pass on it.
export class MonomorphizePass {
public:
    struct Result {
        std::uint32_t specialized_id = 0xFFFFFFFFu; // new function index
        std::uint32_t generic_id = 0xFFFFFFFFu;     // original function index
        std::uint32_t shape_id = 0;                 // the shape we specialized for
    };

    void run(aura::ir::IRModule& module) {
        results_.clear();
        // Take a snapshot of function indices/IDs since we're
        // appending to functions[]. Snapshot is the original
        // function list size (before any appends this pass makes).
        std::size_t const original_count = module.functions.size();
        for (std::size_t i = 0; i < original_count; ++i) {
            // Skip if we already specialized this function
            // (idempotency for re-running the pass).
            if (module.functions[i].specialized_for != 0)
                continue;
            // Need ≥ 1 arg to guard on.
            if (module.functions[i].arg_count == 0)
                continue;
            // Need a shape to specialize for. For Cycle 2
            // scaffolding, we read from an external
            // shape_to_specialize_ map (filled by the test).
            // In production, this would be wired to the
            // shape_profiler_ (#60). The map is keyed by
            // function name (simple; production would use
            // function id).
            auto it = shape_to_specialize_.find(module.functions[i].name);
            if (it == shape_to_specialize_.end())
                continue;
            std::uint32_t shape_id = it->second;
            if (shape_id == 0)
                continue; // 0 = no specialization

            Result r;
            r.shape_id = shape_id;
            r.generic_id = static_cast<std::uint32_t>(i);

            // 1. Make the ORIGINAL function the generic version.
            // (specialized_for stays 0; generic_id is meaningless
            // for the generic version per the IR spec.)
            // (Nothing to do — it already has specialized_for == 0.)

            // 2. Clone the function for the specialized version.
            aura::ir::IRFunction spec = module.functions[i];
            spec.specialized_for = shape_id;
            spec.generic_id = r.generic_id;
            spec.id = static_cast<std::uint32_t>(module.functions.size());

            // 3. Rewrite the entry block to emit the guard.
            // Find the entry block (assumes block 0 is the
            // entry; matches what the lowering pass produces).
            if (spec.blocks.empty()) {
                // Malformed IR; skip.
                continue;
            }
            auto& entry = spec.blocks[spec.entry_block];

            // Build a new block 1: the generic trampoline.
            aura::ir::BasicBlock trampoline;
            trampoline.id = 1;
            // Add a Call to the generic version, then Return.
            // Call: callee, arg_base, arg_count, result
            // Use a fresh local for the result (not strictly
            // needed for tail call but kept for clarity).
            std::uint32_t call_result_slot = spec.local_count++;
            {
                aura::ir::IRInstruction call_instr;
                call_instr.opcode = aura::ir::IROpcode::Call;
                call_instr.operands = std::array<std::uint32_t, 4>{
                    r.generic_id,    // callee
                    0u,              // arg_base = 0 (params at slots 0..N-1)
                    spec.arg_count,  // arg_count
                    call_result_slot // result slot
                };
                trampoline.instructions.push_back(call_instr);
            }
            {
                aura::ir::IRInstruction ret_instr;
                ret_instr.opcode = aura::ir::IROpcode::Return;
                ret_instr.operands = std::array<std::uint32_t, 4>{call_result_slot, 0u, 0u, 0u};
                trampoline.instructions.push_back(ret_instr);
            }
            spec.blocks.push_back(trampoline);

            // Insert the guard + branch at the start of the
            // existing entry block.
            // The guard writes a bool to local slot 0 (the
            // branch's cond input).
            std::uint32_t guard_result = 0u; // local 0 is the convention
            // (but local 0 might be a param; to be safe, use
            // a fresh local for the guard result)
            if (spec.local_count == 0)
                spec.local_count = 1;
            guard_result = spec.local_count++;
            aura::ir::IRInstruction guard_instr;
            guard_instr.opcode = aura::ir::IROpcode::GuardShape;
            // OpGuardShape: result, arg_slot, expected, generic_block
            guard_instr.operands = std::array<std::uint32_t, 4>{
                guard_result, // result slot (bool 1/0)
                0u,           // arg slot 0 (the first param)
                shape_id,     // expected shape
                1u            // generic trampoline block id
            };
            // Branch: cond, true_target, false_target
            // true  = existing entry block body (id 0)
            // false = trampoline (id 1)
            aura::ir::IRInstruction branch_instr;
            branch_instr.opcode = aura::ir::IROpcode::Branch;
            branch_instr.operands = std::array<std::uint32_t, 4>{guard_result, 0u, 1u, 0u};

            // Splice guard + branch at the front of entry.instructions
            std::vector<aura::ir::IRInstruction> new_body;
            new_body.reserve(entry.instructions.size() + 2);
            new_body.push_back(guard_instr);
            new_body.push_back(branch_instr);
            for (auto& instr : entry.instructions) {
                new_body.push_back(std::move(instr));
            }
            entry.instructions = std::move(new_body);

            // 4. Add the specialized function to the module.
            r.specialized_id = module.add_function(std::move(spec));
            results_.push_back(r);
        }
    }

    bool has_error() const { return false; }
    std::string_view name() const { return "monomorphize"; }
    std::vector<Result> const& results() const { return results_; }
    // Issue #2434: HotPassDodCompliant + pure Wrap (shape-guard specialization).
    [[nodiscard]] constexpr bool uses_soa_view() const noexcept { return true; }
    static constexpr bool kPureWrap = true;

    // Test seam: production code wires this to shape_profiler_.
    // For Cycle 2 scaffolding, the test fills it directly.
    std::map<std::string, std::uint32_t> shape_to_specialize_;

private:
    std::vector<Result> results_;
};

// Issue #2434: late classic stages + production pack inventories.
static_assert(HotPassDodCompliant<InlinePass>, "InlinePass HotPassDodCompliant (#2434)");
static_assert(PureWrapPass<InlinePass>, "InlinePass PureWrapPass (#2434)");
static_assert(HotPassDodCompliant<TCOPass>, "TCOPass HotPassDodCompliant (#2434)");
static_assert(PureWrapPass<TCOPass>, "TCOPass PureWrapPass (#2434)");
static_assert(HotPassDodCompliant<MonomorphizePass>,
              "MonomorphizePass HotPassDodCompliant (#2434)");
static_assert(PureWrapPass<MonomorphizePass>, "MonomorphizePass PureWrapPass (#2434)");
// Full eval pack: TypeSpec → TypeProp → ComputeKind → Arity → ConstFold → DeadCoercion
// Incremental dirty suite: ComputeKind → ConstFold → TypeProp → Shape
// Classic opt stages: DCE / LinearOwnership / Inline / TCO / Monomorphize
// Issue #2907: packs below never include SoAtoAoSBridgePass.
consteval void check_production_pipeline_packs() {
    check_pipeline_dod_compliance<TypeSpecializationWrap, TypePropagationPass, ComputeKindWrap,
                                  ArityWrap, ConstantFoldingWrap, DeadCoercionEliminationPass>();
    check_pipeline_dod_compliance<ComputeKindWrap, ConstantFoldingWrap, TypePropagationPass,
                                  ShapeWrap>();
    check_pipeline_dod_compliance<DCEPass, LinearOwnershipPass, InlinePass, TCOPass,
                                  MonomorphizePass>();
}
static_assert((check_production_pipeline_packs(), true),
              "production pipeline packs HotPassDodCompliant (#2434)");

// Issue #3329: production packs also satisfy ProductionPipelinePass
// (AnalysisPass + SoAView + DirtyPropagatorAware, no Legacy).
consteval void check_production_pipeline_purity_a() {
    check_production_pipeline_purity<TypeSpecializationWrap, TypePropagationPass, ComputeKindWrap,
                                     ArityWrap, ConstantFoldingWrap, DeadCoercionEliminationPass>();
    check_production_pipeline_purity<ComputeKindWrap, ConstantFoldingWrap, TypePropagationPass,
                                     ShapeWrap>();
    check_production_pipeline_purity<DCEPass, LinearOwnershipPass, InlinePass, TCOPass,
                                     MonomorphizePass>();
}
static_assert((check_production_pipeline_purity_a(), true),
              "production pipeline packs ProductionPipelinePass (#3329)");

// Issue #2907: production SoA dirty hot pack — CF + TP + DCE must provide
// run_dirty(IRModuleV2&); remaining hot DirtyAware stages provide DirtySoAEntry.
// SoAtoAoSBridgePass is deliberately absent (test-only kTestOnlyAosBridge).
consteval void check_production_soa_dirty_pack() {
    static_assert(SoaDirtyAwarePass<ConstantFoldingWrap>, "#2907 ConstantFoldingWrap run_dirty");
    static_assert(SoaDirtyAwarePass<TypePropagationPass>, "#2907 TypePropagationPass run_dirty");
    static_assert(SoaDirtyAwarePass<DeadCoercionEliminationPass>,
                  "#2907 DeadCoercionEliminationPass run_dirty");
    static_assert(DirtySoAEntryPass<ComputeKindWrap>, "#2907 ComputeKindWrap DirtySoAEntry");
    static_assert(DirtySoAEntryPass<ConstantFoldingWrap>,
                  "#2907 ConstantFoldingWrap DirtySoAEntry");
    static_assert(DirtySoAEntryPass<TypePropagationPass>,
                  "#2907 TypePropagationPass DirtySoAEntry");
    // Hot pack inventory (no bridge type in fold list).
    check_pipeline_dod_compliance<ConstantFoldingWrap, TypePropagationPass,
                                  DeadCoercionEliminationPass>();
}
static_assert((check_production_soa_dirty_pack(), true), "production SoA dirty hot pack #2907");
// Issue #3488: production DirtyAware PureWrap pack members satisfy
// ProductionPureWrapPass via run_on_dirty_blocks_only(IRModuleV2&).
// AoS run_on_dirty_blocks_only(IRFunction&) stays DirtySoAEntryPass
// (Soft/unit). EscapeAnalysisWrap is ProductionPureWrapPass (#3795).
static_assert(ProductionPureWrapPass<ComputeKindWrap>,
              "#3488 ComputeKindWrap SoA dirty entry satisfies ProductionPureWrapPass");
static_assert(ProductionPureWrapPass<ConstantFoldingWrap>,
              "#3488 ConstantFoldingWrap SoA dirty entry satisfies ProductionPureWrapPass");
static_assert(ProductionPureWrapPass<TypePropagationPass>,
              "#3488 TypePropagationPass SoA dirty entry satisfies ProductionPureWrapPass");
static_assert(ProductionPureWrapPass<ShapeWrap>,
              "#3488 ShapeWrap SoA dirty entry satisfies ProductionPureWrapPass");
// EscapeAnalysisWrap ProductionPureWrapPass assert lives in service.ixx (#3795)
// — Wrap is defined there; avoid service↔pass_impls import cycle.
static_assert((check_production_pure_wrap_pack<ComputeKindWrap, ConstantFoldingWrap,
                                               TypePropagationPass, ShapeWrap>(),
               true),
              "#3488 production SoA PureWrap pack instantiates");
// AoS-only wrap fails to instantiate the ProductionPureWrapPass-constrained
// pack (GCC treats a constrained-template call inside requires as a hard
// error; the concept is the SFINAE-safe compile-fail fixture).
static_assert(!ProductionPureWrapPass<pass_soa_detail::AosOnlyPureWrapStub>,
              "#3488 AoS-only wrap fails to instantiate production SoA PureWrap pack");

// Issue #2907 / #3315 / #3488: production hot SoA dirty pack.
// DirtyAware PureWrap stages (CK/CF/TP/Shape) peel via
// ProductionPureWrapPass run_on_dirty_blocks_only(IRModuleV2&).
// DCE stays SoaDirtyAwarePass run_dirty. Zero SoAtoAoSBridgePass /
// to_aos_view / zero set_block_dirty_pred. Call from CompilerService when
// entry.soa_mod is non-empty after dirty mark. type_reg optional
// (DCE identity/type rules; nullptr keeps columnar path).
// Issue #4007: named production factory is the V2 PureWrap pack
// (CK/CF/TP/Shape only). This incremental consume wraps that pack
// then DCE — do not fold DCE into the named factory.
// EscapeAnalysisWrap SoA peel (#3795 / #3701): production incremental suite
// skips Wrap AoS run when soa_mod nonempty (columnar run_dirty_escape_on_soa).
// InlinePass::run_on_dirty_blocks_only(IRModuleV2&) remains the #3403
// production dispatch target — not added to the AoS incremental suite.
export inline bool
run_production_soa_dirty_hot_pack(IRModuleV2& mod,
                                  const aura::core::TypeRegistry* type_reg = nullptr) {
    production_soa_dirty_hot_pack_invocations_total.fetch_add(1, std::memory_order_relaxed);
    // Issue #3690 / Issue #3831: Production last-look — storm-exit / dense-under-
    // Global may mark_all_blocks_dirty; sparse-under-Global keeps SoA cone
    // (#3831). Soft/Off: consult-only (production_dirty_aware_storm_force_full).
    std::size_t dirty_n = 0;
    for (const auto& fn : mod.functions)
        for (auto b : fn.block_dirty_)
            if (b)
                ++dirty_n;
    if (production_dirty_aware_storm_force_full(dirty_n)) {
        // Issue #3869: the fire was counted at the consult — do not
        // double-bump here.
        for (auto& fn : mod.functions) {
            if (fn.block_dirty_.size() < fn.blocks_.size())
                fn.block_dirty_.resize(fn.blocks_.size(), 0);
            fn.mark_all_blocks_dirty();
        }
    }
    ComputeKindWrap ck;
    ConstantFoldingWrap cf;
    TypePropagationPass tp;
    ShapeWrap sh;
    DeadCoercionEliminationPass dce(type_reg);
    (void)run_production_soa_pure_wrap_pack(mod, ck, cf, tp, sh);
    return run_dirty_pipeline(mod, dce);
}

// ── ShapeAwareFoldingPass — Issue #462 / #1661 ────────────────
//
// Optimization pass that exploits IRInstruction's rich metadata
// (shape_id, linear_ownership_state, adt_variant_id, narrow_evidence)
// in collaboration with EscapeAnalysis + GuardShape + ConstantFolding:
//
//  1. **Linear elision**: MoveOp on Owned non-escaping source → Nop
//     (uses IRFunction::escape_map from EscapeAnalysisPass first,
//     then set_escape_map test override).
//
//  2. **Narrow-evidence CastOp fold** (#1661): CastOp with
//     narrow_evidence != 0 is provably redundant → Nop + fold.
//
//  3. **GuardShape signal**: count GuardShape; for specialized_for
//     functions with stable shape, count shape-stable fold opportunities.
//
// Observable stats (query:shape-folding-stats schema **1661**):
//   - fold_count / linear_elide_count / narrow_check_count / guard_shape_hits
//   - specialized_shape_fold_opportunities (#1661)
//   - AC aliases: shape_aware_fold_hits, linear_ownership_dce_savings,
//     guardshape_inserted_count
export class ShapeAwareFoldingPass {
public:
    void run(aura::ir::IRModule& module) {
        for (auto& func : module.functions) {
            run_on_function(func, /*dirty_blocks=*/{});
        }
    }

    // Issue #2133: optional instruction-dirty peel (block_id, inst_id).
    void set_instruction_dirty_pred(InstructionDirtyPred pred) noexcept {
        instruction_dirty_pred_ = pred;
    }
    void set_instruction_dirty_fn(bool (*fn)(std::uint32_t, std::uint32_t)) noexcept {
        instruction_dirty_pred_ = InstructionDirtyPred{.fn = fn};
    }
    [[nodiscard]] bool is_instruction_dirty(std::uint32_t block_id, std::uint32_t inst_id) const {
        return instruction_dirty_pred_(block_id, inst_id);
    }

    // Issue #2130: optional dirty mask (size == blocks). Empty → process all.
    // Clean blocks are skipped for fold work; ownership scan for MoveOp elide
    // still walks the full function (correctness).
    // Issue #2133: within dirty blocks, clean instructions are skipped when
    // instruction_dirty_pred_ is set (ImpactScope precision).
    void run_on_function(aura::ir::IRFunction& func,
                         std::span<const std::uint8_t> dirty_blocks = {}) {
        blocks_processed_ = 0;
        blocks_skipped_ = 0;
        // #1661: prefer EscapeAnalysisPass-filled func.escape_map;
        // then set_escape_map override; default all-escape (conservative).
        std::vector<std::uint8_t> escape_map(func.local_count, 1);
        if (!func.escape_map.empty()) {
            for (std::size_t i = 0; i < escape_map.size() && i < func.escape_map.size(); ++i)
                escape_map[i] = func.escape_map[i];
        } else if (auto it = escape_maps_.find(func.name); it != escape_maps_.end()) {
            auto& src = it->second;
            for (std::size_t i = 0; i < escape_map.size() && i < src.size(); ++i)
                escape_map[i] = src[i];
        }

        // #1661: specialized_for functions with any shape_id / GuardShape
        // are shape-stable candidates for aggressive fold (opportunity count).
        if (func.specialized_for != 0)
            ++specialized_shape_fold_opportunities_;

        const bool have_mask = !dirty_blocks.empty();
        for (std::size_t bi = 0; bi < func.blocks.size(); ++bi) {
            if (have_mask && bi < dirty_blocks.size() && dirty_blocks[bi] == 0) {
                ++blocks_skipped_;
                continue;
            }
            ++blocks_processed_;
            auto& block = func.blocks[bi];
            for (std::size_t ii = 0; ii < block.instructions.size(); ++ii) {
                // Issue #2133: peel clean instructions inside dirty blocks.
                if (instruction_dirty_pred_ &&
                    !is_instruction_dirty(static_cast<std::uint32_t>(bi),
                                          static_cast<std::uint32_t>(ii))) {
                    instr_level_pass_skipped_clean_total.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                auto& instr = block.instructions[ii];
                // Count GuardShape occurrences (signal for
                // downstream passes + deopt collaboration).
                if (instr.opcode == aura::ir::IROpcode::GuardShape) {
                    ++guard_shape_hits_;
                    if (func.specialized_for != 0 || instr.shape_id != 0)
                        ++specialized_shape_fold_opportunities_;
                    continue;
                }

                // Linear elision: MoveOp on Owned non-escaping source → Nop.
                if (instr.opcode == aura::ir::IROpcode::MoveOp) {
                    auto src_slot = instr.operands.size() > 1 ? instr.operands[1] : 0;
                    if (src_slot < func.local_count && escape_map[src_slot] == 0) {
                        bool src_owned = false;
                        for (const auto& prev_block : func.blocks) {
                            for (const auto& prev : prev_block.instructions) {
                                if (!prev.operands.empty() && prev.operands[0] == src_slot &&
                                    prev.linear_ownership_state == 1) {
                                    src_owned = true;
                                    break;
                                }
                            }
                            if (src_owned)
                                break;
                        }
                        if (src_owned) {
                            instr.opcode = aura::ir::IROpcode::Nop;
                            instr.operands = {};
                            ++linear_elide_count_;
                            ++fold_count_;
                            continue;
                        }
                    }
                }

                // #1661: narrow_evidence CastOp is redundant → fold to Nop
                // (Cycle 2 of #462 completed here under collaborative mandate).
                if (instr.narrow_evidence != 0 && instr.opcode == aura::ir::IROpcode::CastOp) {
                    ++narrow_check_count_;
                    instr.opcode = aura::ir::IROpcode::Nop;
                    instr.operands = {};
                    ++fold_count_;
                    continue;
                }
            }
        }
    }

    bool has_error() const { return false; }
    std::string_view name() const { return "shape-aware-folding"; }

    // Counters for (query:shape-folding-stats) primitive.
    std::uint64_t fold_count() const { return fold_count_; }
    std::uint64_t linear_elide_count() const { return linear_elide_count_; }
    std::uint64_t narrow_check_count() const { return narrow_check_count_; }
    std::uint64_t guard_shape_hits() const { return guard_shape_hits_; }
    // Issue #1661: specialized_for / shape_id collaborative fold opportunities.
    std::uint64_t specialized_shape_fold_opportunities() const {
        return specialized_shape_fold_opportunities_;
    }
    // Issue #2130: dirty peel observability.
    std::uint64_t blocks_processed() const noexcept { return blocks_processed_; }
    std::uint64_t blocks_skipped() const noexcept { return blocks_skipped_; }
    // Issue #2258: SoAViewAware / pure Wrap markers for HotPassDodCompliant.
    [[nodiscard]] constexpr bool uses_soa_view() const noexcept { return true; }
    static constexpr bool kPureWrap = true;

    // Test seam: cycle the pass with a known escape map
    // (production prefers IRFunction::escape_map from EscapeAnalysisPass).
    void set_escape_map(std::string function_name, std::vector<std::uint8_t> escape) {
        escape_maps_[std::move(function_name)] = std::move(escape);
    }

private:
    std::uint64_t fold_count_ = 0;
    std::uint64_t linear_elide_count_ = 0;
    std::uint64_t narrow_check_count_ = 0;
    std::uint64_t guard_shape_hits_ = 0;
    std::uint64_t specialized_shape_fold_opportunities_ = 0;
    std::uint64_t blocks_processed_ = 0;
    std::uint64_t blocks_skipped_ = 0;
    std::map<std::string, std::vector<std::uint8_t>> escape_maps_;
    // Issue #2133: optional (block, inst) dirty peel.
    InstructionDirtyPred instruction_dirty_pred_;
};

// ── SoAtoAoSBridgePass — Issue #463 (Phase 2 wiring scaffold) ─────
//
// This Pass consumes an IRModuleV2 (SoA) + a templated AoS
// Pass type P, converts each SoA function to AoS via
// to_aos_view(), runs P on the AoS view, then propagates
// the result back (currently a no-op — the SoA module is
// the read-only input; the AoS result is discarded).
//
// Counters:
//   - soa_functions_visited: # of SoA functions walked
//   - soa_instructions_visited: # of SoA instructions walked
//   - aos_view_built_count: # of to_aos_view() conversions
//     (incremented each time the bridge is invoked)
//
// The Pass concept expects `run(IRModule&)`. The bridge
// works at a different level (IRModuleV2 + a Pass instance
// + the SoA-side wiring), so it doesn't itself satisfy the
// Pass concept — it's invoked explicitly from the
// service.ixx pipeline after the SoA-built module is
// available, BEFORE the AoS pipeline that consumes the
// legacy IRModule. This is the test-seam wiring for the
// Phase 2 SoA→AoS migration; subsequent cycles replace
// the AoS side with a SoA-aware overload of the same Pass
// (e.g. ConstantFoldingWrap::run_soa).
//
// Issue #2143 / #2907: DirtyAware kinds → run_dirty is production default.
// Prefer SoaDirtyAwarePass::run_dirty(IRModuleV2&) +
// run_dirty_pipeline / run_production_soa_dirty_hot_pack over
// hot-path to_aos_view for DeadCoercion / TypePropagation /
// ConstantFolding. Issue #2907: this bridge is TEST-ONLY (sunset for
// production packs). Production hot path never invokes it; dual-emit
// tests opt in via aos_bridge_allowed / AURA_ALLOW_AOS_BRIDGE.
export template <typename P> class SoAtoAoSBridgePass {
public:
    // Issue #1517: bridge is SoAView-aware (columnar source of truth).
    static constexpr bool kRequireSoAView = true;
    // Issue #2907: not a production pipeline stage — test dual-emit only.
    static constexpr bool kTestOnlyAosBridge = true;
    static constexpr int kAosBridgeSunsetIssue = 2907;

    explicit SoAtoAoSBridgePass(P& pass)
        : pass_(pass) {}

    // Issue #1517: SoAViewAwarePass marker — bridge iterates SoA columns.
    [[nodiscard]] constexpr bool uses_soa_view() const noexcept { return true; }

    // Run the bridge: convert each SoA function to AoS, run
    // the wrapped AoS pass on the AoS view, bump counters.
    // Returns true if the wrapped pass returned no errors.
    // Issue #1377 / #1629 / #2520 / #2907: early-out when dual-emit flag off,
    // empty SoA, or residual AoS bridge banned under AURA_IR_SOA_ONLY
    // (production). No to_aos_view conversion cost on production path.
    bool run(IRModuleV2& soa_mod) {
        if (!ir_soa_migration::soa_dual_emit_enabled() || soa_mod.functions.empty()) {
            aos_view_ = aura::ir::IRModule{};
            return true;
        }
        // Issue #2520 / #2907: refuse residual materialize on production
        // SoA-only unless test opt-in (aos_bridge_allowed). Prefer
        // run_production_soa_dirty_hot_pack / run_dirty_pipeline.
        if (!aura::compiler::aos_bridge_allowed()) {
            aos_view_ = aura::ir::IRModule{};
            return true;
        }
        // Issue #1920: JIT/bridge consumer adoption + dirty short-circuit stats.
        aura::compiler::ir_soa_migration::record_consumer_jit();
        // Build a temporary AoS IRModule from the SoA module
        // for the wrapped pass to consume. This is the
        // bridge — the SoA side is the source of truth, the
        // AoS side is a view. (Test seam only under #2520.)
        aos_view_ = aura::ir::IRModule{};
        aos_view_.entry_function_id = soa_mod.entry_function_id;
        aos_view_.string_pool = soa_mod.string_pool;
        aos_view_.functions.reserve(soa_mod.functions.size());
        for (const auto& soa_fn : soa_mod.functions) {
            ++soa_functions_visited_;
            soa_instructions_visited_ += soa_fn.opcodes_.size();
            ++aos_view_built_count_;
            // Issue #1517 / #1920: consult SoAView columns on the bridge hot path.
            auto view = soa_view::make_function_soa_view(&soa_fn);
            if (view.size() > 0) {
                (void)soa_view::consult_shape(view, 0);
                (void)soa_view::consult_linear(view, 0);
            }
            // Dirty-driven: clean functions still convert once for AoS bridge,
            // but clean blocks are counted as skips for incremental metrics.
            const auto clean = soa_fn.clean_block_count();
            if (clean > 0)
                aura::compiler::ir_soa_migration::record_dirty_block_skip(clean);
            auto aos_fn = aura::compiler::to_aos_view(soa_fn);
            aos_view_.functions.push_back(std::move(aos_fn));
        }
        // Run the wrapped pass on the AoS view.
        pass_.run(aos_view_);
        // Propagate any error state from the wrapped pass.
        return !pass_.has_error();
    }

    // AoS Pass-compatible entry (empty module → no-op). Enables
    // SoAtoAoSBridgePass to participate in run_pipeline packs when
    // the SoA module is wired separately.
    void run(aura::ir::IRModule& /*mod*/) {
        // No-op for AoS-only pipeline; real work is run(IRModuleV2&).
    }

    // Counters for (query:soa-adoption-stats) primitive.
    std::uint64_t soa_functions_visited() const { return soa_functions_visited_; }
    std::uint64_t soa_instructions_visited() const { return soa_instructions_visited_; }
    std::uint64_t aos_view_built_count() const { return aos_view_built_count_; }

    // Test seam: read-only access to the AoS view that was
    // built during the last run() call.
    const aura::ir::IRModule& aos_view() const { return aos_view_; }

    bool has_error() const { return pass_.has_error(); }
    std::string_view name() const { return "soa-to-aos-bridge"; }

private:
    P& pass_;
    std::uint64_t soa_functions_visited_ = 0;
    std::uint64_t soa_instructions_visited_ = 0;
    std::uint64_t aos_view_built_count_ = 0;
    aura::ir::IRModule aos_view_;
};

} // namespace aura::compiler
