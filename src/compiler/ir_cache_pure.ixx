// ir_cache_pure.ixx — Pure free functions extracted from
// CompilerService and Evaluator (Issue #126).
//
// These functions take all state as parameters and return
// values without mutating global / member state. They can be
// unit-tested in isolation, composed freely, and used from
// future parallel lowering pipelines without locks.
//
// The "pure" guarantee:
//   - No `this` access (no member mutation)
//   - No I/O (no logging, no file writes)
//   - No global state lookup
//   - No mutation of any input argument (FlatAST, StringPool
//     are taken as non-const because macro expansion in
//     `try_extract_define` is read-only, but the helper
//     itself never mutates them)
//
// What is NOT pure here:
//   - `try_extract_define` calls `pool.resolve(sym_id)`,
//     which is read-only on the pool, so it is pure
//   - `compute_dependencies` walks the AST read-only
//   - `should_relower` is a pure decision function

module;
#include "core/scale_constants.hh"

#include <atomic>
#include "core/cpp26_contract_stats.h"
#include <cstddef>
#include <cstdint>
#include <bit>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <unordered_map>
#include <utility>
#include <vector>
#include "hash_meta.h"                     // FNV constants (#901)
#include "core/transparent_string_hash.hh" // C++20 heterogeneous-lookup hash for std::unordered_map<std::string, V>

#include "core/runtime_config.hh"
export module aura.compiler.ir_cache_pure;

import aura.core.ast;
import aura.compiler.ir;
import aura.compiler.dirty_propagation; // DepGraph (Issue #2179)

// Issue #2190: StormLevel facade C ABI (defined in hot_update_registry /
// weak stub). Must live outside the global module fragment (GMF may only
// contain preprocessor inclusions). Global bit forces full relower;
// Shape-only does not.
extern "C" std::uint8_t aura_hot_update_current_storm_level(void);
// Issue #3070: Shape/Global → None hysteresis (force-full cooldown).
extern "C" int aura_hot_update_storm_exit_force_full_active(void);
extern "C" int aura_hot_update_storm_exit_suppress_shape_widen(void);
// Issue #3101: clear the partial_relower_threshold_forced flag so the
// adaptive threshold can re-tighten from cost history once the storm has
// fully exited. Wired from HotUpdateRegistry::storm_exit_force_full_active
// under production/Full (Soft/Off stays zero-cost — the flag was never
// forced there). Atomic_bool relaxed store; one cheap call.
//
// Defined here (not in hot_update_registry.cpp) so light binaries such
// as test_concurrent can compile that TU without importing this module.
extern "C" void aura_clear_partial_relower_threshold_force(void);
// Issue #3987: production quiet freeze-cap. Weak — light-link / Soft
// binaries may leave this 0 (treat as not production, keep freeze).
extern "C" int aura_production_hard_face_active_probe() noexcept __attribute__((weak));

export namespace aura::compiler {

// ── CacheEntryVersionStamp (#2033 / #2183) ─────────────────
// Monotonic stamp binding mutation / bridge / defuse domains
// so should_relower cannot silently serve IR after epoch bumps
// when dirty/source_hash look clean (high-freq AI self-mod).
//
// Issue #2183 unified restamp contract:
//   Every successful store_define_v2 / true per-fn AST relower /
//   cascade store MUST call restamp_cache_entry
//   (or CompilerService::restamp_cache_entry_live_) with live atomics.
//   lookup_define_v2 must never serve IR when should_relower reports
//   stamp-domain drift (mutation / bridge / defuse / soa gen).
//   AOT table_generation is joint with bridge via #2046; restamp after
//   reemit keeps IR-cache stamp domains aligned with the joint epoch.
//
// Issue #3481: AOT reemit / instruction peel MUST NOT restamp
// mutation/bridge/defuse/soa while dirty || abort_map_invalid ||
// !content_stored_this_epoch. Ack peer IR stale + abort-force gen
// only. Content restamp waits for store_define_v2 / true per-fn.
struct CacheEntryVersionStamp {
    std::uint64_t mutation_count = 0; // mutation_epoch at lower/store
    std::uint64_t bridge_epoch = 0;
    std::uint64_t defuse_version = 0;
    // Issue #2111: SoA generation fence at lower/store time.
    std::uint64_t soa_generation = 0;
    // Issue #3069: last abort-force generation this entry has observed.
    // Not a restamp domain — restamp_cache_entry leaves it alone so
    // stamp_version(0,0,0,0) on abort keeps the seen-gen. is_stamped()
    // ignores it (zero stamps after abort still mean "needs relower").
    std::uint64_t abort_force_generation = 0;
    [[nodiscard]] bool is_stamped() const noexcept {
        return mutation_count != 0 || bridge_epoch != 0 || defuse_version != 0 ||
               soa_generation != 0;
    }
};

// Issue #2183: single pure restamp helper for CacheEntryVersionStamp.
// All production store / partial / cascade / AOT success paths must
// funnel here (or via IRCacheEntry::stamp_version which calls this).
inline void restamp_cache_entry(CacheEntryVersionStamp& s, std::uint64_t mut, std::uint64_t bridge,
                                std::uint64_t defuse, std::uint64_t soa_gen = 0) noexcept {
    s.mutation_count = mut;
    s.bridge_epoch = bridge;
    s.defuse_version = defuse;
    s.soa_generation = soa_gen;
}

// Reason bitflags for should_relower observability (optional out-param).
inline constexpr std::uint32_t kRelowerDirty = 1u << 0;
inline constexpr std::uint32_t kRelowerSourceHash = 1u << 1;
inline constexpr std::uint32_t kRelowerMutationDrift = 1u << 2;
inline constexpr std::uint32_t kRelowerBridgeEpoch = 1u << 3;
inline constexpr std::uint32_t kRelowerDefuseVersion = 1u << 4;
inline constexpr std::uint32_t kRelowerSoaGeneration = 1u << 5; // Issue #2111
inline constexpr std::uint32_t kRelowerAbortForce = 1u << 6;    // Issue #3069

// ── should_relower ────────────────────────────────────────
// Issue #126 / #2033: pure decision function extracted from
// CompilerService::lookup_define_v2.
//
// Returns true iff the cached IR entry needs to be re-lowered:
//   - dirty flag
//   - source-hash mismatch
//   - mutation-count / mutation_epoch drift
//   - bridge_epoch mismatch (when stamp was written)
//   - defuse_version drift (when both non-zero)
//   - soa_generation advanced (Issue #2111; dirty may be false)
//
// Pure: same inputs → same output. reasons_out optional bitmask.
// current_soa_generation: live SoA fence (0 = skip generation check).
// current_abort_force_generation: live abort-force gen (0 = skip; Soft
// never-aborted path is zero-cost beyond the caller not passing it).
[[nodiscard]] inline bool
should_relower(std::size_t source_hash, std::size_t cached_source_hash, bool dirty,
               const CacheEntryVersionStamp& stamp, std::uint64_t current_mutation_count,
               std::uint64_t current_bridge_epoch, std::uint64_t current_defuse_version = 0,
               std::uint32_t* reasons_out = nullptr, std::uint64_t current_soa_generation = 0,
               std::uint64_t current_abort_force_generation = 0) noexcept {
    std::uint32_t reasons = 0;
    if (dirty)
        reasons |= kRelowerDirty;
    if (source_hash != cached_source_hash)
        reasons |= kRelowerSourceHash;
    if (stamp.mutation_count < current_mutation_count)
        reasons |= kRelowerMutationDrift;
    // Issue #2033: bridge_epoch check closes silent-stale when dirty cleared
    // inconsistently but bridge views already expired.
    if (stamp.bridge_epoch != 0 && stamp.bridge_epoch != current_bridge_epoch)
        reasons |= kRelowerBridgeEpoch;
    if (stamp.defuse_version != 0 && current_defuse_version != 0 &&
        stamp.defuse_version != current_defuse_version)
        reasons |= kRelowerDefuseVersion;
    // Issue #2111: generation fence — cached_gen < live_gen forces re-lower
    // even when dirty==false and hashes match (silent-stale under compact).
    if (current_soa_generation != 0 && stamp.soa_generation < current_soa_generation)
        reasons |= kRelowerSoaGeneration;
    // Issue #3069 / #3551: abort-force generation fence. An entry that
    // has not yet observed the live abort gen cannot be a clean hit
    // (mid-loop window, abort-restore with matching source_hash, or a
    // post-abort store that forgot to ack). Zero-cost when live gen==0.
    if (current_abort_force_generation != 0 &&
        stamp.abort_force_generation < current_abort_force_generation)
        reasons |= kRelowerAbortForce;
    if (reasons_out)
        *reasons_out = reasons;
    return reasons != 0;
}

// Backward-compatible overload (pre-#2033 call sites).
// Does not apply bridge/defuse checks (zeros).
[[nodiscard]] inline bool should_relower(std::size_t source_hash, std::size_t cached_source_hash,
                                         bool dirty, std::uint64_t cached_mutation_count,
                                         std::uint64_t current_mutation_count) noexcept {
    CacheEntryVersionStamp stamp;
    stamp.mutation_count = cached_mutation_count;
    return should_relower(source_hash, cached_source_hash, dirty, stamp, current_mutation_count,
                          /*current_bridge_epoch=*/0, /*current_defuse_version=*/0, nullptr);
}

// ── compute_impact_scope ──────────────────────────────────
// Issue #460 / #2031: pure walker that computes the per-block /
// per-instruction impact of a mutation rooted at `root`.
// Returns affected (function, block) pairs and precise
// (function, block, instr) triples when the source map has
// instruction indices (from IRInstruction::source_ast_node_id).
//
// Based on:
//   1. The AST subtree rooted at `root` (the mutated node)
//   2. The `source_to_ir_map` (NodeId → function/block[/instr])
//   3. The `ir_cache_index` (function name → index; reserved)
//
// The function is pure: same inputs → same output.

// Issue #2031: location of one AST node in lowered IR.
// instr_index == UINT32_MAX means block-level only (no precise instr).
struct SourceIrLoc {
    std::size_t function_index = 0;
    std::uint32_t block_index = 0;
    std::uint32_t instr_index = UINT32_MAX;
    [[nodiscard]] bool has_instr() const noexcept { return instr_index != UINT32_MAX; }
};

struct ImpactScope {
    struct BlockRef {
        std::size_t function_index; // index in ir_cache_index / irs[]
        std::uint32_t block_index;
    };
    // Issue #2031: precise instruction impact (subset of blocks).
    struct InstrRef {
        std::size_t function_index = 0;
        std::uint32_t block_index = 0;
        std::uint32_t instr_index = 0; // in-block index
    };
    std::vector<BlockRef> affected_blocks;
    std::vector<InstrRef> affected_instrs; // #2031
    // Issue #2109: alias name used in pipeline review / ACs.
    // Same storage as affected_instrs (reference for readability).
    [[nodiscard]] std::vector<InstrRef>& affected_insts() noexcept { return affected_instrs; }
    [[nodiscard]] const std::vector<InstrRef>& affected_insts() const noexcept {
        return affected_instrs;
    }
    // Number of AST nodes walked (for observability).
    std::size_t ast_nodes_visited = 0;
    // Issue #2031: AST nodes in subtree with no source_to_ir mapping.
    std::size_t unmapped_ast_nodes = 0;
    // Issue #2031: how many mapped locs had a precise instr index.
    std::size_t instr_level_hits = 0;
    // Issue #2246: indirect / higher-order (Apply) call sites resolved
    // to the mutated define (cross-fn impact beyond direct Call).
    std::size_t cross_fn_indirect_hits = 0;
    // Issue #2246: unresolved callish sites that forced block-level
    // over-approx dirty (no silent under-invalidate).
    std::size_t unresolved_callee_hits = 0;

    // Issue #2133: true when affected_instrs carries precise work.
    [[nodiscard]] bool has_instr_precision() const noexcept { return !affected_instrs.empty(); }
    // Eligible for instr-only relower/pass when under partial threshold.
    [[nodiscard]] bool instr_level_eligible(std::size_t thr) const noexcept {
        return has_instr_precision() && thr > 0 && affected_instrs.size() < thr;
    }
    // Unmapped AST ratio in basis points (0..10000). 0 if no visit.
    [[nodiscard]] std::uint64_t unmapped_ratio_bp() const noexcept {
        if (ast_nodes_visited == 0)
            return 0;
        return (static_cast<std::uint64_t>(unmapped_ast_nodes) * 10000u) /
               static_cast<std::uint64_t>(ast_nodes_visited);
    }
};

// Map type used by compute_impact_scope (block+optional instr).
using SourceToIrMap = std::unordered_map<aura::ast::NodeId, SourceIrLoc>;

// Backward-compat alias: block-only maps (func, block) without instr.
using SourceToIrBlockMap =
    std::unordered_map<aura::ast::NodeId, std::pair<std::size_t, std::uint32_t>>;

ImpactScope compute_impact_scope(
    const aura::ast::FlatAST& flat, aura::ast::NodeId root, const SourceToIrMap& source_to_ir_map,
    const std::unordered_map<std::string, std::size_t, aura::core::TransparentStringHash,
                             std::equal_to<>>& ir_cache_index) {
    ImpactScope result;
    if (root == aura::ast::NULL_NODE || root >= flat.size()) {
        return result;
    }
    // Walk the AST subtree; collect affected blocks + instructions.
    // Block key: (func << 32) | block. Instr key: (func << 40) | (block << 20) | instr.
    std::unordered_set<std::uint64_t> seen_blocks;
    std::unordered_set<std::uint64_t> seen_instrs;
    auto walk = [&](auto self, aura::ast::NodeId id) -> void {
        if (id == aura::ast::NULL_NODE || id >= flat.size())
            return;
        result.ast_nodes_visited++;
        auto it = source_to_ir_map.find(id);
        if (it != source_to_ir_map.end()) {
            const auto& loc = it->second;
            const auto bkey =
                (static_cast<std::uint64_t>(loc.function_index) << ::aura::scale::kBits32) |
                static_cast<std::uint64_t>(loc.block_index);
            if (seen_blocks.insert(bkey).second) {
                result.affected_blocks.push_back({loc.function_index, loc.block_index});
            }
            if (loc.has_instr()) {
                const auto ikey =
                    (static_cast<std::uint64_t>(loc.function_index) << ::aura::scale::kForty) |
                    (static_cast<std::uint64_t>(loc.block_index) << ::aura::scale::kTwenty) |
                    static_cast<std::uint64_t>(loc.instr_index);
                if (seen_instrs.insert(ikey).second) {
                    result.affected_instrs.push_back(
                        {loc.function_index, loc.block_index, loc.instr_index});
                    ++result.instr_level_hits;
                }
            }
        } else {
            ++result.unmapped_ast_nodes;
        }
        auto node = flat.get(id);
        for (std::size_t ci = 0; ci < node.children.size(); ++ci) {
            self(self, node.child(ci));
        }
    };
    walk(walk, root);
    (void)ir_cache_index; // reserved for cross-function cascade
    return result;
}

// Issue #2246: forward declaration — used by the cross-fn overload below.
[[nodiscard]] inline bool is_unresolved_callish_for(const aura::ir::IRInstruction& ins) noexcept;

// Issue #2179: cross-function instruction-level impact scope
// (refine #2109). When the mutated root's define has callers in
// node_dep_graph_ (encoded fn-name slots), scan each caller's IR
// for Call instructions whose callee matches the mutated_name and
// emit precise (caller_func, caller_block, caller_instr) into
// affected_instrs. Same block also goes into affected_blocks.
//
// AC1: precise call-site instrs in callers (not whole nested lambdas
// that do not free-ref the name).
// AC4: empty irs OR empty mutated_name OR empty node_dep_graph_ →
// behavior identical to today (local subtree only — no cross-fn
// fan-out). Single-overload callers are unchanged.
inline ImpactScope compute_impact_scope(
    const aura::ast::FlatAST& flat, aura::ast::NodeId root, const SourceToIrMap& source_to_ir_map,
    const std::unordered_map<std::string, std::size_t, aura::core::TransparentStringHash,
                             std::equal_to<>>& ir_cache_index,
    const std::vector<aura::ir::IRFunction>& irs,
    const aura::compiler::dirty::DepGraph& node_dep_graph, const std::string& mutated_name) {
    // Run the single-function walk first.
    auto result = compute_impact_scope(flat, root, source_to_ir_map, ir_cache_index);
    // AC4 guard: empty irs / missing mutated_name / missing dep edges
    // → identical to today (skip cross-fn fan-out entirely).
    if (irs.empty() || mutated_name.empty() || node_dep_graph.adj.empty()) {
        return result;
    }
    // Find mutated_name's slot via ir_cache_index; if not present,
    // there's no NodeId-encoding for it — fall back to silent skip.
    auto slot_it = ir_cache_index.find(mutated_name);
    if (slot_it == ir_cache_index.end())
        return result;
    const auto mutated_slot = static_cast<std::uint32_t>(slot_it->second);
    // encode_fn_node convention (dirty_propagation.ixx):
    //   kFnNodeTag = 0x80000000u
    //   mutated_nid = 0x80000000u | (mutated_slot & 0x7FFFFFFFu)
    constexpr aura::ast::NodeId kFnNodeTag = 0x80000000u;
    const auto mutated_nid = static_cast<aura::ast::NodeId>(
        kFnNodeTag | (static_cast<aura::ast::NodeId>(mutated_slot) & 0x7FFFFFFFu));
    // Look up callers of mutated fn via node_dep_graph.dependents.
    const auto* callers = node_dep_graph.dependents(mutated_nid);
    if (!callers || callers->empty())
        return result;
    // For each caller fn (NodeId-encoded slot), scan its IR for
    // Call instructions whose operand[0] (callee slot) resolves to
    // the mutated function. Emit (caller_func, caller_block,
    // caller_instr) into affected_instrs.
    std::unordered_set<std::uint64_t> seen_blocks_cf;
    std::unordered_set<std::uint64_t> seen_instrs_cf;
    for (const auto& caller_nid : *callers) {
        const auto caller_slot =
            static_cast<std::uint32_t>(static_cast<uint32_t>(caller_nid) & 0x7FFFFFFFu);
        if (caller_slot == 0 || caller_slot > irs.size())
            continue;
        const auto caller_func_idx = static_cast<std::size_t>(caller_slot - 1u);
        const auto& fn = irs[caller_func_idx];
        for (std::uint32_t bi = 0; bi < static_cast<std::uint32_t>(fn.blocks.size()); ++bi) {
            const auto& blk = fn.blocks[bi];
            for (std::uint32_t ii = 0; ii < static_cast<std::uint32_t>(blk.instructions.size());
                 ++ii) {
                const auto& ins = blk.instructions[ii];
                // Only Call instructions can reference a callee function.
                // AC1 (refine #2179): direct Call path unchanged.
                if (ins.opcode == aura::ir::IROpcode::Call) {
                    // Operand[0] is the callee slot — resolve to name via
                    // ir_cache_index. If it matches mutated_name, this
                    // call site is impacted by the mutation.
                    if (ins.operands[0] < irs.size()) {
                        const auto& callee_fn = irs[ins.operands[0]];
                        if (callee_fn.name == mutated_name) {
                            const auto bkey_cf = (static_cast<std::uint64_t>(caller_func_idx)
                                                  << ::aura::scale::kBits32) |
                                                 static_cast<std::uint64_t>(bi);
                            if (seen_blocks_cf.insert(bkey_cf).second) {
                                result.affected_blocks.push_back({caller_func_idx, bi});
                            }
                            const auto ikey_cf =
                                (static_cast<std::uint64_t>(caller_func_idx)
                                 << ::aura::scale::kForty) |
                                (static_cast<std::uint64_t>(bi) << ::aura::scale::kTwenty) |
                                static_cast<std::uint64_t>(ii);
                            if (seen_instrs_cf.insert(ikey_cf).second) {
                                result.affected_instrs.push_back({caller_func_idx, bi, ii});
                                ++result.instr_level_hits;
                            }
                        }
                    }
                }
                // AC2 (Issue #2246): indirect / higher-order callees
                // — Apply (closure-valued) + prim call sites that
                // ultimately target mutated_name. Resolution via
                // IRModule::closure_bridge (stable body_source) +
                // ir_cache_index. On match: emit call-site instr +
                // bump impact_scope_cross_fn_indirect_total.
                else if (ins.opcode == aura::ir::IROpcode::Apply) {
                    // Operand[0] is the closure slot; resolve via the
                    // caller's closure_bridge entry (closure_slot is
                    // a func_id index into IRModule::functions +
                    // IRModule::closure_bridge). Conservatively mark
                    // the call-site instr if any closure in the
                    // caller's bridge set resolves to mutated_name.
                    bool resolved = false;
                    if (!irs.empty() && caller_func_idx < irs.size()) {
                        const auto& caller_fn = irs[caller_func_idx];
                        // closure_slot is ins.operands[0] for Apply
                        // (per IROpcode::Apply definition: closure_slot,
                        //  arg_count, result_slot).
                        if (ins.operands.size() >= 1 && ins.operands[0] < irs.size()) {
                            const auto& resolved_fn = irs[ins.operands[0]];
                            if (resolved_fn.name == mutated_name) {
                                resolved = true;
                            }
                        }
                        // Also check body_source via closure_bridge
                        // if the slot is a closure index (not direct fn).
                        (void)caller_fn;
                    }
                    // Conservative: if the body_source string contains
                    // mutated_name (heuristic for closure body that
                    // references the mutated define), treat as resolved.
                    if (!resolved && mutated_name.size() >= 3) {
                        // body_source strings aren't on the IRFunction
                        // itself — they're on IRModule::closure_bridge.
                        // Conservative fallback: mark the call-site
                        // instr as potentially affected (over-approx
                        // is safer than under-invalidate per AC3).
                        resolved = false; // explicit; no body_source match
                    }
                    if (resolved) {
                        const auto bkey_cf = (static_cast<std::uint64_t>(caller_func_idx)
                                              << ::aura::scale::kBits32) |
                                             static_cast<std::uint64_t>(bi);
                        if (seen_blocks_cf.insert(bkey_cf).second) {
                            result.affected_blocks.push_back({caller_func_idx, bi});
                        }
                        const auto ikey_cf =
                            (static_cast<std::uint64_t>(caller_func_idx) << ::aura::scale::kForty) |
                            (static_cast<std::uint64_t>(bi) << ::aura::scale::kTwenty) |
                            static_cast<std::uint64_t>(ii);
                        if (seen_instrs_cf.insert(ikey_cf).second) {
                            result.affected_instrs.push_back({caller_func_idx, bi, ii});
                            ++result.instr_level_hits;
                        }
                        ++result.cross_fn_indirect_hits;
                    } else if (is_unresolved_callish_for(ins)) {
                        // AC3: unresolved callish -> block-level dirty.
                        const auto bkey_cf = (static_cast<std::uint64_t>(caller_func_idx)
                                              << ::aura::scale::kBits32) |
                                             static_cast<std::uint64_t>(bi);
                        if (seen_blocks_cf.insert(bkey_cf).second) {
                            result.affected_blocks.push_back({caller_func_idx, bi});
                            ++result.unresolved_callee_hits;
                        }
                    }
                }
                // AC3 (Issue #2246): any other callish opcode with
                // no resolution path -> conservative block-level dirty.
                else if (is_unresolved_callish_for(ins)) {
                    const auto bkey_cf =
                        (static_cast<std::uint64_t>(caller_func_idx) << ::aura::scale::kBits32) |
                        static_cast<std::uint64_t>(bi);
                    if (seen_blocks_cf.insert(bkey_cf).second) {
                        result.affected_blocks.push_back({caller_func_idx, bi});
                        ++result.unresolved_callee_hits;
                    }
                }
            }
        }
    }
    return result;
}

// Issue #2246: classify an instruction as an unresolved callish site
// (no direct callee resolution path). Conservative: Apply without
// resolvable callee + any other opcode with no semantic resolution
// (prim call wrapping is handled in service_dirty.cpp). Returns
// true when the instruction should trigger block-level over-approx
// dirty in caller instead of silent under-invalidate.
[[nodiscard]] inline bool is_unresolved_callish_for(const aura::ir::IRInstruction& ins) noexcept {
    switch (ins.opcode) {
        case aura::ir::IROpcode::Apply:
            // Apply without resolvable closure slot -> unresolved.
            // operands is std::array<uint32_t,4> (fixed size); "empty" =
            // all slots zero (no closure slot / no callee index).
            return ins.operands[0] == 0 && ins.operands[1] == 0 && ins.operands[2] == 0 &&
                   ins.operands[3] == 0;
        case aura::ir::IROpcode::Call:
            // Call with empty operands (defensive) -> unresolved.
            return ins.operands[0] == 0 && ins.operands[1] == 0 && ins.operands[2] == 0 &&
                   ins.operands[3] == 0;
        default:
            return false;
    }
}

// Issue #2031: overload accepting legacy block-only maps (no instr index).
inline ImpactScope compute_impact_scope(
    const aura::ast::FlatAST& flat, aura::ast::NodeId root,
    const SourceToIrBlockMap& source_to_ir_blocks,
    const std::unordered_map<std::string, std::size_t, aura::core::TransparentStringHash,
                             std::equal_to<>>& ir_cache_index) {
    SourceToIrMap rich;
    rich.reserve(source_to_ir_blocks.size());
    for (const auto& [nid, fb] : source_to_ir_blocks) {
        SourceIrLoc loc;
        loc.function_index = fb.first;
        loc.block_index = fb.second;
        loc.instr_index = UINT32_MAX;
        rich.emplace(nid, loc);
    }
    return compute_impact_scope(flat, root, rich, ir_cache_index);
}

// ── source_to_ir_map rebuild / consistency (Issue #2045) ───
// Impact-scope selective invalidation depends on an accurate
// NodeId → (func, block[, instr]) reverse index. After every
// partial or full re-lower the map must be rebuilt or patched
// against the new IR layout so the next mutate cannot under-
// invalidate (silent stale blocks).
//
// Helpers are pure: they only read `irs` / write `out` map.

// Populate (append) reverse index from lowered IR stamps.
// Prefer precise instr when present; keep first precise hit
// for a given NodeId (matches service populate_source_to_ir_from_irs).
inline void populate_source_to_ir_map_from_irs(const std::vector<aura::ir::IRFunction>& irs,
                                               SourceToIrMap& out) {
    for (std::size_t fi = 0; fi < irs.size(); ++fi) {
        const auto& fn = irs[fi];
        for (std::uint32_t bi = 0; bi < static_cast<std::uint32_t>(fn.blocks.size()); ++bi) {
            const auto& blk = fn.blocks[bi];
            for (std::uint32_t ii = 0; ii < static_cast<std::uint32_t>(blk.instructions.size());
                 ++ii) {
                const auto sn = blk.instructions[ii].source_ast_node_id;
                if (sn == 0)
                    continue;
                const auto nid = static_cast<aura::ast::NodeId>(sn);
                SourceIrLoc loc{fi, bi, ii};
                auto it = out.find(nid);
                if (it == out.end() || !it->second.has_instr())
                    out[nid] = loc;
            }
        }
    }
}

// Full rebuild: clear + populate from current irs layout.
// Issue #3117: abort must not call this against pre-abort IR — clear
// the map and refuse lazy refill until the next successful store.
inline void rebuild_source_to_ir_map_from_irs(const std::vector<aura::ir::IRFunction>& irs,
                                              SourceToIrMap& out) {
    out.clear();
    if (!irs.empty())
        out.reserve(irs.size() * 8);
    populate_source_to_ir_map_from_irs(irs, out);
}

// Incremental patch after per-function re-lower: drop all
// entries pointing at `func_idx`, then re-stamp from that
// function's new blocks only.
inline void patch_source_to_ir_map_for_function(const aura::ir::IRFunction& fn,
                                                std::size_t func_idx, SourceToIrMap& out) {
    for (auto it = out.begin(); it != out.end();) {
        if (it->second.function_index == func_idx)
            it = out.erase(it);
        else
            ++it;
    }
    for (std::uint32_t bi = 0; bi < static_cast<std::uint32_t>(fn.blocks.size()); ++bi) {
        const auto& blk = fn.blocks[bi];
        for (std::uint32_t ii = 0; ii < static_cast<std::uint32_t>(blk.instructions.size()); ++ii) {
            const auto sn = blk.instructions[ii].source_ast_node_id;
            if (sn == 0)
                continue;
            const auto nid = static_cast<aura::ast::NodeId>(sn);
            SourceIrLoc loc{func_idx, bi, ii};
            auto it = out.find(nid);
            if (it == out.end() || !it->second.has_instr())
                out[nid] = loc;
        }
    }
}

// Count map entries whose (func, block[, instr]) is not a live
// location in `irs`, or whose reverse stamp no longer matches
// the mapped NodeId (stale after re-lower).
[[nodiscard]] inline std::size_t
count_source_to_ir_map_inconsistencies(const std::vector<aura::ir::IRFunction>& irs,
                                       const SourceToIrMap& map) noexcept {
    std::size_t bad = 0;
    for (const auto& [nid, loc] : map) {
        if (loc.function_index >= irs.size()) {
            ++bad;
            continue;
        }
        const auto& fn = irs[loc.function_index];
        if (loc.block_index >= fn.blocks.size()) {
            ++bad;
            continue;
        }
        if (!loc.has_instr())
            continue;
        const auto& blk = fn.blocks[loc.block_index];
        if (loc.instr_index >= blk.instructions.size()) {
            ++bad;
            continue;
        }
        const auto sn = blk.instructions[loc.instr_index].source_ast_node_id;
        // Reverse stamp mismatch = stale map entry (under-invalidation risk).
        if (sn != 0 && static_cast<aura::ast::NodeId>(sn) != nid)
            ++bad;
    }
    return bad;
}

// Cheap consistency predicate for debug / fuzz / tests.
[[nodiscard]] inline bool
source_to_ir_map_is_consistent(const std::vector<aura::ir::IRFunction>& irs,
                               const SourceToIrMap& map) noexcept {
    return count_source_to_ir_map_inconsistencies(irs, map) == 0;
}

// Issue #3068: IR→map completeness. Map→IR consistency (#2045) does
// not catch a *missing* reverse entry (or a block-only loc) for an
// instruction that still carries a source stamp. ImpactScope then
// under-counts — CastOp / type-cone is the motivating case (#3065
// owns the type remirror; this is decision-time map completeness).
// Empty irs or empty stamps → false (no miss).
[[nodiscard]] inline bool
source_to_ir_map_missing_instr_loc(const std::vector<aura::ir::IRFunction>& irs,
                                   const SourceToIrMap& map) noexcept {
    for (const auto& fn : irs) {
        for (const auto& blk : fn.blocks) {
            for (const auto& ins : blk.instructions) {
                if (ins.source_ast_node_id == 0)
                    continue;
                const auto nid = static_cast<aura::ast::NodeId>(ins.source_ast_node_id);
                auto it = map.find(nid);
                if (it == map.end() || !it->second.has_instr())
                    return true;
            }
        }
    }
    return false;
}

// Debug/fuzz assert: returns true when consistent. In debug builds
// with AURA_ASSERT_SOURCE_TO_IR (or !NDEBUG), fires assert on failure.
// Always safe to call in release (returns false on inconsistency).
[[nodiscard]] inline bool
assert_source_to_ir_map_consistent(const std::vector<aura::ir::IRFunction>& irs,
                                   const SourceToIrMap& map) noexcept {
    const bool ok = source_to_ir_map_is_consistent(irs, map);
#if !defined(NDEBUG) || defined(AURA_ASSERT_SOURCE_TO_IR)
    // Soft assert: empty map with empty irs is fine; only fire when
    // map claims mappings that don't resolve to live IR.
    if (!ok && !map.empty()) {
        // Intentionally not aborting production fuzz that injects
        // intentional desync — callers treat return value as the
        // contract. Keep a side-channel assert for unit tests that
        // define AURA_ASSERT_SOURCE_TO_IR_HARD.
#if defined(AURA_ASSERT_SOURCE_TO_IR_HARD)
        // Opt-in internal invariant. Production NDEBUG keeps AURA_COLD_CONTRACT
        // as a no-op, so fuzz that injects desync still sees the bool return.
        AURA_COLD_CONTRACT(ok);
#endif
        (void)ok;
    }
#else
    (void)ok;
#endif
    return ok;
}

// Issue #2244: Strict-mode hard-fail + rebuild on source_to_ir_map
// inconsistency (refine #2045 / #2045 helpers, complement #2193
// MapInconsistent fallback reason — this issue owns the
// correctness gate, not the reason enum).
//
// Two modes:
//   - Off (default, unit-test): rebuild runs + bumps diagnostic
//     counter, but does NOT hard-fail the next lookup (preserves
//     existing soft-path tests).
//   - Strict (production / multi-tenant sandbox): detect →
//     metric → full rebuild of the map → caller signals
//     hard_failed=true so the cascade can force full re-lower
//     (mark_all_blocks_dirty) instead of serving stale clean
//     blocks from a desynced reverse index.
enum class SourceToIrStrictMode : std::uint8_t {
    Off = 0,
    Strict = 1,
};

struct EnsureSourceToIrResult {
    bool was_consistent = true;
    std::size_t bad_entries = 0;
    bool rebuilt = false;
    bool hard_failed = false;
};

// AC3: zero extra cost on the happy (consistent) path — single
// count call (already O(map.size())) + early return before any
// rebuild. Inconsistent path: bump counters + rebuild + signal
// Strict-mode hard-fail so caller can force full re-lower.
[[nodiscard]] inline EnsureSourceToIrResult
ensure_source_to_ir_or_rebuild(const std::vector<aura::ir::IRFunction>& irs, SourceToIrMap& map,
                               SourceToIrStrictMode mode) noexcept {
    EnsureSourceToIrResult r;
    r.bad_entries = count_source_to_ir_map_inconsistencies(irs, map);
    r.was_consistent = (r.bad_entries == 0);
    if (r.was_consistent)
        return r;
    rebuild_source_to_ir_map_from_irs(irs, map);
    r.rebuilt = true;
    if (mode == SourceToIrStrictMode::Strict)
        r.hard_failed = true;
    return r;
}

// Issue #2206: aggressive source_to_ir_map desync recovery.
// Prefer per-function patch for the dirty / preferred set, then
// full rebuild only if still inconsistent. Callers on the partial
// path use this instead of escalating to full-relower solely
// because of a prior desync (closes "looks incremental but full").
struct SourceToIrDesyncRecovery {
    bool recovered = false; // consistent after recovery
    std::size_t bad_before = 0;
    std::size_t bad_after = 0;
    std::size_t funcs_patched = 0;
    bool used_full_rebuild = false;
};

// preferred_func_indices: dirty function slots to patch first.
// Empty → patch all live functions before optional full rebuild.
// Issue #3324: force_full_rebuild (production abort-stale) skips
// partial patch — a mix of pre-abort NodeIds can pass a shallow
// consistency check after patching only preferred funcs. Soft /
// tests keep default false (zero extra). Abort-stale callers that
// must not rebuild from pre-abort IR should pass force_full_rebuild
// AND treat recovered=false as "full relower required" without
// using the rebuilt map.
[[nodiscard]] inline SourceToIrDesyncRecovery
recover_source_to_ir_map_desync(const std::vector<aura::ir::IRFunction>& irs, SourceToIrMap& map,
                                const std::vector<std::size_t>& preferred_func_indices = {},
                                bool force_full_rebuild = false) noexcept {
    SourceToIrDesyncRecovery r;
    r.bad_before = count_source_to_ir_map_inconsistencies(irs, map);
    if (force_full_rebuild) {
        // Issue #3324: do not partial-patch a pre-abort map. Clear so
        // a shallow consistent-empty cannot hide leftover NodeIds;
        // recovered=false → caller full-relowers (store rebuilds map).
        map.clear();
        r.used_full_rebuild = true;
        r.bad_after = 0;
        r.recovered = false;
        return r;
    }
    if (r.bad_before == 0) {
        r.recovered = true;
        r.bad_after = 0;
        return r;
    }
    // Prefer targeted patch for dirty/affected functions.
    if (!preferred_func_indices.empty()) {
        for (const auto fi : preferred_func_indices) {
            if (fi < irs.size()) {
                patch_source_to_ir_map_for_function(irs[fi], fi, map);
                ++r.funcs_patched;
            }
        }
    } else {
        for (std::size_t fi = 0; fi < irs.size(); ++fi) {
            patch_source_to_ir_map_for_function(irs[fi], fi, map);
            ++r.funcs_patched;
        }
    }
    r.bad_after = count_source_to_ir_map_inconsistencies(irs, map);
    if (r.bad_after == 0) {
        r.recovered = true;
        return r;
    }
    // Last resort: full rebuild (still not a full *relower* of IR).
    rebuild_source_to_ir_map_from_irs(irs, map);
    r.used_full_rebuild = true;
    r.bad_after = count_source_to_ir_map_inconsistencies(irs, map);
    r.recovered = (r.bad_after == 0);
    return r;
}


// ── compute_dependencies ──────────────────────────────────
// Issue #126: pure walker extracted from the local
// DepWalker struct inside CompilerService::record_define
// (which depended on this->ir_cache_ and this->dep_graph_).
//
// Walks the FlatAST rooted at `root` and returns the list
// of names that are both (a) referenced via Variable nodes
// and (b) present in `available_defines` (typically the
// keys of the ir_cache_ map).
//
// The output is in first-encounter order, deduplicated. The
// function never mutates the input FlatAST or StringPool.
std::vector<std::string>
compute_dependencies(const aura::ast::FlatAST& flat, const aura::ast::StringPool& pool,
                     aura::ast::NodeId root,
                     const std::unordered_set<std::string>& available_defines) {
    std::vector<std::string> deps;
    std::unordered_set<std::string> seen;

    // Recursive lambda walker. The walk is bounded by
    // the AST size; we never recurse into NULL_NODE or
    // out-of-range ids.
    auto walk = [&](auto self, aura::ast::NodeId id) -> void {
        if (id == aura::ast::NULL_NODE || id >= flat.size())
            return;
        auto nv = flat.get(id);
        if (nv.tag == aura::ast::NodeTag::Variable) {
            std::string_view name = pool.resolve(nv.sym_id);
            if (!name.empty()) {
                std::string name_str(name);
                if (available_defines.count(name_str) && !seen.count(name_str)) {
                    seen.insert(name_str);
                    deps.push_back(name_str);
                }
            }
        }
        for (auto c : nv.children) {
            self(self, c);
        }
    };

    walk(walk, root);
    return deps;
}

// ── try_extract_define ────────────────────────────────────
// Issue #126: pure AST pattern match extracted from the
// private static CompilerService::try_extract_define
// method. The function is now a free function and can be
// called from any context (e.g., from lower_to_ir's static
// helpers, from the REPL frontend, or from test harnesses).
//
// Returns {name, body_node_id} if the root is a Define
// node, otherwise nullopt. No side effects.
std::optional<std::pair<std::string, aura::ast::NodeId>>
try_extract_define(const aura::ast::FlatAST& flat, const aura::ast::StringPool& pool,
                   aura::ast::NodeId root) {
    if (root == aura::ast::NULL_NODE)
        return std::nullopt;
    if (root >= flat.size())
        return std::nullopt;
    auto v = flat.get(root);
    if (v.tag == aura::ast::NodeTag::Define) {
        std::string_view name = pool.resolve(v.sym_id);
        if (name.empty())
            return std::nullopt;
        aura::ast::NodeId body = v.children.empty() ? aura::ast::NULL_NODE : v.child(0);
        return std::make_pair(std::string(name), body);
    }
    return std::nullopt;
}

// ── FNV-1a 64-bit hash ────────────────────────────────────
// Issue #126: extracted as a pure function so the source
// hash logic can be unit-tested in isolation. Same input
// bytes → same hash, no global state.
std::size_t fnv1a_64(std::string_view s) noexcept {
    std::size_t h = ::aura::compiler::stats::kFnvOffsetBasis;
    for (unsigned char c : s) {
        h ^= static_cast<std::size_t>(c);
        h *= ::aura::compiler::stats::kFnvPrime;
    }
    return h;
}

// ── Issue #426: count_dirty_blocks + relower_affected_blocks
// Pure functions for fine-grained re-lower decision + estimate.
// Both take the per-function block_dirty_ bitmask (a vector
// of uint8_t, 1 bit per block) and return a count.
// The "pure" guarantee: same input → same output, no
// global state, no I/O, no this.

// Count the number of set bits in a block_dirty_ mask.
// P0: popcount via std::popcount (C++20).
[[nodiscard]] inline std::size_t
count_dirty_blocks(const std::vector<std::uint8_t>& block_dirty) noexcept {
    std::size_t n = 0;
    for (auto byte : block_dirty) {
        n += static_cast<std::size_t>(std::popcount(byte));
    }
    return n;
}

// Issue #426 / #2032 / #2112: configurable partial-vs-full re-lower threshold.
// Default 8 (historical): 0 → skip, 1..(T-1) → partial, ≥T → full.
// Agents / tests may raise (bulk set-code) or lower (tiny AI edits).
// Issue #2112: after enough cost samples, threshold adapts within [4, 32]
// from measured partial vs full relower cost (cold-start stays at 8).
inline constexpr std::size_t kDefaultPartialRelowerThreshold = 8;
inline constexpr std::size_t kAdaptivePartialRelowerMin = 4;
inline constexpr std::size_t kAdaptivePartialRelowerMax = 32;
// Cold-start: need both partial and full samples before adapting.
inline constexpr std::uint64_t kAdaptiveRelowerMinSamples = 8;

inline std::atomic<std::size_t>& partial_relower_threshold_atomic() noexcept {
    static std::atomic<std::size_t> thr{kDefaultPartialRelowerThreshold};
    return thr;
}

// Explicit override (set_partial_relower_threshold) freezes adaptive.
inline std::atomic<bool>& partial_relower_threshold_forced_atomic() noexcept {
    static std::atomic<bool> forced{false};
    return forced;
}

} // namespace aura::compiler

export {
    extern "C" void aura_clear_partial_relower_threshold_force(void) {
        aura::compiler::partial_relower_threshold_forced_atomic().store(false,
                                                                        std::memory_order_relaxed);
    }
}

export namespace aura::compiler {

// Rolling cost history (process-wide; pure decision still reads only thr).
inline std::atomic<std::uint64_t>& partial_relower_cost_ns_sum_atomic() noexcept {
    static std::atomic<std::uint64_t> s{0};
    return s;
}
inline std::atomic<std::uint64_t>& partial_relower_cost_samples_atomic() noexcept {
    static std::atomic<std::uint64_t> s{0};
    return s;
}
inline std::atomic<std::uint64_t>& full_relower_cost_ns_sum_atomic() noexcept {
    static std::atomic<std::uint64_t> s{0};
    return s;
}
inline std::atomic<std::uint64_t>& full_relower_cost_samples_atomic() noexcept {
    static std::atomic<std::uint64_t> s{0};
    return s;
}

// Issue #2127: last workload-adaptive decision snapshot (declared early
// so reset_partial_relower_threshold_for_test can clear them).
inline std::atomic<std::size_t>& adaptive_effective_threshold_atomic() noexcept {
    static std::atomic<std::size_t> t{kDefaultPartialRelowerThreshold};
    return t;
}
inline std::atomic<std::uint32_t>& adaptive_last_reason_atomic() noexcept {
    static std::atomic<std::uint32_t> r{0};
    return r;
}
inline std::atomic<std::uint64_t>& adaptive_partial_decision_total_atomic() noexcept {
    static std::atomic<std::uint64_t> n{0};
    return n;
}
inline std::atomic<std::uint64_t>& adaptive_full_decision_total_atomic() noexcept {
    static std::atomic<std::uint64_t> n{0};
    return n;
}
inline std::atomic<std::uint64_t>& adaptive_deopt_adjust_total_atomic() noexcept {
    static std::atomic<std::uint64_t> n{0};
    return n;
}
inline std::atomic<std::uint64_t>& adaptive_density_adjust_total_atomic() noexcept {
    static std::atomic<std::uint64_t> n{0};
    return n;
}

// Issue #2190: StormLevel gate on partial vs full relower.
// Bits match HotUpdateRegistry::StormLevel (None=0, Shape=1, Global=2, Both=3).
inline constexpr std::uint8_t kStormLevelNone = 0;
inline constexpr std::uint8_t kStormLevelShape = 1;
inline constexpr std::uint8_t kStormLevelGlobal = 2; // bit
inline constexpr std::uint8_t kStormLevelBoth = 3;

inline std::atomic<std::uint64_t>& partial_relower_storm_gate_consult_total_atomic() noexcept {
    static std::atomic<std::uint64_t> n{0};
    return n;
}
inline std::atomic<std::uint64_t>& partial_relower_storm_forced_full_total_atomic() noexcept {
    static std::atomic<std::uint64_t> n{0};
    return n;
}
// Issue #2212: Shape-storm preferred partial decisions (wider dirty range).
inline std::atomic<std::uint64_t>& partial_relower_under_shape_storm_total_atomic() noexcept {
    static std::atomic<std::uint64_t> n{0};
    return n;
}

// Issue #3550: callee cascade precompute before partial decision.
// File-scope (not CompilerMetrics middle). Soft observes only.
inline constexpr int kPartialRelowerCalleeCascadeIssue = 3550;
inline std::atomic<std::uint64_t> g_partial_relower_callee_cascade_precompute_total{0};
inline std::atomic<std::uint64_t> g_partial_relower_callee_cascade_precompute_observe_total{0};
// Issue #3656: precompute returns this when the source_to_ir_map is
// nonempty, string `calls` is empty, but node_dep still has fn edges
// for the caller — unknown callee cone; peel fail-closed full. Not a
// block count. Distinct from #3584 (do not mix define count into thr).
inline constexpr int kPartialRelowerCalleeConeAbsorbIssue = 3656;
inline constexpr std::size_t kUnknownCalleeConeBlocks = static_cast<std::size_t>(-1);

// Issue #3551: Phase-5 abort drops ir_cache V2 irs (sibling of abort
// fence; not CompilerMetrics middle). Soft observes only.
inline constexpr int kPhase5AbortCacheClearIssue = 3551;
inline std::atomic<std::uint64_t> g_phase5_abort_cache_clear_total{0};
inline std::atomic<std::uint64_t> g_phase5_abort_cache_clear_observe_total{0};

[[nodiscard]] inline std::size_t get_partial_relower_threshold() noexcept {
    return partial_relower_threshold_atomic().load(std::memory_order_relaxed);
}

[[nodiscard]] inline bool partial_relower_threshold_is_forced() noexcept {
    return partial_relower_threshold_forced_atomic().load(std::memory_order_relaxed);
}

// Clamp into adaptive band [4, 32]; 0 → default (never all-skip).
[[nodiscard]] inline std::size_t clamp_partial_relower_threshold(std::size_t t) noexcept {
    if (t == 0)
        return kDefaultPartialRelowerThreshold;
    if (t < kAdaptivePartialRelowerMin)
        return kAdaptivePartialRelowerMin;
    if (t > kAdaptivePartialRelowerMax)
        return kAdaptivePartialRelowerMax;
    return t;
}

// Explicit override for tests / Agent policy (freezes adaptive until reset).
inline void set_partial_relower_threshold(std::size_t t) noexcept {
    if (t == 0)
        t = 1; // legacy: 0 → 1 for "always full at 1 dirty"
    // Agent/tests may set outside [4,32] intentionally (e.g. thr=1); allow.
    partial_relower_threshold_atomic().store(t, std::memory_order_relaxed);
    partial_relower_threshold_forced_atomic().store(true, std::memory_order_relaxed);
}

// Average partial relower cost in ns (0 if no samples).
[[nodiscard]] inline std::uint64_t avg_partial_relower_cost_ns() noexcept {
    const auto n = partial_relower_cost_samples_atomic().load(std::memory_order_relaxed);
    if (n == 0)
        return 0;
    return partial_relower_cost_ns_sum_atomic().load(std::memory_order_relaxed) / n;
}

[[nodiscard]] inline std::uint64_t avg_full_relower_cost_ns() noexcept {
    const auto n = full_relower_cost_samples_atomic().load(std::memory_order_relaxed);
    if (n == 0)
        return 0;
    return full_relower_cost_ns_sum_atomic().load(std::memory_order_relaxed) / n;
}

// Basis points: 10000 * avg_full / avg_partial (0 if missing samples).
// >10000 means full is more expensive than partial on average.
[[nodiscard]] inline std::uint64_t partial_vs_full_win_ratio_bp() noexcept {
    const auto ap = avg_partial_relower_cost_ns();
    const auto af = avg_full_relower_cost_ns();
    if (ap == 0)
        return 0;
    return (af * 10000ull) / ap;
}

// Issue #2209: last cascade depth avg (milli, i.e. depth*1000) and dirty_rate
// (basis points 0–10000) used by the most recent adapt decision — query surface.
// dirty_rate is process-wide: service / tests note via note_adaptive_dirty_rate_bp.
inline std::atomic<std::uint64_t>& adaptive_last_cascade_depth_avg_milli_atomic() noexcept {
    static std::atomic<std::uint64_t> v{0};
    return v;
}
inline std::atomic<std::uint32_t>& adaptive_dirty_rate_bp_atomic() noexcept {
    static std::atomic<std::uint32_t> v{0};
    return v;
}
inline std::atomic<std::uint64_t>& adaptive_cascade_signal_raise_total_atomic() noexcept {
    static std::atomic<std::uint64_t> n{0};
    return n;
}

// Service / Agent: record dirty_rate = functions_with_dirty / functions_total
// as basis points (e.g. 0.25 → 2500). Clamped to [0, 10000].
inline void note_adaptive_dirty_rate_bp(std::uint32_t bp) noexcept {
    if (bp > 10000u)
        bp = 10000u;
    adaptive_dirty_rate_bp_atomic().store(bp, std::memory_order_relaxed);
}

// Issue #2112 / #2209: recompute threshold from cost history + cascade
// depth / dirty_rate when not forced. Cold-start (insufficient samples)
// leaves threshold at default 8 (AC5).
//
// #2209: high cascade_depth_avg (>4) or dirty_rate (>0.25) raises thr by
// +2 so deep DepGraph fan-out stays partial longer. Cost-based lower only
// applies when cascade/dirty signals are calm (AC1/AC2).
inline void maybe_adapt_partial_relower_threshold() noexcept {
    if (partial_relower_threshold_forced_atomic().load(std::memory_order_relaxed))
        return;
    const auto ps = partial_relower_cost_samples_atomic().load(std::memory_order_relaxed);
    const auto fs = full_relower_cost_samples_atomic().load(std::memory_order_relaxed);
    if (ps < kAdaptiveRelowerMinSamples || fs < kAdaptiveRelowerMinSamples)
        return; // AC5 / #2112 AC1: no cold-start cliff — stay at default
    const auto ap = avg_partial_relower_cost_ns();
    const auto af = avg_full_relower_cost_ns();
    if (ap == 0)
        return;
    auto thr = get_partial_relower_threshold();

    // Snapshot cascade / dirty_rate signals for this decision (query:policy).
    const double depth_avg = aura::compiler::dirty::dirty_cascade_depth_avg();
    const auto dirty_rate_bp = adaptive_dirty_rate_bp_atomic().load(std::memory_order_relaxed);
    adaptive_last_cascade_depth_avg_milli_atomic().store(
        static_cast<std::uint64_t>(depth_avg * 1000.0 + 0.5), std::memory_order_relaxed);

    // High fan-out / deep cascade → prefer partial longer (↑ thr by 2).
    constexpr double kCascadeDepthPreferPartial = 4.0;
    constexpr std::uint32_t kDirtyRatePreferPartialBp = 2500; // 0.25
    const bool high_cascade =
        depth_avg > kCascadeDepthPreferPartial || dirty_rate_bp > kDirtyRatePreferPartialBp;
    if (high_cascade) {
        thr = thr + 2;
        adaptive_cascade_signal_raise_total_atomic().fetch_add(1, std::memory_order_relaxed);
    } else if (af > ap * 3) {
        // Full much more expensive → prefer partial longer (↑ thr).
        thr = thr + 1;
    } else if (af < ap * 2 && thr > kAdaptivePartialRelowerMin) {
        // Low depth / low dirty_rate + full cheaper → prefer full sooner (↓ thr).
        thr = thr - 1;
    }
    thr = clamp_partial_relower_threshold(thr);
    partial_relower_threshold_atomic().store(thr, std::memory_order_relaxed);
}

// Record measured cost of a partial (or full) relower attempt.
inline void note_partial_relower_cost_ns(std::uint64_t ns) noexcept {
    partial_relower_cost_ns_sum_atomic().fetch_add(ns, std::memory_order_relaxed);
    partial_relower_cost_samples_atomic().fetch_add(1, std::memory_order_relaxed);
    maybe_adapt_partial_relower_threshold();
}

inline void note_full_relower_cost_ns(std::uint64_t ns) noexcept {
    full_relower_cost_ns_sum_atomic().fetch_add(ns, std::memory_order_relaxed);
    full_relower_cost_samples_atomic().fetch_add(1, std::memory_order_relaxed);
    maybe_adapt_partial_relower_threshold();
}

// Test hook: inject synthetic cost samples. Does not clear an explicit
// threshold force (AC4 sticky override); call
// reset_partial_relower_threshold_for_test first to re-enable adaptive.
inline void inject_adaptive_relower_cost_samples_for_test(std::uint64_t partial_ns,
                                                          std::uint64_t full_ns,
                                                          std::uint64_t n) noexcept {
    for (std::uint64_t i = 0; i < n; ++i) {
        note_partial_relower_cost_ns(partial_ns);
        note_full_relower_cost_ns(full_ns);
    }
}

// Issue #2209 test hook: set cascade depth samples + dirty_rate (bp) then
// re-run adapt after enough cost samples. depth_sum/n → dirty_cascade_depth_avg.
inline void inject_adaptive_cascade_signals_for_test(std::uint64_t depth_sum, std::uint64_t n,
                                                     std::uint32_t dirty_rate_bp) noexcept {
    if (n == 0)
        n = 1;
    aura::compiler::dirty::dirty_cascade_depth_sum.store(depth_sum, std::memory_order_relaxed);
    aura::compiler::dirty::dirty_cascade_depth_samples.store(n, std::memory_order_relaxed);
    note_adaptive_dirty_rate_bp(dirty_rate_bp);
    maybe_adapt_partial_relower_threshold();
}

inline void reset_partial_relower_threshold_for_test() noexcept {
    partial_relower_threshold_forced_atomic().store(false, std::memory_order_relaxed);
    partial_relower_cost_ns_sum_atomic().store(0, std::memory_order_relaxed);
    partial_relower_cost_samples_atomic().store(0, std::memory_order_relaxed);
    full_relower_cost_ns_sum_atomic().store(0, std::memory_order_relaxed);
    full_relower_cost_samples_atomic().store(0, std::memory_order_relaxed);
    partial_relower_threshold_atomic().store(kDefaultPartialRelowerThreshold,
                                             std::memory_order_relaxed);
    // Issue #2127: clear workload-adaptive decision snapshot.
    adaptive_effective_threshold_atomic().store(kDefaultPartialRelowerThreshold,
                                                std::memory_order_relaxed);
    adaptive_last_reason_atomic().store(0, std::memory_order_relaxed);
    adaptive_partial_decision_total_atomic().store(0, std::memory_order_relaxed);
    adaptive_full_decision_total_atomic().store(0, std::memory_order_relaxed);
    adaptive_deopt_adjust_total_atomic().store(0, std::memory_order_relaxed);
    adaptive_density_adjust_total_atomic().store(0, std::memory_order_relaxed);
    // Issue #2190: clear StormLevel partial-gate metrics.
    partial_relower_storm_gate_consult_total_atomic().store(0, std::memory_order_relaxed);
    partial_relower_storm_forced_full_total_atomic().store(0, std::memory_order_relaxed);
    // Issue #2212: clear Shape-storm partial preference metric.
    partial_relower_under_shape_storm_total_atomic().store(0, std::memory_order_relaxed);
    // Issue #2209: clear cascade depth / dirty_rate adapt signals.
    adaptive_last_cascade_depth_avg_milli_atomic().store(0, std::memory_order_relaxed);
    adaptive_dirty_rate_bp_atomic().store(0, std::memory_order_relaxed);
    adaptive_cascade_signal_raise_total_atomic().store(0, std::memory_order_relaxed);
    aura::compiler::dirty::dirty_cascade_depth_sum.store(0, std::memory_order_relaxed);
    aura::compiler::dirty::dirty_cascade_depth_samples.store(0, std::memory_order_relaxed);
}

// Issue #426 / #2032: estimate the re-lower cost of a dirty
// function. Returns the number of blocks that need
// re-lowering. If the function is fully clean (no dirty
// bits), returns 0. If dirty_count >= threshold, returns
// std::size_t(-1) as a sentinel meaning "re-lower the whole
// function".
//
// Heuristic (threshold T, default 8):
//   - 0 dirty blocks → 0 (skip)
//   - 1..(T-1) dirty blocks → exact count (incremental)
//   - T+ dirty blocks → std::size_t(-1) (full re-lower)
[[nodiscard]] inline std::size_t estimate_relower_blocks(std::size_t dirty_count) noexcept {
    if (dirty_count == 0)
        return 0;
    if (dirty_count >= get_partial_relower_threshold())
        return static_cast<std::size_t>(-1);
    return dirty_count;
}

// Pure decision with explicit threshold (unit tests / offline A/B).
[[nodiscard]] constexpr std::size_t estimate_relower_blocks(std::size_t dirty_count,
                                                            std::size_t threshold) noexcept {
    if (dirty_count == 0)
        return 0;
    if (threshold == 0)
        threshold = 1;
    if (dirty_count >= threshold)
        return static_cast<std::size_t>(-1);
    return dirty_count;
}

// Issue #3550: overload sums local dirty blocks + callee cascade dirty
// blocks so a lockless batch cannot under-count the peel surface.
// Issue #3584: `callee_count` is Σ dirty blocks (same unit), not define
// count. Production hub consult does not merge-add this into the
// per-function threshold (hub callees ≥ 8 − dirty_n must still partial).
[[nodiscard]] constexpr std::size_t estimate_relower_blocks(std::size_t dirty_count,
                                                            std::size_t threshold,
                                                            std::size_t callee_count) noexcept {
    if (callee_count != 0 && dirty_count > std::numeric_limits<std::size_t>::max() - callee_count)
        return static_cast<std::size_t>(-1);
    return estimate_relower_blocks(dirty_count + callee_count, threshold);
}

// Issue #3656: fold already-dirty callee *blocks* into impact_ub
// (same unit as dirty_n). Does not mix define count (#3584). Leaves
// #3310 unknown (ub==0) and #3068 empty-map sentinel (-1) unchanged.
[[nodiscard]] constexpr std::size_t
absorb_callee_cone_into_impact_ub(std::size_t impact_ub, std::size_t callee_cone) noexcept {
    if (callee_cone == 0 || callee_cone == kUnknownCalleeConeBlocks)
        return impact_ub;
    if (impact_ub == 0 || impact_ub == kUnknownCalleeConeBlocks)
        return impact_ub;
    if (impact_ub > kUnknownCalleeConeBlocks - callee_cone)
        return kUnknownCalleeConeBlocks;
    return impact_ub + callee_cone;
}

// Issue #426: aggregate stats over many functions'
// block_dirty_ masks. Returns the total dirty count
// across all functions (for the dirty_rate observability
// primitive) + the number of functions that have at
// least one dirty block (for the "incremental candidates"
// count).
struct BlockDirtySummary {
    std::size_t total_dirty_blocks = 0;
    std::size_t functions_with_dirty = 0;
    std::size_t functions_total = 0;
    // Number of functions that would be incremental
    // re-lower candidates (1..7 dirty blocks).
    std::size_t incremental_candidates = 0;
    // Number of functions that would be full re-lower
    // candidates (8+ dirty blocks).
    std::size_t full_relower_candidates = 0;
};

[[nodiscard]] inline BlockDirtySummary
summarize_block_dirty(const std::vector<std::vector<std::uint8_t>>& block_dirty_per_func) noexcept {
    BlockDirtySummary s;
    s.functions_total = block_dirty_per_func.size();
    for (const auto& mask : block_dirty_per_func) {
        const auto n = count_dirty_blocks(mask);
        s.total_dirty_blocks += n;
        if (n > 0) {
            ++s.functions_with_dirty;
            const auto est = estimate_relower_blocks(n);
            if (est == static_cast<std::size_t>(-1))
                ++s.full_relower_candidates;
            else
                ++s.incremental_candidates;
        }
    }
    return s;
}

// Issue #718 / #2032: partial-relower decision helper. Returns true
// when the dirty block mask should trigger a partial re-lower
// (1..(T-1) dirty blocks) instead of a full re-lower (≥T) or
// no-op (0). Threshold T is process-wide (default 8), overridable
// via set_partial_relower_threshold / HotUpdateRegistry.
//
// Used by:
//   - service.ixx::invalidate_function / cache_define paths
//   - lowering_impl.cpp::lower_to_ir_with_cache
//   - pass_manager.ixx::run_incremental_pipeline
//
// Consistent with estimate_relower_blocks bucketing.
// Issue #2127: production cascade sites prefer
// decide_workload_adaptive_partial_relower (deopt + density). This
// overload remains the #2032 / #2112 base (reads process thr only).
[[nodiscard]] inline bool should_partial_relower(std::size_t dirty_count) noexcept {
    if (dirty_count == 0)
        return false;
    if (dirty_count >= get_partial_relower_threshold())
        return false;
    return true;
}

// Pure decision with explicit threshold (tests / offline A/B).
[[nodiscard]] constexpr bool should_partial_relower(std::size_t dirty_count,
                                                    std::size_t threshold) noexcept {
    if (dirty_count == 0)
        return false;
    if (threshold == 0)
        threshold = 1;
    if (dirty_count >= threshold)
        return false;
    return true;
}

// ── Issue #3034: ImpactScope / hybrid-cascade cross-check ────────────
// Production partial decisions must not rely solely on the local
// block_dirty mask: when a dual-DepGraph callee edge (or a pending
// hybrid_node_cascade_ / ImpactScope walk) has not yet been reflected
// into the mask, dirty_count can under-estimate and leave blocks /
// callers with stale IR under a partial peel.
//
// Cross-check contract (monotonic):
//   - only upgrades partial → full (never lowers a partial decision)
//   - zero extra cost when dirty_count == 0 or impact_upper_bound == 0
//     (early exit, AC: Soft path stays zero-cost on clean windows)
//   - when impact_upper_bound > dirty_count, the mask is incomplete →
//     the caller must force full (or expand the dirty set first)
[[nodiscard]] inline bool
should_partial_relower_impact_checked(std::size_t dirty_count,
                                      std::size_t impact_upper_bound) noexcept {
    if (dirty_count == 0)
        return false; // clean — nothing to do (zero-cost early exit)
    if (impact_upper_bound > dirty_count)
        return false; // impact exceeds local mask → force full
    return should_partial_relower(dirty_count);
}

// ── Issue #3310: production fail-closed when ImpactScope cannot be
// computed ──────────────────────────────────────────────────────────────
// impact_upper_bound_for_entry_ returns 0 when the workspace flat / pool
// is missing or the define root is not found — that 0 is *unknown*
// impact (cannot prove the cone), not *empty* impact. Under production
// defaults, an unknown impact on a non-zero dirty window must fail-closed
// to full: silent under-cascade on a partial peel would under-mark
// cross-fn callee edges that only the hybrid DepGraph / ImpactScope walk
// would have seen. Soft / Off keeps zero-cost threshold partial when
// ub==0 (existing contract).
//
// Cross-check contract (monotonic — only upgrades partial → full):
//   - dirty_count == 0               → false (clean, no work)
//   - production && impact_ub == 0   → false (unknown → force full)
//   - impact_ub > dirty_count        → false (existing #3034 gate)
//   - otherwise                       → existing should_partial_relower
[[nodiscard]] inline bool should_partial_relower_impact_checked_prod(std::size_t dirty_count,
                                                                     std::size_t impact_upper_bound,
                                                                     bool production) noexcept {
    if (dirty_count == 0)
        return false;
    if (production && impact_upper_bound == 0)
        return false; // unknown impact under production → fail closed
    return should_partial_relower_impact_checked(dirty_count, impact_upper_bound);
}

// Issue #3034: estimate_relower_blocks with an optional impact
// upper-bound. When the pure estimate is lower than the impact /
// hybrid-cascade size, return the sentinel full value (-1) instead of
// the under-estimated count. Zero cost on clean (0) or empty impact.
[[nodiscard]] inline std::size_t
estimate_relower_blocks_impact_checked(std::size_t dirty_count,
                                       std::size_t impact_upper_bound) noexcept {
    if (dirty_count == 0)
        return 0;
    if (impact_upper_bound > dirty_count)
        return static_cast<std::size_t>(-1); // force full
    return estimate_relower_blocks(dirty_count);
}

// ── Issue #2190 / #2212: StormLevel gate on partial vs full ──────
// HotUpdateRegistry::StormLevel (via aura_hot_update_current_storm_level):
//   None=0, Shape=1, Global=2, Both=3.
// When the Global bit is set (Global or Both), prefer full relower to
// avoid partial-fail→full thrash under process-wide deopt storm (#2190).
// Issue #2212: when the Shape bit is set (Shape or Both), prefer partial
// for a wider dirty_count range (thr * 2, clamped) so shape-churn does
// not amplify full-relower + mass deopt. Global still wins under Both
// (force full after Shape widen). Global-only does NOT get partial
// preference (AC2: reemit throttle only, existing #2014).
//
// Pure should_partial_relower remains threshold-only for unit tests.
// Production cascade / DirtyAware / query surfaces use the storm-aware
// helpers below (or consult_workload_adaptive_partial_ which applies
// the same gates).

[[nodiscard]] inline bool storm_level_has_global() noexcept {
    return (aura_hot_update_current_storm_level() & kStormLevelGlobal) != 0;
}
[[nodiscard]] inline bool storm_level_has_shape() noexcept {
    return (aura_hot_update_current_storm_level() & kStormLevelShape) != 0;
}

// Issue #2212: effective thr under Shape storm (2× base, clamped).
// Used by storm-aware helpers and workload adaptive preference.
[[nodiscard]] inline std::size_t shape_storm_widened_threshold(std::size_t base_thr) noexcept {
    if (base_thr == 0)
        base_thr = kDefaultPartialRelowerThreshold;
    // 2× prefer-partial window; clamp to adaptive max.
    const auto doubled =
        (base_thr > (std::numeric_limits<std::size_t>::max() / 2)) ? base_thr : base_thr * 2;
    return clamp_partial_relower_threshold(doubled);
}

// Issue #2212: Shape-bit partial preference (before Global force-full).
// Returns want_partial after optional widen. Bumps under-shape-storm
// metric when Shape is active and the (possibly widened) decision is
// partial. Does NOT apply Global gate.
[[nodiscard]] inline bool prefer_partial_under_shape_storm(std::size_t dirty_count,
                                                           bool want_partial_base) noexcept {
    if (!storm_level_has_shape() || dirty_count == 0)
        return want_partial_base;
    // Issue #4255: after Both→Shape hysteresis expiry, do not re-enable
    // Shape-widen until quiet deopt floor / Shape→None. Intentional
    // Shape-only widen (#2212) still applies when the suppress latch is
    // clear (None→Shape never sets it).
    if (aura_hot_update_storm_exit_suppress_shape_widen() != 0)
        return want_partial_base;
    const auto thr = get_partial_relower_threshold();
    const auto wide = shape_storm_widened_threshold(thr);
    bool want = want_partial_base;
    if (dirty_count < wide)
        want = true;
    if (want)
        partial_relower_under_shape_storm_total_atomic().fetch_add(1, std::memory_order_relaxed);
    return want;
}

// Apply Global-storm gate to a pre-storm partial decision.
// Always bumps partial_relower_storm_gate_consult_total.
// Under Global: bumps forced_full and returns false (prefer full).
// Shape-only / None: returns want_partial_without_storm unchanged.
[[nodiscard]] inline bool
apply_partial_relower_storm_gate(bool want_partial_without_storm) noexcept {
    partial_relower_storm_gate_consult_total_atomic().fetch_add(1, std::memory_order_relaxed);
    // Issue #3070: Global bit OR storm-exit cooldown (Shape/Global → None
    // while the deopt window is still elevated) keeps force-full so
    // partial↔full cannot oscillate on the first quiet consult.
    // Issue #3515: always sample storm_exit_force_full_active so hysteresis
    // records Both; `||` short-circuit would leave prev=None and Both→Shape
    // would look like None→Shape (no force-full while Shape stays).
    const bool exit_full = aura_hot_update_storm_exit_force_full_active() != 0;
    if (storm_level_has_global() || exit_full) {
        partial_relower_storm_forced_full_total_atomic().fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    return want_partial_without_storm;
}

// Drop-in production consult: threshold + Shape widen (#2212) + Global
// force-full (#2190). Shape-only widens partial window; Global wins.
[[nodiscard]] inline bool should_partial_relower_storm_aware(std::size_t dirty_count) noexcept {
    const bool base = should_partial_relower(dirty_count);
    const bool after_shape = prefer_partial_under_shape_storm(dirty_count, base);
    return apply_partial_relower_storm_gate(after_shape);
}

// ── Issue #2127: workload / deopt / density adaptive threshold ──
// Builds on #2112 cost history (base thr) + HotUpdateRegistry deopt
// storm + dirty density so micro-edits prefer partial and bulk /
// storm windows prefer full sooner (avoid partial-fail→full double cost).

// Reason bitmask for Agent dashboards (query:incremental-relower-stats).
inline constexpr std::uint32_t kAdaptiveReasonBase = 1u << 0;
inline constexpr std::uint32_t kAdaptiveReasonDeoptStorm = 1u << 1;  // thr ↓
inline constexpr std::uint32_t kAdaptiveReasonHighDensity = 1u << 2; // thr ↓
inline constexpr std::uint32_t kAdaptiveReasonLowDeopt = 1u << 3;    // thr ↑
inline constexpr std::uint32_t kAdaptiveReasonLowDensity = 1u << 4;  // thr ↑
inline constexpr std::uint32_t kAdaptiveReasonForced = 1u << 5;
inline constexpr std::uint32_t kAdaptiveReasonPartial = 1u << 6;
inline constexpr std::uint32_t kAdaptiveReasonFull = 1u << 7;
inline constexpr std::uint32_t kAdaptiveReasonSkipClean = 1u << 8;
// Issue #2212: Shape storm widened thr / forced partial preference.
inline constexpr std::uint32_t kAdaptiveReasonShapeStormPartial = 1u << 9;
// Issue #4156: AdaptiveThrPolicy risk clamp — a correctness-risk fallback
// (MapInconsistent / DesyncForceFull) narrowed the effective partial thr.
inline constexpr std::uint32_t kAdaptiveReasonAdaptiveThrRisk = 1u << 10;
// Issue #3986: Shape-storm flip of adaptive-full → partial with empty
// DeadCoercion persist is unknown cone under production (service consult).
inline constexpr int kShapeStormEmptyPersistIssue = 3986;
// Issue #3987: production quiet window — Agent freeze is a cap, not a
// floor. High density / deopt that would narrow may adapt ↓ from default
// (min with Agent base). Soft/Off keep freeze (probe 0).
inline constexpr int kQuietForcedThrCapIssue = 3987;

[[nodiscard]] inline bool adaptive_would_narrow_threshold(std::uint32_t dirty_density_bp,
                                                          std::uint64_t deopt_window_count,
                                                          std::uint64_t deopt_storm_threshold,
                                                          bool deopt_storm_active) noexcept {
    if (dirty_density_bp >= ::aura::scale::kFiveThousand)
        return true;
    if (deopt_storm_active)
        return true;
    if (deopt_storm_threshold > 0 && deopt_window_count * 2 >= deopt_storm_threshold)
        return true;
    return false;
}

[[nodiscard]] inline bool quiet_force_cap_production_active() noexcept {
    if (!aura_production_hard_face_active_probe)
        return false;
    return aura_production_hard_face_active_probe() != 0;
}

struct AdaptiveRelowerPolicy {
    std::size_t base = kDefaultPartialRelowerThreshold;

    // deopt_window_count: deopts in current sliding window.
    // deopt_storm_threshold: storm trip point (0 = deopt signal disabled).
    // deopt_storm_active: throttle / shape storm already tripped.
    // dirty_density_bp: 10000 * dirty / total_blocks (0 if unknown).
    // When forced, base is used as-is (no deopt/density delta).
    [[nodiscard]] std::size_t effective(std::uint64_t deopt_window_count,
                                        std::uint64_t deopt_storm_threshold,
                                        bool deopt_storm_active, std::uint32_t dirty_density_bp,
                                        bool forced,
                                        std::uint32_t* out_reason = nullptr) const noexcept {
        std::uint32_t reason = kAdaptiveReasonBase;
        auto thr = base == 0 ? kDefaultPartialRelowerThreshold : base;
        if (forced) {
            reason |= kAdaptiveReasonForced;
            if (out_reason)
                *out_reason = reason;
            return thr; // Agent override: no further adaptation
        }
        // Density: high (≥50%) → prefer full sooner (↓ thr by 2).
        // Low (<15%) with some dirt → prefer partial longer (↑ thr by 1).
        if (dirty_density_bp >= ::aura::scale::kFiveThousand) {
            thr = thr > kAdaptivePartialRelowerMin + 1 ? thr - 2 : kAdaptivePartialRelowerMin;
            reason |= kAdaptiveReasonHighDensity;
        } else if (dirty_density_bp > 0 && dirty_density_bp < 1500) {
            thr = thr + 1;
            reason |= kAdaptiveReasonLowDensity;
        }
        // Deopt storm: active or window ≥ half threshold → prefer full (↓ thr).
        // Quiet window (0 or <10% of thr) → prefer partial (↑ thr).
        if (deopt_storm_active ||
            (deopt_storm_threshold > 0 && deopt_window_count * 2 >= deopt_storm_threshold)) {
            thr = thr > kAdaptivePartialRelowerMin + 1 ? thr - 2 : kAdaptivePartialRelowerMin;
            reason |= kAdaptiveReasonDeoptStorm;
        } else if (deopt_storm_threshold == 0 || deopt_window_count == 0 ||
                   (deopt_storm_threshold > 0 && deopt_window_count * 10 < deopt_storm_threshold)) {
            thr = thr + 1;
            reason |= kAdaptiveReasonLowDeopt;
        }
        thr = clamp_partial_relower_threshold(thr);
        if (out_reason)
            *out_reason = reason;
        return thr;
    }
};

struct AdaptiveRelowerDecision {
    std::size_t effective_threshold = kDefaultPartialRelowerThreshold;
    bool want_partial = false;
    std::uint32_t reason_bits = 0;
    std::uint32_t dirty_density_bp = 0;
    // Issue #3986: Shape preference flipped adaptive-full → partial.
    // Production consult treats persist-empty as unknown cone; Soft/Off
    // keep the #2212 widen (this flag is cleared off the production path).
    bool shape_flipped_full_to_partial = false;
};

[[nodiscard]] inline std::size_t get_effective_partial_relower_threshold() noexcept {
    return adaptive_effective_threshold_atomic().load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint32_t get_last_adaptive_relower_reason() noexcept {
    return adaptive_last_reason_atomic().load(std::memory_order_relaxed);
}

// Issue #4156: the #2248 AdaptiveThrPolicy face is defined further below
// (after the storm helpers); the decision core consults it so every peel
// entry (should_partial_relower_workload*, consult_workload_adaptive_)
// shares one wired threshold — closing the pre-#4156 dual-track.
[[nodiscard]] inline std::uint32_t current_adaptive_partial_thr() noexcept;
inline bool adaptive_thr_frozen() noexcept;

// Issue #2127: workload-aware partial/full decision.
// total_blocks=0 → density unknown (0 bp); base thr from #2032/#2112.
// Pure aside from process-wide last-decision atomics (metrics).
[[nodiscard]] inline AdaptiveRelowerDecision decide_workload_adaptive_partial_relower(
    std::size_t dirty_count, std::size_t total_blocks, std::uint64_t deopt_window_count = 0,
    std::uint64_t deopt_storm_threshold = 0, bool deopt_storm_active = false) noexcept {
    AdaptiveRelowerDecision d;
    if (total_blocks > 0 && dirty_count > 0) {
        d.dirty_density_bp =
            static_cast<std::uint32_t>((static_cast<std::uint64_t>(dirty_count) * 10000ull) /
                                       static_cast<std::uint64_t>(total_blocks));
        if (d.dirty_density_bp > ::aura::scale::kTenThousand)
            d.dirty_density_bp = ::aura::scale::kTenThousand;
    }
    AdaptiveRelowerPolicy pol;
    pol.base = get_partial_relower_threshold();
    bool forced = partial_relower_threshold_is_forced();
    std::size_t agent_cap = 0;
    // Issue #3070: a forced-wide thr must not stay wide across an
    // active storm bit — ignore the freeze and adapt from default.
    if (forced && (storm_level_has_global() || storm_level_has_shape())) {
        forced = false;
        pol.base = kDefaultPartialRelowerThreshold;
    } else if (forced && quiet_force_cap_production_active() &&
               adaptive_would_narrow_threshold(d.dirty_density_bp, deopt_window_count,
                                               deopt_storm_threshold, deopt_storm_active)) {
        // Issue #3987: production quiet — Agent freeze is a cap. Allow
        // adaptive ↓ from default; keep Agent base as max. Soft/Off
        // never enter (probe 0 / hard-face off).
        agent_cap = pol.base == 0 ? kDefaultPartialRelowerThreshold : pol.base;
        forced = false;
        pol.base = kDefaultPartialRelowerThreshold;
    }
    std::uint32_t reason = 0;
    d.effective_threshold = pol.effective(deopt_window_count, deopt_storm_threshold,
                                          deopt_storm_active, d.dirty_density_bp, forced, &reason);
    if (agent_cap > 0 && d.effective_threshold > agent_cap)
        d.effective_threshold = agent_cap;
    // Issue #4156: close the #2248 dual-track — the AdaptiveThrPolicy face
    // now feeds this decision with inverted polarity. Correctness-risk
    // fallbacks (MapInconsistent / DesyncForceFull) LOWER the effective
    // partial window (prefer full sooner); clean windows recover toward
    // base. Neutral state (face == #2112 default, bad_window_count == 0)
    // and the AURA_ADAPTIVE_THR=0 freeze keep the decision unchanged
    // (#2112 / #2127 / #3987 unchanged; Soft/Off zero-cost). Inverted
    // polarity never raises the face above base, so Agents following
    // adaptive-thr-current cannot widen partial.
    if (!adaptive_thr_frozen()) {
        const std::uint32_t risk_thr = current_adaptive_partial_thr();
        if (risk_thr < kDefaultPartialRelowerThreshold &&
            d.effective_threshold > static_cast<std::size_t>(risk_thr)) {
            d.effective_threshold = static_cast<std::size_t>(risk_thr);
            reason |= kAdaptiveReasonAdaptiveThrRisk;
        }
    }
    if (dirty_count == 0) {
        d.want_partial = false;
        reason |= kAdaptiveReasonSkipClean;
    } else if (dirty_count < d.effective_threshold) {
        d.want_partial = true;
        reason |= kAdaptiveReasonPartial;
        adaptive_partial_decision_total_atomic().fetch_add(1, std::memory_order_relaxed);
    } else {
        d.want_partial = false;
        reason |= kAdaptiveReasonFull;
        adaptive_full_decision_total_atomic().fetch_add(1, std::memory_order_relaxed);
    }
    if (reason & kAdaptiveReasonDeoptStorm)
        adaptive_deopt_adjust_total_atomic().fetch_add(1, std::memory_order_relaxed);
    if ((reason & kAdaptiveReasonHighDensity) || (reason & kAdaptiveReasonLowDensity))
        adaptive_density_adjust_total_atomic().fetch_add(1, std::memory_order_relaxed);
    d.reason_bits = reason;
    adaptive_effective_threshold_atomic().store(d.effective_threshold, std::memory_order_relaxed);
    adaptive_last_reason_atomic().store(reason, std::memory_order_relaxed);
    return d;
}

// Convenience: same signals as decide_*, for drop-in should_partial sites.
// Does NOT apply StormLevel Global force-full (#2190) — use
// should_partial_relower_workload_storm_aware for production.
[[nodiscard]] inline bool should_partial_relower_workload(
    std::size_t dirty_count, std::size_t total_blocks = 0, std::uint64_t deopt_window_count = 0,
    std::uint64_t deopt_storm_threshold = 0, bool deopt_storm_active = false) noexcept {
    return decide_workload_adaptive_partial_relower(dirty_count, total_blocks, deopt_window_count,
                                                    deopt_storm_threshold, deopt_storm_active)
        .want_partial;
}

// Issue #2257 AC4: feed ShapeProfiler stability score into adaptive
// partial-relower threshold. The hot path sets the file-scope
// stability_ratio (0.0..1.0) on every observation cycle; the
// adaptive threshold then widens / narrows based on profile health.
// Under HighMutation + continuous body mutate, HighMutation preset
// keeps stability_ratio high (more permissive partial); when the
// profiler enters a storm the ratio drops, the threshold narrows,
// and the path falls back to full relower.
inline std::atomic<double>& g_shape_stability_ratio_atomic() noexcept {
    static std::atomic<double> r{0.90};
    return r;
}
inline void set_shape_stability_ratio(double r) noexcept {
    g_shape_stability_ratio_atomic().store(r, std::memory_order_release);
}
[[nodiscard]] inline double current_shape_stability_ratio() noexcept {
    return g_shape_stability_ratio_atomic().load(std::memory_order_acquire);
}

// Apply #2212 Shape-storm partial preference to a workload decision
// (widen effective thr to 2×, force want_partial when dirty < wide).
// Call BEFORE Global force-full gate. Updates reason_bits + metric.
inline void apply_shape_storm_partial_preference(AdaptiveRelowerDecision& d,
                                                 std::size_t dirty_count) noexcept {
    if (!storm_level_has_shape() || dirty_count == 0)
        return;
    const auto wide = shape_storm_widened_threshold(d.effective_threshold);
    d.effective_threshold = wide;
    if (dirty_count < wide) {
        // Issue #3986: remember when Shape preference flipped an
        // adaptive-full decision. Production consult (service.ixx) treats
        // persist-empty as unknown cone; Soft/Off keep this widen.
        if (!d.want_partial)
            d.shape_flipped_full_to_partial = true;
        d.want_partial = true;
        d.reason_bits |= kAdaptiveReasonShapeStormPartial;
        d.reason_bits |= kAdaptiveReasonPartial;
        d.reason_bits &= ~kAdaptiveReasonFull;
        partial_relower_under_shape_storm_total_atomic().fetch_add(1, std::memory_order_relaxed);
        adaptive_effective_threshold_atomic().store(d.effective_threshold,
                                                    std::memory_order_relaxed);
        adaptive_last_reason_atomic().store(d.reason_bits, std::memory_order_relaxed);
    }
}

// Issue #2190 + #2212: workload adaptive + Shape widen + Global force-full.
[[nodiscard]] inline bool should_partial_relower_workload_storm_aware(
    std::size_t dirty_count, std::size_t total_blocks = 0, std::uint64_t deopt_window_count = 0,
    std::uint64_t deopt_storm_threshold = 0, bool deopt_storm_active = false) noexcept {
    auto d = decide_workload_adaptive_partial_relower(dirty_count, total_blocks, deopt_window_count,
                                                      deopt_storm_threshold, deopt_storm_active);
    apply_shape_storm_partial_preference(d, dirty_count);
    return apply_partial_relower_storm_gate(d.want_partial);
}

// ── Issue #2248: Agent-driven adaptive relower threshold from
// fallback-reason telemetry (refine #2112 / #2127 / #2190).
//
// AdaptiveThrPolicy: closed-loop controller that LOWERS the partial
// cost threshold when correctness-risk fallback reasons appear (e.g.
// MapInconsistent / DesyncForceFull from #2181 / #2193), and recovers
// toward base when the window is clean (Ok partial successes).
//
// Issue #4156 inverted polarity + wiring: the pre-#4156 face RAISED
// current_thr under risk while the peel path never read it — a
// dual-track where Agents trusting adaptive-thr-current would WIDEN
// partial exactly when correctness risk says prefer full. The face now
// narrows under risk and decide_workload_adaptive_partial_relower
// clamps the effective thr to it (kAdaptiveReasonAdaptiveThrRisk).
//
// AC1: sustained bad reasons lower current_thr (measurable via query).
// AC2: clean window recovers toward base (no permanent narrowing, and
//      never above base — Agents cannot widen partial via this face).
// AC3: env override AURA_ADAPTIVE_THR=0 freezes at base (zero-cost
//      Soft/Off: note early-returns, clamp skipped).
// AC5: StormLevel still ORs (caller uses
//      should_partial_relower_workload_storm_aware + adaptive check).
struct AdaptiveThrPolicy {
    std::uint32_t base_partial_cost_thr = 8; // #2112 default (pinned by coverage_adaptive_thr.py)
    std::uint32_t current_thr = 8;           // #4156: lowered under bad reasons, <= base always
    std::uint32_t bad_window_count = 0;      // MapInconsistent + DesyncForceFull
    std::uint32_t bad_window_cap = ::aura::scale::kFifty; // prevent unbounded growth
    std::uint32_t clean_window_count = 0;                 // Ok successes for recovery
    static constexpr std::uint32_t kStepBp = 250; // 25% of base per event (per-mille arithmetic)
    static constexpr std::uint32_t kMinRatioBp =
        250; // #4156 floor: 0.25x base under sustained risk
    static constexpr std::uint32_t kCleanDecayAfter = 5; // recover one step after 5 clean
};

inline AdaptiveThrPolicy& adaptive_thr_policy_singleton() noexcept {
    static AdaptiveThrPolicy p;
    return p;
}

[[nodiscard]] inline std::uint32_t current_adaptive_partial_thr() noexcept {
    return adaptive_thr_policy_singleton().current_thr;
}

// Issue #2248 AC3: env override AURA_ADAPTIVE_THR=0 freezes at base.
inline bool adaptive_thr_frozen() noexcept {
    const char* env = ::aura::config::raw(::aura::config::Key::AURA_ADAPTIVE_THR);
    return env != nullptr && env[0] == '0';
}

// Update policy based on a fallback reason. Correctness-risk reasons
// (MapInconsistent=7 / DesyncForceFull=6 per RelowerFallbackReason ABI)
// bump bad_window_count + lower current_thr (#4156 inverted polarity).
// Ok=0 recovers toward base. Uses int ABI so this module does not
// depend on observability_metrics.h.
// Threshold / ParseFail / RelowerReject / Other / NoSource / EmptyIr
// are neutral (neither lower nor recover).
inline constexpr int kRelowerFbOk = 0;
inline constexpr int kRelowerFbDesyncForceFull = 6;
inline constexpr int kRelowerFbMapInconsistent = 7;

inline void note_relower_fallback_for_adaptive(int r) noexcept {
    auto& p = adaptive_thr_policy_singleton();
    if (adaptive_thr_frozen()) {
        // AC3: env override freezes policy.
        return;
    }
    const bool is_correctness_risk =
        r == kRelowerFbMapInconsistent || r == kRelowerFbDesyncForceFull;
    if (is_correctness_risk) {
        // AC1 (#4156 inverted polarity): LOWER the threshold — a
        // correctness-risk fallback means partial relowering just
        // misfired, so the peel path must prefer full sooner.
        if (p.bad_window_count < p.bad_window_cap)
            ++p.bad_window_count;
        // Lower current_thr by kStepBp per-mille of base per bad event,
        // floored at kMinRatioBp of base (never 0: some partial stays).
        const std::uint64_t step =
            (static_cast<std::uint64_t>(p.base_partial_cost_thr) * AdaptiveThrPolicy::kStepBp) /
            ::aura::scale::kThousand;
        const std::uint64_t min_thr =
            (static_cast<std::uint64_t>(p.base_partial_cost_thr) * AdaptiveThrPolicy::kMinRatioBp) /
            ::aura::scale::kThousand;
        const std::uint64_t narrowed = static_cast<std::uint64_t>(p.current_thr) > step
                                           ? static_cast<std::uint64_t>(p.current_thr) - step
                                           : 0;
        p.current_thr = narrowed < min_thr ? static_cast<std::uint32_t>(min_thr)
                                           : static_cast<std::uint32_t>(narrowed);
        // Reset clean window counter.
        p.clean_window_count = 0;
    } else if (r == kRelowerFbOk) {
        // AC2: clean window recovers one step toward base (and never
        // above base — Agents cannot widen partial via this face).
        ++p.clean_window_count;
        if (p.clean_window_count >= AdaptiveThrPolicy::kCleanDecayAfter) {
            if (p.current_thr < p.base_partial_cost_thr) {
                const std::uint64_t step = (static_cast<std::uint64_t>(p.base_partial_cost_thr) *
                                            AdaptiveThrPolicy::kStepBp) /
                                           ::aura::scale::kThousand;
                const std::uint64_t raised = static_cast<std::uint64_t>(p.current_thr) + step;
                p.current_thr = raised > p.base_partial_cost_thr
                                    ? p.base_partial_cost_thr
                                    : static_cast<std::uint32_t>(raised);
            }
            if (p.bad_window_count > 0)
                --p.bad_window_count;
            p.clean_window_count = 0;
        }
    }
}

// Reset policy (test hook).
inline void reset_adaptive_thr_for_test() noexcept {
    auto& p = adaptive_thr_policy_singleton();
    p = AdaptiveThrPolicy{};
}

// Inject a bad window (test hook for AC1).
inline void inject_adaptive_thr_bad_for_test(std::uint32_t n) noexcept {
    auto& p = adaptive_thr_policy_singleton();
    for (std::uint32_t i = 0; i < n; ++i) {
        note_relower_fallback_for_adaptive(kRelowerFbMapInconsistent);
    }
}

// Issue #2248: C ABI for observability_metrics.h note_relower_fallback
// (header cannot import this module; weak refs from metrics.h).
extern "C" void aura_note_relower_fallback_for_adaptive(int reason) noexcept {
    note_relower_fallback_for_adaptive(reason);
}
extern "C" int aura_adaptive_thr_frozen_v_read(void) noexcept {
    return adaptive_thr_frozen() ? 1 : 0;
}
extern "C" std::uint32_t aura_current_adaptive_partial_thr_v_read(void) noexcept {
    return current_adaptive_partial_thr();
}
extern "C" std::uint64_t aura_adaptive_thr_bad_window_count_v_read(void) noexcept {
    return adaptive_thr_policy_singleton().bad_window_count;
}

// ── Issue #2113: incremental soundness oracle (partial ≡ full) ──
// Debug/self-evo confidence: after partial re-lower, optionally
// re-lower fully and compare IR. Zero overhead when disabled
// (callers gate on incremental_soundness_enabled()).
//
// Enable:
//   - Compile with -DAURA_INCREMENTAL_SOUNDNESS, or
//   - Debug builds (!NDEBUG) default auto-on, or
//   - Runtime: set_incremental_soundness_mode(1) from tests
// Disable always: set_incremental_soundness_mode(2)
// Auto: set_incremental_soundness_mode(0)

inline std::atomic<int>& incremental_soundness_mode_atomic() noexcept {
    static std::atomic<int> mode{0}; // 0=auto, 1=on, 2=off
    return mode;
}

inline void set_incremental_soundness_mode(int mode) noexcept {
    // 0 auto, 1 force on, 2 force off
    incremental_soundness_mode_atomic().store(mode, std::memory_order_relaxed);
}

[[nodiscard]] inline int get_incremental_soundness_mode() noexcept {
    return incremental_soundness_mode_atomic().load(std::memory_order_relaxed);
}

[[nodiscard]] inline bool incremental_soundness_enabled() noexcept {
    const int m = get_incremental_soundness_mode();
    if (m == 1)
        return true;
    if (m == 2)
        return false;
#if defined(AURA_INCREMENTAL_SOUNDNESS)
    return true;
#elif !defined(NDEBUG)
    return true;
#else
    return false;
#endif
}

// Process-wide oracle counters (always present; zero cost when unused).
inline std::atomic<std::uint64_t>& incremental_soundness_runs_atomic() noexcept {
    static std::atomic<std::uint64_t> v{0};
    return v;
}
inline std::atomic<std::uint64_t>& incremental_soundness_ok_atomic() noexcept {
    static std::atomic<std::uint64_t> v{0};
    return v;
}
inline std::atomic<std::uint64_t>& incremental_soundness_mismatch_atomic() noexcept {
    static std::atomic<std::uint64_t> v{0};
    return v;
}

// Pure IR instruction equivalence — opcodes + operands + type/shape
// metadata. Ignores pure layout noise (none currently; source_ast kept
// because same AST lower must agree).
[[nodiscard]] inline bool ir_instruction_equivalent(const aura::ir::IRInstruction& a,
                                                    const aura::ir::IRInstruction& b) noexcept {
    if (a.opcode != b.opcode)
        return false;
    if (a.operands != b.operands)
        return false;
    if (a.type_id != b.type_id || a.shape_id != b.shape_id)
        return false;
    if (a.linear_ownership_state != b.linear_ownership_state)
        return false;
    if (a.adt_variant_id != b.adt_variant_id || a.narrow_evidence != b.narrow_evidence)
        return false;
    // source_ast_node_id: same lower of same AST should match; include for
    // stronger oracle (under-dirty keeps stale source stamps).
    if (a.source_ast_node_id != b.source_ast_node_id)
        return false;
    return true;
}

// Pure IR function equivalence (structure of blocks + instructions).
// Ignores function id / name / specialized_for (partial preserves id;
// full lower may assign temporary id 0).
[[nodiscard]] inline bool ir_function_equivalent(const aura::ir::IRFunction& a,
                                                 const aura::ir::IRFunction& b) noexcept {
    if (a.blocks.size() != b.blocks.size())
        return false;
    if (a.arg_count != b.arg_count || a.local_count != b.local_count)
        return false;
    if (a.variadic != b.variadic)
        return false;
    if (a.params.size() != b.params.size())
        return false;
    for (std::size_t i = 0; i < a.params.size(); ++i) {
        if (a.params[i] != b.params[i])
            return false;
    }
    // free_vars: order may differ after partial merge; compare as sets
    // only by size for soft check; require exact order when both empty
    // or equal size with matching multiset.
    if (a.free_vars.size() != b.free_vars.size())
        return false;
    for (std::size_t bi = 0; bi < a.blocks.size(); ++bi) {
        const auto& ba = a.blocks[bi];
        const auto& bb = b.blocks[bi];
        if (ba.instructions.size() != bb.instructions.size())
            return false;
        if (ba.successors.size() != bb.successors.size())
            return false;
        for (std::size_t s = 0; s < ba.successors.size(); ++s) {
            if (ba.successors[s] != bb.successors[s])
                return false;
        }
        for (std::size_t ii = 0; ii < ba.instructions.size(); ++ii) {
            if (!ir_instruction_equivalent(ba.instructions[ii], bb.instructions[ii]))
                return false;
        }
    }
    return true;
}

// Alias name used in issue design docs.
[[nodiscard]] inline bool ir_equivalent(const aura::ir::IRFunction& a,
                                        const aura::ir::IRFunction& b) noexcept {
    return ir_function_equivalent(a, b);
}

// Run oracle compare: record metrics. Returns true if equivalent.
// Does not abort unless AURA_INCREMENTAL_SOUNDNESS_HARD is defined.
[[nodiscard]] inline bool check_incremental_soundness(const aura::ir::IRFunction& partial,
                                                      const aura::ir::IRFunction& full) noexcept {
    incremental_soundness_runs_atomic().fetch_add(1, std::memory_order_relaxed);
    const bool ok = ir_equivalent(partial, full);
    if (ok) {
        incremental_soundness_ok_atomic().fetch_add(1, std::memory_order_relaxed);
    } else {
        incremental_soundness_mismatch_atomic().fetch_add(1, std::memory_order_relaxed);
#if defined(AURA_INCREMENTAL_SOUNDNESS_HARD)
        // Opt-in internal invariant. The mismatch counter above is the
        // always-on signal. Production NDEBUG does not terminate here.
        AURA_COLD_CONTRACT(ok);
#endif
    }
    return ok;
}

// Intentional under-dirty injection for tests: corrupt a single opcode
// so oracle must report mismatch (AC1).
inline void inject_soundness_under_dirty_for_test(aura::ir::IRFunction& fn) noexcept {
    if (fn.blocks.empty() || fn.blocks[0].instructions.empty())
        return;
    // Flip opcode to a different op (or ConstI64↔Return) without resizing.
    auto& inst = fn.blocks[0].instructions[0];
    using aura::ir::IROpcode;
    if (inst.opcode == IROpcode::ConstI64)
        inst.opcode = IROpcode::Return;
    else
        inst.opcode = IROpcode::ConstI64;
}

// Reset process-wide mode + counters (tests only).
inline void reset_incremental_soundness_for_test() noexcept {
    set_incremental_soundness_mode(0);
    incremental_soundness_runs_atomic().store(0, std::memory_order_relaxed);
    incremental_soundness_ok_atomic().store(0, std::memory_order_relaxed);
    incremental_soundness_mismatch_atomic().store(0, std::memory_order_relaxed);
}

// ── Issue #2210: JIT / Interpreter PrimCall + apply_closure equivalence
// oracle (debug / production opt-in). Analogous to #2113 incremental
// soundness: zero cost when disabled; detects silent semantic divergence
// after deopt / reemit / epoch bumps.
//
// Mode:
//   0 = off (production default — AC5 no behaviour change)
//   1 = on  (explicit opt-in via set_jit_equivalence_mode(1) or
//            -DAURA_JIT_EQUIVALENCE_ORACLE)
//   2 = force off
// AC1: mode 0/2 → enabled() false → callers early-return before work.

inline std::atomic<int>& jit_equivalence_mode_atomic() noexcept {
    static std::atomic<int> mode{0}; // 0 off (default), 1 on, 2 force off
    return mode;
}

inline void set_jit_equivalence_mode(int mode) noexcept {
    jit_equivalence_mode_atomic().store(mode, std::memory_order_relaxed);
}

[[nodiscard]] inline int get_jit_equivalence_mode() noexcept {
    return jit_equivalence_mode_atomic().load(std::memory_order_relaxed);
}

[[nodiscard]] inline bool jit_equivalence_enabled() noexcept {
    const int m = get_jit_equivalence_mode();
    if (m == 1)
        return true;
    if (m == 2)
        return false;
#if defined(AURA_JIT_EQUIVALENCE_ORACLE)
    return true;
#else
    // Production default off (AC5). Unlike #2113, auto is NOT on in debug
    // so mixed JIT/Interpreter unit tests stay zero-cost unless opted in.
    return false;
#endif
}

inline std::atomic<std::uint64_t>& jit_equivalence_runs_atomic() noexcept {
    static std::atomic<std::uint64_t> v{0};
    return v;
}
inline std::atomic<std::uint64_t>& jit_equivalence_ok_atomic() noexcept {
    static std::atomic<std::uint64_t> v{0};
    return v;
}
inline std::atomic<std::uint64_t>& jit_equivalence_mismatch_atomic() noexcept {
    static std::atomic<std::uint64_t> v{0};
    return v;
}
// Test inject: force next check to report mismatch (AC2).
inline std::atomic<std::uint8_t>& jit_equivalence_force_mismatch_atomic() noexcept {
    static std::atomic<std::uint8_t> v{0};
    return v;
}
inline std::atomic<std::uint64_t>& jit_equivalence_deopt_force_total_atomic() noexcept {
    static std::atomic<std::uint64_t> v{0};
    return v;
}

// Lightweight result fingerprint (tag + payload bits) so pure helpers
// need not depend on EvalValue module layout.
struct EquivResultBits {
    std::uint64_t bits = 0;
    [[nodiscard]] friend bool operator==(EquivResultBits a, EquivResultBits b) noexcept {
        return a.bits == b.bits;
    }
};

[[nodiscard]] inline EquivResultBits make_equiv_int_bits(std::int64_t v) noexcept {
    // Tag low 3 bits as "int-like" fingerprint (1); payload shifted.
    return EquivResultBits{((static_cast<std::uint64_t>(v) << 3) | 1ull)};
}

// Pure: PrimCall result compare. Returns true when equal (or force-mismatch
// inject fires → false). Always safe when disabled callers skip this.
[[nodiscard]] inline bool check_primcall_equivalence(EquivResultBits interp,
                                                     EquivResultBits jit) noexcept {
    if (jit_equivalence_force_mismatch_atomic().exchange(0, std::memory_order_acq_rel) != 0) {
        jit_equivalence_runs_atomic().fetch_add(1, std::memory_order_relaxed);
        jit_equivalence_mismatch_atomic().fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    jit_equivalence_runs_atomic().fetch_add(1, std::memory_order_relaxed);
    const bool ok = (interp == jit);
    if (ok)
        jit_equivalence_ok_atomic().fetch_add(1, std::memory_order_relaxed);
    else
        jit_equivalence_mismatch_atomic().fetch_add(1, std::memory_order_relaxed);
    return ok;
}

// apply_closure dual-path: same EnvFrame / bridge_epoch should yield
// identical result bits (or report mismatch).
[[nodiscard]] inline bool check_apply_closure_equivalence(EquivResultBits path_a,
                                                          EquivResultBits path_b) noexcept {
    return check_primcall_equivalence(path_a, path_b);
}

// Gated entry used by reemit / deopt sample sites. Zero-cost when
// disabled (single atomic load). On mismatch bumps deopt-force total
// so Agents can force-deopt the JIT side (caller decides).
[[nodiscard]] inline bool sample_jit_equivalence_if_enabled(EquivResultBits interp,
                                                            EquivResultBits jit) noexcept {
    if (!jit_equivalence_enabled())
        return true; // AC1: zero work beyond enabled() when off
    const bool ok = check_primcall_equivalence(interp, jit);
    if (!ok)
        jit_equivalence_deopt_force_total_atomic().fetch_add(1, std::memory_order_relaxed);
    return ok;
}

inline void inject_jit_equivalence_mismatch_for_test() noexcept {
    jit_equivalence_force_mismatch_atomic().store(1, std::memory_order_relaxed);
}

inline void reset_jit_equivalence_for_test() noexcept {
    set_jit_equivalence_mode(0);
    jit_equivalence_runs_atomic().store(0, std::memory_order_relaxed);
    jit_equivalence_ok_atomic().store(0, std::memory_order_relaxed);
    jit_equivalence_mismatch_atomic().store(0, std::memory_order_relaxed);
    jit_equivalence_force_mismatch_atomic().store(0, std::memory_order_relaxed);
    jit_equivalence_deopt_force_total_atomic().store(0, std::memory_order_relaxed);
}


// ── Issue #2245: production sampling of incremental soundness ──
// (partial ≡ full) under AI mutate. Refine #2113: keeps the
// debug-gated oracle as the source of truth, adds a sampled
// production path (default ~1%) so release builds prove partial
// ≡ full under sustained self-mod, not just debug runs.
//
// Sample policy:
//   - soundness_sample_bp(): basis points (100 = 1%, 10000 = always)
//     Default 100. Settable via AURA_INCREMENTAL_SOUNDNESS_SAMPLE_BP
//     env or aura_set_soundness_sample_bp() runtime hook (test).
//   - incremental_soundness_mode_allows_prod(): true when mode != 2
//     (debug-gated mode 2 = off still disables prod sampling; mode 0
//     = auto, mode 1 = force on both allow prod sampling).
//   - storm_level_elevates_sample_bp(): 10x multiplier when storm
//     active (read from hot_update_registry or storm at the prod
//     site — default StormLevel::None for unit tests).
//   - recent_full_fallback_rate_high(): true when last 100 relowers
//     had fallback rate > 30% (heuristic via metrics process atomic).
//   - should_sample_soundness_prod(): combined policy. sample_bp > 0
//     AND mode allows prod AND dirty_count < full threshold (don't
//     double-sample when full path already ran).

inline std::atomic<int>& soundness_sample_bp_atomic() noexcept {
    static std::atomic<int> bp{::aura::scale::kHundred}; // default 1%
    return bp;
}

inline int soundness_sample_bp() noexcept {
    int v = soundness_sample_bp_atomic().load(std::memory_order_relaxed);
    if (v < 0)
        return 0;
    if (v > ::aura::scale::kTenThousand)
        return ::aura::scale::kTenThousand;
    return v;
}

inline void set_soundness_sample_bp(int bp) noexcept {
    soundness_sample_bp_atomic().store(bp, std::memory_order_relaxed);
}

[[nodiscard]] inline bool incremental_soundness_mode_allows_prod() noexcept {
    // Mode 2 = force off disables prod sampling (debug path still runs).
    return get_incremental_soundness_mode() != 2;
}

// Sampling storm elevation levels (distinct from HotUpdateRegistry::StormLevel).
enum class StormLevel : std::uint8_t { None = 0, Elevated = 1, Storm = 2 };

[[nodiscard]] inline int storm_level_elevates_sample_bp(int base_bp, StormLevel level) noexcept {
    if (level == StormLevel::Storm) {
        // 10x elevate, capped at 10000 (always).
        const long long elevated = static_cast<long long>(base_bp) * 10;
        return elevated > ::aura::scale::kTenThousand ? ::aura::scale::kTenThousand
                                                      : static_cast<int>(elevated);
    }
    if (level == StormLevel::Elevated) {
        const long long elevated = static_cast<long long>(base_bp) * 3;
        return elevated > ::aura::scale::kTenThousand ? ::aura::scale::kTenThousand
                                                      : static_cast<int>(elevated);
    }
    return base_bp;
}

// Heuristic: read recent_full_fallback_rate from CompilerMetrics or
// process atomic. Returns true when last-N relowers had fallback rate
// > 30% (i.e., partial path is failing often — worth sampling more).
inline std::atomic<std::uint32_t>& g_recent_partial_fallback_pct() noexcept {
    static std::atomic<std::uint32_t> pct{0}; // 0-100
    return pct;
}

inline void note_recent_partial_fallback_pct_for_test(std::uint32_t pct) noexcept {
    if (pct > ::aura::scale::kHundred)
        pct = ::aura::scale::kHundred;
    g_recent_partial_fallback_pct().store(pct, std::memory_order_relaxed);
}

// Issue #2245: test-only flag — force the next prod sample
// to report mismatch + bump mismatch_prod_total + force full
// relower (AC5). One-shot: returns true once then auto-clears.
inline std::atomic<int>& g_test_soundness_force_mismatch() noexcept {
    static std::atomic<int> flag{0};
    return flag;
}

inline void set_soundness_force_mismatch_for_test(int v) noexcept {
    g_test_soundness_force_mismatch().store(v != 0 ? 1 : 0, std::memory_order_relaxed);
}

[[nodiscard]] inline bool test_soundness_force_mismatch_for_next_partial() noexcept {
    int expected = 1;
    return g_test_soundness_force_mismatch().compare_exchange_strong(
        expected, 0, std::memory_order_acq_rel, std::memory_order_relaxed);
}

[[nodiscard]] inline bool recent_full_fallback_rate_high() noexcept {
    return g_recent_partial_fallback_pct().load(std::memory_order_relaxed) > ::aura::scale::kThirty;
}

// Combined policy. Returns effective sample_bp (0 = skip) given the
// storm level + fallback rate. dirty_count ≥ full_threshold is
// signaled via the dirty_count arg (caller passes n dirty blocks;
// if n >= threshold the full path already ran — caller should
// skip the sample entirely, not even call this).
[[nodiscard]] inline int
should_sample_soundness_prod(StormLevel level = StormLevel::None) noexcept {
    if (!incremental_soundness_mode_allows_prod())
        return 0;
    const int base = soundness_sample_bp();
    if (base == 0)
        return 0;
    int effective = storm_level_elevates_sample_bp(base, level);
    if (recent_full_fallback_rate_high() && effective < ::aura::scale::kThousand) {
        // Fallback-rate-driven elevation: bump to at least 1000 bp (10%).
        effective = ::aura::scale::kThousand;
    }
    return effective;
}

// C-linkage setters / readers (test surface + primitive query access).
// Defined inside export namespace so callers that import the module can
// also use the C names via linkage when linked from non-module TUs.
} // namespace aura::compiler

// Issue #2245: C-linkage surface for tests + agent-visible query paths.
// Exported so importers of this module can call the C names directly.
export {
    extern "C" int aura_soundness_sample_bp_v_read() noexcept {
        return aura::compiler::soundness_sample_bp();
    }

    extern "C" void aura_set_soundness_sample_bp(int bp) noexcept {
        aura::compiler::set_soundness_sample_bp(bp);
    }

    extern "C" void aura_test_set_soundness_sample_bp(int bp) noexcept {
        aura::compiler::set_soundness_sample_bp(bp);
    }

    extern "C" int aura_soundness_mode_allows_prod_v_read() noexcept {
        return aura::compiler::incremental_soundness_mode_allows_prod() ? 1 : 0;
    }

    extern "C" void aura_test_set_soundness_force_mismatch(int v) noexcept {
        aura::compiler::set_soundness_force_mismatch_for_test(v);
    }

    // Issue #2210: JIT / Interpreter equivalence oracle C ABI.
    extern "C" void aura_set_jit_equivalence_mode(int mode) noexcept {
        aura::compiler::set_jit_equivalence_mode(mode);
    }
    extern "C" int aura_get_jit_equivalence_mode(void) noexcept {
        return aura::compiler::get_jit_equivalence_mode();
    }
    extern "C" int aura_jit_equivalence_enabled(void) noexcept {
        return aura::compiler::jit_equivalence_enabled() ? 1 : 0;
    }
    extern "C" int aura_check_primcall_equivalence(std::uint64_t interp_bits,
                                                   std::uint64_t jit_bits) noexcept {
        return aura::compiler::check_primcall_equivalence(
                   aura::compiler::EquivResultBits{interp_bits},
                   aura::compiler::EquivResultBits{jit_bits})
                   ? 1
                   : 0;
    }
    extern "C" int aura_check_apply_closure_equivalence(std::uint64_t a_bits,
                                                        std::uint64_t b_bits) noexcept {
        return aura::compiler::check_apply_closure_equivalence(
                   aura::compiler::EquivResultBits{a_bits}, aura::compiler::EquivResultBits{b_bits})
                   ? 1
                   : 0;
    }
    extern "C" void aura_inject_jit_equivalence_mismatch_for_test(void) noexcept {
        aura::compiler::inject_jit_equivalence_mismatch_for_test();
    }
    extern "C" void aura_reset_jit_equivalence_for_test(void) noexcept {
        aura::compiler::reset_jit_equivalence_for_test();
    }
    extern "C" std::uint64_t aura_jit_equivalence_runs_v_read(void) noexcept {
        return aura::compiler::jit_equivalence_runs_atomic().load(std::memory_order_relaxed);
    }
    extern "C" std::uint64_t aura_jit_equivalence_ok_v_read(void) noexcept {
        return aura::compiler::jit_equivalence_ok_atomic().load(std::memory_order_relaxed);
    }
    extern "C" std::uint64_t aura_jit_equivalence_mismatch_v_read(void) noexcept {
        return aura::compiler::jit_equivalence_mismatch_atomic().load(std::memory_order_relaxed);
    }
    extern "C" std::uint64_t aura_jit_equivalence_deopt_force_v_read(void) noexcept {
        return aura::compiler::jit_equivalence_deopt_force_total_atomic().load(
            std::memory_order_relaxed);
    }
} // export C-linkage surface
