module;
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include "core/transparent_string_hash.hh" // C++20 heterogeneous-lookup hash for std::unordered_map<std::string, V>
#include "core/alloc_account.hh" // Issue #5636: count instructions on the emit path

export module aura.compiler.lowering;
import std;
import aura.core;
import aura.diag;
import aura.core.type;
import aura.compiler.ir;
import aura.compiler.ir_soa;
import aura.compiler.evaluator;

namespace aura::compiler {

// Issue #1244 / #1610: MacroIntroduced IR stamp counters.
// Primary storage is C-linkage (aura_jit_runtime.cpp) so query stats can
// read without importing this module. Module atomics mirror for any TU
// that imports lowering; emit() bumps both.
export inline std::atomic<std::uint64_t> hygiene_ir_macro_marker_total{0};
export inline std::atomic<std::uint64_t> hygiene_ir_provenance_stamped_total{0};
// Issue #2764: ancestor MacroIntroduced propagation hits (emit path).
export inline std::atomic<std::uint64_t> hygiene_ir_ancestor_propagation_total{0};

// C bump helpers (defined in aura_jit_runtime.cpp).
extern "C" void aura_hygiene_ir_macro_marker_inc();
extern "C" void aura_hygiene_ir_provenance_stamped_inc();
extern "C" void aura_hygiene_ir_ancestor_propagation_inc();
extern "C" std::uint64_t aura_hygiene_ir_ancestor_propagation_total();
extern "C" int aura_macro_hygiene_production_fail_closed(void);

// Issue #2764: every IR emission from AST must stamp source_marker from
// the source node OR any ancestor MacroIntroduced (hygiene envelope).
// Caps walk depth so quiet non-macro paths stay O(1) expected (early
// User + NULL parent). Cycle-safe via self-loop / NULL termination.
[[nodiscard]] inline aura::ast::SyntaxMarker
propagate_marker_from_ast(const aura::ast::FlatAST& flat, aura::ast::NodeId id) noexcept {
    constexpr std::uint32_t kMaxAncestorWalk = 64;
    if (id == aura::ast::NULL_NODE || id >= flat.size())
        return aura::ast::SyntaxMarker::User;
    auto mk = flat.marker(id);
    if (mk == aura::ast::SyntaxMarker::MacroIntroduced)
        return mk;
    aura::ast::NodeId cur = id;
    std::uint32_t d = 0;
    for (; d < kMaxAncestorWalk; ++d) {
        auto p = flat.parent_of(cur);
        if (p == aura::ast::NULL_NODE || p == cur || p >= flat.size())
            break;
        if (flat.marker(p) == aura::ast::SyntaxMarker::MacroIntroduced) {
            hygiene_ir_ancestor_propagation_total.fetch_add(1, std::memory_order_relaxed);
            aura_hygiene_ir_ancestor_propagation_inc();
            return aura::ast::SyntaxMarker::MacroIntroduced;
        }
        cur = p;
    }
    // Issue #3475: walk cap with unwalked ancestors — production must
    // not silently emit User. Soft/Off keep the prefix result (User).
    if (d == kMaxAncestorWalk && aura_macro_hygiene_production_fail_closed() != 0) {
        auto p = flat.parent_of(cur);
        if (p != aura::ast::NULL_NODE && p != cur && p < flat.size()) {
            hygiene_ir_ancestor_propagation_total.fetch_add(1, std::memory_order_relaxed);
            aura_hygiene_ir_ancestor_propagation_inc();
            return aura::ast::SyntaxMarker::MacroIntroduced;
        }
    }
    return mk;
}

// A slot binding: either a local variable (slot index) or captured (env slot)
enum class BindingKind : std::uint8_t { Local, Captured, Cell };

struct Binding {
    BindingKind kind;
    std::uint32_t slot;
};

// Issue #657: optional hooks for compiler-core incremental observability
// during lowering (bridge epoch sync + linear metadata flow).
export struct LoweringObservabilityHooks {
    std::uint64_t bridge_epoch_capture = 0;
    void (*on_bridge_epoch_sync)() noexcept = nullptr;
    void (*on_linear_metadata_flow)() noexcept = nullptr;
    // Issue #741: re-stamp EnvFrame version + quote/lambda bridge copy
    // observability during re-lower of impacted defines.
    void (*on_env_version_resync)() noexcept = nullptr;
    void (*on_quote_lambda_bridge_copy)() noexcept = nullptr;
    // Issue #5476: immutable snapshot, so a concurrent writer in
    // CompilerService can replace the set without racing this reader.
    std::shared_ptr<const std::unordered_set<std::size_t>> impact_func_indices;
};

// ── LoweringState — all mutable lowering state ────────────────
// Issue #133: exported so the new lowering_linear_types
// module (and future extracted lowering modules) can
// operate on the same state without re-declaring the
// shape. The struct holds mutable lowering context:
// the module being built, the current function/block,
// local variable counter, region, type-registry /
// primitives / cache pointers.
export struct LoweringState {
    ast::ASTArena& arena;
    aura::ir::IRModule module;
    aura::ir::IRFunction* cur_func = nullptr;
    std::uint32_t cur_block = 0;
    std::uint32_t local_count = 0;
    std::vector<std::unordered_map<std::string, Binding, aura::core::TransparentStringHash,
                                   std::equal_to<>>>
        scopes;
    std::uint32_t env_slot = 0;
    std::unordered_map<std::string, std::uint32_t, aura::core::TransparentStringHash,
                       std::equal_to<>>
        free_var_map;
    std::unordered_set<std::string> cell_free_vars;
    const Primitives* primitives = nullptr;     // for loading primitive values
    const ast::FlatAST* current_flat = nullptr; // for closure bridge data
    const ast::StringPool* current_pool = nullptr;
    const std::unordered_map<std::string, std::vector<aura::ir::ClosureBridgeData>,
                             aura::core::TransparentStringHash, std::equal_to<>>* cache_bridge =
        nullptr;
    const std::unordered_map<std::string, std::shared_ptr<const std::vector<std::string>>,
                             aura::core::TransparentStringHash, std::equal_to<>>* cache_strings =
        nullptr;
    // Issue #272 Cycle 3: top-level value defines bound via IR (name → cell index).
    const std::unordered_map<std::string, std::size_t, aura::core::TransparentStringHash,
                             std::equal_to<>>* value_cells = nullptr;

    // Issue #4607: sink for the unbound-global substitutions the lowering
    // makes. The Variable case substitutes a name it cannot resolve
    // (not a local, not a captured free var, not a top-level define
    // cell, not a cached define, not a primitive, not the self name)
    // with the constant 0 - the historical "unknown reference"
    // encoding. The interpreter raises "unbound variable: <name>" for
    // that reference; the JIT had no such check and dispatched the
    // fixnum 0 as closure id 0 (wrong closure -> infinite recursion ->
    // stack overflow -> SIGSEGV, or a silent 0 when no closure was
    // registered yet). The --jit entry installs this sink so it can
    // refuse to compile such a program and take the tree walker (the
    // eval face) instead of compiling a call to a missing closure.
    // Each entry is (name, source node id); the node id carries the
    // line/column the interpreter reports.
    std::vector<std::pair<std::string, ast::NodeId>>* unbound_globals = nullptr;

    // Self-reference support: function name and its pre-allocated func_id
    // Used by cached define functions to emit correct MakeClosure for self-recursion.
    // Issue #2292: self_func_id may legitimately be 0 (first function in the
    // module after preclaim). Use self_func_active — never test id != 0 alone.
    // Issue #2826: prefer is_self() / matches_self_name() helpers; linter
    // scripts/coverage/checks/check_self_func_id_usage_2826.py flags bare
    // self_func_id != 0 / == 0 comparisons.
    std::string self_name;
    std::uint32_t self_func_id = 0;
    bool self_func_active = false;
    // Issue #2826: self_func_active is load-bearing (id 0 is a valid func id).
    static_assert(sizeof(self_func_active) > 0,
                  "Issue #2292/#2826: use self_func_active with self_func_id");

    // Issue #2826: safe self-func queries — always AND with self_func_active.
    [[nodiscard]] bool is_self_func_active() const noexcept { return self_func_active; }
    [[nodiscard]] bool is_self(std::uint32_t func_id) const noexcept {
        return self_func_active && self_func_id == func_id;
    }
    [[nodiscard]] bool matches_self_name(std::string_view name) const noexcept {
        return self_func_active && !self_name.empty() && self_name == name;
    }
    [[nodiscard]] std::uint32_t self_func_id_or_invalid() const noexcept {
        return self_func_active ? self_func_id : static_cast<std::uint32_t>(-1);
    }

    // Issue #4552: where an error value from a non-tail body form goes.
    // The tree walker aborts a begin on the first non-string error value
    // (#2570), so (if bad (error ...)) before more body forms raises. IR
    // used to discard the value. Innermost entry is the try handler of the
    // try body being lowered in this IR function (the error lands in
    // `slot`, then jumps to `block`); empty means Return the error.
    struct ErrEscape {
        std::uint32_t block = 0;
        std::uint32_t slot = 0;
    };
    std::vector<ErrEscape> err_escapes;
    // Issue #6061: active borrows created inside the current let scope so
    // lower_flat_let emits RefCountOp release when the let exits.
    struct ActiveLetBorrow {
        aura::ir::IRFunction* func = nullptr;
        std::uint32_t inner_slot = 0;
        std::uint32_t target_enc = 0;
        bool is_mut = false;
    };
    std::vector<ActiveLetBorrow> active_let_borrows;
    // Issue #4552: >0 while lowering a Lambda body. The top-level entry
    // function keeps its historical statement semantics outside try.
    std::uint32_t lambda_depth = 0;
    // Issue #4568: define name consumed by the first lambda lowered for
    // that define. Nested lambdas stay "__lambda__".
    std::string feedback_define_name;
    // Issue #6025: source identity of the define whose lambda consumes
    // feedback_define_name.
    // NOLINTNEXTLINE(misc-non-private-member-variables-in-classes)
    std::uint32_t feedback_define_sym = 0xffffffffu;
    // NOLINTNEXTLINE(misc-non-private-member-variables-in-classes)
    std::uint32_t feedback_define_node = 0xffffffffu;
    // Set only while lowering `(define name name)`. The begin pre-bind
    // would CellGet the still-empty cell; the tree walker returns the
    // same-named primitive for that void cell (#4789, #5557).
    std::string reexport_name;

    // Current source AST node being lowered (for type propagation to IR)
    ast::NodeId current_source_id = ast::NULL_NODE;

    aura::ir::Region region = aura::ir::Region::Default;

    // Optional type registry for call-site coercion (P0 call boundary)
    const aura::core::TypeRegistry* type_reg = nullptr;

    // ── Issue #254: IR SoA dual-emit (Phase 2 foundation) ──
    // When dual_emit_soa is true, every emit() / alloc_block() /
    // set_cur_function_soa() also writes to module_v2. This is
    // the foundation for the SoA migration: once parity is
    // established (AoS == SoA instruction count + operands), the
    // executor/passes/JIT can migrate incrementally without
    // breaking the AoS path. Default off — no behavior change
    // for existing callers.
    bool dual_emit_soa = false;
    // Parallel SoA module. Populated only when dual_emit_soa
    // is true. Functions correspond 1:1 with module.functions
    // (cur_func_v2_idx tracks the index of the function that
    // corresponds to module.functions[func_id]).
    aura::compiler::IRModuleV2 module_v2;
    std::size_t cur_func_v2_idx = 0;
    // Counters for observability (mirrored to
    // CompilerMetrics::ir_soa_instructions_emitted and
    // CompilerMetrics::ir_soa_functions_emitted in service.ixx).
    std::uint64_t soa_instructions_emitted = 0;
    std::uint64_t soa_functions_emitted = 0;
    // Issue #746: SoA dual-emit instructions stamped with type/narrow metadata.
    std::uint64_t soa_type_metadata_stamped = 0;
    // Issue #684: arena-size reserve hint for SoA columns.
    std::size_t instruction_reserve_hint = 0;

    // Issue #280: narrowing evidence bitmask set by CompilerService
    // before calling lower_to_ir. The IfExpr case reads this and
    // attaches it to the emitted Branch instruction via
    // emit_with_metadata. Default 0 = no narrowing (Branch instruction
    // doesn't carry a narrowing hint, downstream passes behave as
    // before #280).
    std::uint32_t current_narrowing_evidence = 0;
    // Issue #1339: MoveOp elided by escape/narrow path in try_lower_linear_type.
    std::uint64_t linear_move_elided = 0;

    // RAII scope guard: saves/restores current_source_id.
    // Place at the top of lower_flat_expr so child processing
    // doesn't overwrite the parent's source node for the result emit.
    struct SourceScope {
        LoweringState& state;
        ast::NodeId saved;
        SourceScope(LoweringState& s, ast::NodeId id)
            : state(s)
            , saved(s.current_source_id) {
            state.current_source_id = id;
        }
        ~SourceScope() { state.current_source_id = saved; }
        SourceScope(const SourceScope&) = delete;
        SourceScope& operator=(const SourceScope&) = delete;
        SourceScope(SourceScope&&) = delete;
        SourceScope& operator=(SourceScope&&) = delete;
    };

    explicit LoweringState(ast::ASTArena& a)
        : arena(a) {}
    std::uint32_t alloc_local() { return local_count++; }

    // Emit with explicit type_id override. Use when the result type
    // differs from current_source_id (e.g., CastOp target type).
    void emit_with_type(aura::ir::IROpcode op, std::uint32_t tid, std::uint32_t op0,
                        std::uint32_t op1 = 0, std::uint32_t op2 = 0, std::uint32_t op3 = 0) {
        emit(op, op0, op1, op2, op3);
        if (cur_func && cur_block < cur_func->blocks.size() && tid != 0) {
            cur_func->blocks[cur_block].instructions.back().type_id = tid;
        }
    }

    // Issue #149 Phase 2: emit with rich type metadata. Sets
    // type_id, linear_ownership_state, adt_variant_id, and
    // narrow_evidence on the last instruction in one call.
    // All four parameters default to 0 (= unknown / not set),
    // so callers that don't have the info just call
    // emit() / emit_with_type() as before. When Phase 3
    // (ADT/linear specialization) starts populating these,
    // the relevant emit sites will switch to this helper.
    //
    // Use:
    //   - linear_state: 0=untracked, 1=Owned, 2=Borrowed,
    //     3=MutBorrowed, 4=Moved (M4 Linear typing).
    //   - adt_variant: 0=not ADT, non-zero=discriminant
    //     (Phase 3 will populate from type info).
    //   - narrow_evidence: 0=no narrowing, non-zero=bitmask
    //     of applied narrowing predicates.
    void emit_with_metadata(aura::ir::IROpcode op, std::uint32_t tid, std::uint8_t linear_state,
                            std::uint32_t adt_variant, std::uint32_t narrow_evidence,
                            std::uint32_t op0, std::uint32_t op1 = 0, std::uint32_t op2 = 0,
                            std::uint32_t op3 = 0);

    void emit(aura::ir::IROpcode op, std::uint32_t op0, std::uint32_t op1 = 0,
              std::uint32_t op2 = 0, std::uint32_t op3 = 0) {
        if (!cur_func || cur_block >= cur_func->blocks.size())
            return;
        auto& blk = cur_func->blocks[cur_block];
        blk.instructions.push_back({op, {op0, op1, op2, op3}});
        // Issue #5636: production lowering is SoA-only and does not call
        // IRModuleV2::add_instruction. This push is the allocation.
        aura::core::alloc_account::ir_insns().fetch_add(1);
        // Propagate type_id / marker / provenance from source AST (#455 / #1610).
        if (current_flat && current_source_id != ast::NULL_NODE &&
            current_source_id < current_flat->size()) {
            // Issue #1610: always stamp AST node id as IR source link.
            blk.instructions.back().source_ast_node_id =
                static_cast<std::uint32_t>(current_source_id);
            auto tid = current_flat->type_id(current_source_id);
            if (tid != 0)
                blk.instructions.back().type_id = tid;
            // Issue #455 / #1244 / #1610 / #2764: propagate SyntaxMarker
            // from the source AST node (or MacroIntroduced ancestor via
            // propagate_marker_from_ast) to the IR instruction. InlinePass
            // consults IRInstruction::source_marker at the call-site
            // level; JIT/AOT/deopt restore rely on this stamp.
            // Issue #3064: InlinePass also consults callee-body
            // source_marker so a User wrapper cannot hide MacroIntroduced.
            // 0=User, 1=MacroIntroduced, 2=BoolLiteral.
            auto mk = propagate_marker_from_ast(*current_flat, current_source_id);
            blk.instructions.back().source_marker = static_cast<std::uint8_t>(mk);
            // Issue #1644: non-User markers propagate to IR (AoS path).
            // Local hygiene counters below; Evaluator metrics via query path
            // (lowering must not name Evaluator — module boundary).
            (void)(mk != aura::ast::SyntaxMarker::User);
            // Issue #1610 / #1891: provenance stamping (macro expansion origin).
            // If MacroIntroduced but clone left provenance 0 (legacy path /
            // non-clone materialization), fall back to source AST node id so
            // IR/JIT/blame never lose the hygiene origin entirely.
            auto prov = current_flat->provenance(current_source_id);
            if (prov == 0 && mk == aura::ast::SyntaxMarker::MacroIntroduced) {
                prov = static_cast<std::uint32_t>(current_source_id == 0 ? 1 : current_source_id);
            }
            blk.instructions.back().provenance = prov;
            if (prov != 0) {
                hygiene_ir_provenance_stamped_total.fetch_add(1, std::memory_order_relaxed);
                aura_hygiene_ir_provenance_stamped_inc(); // #1610 shared C counter
            }
            if (mk == aura::ast::SyntaxMarker::MacroIntroduced) {
                // Observability for hygiene-IR propagation (CompilerMetrics
                // not always available in lowering TU — bump local atomic).
                // Issue #1273 / #1610 / #1891: MacroIntroduced path for
                // InlinePass / query:pattern / JIT (source_marker == 1).
                // C total feeds query:ir-hygiene-stats lowering-marker-propagated
                // (module boundary — no Evaluator name in this TU).
                hygiene_ir_macro_marker_total.fetch_add(1, std::memory_order_relaxed);
                aura_hygiene_ir_macro_marker_inc(); // #1610/#1891 shared C counter
                if (cur_func)
                    cur_func->marker = 1; // IRFunction-level MacroIntroduced
            }
        }
        // Issue #254: dual-emit to SoA (when enabled). Mirrors
        // the AoS push above. The SoA path uses
        // module_v2.add_instruction which appends to all 10
        // SoA columns in one call. The metadata fields
        // (type_id, shape_id, etc.) are taken from the
        // back()-of-AoS instruction for parity.
        if (dual_emit_soa && cur_func_v2_idx < module_v2.functions.size()) {
            auto& last_aos = blk.instructions.back();
            std::uint8_t coercion_tag = 0;
            if (op == aura::ir::IROpcode::CastOp)
                coercion_tag = static_cast<std::uint8_t>(op2);
            // Issue #2825: pass per-instruction source_marker (not only fn-level).
            const auto sm = last_aos.source_marker;
            const auto soa_idx = module_v2.add_instruction(
                cur_func_v2_idx, op, {op0, op1, op2, op3}, last_aos.source_ast_node_id,
                last_aos.type_id, last_aos.shape_id, last_aos.linear_ownership_state,
                last_aos.adt_variant_id, last_aos.narrow_evidence, coercion_tag, sm);
            // Issue #1273: mirror source_marker into SoA function when present.
            if (sm == 1 && cur_func_v2_idx < module_v2.functions.size()) {
                module_v2.functions[cur_func_v2_idx].marker = 1;
            }
            // Issue #2825: stamp + parity observability.
            if (sm != 0)
                g_lowering_soa_source_marker_stamped_total_atomic().fetch_add(
                    1, std::memory_order_relaxed);
            auto& sfn = module_v2.functions[cur_func_v2_idx];
            if (soa_idx < sfn.source_markers_.size() && sfn.source_markers_[soa_idx] != sm) {
                g_lowering_soa_source_marker_mismatch_total_atomic().fetch_add(
                    1, std::memory_order_relaxed);
            }
            // Issue #1644: non-zero source_marker on SoA dual-emit path.
            (void)(sm != 0);
            if (last_aos.narrow_evidence != 0 || last_aos.type_id != 0)
                ++soa_type_metadata_stamped;
            ++soa_instructions_emitted;
        }
    }
    std::uint32_t alloc_block() {
        if (!cur_func)
            return 0;
        cur_func->blocks.push_back({static_cast<std::uint32_t>(cur_func->blocks.size())});
        // Issue #254: dual-emit block to SoA (when enabled).
        // The SoA block's start_idx points to the current
        // end of the SoA function's instruction columns. The
        // end_idx is sealed when the next block is allocated
        // (or when the function is finished via finalize_soa_module).
        // Issue #2820: the LAST block is never sealed by this path —
        // callers must invoke finalize_soa_module() before reading SoA.
        if (dual_emit_soa && cur_func_v2_idx < module_v2.functions.size()) {
            auto new_bid = module_v2.add_block(cur_func_v2_idx);
            // Seal the previous block (if any) at the start of this one
            if (new_bid > 0) {
                module_v2.seal_block(cur_func_v2_idx, new_bid - 1);
            }
        }
        return static_cast<std::uint32_t>(cur_func->blocks.size() - 1);
    }

    // Issue #2820: seal last block of one SoA function (if end_idx stale).
    // Bumps g_lowering_alloc_block_unsealed_total when a seal is needed.
    void seal_soa_function_last_block(std::size_t v2_idx) noexcept {
        if (!dual_emit_soa || v2_idx >= module_v2.functions.size())
            return;
        auto& soa_fn = module_v2.functions[v2_idx];
        if (soa_fn.blocks_.empty())
            return;
        const auto last = static_cast<std::uint32_t>(soa_fn.blocks_.size() - 1);
        auto& blk = soa_fn.blocks_[last];
        const auto want = static_cast<std::uint32_t>(soa_fn.size());
        if (blk.end_idx != want) {
            g_lowering_alloc_block_unsealed_total_atomic().fetch_add(1, std::memory_order_relaxed);
            module_v2.seal_block(v2_idx, last);
        }
    }

    // Issue #2820: seal the last block of every SoA function in module_v2.
    // Contract: call before publishing snapshot / reading SoA columns.
    // Idempotent when last blocks are already sealed (end_idx == size).
    void finalize_soa_module() noexcept {
        if (!dual_emit_soa)
            return;
        // Prefer module-level helper so free-function / cache paths share
        // one seal+metric implementation.
        (void)module_v2.finalize_last_blocks();
    }

    // ── Issue #254: dual-emit helper for switching cur_func ──
    // Replaces direct `state.cur_func = &func` assignments.
    // When dual_emit_soa is true, also creates a corresponding
    // IRFunctionSoA in module_v2 and updates cur_func_v2_idx.
    // When dual_emit_soa is false, just sets cur_func (no-op
    // for the SoA path).
    // Issue #2820: seals the previous function's last block before
    // allocating the new V2 function so multi-function modules never
    // leave a stale last-block end_idx.
    void set_cur_function(aura::ir::IRFunction* f) {
        if (dual_emit_soa && !module_v2.functions.empty())
            seal_soa_function_last_block(cur_func_v2_idx);
        cur_func = f;
        if (dual_emit_soa) {
            // Find or create the V2 function. In practice, the
            // caller just created the AoS function in `f` and
            // is about to emit instructions into it. We
            // allocate a fresh V2 function for parity.
            module_v2.functions.push_back({});
            if (instruction_reserve_hint > 0)
                module_v2.functions.back().reserve(instruction_reserve_hint);
            cur_func_v2_idx = module_v2.functions.size() - 1;
            ++soa_functions_emitted;
        }
    }

    // Enable SoA dual-emit. After the first enable, emit() and
    // alloc_block() also write to module_v2.
    //
    // Issue #2821: if dual-emit is already enabled and force_reset is
    // false, this is a no-op that preserves module_v2 (and counters).
    // A second enable must not wipe prior SoA content — that caused
    // silent AoS↔SoA divergence under shared LoweringState / hot-reload
    // / accidental double-init. Pass force_reset=true for intentional
    // wipe (fresh lower on a reused state). Bumps
    // g_enable_soa_dual_emit_skip_reset_total_atomic on the skip path.
    void enable_soa_dual_emit(bool force_reset = false) {
        if (dual_emit_soa && !force_reset) {
            // Issue #2821: already enabled — preserve module_v2.
            g_enable_soa_dual_emit_skip_reset_total_atomic().fetch_add(1,
                                                                       std::memory_order_relaxed);
            return;
        }
        dual_emit_soa = true;
        module_v2 = {};
        cur_func_v2_idx = 0;
        soa_instructions_emitted = 0;
        soa_functions_emitted = 0;
        soa_type_metadata_stamped = 0;
    }
};

// Free function — FlatAST path.
// Natively lowers FlatAST (SoA) to IRModule without Expr* reconstruction.
// Calls lower_flat_expr() which walks FlatAST directly.
// primitives: optional — if provided, variable references to known primitives
//             resolve to Primitive opcodes instead of ConstI64 0.
export aura::ir::IRModule
lower_to_ir(ast::FlatAST& flat, ast::StringPool& pool, ast::ASTArena& arena,
            const Primitives* primitives = nullptr,
            const aura::core::TypeRegistry* type_reg = nullptr,
            std::uint32_t narrowing_evidence = 0,
            std::vector<std::pair<std::string, ast::NodeId>>* unbound_globals = nullptr);

// Lower with cached define support.
// When cache is non-null, Call nodes whose callee is a VariableNode
// matching a cached function will inline the cached IRFunction
// (emit MakeClosure + Call) instead of lowering the callee as a variable.
// cache_hits: if non-null, receives the names of cached functions that were
// actually inlined during lowering (for dependency tracking).
export aura::ir::IRModule lower_to_ir_with_cache(
    ast::FlatAST& flat, ast::StringPool& pool, ast::ASTArena& arena,
    const std::unordered_map<std::string, std::vector<aura::ir::IRFunction>,
                             aura::core::TransparentStringHash, std::equal_to<>>* cache,
    std::vector<std::string>* cache_hits = nullptr, const Primitives* primitives = nullptr,
    const std::unordered_map<std::string, std::vector<aura::ir::ClosureBridgeData>,
                             aura::core::TransparentStringHash, std::equal_to<>>* cache_bridge =
        nullptr,
    const std::unordered_map<std::string, std::shared_ptr<const std::vector<std::string>>,
                             aura::core::TransparentStringHash, std::equal_to<>>* cache_strings =
        nullptr,
    const std::string* self_name = nullptr, const aura::core::TypeRegistry* type_reg = nullptr,
    const std::unordered_map<std::string, std::size_t, aura::core::TransparentStringHash,
                             std::equal_to<>>* value_cells = nullptr,
    std::uint32_t narrowing_evidence = 0);

// Issue #657: install/clear lowering observability hooks (bridge epoch +
// linear metadata flow). Called by CompilerService before lowering.
export void set_lowering_observability_hooks(LoweringObservabilityHooks hooks) noexcept;
// Issue #4681: call slots. When set (default; AURA_CALL_SLOTS=0 disables), a reference to
// a top-level lambda define found in this map lowers to TopCellLoad of the
// define's env cell (a live slot) instead of copying the callee bundle.
// Names lowered that way are appended to call_slot_hits_4681().
export using CallSlotCells4681 =
    std::unordered_map<std::string, std::size_t, aura::core::TransparentStringHash,
                       std::equal_to<>>;
export const CallSlotCells4681*& call_slot_cells_4681() noexcept;
export std::vector<std::string>*& call_slot_hits_4681() noexcept;
export void clear_lowering_observability_hooks() noexcept;

// FlatAST → S-expression source code (reverse of parse_to_flat)
export std::string unparse_node(const ast::FlatAST& flat, const ast::StringPool& pool,
                                ast::NodeId id, int indent = 0);

// ── Result-returning variants (Issue #127) ─────────────────
//
// lower_to_ir_result is the modern, error-aware version of
// lower_to_ir. It returns LowerResult<IRModule> so callers
// can monadically chain on the error path:
//
//   auto r = lower_to_ir_result(flat, pool, arena);
//   if (!r) return std::unexpected(r.error());
//
// For now, lower_to_ir is preserved as a backward-compat
// wrapper that calls lower_to_ir_result and unwraps. New
// code should use lower_to_ir_result.
export aura::diag::LowerResult<aura::ir::IRModule>
lower_to_ir_result(ast::FlatAST& flat, ast::StringPool& pool, ast::ASTArena& arena,
                   const Primitives* primitives = nullptr,
                   const aura::core::TypeRegistry* type_reg = nullptr,
                   std::uint32_t narrowing_evidence = 0,
                   std::vector<std::pair<std::string, ast::NodeId>>* unbound_globals = nullptr);

export aura::diag::LowerResult<aura::ir::IRModule> lower_to_ir_with_cache_result(
    ast::FlatAST& flat, ast::StringPool& pool, ast::ASTArena& arena,
    const std::unordered_map<std::string, std::vector<aura::ir::IRFunction>,
                             aura::core::TransparentStringHash, std::equal_to<>>* cache,
    std::vector<std::string>* cache_hits = nullptr, const Primitives* primitives = nullptr,
    const std::unordered_map<std::string, std::vector<aura::ir::ClosureBridgeData>,
                             aura::core::TransparentStringHash, std::equal_to<>>* cache_bridge =
        nullptr,
    const std::unordered_map<std::string, std::shared_ptr<const std::vector<std::string>>,
                             aura::core::TransparentStringHash, std::equal_to<>>* cache_strings =
        nullptr,
    const std::string* self_name = nullptr, const aura::core::TypeRegistry* type_reg = nullptr,
    const std::unordered_map<std::string, std::size_t, aura::core::TransparentStringHash,
                             std::equal_to<>>* value_cells = nullptr,
    std::uint32_t narrowing_evidence = 0);

// ── Per-function lowering API (Issue #224 cycle 3) ──────────
//
// Lower a single Lambda AST node into a self-contained IRFunction.
// Unlike lower_to_ir / lower_to_ir_with_cache, this does NOT
// create a __top__ entry function — it returns the Lambda's
// function directly. Used by the per-function re-lower path
// in CompilerService::relower_define_function(), which replaces
// a single function in a cached entry's irs[] without
// re-lowering the whole bundle.
//
// The returned IRFunction has:
//   - id = 0 (caller is responsible for assigning the correct
//     func_id when inserting back into the cache)
//   - name = "__lambda__" (matches what lower_to_ir produces
//     for a top-level Define body)
//   - free_vars populated (used by the call-site re-resolution)
//   - bridge data NOT populated (the lower_to_ir pipeline sets
//     bridge data on the IRModule, not on the function)
//
// The caller (CompilerService) is responsible for:
//   - re-binding func_ids in MakeClosure instructions of the
//     new function (or any callers that referenced it)
//   - re-running per-function passes (compute_kind, constant_fold)
//   - updating the per-block dirty bitmask for the new function
//
// On failure (no Lambda found, or empty body), returns an
// empty IRFunction (blocks.empty() == true). The caller
// should check this and fall back to a full re-lower.
export aura::ir::IRFunction lower_function_at(
    ast::FlatAST& flat, ast::StringPool& pool, ast::ASTArena& arena, ast::NodeId lambda_node_id,
    const Primitives* primitives = nullptr,
    const std::unordered_map<std::string, std::vector<aura::ir::IRFunction>,
                             aura::core::TransparentStringHash, std::equal_to<>>* cache = nullptr,
    std::vector<std::string>* cache_hits = nullptr);

// Issue #684: snapshot of the last lower_to_ir dual-emit pass.
// service.ixx reads this after lowering to store IRModuleV2 in
// ir_cache_v2_ and bump CompilerMetrics.
export struct LowerSoAEmitSnapshot {
    std::uint64_t instructions_emitted = 0;
    std::uint64_t functions_emitted = 0;
    std::uint64_t type_metadata_stamped = 0;
    // Issue #1258: dual-emit / cache consistency observability.
    bool consistency_ok = true;
    std::uint64_t consistency_checks = 0;
    std::uint64_t consistency_mismatches = 0;
    IRModuleV2 module;
};

export const LowerSoAEmitSnapshot* lower_last_soa_snapshot() noexcept;

} // namespace aura::compiler
