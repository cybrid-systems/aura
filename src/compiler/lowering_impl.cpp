module;
#include "core/scale_constants.hh"
#include <bit>
#include <cstdlib>
#include "core/fiber_context.hh" // Issue #4716: fiber-local execution context
#include "jit_typed_mutation_stats.h"
#include "castop_typed_meta.h" // Issue #2624 Phase A: CastOp src/dst typed meta side table
#include "typed_mutation_audit.h" // Issue #3140 Phase C: last_type_linear_commit_proof_stamp_v_read() for epoch_or_mid plumbing
#include "core/transparent_string_hash.hh" // C++20 heterogeneous-lookup hash for std::unordered_map<std::string, V>
#include "compiler/hotness.hh"
#include "float_repr.hh" // Issue #5295: same reader-legal float spelling as append_float
// Issue #2254: production SoA-only default. Macro must be in this TU's
// GMF — module imports do not re-export preprocessor definitions from
// ir_soa.ixx. Keep in lockstep with ir_soa.ixx / coverage script AC1.
#ifndef AURA_IR_SOA_ONLY
#define AURA_IR_SOA_ONLY 1
#endif
module aura.compiler.lowering;
import std;
import aura.core.ast;
import aura.compiler.lowering_linear_types;
import aura.compiler.value;
import aura.compiler.ir_cache_pure; // Issue #2109: should_partial_relower
import aura.compiler.ir_soa;        // #2254 g_soa_only_path_total_atomic etc.
namespace aura::compiler {
// Issue #4716: #4681 call-slot scratch is lower-call scoped state, not a
// per-thread cache: a lower that yields (macro/IR re-entry inside the walk)
// and resumes on another worker must see its own cells, and a sibling lower
// on the same worker must not adopt them. Both live in the running fiber's
// context (the scratch vector itself is owned by CompilerService).
const CallSlotCells4681*& call_slot_cells() noexcept {
    return reinterpret_cast<const CallSlotCells4681*&>(
        aura::core::fiber_ctx::active().lower_call_slot_cells);
}
std::vector<std::string>*& call_slot_hits() noexcept {
    return reinterpret_cast<std::vector<std::string>*&>(
        aura::core::fiber_ctx::active().lower_call_slot_hits);
}
using namespace aura::ir;
using namespace aura::ast;
// Issue #2177 / #3263: C-linkage helper (defined in aura_jit_bridge.cpp)
// that bumps the AOT marker-propagated counter when a MacroIntroduced
// marker is copied onto IRFunction. quote_lambda samples marker once
// and records propagated=1; nullptr current_flat is an invariant, not
// "stripped". Forward-declared so lowering can call it without
// aura_jit_bridge.h.
extern "C" void aura_record_aot_marker_propagated(int propagated) noexcept;
// Issue #684: thread-local snapshot of the last dual-emit lower.
static thread_local LowerSoAEmitSnapshot g_last_soa_snapshot;
// Issue #657: compiler-core incremental observability hooks.
static thread_local LoweringObservabilityHooks g_lowering_hooks{};
void set_lowering_observability_hooks(LoweringObservabilityHooks hooks) noexcept {
    g_lowering_hooks = hooks;
}
void clear_lowering_observability_hooks() noexcept {
    g_lowering_hooks = {};
}
void LoweringState::emit_with_metadata(aura::ir::IROpcode op, std::uint32_t tid,
                                       std::uint8_t linear_state, std::uint32_t adt_variant,
                                       std::uint32_t narrow_evidence, std::uint32_t op0,
                                       std::uint32_t op1, std::uint32_t op2, std::uint32_t op3) {
    emit_with_type(op, tid, op0, op1, op2, op3);
    if (cur_func && cur_block < cur_func->blocks.size()) {
        auto& last = cur_func->blocks[cur_block].instructions.back();
        last.linear_ownership_state = linear_state;
        last.adt_variant_id = adt_variant;
        last.narrow_evidence = narrow_evidence;
        if (linear_state != 0 && g_lowering_hooks.on_linear_metadata_flow)
            g_lowering_hooks.on_linear_metadata_flow();
        if (dual_emit_soa && cur_func_v2_idx < module_v2.functions.size()) {
            std::uint8_t coercion_tag =
                op == aura::ir::IROpcode::CastOp ? static_cast<std::uint8_t>(op2) : 0;
            module_v2.patch_last_instruction_metadata(cur_func_v2_idx, linear_state, adt_variant,
                                                      narrow_evidence, coercion_tag);
            if (narrow_evidence != 0 || tid != 0) {
                ++soa_type_metadata_stamped;
                jit_typed_mutation::record_type_propagation_stamp();
            }
        }
    }
}
// Issue #2624 Phase A: stamp src/dst type meta for a just-emitted CastOp.
// Side table only (no SoA ABI change; not persisted in IR module cache).
// Soft zero-cost when both type ids, tag, and evidence are zero.
static void stamp_last_castop_typed_meta(LoweringState& state, std::uint32_t src_type_id,
                                         std::uint32_t dst_type_id, std::uint32_t narrow_evidence,
                                         std::uint32_t type_tag) noexcept {
    if (!state.cur_func || state.cur_block >= state.cur_func->blocks.size())
        return;
    auto& instrs = state.cur_func->blocks[state.cur_block].instructions;
    if (instrs.empty() || instrs.back().opcode != IROpcode::CastOp)
        return;
    const auto instr_idx = static_cast<std::uint32_t>(instrs.size() - 1);
    const auto result_slot = instrs.back().operands[0];
    const auto site = castop_meta::make_site_key(state.cur_block, instr_idx, result_slot);
    // Prefer explicit dst; fall back to instruction type_id if caller passed 0.
    const auto dst = dst_type_id != 0 ? dst_type_id : instrs.back().type_id;
    // Issue #3140 Phase C: plumb current TypeLinearCommitProof stamp into
    // meta.epoch_or_mid. JIT hot entry under Production compares
    // meta.epoch_or_mid vs current_stamp; match → Quiet (AC3), lag or
    // missing → force-relower (AC1). 0 (no proofs stamped yet) →
    // Quiet, current_stamp==0 branch in castop_typed_meta_phase_c_lags.
    const auto cur_stamp = typed_audit::last_type_linear_commit_proof_stamp_v_read();
    castop_meta::stamp_castop_typed_meta(site, src_type_id, dst, narrow_evidence, type_tag,
                                         cur_stamp);
}
const LowerSoAEmitSnapshot* lower_last_soa_snapshot() noexcept {
    return &g_last_soa_snapshot;
}
// Map TypeId to CastOp type_tag (used by IR interpreter / JIT).
// INT→0, STRING→1, BOOL→2, DYNAMIC→3, FLOAT→4.
// Issue #1925: VOID/PAIR/HASH/VECTOR map to Dynamic passthrough (tag=3)
// so DeadCoercionElimination Rule 3/7 can elide safe ground→Dynamic
// without inventing new runtime tags (IR CastOp switch still covers 0–4).
static std::uint32_t type_tag_for_coercion(aura::core::TypeId tid,
                                           const aura::core::TypeRegistry* type_reg) {
    if (!type_reg)
        return 3;
    auto tag = type_reg->tag_of(tid);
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
            return 3; // Dynamic / structural passthrough
        default:
            return 3; // Linear/Func/Var/… — runtime Any check
    }
}
// Issue #5933: a typed boundary (parameter slot, annotation, ADT field)
// is a contract, not a conversion. Tags 8..10 are the checked Int/String/
// Bool forms: the runtime reports a TypeError instead of coercing. Float
// keeps tag 4 because an Int is a legal widening to Float.
static constexpr std::uint32_t kStrictCastTagOffset = 8;
static std::uint32_t checked_cast_tag(std::uint32_t base_tag) {
    if (base_tag == 0 || base_tag == 1 || base_tag == 2)
        return base_tag + kStrictCastTagOffset;
    return base_tag;
}
// Issue #1925: can we elide a CastOp at lower time?
//   - identity type_id match
//   - Dynamic target (type_tag==3) passthrough
//   - narrow_evidence + matching concrete types
//   - narrow_evidence + Dynamic source → ground (proved by occurrence)
static bool can_elide_coercion_cast(std::uint32_t target_type_id, std::uint32_t inner_type_id,
                                    std::uint32_t type_tag, std::uint32_t narrow_ev,
                                    const aura::core::TypeRegistry* type_reg) noexcept {
    // Identity (ground==ground or same Dynamic index).
    if (target_type_id != 0 && inner_type_id != 0 && target_type_id == inner_type_id)
        return true;
    // Dynamic passthrough is tag 3 only. Float is tag 4 (#4426).
    if (type_tag == 3)
        return true;
    if (type_reg && target_type_id != 0) {
        auto tid = aura::core::TypeId{target_type_id, 1};
        if (tid == type_reg->dynamic_type())
            return true;
    }
    // Occurrence-proved: evidence present and types known + match.
    if (narrow_ev != 0 && target_type_id != 0 && inner_type_id != 0 &&
        target_type_id == inner_type_id)
        return true;
    // Evidence + target ground, source unknown/Dynamic → still need
    // CastOp at lower time unless type_ids match (handled above).
    // Leave for IR DeadCoercionElimination after TypePropagation.
    (void)narrow_ev;
    return false;
}
// Issue #5567: resolve a TypeAnnotation node's named type through the
// registry. Returns nullopt for holes, unknown names, or Dynamic. This
// is the same lookup shape of #4426's Float helper, generalized so the
// slot-type column can record Int/Bool/String/record parameter
// annotations as static assumptions for the JIT and AOT-C.
static std::optional<aura::core::TypeId> annotation_type(const aura::ast::StringPool& pool,
                                                         aura::ast::NodeView ann,
                                                         const aura::core::TypeRegistry* reg) {
    if (!reg || ann.tag != NodeTag::TypeAnnotation || ann.sym_id == INVALID_SYM)
        return std::nullopt;
    auto tname = pool.resolve(ann.sym_id);
    if (tname.empty() || tname == ":?" || tname == "_")
        return std::nullopt;
    auto named = reg->lookup_type(std::string(tname));
    if (!named.valid() || reg->tag_of(named) == aura::core::TypeTag::DYNAMIC)
        return std::nullopt;
    return named;
}
// Issue #4426: TypeAnnotation name "Float". synthesize stamps the node
// with the inner type, so Int and Float ids match and no CastOp is
// emitted. Tag 4 is the conversion; tag 3 stays the Dynamic passthrough.
static std::optional<aura::core::TypeId>
float_annotation_type(const aura::ast::StringPool& pool, aura::ast::NodeView ann,
                      const aura::core::TypeRegistry* reg) {
    auto named = annotation_type(pool, ann, reg);
    if (!named || reg->tag_of(*named) != aura::core::TypeTag::FLOAT)
        return std::nullopt;
    return named;
}
// ── Internal: native FlatAST lowering helpers ──────────────────
// Lower a FlatAST node to IR instructions. Returns the result slot.
// Reads FlatAST directly without reconstructing to Expr*.
// For Lambda nodes, reconstructs just the lambda body (needed by closure table).
// cache: optional map from variable name → bundle of IRFunctions for cached defines.
// Remap func ids inside a cached IRFunction when inlining into a new module.
// Each MakeClosure instruction's func_id is offset by base_fid, because the new
// module has functions added after its own __top__ function at a different base.
static void remap_func_ids(aura::ir::IRFunction& func, std::uint32_t base_fid) {
    // Issue #1089 / #660: cache-bundle functions have original fids
    // starting at 1 (entry at 0 excluded). When loaded into a new
    // module they land at base_fid + (original_fid - 1).
    // new_ref = original_ref + base_fid - 1.
    // When base_fid==0 this is original_ref-1 (empty module case) —
    // still required. Guard only on original_ref>=1 to avoid uint32 wrap.
    for (auto& block : func.blocks) {
        for (auto& inst : block.instructions) {
            if (inst.opcode == aura::ir::IROpcode::MakeClosure) {
                const auto orig = inst.operands[1];
                if (orig >= 1)
                    inst.operands[1] = orig + base_fid - 1;
            }
        }
    }
}
// Issue #4462: an integer literal outside the fixnum domain lowers as a
// float. In-range values keep the full 64-bit ConstI64 split.
static void emit_int_const(LoweringState& state, std::uint32_t slot, std::int64_t v) {
    if (!types::fits_fixnum(v)) {
        const auto bits = std::bit_cast<std::uint64_t>(static_cast<double>(v));
        state.emit(IROpcode::ConstF64, slot, static_cast<std::uint32_t>(bits & 0xFFFFFFFFu),
                   static_cast<std::uint32_t>(bits >> ::aura::scale::kBits32));
        return;
    }
    const auto bits = static_cast<std::uint64_t>(v);
    state.emit(IROpcode::ConstI64, slot, static_cast<std::uint32_t>(bits),
               static_cast<std::uint32_t>(bits >> ::aura::scale::kBits32));
}
// Issue #4552: a non-tail body form that produced an error value leaves
// the body the way the tree walker's begin does (#2570): into the
// innermost try handler of this IR function, else out as the function's
// result. Normal values continue in a fresh block.
static void emit_error_escape(LoweringState& state, std::uint32_t value_slot) {
    auto is_err = state.alloc_local();
    state.emit(IROpcode::IsError, is_err, value_slot);
    auto escape_blk = state.alloc_block();
    auto cont_blk = state.alloc_block();
    state.emit(IROpcode::Branch, is_err, escape_blk, cont_blk);
    state.cur_block = escape_blk;
    if (!state.err_escapes.empty()) {
        const auto target = state.err_escapes.back();
        state.emit(IROpcode::Local, target.slot, value_slot);
        state.emit(IROpcode::Jump, target.block);
    } else {
        state.emit(IROpcode::Return, value_slot);
    }
    state.cur_block = cont_blk;
}
// Issue #4552: forms whose value can never be an error value.
static bool form_cannot_be_error(const FlatAST& flat, NodeId id) {
    if (id == NULL_NODE || id >= flat.size())
        return true;
    switch (flat.get(id).tag) {
        case NodeTag::LiteralInt:
        case NodeTag::LiteralString:
        case NodeTag::Lambda:
        case NodeTag::Quote:
            return true;
        case NodeTag::Define:
            // Issue #4899: a define's value is the value it binds. When that
            // value is itself a lambda the statement yields a closure -- never
            // an error value. This matters on the JIT face, whose values use
            // the raw closure-id convention: id 33 (0x21) has the RefError tag
            // shape and the escape check would return it as an error, dropping
            // every later statement once a program has 34 closures (#4569's
            // 200-define program is the canary). A define of an arbitrary
            // expression still gets the escape.
            return !flat.get(id).children.empty() &&
                   form_cannot_be_error(flat, flat.get(id).child(0));
        default:
            return false;
    }
}
static std::uint32_t
lower_flat_expr(LoweringState& state, const FlatAST& flat, StringPool& pool, NodeId id,
                const std::unordered_map<std::string, std::vector<aura::ir::IRFunction>,
                                         aura::core::TransparentStringHash, std::equal_to<>>* cache,
                std::vector<std::string>* cache_hits);
// Issue #4588: a value about to be used as data. An error leaves the
// function, or the enclosing try, before the consumer runs. Literals
// skip the branch. `escape` is false for display outside an IR try.
static std::uint32_t lower_data_operand(
    LoweringState& state, const FlatAST& flat, StringPool& pool, NodeId id,
    const std::unordered_map<std::string, std::vector<aura::ir::IRFunction>,
                             aura::core::TransparentStringHash, std::equal_to<>>* cache,
    std::vector<std::string>* cache_hits, bool escape) {
    auto slot = lower_flat_expr(state, flat, pool, id, cache, cache_hits);
    if (escape && !form_cannot_be_error(flat, id))
        emit_error_escape(state, slot);
    return slot;
}
// Lower move, borrow, mutable borrow, and drop.
static std::uint32_t lower_flat_linear(
    LoweringState& state, const FlatAST& flat, StringPool& pool, NodeId id, const NodeView& v,
    const std::unordered_map<std::string, std::vector<aura::ir::IRFunction>,
                             aura::core::TransparentStringHash, std::equal_to<>>* cache,
    std::vector<std::string>* cache_hits) {
    // Issue #133: linear type lowering extracted to
    // try_lower_linear_type. The callback
    // recurses into the inner expression via the
    // main lower_flat_expr.
    if (auto slot = try_lower_linear_type(state, flat, pool, v, [&](aura::ast::NodeId id) {
            return lower_flat_expr(state, flat, pool, id, cache, cache_hits);
        })) {
        return *slot;
    }
    // Shouldn't happen for these tags, but fall
    // through to the default case just in case.
    auto slot = state.alloc_local();
    state.emit(IROpcode::ConstI64, slot, 0, 0);
    return slot;
}
// Lower a coercion.
static std::uint32_t lower_flat_coercion(
    LoweringState& state, const FlatAST& flat, StringPool& pool, NodeId id, const NodeView& v,
    const std::unordered_map<std::string, std::vector<aura::ir::IRFunction>,
                             aura::core::TransparentStringHash, std::equal_to<>>* cache,
    std::vector<std::string>* cache_hits) {
    auto inner = lower_flat_expr(state, flat, pool, v.child(0), cache, cache_hits);
    std::uint32_t type_tag = static_cast<std::uint32_t>(v.int_value);
    auto target_type_id = flat.type_id(v.id);
    const auto inner_type_id = flat.type_id(v.child(0));
    const std::uint32_t entry_narrow_ev =
        v.float_value != 0.0 ? static_cast<std::uint32_t>(v.float_value) : 0u;
    const std::uint32_t narrow_ev =
        entry_narrow_ev != 0 ? entry_narrow_ev : state.current_narrowing_evidence;
    // Issue #691 / #1925: expanded lower-time elision (identity,
    // Dynamic passthrough, narrow_ev + type match).
    // Issue #5933: distinguish the parser's explicit `(cast e T)` from a
    // CoercionNode the type checker inserted. The explicit node was built
    // with type_id 0, so the checker later stores the inner type there;
    // an inserted node stores the target type. A mismatch between the
    // stored tag and the cast's type_tag therefore means "explicit".
    bool explicit_cast = target_type_id == 0;
    if (!explicit_cast && state.type_reg && type_tag <= 4) {
        const auto stored_tag = state.type_reg->tag_of(aura::core::TypeId{target_type_id, 1});
        const bool matches = (type_tag == 0 && stored_tag == aura::core::TypeTag::INT) ||
                             (type_tag == 1 && stored_tag == aura::core::TypeTag::STRING) ||
                             (type_tag == 2 && stored_tag == aura::core::TypeTag::BOOL) ||
                             (type_tag == 4 && stored_tag == aura::core::TypeTag::FLOAT);
        explicit_cast = !matches;
    }
    // Issue #1425 / #2025 / #2624 AC2: identity elision → no CastOp, no meta stamp.
    // An explicit cast is never elided: `(cast "12" Int)` must run its
    // conversion even though the checker stamped the inner String type.
    if (!explicit_cast && can_elide_coercion_cast(target_type_id, inner_type_id, type_tag,
                                                  narrow_ev, state.type_reg)) {
        return inner;
    }
    auto slot = state.alloc_local();
    std::uint32_t blame_loc = (static_cast<std::uint32_t>(v.line) << ::aura::scale::kBits16) |
                              (static_cast<std::uint32_t>(v.col) & 0xFFFFu);
    // Inserted CoercionNodes are typed boundaries and CHECK; an explicit
    // `(cast e T)` keeps conversion semantics (`(cast "12" Int)` → 12,
    // `(cast "x" Int)` → TypeError).
    const std::uint32_t emit_tag = explicit_cast ? type_tag : checked_cast_tag(type_tag);
    // An explicit cast's stored type_id is the INNER type (parser built it
    // with 0), so DCE would erase the conversion as an identity cast.
    // Point the instruction at the real target type instead.
    std::uint32_t cast_type_id = target_type_id;
    if (explicit_cast && state.type_reg) {
        const auto pick = [&](aura::core::TypeId t) { return t.index; };
        switch (type_tag) {
            case 0:
                cast_type_id = pick(state.type_reg->int_type());
                break;
            case 1:
                cast_type_id = pick(state.type_reg->string_type());
                break;
            case 2:
                cast_type_id = pick(state.type_reg->bool_type());
                break;
            case 4:
                cast_type_id = pick(state.type_reg->lookup_type("Float"));
                break;
            default:
                break;
        }
    }
    // CastOp type_id = coercion target type (stored on the Coercion node)
    // blame info is carried via blame_loc operand and source_id, not type_id
    // Issue #629 / #691 / #1925: attach narrow_evidence to coercion CastOps
    // from entry provenance or enclosing if-branch context.
    if (narrow_ev != 0) {
        state.emit_with_metadata(IROpcode::CastOp, cast_type_id, 0, 0, narrow_ev, slot, inner,
                                 emit_tag, blame_loc);
    } else {
        state.emit_with_type(IROpcode::CastOp, cast_type_id, slot, inner, emit_tag, blame_loc);
    }
    // Issue #2624 Phase A: non-elided CoercionNode → CastOp + typed meta.
    stamp_last_castop_typed_meta(state, inner_type_id, cast_type_id, narrow_ev, emit_tag);
    return slot;
}
// Lower a type annotation.
static std::uint32_t lower_flat_type_annotation(
    LoweringState& state, const FlatAST& flat, StringPool& pool, NodeId id, const NodeView& v,
    const std::unordered_map<std::string, std::vector<aura::ir::IRFunction>,
                             aura::core::TransparentStringHash, std::equal_to<>>* cache,
    std::vector<std::string>* cache_hits) {
    // Issue #5941: (: name T) is a static declaration, not a value.
    if (flat.is_annot_declaration(id)) {
        auto slot = state.alloc_local();
        state.emit(IROpcode::ConstI64, slot, 0, 0);
        return slot;
    }
    // Lower the inner expression first
    auto inner_slot = lower_flat_expr(state, flat, pool, v.child(0), cache, cache_hits);
    // Check if coercion is needed: compare annotation type_id with inner type_id
    auto ann_type_id = flat.type_id(id);
    auto inner_type_id = flat.type_id(v.child(0));
    // Issue #4426: Int checked as Float keeps equal stamps (synthesize
    // returns the inner type). The name is the tag-4 target. Evidence
    // stays 0 so Rule 6c cannot treat the conversion as Dynamic.
    aura::core::TypeId named_float{};
    bool force_float = false;
    if (state.type_reg && inner_type_id != 0 && inner_type_id == state.type_reg->int_type().index &&
        (ann_type_id == 0 || ann_type_id == inner_type_id)) {
        if (auto named = float_annotation_type(pool, v, state.type_reg)) {
            named_float = *named;
            force_float = true;
        }
    }
    // Issue #5936: the annotation NAME is the contract. The checker stores
    // the inner type on a `(check e T)` node when it cannot narrow, which
    // made the target look identical and skipped the runtime check.
    std::uint32_t named_target = 0;
    if (!force_float && state.type_reg) {
        if (auto named = annotation_type(pool, flat.get(id), state.type_reg))
            named_target = named->index;
    }
    const std::uint32_t target_id =
        force_float ? named_float.index : (named_target != 0 ? named_target : ann_type_id);
    // Emit CastOp for type boundary when:
    // 1. Both types are known and differ (static → static coercion)
    // 2. Annotation is static but inner is dynamic (runtime type check)
    // 3. Int→Float name whose stamps matched (#4426)
    if (force_float || (target_id != 0 && inner_type_id != 0 && target_id != inner_type_id) ||
        (target_id != 0 && inner_type_id == 0)) {
        auto ann_tid = force_float ? named_float : aura::core::TypeId{target_id, 1};
        std::uint32_t type_tag = type_tag_for_coercion(ann_tid, state.type_reg);
        const auto narrow_ev = force_float ? 0u : state.current_narrowing_evidence;
        // Issue #1925: elide identity / Dynamic / narrow-proved at lower.
        if (can_elide_coercion_cast(target_id, inner_type_id, type_tag, narrow_ev,
                                    state.type_reg)) {
            return inner_slot;
        }
        // Issue #5933: `(: x T e)` checks a non-literal value. It keeps
        // the conversion tag because issue-19's contract accepts a
        // numeric string ("42") for an Int annotation; a failed
        // conversion is a TypeError instead of a silent 0.
        const std::uint32_t emit_tag = type_tag;
        auto slot = state.alloc_local();
        std::uint32_t blame_loc = 0;
        if (narrow_ev != 0) {
            state.emit_with_metadata(IROpcode::CastOp, target_id, 0, 0, narrow_ev, slot, inner_slot,
                                     emit_tag, blame_loc);
        } else {
            state.emit_with_type(IROpcode::CastOp, target_id, slot, inner_slot, emit_tag,
                                 blame_loc);
        }
        // Issue #2624 Phase A: stamp src/dst typed meta (non-elided).
        stamp_last_castop_typed_meta(state, inner_type_id, target_id, narrow_ev, emit_tag);
        return slot;
    }
    return inner_slot;
}
// Lower quote.
static std::uint32_t lower_flat_quote(
    LoweringState& state, const FlatAST& flat, StringPool& pool, NodeId id, const NodeView& v,
    const std::unordered_map<std::string, std::vector<aura::ir::IRFunction>,
                             aura::core::TransparentStringHash, std::equal_to<>>* cache,
    std::vector<std::string>* cache_hits) {
    // Inline simple literals
    if (!v.children.empty()) {
        auto cv = flat.get(v.child(0));
        if (cv.tag == NodeTag::LiteralInt) {
            if (cv.int_value == 0) {
                // () empty list → make_void
                auto slot = state.alloc_local();
                state.emit(IROpcode::ConstVoid, slot);
                return slot;
            }
            auto slot = state.alloc_local();
            emit_int_const(state, slot, cv.int_value);
            return slot;
        }
        if (cv.tag == NodeTag::LiteralFloat || cv.tag == NodeTag::LiteralString) {
            return lower_flat_expr(state, flat, pool, v.child(0), cache, cache_hits);
        }
        // Issue #2568: quoted symbols are data, not variable lookups.
        // Falling through to lower_flat_expr on a Variable emitted a
        // free-var load that returned 0 for unbound names — so
        // `(define d 'commit)` bound fixnum 0 under IR.
        //
        // Issue #4727: operands[2]==2 interns a SYMBOL atom (the
        // evaluator-global symbol table), matching the tree-walker's
        // datum conversion. The IR keeps only the name; identity is
        // resolved at materialization, so two compilation units (and
        // a workspace layer's own StringPool) still agree on eq?.
        if (cv.tag == NodeTag::Variable) {
            auto s = pool.resolve(cv.sym_id);
            auto si = state.module.add_string(std::string(s));
            auto slot = state.alloc_local();
            state.emit(IROpcode::ConstString, slot, si, /*symbol=*/2);
            return slot;
        }
    }
    // Non-trivial quoted data: lower as (cons car cdr) chain
    // Issue #2482: empty quote / missing cons → ConstVoid (not fixnum 0).
    if (v.children.empty() || !state.primitives) {
        auto slot = state.alloc_local();
        state.emit(IROpcode::ConstVoid, slot);
        return slot;
    }
    auto cons_slot = state.primitives->slot_for_name("cons");
    if (cons_slot >= state.primitives->slot_count()) {
        auto slot = state.alloc_local();
        state.emit(IROpcode::ConstVoid, slot);
        return slot;
    }
    auto cons_fn = state.alloc_local();
    state.emit(IROpcode::Primitive, cons_fn, static_cast<std::uint32_t>(cons_slot));
    // Recursive helper: lower a quoted value as data
    // For lists/pairs, lower each car/cdr with Quote semantics
    // i.e. (1 2) as data is cons(1, cons(2, ())) with () = void (#2482).
    std::function<std::uint32_t(NodeId)> lower_q;
    lower_q = [&](NodeId nid) -> std::uint32_t {
        if (nid == ast::NULL_NODE || nid >= flat.size()) {
            auto s = state.alloc_local();
            state.emit(IROpcode::ConstVoid, s);
            return s;
        }
        auto nv = flat.get(nid);
        // Simple literals
        if (nv.tag == NodeTag::LiteralInt) {
            auto s = state.alloc_local();
            // Issue #4490: quoted #t / #f stay booleans.
            // Issue #4635: () inside quoted data is the empty list. The
            // atom (quote ()) is handled above; a nested () used to become
            // fixnum 0 here, so (equal? (foldl cons '() xs) '(((()) . 1) . 2 . 3))
            // was #f under --ir and --emit-c.
            if (nv.marker == ast::SyntaxMarker::BoolLiteral)
                state.emit(IROpcode::ConstBool, s, nv.int_value != 0 ? 1 : 0);
            else if (nv.marker == ast::SyntaxMarker::EmptyList)
                state.emit(IROpcode::ConstVoid, s);
            else
                emit_int_const(state, s, nv.int_value);
            return s;
        }
        if (nv.tag == NodeTag::LiteralFloat || nv.tag == NodeTag::LiteralString) {
            return lower_flat_expr(state, flat, pool, nid, cache, cache_hits);
        }
        // Issue #2568 / #4727: symbol atoms inside quoted lists are
        // interned symbols (operands[2]==2), same as the atom case.
        if (nv.tag == NodeTag::Variable) {
            auto s = pool.resolve(nv.sym_id);
            auto si = state.module.add_string(std::string(s));
            auto slot = state.alloc_local();
            state.emit(IROpcode::ConstString, slot, si, /*symbol=*/2);
            return slot;
        }
        // Lists: Pair or Call as data
        if (nv.tag == NodeTag::Pair) {
            // Dotted pair: (car . cdr) → cons(lower_q(car), lower_q(cdr))
            auto left = nv.children.empty() ? ast::NULL_NODE : nv.child(0);
            auto right = nv.children.size() > 1 ? nv.child(1) : ast::NULL_NODE;
            auto left_slot = lower_q(left);
            auto right_slot = lower_q(right);
            // Call cons(left, right)
            auto ab = state.alloc_local();
            state.emit(IROpcode::Local, ab, left_slot);
            state.alloc_local();
            auto cd = state.local_count - 1;
            state.emit(IROpcode::Local, static_cast<std::uint32_t>(cd), right_slot);
            auto rs = state.alloc_local();
            state.emit(IROpcode::Call, cons_fn, ab, 2, rs);
            return rs;
        }
        if (nv.tag == NodeTag::Call && !nv.children.empty() &&
            flat.get(nv.child(0)).tag == NodeTag::Variable &&
            pool.resolve(flat.get(nv.child(0)).sym_id) == "#vector") {
            // Issue #4490: quoted #( ... ) → vector(elem...) of the
            // quoted elements (parser reserved callee "#vector").
            auto vec_slot = state.primitives->slot_for_name("vector");
            if (vec_slot < state.primitives->slot_count()) {
                std::vector<std::uint32_t> elems;
                for (std::size_t ci = 1; ci < nv.children.size(); ++ci)
                    elems.push_back(lower_q(nv.child(ci)));
                auto vec_fn = state.alloc_local();
                state.emit(IROpcode::Primitive, vec_fn, static_cast<std::uint32_t>(vec_slot));
                auto first = state.alloc_local();
                if (!elems.empty())
                    state.emit(IROpcode::Local, first, elems[0]);
                for (std::size_t ei = 1; ei < elems.size(); ++ei) {
                    auto slot = state.alloc_local();
                    state.emit(IROpcode::Local, slot, elems[ei]);
                }
                auto rs = state.alloc_local();
                state.emit(IROpcode::Call, vec_fn, first, static_cast<std::uint32_t>(elems.size()),
                           rs);
                return rs;
            }
        }
        if (nv.tag == NodeTag::Call) {
            // Proper list: (a b c) → cons(a, cons(b, cons(c, ()))) void tail (#2482)
            auto tail_s = state.alloc_local();
            state.emit(IROpcode::ConstVoid, tail_s);
            for (int ci = static_cast<int>(nv.children.size()) - 1; ci >= 0; --ci) {
                auto elem_s = lower_q(nv.child(ci));
                auto ab = state.alloc_local();
                state.emit(IROpcode::Local, ab, elem_s);
                state.alloc_local();
                auto cd = state.local_count - 1;
                state.emit(IROpcode::Local, static_cast<std::uint32_t>(cd), tail_s);
                auto rs = state.alloc_local();
                state.emit(IROpcode::Call, cons_fn, ab, 2, rs);
                tail_s = rs;
            }
            return tail_s;
        }
        // Unknown node type
        return lower_flat_expr(state, flat, pool, nid, cache, cache_hits);
    };
    return lower_q(v.child(0));
}
// Lower set!.
static std::uint32_t
lower_flat_set(LoweringState& state, const FlatAST& flat, StringPool& pool, NodeId id,
               const NodeView& v,
               const std::unordered_map<std::string, std::vector<aura::ir::IRFunction>,
                                        aura::core::TransparentStringHash, std::equal_to<>>* cache,
               std::vector<std::string>* cache_hits) {
    auto name = pool.resolve(v.sym_id);
    auto val_id = v.children.empty() ? NULL_NODE : v.child(0);
    auto val_slot = lower_flat_expr(state, flat, pool, val_id, cache, cache_hits);
    // Issue #5677: a lexical binding wins over a same-named top-level
    // value cell. The old order wrote the global cell first, so
    // (let ((sum 0)) (set! sum 7)) mutated the prelude's sum and the local
    // read stayed 0. A *captured* free var that names a live top-level
    // value cell still writes that cell (Issue #4865), because the
    // captured slot is only a copy of the evaluator cell.
    const auto value_cell_slot = [&](const std::string& key) -> std::optional<std::uint32_t> {
        if (state.value_cells) {
            auto vc_it = state.value_cells->find(key);
            if (vc_it != state.value_cells->end())
                return static_cast<std::uint32_t>(vc_it->second);
        }
        if (const auto* slots = call_slot_cells()) {
            auto sit = slots->find(key);
            if (sit != slots->end())
                return static_cast<std::uint32_t>(sit->second);
        }
        return std::nullopt;
    };
    for (auto it = state.scopes.rbegin(); it != state.scopes.rend(); ++it) {
        auto found = it->find(name);
        if (found == it->end())
            continue;
        auto& binding = found->second;
        if (binding.kind == BindingKind::Cell) {
            const bool rhs_is_linear = val_id != NULL_NODE && val_id < flat.size() &&
                                       flat.get(val_id).tag == NodeTag::Linear;
            if (rhs_is_linear)
                state.emit(IROpcode::CellSet, binding.slot, val_slot, 0xFFFFFFFEu);
            else
                state.emit(IROpcode::CellSet, binding.slot, val_slot);
            return val_slot;
        }
        if (binding.kind == BindingKind::Captured) {
            // #4865: the slot only mirrors the evaluator cell; keep the
            // side effect on the cell the program will read next.
            if (auto cell = value_cell_slot(std::string(name))) {
                state.emit(IROpcode::TopCellStore, *cell, val_slot);
                return val_slot;
            }
        }
        // For local vars, just update the slot value
        state.emit(IROpcode::Local, binding.slot, val_slot);
        return val_slot;
    }
    if (auto cell = value_cell_slot(std::string(name))) {
        state.emit(IROpcode::TopCellStore, *cell, val_slot);
        return val_slot;
    }
    // Issue #3927: name not in lambda scopes (write-only free
    // var filtered out, or REPL value-define cell). Caller
    // cache_define skips IR when the body set!s a non-local.
    return val_slot;
}
// Lower begin.
static std::uint32_t lower_flat_begin(
    LoweringState& state, const FlatAST& flat, StringPool& pool, NodeId id, const NodeView& v,
    const std::unordered_map<std::string, std::vector<aura::ir::IRFunction>,
                             aura::core::TransparentStringHash, std::equal_to<>>* cache,
    std::vector<std::string>* cache_hits) {
    // First pass: pre-bind all define names for mutual recursion support.
    // Each define gets a Cell that all sibling defines can reference.
    if (!state.scopes.empty()) {
        auto& scope = state.scopes.back();
        for (auto c : v.children) {
            if (c < flat.size() && flat.get(c).tag == NodeTag::Define) {
                auto name = pool.resolve(flat.get(c).sym_id);
                if (scope.find(name) == scope.end()) {
                    auto ci = state.alloc_local();
                    state.emit(IROpcode::NewCell, ci);
                    scope[std::string(name)] = Binding{BindingKind::Cell, ci};
                }
            }
        }
    } else {
        state.scopes.push_back({});
        auto& scope = state.scopes.back();
        for (auto c : v.children) {
            if (c < flat.size() && flat.get(c).tag == NodeTag::Define) {
                auto name = pool.resolve(flat.get(c).sym_id);
                auto ci = state.alloc_local();
                state.emit(IROpcode::NewCell, ci);
                scope[std::string(name)] = Binding{BindingKind::Cell, ci};
            }
        }
    }
    // Second pass: lower all children — defines find their pre-bound cells
    // Issue #4552: an error value from a non-tail child leaves the
    // body (tree-walker begin parity, #2570). Issue #4899: this holds
    // at the top level too. The entry function used to discard a
    // statement-position error value, so `(car 5)` at the top of a
    // program printed nothing and the run exited 0 while the tree
    // walker raised it. The value now escapes every non-tail
    // statement; file mode turns the escaped value into a located
    // diagnostic at the service boundary.
    std::uint32_t last_slot = 0;
    for (std::size_t bi = 0; bi < v.children.size(); ++bi) {
        const auto c = v.child(bi);
        last_slot = lower_flat_expr(state, flat, pool, c, cache, cache_hits);
        if (bi + 1 < v.children.size() && !form_cannot_be_error(flat, c)) {
            // The Return that escapes carries this statement's source
            // node, so the error value can be located (#4899).
            const auto prev_source = state.current_source_id;
            state.current_source_id = c;
            emit_error_escape(state, last_slot);
            state.current_source_id = prev_source;
        }
    }
    if (!v.children.empty())
        return last_slot;
    auto slot = state.alloc_local();
    state.emit(IROpcode::ConstI64, slot, 0, 0);
    return slot;
}
// Lower define.
static std::uint32_t lower_flat_define(
    LoweringState& state, const FlatAST& flat, StringPool& pool, NodeId id, const NodeView& v,
    const std::unordered_map<std::string, std::vector<aura::ir::IRFunction>,
                             aura::core::TransparentStringHash, std::equal_to<>>* cache,
    std::vector<std::string>* cache_hits) {
    auto name = pool.resolve(v.sym_id);
    if (v.sym_id != INVALID_SYM) {
        hotness::lifecycle_note_binding(flat.name_res_uid(), static_cast<std::uint32_t>(v.sym_id),
                                        name, flat.mutation_log_size());
    }
    auto val_id = v.children.empty() ? NULL_NODE : v.child(0);
    auto& scope = state.scopes.empty() ? (state.scopes.push_back({}), state.scopes.back())
                                       : state.scopes.back();
    // Check if already pre-bound by Begin handler (for mutual recursion).
    // If a Cell binding exists, reuse it (no NewCell needed).
    auto existing = scope.find(name);
    bool has_cell = (existing != scope.end() && existing->second.kind == BindingKind::Cell);
    std::uint32_t ci = 0;
    if (has_cell) {
        ci = existing->second.slot;
    } else {
        // Pre-bind the name as a Cell BEFORE lowering the value so that
        // self-references in the lambda body find the cell (like letrec).
        ci = state.alloc_local();
        state.emit(IROpcode::NewCell, ci);
        scope[std::string(name)] = Binding{BindingKind::Cell, ci};
    }
    // Now lower the value — self-references inside a lambda CellGet the
    // pre-bound cell. A bare `(define name name)` is the #4789 re-export:
    // the RHS must see the primitive, not the empty cell.
    std::string saved_reexport = std::move(state.reexport_name);
    state.reexport_name.clear();
    if (val_id != NULL_NODE && val_id < flat.size()) {
        const auto vv = flat.get(val_id);
        if (vv.tag == NodeTag::Variable && pool.resolve(vv.sym_id) == name)
            state.reexport_name.assign(name.begin(), name.end());
    }
    // Issue #4568: stamp the define name onto the lambda this value
    // lowers, then drop it so a later define does not inherit it.
    const bool stamp_feedback = state.feedback_define_name.empty();
    if (stamp_feedback) {
        state.feedback_define_name.assign(name.begin(), name.end());
        state.feedback_define_sym = static_cast<std::uint32_t>(v.sym_id);
        state.feedback_define_node = static_cast<std::uint32_t>(id);
    }
    auto val_slot = lower_flat_expr(state, flat, pool, val_id, cache, cache_hits);
    if (stamp_feedback) {
        state.feedback_define_name.clear();
        state.feedback_define_sym = 0xffffffffu;
        state.feedback_define_node = 0xffffffffu;
    }
    state.reexport_name = std::move(saved_reexport);
    // Issue #5173: define init. operands[2] is outside CellSet's
    // operand_count so DCE does not treat it as a slot. The JIT writes
    // it through the bind entry (no user Mutate choke).
    state.emit(IROpcode::CellSet, ci, val_slot, 0xFFFFFFFFu);
    return val_slot;
}
// Lower let and letrec.
static std::uint32_t
lower_flat_let(LoweringState& state, const FlatAST& flat, StringPool& pool, NodeId id,
               const NodeView& v,
               const std::unordered_map<std::string, std::vector<aura::ir::IRFunction>,
                                        aura::core::TransparentStringHash, std::equal_to<>>* cache,
               std::vector<std::string>* cache_hits) {
    bool rec = (v.tag == NodeTag::LetRec);
    auto name = pool.resolve(v.sym_id);
    auto val_id = v.children.empty() ? NULL_NODE : v.child(0);
    auto body_id = v.children.size() < 2 ? NULL_NODE : v.child(1);
    if (rec) {
        // letrec: create cell, bind, init
        auto ci = state.alloc_local();
        state.emit(IROpcode::NewCell, ci);
        state.scopes.push_back({});
        auto& scope = state.scopes.back();
        scope[std::string(name)] = Binding{BindingKind::Cell, ci};
        // Issue #4588: an error init is not a binding. The body
        // stays in the continuation and does not run.
        auto val_slot = lower_data_operand(state, flat, pool, val_id, cache, cache_hits, true);
        // Issue #5173: letrec init (see define's CellSet flag).
        state.emit(IROpcode::CellSet, ci, val_slot, 0xFFFFFFFFu);
        auto body_slot = lower_flat_expr(state, flat, pool, body_id, cache, cache_hits);
        state.scopes.pop_back();
        return body_slot;
    } else {
        // Issue #4359: (let () body) has no binding.
        if (v.sym_id == INVALID_SYM)
            return lower_flat_expr(state, flat, pool, body_id, cache, cache_hits);
        // let: use Cell binding (like evaluator fix 3392d77)
        // so that set! can find the mutable Cell inside closures
        const std::size_t borrow_mark = state.active_let_borrows.size();
        auto ci = state.alloc_local();
        state.emit(IROpcode::NewCell, ci);
        // Issue #4588: same as letrec. Do not run the body.
        auto val_slot = lower_data_operand(state, flat, pool, val_id, cache, cache_hits, true);
        // Issue #5173: let init (see define's CellSet flag).
        state.emit(IROpcode::CellSet, ci, val_slot, 0xFFFFFFFFu);
        state.scopes.push_back({});
        auto& scope = state.scopes.back();
        scope[std::string(name)] = Binding{BindingKind::Cell, ci};
        auto body_slot = lower_flat_expr(state, flat, pool, body_id, cache, cache_hits);
        state.scopes.pop_back();
        while (state.active_let_borrows.size() > borrow_mark) {
            const auto b = state.active_let_borrows.back();
            state.active_let_borrows.pop_back();
            if (b.func == state.cur_func && state.cur_func && !state.cur_func->blocks.empty()) {
                auto tmp = state.alloc_local();
                state.emit(IROpcode::RefCountOp, tmp, b.inner_slot, b.is_mut ? 3u : 2u);
                if (!state.cur_func->blocks[state.cur_block].instructions.empty())
                    state.cur_func->blocks[state.cur_block].instructions.back().operands[3] =
                        b.target_enc;
            }
        }
        return body_slot;
    }
}
namespace {
    // Names a lambda body reads or writes that are not its parameters.
    // Issue #5532: the set is SymId. A string is built once per free name
    // after the walk, not once per Variable. A nested lambda binds its
    // own parameters for the body scan so those uses are not inserted;
    // the body is still scanned, because this function's scope stack is
    // replaced while the body is lowered and a name used only inside the
    // nested lambda still has to be captured here.
    struct FreeVarWalker {
        const FlatAST& flat;
        std::unordered_set<SymId>& free;
        std::unordered_set<SymId>& bound;
        void walk(NodeId nid) {
            if (nid == NULL_NODE || nid >= flat.size())
                return;
            auto nv = flat.get(nid);
            switch (nv.tag) {
                case NodeTag::Variable: {
                    if (nv.sym_id != INVALID_SYM && !bound.contains(nv.sym_id))
                        free.insert(nv.sym_id);
                    break;
                }
                case NodeTag::Set: {
                    // Issue #3927: set! of a free cell is a store.
                    // Collecting only Variable reads dropped
                    // write-only top-level cells, so the body
                    // Set missed scopes and was a no-op while
                    // later < / = / - const-folded the init.
                    if (nv.sym_id != INVALID_SYM && !bound.contains(nv.sym_id))
                        free.insert(nv.sym_id);
                    for (auto c : nv.children)
                        walk(c);
                    break;
                }
                case NodeTag::Lambda: {
                    std::unordered_set<SymId> nested = bound;
                    for (auto p : nv.params)
                        nested.insert(p);
                    FreeVarWalker inner{flat, free, nested};
                    for (auto c : nv.children)
                        inner.walk(c);
                    break;
                }
                case NodeTag::LiteralInt:
                case NodeTag::LiteralString:
                    break;
                default:
                    for (auto c : nv.children)
                        walk(c);
                    break;
            }
        }
    };
} // namespace
// Lower a lambda to an IR function and a closure.
static std::uint32_t lower_flat_lambda(
    LoweringState& state, const FlatAST& flat, StringPool& pool, NodeId id, const NodeView& v,
    const std::unordered_map<std::string, std::vector<aura::ir::IRFunction>,
                             aura::core::TransparentStringHash, std::equal_to<>>* cache,
    std::vector<std::string>* cache_hits) {
    // Native lambda lowering: create a new IRFunction, lower body
    // via lower_flat_expr, emit MakeClosure.
    auto param_span = v.params;
    std::vector<std::string> param_names;
    for (auto pid : param_span)
        param_names.push_back(std::string(pool.resolve(pid)));
    // Collect free variables: vars in body not in param list.
    // Issue #5532: walk by SymId, then resolve each free id once.
    std::unordered_set<SymId> free_ids;
    std::unordered_set<SymId> bound_ids(param_span.begin(), param_span.end());
    FreeVarWalker{flat, free_ids, bound_ids}.walk(v.child(0));
    std::unordered_set<std::string> free_set;
    free_set.reserve(free_ids.size());
    for (auto sid : free_ids) {
        auto name = pool.resolve(sid);
        if (!name.empty())
            free_set.emplace(name);
    }
    // Filter to only vars actually in scope.
    // Issue #2292: exclude self_name — self-recursion uses
    // MakeClosure(self_func_id), not a free-var cell capture.
    std::vector<std::string> free_vars;
    for (auto& fv : free_set) {
        if (!state.self_name.empty() && fv == state.self_name)
            continue;
        bool in_scope = false;
        for (auto it = state.scopes.rbegin(); it != state.scopes.rend(); ++it) {
            if (it->find(fv) != it->end()) {
                in_scope = true;
                break;
            }
        }
        // Issue #4764: a nested define (an internal define inside a
        // lambda) is pre-bound as a Cell in the enclosing scope. It
        // must be captured from that cell even when the workspace
        // value-cell sync also knows its name from a leaked top_env
        // binding: otherwise the self-call lowered to a TopCellLoad
        // of the stale tree-walker closure and failed with
        // "eval_flat: invalid closure".
        if (in_scope) {
            free_vars.push_back(fv);
            continue;
        }
        // Issue #4865: a top-level value define must stay a live
        // cell reference (TopCellLoad / TopCellStore); capturing
        // it by value made set! write the lambda's copy.
        if (state.value_cells && state.value_cells->find(fv) != state.value_cells->end())
            continue;
    }
    // Create new IR function.
    // Issue #4568: a define's own lambda keeps the define name so
    // type feedback is keyed by that name. Nested lambdas (self
    // already active, or the define name already consumed) stay
    // "__lambda__".
    IRFunction func;
    func.name = "__lambda__";
    const bool define_unit = !state.feedback_define_name.empty();
    if (define_unit) {
        func.name = state.feedback_define_name;
        state.feedback_define_name.clear();
    } else if (!state.self_name.empty() && !state.self_func_active) {
        func.name = state.self_name;
    }
    // Issue #6025: hotness unit key (define symbol + source node + body id).
    // Anonymous lambdas and named-let bodies keep an invalid define_sym; the
    // source-node / body-id pair still identifies them.
    func.hot_source_id = flat.name_res_uid();
    func.hot_define_sym = define_unit ? state.feedback_define_sym : 0xffffffffu;
    func.hot_source_node = define_unit && state.feedback_define_node != 0xffffffffu
                               ? state.feedback_define_node
                               : static_cast<std::uint32_t>(id);
    func.hot_body_id = static_cast<std::uint32_t>(v.child(0));
    if (define_unit) {
        state.feedback_define_sym = 0xffffffffu;
        state.feedback_define_node = 0xffffffffu;
    }
    func.entry_block = 0;
    func.blocks.push_back({0, {}, {}});
    func.params = param_names;
    func.arg_count = static_cast<std::uint32_t>(param_names.size());
    func.variadic = (v.int_value != 0);
    func.region = state.region;
    // Issue #150 Phase 1b: if the user wrapped this
    // lambda in a (performance-region ...) or
    // (evolution-region ...) Aura form, the parser
    // recorded the region in the FlatAST's
    // region_by_lambda_id_ side-table. Look it up and
    // override the IRFunction's region. This is the
    // write-side that makes the annotation take effect:
    // without this lookup, the parser-side hint
    // (Phase 1) is just data in a side-table that
    // nothing consumes.
    if (auto opt_r = flat.get_function_region_for_lambda(id)) {
        func.region = static_cast<aura::ir::Region>(*opt_r);
    }
    // Save parent state
    auto* saved_func = state.cur_func;
    auto saved_block = state.cur_block;
    auto saved_locals = state.local_count;
    auto saved_scopes = std::move(state.scopes);
    auto saved_env_slot = state.env_slot;
    auto saved_fv_map = std::move(state.free_var_map);
    auto saved_self_func_id = state.self_func_id;
    auto saved_self_func_active = state.self_func_active;
    // Issue #4552: an enclosing try handler is a block of the
    // parent function, not of this lambda.
    auto saved_err_escapes = std::move(state.err_escapes);
    state.err_escapes.clear();
    ++state.lambda_depth;
    // Issue #2292: pre-allocate function id so self-references inside
    // the body can emit MakeClosure(self_func_id) before add_function.
    // Only claim when this is the define's own lambda (self_name set and
    // no outer self_func active yet). Nested lambdas keep the outer id.
    // self_func_id may be 0 — track with self_func_active.
    std::optional<std::uint32_t> preclaimed_fid;
    if (!state.self_name.empty() && !state.self_func_active) {
        IRFunction placeholder;
        placeholder.name = "__self_placeholder__";
        placeholder.entry_block = 0;
        placeholder.blocks.push_back({0, {}, {}});
        preclaimed_fid = state.module.add_function(std::move(placeholder));
        state.self_func_id = *preclaimed_fid;
        state.self_func_active = true;
    }
    state.cur_func = &func;
    state.cur_block = 0;
    state.local_count = 0;
    state.free_var_map.clear();
    state.env_slot = state.alloc_local(); // placeholder
    state.scopes.push_back({});
    // Load captured free vars from env prefix
    for (std::size_t i = 0; i < free_vars.size(); ++i) {
        auto& fv = free_vars[i];
        auto slot = state.alloc_local();
        state.emit(IROpcode::Arg, slot, static_cast<std::uint32_t>(i));
        // Check if this free var is a letrec cell in the outer scope
        bool is_cell = false;
        for (auto it = saved_scopes.rbegin(); it != saved_scopes.rend(); ++it) {
            auto found = it->find(fv);
            if (found != it->end() && found->second.kind == BindingKind::Cell) {
                is_cell = true;
                break;
            }
        }
        if (is_cell) {
            // Cell capture stays a Cell. Capture copies the cell
            // value into the closure env. Arg copies that value
            // through (#4439). CellGet and CellSet use cell_heap_.
            state.scopes.back()[fv] = Binding{BindingKind::Cell, slot};
            state.free_var_map[fv] = static_cast<std::uint32_t>(i);
            state.cell_free_vars.insert(fv);
        } else {
            state.scopes.back()[fv] = Binding{BindingKind::Captured, slot};
            state.free_var_map[fv] = static_cast<std::uint32_t>(i);
        }
    }
    // Bind parameters
    for (std::size_t i = 0; i < param_names.size(); ++i) {
        auto slot = state.alloc_local();
        state.emit(IROpcode::Arg, slot, static_cast<std::uint32_t>(free_vars.size() + i));
        state.scopes.back()[param_names[i]] = Binding{BindingKind::Local, slot};
        // Issue #5567: a resolvable parameter annotation is a static
        // assumption for the slot. Consuming backends (JIT entry guard,
        // AOT-C) must guard or fall back before trusting it.
        if (i < v.param_annotations.size() && v.param_annotations[i] != NULL_NODE &&
            state.type_reg) {
            auto ann = flat.get(v.param_annotations[i]);
            auto named = annotation_type(pool, ann, state.type_reg);
            if (!named)
                continue;
            const auto tag = state.type_reg->tag_of(*named);
            // Issue #5933: every annotated value parameter is checked at
            // entry, independent of the caller's lowering path. b01/c01
            // showed a call-site CastOp is inserted for some argument
            // shapes and not others; the callee owns the contract.
            const auto base_tag = type_tag_for_coercion(*named, state.type_reg);
            if (tag == aura::core::TypeTag::FLOAT || base_tag == 0 || base_tag == 1 ||
                base_tag == 2) {
                // Issue #5952: the raw OpArg result otherwise inherits the
                // enclosing lambda's function type (AOT-C saw a FUNC tag
                // and refused to specialize). The annotation is the static
                // assumption for this slot; the CastOp below remains the
                // runtime check.
                static const bool emit_c_lower = []() {
                    const char* env = std::getenv("AURA_EMIT_C_LOWER");
                    return env != nullptr && env[0] == '1';
                }();
                if (emit_c_lower && state.cur_func &&
                    state.cur_block < state.cur_func->blocks.size()) {
                    auto& insns = state.cur_func->blocks[state.cur_block].instructions;
                    if (!insns.empty() && insns.back().opcode == IROpcode::Arg)
                        insns.back().type_id = named->index;
                }
                // Float converts an Int at entry (#4426). Int/String/Bool
                // use the strict tag: a non-matching runtime value raises
                // a TypeError instead of becoming 0.
                auto cast_slot = state.alloc_local();
                state.emit_with_type(IROpcode::CastOp, named->index, cast_slot, slot,
                                     checked_cast_tag(base_tag), 0);
                stamp_last_castop_typed_meta(state, /*src=*/0, named->index, 0,
                                             checked_cast_tag(base_tag));
                state.scopes.back()[param_names[i]] = Binding{BindingKind::Local, cast_slot};
                continue;
            }
            // Int/Bool/String/pair/record/... annotations carry a static
            // type with no entry conversion; stamp the Arg result slot so
            // the slot-type column exposes it. DYNAMIC and non-value
            // annotations stay unstamped.
            const bool value_type =
                tag == aura::core::TypeTag::INT || tag == aura::core::TypeTag::BOOL ||
                tag == aura::core::TypeTag::STRING || tag == aura::core::TypeTag::PAIR ||
                tag == aura::core::TypeTag::VECTOR || tag == aura::core::TypeTag::CLOSURE ||
                tag == aura::core::TypeTag::FUNC || tag == aura::core::TypeTag::RECORD ||
                tag == aura::core::TypeTag::VARIANT || tag == aura::core::TypeTag::LINEAR ||
                tag == aura::core::TypeTag::HASH;
            if (value_type && state.cur_func && state.cur_block < state.cur_func->blocks.size()) {
                auto& insns = state.cur_func->blocks[state.cur_block].instructions;
                if (!insns.empty() && insns.back().opcode == IROpcode::Arg)
                    insns.back().type_id = named->index;
            }
        }
    }
    // Lower body via native FlatAST path
    auto body_slot = lower_flat_expr(state, flat, pool, v.child(0), cache, cache_hits);
    state.emit(IROpcode::Return, body_slot);
    func.local_count = state.local_count;
    // Restore parent state
    state.cur_func = saved_func;
    state.cur_block = saved_block;
    state.local_count = saved_locals;
    state.scopes = std::move(saved_scopes);
    state.env_slot = saved_env_slot;
    state.free_var_map = std::move(saved_fv_map);
    state.self_func_id = saved_self_func_id;
    state.self_func_active = saved_self_func_active;
    state.err_escapes = std::move(saved_err_escapes);
    --state.lambda_depth;
    func.free_vars = free_vars;
    if (!state.current_flat)
        std::println("DEBUG: current_flat NULL at lambda bridge data");
    if (!state.current_pool)
        std::println("DEBUG: current_pool NULL at lambda bridge data");
    std::uint32_t fid = 0;
    if (preclaimed_fid) {
        // Issue #2292: replace the self-placeholder in place.
        func.id = *preclaimed_fid;
        state.module.functions[*preclaimed_fid] = std::move(func);
        fid = *preclaimed_fid;
        if (state.module.closure_bridge.size() <= fid)
            state.module.closure_bridge.resize(fid + 1);
    } else {
        fid = state.module.add_function(std::move(func));
    }
    // Issue #3263: propagate SyntaxMarker from the source Lambda
    // node into the IRFunction (#246 / #2177). Sample marker once
    // (no TOCTOU / double lookup). quote_lambda marker copy
    // requires current_flat; the old else bumped stripped on
    // nullptr — unreachable and a lie (no-flat is not stripped).
    // Full: contract_assert. Soft/Off: skip (zero extra).
    contract_assert(state.current_flat != nullptr);
    if (state.current_flat) {
        const auto m = state.current_flat->marker(v.id);
        state.module.functions[fid].marker = static_cast<std::uint8_t>(m);
        if (m == aura::ast::SyntaxMarker::MacroIntroduced)
            aura_record_aot_marker_propagated(1);
    }
    // Store bridge data for tree-walker compatibility
    if (state.current_flat && state.current_pool) {
        // Issue #224 Cycle 2: shared_ptr-based bridge. The
        // shared_ptr is a non-owning view (no-op deleter) that
        // keeps the FlatAST/StringPool alive as long as this
        // bridge exists. The arena remains the actual owner.
        auto flat_sp = std::shared_ptr<const aura::ast::FlatAST>(state.current_flat,
                                                                 [](const aura::ast::FlatAST*) {});
        auto pool_sp = std::shared_ptr<const aura::ast::StringPool>(
            state.current_pool, [](const aura::ast::StringPool*) {});
        state.module.set_closure_bridge(fid, std::move(flat_sp), std::move(pool_sp), v.child(0));
        if (g_lowering_hooks.on_quote_lambda_bridge_copy)
            g_lowering_hooks.on_quote_lambda_bridge_copy();
        if (g_lowering_hooks.on_env_version_resync)
            g_lowering_hooks.on_env_version_resync();
        // Save lambda body source for bridge fallback re-parse
        auto body_src = unparse_node(*state.current_flat, *state.current_pool, v.child(0));
        state.module.set_closure_body_source(fid, body_src);
    }
    auto slot = state.alloc_local();
    state.emit(IROpcode::MakeClosure, slot, fid, static_cast<std::uint32_t>(free_vars.size()));
    // Capture each free variable into the closure
    // Cell values (CellRef) are captured directly — CellGet/CellSet
    // in the lambda body dereference via cell_heap_ for read/write.
    for (std::size_t i = 0; i < free_vars.size(); ++i) {
        auto& fv = free_vars[i];
        for (auto it = state.scopes.rbegin(); it != state.scopes.rend(); ++it) {
            auto found = it->find(fv);
            if (found != it->end()) {
                auto& binding = found->second;
                auto cslot = state.alloc_local();
                state.emit(IROpcode::Local, cslot, binding.slot);
                state.emit(IROpcode::Capture, slot, static_cast<std::uint32_t>(i), cslot);
                break;
            }
        }
    }
    return slot;
}
// Lower if to Branch and a merge slot.
static std::uint32_t
lower_flat_if(LoweringState& state, const FlatAST& flat, StringPool& pool, NodeId id,
              const NodeView& v,
              const std::unordered_map<std::string, std::vector<aura::ir::IRFunction>,
                                       aura::core::TransparentStringHash, std::equal_to<>>* cache,
              std::vector<std::string>* cache_hits) {
    auto cond_slot = lower_flat_expr(state, flat, pool, v.child(0), cache, cache_hits);
    auto then_blk = state.alloc_block();
    auto else_blk = state.alloc_block();
    auto merge_blk = state.alloc_block();
    // Issue #280 / #1925: attach if-predicate narrow_evidence to
    // Branch AND keep it live while lowering the then-branch so
    // Coercion / Call-arg / TypeAnnotation CastOps inside the
    // refined arm inherit occurrence proof (post-mutate zero-overhead).
    // Else-arm clears evidence (negation may refine differently).
    const std::uint32_t if_narrow_ev = state.current_narrowing_evidence;
    if (if_narrow_ev != 0) {
        state.emit_with_metadata(IROpcode::Branch, 0, 0, 0, if_narrow_ev, cond_slot, then_blk,
                                 else_blk);
    } else {
        state.emit(IROpcode::Branch, cond_slot, then_blk, else_blk);
    }
    auto phi_slot = state.alloc_local();
    state.cur_block = then_blk;
    state.current_narrowing_evidence = if_narrow_ev;
    auto then_val = lower_flat_expr(state, flat, pool, v.child(1), cache, cache_hits);
    state.emit(IROpcode::Local, phi_slot, then_val);
    state.emit(IROpcode::Jump, merge_blk);
    state.cur_block = else_blk;
    state.current_narrowing_evidence = 0;
    // #4502 step 4: a missing else is the unspecified value
    // (ConstVoid ops[1] = 1), matching the interpreter; it used to
    // lower NULL_NODE to fixnum 0.
    std::uint32_t else_val = 0;
    if (v.children.size() < 3 || v.child(2) == NULL_NODE) {
        else_val = state.alloc_local();
        state.emit(IROpcode::ConstVoid, else_val, 1);
    } else {
        else_val = lower_flat_expr(state, flat, pool, v.child(2), cache, cache_hits);
    }
    state.emit(IROpcode::Local, phi_slot, else_val);
    state.emit(IROpcode::Jump, merge_blk);
    // Merge: no inherited narrow from this if.
    state.current_narrowing_evidence = 0;
    state.cur_block = merge_blk;
    return phi_slot;
}
// Lower a variable from a local, a capture, or a cell.
static std::uint32_t lower_flat_variable(
    LoweringState& state, const FlatAST& flat, StringPool& pool, NodeId id, const NodeView& v,
    const std::unordered_map<std::string, std::vector<aura::ir::IRFunction>,
                             aura::core::TransparentStringHash, std::equal_to<>>* cache,
    std::vector<std::string>* cache_hits) {
    auto name = pool.resolve(v.sym_id);
    // Issue #4321: :foo is a keyword literal, same split as
    // eval_flat. An unknown name used to fall through to
    // ConstI64 0, so (query :find …) saw op 0 and
    // :sync-query-index? was ignored. A LiteralString whose
    // text starts with ':' stays a string (operands[2]==0).
    if (!name.empty() && name[0] == ':') {
        auto si = state.module.add_string(std::string(name));
        auto slot = state.alloc_local();
        state.emit(IROpcode::ConstString, slot, si, /*keyword=*/1);
        return slot;
    }
    // Issue #2292: self-recursion must emit MakeClosure(self_func_id)
    // BEFORE outer Define's Cell binding is consulted. Otherwise the
    // body captures a cell that is empty in a fresh IRInterpreter
    // (call-site re-lower of (fact N)), and Call returns 0.
    // Issue #2826: matches_self_name() ANDS self_func_active (id may be 0).
    if (state.matches_self_name(name)) {
        auto slot = state.alloc_local();
        state.emit(IROpcode::MakeClosure, slot, state.self_func_id, 0);
        return slot;
    }
    // Look up in scope chain
    for (auto it = state.scopes.rbegin(); it != state.scopes.rend(); ++it) {
        auto found = it->find(name);
        if (found != it->end()) {
            auto& binding = found->second;
            auto slot = state.alloc_local();
            switch (binding.kind) {
                case BindingKind::Local:
                    state.emit(IROpcode::Local, slot, binding.slot);
                    break;
                case BindingKind::Captured:
                    state.emit(IROpcode::Local, slot, binding.slot);
                    break;
                case BindingKind::Cell:
                    if (state.reexport_name == name && state.primitives != nullptr) {
                        const auto slot_idx = state.primitives->slot_for_name(std::string(name));
                        if (slot_idx < state.primitives->slot_count()) {
                            state.emit(IROpcode::Primitive, slot,
                                       static_cast<std::uint32_t>(slot_idx));
                            break;
                        }
                    }
                    // Issue #5935: ops[2] = source SymId so the executor
                    // rejects a read of a moved linear binding.
                    state.emit(IROpcode::CellGet, slot, binding.slot,
                               static_cast<std::uint32_t>(v.sym_id));
                    break;
            }
            return slot;
        }
    }
    // Free variable from outer lambda
    auto fv = state.free_var_map.find(name);
    if (fv != state.free_var_map.end()) {
        auto slot = state.alloc_local();
        state.emit(IROpcode::Local, slot, fv->second);
        return slot;
    }
    // Issue #63723: top-level value defines bound via IR take
    // precedence over the function-cache path. Without this,
    // a value-define like `(define a 1)` is cached as a
    // closure (NewCell + CellSet + return 1), and the
    // cache-hit path below would emit MakeClosure — which
    // when used in arithmetic, coerces to 0 instead of the
    // actual value 1. The value_cells map (populated by
    // bind_value_define_via_ir in populate_ir_cache_v2_from_workspace)
    // records the cell_id holding the literal value; emit
    // TopCellLoad to fetch it directly. The function cache
    // is still consulted (for function-define bindings which
    // DO want a closure); this check just runs first.
    if (state.value_cells) {
        auto vc_it = state.value_cells->find(name);
        if (vc_it != state.value_cells->end()) {
            auto slot = state.alloc_local();
            state.emit(IROpcode::TopCellLoad, slot, static_cast<std::uint32_t>(vc_it->second));
            return slot;
        }
    }
    // Issue #4681: call slot - live read of the define's cell.
    if (const auto* slots = call_slot_cells()) {
        auto sit = slots->find(name);
        if (sit != slots->end()) {
            if (auto* hits = call_slot_hits())
                hits->push_back(std::string(name));
            auto slot = state.alloc_local();
            state.emit(IROpcode::TopCellLoad, slot, static_cast<std::uint32_t>(sit->second));
            return slot;
        }
    }
    // Check if this variable names a cached define function
    if (cache) {
        auto cache_it = cache->find(name);
        if (cache_it != cache->end()) {
            if (cache_hits) {
                cache_hits->push_back(std::string(name));
            }
            // Record the starting func id (offset) before adding bundle functions
            auto base_fid = static_cast<std::uint32_t>(state.module.functions.size());
            // Issue #2732: map original bundle func.id → new_fid so MakeClosure
            // targets stay correct even when original ids are non-dense
            // (self-placeholder / multi-function order). Arithmetic
            // `orig + base_fid - 1` mis-points sibling calls at __top__
            // and infinite-loops on multi-define cross-call (h→g).
            std::unordered_map<std::uint32_t, std::uint32_t> orig_to_new;
            std::vector<std::uint32_t> added_fids;
            added_fids.reserve(cache_it->second.size());
            std::uint32_t lambda_fid = 0;
            bool found_user_lambda = false;
            bool found_exact_name = false;
            std::uint32_t first_added = 0;
            bool have_first = false;
            for (std::size_t ci = 0; ci < cache_it->second.size(); ++ci) {
                auto& func = cache_it->second[ci];
                auto copy = func;
                // Remap ConstString pool indices using cached string pool
                if (state.cache_strings) {
                    auto str_it = state.cache_strings->find(name);
                    if (str_it != state.cache_strings->end() && str_it->second &&
                        !str_it->second->empty()) {
                        const auto& str_pool = *str_it->second;
                        for (auto& blk : copy.blocks)
                            for (auto& inst : blk.instructions)
                                if (inst.opcode == IROpcode::ConstString &&
                                    inst.operands[1] < str_pool.size())
                                    inst.operands[1] =
                                        state.module.add_string(str_pool[inst.operands[1]]);
                    }
                }
                // Issue #660 / #2732: find the user-defined lambda by NAME.
                // Prefer "<name>#0" (cache_define). Also accept "__lambda__",
                // empty, or name#N — never leave lambda_fid==0 (→ __top__).
                // Issue #4584: a define's own lambda is named exactly `name`
                // (#4568). Nested lambdas are renamed to name#0 first, so a
                // first match on name#0 MakeClosure'd the predicate. Exact
                // name wins even when it appears later. Bundles that only
                // have name#0 still use the fallback above.
                const std::string want = std::string(name) + "#0";
                const bool exact_name =
                    copy.name.size() == name.size() && copy.name.compare(0, name.size(), name) == 0;
                const bool is_user_lambda =
                    exact_name || copy.name == want || copy.name == "__lambda__" ||
                    copy.name.empty() ||
                    (copy.name.size() > name.size() &&
                     copy.name.compare(0, name.size(), name) == 0 && copy.name[name.size()] == '#');
                const auto orig_id = copy.id;
                auto new_fid = state.module.add_function(std::move(copy));
                orig_to_new[orig_id] = new_fid;
                added_fids.push_back(new_fid);
                if (!have_first) {
                    first_added = new_fid;
                    have_first = true;
                }
                if (exact_name && !found_exact_name) {
                    lambda_fid = new_fid;
                    found_user_lambda = true;
                    found_exact_name = true;
                } else if (is_user_lambda && !found_user_lambda) {
                    lambda_fid = new_fid;
                    found_user_lambda = true;
                }
                // Keep base_fid for legacy bridge paths that still
                // consult arithmetic remap on single-fn bundles.
                (void)base_fid;
                // Copy bridge data from cache bridge if available
                if (state.cache_bridge) {
                    auto bridge_it = state.cache_bridge->find(name);
                    if (bridge_it != state.cache_bridge->end() && ci < bridge_it->second.size()) {
                        // Issue #741: limit bridge shared_ptr copy to
                        // func indices in the impact_scope set (partial
                        // re-lower). Non-impacted lambdas get epoch-only
                        // refresh so stale flat/pool are not retained.
                        const bool in_impact_scope =
                            !g_lowering_hooks.impact_func_indices ||
                            g_lowering_hooks.impact_func_indices->empty() ||
                            g_lowering_hooks.impact_func_indices->count(ci) > 0;
                        // Issue #224 Cycle 2: shared_ptr<>-based
                        // bridge. The cache bridge holds a
                        // shared_ptr; we copy it (refcount
                        // incremented) so the new bridge keeps
                        // the FlatAST alive independently.
                        // Issue #657: sync bridge_epoch on cache-hit copy so
                        // recursive-define closures see current mutation epoch.
                        std::uint64_t bridge_epoch = bridge_it->second[ci].bridge_epoch;
                        if (g_lowering_hooks.bridge_epoch_capture != 0)
                            bridge_epoch = g_lowering_hooks.bridge_epoch_capture;
                        if (in_impact_scope) {
                            // Re-pin to the live lowering FlatAST/Pool, not the
                            // cached no-op-deleter views. Those views dangle after
                            // the CompilerService that filled the IR cache is
                            // destroyed (set_closure_bridge_ptr then UAF in
                            // FlatAST::provenance).
                            std::shared_ptr<const aura::ast::FlatAST> live_flat;
                            std::shared_ptr<const aura::ast::StringPool> live_pool;
                            if (state.current_flat && state.current_pool) {
                                live_flat = std::shared_ptr<const aura::ast::FlatAST>(
                                    state.current_flat, [](const aura::ast::FlatAST*) {});
                                live_pool = std::shared_ptr<const aura::ast::StringPool>(
                                    state.current_pool, [](const aura::ast::StringPool*) {});
                            }
                            state.module.set_closure_bridge_ptr(
                                new_fid, std::move(live_flat), std::move(live_pool),
                                bridge_it->second[ci].body_id, bridge_epoch);
                            if (g_lowering_hooks.on_quote_lambda_bridge_copy)
                                g_lowering_hooks.on_quote_lambda_bridge_copy();
                        } else {
                            state.module.set_closure_bridge_ptr(new_fid, {}, {},
                                                                aura::ast::NULL_NODE, bridge_epoch);
                        }
                        if (g_lowering_hooks.on_bridge_epoch_sync)
                            g_lowering_hooks.on_bridge_epoch_sync();
                        if (g_lowering_hooks.on_env_version_resync)
                            g_lowering_hooks.on_env_version_resync();
                        // Copy body_source for bridge fallback re-parse
                        if (in_impact_scope && !bridge_it->second[ci].body_source.empty() &&
                            new_fid < state.module.closure_bridge.size()) {
                            state.module.closure_bridge[new_fid].body_source =
                                bridge_it->second[ci].body_source;
                        }
                    }
                }
            }
            // Issue #2732: rewrite MakeClosure targets via orig→new map
            // (handles non-dense original ids from self-placeholder).
            for (auto nf : added_fids) {
                if (nf >= state.module.functions.size())
                    continue;
                for (auto& block : state.module.functions[nf].blocks) {
                    for (auto& inst : block.instructions) {
                        if (inst.opcode != aura::ir::IROpcode::MakeClosure)
                            continue;
                        auto it = orig_to_new.find(inst.operands[1]);
                        if (it != orig_to_new.end())
                            inst.operands[1] = it->second;
                    }
                }
            }
            // Issue #2732: never MakeClosure(0) when the bundle was
            // non-empty — 0 is __top__ and causes infinite recursion.
            if (!found_user_lambda && have_first)
                lambda_fid = first_added;
            auto closure_slot = state.alloc_local();
            state.emit(IROpcode::MakeClosure, closure_slot, lambda_fid, 0);
            return closure_slot;
        }
    }
    // Check if this variable names a known primitive
    if (state.primitives) {
        auto slot_idx = state.primitives->slot_for_name(std::string(name));
        if (slot_idx < state.primitives->slot_count()) {
            auto slot = state.alloc_local();
            state.emit(IROpcode::Primitive, slot, static_cast<std::uint32_t>(slot_idx));
            return slot;
        }
    }
    // Self-reference fallback (primary path is at Variable entry — #2292).
    // Issue #2826: matches_self_name() — never test self_func_id != 0 alone.
    if (state.matches_self_name(name)) {
        auto slot = state.alloc_local();
        state.emit(IROpcode::MakeClosure, slot, state.self_func_id, 0);
        return slot;
    }
    // (value_cells check was moved earlier — see Issue #63723.)
    // Issue #4607: this name resolved to NOTHING — the scope chain
    // (local / captured / top-level define cell), the free-var map,
    // the value cells, the define cache, the primitive table and the
    // self name were all consulted above. The interpreter raises
    // "unbound variable: <name>" for such a reference
    // (evaluator_eval_flat.cpp, Variable case). The JIT had no such
    // check: it compiled the reference as the constant 0 and then
    // dispatched 0 as a closure id — closure id 0 was either a live
    // closure (wrong callee -> infinite recursion -> stack overflow
    // -> SIGSEGV) or out of range (the bounds-fail echo returned the
    // 0 silently). Report the substitution so the --jit entry can
    // refuse to compile the program and take the tree walker
    // (the eval face) instead of compiling a call to a missing
    // closure.
    if (state.unbound_globals)
        state.unbound_globals->emplace_back(std::string(name), v.id);
    // A global that is unbound at compile time can still be bound before
    // this code runs: the game loads lib/coins with a runtime require, then
    // calls coin-blank. Const0 made that call "cannot call: coin-blank".
    // Emit (top-ref "name") and let the IR call the value it returns; the
    // tree walker already resolves the name at use time.
    if (state.primitives) {
        const auto ref_slot_idx = state.primitives->slot_for_name("top-ref");
        if (ref_slot_idx < state.primitives->slot_count()) {
            auto name_slot = state.alloc_local();
            const auto str_idx = state.module.add_string(std::string(name));
            state.emit(IROpcode::ConstString, name_slot, str_idx, 0);
            auto prim_slot = state.alloc_local();
            state.emit(IROpcode::Primitive, prim_slot, static_cast<std::uint32_t>(ref_slot_idx));
            auto value_slot = state.alloc_local();
            state.emit(IROpcode::Call, prim_slot, name_slot, 1, value_slot);
            return value_slot;
        }
    }
    auto slot = state.alloc_local();
    state.emit(IROpcode::ConstI64, slot, 0, 0);
    return slot;
}
// Lower or.
static std::uint32_t
lower_call_or(LoweringState& state, const FlatAST& flat, StringPool& pool, NodeId id,
              const NodeView& v,
              const std::unordered_map<std::string, std::vector<aura::ir::IRFunction>,
                                       aura::core::TransparentStringHash, std::equal_to<>>* cache,
              std::vector<std::string>* cache_hits) {
    // Expand (or e1 e2 ... en) to:
    //   block0:
    //     val = lower(e1)
    //     branch val → block_done_with_val, block_next
    //   block_next:
    //     val = lower(e2)
    //     branch val → block_done_with_val, block_next2
    //   ...
    //   block_last:
    //     result = lower(en)
    //     jump block_done
    //   block_done_with_val_i:
    //     result = val_i
    //     jump block_done
    //   block_done: return result
    auto arg_count = static_cast<std::uint32_t>(v.children.size() - 1);
    auto result_slot = state.alloc_local();
    auto done_blk = decltype(state.alloc_block()){};
    for (std::size_t i = 1; i < arg_count; ++i) {
        auto val = lower_flat_expr(state, flat, pool, v.child(i), cache, cache_hits);
        auto done_val_blk = state.alloc_block();
        auto next_blk = state.alloc_block();
        state.emit(IROpcode::Branch, val, done_val_blk, next_blk);
        // done_val block: result = val, jump done
        state.cur_block = done_val_blk;
        state.emit(IROpcode::Local, result_slot, val);
        if (!done_blk)
            done_blk = state.alloc_block();
        state.emit(IROpcode::Jump, done_blk);
        // next block: evaluate next expression
        state.cur_block = next_blk;
    }
    // Last expression: result = expression value, jump done
    {
        auto last_slot = lower_flat_expr(state, flat, pool, v.child(arg_count), cache, cache_hits);
        state.emit(IROpcode::Local, result_slot, last_slot);
        if (!done_blk)
            done_blk = state.alloc_block();
        state.emit(IROpcode::Jump, done_blk);
    }
    // Done block
    state.cur_block = done_blk;
    return result_slot;
}
// Lower and.
static std::uint32_t
lower_call_and(LoweringState& state, const FlatAST& flat, StringPool& pool, NodeId id,
               const NodeView& v,
               const std::unordered_map<std::string, std::vector<aura::ir::IRFunction>,
                                        aura::core::TransparentStringHash, std::equal_to<>>* cache,
               std::vector<std::string>* cache_hits) {
    // Expand (and e1 e2 ... en) to:
    //   block0:
    //     val = lower(e1)
    //     branch val → block_ok1, block_nope1
    //   block_nope1: result = val (falsy); jump block_done
    //   block_ok1:
    //     val = lower(e2)
    //     branch val → block_ok2, block_nope2
    //   ...
    //   block_okN: (last expr)
    //     result = lower(en)
    //     jump block_done
    //   block_done: return result
    //
    // Issue #1911 B8: pre-fix used ConstVoid on the
    // short-circuit (nope) arm. Void is truthy under
    // is_truthy (only #f is false since #4491), so
    // (and #f x) became truthy void — breaking
    // leap-year? / days-in-month for non-leap years
    // when the define was IR-lowered (direct call path).
    // Scheme semantics: return the falsy short-circuit
    // value (Local val), matching TW special-form and.
    auto arg_count = static_cast<std::uint32_t>(v.children.size() - 1);
    auto result_slot = state.alloc_local();
    auto done_blk = decltype(state.alloc_block()){};
    for (std::size_t i = 1; i < arg_count; ++i) {
        auto val = lower_flat_expr(state, flat, pool, v.child(i), cache, cache_hits);
        auto nope_blk = state.alloc_block();
        auto ok_blk = state.alloc_block();
        state.emit(IROpcode::Branch, val, ok_blk, nope_blk);
        // nope block: result = falsy val, jump done
        state.cur_block = nope_blk;
        state.emit(IROpcode::Local, result_slot, val);
        if (!done_blk)
            done_blk = state.alloc_block();
        state.emit(IROpcode::Jump, done_blk);
        // ok block: continue to next expression
        state.cur_block = ok_blk;
    }
    // Last expression: result = expression value, jump done
    {
        auto last_slot = lower_flat_expr(state, flat, pool, v.child(arg_count), cache, cache_hits);
        state.emit(IROpcode::Local, result_slot, last_slot);
        if (!done_blk)
            done_blk = state.alloc_block();
        state.emit(IROpcode::Jump, done_blk);
    }
    // Done block
    state.cur_block = done_blk;
    return result_slot;
}
// Lower not.
static std::uint32_t
lower_call_not(LoweringState& state, const FlatAST& flat, StringPool& pool, NodeId id,
               const NodeView& v,
               const std::unordered_map<std::string, std::vector<aura::ir::IRFunction>,
                                        aura::core::TransparentStringHash, std::equal_to<>>* cache,
               std::vector<std::string>* cache_hits) {
    auto arg_slot = lower_data_operand(state, flat, pool, v.child(1), cache, cache_hits, true);
    auto result_slot = state.alloc_local();
    state.emit(IROpcode::Not, result_slot, arg_slot);
    return result_slot;
}
// Lower cond to nested branches.
static std::uint32_t
lower_call_cond(LoweringState& state, const FlatAST& flat, StringPool& pool, NodeId id,
                const NodeView& v,
                const std::unordered_map<std::string, std::vector<aura::ir::IRFunction>,
                                         aura::core::TransparentStringHash, std::equal_to<>>* cache,
                std::vector<std::string>* cache_hits) {
    auto result_slot = state.alloc_local();
    auto done_blk = decltype(state.alloc_block()){};
    auto num_clauses = v.children.size() - 1;
    for (std::size_t ci = 1; ci <= num_clauses; ++ci) {
        auto clause = v.child(ci);
        if (clause >= flat.size())
            continue;
        auto clause_node = flat.get(clause);
        if (clause_node.children.empty())
            continue;
        // Clause: child[0] = predicate, child[1] = body (single expression)
        auto pred_node = clause_node.child(0);
        auto body_node =
            (clause_node.children.size() > 1) ? clause_node.child(1) : clause_node.child(0);
        bool is_last = (ci == num_clauses);
        // Issue #4804: only a trailing `else` is unconditional;
        // a trailing ordinary test still branches (void when
        // false), it used to fall through unconditionally.
        bool is_else = false;
        if (pred_node < flat.size()) {
            auto pn = flat.get(pred_node);
            is_else = pn.tag == NodeTag::Variable && pool.resolve(pn.sym_id) == "else";
        }
        if (!is_last || !is_else) {
            auto pred_slot = lower_flat_expr(state, flat, pool, pred_node, cache, cache_hits);
            // Branch on predicate: if true → body, else → next clause
            auto body_blk = state.alloc_block();
            auto next_blk = state.alloc_block();
            state.emit(IROpcode::Branch, pred_slot, body_blk, next_blk);
            // Body block
            state.cur_block = body_blk;
            auto body_val = lower_flat_expr(state, flat, pool, body_node, cache, cache_hits);
            state.emit(IROpcode::Local, result_slot, body_val);
            if (!done_blk)
                done_blk = state.alloc_block();
            state.emit(IROpcode::Jump, done_blk);
            // Next clause
            state.cur_block = next_blk;
            if (is_last) {
                state.emit(IROpcode::ConstVoid, result_slot);
                state.emit(IROpcode::Jump, done_blk);
            }
        } else {
            // Last clause: fallthrough body
            auto body_val = lower_flat_expr(state, flat, pool, body_node, cache, cache_hits);
            state.emit(IROpcode::Local, result_slot, body_val);
            if (!done_blk)
                done_blk = state.alloc_block();
            state.emit(IROpcode::Jump, done_blk);
        }
    }
    state.cur_block = done_blk;
    return result_slot;
}
// Lower one prim_call_map primitive.
static std::uint32_t lower_call_prim(
    LoweringState& state, const FlatAST& flat, StringPool& pool, NodeId id, const NodeView& v,
    const std::unordered_map<std::string, std::vector<aura::ir::IRFunction>,
                             aura::core::TransparentStringHash, std::equal_to<>>* cache,
    std::vector<std::string>* cache_hits, std::string_view callee_name, std::uint32_t prim_id) {
    auto arg_count = static_cast<std::uint32_t>(v.children.size() - 1);
    auto arg_base = state.local_count;
    // Issue #4588: display outside an IR try still runs, so a
    // host try can see the error (#4456) and a bare display
    // still prints. Every other prim propagates first.
    // Issue #4596: error? is the observer. The argument
    // reaches the prim, including inside a try. A let
    // init, list element, or other prim still escapes.
    const bool escape_arg =
        callee_name != "error?" && (callee_name != "display" || !state.err_escapes.empty());
    for (std::size_t i = 1; i < v.children.size(); ++i) {
        auto val_slot =
            lower_data_operand(state, flat, pool, v.child(i), cache, cache_hits, escape_arg);
        state.emit(IROpcode::Local, arg_base + static_cast<std::uint32_t>(i - 1), val_slot);
        state.alloc_local();
    }
    auto result_slot = state.alloc_local();
    state.emit(IROpcode::PrimCall, prim_id, arg_base, arg_count, result_slot);
    return result_slot;
}
// Lower hash-ref, hash-remove!, and hash-set!.
static std::uint32_t
lower_call_hash(LoweringState& state, const FlatAST& flat, StringPool& pool, NodeId id,
                const NodeView& v,
                const std::unordered_map<std::string, std::vector<aura::ir::IRFunction>,
                                         aura::core::TransparentStringHash, std::equal_to<>>* cache,
                std::vector<std::string>* cache_hits, std::string_view callee_name) {
    IROpcode hop = callee_name == "hash-set!"
                       ? IROpcode::HashSet
                       : (callee_name == "hash-remove!" ? IROpcode::HashRemove : IROpcode::HashRef);
    auto result_slot = state.alloc_local();
    auto hash_slot = lower_data_operand(state, flat, pool, v.child(1), cache, cache_hits, true);
    auto key_slot = lower_data_operand(state, flat, pool, v.child(2), cache, cache_hits, true);
    if (callee_name == "hash-set!" && v.children.size() >= 4) {
        auto val_slot = lower_data_operand(state, flat, pool, v.child(3), cache, cache_hits, true);
        auto pair_slot = state.alloc_local();
        state.emit(IROpcode::MakePair, pair_slot, key_slot, val_slot);
        state.emit(hop, result_slot, hash_slot, pair_slot);
    } else {
        state.emit(hop, result_slot, hash_slot, key_slot);
    }
    return result_slot;
}
// Lower require and import as already-executed forms.
static std::uint32_t lower_call_require(
    LoweringState& state, const FlatAST& flat, StringPool& pool, NodeId id, const NodeView& v,
    const std::unordered_map<std::string, std::vector<aura::ir::IRFunction>,
                             aura::core::TransparentStringHash, std::equal_to<>>* cache,
    std::vector<std::string>* cache_hits) {
    // Top-level requires are already run by pre_exec_requires; the AST call
    // is still present, so skip it to avoid PrimCall dispatch. A require
    // inside a function body (the game's load-coins!) has NOT run yet; lower
    // it to the import primitive, which loads the module and injects its
    // exports into the active env.
    if (state.lambda_depth == 0 || v.children.size() < 2 || !state.primitives) {
        auto slot = state.alloc_local();
        state.emit(IROpcode::ConstVoid, slot);
        return slot;
    }
    const auto import_idx = state.primitives->slot_for_name("import");
    if (import_idx >= state.primitives->slot_count()) {
        auto slot = state.alloc_local();
        state.emit(IROpcode::ConstVoid, slot);
        return slot;
    }
    auto prim_slot = state.alloc_local();
    state.emit(IROpcode::Primitive, prim_slot, static_cast<std::uint32_t>(import_idx));
    const auto arg_base = state.local_count;
    auto path_slot = lower_flat_expr(state, flat, pool, v.child(1), cache, cache_hits);
    state.emit(IROpcode::Local, arg_base, path_slot);
    state.alloc_local();
    auto result_slot = state.alloc_local();
    state.emit(IROpcode::Call, prim_slot, arg_base, 1, result_slot);
    return result_slot;
}
// Lower try/catch.
static std::uint32_t
lower_call_try(LoweringState& state, const FlatAST& flat, StringPool& pool, NodeId id,
               const NodeView& v,
               const std::unordered_map<std::string, std::vector<aura::ir::IRFunction>,
                                        aura::core::TransparentStringHash, std::equal_to<>>* cache,
               std::vector<std::string>* cache_hits) {
    // (try body (catch (var) handler))
    if (v.children.size() < 2) {
        auto slot = state.alloc_local();
        state.emit(IROpcode::ConstI64, slot, 0, 0);
        return slot;
    }
    // Issue #4552: non-tail error values inside the body
    // escape to this handler with the error in err_value_slot.
    auto err_value_slot = state.alloc_local();
    auto handler_blk = state.alloc_block();
    state.err_escapes.push_back({handler_blk, err_value_slot});
    auto body_slot = lower_flat_expr(state, flat, pool, v.child(1), cache, cache_hits);
    state.err_escapes.pop_back();
    auto is_err_slot = state.alloc_local();
    state.emit(IROpcode::IsError, is_err_slot, body_slot);
    auto body_err_blk = state.alloc_block();
    auto continue_blk = state.alloc_block();
    auto end_blk = state.alloc_block();
    state.emit(IROpcode::Branch, is_err_slot, body_err_blk, continue_blk);
    // Body value is an error: hand it to the handler.
    state.cur_block = body_err_blk;
    state.emit(IROpcode::Local, err_value_slot, body_slot);
    state.emit(IROpcode::Jump, handler_blk);
    // Continue block: body succeeded, pass through
    state.cur_block = continue_blk;
    auto phi_slot = state.alloc_local();
    state.emit(IROpcode::Local, phi_slot, body_slot);
    state.emit(IROpcode::Jump, end_blk);
    // Handler block: find catch clause and execute
    state.cur_block = handler_blk;
    bool caught = false;
    for (std::size_t ci = 2; ci < v.children.size(); ++ci) {
        auto catch_id = v.child(ci);
        auto catch_v = flat.get(catch_id);
        if (catch_v.tag == NodeTag::Call) {
            auto catch_callee = flat.get(catch_v.child(0));
            if (catch_callee.tag == NodeTag::Variable) {
                auto catch_name = pool.resolve(catch_callee.sym_id);
                if (std::string(catch_name) == "catch") {
                    // Issue #4594: (catch EXPR) has no binder. The
                    // handler block evaluates EXPR. JIT runs this
                    // IR (IsError / Branch / the value); there is
                    // no separate try special form in the JIT.
                    if (catch_v.children.size() == 2) {
                        auto handler_slot =
                            lower_flat_expr(state, flat, pool, catch_v.child(1), cache, cache_hits);
                        state.emit(IROpcode::Local, phi_slot, handler_slot);
                        caught = true;
                        break;
                    }
                    // (catch (var) handler-body) or (catch var handler)
                    // Issue #2567: bare Variable binding also accepted.
                    if (catch_v.children.size() >= 3) {
                        auto var_form = flat.get(catch_v.child(1));
                        std::string var_name;
                        if (var_form.tag == NodeTag::Call && var_form.children.size() >= 1) {
                            auto var_node = flat.get(var_form.child(0));
                            if (var_node.tag == NodeTag::Variable)
                                var_name = std::string(pool.resolve(var_node.sym_id));
                        } else if (var_form.tag == NodeTag::Variable) {
                            var_name = std::string(pool.resolve(var_form.sym_id));
                        }
                        // Issue #4588: bind the cause string, not the
                        // raw Error. operands[2] is outside
                        // Local's operand_count.
                        auto err_slot = state.alloc_local();
                        state.emit(IROpcode::Local, err_slot, err_value_slot, 1);
                        // Ensure a scope exists for the error variable binding
                        if (state.scopes.empty()) {
                            state.scopes.push_back({});
                        }
                        if (!var_name.empty()) {
                            state.scopes.back()[var_name] = Binding{BindingKind::Local, err_slot};
                        }
                        // Issue #5672: the catch body is a sequence like
                        // begin. Lowering only child(2) dropped every
                        // later form on the IR/JIT/AOT faces too.
                        std::uint32_t handler_slot = 0;
                        for (std::size_t hi = 2; hi < catch_v.children.size(); ++hi) {
                            handler_slot = lower_flat_expr(state, flat, pool, catch_v.child(hi),
                                                           cache, cache_hits);
                        }
                        state.emit(IROpcode::Local, phi_slot, handler_slot);
                        caught = true;
                        break;
                    }
                }
            }
        }
    }
    if (!caught) {
        // No catch clause: re-raise by passing error through
        state.emit(IROpcode::Local, phi_slot, err_value_slot);
    }
    state.emit(IROpcode::Jump, end_blk);
    state.cur_block = end_blk;
    return phi_slot;
}
// Lower a matched arithmetic or pair opcode.
static std::uint32_t lower_call_arith(
    LoweringState& state, const FlatAST& flat, StringPool& pool, NodeId id, const NodeView& v,
    const std::unordered_map<std::string, std::vector<aura::ir::IRFunction>,
                             aura::core::TransparentStringHash, std::equal_to<>>* cache,
    std::vector<std::string>* cache_hits, IROpcode op, std::string_view callee_name) {
    auto result_slot = state.alloc_local();
    auto arg_count = v.children.size() - 1;
    // Issue #4463: numeric `=` shares IROpcode::Eq with eq?.
    // ops[3] == 1 rejects non-numbers. eq? leaves it 0.
    // Issue #4470: eqv? is not in this table.
    const std::uint32_t num_eq = callee_name == "=" ? 1u : 0u;
    if (arg_count == 0) {
        // No args: return 0
        state.emit(IROpcode::ConstI64, result_slot, 0, 0);
    } else {
        // Lower first arg. Issue #4588: an error operand
        // propagates before car/cons/arith run.
        auto prev = lower_data_operand(state, flat, pool, v.child(1), cache, cache_hits, true);
        if (arg_count == 1) {
            // Unary minus: emit Sub(0, arg)
            if (callee_name == "-") {
                auto zero = state.alloc_local();
                state.emit(IROpcode::ConstI64, zero, 0, 0);
                state.emit(op, result_slot, zero, prev);
            } else if (callee_name == "/") {
                // Issue #4461: (/ x) is 1/x, not x/x. A float
                // zero is IEEE inf; an int zero is an error.
                auto one = state.alloc_local();
                state.emit(IROpcode::ConstI64, one, 1, 0);
                state.emit(op, result_slot, one, prev);
            } else {
                state.emit(op, result_slot, prev, prev, num_eq);
            }
        } else if (arg_count == 2) {
            auto arg1 = lower_data_operand(state, flat, pool, v.child(2), cache, cache_hits, true);
            state.emit(op, result_slot, prev, arg1, num_eq);
        } else {
            // 3+ args: comparison ops need pairwise AND (= a b c → (and (= a b) (=
            // b c))) arithmetic chains as before: ((a + b) + c)
            bool is_comp = (op == IROpcode::Eq || op == IROpcode::Lt || op == IROpcode::Gt ||
                            op == IROpcode::Le || op == IROpcode::Ge);
            if (is_comp) {
                // Adjacent pairs ANDed together
                bool first = true;
                auto pair_prev = prev;
                auto and_acc = state.alloc_local();
                for (std::size_t ai = 2; ai < v.children.size(); ++ai) {
                    auto pair_next =
                        lower_data_operand(state, flat, pool, v.child(ai), cache, cache_hits, true);
                    auto cmp = state.alloc_local();
                    state.emit(op, cmp, pair_prev, pair_next, num_eq);
                    if (first) {
                        state.emit(IROpcode::And, and_acc, cmp, cmp);
                        first = false;
                    } else {
                        auto t = state.alloc_local();
                        state.emit(IROpcode::And, t, and_acc, cmp);
                        and_acc = t;
                    }
                    pair_prev = pair_next;
                }
                state.emit(IROpcode::And, result_slot, and_acc, and_acc);
            } else {
                // Arithmetic chaining: ((a + b) + c)
                auto arg1 =
                    lower_data_operand(state, flat, pool, v.child(2), cache, cache_hits, true);
                auto acc = state.alloc_local();
                state.emit(op, acc, prev, arg1);
                for (std::size_t ai = 3; ai < v.children.size(); ++ai) {
                    auto next =
                        lower_data_operand(state, flat, pool, v.child(ai), cache, cache_hits, true);
                    auto is_last = (ai + 1 == v.children.size());
                    if (is_last) {
                        state.emit(op, result_slot, acc, next);
                    } else {
                        auto tmp = state.alloc_local();
                        state.emit(op, tmp, acc, next);
                        acc = tmp;
                    }
                }
            }
        }
    }
    return result_slot;
}
// Lower with-arena.
static std::uint32_t lower_call_with_arena(
    LoweringState& state, const FlatAST& flat, StringPool& pool, NodeId id, const NodeView& v,
    const std::unordered_map<std::string, std::vector<aura::ir::IRFunction>,
                             aura::core::TransparentStringHash, std::equal_to<>>* cache,
    std::vector<std::string>* cache_hits) {
    auto result_slot = state.alloc_local();
    std::uint32_t arena_size = ::aura::scale::kSixtyFourK; // default 64KB
    std::uint32_t body_start = 1;
    // Optional size: (with-arena 1024 body...) or (with-arena (1024) body...).
    // Any other first form is the body. (with-arena (cons 7 8)) must run the
    // cons, and (with-arena () body...) keeps the default size — a one-child
    // call is a size only when that child is a positive literal.
    if (v.children.size() >= 2) {
        auto first_v = flat.get(v.child(1));
        std::uint32_t parsed = 0;
        if (first_v.tag == NodeTag::LiteralInt && first_v.int_value > 0) {
            parsed = static_cast<std::uint32_t>(first_v.int_value);
        } else if (first_v.tag == NodeTag::Call && first_v.children.size() == 1) {
            auto inner = flat.get(first_v.child(0));
            if (inner.tag == NodeTag::LiteralInt && inner.int_value > 0)
                parsed = static_cast<std::uint32_t>(inner.int_value);
        }
        if (parsed != 0) {
            arena_size = parsed;
            body_start = 2;
        }
    }
    auto saved_slot = state.alloc_local();
    state.emit(IROpcode::ArenaPush, saved_slot, arena_size, 0, 0);
    // Evaluate all body expressions, keep last result
    auto last_slot = result_slot;
    for (auto ci = body_start; ci < v.children.size(); ++ci) {
        last_slot = lower_flat_expr(state, flat, pool, v.child(ci), cache, cache_hits);
    }
    if (body_start >= v.children.size()) {
        state.emit(IROpcode::ConstVoid, result_slot);
    } else {
        state.emit(IROpcode::Local, result_slot, last_slot);
    }
    state.emit(IROpcode::ArenaPop, saved_slot, 0, 0, 0);
    return result_slot;
}
// Issue #5714: Lower (with-request-arena thunk) reusing ArenaPush/ArenaPop
// (ops[2] == 1 marks request-arena mode; ArenaPop receives result_slot in
// ops[0] so inliner slot renaming and liveness keep it exact).
static std::uint32_t lower_call_with_request_arena(
    LoweringState& state, const FlatAST& flat, StringPool& pool, NodeId id, const NodeView& v,
    const std::unordered_map<std::string, std::vector<aura::ir::IRFunction>,
                             aura::core::TransparentStringHash, std::equal_to<>>* cache,
    std::vector<std::string>* cache_hits) {
    (void)id;
    auto result_slot = state.alloc_local();
    if (v.children.size() < 2) {
        state.emit(IROpcode::ConstVoid, result_slot);
        return result_slot;
    }
    auto thunk_slot = lower_flat_expr(state, flat, pool, v.child(1), cache, cache_hits);
    auto saved_slot = state.alloc_local();
    state.emit(IROpcode::ArenaPush, saved_slot, ::aura::scale::kSixtyFourK, 1, 0);
    state.emit(IROpcode::Call, thunk_slot, 0, 0, result_slot);
    state.emit(IROpcode::ArenaPop, result_slot, 0, 1, 0);
    return result_slot;
}
// Lower when and unless.
static std::uint32_t
lower_call_when(LoweringState& state, const FlatAST& flat, StringPool& pool, NodeId id,
                const NodeView& v,
                const std::unordered_map<std::string, std::vector<aura::ir::IRFunction>,
                                         aura::core::TransparentStringHash, std::equal_to<>>* cache,
                std::vector<std::string>* cache_hits, std::string_view callee_name) {
    const bool is_when = callee_name == "when";
    auto cond_slot = lower_flat_expr(state, flat, pool, v.child(1), cache, cache_hits);
    auto body_blk = state.alloc_block();
    auto skip_blk = state.alloc_block();
    auto merge_blk = state.alloc_block();
    if (is_when)
        state.emit(IROpcode::Branch, cond_slot, body_blk, skip_blk);
    else
        state.emit(IROpcode::Branch, cond_slot, skip_blk, body_blk);
    auto phi_slot = state.alloc_local();
    state.cur_block = body_blk;
    std::uint32_t body_val = 0;
    if (v.children.size() == 2) {
        body_val = state.alloc_local();
        state.emit(IROpcode::ConstVoid, body_val, 1);
    } else {
        for (std::size_t bi = 2; bi < v.children.size(); ++bi) {
            const auto c = v.child(bi);
            body_val = lower_flat_expr(state, flat, pool, c, cache, cache_hits);
            if (bi + 1 < v.children.size() && !form_cannot_be_error(flat, c)) {
                const auto prev_source = state.current_source_id;
                state.current_source_id = c;
                emit_error_escape(state, body_val);
                state.current_source_id = prev_source;
            }
        }
    }
    state.emit(IROpcode::Local, phi_slot, body_val);
    state.emit(IROpcode::Jump, merge_blk);
    state.cur_block = skip_blk;
    auto skip_val = state.alloc_local();
    state.emit(IROpcode::ConstVoid, skip_val, 1);
    state.emit(IROpcode::Local, phi_slot, skip_val);
    state.emit(IROpcode::Jump, merge_blk);
    state.cur_block = merge_blk;
    return phi_slot;
}
// Lower list to a cons chain.
static std::uint32_t
lower_call_list(LoweringState& state, const FlatAST& flat, StringPool& pool, NodeId id,
                const NodeView& v,
                const std::unordered_map<std::string, std::vector<aura::ir::IRFunction>,
                                         aura::core::TransparentStringHash, std::equal_to<>>* cache,
                std::vector<std::string>* cache_hits) {
    auto result_slot = state.alloc_local();
    auto arg_count = v.children.size() - 1;
    if (arg_count == 0) {
        state.emit(IROpcode::ConstVoid, result_slot);
    } else {
        // Issue #5935: evaluate elements LEFT-TO-RIGHT (p0 4618
        // jit-shape). A list whose argument touches the fiber scheduler
        // keeps the legacy right-to-left order: the concurrency probe
        // joins the spawned fibers before the main-thread workload starts.
        auto mentions_fiber = [&](this auto& self, NodeId nid) -> bool {
            if (nid == NULL_NODE || nid >= flat.size())
                return false;
            auto nv = flat.get_core(nid);
            if (nv.tag == NodeTag::Call && !nv.children.empty()) {
                auto callee = flat.get_core(nv.child(0));
                if (callee.tag == NodeTag::Variable &&
                    pool.resolve(callee.sym_id).starts_with("fiber:"))
                    return true;
            }
            for (auto child : nv.children)
                if (self(child))
                    return true;
            return false;
        };
        bool legacy_order = false;
        for (std::size_t i = 1; i <= arg_count; ++i)
            if (mentions_fiber(v.child(i))) {
                legacy_order = true;
                break;
            }
        if (legacy_order) {
            auto tail_slot = state.alloc_local();
            state.emit(IROpcode::ConstVoid, tail_slot);
            for (std::size_t i = arg_count; i >= 1; --i) {
                auto val =
                    lower_data_operand(state, flat, pool, v.child(i), cache, cache_hits, true);
                auto cell = state.alloc_local();
                state.emit(IROpcode::MakePair, cell, val, tail_slot);
                if (i == 1)
                    state.emit(IROpcode::Local, result_slot, cell);
                tail_slot = cell;
            }
            return result_slot;
        }
        std::vector<std::uint32_t> vals;
        vals.reserve(arg_count);
        for (std::size_t i = 1; i <= arg_count; ++i) {
            // Issue #4588: an error element is the list's result. Do not
            // cons it (lower_data_operand escapes the error).
            vals.push_back(
                lower_data_operand(state, flat, pool, v.child(i), cache, cache_hits, true));
        }
        auto tail_slot = state.alloc_local();
        state.emit(IROpcode::ConstVoid, tail_slot);
        for (std::size_t i = arg_count; i >= 1; --i) {
            auto cell = state.alloc_local();
            state.emit(IROpcode::MakePair, cell, vals[i - 1], tail_slot);
            if (i == 1)
                state.emit(IROpcode::Local, result_slot, cell);
            tail_slot = cell;
        }
    }
    return result_slot;
}
// Lower performance-region and evolution-region.
static std::uint32_t lower_call_region(
    LoweringState& state, const FlatAST& flat, StringPool& pool, NodeId id, const NodeView& v,
    const std::unordered_map<std::string, std::vector<aura::ir::IRFunction>,
                             aura::core::TransparentStringHash, std::equal_to<>>* cache,
    std::vector<std::string>* cache_hits, aura::ir::Region region) {
    state.region = region;
    auto result_slot = state.alloc_local();
    if (v.children.size() <= 1) {
        state.emit(IROpcode::ConstVoid, result_slot);
    } else {
        auto last_slot = result_slot;
        for (std::size_t ci = 1; ci < v.children.size(); ++ci) {
            last_slot = lower_flat_expr(state, flat, pool, v.child(ci), cache, cache_hits);
        }
        state.emit(IROpcode::Local, result_slot, last_slot);
    }
    return result_slot;
}
// Lower float, int, bool, empty list, and string literals.
static std::uint32_t lower_flat_literal(
    LoweringState& state, const FlatAST& flat, StringPool& pool, NodeId id, const NodeView& v,
    const std::unordered_map<std::string, std::vector<aura::ir::IRFunction>,
                             aura::core::TransparentStringHash, std::equal_to<>>* cache,
    std::vector<std::string>* cache_hits) {
    switch (v.tag) {
        case NodeTag::LiteralFloat: {
            auto slot = state.alloc_local();
            std::uint64_t bits = std::bit_cast<std::uint64_t>(v.float_value);
            state.emit(IROpcode::ConstF64, slot, static_cast<std::uint32_t>(bits & 0xFFFFFFFF),
                       static_cast<std::uint32_t>(bits >> ::aura::scale::kBits32));
            return slot;
        }
        case NodeTag::LiteralInt: {
            auto slot = state.alloc_local();
            auto marker = flat.marker(id);
            if (marker == aura::ast::SyntaxMarker::BoolLiteral) {
                // Bool literals (#t/#f) should produce make_bool, not make_int
                state.emit(IROpcode::ConstBool, slot, v.int_value != 0 ? 1 : 0);
            } else if (marker == aura::ast::SyntaxMarker::EmptyList) {
                // Issue #4635 follow-up: a bare `()` is the empty list
                // (make_void), never fixnum 0 — same rule as (list) below.
                state.emit(IROpcode::ConstVoid, slot);
            } else {
                emit_int_const(state, slot, v.int_value);
            }
            return slot;
        }
        case NodeTag::LiteralString: {
            auto s = pool.resolve(v.sym_id);
            auto si = state.module.add_string(std::string(s));
            auto slot = state.alloc_local();
            state.emit(IROpcode::ConstString, slot, si, 0);
            return slot;
        }
        default:
            // Unreachable: the dispatcher calls this only for the three literal tags.
            contract_assert(false);
            return 0;
    }
}
// Lower a call that is not a recognized special form.
static std::uint32_t lower_call_general(
    LoweringState& state, const FlatAST& flat, StringPool& pool, NodeId id, const NodeView& v,
    const std::unordered_map<std::string, std::vector<aura::ir::IRFunction>,
                             aura::core::TransparentStringHash, std::equal_to<>>* cache,
    std::vector<std::string>* cache_hits) {
    // General function call: lower callee and args, then emit Call
    auto callee_slot = lower_flat_expr(state, flat, pool, v.child(0), cache, cache_hits);
    auto arg_count = static_cast<std::uint32_t>(v.children.size() - 1);
    // Try to get callee's expected parameter types for coercion (P0)
    aura::core::FuncType callee_func_type;
    bool have_callee_type = false;
    if (state.type_reg) {
        auto callee_type_id = flat.type_id(v.child(0));
        if (callee_type_id != 0) {
            auto ctid = aura::core::TypeId{callee_type_id, 1};
            if (auto* ft = state.type_reg->func_of(ctid)) {
                callee_func_type = *ft;
                have_callee_type = true;
            }
        }
    }
    // Reserve contiguous argument block
    auto arg_base = state.local_count;
    for (std::size_t i = 1; i < v.children.size(); ++i) {
        auto arg_node = v.child(i);
        // Issue #4588: an error argument does not enter the call.
        auto val_slot = lower_data_operand(state, flat, pool, arg_node, cache, cache_hits, true);
        // Insert CastOp if arg type differs from expected param type.
        // Issue #1925: elide identity / Dynamic / narrow-proved;
        // attach current_narrowing_evidence for residual CastOps.
        if (have_callee_type && (i - 1) < callee_func_type.args.size()) {
            auto arg_type = flat.type_id(arg_node);
            if (arg_type != 0) {
                auto expected_type = callee_func_type.args[i - 1];
                if (arg_type != expected_type.index) {
                    auto cast_tag = type_tag_for_coercion(expected_type, state.type_reg);
                    const auto narrow_ev = state.current_narrowing_evidence;
                    if (can_elide_coercion_cast(expected_type.index, arg_type, cast_tag, narrow_ev,
                                                state.type_reg)) {
                        state.emit(IROpcode::Local, arg_base + static_cast<std::uint32_t>(i - 1),
                                   val_slot);
                        state.alloc_local();
                        continue;
                    }
                    // Issue #5933: a call argument landing in a typed
                    // parameter is a contract boundary — use the checked
                    // tag (Float keeps its widening conversion).
                    const auto emit_tag = checked_cast_tag(cast_tag);
                    auto cast_slot = state.alloc_local();
                    if (narrow_ev != 0) {
                        state.emit_with_metadata(IROpcode::CastOp, expected_type.index, 0, 0,
                                                 narrow_ev, cast_slot, val_slot, emit_tag, 0);
                    } else {
                        state.emit_with_type(IROpcode::CastOp, expected_type.index, cast_slot,
                                             val_slot, emit_tag, 0);
                    }
                    // Issue #2624 Phase A: stamp src/dst typed meta (non-elided).
                    stamp_last_castop_typed_meta(state, arg_type, expected_type.index, narrow_ev,
                                                 emit_tag);
                    state.emit(IROpcode::Local, arg_base + static_cast<std::uint32_t>(i - 1),
                               cast_slot);
                    state.alloc_local();
                    continue; // skip the normal Local emit below
                }
            }
        }
        state.emit(IROpcode::Local, arg_base + static_cast<std::uint32_t>(i - 1), val_slot);
        state.alloc_local();
    }
    auto result_slot = state.alloc_local();
    // Call(callee_slot, arg_base, arg_count, result_slot)
    state.emit(IROpcode::Call, callee_slot, arg_base, arg_count, result_slot);
    return result_slot;
}
// Lower a call: special forms first, then a general call.
static std::uint32_t
lower_flat_call(LoweringState& state, const FlatAST& flat, StringPool& pool, NodeId id,
                const NodeView& v,
                const std::unordered_map<std::string, std::vector<aura::ir::IRFunction>,
                                         aura::core::TransparentStringHash, std::equal_to<>>* cache,
                std::vector<std::string>* cache_hits) {
    auto callee_v = flat.get(v.child(0));
    // Check if callee is a known primitive (+, -, *, /, =, <, >, <=, >=)
    // and inline as direct IR opcode to avoid Call overhead.
    if (callee_v.tag == NodeTag::Variable) {
        auto callee_name = pool.resolve(callee_v.sym_id);
        // ── (list ...) → nested cons chain ────────────────────
        // Expand (list a b c) to (cons a (cons b (cons c ()))).
        // This avoids evaluator primitive dispatch and works in AOT.
        // Issue #2482: empty list is ConstVoid (make_void), never
        // fixnum 0 — int 0 is a number, not the list terminator.
        if (callee_name == "list") {
            return lower_call_list(state, flat, pool, id, v, cache, cache_hits);
        }
        // ── (when c body ...) / (unless c body ...) ──────────────
        // Issue #4903: these are tree-walker special forms. Under
        // force-soa (ContinueIr) a top-level `(when #t (display "a"))`
        // reached this switch as an ordinary call: every argument
        // (the body too) was evaluated eagerly, then `when` itself was
        // called -> "cannot call: when", rc=1, and a named-let loop
        // guarded by `when` never stopped. Lower them as the `if`
        // they are: body in sequence on the taken arm (non-tail error
        // values escape like a Begin body, #4552/#4899), unspecified
        // value on the other arm.
        if ((callee_name == "when" || callee_name == "unless") && v.children.size() >= 2) {
            return lower_call_when(state, flat, pool, id, v, cache, cache_hits, callee_name);
        }
        // ── (with-arena (size) body ...) ──────────────────────
        if (callee_name == "with-arena") {
            return lower_call_with_arena(state, flat, pool, id, v, cache, cache_hits);
        }
        // ── (with-request-arena thunk) (#5714) ────────────────
        if (callee_name == "with-request-arena") {
            return lower_call_with_request_arena(state, flat, pool, id, v, cache, cache_hits);
        }
        // ── (performance-region body ...) → set region flag ──────
        if (callee_name == "performance-region") {
            return lower_call_region(state, flat, pool, id, v, cache, cache_hits,
                                     aura::ir::Region::Performance);
        }
        // ── (evolution-region body ...) → set region flag ────────
        if (callee_name == "evolution-region") {
            return lower_call_region(state, flat, pool, id, v, cache, cache_hits,
                                     aura::ir::Region::Evolution);
        }
        // Issue #893: fixed table + string_view compare (no std::string temp /
        // unordered_map).
        static constexpr std::pair<std::string_view, IROpcode> kPrimOps[] = {
            {"+", IROpcode::Add},
            {"-", IROpcode::Sub},
            {"*", IROpcode::Mul},
            {"/", IROpcode::Div},
            {"=", IROpcode::Eq},
            {"<", IROpcode::Lt},
            {">", IROpcode::Gt},
            {"<=", IROpcode::Le},
            {">=", IROpcode::Ge},
            // Issue #1137: do NOT lower equal? to Eq — Eq is fixnum/pointer
            // equality and historically conflated int 0 with empty-list void.
            // equal? stays a call to the deep-equality primitive.
            // Issue #4470: do NOT lower eqv? to Eq. Eq is fixnum/pointer
            // identity on the JIT, and the interpreter also compares a
            // float with an int by magnitude, so (eqv? 2 2.0) became #t.
            // The runtime primitive checks same exactness, then identity.
            // Tree-walker and IR Call share that primitive.
            {"eq?", IROpcode::Eq},
            {"cons", IROpcode::MakePair},
            {"car", IROpcode::Car},
            {"cdr", IROpcode::Cdr},
        };
        const IROpcode* found_op = nullptr;
        for (const auto& e : kPrimOps) {
            if (e.first == callee_name) {
                found_op = &e.second;
                break;
            }
        }
        if (found_op) {
            return lower_call_arith(state, flat, pool, id, v, cache, cache_hits, *found_op,
                                    callee_name);
        }
        // Handle try/catch special form
        if (callee_name == "try") {
            return lower_call_try(state, flat, pool, id, v, cache, cache_hits);
        }
        // Pre-executed require/import/use: skip (already handled by pre_exec_requires)
        if (callee_name == "require" || callee_name == "import") {
            return lower_call_require(state, flat, pool, id, v, cache, cache_hits);
        }
        // Check if callee is a known non-arithmetic primitive (string ops, etc.)
        static const std::unordered_map<std::string, PrimId, aura::core::TransparentStringHash,
                                        std::equal_to<>>
            prim_call_map = {
                {"hash", PrimId::Hash},
                {"hash-length", PrimId::HashLength},
                {"hash-has-key?", PrimId::HashHasKey},
                {"hash-keys", PrimId::HashKeys},
                {"hash-values", PrimId::HashValues},
                {"string-append", PrimId::StringAppend},
                {"string-length", PrimId::StringLength},
                {"string-ref", PrimId::StringRef},
                {"substring", PrimId::Substring},
                {"string=?", PrimId::StringEq},
                {"string<?", PrimId::StringLt},
                // Issue #4175: complete the R7RS string comparison suite.
                {"string>?", PrimId::StringGt},
                {"string>=?", PrimId::StringGe},
                {"string<=?", PrimId::StringLe},
                {"number->string", PrimId::NumberToString},
                {"string->number", PrimId::StringToNumber},
                {"display", PrimId::Display},
                {"write", PrimId::Write},
                {"newline", PrimId::Newline},
                {"error", PrimId::Error},
                {"assert", PrimId::Assert},
                {"raise", PrimId::Raise},
                {"error?", PrimId::ErrorP},
                {"read", PrimId::Read},
                {"read-file", PrimId::ReadFile},
                {"write-file", PrimId::WriteFile},
                {"file-exists?", PrimId::FileExists},
                {"gensym", PrimId::Gensym},
                {"apply", PrimId::Apply},
                {"vector", PrimId::Vector},
                {"vector-ref", PrimId::VectorRef},
                {"vector-set!", PrimId::VectorSet},
                {"vector-length", PrimId::VectorLength},
                {"vector?", PrimId::VectorP},
                {"make-vector", PrimId::MakeVector},
                {"import", PrimId::Import},
                {"char=?", PrimId::CharEq},
                {"char<?", PrimId::CharLt},
                {"char->integer", PrimId::CharToInteger},
                {"integer->char", PrimId::IntegerToChar},
                {"quotient", PrimId::Quotient},
                {"remainder", PrimId::Remainder},
                {"length", PrimId::ListLength},
                {"list-ref", PrimId::ListRef},
                {"reverse", PrimId::ListReverse},
                {"pair?", PrimId::PairP},
                {"null?", PrimId::NullP},
            };
        // Hash operations: emit inline opcodes (avoid PrimCall dispatch).
        // Issue #2569: (hash-ref h k default) has 4 children but must NOT
        // share the MakePair packing used by (hash-set! h k v) — that
        // path treated the default as a value, built (k . default) as
        // the "key", and HashRef looked up a pair → always miss → ().
        // 2-arg hash-ref / hash-remove! → HashRef/HashRemove.
        // 3-arg hash-ref (with default) → general Call (prim honors default).
        // hash-set! with 3 data args keeps MakePair packing.
        if ((callee_name == "hash-ref" || callee_name == "hash-remove!" ||
             callee_name == "hash-set!") &&
            !(callee_name == "hash-ref" && v.children.size() >= 4) && v.children.size() >= 3) {
            return lower_call_hash(state, flat, pool, id, v, cache, cache_hits, callee_name);
        }
        auto pcit = prim_call_map.find(callee_name);
        if (pcit != prim_call_map.end()) {
            return lower_call_prim(state, flat, pool, id, v, cache, cache_hits, callee_name,
                                   static_cast<std::uint32_t>(pcit->second));
        }
        // ── Expand cond to nested if/Branch IR ─────────────────
        // (cond (p1 b1) (p2 b2) ... (else bn))
        // → if p1: b1; elif p2: b2; ... else: bn
        if (callee_name == "cond" && v.children.size() >= 2) {
            return lower_call_cond(state, flat, pool, id, v, cache, cache_hits);
        }
        // ── Expand and/or/not to IR opcodes ───────────────────────
        // These must NOT go through OpPrimitive + OpCall (which requires
        // the evaluator runtime for primitive dispatch). AOT binaries
        // can only handle direct IR instructions.
        //
        // not: IROpcode::Not (inlined in LLVM builder)
        // and: short-circuit via Branch + ConstVoid + Jump pattern
        // or:  short-circuit via Branch + Local + Jump pattern
        //
        // not: inlined as IROpcode::Not (expanded to LLVM ICmp + Xor)
        if (callee_name == "not" && v.children.size() == 2) {
            return lower_call_not(state, flat, pool, id, v, cache, cache_hits);
        }
        if (callee_name == "and" && v.children.size() >= 2) {
            return lower_call_and(state, flat, pool, id, v, cache, cache_hits);
        }
        if (callee_name == "or" && v.children.size() >= 2) {
            return lower_call_or(state, flat, pool, id, v, cache, cache_hits);
        }
        // Issue #4320: (while cond body ...) re-evaluates every arm.
        // A general Call lowered the arms once, so force-soa ran
        // the body a single time. Same split as the tree walker.
        // Issue #4379: zero-arg lambda arms are the stdlib trim /
        // split shape. The while primitive applies evaluator
        // closures; an IR MakeClosure is not one of those, so the
        // loop never ran and set! of the let cell was skipped.
        // Inline those bodies into this function's cells.
        // Issue #4466: later body forms belong in the loop. A mix
        // of bare expressions and thunks falls through.
        if (callee_name == "while" && v.children.size() >= 3 && state.cur_func) {
            auto c1 = flat.get(v.child(1));
            auto c2 = flat.get(v.child(2));
            const bool bare = c1.tag != NodeTag::Lambda && c2.tag != NodeTag::Lambda;
            auto zero_arg_thunk = [](const NodeView& n) {
                return n.tag == NodeTag::Lambda && n.params.empty() && n.int_value == 0 &&
                       !n.children.empty();
            };
            bool all_thunk = true;
            for (std::size_t i = 1; i < v.children.size(); ++i) {
                if (!zero_arg_thunk(flat.get(v.child(i)))) {
                    all_thunk = false;
                    break;
                }
            }
            if (bare || all_thunk) {
                // Issue #4619: an error value in the test or in a body
                // form leaves the loop the way begin lets an error
                // leave (#2570) — it is not a value the loop may drop.
                // The Begin rule (Issue #4552) decides when the error
                // escapes. Issue #4899 follow-up: since #4899 that is
                // every depth, the top level included; a top-level
                // `(while (< i 3) (car i) ...)` under force-soa direct
                // dropped the body error (rc=0) while the walker
                // faces raised it.
                constexpr bool escape_errors = true;
                auto cond_id = all_thunk ? flat.get(v.child(1)).child(0) : v.child(1);
                auto head = state.alloc_block();
                state.emit(IROpcode::Jump, head);
                state.cur_block = head;
                auto cond_slot = lower_data_operand(state, flat, pool, cond_id, cache, cache_hits,
                                                    escape_errors);
                auto body_blk = state.alloc_block();
                auto done_blk = state.alloc_block();
                state.emit(IROpcode::Branch, cond_slot, body_blk, done_blk);
                state.cur_block = body_blk;
                for (std::size_t i = 2; i < v.children.size(); ++i) {
                    auto body_id = all_thunk ? flat.get(v.child(i)).child(0) : v.child(i);
                    (void)lower_data_operand(state, flat, pool, body_id, cache, cache_hits,
                                             escape_errors);
                }
                state.emit(IROpcode::Jump, head);
                state.cur_block = done_blk;
                auto result_slot = state.alloc_local();
                state.emit(IROpcode::ConstVoid, result_slot);
                return result_slot;
            }
        }
        // Check if callee is a cached define function (now handled by Variable handler)
        // Fall through to general function call path
    }
    return lower_call_general(state, flat, pool, id, v, cache, cache_hits);
}
static std::uint32_t lower_flat_expr(
    LoweringState& state, const FlatAST& flat, StringPool& pool, NodeId id,
    const std::unordered_map<std::string, std::vector<aura::ir::IRFunction>,
                             aura::core::TransparentStringHash, std::equal_to<>>* cache = nullptr,
    std::vector<std::string>* cache_hits = nullptr) {
    // Track current flat/pool for closure bridge data
    state.current_flat = &flat;
    state.current_pool = &pool;
    LoweringState::SourceScope scope(state, id); // RAII: protects type_id propagation
    // Issue #507: debug contract on valid NodeId range (observe mode
    // uses early exit below instead of aborting on stale ids).
    contract_assert(id == NULL_NODE || id < flat.size());
    // Early exit for invalid ids (backup for contract-observe mode)
    if (id == NULL_NODE || id >= flat.size()) {
        auto slot = state.alloc_local();
        state.emit(IROpcode::ConstI64, slot, 0, 0);
        return slot;
    }
    auto v = flat.get(id);
    switch (v.tag) {
        case NodeTag::LiteralFloat:
        case NodeTag::LiteralInt:
        case NodeTag::LiteralString:
            return lower_flat_literal(state, flat, pool, id, v, cache, cache_hits);
        case NodeTag::Variable: {
            return lower_flat_variable(state, flat, pool, id, v, cache, cache_hits);
        }
        case NodeTag::Call: {
            return lower_flat_call(state, flat, pool, id, v, cache, cache_hits);
        }
        case NodeTag::IfExpr: {
            return lower_flat_if(state, flat, pool, id, v, cache, cache_hits);
        }
        case NodeTag::Lambda: {
            return lower_flat_lambda(state, flat, pool, id, v, cache, cache_hits);
        }
        case NodeTag::Let:
        case NodeTag::LetRec: {
            return lower_flat_let(state, flat, pool, id, v, cache, cache_hits);
        }
        case NodeTag::Define: {
            return lower_flat_define(state, flat, pool, id, v, cache, cache_hits);
        }
        case NodeTag::Begin: {
            return lower_flat_begin(state, flat, pool, id, v, cache, cache_hits);
        }
        case NodeTag::Set: {
            return lower_flat_set(state, flat, pool, id, v, cache, cache_hits);
        }
        case NodeTag::Quote: {
            return lower_flat_quote(state, flat, pool, id, v, cache, cache_hits);
        }
        case NodeTag::TypeAnnotation: {
            return lower_flat_type_annotation(state, flat, pool, id, v, cache, cache_hits);
        }
        case NodeTag::Coercion: {
            return lower_flat_coercion(state, flat, pool, id, v, cache, cache_hits);
        }
        case NodeTag::Linear:
        case NodeTag::Move:
        case NodeTag::Borrow:
        case NodeTag::MutBorrow:
        case NodeTag::Drop: {
            return lower_flat_linear(state, flat, pool, id, v, cache, cache_hits);
        }
        case NodeTag::MacroDef:
        default: {
            // Macros handled by evaluator fallback; emit 0
            auto slot = state.alloc_local();
            state.emit(IROpcode::ConstI64, slot, 0, 0);
            return slot;
        }
    }
}
// ── Issue #150 Phase 2: automatic region inference helpers ─
// Walk the FlatAST collecting all node ids that are calls
// to mutation primitives (mutate:*, ast:*, current-eval).
// The set is then used by the inference loop in
// lower_to_ir_impl to flag Define / Lambda bodies that
// contain these nodes as Evolution.
//
// Issue #896 Phase 2: generation-stamped thread_local cache so
// repeated lowerings of the same FlatAST skip the O(N) rescan.
static void collect_mutation_calls(const FlatAST& flat,
                                   std::unordered_set<aura::ast::NodeId>& out) {
    for (aura::ast::NodeId i = 0; i < flat.size(); ++i) {
        if (i >= flat.size())
            break;
        auto v = flat.get(i);
        if (v.tag != aura::ast::NodeTag::Call)
            continue;
        if (v.children.empty())
            continue;
        auto fn_id = v.child(0);
        if (fn_id == aura::ast::NULL_NODE)
            continue;
        auto fn = flat.get(fn_id);
        if (fn.tag != aura::ast::NodeTag::Variable)
            continue;
        // We only flag the call site; the caller's name
        // (mutate:*, etc.) is checked at the call site in
        // lower_to_ir_impl's inference loop via the pool.
        out.insert(i);
    }
}
// Issue #896: cache Call-site set keyed by FlatAST address + generation.
// Invalidated when FlatAST generation bumps (structural mutation).
static const std::unordered_set<aura::ast::NodeId>& mutation_calls_cached(const FlatAST& flat) {
    struct Cache {
        const FlatAST* flat = nullptr;
        std::uint16_t gen = 0;
        std::unordered_set<aura::ast::NodeId> nodes;
    };
    static thread_local Cache cache;
    const auto gen = flat.generation();
    if (cache.flat == &flat && cache.gen == gen)
        return cache.nodes;
    cache.nodes.clear();
    collect_mutation_calls(flat, cache.nodes);
    cache.flat = &flat;
    cache.gen = gen;
    return cache.nodes;
}
// Issue #896: memoized subtree reachability — O(N) total instead of
// O(M·N·depth) repeated recursive walks. memo[id]: -1 unknown, 0/1 result.
static bool subtree_uses_node_memo(const FlatAST& flat, aura::ast::NodeId root,
                                   const std::unordered_set<aura::ast::NodeId>& target_set,
                                   std::vector<std::int8_t>& memo) {
    if (root == aura::ast::NULL_NODE || root >= flat.size())
        return false;
    if (memo[root] >= 0)
        return memo[root] != 0;
    if (target_set.count(root)) {
        memo[root] = 1;
        return true;
    }
    auto v = flat.get(root);
    for (auto c : v.children) {
        if (subtree_uses_node_memo(flat, c, target_set, memo)) {
            memo[root] = 1;
            return true;
        }
    }
    memo[root] = 0;
    return false;
}
// ── Internal: lower_to_ir with optional cache ──────────────────
static IRModule lower_to_ir_impl(
    FlatAST& flat, StringPool& pool, ASTArena& arena,
    const std::unordered_map<std::string, std::vector<aura::ir::IRFunction>,
                             aura::core::TransparentStringHash, std::equal_to<>>* cache,
    std::vector<std::string>* cache_hits = nullptr, const Primitives* primitives = nullptr,
    const aura::core::TypeRegistry* type_reg = nullptr,
    const std::unordered_map<std::string, std::vector<aura::ir::ClosureBridgeData>,
                             aura::core::TransparentStringHash, std::equal_to<>>* cache_bridge =
        nullptr,
    const std::unordered_map<std::string, std::shared_ptr<const std::vector<std::string>>,
                             aura::core::TransparentStringHash, std::equal_to<>>* cache_strings =
        nullptr,
    const std::string* self_name = nullptr,
    const std::unordered_map<std::string, std::size_t, aura::core::TransparentStringHash,
                             std::equal_to<>>* value_cells = nullptr,
    std::uint32_t narrowing_evidence = 0,
    std::vector<std::pair<std::string, aura::ast::NodeId>>* unbound_globals =
        nullptr) { // Issue #280
    LoweringState state(arena);
    // Issue #684 dual-emit scaffold + #1318 bridge counter.
    // Issue #1377: default OFF — dual-emit paid ~50% memory / 10-30% lower
    // time with no production consumer (SoA only fed metrics + convert-back).
    // Opt-in via ir_soa_migration::set_soa_dual_emit_enabled(true) /
    // CompilerService::set_soa_dual_emit(true).
    // Issue #2254 AC1: under production AURA_IR_SOA_ONLY=1, SoA is the
    // single source of truth after lower_to_ir. Dual-emit is reserved
    // for tests that explicitly opt in via soa_dual_emit_enabled() +
    // AURA_IR_SOA_ONLY=0. Production runtime should leave SoA as the
    // sole live representation; the soa_dual_emit_enabled() runtime
    // flag is the explicit per-test override.
    if (aura::compiler::ir_soa_migration::soa_dual_emit_enabled() && !AURA_IR_SOA_ONLY) {
        // Issue #1920: lowering is a Phase 2 SoA consumer when dual-emit on.
        aura::compiler::ir_soa_migration::record_consumer_lowering();
        state.enable_soa_dual_emit();
        aura::compiler::ir_soa_migration::record_dual_emit_bridge();
        // Issue #2254 AC4: any dual-emit under production is a residual
        // AoS bridge — bump the metric so dashboards see it.
        aura::compiler::g_residual_aos_bridge_total_atomic().fetch_add(1,
                                                                       std::memory_order_relaxed);
    } else {
        aura::compiler::ir_soa_migration::record_dual_emit_skipped();
        // Clear thread-local snapshot so absorb_lower_soa_snapshot does
        // not re-absorb a previous opt-in lower's SoA columns.
        g_last_soa_snapshot = {};
        // Issue #2254 AC1: SoA-only path is the production default.
        aura::compiler::g_soa_only_path_total_atomic().fetch_add(1, std::memory_order_relaxed);
    }
    state.instruction_reserve_hint = flat.size();
    state.value_cells = value_cells;
    state.current_narrowing_evidence = narrowing_evidence;
    // Issue #4607: the --jit entry installs this sink so it can refuse to
    // compile a program that references an unbound global (the
    // interpreter raises "unbound variable: <name>"; the JIT would have
    // compiled the reference as the constant 0 and dispatched 0 as
    // closure id 0).
    state.unbound_globals = unbound_globals;
    // Issue #150 Phase 2: automatic region inference pass.
    // Walk the FlatAST before main lowering. For each Define
    // and Lambda, recursively scan the body for mutation
    // primitives (mutate:*, eval-current, ast:*, etc.). If
    // any are found and the function has no explicit
    // annotation, set the region to Evolution. Don't
    // override explicit (performance-region / evolution-
    // region) annotations — those take precedence.
    //
    // Conservative MVP: only direct mutation detection in
    // the function body. Transitive inference (a function
    // that calls another function marked Evolution) is
    // Phase 2b/3 (call graph + mutation impact analysis).
    {
        // Issue #896: generation-cached Call set + shared memo for all
        // Define/Lambda probes (O(N) total, reuses cache across re-lowers).
        const auto& mutating_nodes = mutation_calls_cached(flat);
        // Issue #4681: this pass only ever *sets* Evolution regions, and
        // only for subtrees that reach a mutating call. No mutating call →
        // nothing to do; same FlatAST generation as the last full pass →
        // already applied. Either way skip the O(N) node walk that every
        // per-define relower used to pay.
        struct RegionPassDone {
            const FlatAST* flat = nullptr;
            std::uint16_t gen = 0;
            std::size_t size = 0;
        };
        static thread_local RegionPassDone region_done;
        const bool region_pass_needed =
            !mutating_nodes.empty() &&
            !(region_done.flat == &flat && region_done.gen == flat.generation() &&
              region_done.size == flat.size());
        std::vector<std::int8_t> mut_memo(region_pass_needed ? flat.size() : 0,
                                          static_cast<std::int8_t>(-1));
        for (aura::ast::NodeId i = 0; region_pass_needed && i < flat.size(); ++i) {
            if (i >= flat.size())
                break;
            const auto tg = flat.tag(i);
            if (tg != aura::ast::NodeTag::Define && tg != aura::ast::NodeTag::Lambda)
                continue;
            auto v = flat.get(i);
            if (v.tag == aura::ast::NodeTag::Define) {
                auto sym = v.sym_id;
                if (sym == aura::ast::INVALID_SYM)
                    continue;
                if (flat.get_function_region_for_sym(sym).has_value())
                    continue;
                if (subtree_uses_node_memo(flat, v.child(0), mutating_nodes, mut_memo)) {
                    flat.set_function_region(
                        sym, static_cast<std::uint8_t>(aura::ir::Region::Evolution));
                }
            } else if (v.tag == aura::ast::NodeTag::Lambda) {
                if (flat.get_function_region_for_lambda(i).has_value())
                    continue;
                if (subtree_uses_node_memo(flat, i, mutating_nodes, mut_memo)) {
                    flat.set_function_region_lambda(
                        i, static_cast<std::uint8_t>(aura::ir::Region::Evolution));
                }
            }
        }
        if (region_pass_needed) {
            region_done.flat = &flat;
            region_done.gen = flat.generation();
            region_done.size = flat.size();
        }
    }
    state.primitives = primitives;
    state.type_reg = type_reg;
    state.cache_bridge = cache_bridge;
    state.cache_strings = cache_strings;
    if (self_name && !self_name->empty()) {
        state.self_name = *self_name;
    }
    state.module = {};
    // Create top-level function
    IRFunction top_func;
    top_func.id = 0;
    top_func.name = "__top__";
    top_func.entry_block = 0;
    top_func.blocks.push_back({0, {}, {}});
    state.cur_func = &top_func;
    state.cur_block = 0;
    state.local_count = 0;
    // Issue #684: bootstrap SoA __top__ function + entry block (the AoS
    // path creates the first block directly; dual-emit needs parity).
    if (state.dual_emit_soa) {
        state.module_v2.functions.push_back({});
        if (state.instruction_reserve_hint > 0)
            state.module_v2.functions.back().reserve(state.instruction_reserve_hint);
        state.cur_func_v2_idx = 0;
        (void)state.module_v2.add_block(state.cur_func_v2_idx);
        ++state.soa_functions_emitted;
    }
    auto result_slot = lower_flat_expr(state, flat, pool, flat.root, cache, cache_hits);
    // Emit return
    state.emit(IROpcode::Return, result_slot);
    top_func.local_count = state.local_count;
    top_func.region = state.region;
    auto top_id = state.module.add_function(std::move(top_func));
    state.module.entry_function_id = top_id;
    // Issue #684 / #2820: seal EVERY function's last SoA block + publish
    // snapshot. alloc_block only seals the previous block when a new one
    // is allocated; without finalize_soa_module the last block of each
    // function keeps a stale end_idx and SoA readers miss the tail.
    if (state.dual_emit_soa && !state.module_v2.functions.empty()) {
        state.finalize_soa_module(); // Issue #2820
        const auto v2_idx = state.cur_func_v2_idx;
        if (v2_idx < state.module_v2.functions.size()) {
            auto& soa_fn = state.module_v2.functions[v2_idx];
            soa_fn.local_count = state.local_count;
            if (!top_func.name.empty())
                soa_fn.name = top_func.name;
        }
    }
    g_last_soa_snapshot.instructions_emitted = state.soa_instructions_emitted;
    g_last_soa_snapshot.functions_emitted = state.soa_functions_emitted;
    g_last_soa_snapshot.type_metadata_stamped = state.soa_type_metadata_stamped;
    g_last_soa_snapshot.module = std::move(state.module_v2);
    // Issue #1258: post dual-emit strong consistency check —
    // SoA function/instr counts must match AoS module shape when
    // dual-emit was active. Mismatch bumps a counter and forces
    // full dirty on the snapshot module (safe re-lower fallback).
    if (state.dual_emit_soa) {
        const auto aos_fns = state.module.functions.size();
        const auto soa_fns = g_last_soa_snapshot.module.functions.size();
        bool ok = (soa_fns == aos_fns) || (aos_fns == 0);
        g_last_soa_snapshot.consistency_ok = ok;
        ++g_last_soa_snapshot.consistency_checks;
        if (!ok) {
            ++g_last_soa_snapshot.consistency_mismatches;
            // Issue #1657: targeted partial dirty instead of full SoA
            // mark_all_blocks_dirty(). The mismatch is function-count
            // based (aos_fns != soa_fns), so we dirty only the SoA
            // functions that don't have a matching AoS counterpart.
            // The full-dirty path stays as a fallback when the
            // function counts diverge so widely that we can't safely
            // align individual functions. Bumps
            // soa_consistency_partial_dirty_total when the targeted
            // path resolves the mismatch; otherwise bumps the
            // pre-existing consistency_mismatches counter.
            if (aos_fns > 0 && soa_fns > 0 && aos_fns <= soa_fns) {
                // SoA has extra functions (e.g. helpers emitted
                // after the matching AoS pass) — dirty the tail only.
                // Issue #1657: targeted partial dirty (metric bumped
                // by service/evaluator callers when they observe
                // consistency_mismatches / partial_dirty totals).
                for (std::size_t fi = aos_fns; fi < soa_fns; ++fi) {
                    g_last_soa_snapshot.module.functions[fi].mark_all_blocks_dirty();
                }
            } else {
                // Counts diverge too widely — safe re-lower fallback.
                for (auto& fn : g_last_soa_snapshot.module.functions)
                    fn.mark_all_blocks_dirty();
            }
        }
        // Issue #2034 / #2139: remaining block↔instruction dirty desync is a
        // hard consistency_mismatch. Repair via finish_dirty_sync (single
        // production entry); dual-emit consumers then see every dirty block
        // fully dirty.
        const auto desync = g_last_soa_snapshot.module.count_block_instr_dirty_desync();
        if (desync > 0) {
            ++g_last_soa_snapshot.consistency_mismatches;
            g_last_soa_snapshot.consistency_ok = false;
            (void)g_last_soa_snapshot.module.finish_dirty_sync();
        }
    }
    return state.module;
}
// ── lower_to_ir (FlatAST path) — native, no full-tree reconstruct ──
IRModule
lower_to_ir(FlatAST& flat, StringPool& pool, ASTArena& arena, const Primitives* primitives,
            const aura::core::TypeRegistry* type_reg, std::uint32_t narrowing_evidence,
            std::vector<std::pair<std::string, aura::ast::NodeId>>* unbound_globals) { // Issue #280
    // Issue #127: delegate to the Result-returning version.
    // Lowering never reports an error today (it's all
    // fall-through: silently emits a ConstI64 0 for unknown
    // refs), so unwrap() is safe. When the lowering path
    // starts producing diagnostics (e.g., for type-registry
    // lookups), the unwrap becomes a real error channel.
    return lower_to_ir_result(flat, pool, arena, primitives, type_reg, narrowing_evidence,
                              unbound_globals)
        .value();
}
// ── lower_to_ir_with_cache ─────────────────────────────────────
IRModule lower_to_ir_with_cache(
    FlatAST& flat, StringPool& pool, ASTArena& arena,
    const std::unordered_map<std::string, std::vector<aura::ir::IRFunction>,
                             aura::core::TransparentStringHash, std::equal_to<>>* cache,
    std::vector<std::string>* cache_hits, const Primitives* primitives,
    const std::unordered_map<std::string, std::vector<aura::ir::ClosureBridgeData>,
                             aura::core::TransparentStringHash, std::equal_to<>>* cache_bridge,
    const std::unordered_map<std::string, std::shared_ptr<const std::vector<std::string>>,
                             aura::core::TransparentStringHash, std::equal_to<>>* cache_strings,
    const std::string* self_name, const aura::core::TypeRegistry* type_reg,
    const std::unordered_map<std::string, std::size_t, aura::core::TransparentStringHash,
                             std::equal_to<>>* value_cells,
    std::uint32_t narrowing_evidence) { // Issue #280
    return lower_to_ir_with_cache_result(flat, pool, arena, cache, cache_hits, primitives,
                                         cache_bridge, cache_strings, self_name, type_reg,
                                         value_cells, narrowing_evidence)
        .value();
}
// ── lower_to_ir_result / lower_to_ir_with_cache_result ─────────
//
// Issue #127: Result-returning variants. The implementation
// calls the same private `lower_to_ir_impl` and wraps the
// result. Today, `lower_to_ir_impl` never fails (it's a
// fall-through path), so the result is always `Ok`.
//
// When the lowering path starts producing real diagnostics
// (e.g., for unknown primitives, type-registry lookups, or
// invalid IR shapes), this is the channel through which
// those errors flow to the caller.
aura::diag::LowerResult<IRModule> lower_to_ir_result(
    FlatAST& flat, StringPool& pool, ASTArena& arena, const Primitives* primitives,
    const aura::core::TypeRegistry* type_reg, std::uint32_t narrowing_evidence,
    std::vector<std::pair<std::string, aura::ast::NodeId>>* unbound_globals) { // #280
    return lower_to_ir_impl(flat, pool, arena, nullptr, nullptr, primitives, type_reg, nullptr,
                            nullptr, nullptr, nullptr, narrowing_evidence, unbound_globals);
}
aura::diag::LowerResult<IRModule> lower_to_ir_with_cache_result(
    FlatAST& flat, StringPool& pool, ASTArena& arena,
    const std::unordered_map<std::string, std::vector<aura::ir::IRFunction>,
                             aura::core::TransparentStringHash, std::equal_to<>>* cache,
    std::vector<std::string>* cache_hits, const Primitives* primitives,
    const std::unordered_map<std::string, std::vector<aura::ir::ClosureBridgeData>,
                             aura::core::TransparentStringHash, std::equal_to<>>* cache_bridge,
    const std::unordered_map<std::string, std::shared_ptr<const std::vector<std::string>>,
                             aura::core::TransparentStringHash, std::equal_to<>>* cache_strings,
    const std::string* self_name, const aura::core::TypeRegistry* type_reg,
    const std::unordered_map<std::string, std::size_t, aura::core::TransparentStringHash,
                             std::equal_to<>>* value_cells,
    std::uint32_t narrowing_evidence) { // Issue #280
    // Issue #2109 / #2190: consult storm-aware partial gate at the
    // cache-aware lower entry. Callers (relower_define_blocks / dirty
    // workspace sweep) decide partial vs full; recording the threshold
    // + StormLevel Global gate keeps the decision wired end-to-end into
    // lowering (AC3). Cache-hit partial reuse is decided by service
    // before invoking this path; dirty_count==0 → no-op threshold, but
    // storm consult still counts (#2190 metrics).
    (void)aura::compiler::should_partial_relower_storm_aware(/*dirty_count=*/0);
    (void)aura::compiler::get_partial_relower_threshold();
    return lower_to_ir_impl(flat, pool, arena, cache, cache_hits, primitives, type_reg,
                            cache_bridge, cache_strings, self_name, value_cells,
                            narrowing_evidence);
}
// ── lower_function_at — per-function lowering (Issue #224 cycle 3) ─
//
// Lower a single Lambda AST node into a self-contained
// IRFunction. Reuses lower_to_ir_impl to do the work, then
// extracts the Lambda function (the one that isn't the
// __top__ entry function).
//
// Cycle 3 scope notes:
//   - The __top__ entry function is created by lower_to_ir_impl
//     and then discarded. The call is wasteful but simple.
//   - Re-running the region inference pass + caching on the
//     caller's flat is OK because the inference is idempotent
//     (marks functions with mutation calls as Evolution; safe
//     to re-run).
//   - The returned function's id is 0; the caller is
//     responsible for assigning the correct func_id and
//     rebinding MakeClosure operands in callers.
//   - The per-function passes (compute_kind, constant_fold) are
//     NOT run here; the caller should run them after
//     replacement, matching what cache_define does for the
//     full-bundle path.
IRFunction lower_function_at(
    FlatAST& flat, StringPool& pool, ASTArena& arena, NodeId lambda_node_id,
    const Primitives* primitives,
    const std::unordered_map<std::string, std::vector<aura::ir::IRFunction>,
                             aura::core::TransparentStringHash, std::equal_to<>>* cache,
    std::vector<std::string>* cache_hits) {
    if (lambda_node_id == NULL_NODE || lambda_node_id >= flat.size()) {
        return IRFunction{};
    }
    // Save the current root and replace with the Lambda node.
    // lower_to_ir_impl starts from flat.root, so swapping
    // root lets the same pipeline lower just the Lambda
    // subtree. We restore the root on the way out.
    auto saved_root = flat.root;
    flat.root = lambda_node_id;
    IRModule ir_mod;
    // Use the simpler lower_to_ir (no cache) — the per-function
    // path doesn't need cache_hits / dep tracking (the caller
    // already has the dependency graph and the function is
    // self-contained).
    (void)cache;
    (void)cache_hits;
    ir_mod = lower_to_ir_impl(flat, pool, arena, /*cache=*/nullptr, /*cache_hits=*/nullptr,
                              primitives, /*type_reg=*/nullptr,
                              /*cache_bridge=*/nullptr, /*cache_strings=*/nullptr,
                              /*self_name=*/nullptr);
    flat.root = saved_root;
    // The result has functions: [0] = __top__ (entry, with
    // MakeClosure call), [1] = __lambda__ (the actual function).
    // We return [1] and let the caller re-assign func_id.
    if (ir_mod.functions.size() < 2) {
        return IRFunction{};
    }
    // Find the non-entry function (in case the lowering added
    // helper functions for nested lambdas; for the simple
    // case there's exactly one).
    // For cycle 3 we return the FIRST non-entry function and
    // discard any nested lambdas (those are re-lowered on
    // subsequent per-function calls or the next full re-lower).
    for (auto& fn : ir_mod.functions) {
        if (fn.id != ir_mod.entry_function_id) {
            fn.id = 0; // caller assigns
            return std::move(fn);
        }
    }
    return IRFunction{};
}
// ── unparse_node — FlatAST → S-expression source ───────────────
std::string unparse_node(const FlatAST& flat, const StringPool& pool, NodeId id, int indent) {
    if (id == NULL_NODE || id >= flat.size())
        return "()";
    auto v = flat.get(id);
    auto indent_str = [](int d) { return std::string(static_cast<std::size_t>(d * 2), ' '); };
    switch (v.tag) {
        case NodeTag::LiteralInt:
            // Issue #4357: pre-cache re-parses this text into function_sources_.
            // Printing #t/#f as 1/0 makes the IR closure return an integer.
            if (flat.marker(id) == SyntaxMarker::BoolLiteral)
                return v.int_value ? "#t" : "#f";
            // Issue #4635 follow-up: `()` must re-parse as the empty list, not
            // as the number 0 (closure-bridge / pre-cache re-parse path).
            if (flat.marker(id) == SyntaxMarker::EmptyList)
                return "()";
            return std::to_string(v.int_value);
        case NodeTag::LiteralFloat: {
            // Issue #4475: the dirty-define relower and the closure-bridge
            // body_source both re-parse this text. The default arm printed
            // "()", which re-parses as the nil sentinel (LiteralInt 0), so
            // float literals in workspace lambda bodies evaluated to 0.
            // Issue #5295: same rule as the #2922 SSOT append_float.
            // ".0" only when the spelling has no exponent and no fraction.
            return format_float_shortest(v.float_value);
        }
        case NodeTag::LiteralString: {
            auto s = pool.resolve(v.sym_id);
            std::string out = "\"";
            for (char c : s) {
                if (c == '"')
                    out += "\\\"";
                else if (c == '\\')
                    out += "\\\\";
                else if (c == '\n')
                    out += "\\n";
                else
                    out += c;
            }
            return out + "\"";
        }
        case NodeTag::Variable:
            return std::string(pool.resolve(v.sym_id));
        case NodeTag::Call: {
            // Check: is this a lambda application? ((lambda ...) ...)
            // Format: (func arg1 arg2 ...)
            auto callee = v.child(0);
            std::string s = "(";
            s += unparse_node(flat, pool, callee, indent + 1);
            for (std::size_t i = 1; i < v.children.size(); ++i) {
                auto arg_str = unparse_node(flat, pool, v.child(i), indent + 1);
                // If arg is multiline or makes total line too long, use newline
                bool long_arg = arg_str.size() > ::aura::scale::kForty ||
                                (s.size() + arg_str.size() + 2 > ::aura::scale::kEighty &&
                                 s.size() > ::aura::scale::kTwenty);
                if (long_arg) {
                    s += "\n" + indent_str(indent + 1) + arg_str;
                } else {
                    s += " " + arg_str;
                }
            }
            s += ")";
            return s;
        }
        case NodeTag::IfExpr: {
            std::string s = "(if ";
            s += unparse_node(flat, pool, v.child(0), indent + 1);
            auto then_str = unparse_node(flat, pool, v.child(1), indent + 1);
            auto else_str = unparse_node(flat, pool, v.child(2), indent + 1);
            if (then_str.size() + else_str.size() > ::aura::scale::kForty) {
                s += "\n" + indent_str(indent + 1) + then_str;
                s += "\n" + indent_str(indent + 1) + else_str;
            } else {
                s += " " + then_str + " " + else_str;
            }
            s += ")";
            return s;
        }
        case NodeTag::Lambda: {
            // Bit 0 is the dotted-rest flag (FlatAST::add_lambda). Issue #5296:
            // workspace:switch republishes every define through this printer,
            // then the sandbox-off specialiser re-reads that text. Without
            // the dot, the #4621 rest gate does not fire and a variadic
            // define is rebound as fixed-arity (`f expects 2 arguments`).
            const bool dotted = (v.int_value & 1) != 0;
            const auto n = v.params.size();
            std::string s = "(lambda (";
            for (std::size_t i = 0; i < n; ++i) {
                const bool rest = dotted && i + 1 == n;
                if (i > 0)
                    s += " ";
                if (rest)
                    s += ". ";
                s += pool.resolve(v.params[i]);
            }
            s += ")\n" + indent_str(indent + 1);
            s += unparse_node(flat, pool, v.child(0), indent + 1);
            s += ")";
            return s;
        }
        case NodeTag::Let:
        case NodeTag::LetRec: {
            std::string kw = (v.tag == NodeTag::LetRec) ? "letrec" : "let";
            std::string s = "(" + kw + " ((";
            s += pool.resolve(v.sym_id);
            s += " ";
            s += unparse_node(flat, pool, v.child(0), indent + 1);
            s += "))\n" + indent_str(indent + 1);
            s += unparse_node(flat, pool, v.child(1), indent + 1);
            s += ")";
            return s;
        }
        case NodeTag::Define: {
            std::string s = "(define ";
            s += pool.resolve(v.sym_id);
            auto val_str = unparse_node(flat, pool, v.child(0), indent + 1);
            if (val_str.size() > ::aura::scale::kThirty) {
                s += "\n" + indent_str(indent + 1) + val_str;
            } else {
                s += " " + val_str;
            }
            s += ")";
            return s;
        }
        case NodeTag::Begin: {
            std::string s = "(begin";
            for (std::size_t i = 0; i < v.children.size(); ++i) {
                s += "\n" + indent_str(indent + 1);
                s += unparse_node(flat, pool, v.child(i), indent + 1);
            }
            return s + ")";
        }
        case NodeTag::Set: {
            return "(set! " + std::string(pool.resolve(v.sym_id)) + " " +
                   unparse_node(flat, pool, v.child(0), indent + 1) + ")";
        }
        case NodeTag::Pair: {
            return "(" + unparse_node(flat, pool, v.child(0), indent + 1) + " . " +
                   unparse_node(flat, pool, v.child(1), indent + 1) + ")";
        }
        case NodeTag::Quote: {
            return "(quote " + unparse_node(flat, pool, v.child(0), indent + 1) + ")";
        }
        case NodeTag::TypeAnnotation: {
            return "(the " + std::string(pool.resolve(v.sym_id)) + " " +
                   unparse_node(flat, pool, v.child(0), indent + 1) + ")";
        }
        case NodeTag::Coercion: {
            // Issue #4550: emit the parser's (cast expr : Type) form. The old
            // "(coerce expr)" re-parsed as a call to an unbound `coerce`, so a
            // define whose body carried a typecheck-inserted coercion was
            // re-lowered (IR specialise after eval-current) into a call of a
            // non-closure: every call failed with "eval_flat: invalid closure".
            // Same spelling as ast_unparse (coercion_type_name).
            std::string_view tname = "Any";
            switch (v.int_value) {
                case 0:
                    tname = "Int";
                    break;
                case 1:
                    tname = "String";
                    break;
                case 2:
                    tname = "Bool";
                    break;
                default: // 3 Dynamic; 4 Float has no cast spelling (same as ast_unparse)
                    break;
            }
            return "(cast " + unparse_node(flat, pool, v.child(0), indent + 1) + " : " +
                   std::string(tname) + ")";
        }
        case NodeTag::MacroDef: {
            std::string s = "(defmacro (";
            s += pool.resolve(v.sym_id);
            for (std::size_t i = 0; i < v.params.size(); ++i) {
                s += " ";
                s += pool.resolve(v.params[i]);
            }
            s += ")\n" + indent_str(indent + 1);
            if (!v.children.empty())
                s += unparse_node(flat, pool, v.child(0), indent + 1);
            s += ")";
            return s;
        }
        default:
            return "()";
    }
}
} // namespace aura::compiler
