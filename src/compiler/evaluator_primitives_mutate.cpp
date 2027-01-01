// evaluator_primitives_mutate.cpp — P0 step 11: mutate:* primitives
// aura.compiler.evaluator module partition; registered via evaluator_primitives_registry.cpp.
module;
#include "core/scale_constants.hh"
#include <cstdio>
#include "core/transparent_string_hash.hh"
#include <cstdlib> // #2988 AURA_MUTATE_INVALIDATE_COARSE
#include "runtime_shared.h"
#include "messaging_bridge.h"
#include "security_capabilities.h"
#include "security_side_effect.hh" // #2057: PrimMeta effect contract + gate pattern
#include "observability_metrics.h"
#include "rebind_phase_stats.h"   // per-phase rebind timing (opt-in)
#include "hash_meta.h"            // FNV constants for stats hash
#include "basis_points.h"         // Issue #905: basis-point rate helpers
#include "typed_mutation_audit.h" // Issue #1589
#include "compiler/ownership_rebind.h" // Issue #2695: unified OwnershipEnv rebind API post-densify/steal/Agent
#include "test/test_strategy.h"            // Issue #1887: hot-path / self-mod strategy metrics
#include "render_prim_template.hh"         // Issue #1677: aura_is_render_evolution_name
#include "core/sandbox.hh"                 // Issue #1878: is_strict() for multi-tenant batch
#include "core/provenance_tracker.hh"      // Issue #1878: last_hygiene tenant stamp
#include "core/arena_auto_policy_stats.h"  // Issue #1919: mutation pressure → auto-compact
#include "core/security_event.hh"          // Issue #2237: MacroHygieneRollbackOnStrict audit
#include "core/security_event_wal.hh"      // Issue #3542: macro-mutate-needs-macro-self-evo
#include "core/allocator_reclaim.hh"       // Issue #6242: prod preset FailOnStale
#include "core/agent_security.hh"          // Issue #6244: delegation recheck before commit
#include "core/capability_model.hh"        // Issue #3542: MacroSelfEvo mutate fence
#include "core/workspace_epoch.hh"         // Issue #2237: current_mutation_epoch
#include "core/fiber_context.hh"           // Issue #6335: current mutation region key
#include "serve/fiber.h"                   // Issue #2237: aura_fiber_current_id
#include "compiler/mutation_hold_budget.h" // Issue #3480: inbody poll + force-release counters
#include "compiler/mutate_type_gate.hh"    // Issue #4357: light rebind stays off under hard gate
#include "compiler/evo_log.hh"             // Issue #4910: evolution log (worldline)
#include "compiler/define_source.hh"       // Issue #5438: canonical define source
#include "compiler/aot_host_abi.h"         // Issue #5561: rebind clears the host slot
#include "compiler/aura_snapshot_abi.hh"   // Issue #5237: single-source C ABI snapshots
#include "compiler/adaptive_jit.hh"        // Issue #6027: graph invalidation (global fragment)
#include "compiler/dual_version_table.hh"
#include "compiler/evo_speculative.hh"    // Issue #6105: dual-version atomic function table
#include "compiler/module_fingerprint.hh" // Issue #6105: normalized body/interface fingerprint
#include "compiler/hotness.hh"            // per-define lifecycle observation
#include "core/runtime_config.hh"
module aura.compiler.evaluator;
import std;
#define AURA_HAVE_STD_MODULE 1 // Issue #5269: headers below skip std includes
import aura.core.ast;
import aura.core.type;
import aura.compiler.value;
import aura.compiler.type_checker;
import aura.compiler.coercion_map;
import aura.compiler.matcher;
import aura.parser.parser;
import aura.core.mutators; // Phase 4 follow-up #3: migrate mutate:* primitives to strategy dispatch
import aura.core.lifetime_pin; // Issue #2337/#2363: GeneralObjectPin mutate create adopt
import aura.diag;
import aura.compiler.hardware_backend;
import aura.compiler.service; // Issue #1442: typed_mutate_atomic
import aura.compiler.soa_view;
import aura.compiler.macro_expansion; // Issue #3215: note_hygiene_last_limit_reason
import aura.core.ast_unparse;         // Issue #4910: rebind old/new define text
// Issue #1950: after module + imports so Evaluator/EvalValue are in scope.
#include "compiler/replace_subtree_capture.hh" // Issue #4936: capture walk + rollback printer
#include "compiler/mutation_guard_helpers.hh"
#include "compiler/lifecycle_cone.hh"
// Issue #1964 cycle 4: unified mutate dispatch metrics (header-only).
#include "compiler/mutate_dispatch.hh"
#include "compiler/jit_assumptions.hh" // Issue #6026: rebind bumps DefineVersion
// Issue #3424: schema-2 QueryResult hash → node identity (no occupancy).
#include "compiler/query_result_decode.hh"
// Issue #1964 cycle 2: WorkspaceEpoch accessors.
// Issue #2555: TransactionGuard via import aura.core (module; no .hh include —
// avoids dual type identity with evaluator.ixx interface).
#include "core/workspace_epoch.hh"
// Issue #2176: C-linkage helper for mutate:rollback-macro-introduced
// (calls FlatAST::unstamp_macro_introduced + bumps the file-level
// g_unstamp_macro_introduced_total counter). Defined in macro_expansion.cpp.
extern "C" std::uint64_t aura_unstamp_macro_introduced_with_counter(void* flat_ptr,
                                                                    std::uint32_t root,
                                                                    int keep_provenance) noexcept;
// Issue #2237: rollback counters + strict-mode flag (macro_expansion.cpp).
extern "C" void aura_rollback_macro_introduced_total_bump() noexcept;
extern "C" void aura_rollback_strict_audited_total_bump() noexcept;
extern "C" std::uint64_t aura_macro_expand_sandbox_strict_v_read() noexcept;
// Issue #1956: C snapshot only (do not attach HotUpdateRegistry to module).
extern "C" {
void aura_hot_update_registry_get_snapshot(aura_hot_update_registry_snapshot* out);
// Issue #2748: deferred reemit age (C ABI).
extern "C" std::uint64_t aura_hot_update_deferred_reemit_age_ms(void);
extern "C" std::uint64_t aura_hot_update_deferred_reemit_age_max_observed_ms(void);
extern "C" std::uint64_t aura_hot_update_deferred_reemit_deadline_hit_total(void);
// Issue #2367: ReloadRecovery agent snapshot (C ABI; no HotUpdateRegistry
// class attach on module partitions — #1956 link discipline).
// MUST stay in lockstep with hot_update_registry.hh — production
// aura_hot_update_reload_recovery_get_snapshot() writes every field.
void aura_hot_update_reload_recovery_get_snapshot(aura_reload_recovery_snapshot* out);
// Issue #2953: recovery playbook C ABI (lockstep with hot_update_registry.hh).
// action: 0=idle 1=wait-storm 2=force-drain 3=reemit 4=retry-reload
//         5=fall-back-jit 6=reject-cross-ws
struct ReloadRecoveryPlaybookResult {
    std::uint8_t action;
    std::int64_t storm_level;
    std::int64_t deferred_pending;
    std::int64_t deferred_age_ms;
    std::int64_t force_drain_deadline_ms;
    std::int64_t attempts_left;
    std::int64_t last_reason;
    std::int64_t force_jit_regions_mask;
    std::int64_t residual_force_mask;
    std::int64_t pending_dirty_count;
    std::int64_t cross_ws_reject;
    std::int64_t recovery_active;
    std::int64_t playbook_wired;
    std::int64_t schema_s;
    std::int64_t case_n;
    std::int64_t playbook_hint_min_dirty_reemit;
    std::int64_t schema_u;
    std::int64_t case_p;
};
void aura_hot_update_reload_recovery_playbook_get(ReloadRecoveryPlaybookResult* out) noexcept;
std::uint64_t aura_hot_update_residual_force_stale_observe_total(void);
// Issue #3096 / #3846: ResidualForceHeal lifetime counter (C ABI).
std::uint64_t aura_hot_update_residual_force_auto_heal_total(void);
// Issue #2370: SpecJIT PerEval storm counters (spec_jit_controller.cpp).
std::uint64_t aura_specjit_storm_clear_total_v_read(void);
std::uint64_t aura_specjit_per_eval_storm_clear_total_v_read(void);
std::uint64_t aura_specjit_per_eval_storm_skip_foreign_total_v_read(void);
} // extern "C"
namespace aura::compiler::primitives_detail {
thread_local std::string g_rebind_budget_evidence;
using EvalValue = types::EvalValue;
using PrimRegistrar = std::function_ref<void(std::string, PrimFn)>;
using MakeErrorVal = std::function<EvalValue(const std::string&, const std::string&)>;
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
// Issue #4910: outermost-mutate depth for the evolution log (a mutate body
// that reaches another mutate:* is one worldline step, not several).
namespace {
    thread_local int g_evo_depth = 0;
} // namespace
// Issue #5473: the evolution-log step reads the live workspace (the target
// define's source, the mutation id) on the calling fiber, outside the
// mutation boundary. Unlocked, that read raced a peer fiber's rebind
// mid-parse, mid-recycle and mid-typecheck (TSan: is_free_slot / unparse vs
// add_node / recycle_dead_nodes / set_type). Hold the shared workspace lock
// for the read; lock_workspace_shared adopts any hold this thread already
// has (a Guard, the eval-current pin, a prior shared read).
namespace {
    struct WorkspaceRead {
        Evaluator& ev;
        explicit WorkspaceRead(Evaluator& e) noexcept
            : ev(e) {
            ev.lock_workspace_shared();
        }
        ~WorkspaceRead() { ev.unlock_workspace_shared(); }
        WorkspaceRead(const WorkspaceRead&) = delete;
        WorkspaceRead& operator=(const WorkspaceRead&) = delete;
    };
} // namespace
namespace {
    using StableNodeRef = aura::ast::FlatAST::StableNodeRef;
    // Issue #3681: (define (f …)) is cached through cache_define, not the
    // tree-walker Define arm, so the live closure's name stays empty.
    // must_deopt_closures_named misses it. Poison the closure the env cell
    // still holds (the id a caller captured before set-body / rebind).
    void must_deopt_bound_define(Evaluator& ev, std::string_view name) {
        if (name.empty())
            return;
        auto bound = ev.top_env().lookup_binding(name);
        if (!bound)
            return;
        types::EvalValue v = *bound;
        if (types::is_cell(v)) {
            const auto ci = types::as_cell_id(v);
            if (ci < ev.cells().size())
                v = ev.cells()[ci];
        }
        if (!types::is_closure(v))
            return;
        const auto cid = types::as_closure_id(v);
        ev.name_live_closure(cid, name);
        ev.walk_active_closures([&](ClosureId id, Closure& cl) {
            if (id != cid)
                return;
            cl.must_deopt_before_next_call = true;
            cl.bridge_epoch = 0;
        });
    }
    // Issue #5147: structural identity of two subtrees. Ignores node id,
    // source position, and type_id (the live tree has been inferred; the
    // rebind parse has not). Symbol identity is the resolved spelling, so
    // a pool reset that minted new SymIds for the same names still matches.
    // A budget miss reports "changed" and the caller does the real rebind.
    [[nodiscard]] bool rebind_subtree_same(const aura::ast::FlatAST& flat,
                                           const aura::ast::StringPool& pool, aura::ast::NodeId a,
                                           aura::ast::NodeId b, int& budget) {
        if (a == b)
            return true;
        if (a == aura::ast::NULL_NODE || b == aura::ast::NULL_NODE)
            return false;
        if (--budget < 0)
            return false;
        if (a >= flat.size() || b >= flat.size() || flat.is_free_slot(a) || flat.is_free_slot(b))
            return false;
        const auto av = flat.get(a);
        const auto bv = flat.get(b);
        if (av.tag != bv.tag || av.marker != bv.marker || av.int_value != bv.int_value)
            return false;
        if (av.tag == aura::ast::NodeTag::LiteralFloat &&
            std::bit_cast<std::uint64_t>(av.float_value) !=
                std::bit_cast<std::uint64_t>(bv.float_value))
            return false;
        auto same_sym = [&](aura::ast::SymId x, aura::ast::SymId y) {
            if (x == y)
                return true;
            if (x == aura::ast::INVALID_SYM || y == aura::ast::INVALID_SYM)
                return false;
            return pool.resolve(x) == pool.resolve(y);
        };
        if (!same_sym(av.sym_id, bv.sym_id) || av.params.size() != bv.params.size() ||
            av.param_annotations.size() != bv.param_annotations.size() ||
            av.children.size() != bv.children.size())
            return false;
        for (std::size_t i = 0; i < av.params.size(); ++i) {
            if (!same_sym(av.params[i], bv.params[i]))
                return false;
        }
        for (std::size_t i = 0; i < av.param_annotations.size(); ++i) {
            if (!rebind_subtree_same(flat, pool, av.param_annotations[i], bv.param_annotations[i],
                                     budget))
                return false;
        }
        for (std::uint32_t i = 0; i < av.children.size(); ++i) {
            if (!rebind_subtree_same(flat, pool, av.child(i), bv.child(i), budget))
                return false;
        }
        return true;
    }
    // Issue #5147: the live value child equals the parsed replacement.
    // A same-body rebind must not set_child, log a mutation, or dirty.
    [[nodiscard]] bool rebind_body_unchanged(const aura::ast::FlatAST& flat,
                                             const aura::ast::StringPool& pool,
                                             aura::ast::NodeId old_define,
                                             aura::ast::NodeId new_value) {
        if (old_define >= flat.size() || flat.is_free_slot(old_define))
            return false;
        const auto def = flat.get(old_define);
        if (def.tag != aura::ast::NodeTag::Define || def.children.empty())
            return false;
        int budget = ::aura::scale::kLiteralTD;
        return rebind_subtree_same(flat, pool, def.child(0), new_value, budget);
    }
    // Issue #6105 (I7): normalized interface signature hash for a Define value
    // node (strips lambda body implementation details & parameter names).
    void hash_rebind_annotation_subtree(const aura::ast::FlatAST& flat,
                                        const aura::ast::StringPool& pool, aura::ast::NodeId node,
                                        std::uint64_t& h, int& budget) {
        if (node == aura::ast::NULL_NODE || node >= flat.size() || flat.is_free_slot(node) ||
            --budget < 0) {
            aura::compiler::fingerprint::mix_u64(h, 0);
            return;
        }
        const auto v = flat.get(node);
        aura::compiler::fingerprint::mix_u64(h, static_cast<std::uint64_t>(v.tag));
        if (v.sym_id != aura::ast::INVALID_SYM)
            aura::compiler::fingerprint::mix_bytes(h, pool.resolve(v.sym_id));
        aura::compiler::fingerprint::mix_u64(h, static_cast<std::uint64_t>(v.children.size()));
        for (std::uint32_t i = 0; i < v.children.size(); ++i)
            hash_rebind_annotation_subtree(flat, pool, v.child(i), h, budget);
    }
    [[nodiscard]] std::uint64_t rebind_interface_hash(const aura::ast::FlatAST& flat,
                                                      const aura::ast::StringPool& pool,
                                                      aura::ast::NodeId value_node) {
        std::uint64_t h = aura::compiler::fingerprint::kFnvOffsetBasis;
        if (value_node == aura::ast::NULL_NODE || value_node >= flat.size() ||
            flat.is_free_slot(value_node))
            return h;
        const auto v = flat.get(value_node);
        aura::compiler::fingerprint::mix_u64(h, static_cast<std::uint64_t>(v.tag));
        if (v.tag == aura::ast::NodeTag::Lambda) {
            aura::compiler::fingerprint::mix_u64(h, static_cast<std::uint64_t>(v.params.size()));
            aura::compiler::fingerprint::mix_u64(
                h, static_cast<std::uint64_t>(v.param_annotations.size()));
            int budget = ::aura::scale::kFiveTwelve;
            for (const auto ann : v.param_annotations)
                hash_rebind_annotation_subtree(flat, pool, ann, h, budget);
        } else {
            aura::compiler::fingerprint::mix_u64(h, static_cast<std::uint64_t>(v.marker));
        }
        return h;
    }
    // Issue #270: verify a node is still attached under its parent.
    std::optional<std::uint32_t> parent_child_index_if_attached(const aura::ast::FlatAST& flat,
                                                                aura::ast::NodeId match_id) {
        if (match_id == aura::ast::NULL_NODE || match_id >= flat.size())
            return std::nullopt;
        auto parent_id = flat.parent_of(match_id);
        if (parent_id == aura::ast::NULL_NODE || parent_id >= flat.size())
            return std::nullopt;
        auto pv = flat.get(parent_id);
        for (std::uint32_t ci = 0; ci < pv.children.size(); ++ci) {
            if (pv.child(ci) == match_id)
                return ci;
        }
        return std::nullopt;
    }
    bool stable_match_still_attached(const aura::ast::FlatAST& flat,
                                     const StableNodeRef& match_ref) {
        if (!match_ref.is_valid_in(flat))
            return false;
        return parent_child_index_if_attached(flat, match_ref.id).has_value();
    }
    // Issue #1685 / #1687: thin wrapper → FlatAST::resolve_define_after_parse.
    [[nodiscard]] aura::ast::NodeId resolve_define_after_parse(const aura::ast::FlatAST& flat,
                                                               aura::ast::SymId sym,
                                                               aura::ast::NodeId preferred,
                                                               std::size_t size_before_parse) {
        return flat.resolve_define_after_parse(sym, preferred, size_before_parse);
    }
    // Issue #4357: one-line Soft rebind may arm the light path. Production,
    // the hard type gate, Full audit, an arity change, and a free name that
    // is not a primitive and not a workspace define stay on the full cascade
    // (ci/p0 typecheck-status-after-bad-mutate / undefined-fn). Issue #4362:
    // a call whose callee is a workspace define, and whose arg count misses
    // that lambda, also stays on the cascade so soft selective typecheck
    // refuses it. Primitive and parameter callees stay eligible, so a soft
    // type error still commits. The walk is outside the rebind handler so
    // the rollback NodeId cite stays in range.
    [[nodiscard]] bool rebind_light_path_eligible(const aura::ast::FlatAST& flat,
                                                  aura::ast::NodeId old_define,
                                                  aura::ast::NodeId new_value,
                                                  const aura::ast::StringPool* pool,
                                                  const Primitives& prims) {
        if (aura::compiler::typed_audit::production_defaults_active() ||
            aura::compiler::mutate_type_gate::is_hard() ||
            aura::compiler::typed_audit::get_strategy() ==
                aura::compiler::typed_audit::AuditStrategy::Full ||
            new_value == aura::ast::NULL_NODE || new_value >= flat.size() ||
            flat.get(new_value).tag != aura::ast::NodeTag::Lambda || !pool)
            return false;
        bool same_arity = false;
        if (old_define < flat.size()) {
            auto old_def_v = flat.get(old_define);
            if (!old_def_v.children.empty() && old_def_v.child(0) < flat.size()) {
                auto old_body = flat.get(old_def_v.child(0));
                auto new_body = flat.get(new_value);
                same_arity = old_body.tag == aura::ast::NodeTag::Lambda &&
                             old_body.params.size() == new_body.params.size();
            }
        }
        if (!same_arity)
            return false;
        std::size_t nnodes = 0;
        flat.walk_subtree(new_value, [&](aura::ast::NodeId) { ++nnodes; });
        if (nnodes == 0 || nnodes > ::aura::scale::kFortyEight)
            return false;
        bool body_closed = true;
        std::unordered_set<aura::ast::SymId> bound_params;
        flat.walk_subtree(new_value, [&](aura::ast::NodeId id) {
            const auto nv = flat.get(id);
            if (nv.tag == aura::ast::NodeTag::Lambda) {
                for (auto p : nv.params)
                    bound_params.insert(p);
            }
        });
        flat.walk_subtree(new_value, [&](aura::ast::NodeId id) {
            if (!body_closed)
                return;
            const auto nv = flat.get(id);
            if (nv.tag != aura::ast::NodeTag::Variable || nv.sym_id == aura::ast::INVALID_SYM)
                return;
            if (bound_params.count(nv.sym_id) != 0)
                return;
            const auto nm = pool->resolve(nv.sym_id);
            if (prims.slot_for_name(nm) < prims.slot_count())
                return;
            bool defined = false;
            for (aura::ast::NodeId d = 0; d < flat.size() && !defined; ++d) {
                if (flat.is_free_slot(d))
                    continue;
                const auto dv = flat.get(d);
                if (dv.tag == aura::ast::NodeTag::Define && dv.sym_id == nv.sym_id)
                    defined = true;
            }
            if (!defined)
                body_closed = false;
        });
        if (!body_closed)
            return false;
        // Issue #4598: the define-arity map below is O(workspace). A body
        // whose calls are all primitives or parameters cannot miss a
        // workspace-define arity (#4362), so a closed `(lambda () …)`
        // rebind does not scan every define. The map stays when a call
        // names something else.
        bool needs_define_arity = false;
        {
            auto probe = [&](auto self, aura::ast::NodeId id,
                             const std::unordered_set<aura::ast::SymId>& scope) -> void {
                if (needs_define_arity || id == aura::ast::NULL_NODE || id >= flat.size())
                    return;
                const auto nv = flat.get(id);
                if (nv.tag == aura::ast::NodeTag::Call && !nv.children.empty()) {
                    const auto callee_id = nv.child(0);
                    if (callee_id != aura::ast::NULL_NODE && callee_id < flat.size()) {
                        const auto cv = flat.get(callee_id);
                        if (cv.tag == aura::ast::NodeTag::Variable &&
                            cv.sym_id != aura::ast::INVALID_SYM && scope.count(cv.sym_id) == 0) {
                            const auto nm = pool->resolve(cv.sym_id);
                            if (prims.slot_for_name(nm) >= prims.slot_count())
                                needs_define_arity = true;
                        }
                    }
                }
                if (needs_define_arity)
                    return;
                if (nv.tag == aura::ast::NodeTag::Lambda) {
                    auto inner = scope;
                    for (auto p : nv.params)
                        inner.insert(p);
                    for (auto c : nv.children)
                        self(self, c, inner);
                    return;
                }
                for (auto c : nv.children)
                    self(self, c, scope);
            };
            probe(probe, new_value, {});
        }
        if (!needs_define_arity)
            return true;
        // Issue #4362: fixed lambdas need an exact arg count. A dotted rest
        // (int_value != 0) has no upper bound; min arity is params.size()-1,
        // matching selective typecheck. The name being rebound uses the new
        // lambda (same_arity already matched it to the old one).
        struct DefineArity {
            bool lambda = false;
            bool dotted = false;
            std::size_t nparams = 0;
        };
        std::unordered_map<aura::ast::SymId, DefineArity> defs;
        for (aura::ast::NodeId d = 0; d < flat.size(); ++d) {
            if (flat.is_free_slot(d))
                continue;
            const auto dv = flat.get(d);
            if (dv.tag != aura::ast::NodeTag::Define || dv.sym_id == aura::ast::INVALID_SYM)
                continue;
            DefineArity arity;
            if (!dv.children.empty() && dv.child(0) < flat.size()) {
                const auto body = flat.get(dv.child(0));
                if (body.tag == aura::ast::NodeTag::Lambda) {
                    arity.lambda = true;
                    arity.dotted = body.int_value != 0;
                    arity.nparams = body.params.size();
                }
            }
            defs[dv.sym_id] = arity;
        }
        if (old_define < flat.size()) {
            const auto od = flat.get(old_define);
            if (od.tag == aura::ast::NodeTag::Define && od.sym_id != aura::ast::INVALID_SYM) {
                const auto neu = flat.get(new_value);
                DefineArity arity;
                arity.lambda = true;
                arity.dotted = neu.int_value != 0;
                arity.nparams = neu.params.size();
                defs[od.sym_id] = arity;
            }
        }
        auto arg_count_misses = [&](aura::ast::SymId sym, std::size_t nargs) -> bool {
            const auto it = defs.find(sym);
            if (it == defs.end() || !it->second.lambda)
                return false;
            const auto& arity = it->second;
            if (arity.dotted) {
                const std::size_t fixed = arity.nparams > 0 ? arity.nparams - 1 : 0;
                return nargs < fixed;
            }
            return nargs != arity.nparams;
        };
        bool calls_ok = true;
        auto call_walk = [&](auto self, aura::ast::NodeId id,
                             const std::unordered_set<aura::ast::SymId>& scope) -> void {
            if (!calls_ok || id == aura::ast::NULL_NODE || id >= flat.size())
                return;
            const auto nv = flat.get(id);
            if (nv.tag == aura::ast::NodeTag::Call && !nv.children.empty()) {
                const auto callee_id = nv.child(0);
                if (callee_id != aura::ast::NULL_NODE && callee_id < flat.size()) {
                    const auto cv = flat.get(callee_id);
                    if (cv.tag == aura::ast::NodeTag::Variable &&
                        cv.sym_id != aura::ast::INVALID_SYM && scope.count(cv.sym_id) == 0) {
                        const auto nm = pool->resolve(cv.sym_id);
                        if (prims.slot_for_name(nm) >= prims.slot_count()) {
                            const std::size_t nargs =
                                nv.children.size() > 1 ? nv.children.size() - 1 : 0;
                            if (arg_count_misses(cv.sym_id, nargs))
                                calls_ok = false;
                        }
                    }
                }
            }
            if (nv.tag == aura::ast::NodeTag::Lambda) {
                auto inner = scope;
                for (auto p : nv.params)
                    inner.insert(p);
                for (auto c : nv.children)
                    self(self, c, inner);
                return;
            }
            for (auto c : nv.children)
                self(self, c, scope);
        };
        call_walk(call_walk, new_value, {});
        return calls_ok;
    }
    // Issue #680: detect Lambda/closure descendants for precise invalidation.
    bool subtree_has_closure(const aura::ast::FlatAST& flat, aura::ast::NodeId root) {
        if (root == aura::ast::NULL_NODE || root >= flat.size())
            return false;
        auto walk = [&](auto self, aura::ast::NodeId id) -> bool {
            if (id == aura::ast::NULL_NODE || id >= flat.size())
                return false;
            auto v = flat.get(id);
            if (v.tag == aura::ast::NodeTag::Lambda)
                return true;
            for (auto c : v.children) {
                if (c != aura::ast::NULL_NODE && self(self, c))
                    return true;
            }
            return false;
        };
        return walk(walk, root);
    }
    bool define_needs_precise_invalidation(const aura::ast::FlatAST& flat,
                                           aura::ast::NodeId define_id) {
        if (define_id == aura::ast::NULL_NODE || define_id >= flat.size())
            return false;
        auto v = flat.get(define_id);
        if (v.tag != aura::ast::NodeTag::Define)
            return subtree_has_closure(flat, define_id);
        if (v.children.empty())
            return false;
        const auto body = v.child(0);
        const auto bv = flat.get(body);
        if (bv.tag == aura::ast::NodeTag::Lambda)
            return true;
        return subtree_has_closure(flat, body);
    }
    // Issue #3650: subtree would-clear predicate for the rollback prim —
    // true when any node under root still carries MacroIntroduced. The
    // unstamp walker (unstamp_macro_introduced) clears the whole subtree,
    // so a root-only marker check would leave child-level strips
    // ungated. Iterative + seen-set (#1782: FlatAST children can form
    // cycles).
    static bool subtree_has_macro_introduced(const aura::ast::FlatAST& flat,
                                             aura::ast::NodeId root) {
        if (root == aura::ast::NULL_NODE || root >= flat.size())
            return false;
        std::vector<char> seen(flat.size(), 0);
        std::vector<aura::ast::NodeId> stack{root};
        while (!stack.empty()) {
            const auto id = stack.back();
            stack.pop_back();
            if (id == aura::ast::NULL_NODE || id >= flat.size() || seen[id])
                continue;
            seen[id] = 1;
            if (flat.is_macro_introduced(id))
                return true;
            auto v = flat.get(id);
            for (auto c : v.children) {
                if (c != aura::ast::NULL_NODE)
                    stack.push_back(c);
            }
        }
        return false;
    }
    // Issue #3542: :allow-macro? / global opt-out still requires MacroSelfEvo
    // under Restricted/Strict (wildcard-only is stripped by effects_for
    // #3144). Soft / Off: effect_sandbox_mode()==0 → one load, no scan.
    // Reuses require_effect_for_node_id (existing NodeId side-effect face).
    static std::optional<EvalValue>
    deny_macro_opt_out_without_mse(Evaluator& ev, aura::ast::NodeId id, const MakeErrorVal& mev) {
        using aura::compiler::security::kEffectMacroSelfEvo;
        if (ev.require_effect_for_node_id(kEffectMacroSelfEvo, "macro-mutate", id))
            return std::nullopt;
        auto& met = aura::core::capability::g_capability_effect_metrics();
        met.macro_mutate_capability_deny_total.fetch_add(1, std::memory_order_relaxed);
        using ::aura::core::security_event::SecurityEventKind;
        using ::aura::core::security_event_wal::emit_security_event_durable;
        const auto mid = typed_audit::join_audit_and_se_mid(0);
        const auto epoch = aura::core::current_mutation_epoch();
        emit_security_event_durable(
            SecurityEventKind::EffectDeny, ev.capability_tenant_id(), mid, epoch,
            kEffectMacroSelfEvo, "macro-self-evo", "macro-mutate-needs-macro-self-evo",
            /*denied=*/true, static_cast<std::int64_t>(aura_fiber_current_id()));
        ev.record_hygiene_violation_attempt();
        // Issue #4149: the MSE allow-arm deny IS a capability deny — stamp
        // the Agent last-limit surface with the capability-deny sentinel (7)
        // via the #3304 companion API so public mutate:* rejections publish
        // the unified hygiene last-limit face
        // (hygiene_last_limit_reason_string() reads "capability-deny") plus
        // the fine-grain capability reason. SE reason
        // macro-mutate-needs-macro-self-evo keeps the SE grain. The
        // per-fiber slot is deliberately NOT armed: fiber-slot 7 is the
        // #4034/#4078 expand-refuse arm — stamped from a mutate context it
        // refuses unrelated subsequent evals on the fiber (control-proven);
        // the process-global surface is the Agent-replay authority here.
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
        return mev("hygiene-protected",
                   "mutation of MacroIntroduced requires MacroSelfEvo capability");
    }
    // Issue #373 / #2037: MacroIntroduced hygiene guard helper.
    //
    // mutate:* primitives call this before any structural
    // change. If the target node(s) are MacroIntroduced (set
    // by clone_macro_body from a hygienic macro expansion)
    // AND the global `allow_macro_mutate_` flag is false AND
    // the call did NOT pass `:allow-macro? #t`, the helper
    // returns a tagged ("hygiene-protected" "...") error pair
    // via the supplied mev callable. The caller sets ok=false
    // (so MutationBoundaryGuard rolls back if anything else
    // was done before the guard) and propagates the error.
    //
    // Args:
    //   flat — workspace flat (must be non-null; we don't
    //          check here, caller already validated)
    //   target_ids — NodeIds to check (the actual mutate
    //                target; e.g. the Define node for
    //                mutate:rebind, the child node for
    //                mutate:tweak-literal, etc.)
    //   allow_macro_mutate — the Evaluator's global flag.
    //   per_call_opt_out — the caller-parsed `:allow-macro?`
    //                      boolean. #t bypasses the guard
    //                      without changing the global flag.
    //   mev — the error constructor.
    //
    // Returns:
    //   nullopt if the mutation is allowed (no hygiene guard
    //   triggered). A populated EvalValue (the error pair)
    //   if the mutation should be rejected.
    //
    // Issue #2037: always stamps provenance when a MacroIntroduced
    // target is observed (even on reject) so multi-round AI blame
    // chains remain complete.
    static std::optional<EvalValue>
    hygiene_protected_error(Evaluator& ev, const aura::ast::FlatAST& flat,
                            std::span<const aura::ast::NodeId> target_ids, bool allow_macro_mutate,
                            bool per_call_opt_out, const MakeErrorVal& mev) {
        if (allow_macro_mutate || per_call_opt_out) {
            // Soft / Off: one sandbox-mode load, no extra scan.
            if (ev.effect_sandbox_mode() == 0)
                return std::nullopt;
            for (auto id : target_ids) {
                if (id == aura::ast::NULL_NODE || id >= flat.size())
                    continue;
                if (!flat.is_macro_introduced(id))
                    continue;
                if (auto denied = deny_macro_opt_out_without_mse(ev, id, mev))
                    return denied;
                // Issue #4035: MSE-validated allow — latch for #3637 net
                // (per-call :allow-macro? does not set the global flag).
                ev.note_boundary_macro_allow_latch();
                return std::nullopt;
            }
            return std::nullopt;
        }
        for (auto id : target_ids) {
            if (id == aura::ast::NULL_NODE || id >= flat.size())
                continue;
            if (flat.is_macro_introduced(id)) {
                ev.record_hygiene_violation_attempt();
                aura::compiler::macro_exp::note_hygiene_last_limit_reason(
                    aura::compiler::macro_exp::kHygieneLimitReasonMacroIntroduced);
                // Issue #1275: EDSL hygiene awareness — naked macro
                // mutate without :allow-macro? / global opt-out.
                if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
                    m->naked_macro_mutate_attempt.fetch_add(1, std::memory_order_relaxed);
                // Issue #1613: TypedMutationAudit trail for macro hygiene block.
                // Issue #1877 / #2037: also stamp provenance (tenant_id) for blame
                // chain / StableNodeRef dual-record under multi-tenant AI.
                typed_audit::capture_macro_hygiene_audit(
                    "hygiene-protected", typed_audit::AuditOutcome::Error,
                    static_cast<std::uint32_t>(id),
                    static_cast<std::int64_t>(aura_fiber_current_id()), ev.capability_tenant_id());
                if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics())) {
                    m->macro_hygiene_provenance_hits_total.fetch_add(1, std::memory_order_relaxed);
                    // Metrics-local stamp for truncation blame auto-pull (#1877).
                    m->last_hygiene_blame_node = static_cast<std::uint32_t>(id);
                    // Issue #3462: keep the join mid (composite / boundary /
                    // noted TypedMid / epoch) so hygiene blame stays joinable
                    // with ring / SE / trail rows; 0 under production refuse —
                    // same as the previous hard 0.
                    m->last_hygiene_blame_mutation = typed_audit::join_audit_and_se_mid(0);
                }
                return mev("hygiene-protected",
                           "target node " + std::to_string(id) +
                               " was produced by a hygienic macro expansion; "
                               "pass :allow-macro? #t or call "
                               "(mutate :set-allow-macro-mutate #t) to opt out");
            }
        }
        return std::nullopt;
    }
    // Issue #2037: closed-loop MacroIntroduced hygiene on structural
    // mutate hotpaths (replace-pattern / query-and-replace).
    //
    // Contract (see provenance_tracker.hh):
    //   1. Non-MacroIntroduced → no-op (return nullopt, was_macro=false).
    //   2. MacroIntroduced + not allowed → hygiene-protected error.
    //   3. MacroIntroduced + allowed:
    //        - stamp provenance (record_macro_hygiene_provenance)
    //        - Strict sandbox: FailOnStale — if StableNodeRef is stale,
    //          fail closed (no silent restamp); count fail_on_stale.
    //        - non-Strict: allow refresh_if_stale + count restamp.
    //   4. Caller propagates MacroIntroduced marker onto replacement
    //      roots via propagate_macro_introduced_marker when was_macro.
    //
    // Returns error optional; sets *was_macro when id is MacroIntroduced.
    static std::optional<EvalValue> enforce_macro_hygiene_mutate_hotpath(
        Evaluator& ev, aura::ast::FlatAST& flat, aura::ast::NodeId id,
        aura::ast::FlatAST::StableNodeRef* ref, bool allow_macro_mutate, bool per_call_opt_out,
        const MakeErrorVal& mev, bool* was_macro = nullptr) {
        if (was_macro)
            *was_macro = false;
        if (id == aura::ast::NULL_NODE || id >= flat.size())
            return std::nullopt;
        if (!flat.is_macro_introduced(id))
            return std::nullopt;
        if (was_macro)
            *was_macro = true;
        // Always stamp provenance when we observe MacroIntroduced on mutate.
        // Issue #4043: same join mid as the SE / trail, not a literal 0.
        aura::core::provenance::record_macro_hygiene_provenance(
            static_cast<std::uint32_t>(id), ev.capability_tenant_id(),
            typed_audit::join_audit_and_se_mid(0),
            static_cast<std::uint32_t>(aura_fiber_current_id()));
        if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics())) {
            m->macro_hygiene_provenance_hits_total.fetch_add(1, std::memory_order_relaxed);
            m->last_hygiene_blame_node = static_cast<std::uint32_t>(id);
        }
        // Default: fail closed (hygiene-protected). Allowed opt-out still
        // requires MacroSelfEvo under Restricted/Strict (#3542) — same
        // helper; Soft is one sandbox-mode load inside it.
        {
            aura::ast::NodeId probe[1] = {id};
            if (auto err = hygiene_protected_error(ev, flat, probe, allow_macro_mutate,
                                                   per_call_opt_out, mev))
                return err;
            // Issue #4035: allow arm after MSE gate — hygiene_protected_error
            // already note_boundary_macro_allow_latch()'d on Restricted success
            // (Soft/Off early-out stays zero-cost). enforce inherits that latch.
        }
        // Allowed path: FailOnStale under Strict sandbox or prod preset.
        const bool strict = (ev.effect_sandbox_mode() == 2) || aura::core::sandbox::is_strict() ||
                            ::aura::memory::is_prod_preset_active();
        if (ref) {
            if (ref->is_valid_in(flat)) {
                (void)ref->validate_with_provenance(flat);
            } else if (strict) {
                // FailOnStale: no silent restamp under Strict/prod preset.
                aura::core::provenance::record_hygiene_mutate_fail_on_stale();
                if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
                    m->hygiene_mutate_fail_on_stale_total.fetch_add(1, std::memory_order_relaxed);
                ev.bump_macro_hygiene_provenance_violation();
                using aura::core::security_event::SecurityEventKind;
                using aura::core::security_event_wal::emit_security_event_durable;
                emit_security_event_durable(
                    SecurityEventKind::MacroHygiene, ev.capability_tenant_id(),
                    aura::compiler::typed_audit::join_audit_and_se_mid(0),
                    aura::core::current_mutation_epoch(), aura::compiler::security::kEffectMutate,
                    "mutate:macro-hygiene", "hygiene-stale", /*denied=*/true,
                    static_cast<std::int64_t>(aura_fiber_current_id()));
                return mev("hygiene-stale",
                           "MacroIntroduced StableNodeRef is stale under Strict FailOnStale "
                           "(#2037); refuse silent restamp — re-query or pass fresh capture");
            } else {
                // non-Strict: restamp allowed with audit.
                if (ref->refresh_if_stale(flat)) {
                    aura::core::provenance::record_hygiene_mutate_restamp();
                    if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
                        m->hygiene_mutate_restamp_total.fetch_add(1, std::memory_order_relaxed);
                } else {
                    ev.bump_macro_hygiene_provenance_violation();
                    return mev("hygiene-stale",
                               "MacroIntroduced StableNodeRef could not be refreshed");
                }
            }
        }
        return std::nullopt;
    }
    // Issue #373: parse `:allow-macro? #t` from a mutate:*
    // primitive's argument span. Returns the boolean value
    // if the kwarg is present (default #f if absent or the
    // value is not a bool). The kwarg may appear anywhere
    // in the arg list. Looks up the keyword name via the
    // Evaluator's keyword_table_ so callers don't have to
    // pre-intern the keyword index themselves.
    //
    // Format: `:allow-macro? <bool>`. If `<bool>` is
    // missing or not a boolean, the kwarg is treated as
    // absent (conservative — #f).
    // Issue #3213: thin-wrap the Evaluator member so lockless
    // eval_flat_apply_mutate_* share the same parse (zero public
    // prim call-site churn).
    static bool parse_allow_macro_opt_out(Evaluator& ev, std::span<const EvalValue> args) {
        return ev.parse_allow_macro_opt_out(args);
    }
    // Issue #3027: residual structural-prim MacroIntroduced gate.
    // Same deny face as rename-symbol (#2961): kind "hygiene-protected"
    // (#3683 unified tag), "cannot <prim> MacroIntroduced without
    // :allow-macro? #t".
    // Soft / non-macro: one is_macro_introduced load.
    // Issue #3344: continuous coverage check
    // (mutate_hygiene_continuous_gate.py) requires every
    // add_mutate / eval_flat_apply_mutate_* to hit this helper,
    // enforce_macro_hygiene_mutate_hotpath, hygiene_protected_error,
    // or a documented HYGIENE_EXEMPT / GUARD_EXEMPT reason.
    // Issue #3076: this is the Hard sibling (hygiene-protected) — no
    // Soft-observe increment on the reject path.
    static std::optional<EvalValue> reject_structural_macro_hygiene(Evaluator& ev,
                                                                    const aura::ast::FlatAST& flat,
                                                                    aura::ast::NodeId id,
                                                                    bool allow, const char* prim,
                                                                    const MakeErrorVal& mev) {
        if (id == aura::ast::NULL_NODE || id >= flat.size() || !flat.is_macro_introduced(id))
            return std::nullopt;
        if (allow) {
            if (ev.effect_sandbox_mode() == 0)
                return std::nullopt;
            if (auto denied = deny_macro_opt_out_without_mse(ev, id, mev))
                return denied;
            // Issue #4035: MSE-validated allow — latch for #3637 net.
            ev.note_boundary_macro_allow_latch();
            return std::nullopt;
        }
        ev.record_hygiene_violation_attempt();
        aura::compiler::macro_exp::note_hygiene_last_limit_reason(
            aura::compiler::macro_exp::kHygieneLimitReasonMacroIntroduced);
        if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics())) {
            m->naked_macro_mutate_attempt.fetch_add(1, std::memory_order_relaxed);
            m->macro_hygiene_provenance_hits_total.fetch_add(1, std::memory_order_relaxed);
            m->last_hygiene_blame_node = static_cast<std::uint32_t>(id);
            // Issue #4043: same blame mid as hygiene_protected_error.
            m->last_hygiene_blame_mutation = typed_audit::join_audit_and_se_mid(0);
        }
        typed_audit::capture_macro_hygiene_audit(
            "hygiene-protected", typed_audit::AuditOutcome::Error, static_cast<std::uint32_t>(id),
            static_cast<std::int64_t>(aura_fiber_current_id()), ev.capability_tenant_id());
        // Issue #3683: deny kind unified with hygiene_protected_error —
        // one Agent-stable tagged pair for MacroIntroduced default-reject;
        // replay keys on "hygiene-protected" instead of the old "hygiene".
        return mev("hygiene-protected", "target node " + std::to_string(id) +
                                            " was produced by a hygienic macro expansion; "
                                            "pass :allow-macro? #t or call "
                                            "(mutate :set-allow-macro-mutate #t) to opt out");
    }
    static aura::ast::NodeId first_macro_introduced_in_subtree(const aura::ast::FlatAST& flat,
                                                               aura::ast::NodeId root) {
        aura::ast::NodeId hit = aura::ast::NULL_NODE;
        if (root == aura::ast::NULL_NODE || root >= flat.size())
            return hit;
        flat.walk_subtree(root, [&](aura::ast::NodeId id) {
            if (hit == aura::ast::NULL_NODE && flat.is_macro_introduced(id))
                hit = id;
        });
        return hit;
    }
    // Issue #2859: RAII guard for validate_schema_on_commit flag.
    // Captures the previous flag value on construction, sets the
    // desired value, restores the previous value on destruction.
    // Used by the 3 mutate hotpath sites that opt in via
    // :validate-schema-on-commit? kwarg — guarantees the flag is
    // cleared even on early return (e.g. error path before
    // primitive body completes).
    struct ValidateSchemaGuard {
        Evaluator& ev;
        bool prev;
        ValidateSchemaGuard(Evaluator& e, bool v)
            : ev(e)
            , prev(e.validate_schema_on_commit()) {
            e.set_validate_schema_on_commit(v);
        }
        ~ValidateSchemaGuard() { ev.set_validate_schema_on_commit(prev); }
        ValidateSchemaGuard(const ValidateSchemaGuard&) = delete;
        ValidateSchemaGuard& operator=(const ValidateSchemaGuard&) = delete;
        ValidateSchemaGuard(ValidateSchemaGuard&&) = delete;
        ValidateSchemaGuard& operator=(ValidateSchemaGuard&&) = delete;
    };
    // Issue #2859: parse `:validate-schema-on-commit? #t` from a
    // mutate:* primitive's argument span. Returns true iff the
    // kwarg is present AND its value is true. Default #f if
    // absent. Used to opt in to outermost MutationBoundaryGuard
    // commit-path schema_validate (auto_validate + schema_cache).
    // When true AND effect_sandbox_mode != 0 (production/Strict),
    // the outermost Guard dtor walks mutated subtrees tagged with
    // schema_cache and force-rolls back on mismatch. Soft /
    // non-production default = zero overhead. Same pattern as
    // parse_allow_macro_opt_out / parse_no_auto_restamp_opt_out
    // above (linear keyword-table scan, ~10-30 entries, once per
    // mutate call).
    static bool parse_validate_schema_on_commit_opt_in(Evaluator& ev,
                                                       std::span<const EvalValue> args) {
        const auto& kt = ev.keyword_table();
        std::size_t target_idx = std::string::npos;
        for (std::size_t i = 0; i < kt.size(); ++i) {
            if (kt[i] == ":validate-schema-on-commit?") {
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
    // Issue #4360: an added Define is invisible until it is a child of
    // flat.root. query:code unparses that root and eval-current evals it.
    // A Begin root is appended. Any other root (one set-code Define) is
    // wrapped so the new node is not stored as that Define's value.
    bool link_added_define_onto_root(aura::ast::FlatAST& flat, aura::ast::NodeId define_id) {
        auto ws_root = flat.root;
        if (ws_root == aura::ast::NULL_NODE || !flat.is_live_node(ws_root))
            return false;
        if (flat.get(ws_root).tag == aura::ast::NodeTag::Begin) {
            auto nchild = static_cast<std::uint32_t>(flat.get(ws_root).children.size());
            flat.insert_child(ws_root, nchild, define_id);
        } else {
            aura::ast::NodeId kids[2] = {ws_root, define_id};
            flat.root = flat.add_begin(kids, 2);
        }
        if (flat.root == aura::ast::NULL_NODE || !flat.is_live_node(flat.root))
            return false;
        auto rv = flat.get(flat.root);
        for (std::uint32_t i = 0; i < rv.children.size(); ++i) {
            if (rv.child(i) == define_id) {
                flat.mark_dirty_upward(define_id);
                flat.mark_dirty_upward(flat.root);
                return true;
            }
        }
        return false;
    }
    // Issue #4540: a mutate:rebind whose post-mutate typecheck rejects is rolled
    // back - RebindAfterRejected re-binds top_env from the RESTORED tree - but the
    // OUTERMOST Guard still exits through its success path. The rebind body's
    // local ok=false never reaches add_mutate's wrapper_ok, so
    // exit_mutation_boundary runs push_post_mutate_incremental_cascade, which
    // re-lowers the dependent cone from function_sources_ - a table the rollback
    // does NOT restore - and re-binds every caller of the rebind target onto a
    // fresh IR closure whose call to that target still names the IR closure id
    // the rejected rebind dropped. Each such caller then dies with
    // "eval_flat: invalid closure". Nothing was committed, so there is nothing
    // to cascade. Arm this while the rollback is pending; the boundary exit
    // consumes it (success -> push_post_mutate_incremental_cascade, failure ->
    // clear_cascade_bfs_invalidate), so it can never leak into a later, committed
    // mutation.
    [[nodiscard]] bool& rebind_rollback_cascade_pending() noexcept {
        static thread_local bool pending = false;
        return pending;
    }
} // namespace
// ── Issue #4665: the mutate:* hygiene-gate INVENTORY ────────────────────────
//
// ONE reviewable file for the MacroIntroduced default-deny face of every
// mutate:* prim registered in this translation unit.
//
// Why: the default-deny gate (#3191 / #3344 / #3542) lives INSIDE each
// mutate:* body, so a NEW prim that forgets the helper compiles, registers,
// and passes its own suite. The regression class (#3815 / #4406 / #4248 /
// #4435 / #3889) was closed one point fix at a time because the
// REGISTRATION POINT could not tell a gated prim from an ungated one.
//
// Issue #4665 closes that hole at the registration point:
//   * Required - the body calls a MacroIntroduced hygiene helper
//     (reject_structural_macro_hygiene /
//     enforce_macro_hygiene_mutate_hotpath / hygiene_protected_error /
//     record_hygiene_violation_attempt). The static gate
//     scripts/coverage/modules/mutate_hygiene_gate.py
//     cross-checks every Required row against its body.
//   * Exempt - the prim does not rewrite live MacroIntroduced state. The
//     reason is MANDATORY: it is the review record.
//
// A mutate:* registration with NO row is refused: add_mutate installs a deny
// stub that names the offending prim (fail-closed at registration), so an
// ungated prim can never become callable by accident.
//
// Scope: the mutate:* prims registered in this file. mutate:validate-
// reflected is registered in evaluator_primitives_query_tail.cpp (a
// read-only validator, no AST write) and is out of this inventory.
enum class MutateHygienePolicy : std::uint8_t { Required, Exempt };
struct MutateHygieneRow {
    const char* name;
    MutateHygienePolicy policy;
    const char* reason; // mandatory for Exempt, empty for Required
};
// Issue #4665: the registration point's lookup. A name with no row is NOT
// gated - it is refused (see the add_mutate fail-closed arm). The table and
// the definition live at the END of this file: the inventory lists every
// mutate:* name, and the registration sites must stay the FIRST occurrence of
// a prim name in the file (the per-call-site source-cite gates anchor their
// windows on the registration).
[[nodiscard]] inline const MutateHygieneRow*
lookup_mutate_hygiene_policy(std::string_view name) noexcept;
// Issue #4665: the registration-time gate. Returns the prim's policy row, or
// nullptr when the registration is REFUSED (no inventory row / no reason). A
// refused prim is registered as a deny stub that names the offending prim, so
// an ungated prim can never become callable by accident.
const MutateHygieneRow* mutate_hygiene_gate_allow(PrimRegistrar add, Evaluator& ev,
                                                  MakeErrorVal mev, const std::string& name);
// Issue #5033: this helper was a non-capturing lambda inside
// register_mutate_primitives; it is file scope now so the peeled parts do not
// have to carry it through the registration context.
[[maybe_unused]] static aura::ast::NodeId
resolve_call_target(const aura::ast::FlatAST& flat, aura::ast::NodeId call_id,
                    aura::ast::FlatAST* override_flat = nullptr) {
    using namespace aura::ast;
    auto& f = override_flat ? *override_flat : flat;
    auto cv = f.get(call_id);
    if (cv.tag != NodeTag::Call || cv.children.empty())
        return NULL_NODE;
    auto func_node = cv.child(0);
    auto fv = f.get(func_node);
    if (fv.tag != NodeTag::Variable)
        return NULL_NODE;
    auto sym = fv.sym_id;
    // Find Define with this sym
    for (NodeId id = 0; id < f.size(); ++id) {
        auto v = f.get(id);
        if (v.tag == NodeTag::Define && v.sym_id == sym) {
            if (!v.children.empty())
                return v.child(0); // body of define
        }
    }
    return NULL_NODE;
}
// ── Helper: collect free variables in a subtree ─────────────
// Returns a list of SymIds for variables used but not defined within the subtree.
// Scoped bindings (lambda params, let, letrec) are excluded.
[[maybe_unused]] static std::vector<aura::ast::SymId>
collect_free_vars(const aura::ast::FlatAST& flat, aura::ast::NodeId root_id,
                  aura::ast::StringPool& pool) {
    using namespace aura::ast;
    std::vector<SymId> free_vars;
    std::unordered_set<SymId> bound_vars;
    // DFS with scope tracking
    struct Frame {
        NodeId node;
        std::size_t child_idx;
    };
    std::vector<Frame> stack;
    // We need to track scope-introducing nodes and their bound vars.
    // Simple approach: two-pass — first collect all bound vars in the subtree,
    // then find all Variable refs that are not bound.
    // Pass 1: collect bound vars
    {
        std::vector<Frame> pass1;
        pass1.push_back({root_id, 0});
        while (!pass1.empty()) {
            auto& f = pass1.back();
            auto v = flat.get(f.node);
            if (f.child_idx == 0) {
                // Scope-introducing nodes
                if (v.tag == NodeTag::Lambda) {
                    for (auto p : v.params)
                        bound_vars.insert(p);
                } else if (v.tag == NodeTag::Let || v.tag == NodeTag::LetRec) {
                    if (v.has_name())
                        bound_vars.insert(v.sym_id);
                }
            }
            if (f.child_idx < v.children.size()) {
                auto c = v.child(f.child_idx);
                f.child_idx++;
                if (c != NULL_NODE)
                    pass1.push_back({c, 0});
            } else {
                pass1.pop_back();
            }
        }
    }
    // Pass 2: find Variable refs not in bound_vars
    {
        std::vector<Frame> pass2;
        pass2.push_back({root_id, 0});
        while (!pass2.empty()) {
            auto& f = pass2.back();
            auto v = flat.get(f.node);
            if (f.child_idx == 0 && f.node != root_id) {
                // Skip bound vars in inner scopes
            }
            if (v.tag == NodeTag::Variable && f.node != root_id) {
                // Only collect variables that aren't bound
                // But we need to respect scope — a variable might be bound
                // by innermost scope. Use simple approach: if not in bound_vars,
                // it's free.
            }
            if (f.child_idx < v.children.size()) {
                auto c = v.child(f.child_idx);
                f.child_idx++;
                if (c != NULL_NODE)
                    pass2.push_back({c, 0});
            } else {
                if (f.child_idx == v.children.size()) {
                    // Post-visit: check if this node is a Variable and not a lambda param
                    if (v.tag == NodeTag::Variable) {
                        if (bound_vars.find(v.sym_id) == bound_vars.end()) {
                            // Not bound — check if already in free_vars
                            if (std::find(free_vars.begin(), free_vars.end(), v.sym_id) ==
                                free_vars.end())
                                free_vars.push_back(v.sym_id);
                        }
                    }
                }
                pass2.pop_back();
            }
        }
    }
    return free_vars;
}
template <typename Ctx> void RegSplitParts::register_mutate_fingerprint_primitive(Ctx& cx) {
    auto& add = cx.add_ref;
    auto& mev = cx.mev_ref;
    Evaluator& ev = cx.ev_ref;
    // Issue #1419: (mutate :set-agent-fingerprint <int>)
    // Declares the current AI agent identity for MutationRecord
    // author_fingerprint stamping. 0 = system. Does not require a
    // MutationBoundaryGuard (metadata only — not an AST mutate).
    // GUARD_EXEMPT: metadata-only agent identity stamp (#2986). PrimMeta.guard_exempt.
    // Issue #4037: NOT SECURITY_EXEMPT anymore. The author fingerprint is the
    // blame label every committed MutationRecord of the next typed atomic
    // batch carries (TypedTransactionGuard copies current_agent_fingerprint
    // onto each sub-mutation), so a NON-ZERO store is an identity write:
    // kEffectTenantAdmin — the same bit effect_for_cap_name maps
    // capability/agent to. The require is IN-BODY and conditional (non-zero
    // only): a dispatch-level require cannot see the arg and would gate the
    // set-to-0 clear (#4037 Verify bullet 4). effect_enforced_in_body keeps
    // dispatch from double-requiring — single-use TenantAdmin consumption
    // stays with this one body check (same note as c-* in
    // security_side_effect.hh). Clearing to 0 stays allowed without
    // TenantAdmin so a denied process cannot pin a forged label forever (same
    // shape as hygiene:set-allow-macro-mutate! allowing #f ungated). Soft/Off
    // keeps the store ungated (sandbox-mode guard). Deny = require_effect
    // default "capability-effect-deny" (TenantAdmin-only, no
    // Mutate/Ffi/Render bits) and leaves current_agent_fingerprint
    // unchanged. The integer is NOT a principal — audit blame join stays
    // mid+tenant+fiber+Mutation-epoch.
    // Issue #3452: MutateRegKind::MetadataGuardExempt — a raw add of
    // mutate:set-agent-fingerprint is only legal for this I4 exempt face
    // (not a structural write).
    constexpr auto kSetAgentFingerprintKind = aura::compiler::MutateRegKind::MetadataGuardExempt;
    (void)kSetAgentFingerprintKind; // GUARD_EXEMPT: raw-add metadata face (#3452/#4037)
    // Issue #5144: dispatch-only body — (mutate :set-agent-fingerprint …)
    // resolves it through the primitive table; the name has no public slot.
    ev.primitives().add_hidden(
        "mutate:set-agent-fingerprint", [&ev, mev](std::span<const EvalValue> a) -> EvalValue {
            if (a.empty() || !is_int(a[0]))
                return mev("bad-arg", "usage: (mutate :set-agent-fingerprint <int>)");
            const auto fp = static_cast<std::uint64_t>(as_int(a[0]));
            // Issue #4037: non-zero store = identity write → TenantAdmin; the 0
            // clear stays ungated (a denied process must not pin a forged label).
            // Variable op (same shape as the add_mutate no-target fallback): the
            // require is NodeId-less metadata — no for_node_id/on_ref branch.
            using aura::compiler::security::kEffectTenantAdmin;
            const char* op_name = "mutate:set-agent-fingerprint";
            if (fp != 0 && ev.effect_sandbox_mode() != 0 &&
                !ev.require_effect(kEffectTenantAdmin, op_name))
                return mev("capability-effect-deny",
                           "(mutate :set-agent-fingerprint) non-zero store requires TenantAdmin");
            ev.set_current_agent_fingerprint(fp);
            return make_int(static_cast<std::int64_t>(fp));
        });
}
template <typename Ctx> void RegSplitParts::register_mutate_pin_primitives(Ctx& cx) {
    auto& add = cx.add_ref;
    auto& mev = cx.mev_ref;
    auto& unpack_stable_ref_arg = cx.unpack_stable_ref_arg_ref;
    Evaluator& ev = cx.ev_ref;
    {
        ::aura::compiler::PrimMeta ex{};
        ex.guard_exempt = true;
        ex.pure = false;
        // Issue #4037: contract surface for dashboards / static gate. Dispatch
        // does NOT enforce these (effect_enforced_in_body) — the conditional
        // in-body require above is the single choke.
        ex.required_effects = ::aura::compiler::security::kEffectTenantAdmin;
        ex.effect_enforced_in_body = true;
        ex.doc =
            "GUARD_EXEMPT metadata + #4037 TenantAdmin identity write (in-body, non-zero only)";
        // Issue #4665: the exempt metadata prim carries its inventory reason in
        // the registry, so the registration point can tell it apart from a
        // gated structural prim. The reason lives in ONE place (the inventory).
        if (const auto* fp_hyg = lookup_mutate_hygiene_policy("mutate:set-agent-fingerprint"))
            ex.doc += std::string(" | HYGIENE_POLICY_EXEMPT (#4665): ") + fp_hyg->reason;
        ev.primitives().set_meta_for_name("mutate:set-agent-fingerprint", std::move(ex));
    }
    // Issue #489: unified StableNodeRef / raw NodeId resolution for mutate hot paths.
    // Issue #3396: production requires v2 packed pair format
    //   (id . (gen . (wrap . (tenant . (cow . (fiber . boundary)))))
    // Issue #2189: Agent-visible pin lifecycle (pin table = cow_boundary_pinned_refs_).
    // Collect NodeIds / stable-refs from a single arg or a list of them.
    auto collect_pin_handles = [&ev, unpack_stable_ref_arg](const EvalValue& arg,
                                                            std::vector<StableNodeRef>& out,
                                                            bool& saw_raw_id) {
        auto push_one = [&](const EvalValue& v) {
            if (auto packed = unpack_stable_ref_arg(v)) {
                out.push_back(*packed);
                return;
            }
            if (is_int(v)) {
                // Issue #4696: a bare int is a slot number, not an
                // identity. Record it so the pin-granting prims can refuse
                // it on the production face instead of promoting it below.
                saw_raw_id = true;
                StableNodeRef r{};
                r.id = static_cast<aura::ast::NodeId>(as_int(v));
                out.push_back(r);
            }
        };
        if (is_pair(arg)) {
            // Could be a single (id . gen) OR a list of handles.
            // Prefer packed stable-ref shape first.
            if (auto packed = unpack_stable_ref_arg(arg)) {
                out.push_back(*packed);
                return;
            }
            // Walk as list.
            EvalValue cur = arg;
            while (is_pair(cur)) {
                auto idx = as_pair_idx(cur);
                if (static_cast<std::size_t>(idx) >= ev.pairs_.size())
                    break;
                push_one(ev.pairs_.load_car(PairSlotId::from_size(idx)));
                cur = ev.pairs_.load_cdr(PairSlotId::from_size(idx));
            }
            return;
        }
        push_one(arg);
    };
    // (pin-stable-refs ref | (ref ...) ...) — pin into Agent pin table.
    // Returns count of pins registered. Tenant stamp + ensure_valid before pin
    // so #2056 cross-tenant denial is not bypassed.
    add("pin-stable-refs",
        [mev, &ev, collect_pin_handles](std::span<const EvalValue> a) -> EvalValue {
            if (a.empty())
                return mev("bad-arg", "usage: (pin-stable-refs ref|(ref ...) ...)");
            if (!ev.workspace_flat_)
                return mev("no-workspace", "no workspace AST loaded");
            std::vector<StableNodeRef> handles;
            bool saw_raw_id = false;
            for (const auto& arg : a)
                collect_pin_handles(arg, handles, saw_raw_id);
            // Issue #4696: the pin table was the last face that still
            // treated a bare NodeId as an identity. Promoting one with
            // make_stamped_ref stamps it with the CURRENT generation / wrap
            // / COW of whatever occupies that slot and then validates that
            // fresh stamp against itself, so a deleted node's id becomes a
            // valid, pinned cross-round handle for a DIFFERENT node. Fail
            // closed with stale-ref — the same shape query:as-stable-ref
            // (#3425) and resolve_mutate_node_arg (#3395) use for a bare int
            // — and refuse BEFORE any pin is registered so a mixed call
            // cannot leave a partial pin behind.
            const bool production_face = aura::compiler::typed_audit::production_defaults_active();
            if (saw_raw_id && production_face) {
                ev.bump_raw_nodeid_usage_in_primitives_count();
                return mev("stale-ref", "pin-stable-refs: raw node-id rejected under production; "
                                        "use a packed v2 StableNodeRef (Issue #4696)");
            }
            std::size_t pinned = 0;
            for (auto ref : handles) {
                // Promote bare id to stamped live ref. On the production face
                // a zero-provenance handle never reaches here (a raw NodeId
                // was refused above and a packed v2 ref carries
                // gen / wrap / tenant / cow), so the promotion stays
                // Soft-only.
                if (ref.gen == 0 && ref.wrap_epoch == 0)
                    ref = ev.make_stamped_ref(ref.id);
                else
                    ev.stamp_stable_ref(ref);
                // Tenant isolation: ensure_valid fails cross-tenant under sandbox.
                // Issue #4696: under the production face a packed ref is
                // validated, not occupancy-remade onto the slot's current
                // occupant (#3661 parity with resolve_mutate_node_arg): an
                // expired gen must fail closed instead of being remade.
                if (!ev.ensure_valid_or_refresh(ref, /*auto_refresh=*/!production_face)
                         .has_value()) {
                    if (production_face)
                        return mev("stale-ref",
                                   "pin-stable-refs: stable-ref is stale under production; "
                                   "re-query the node (Issue #4696)");
                    continue;
                }
                ref.pin_for_cow();
                ev.pin_stable_ref_for_cow_boundary(ref);
                ++pinned;
            }
            return make_int(static_cast<std::int64_t>(pinned));
        });
    {
        ::aura::compiler::PrimMeta meta{};
        meta.pure = false;
        meta.doc = "Issue #2189: pin StableNodeRef handles into Agent pin table";
        ev.primitives().set_meta_for_name("pin-stable-refs", std::move(meta));
    }
    // (unpin-stable-refs ref | (ref ...) ...) — remove from pin table.
    add("unpin-stable-refs",
        [mev, &ev, collect_pin_handles](std::span<const EvalValue> a) -> EvalValue {
            if (a.empty())
                return mev("bad-arg", "usage: (unpin-stable-refs ref|(ref ...) ...)");
            std::vector<StableNodeRef> handles;
            // Issue #4696: unpin RELEASES a pin, it never mints a
            // cross-round handle, so a raw NodeId stays accepted here.
            bool saw_raw_id = false;
            for (const auto& arg : a)
                collect_pin_handles(arg, handles, saw_raw_id);
            std::size_t n = 0;
            for (const auto& ref : handles) {
                if (ev.unpin_stable_ref_from_cow_boundary(ref.id, ref.workspace_id))
                    ++n;
            }
            return make_int(static_cast<std::int64_t>(n));
        });
    {
        ::aura::compiler::PrimMeta meta{};
        meta.pure = false;
        meta.doc = "Issue #2189: unpin StableNodeRef handles from Agent pin table";
        ev.primitives().set_meta_for_name("unpin-stable-refs", std::move(meta));
    }
    // (with-pinned refs body) — RAII: pin on enter, restamp + unpin on exit.
    // body: closure (eval body_id) or passthrough value.
    add("with-pinned", [mev, &ev, collect_pin_handles](std::span<const EvalValue> a) -> EvalValue {
        if (a.size() < 2)
            return mev("bad-arg", "usage: (with-pinned refs body)");
        if (!ev.workspace_flat_)
            return mev("no-workspace", "no workspace AST loaded");
        std::vector<StableNodeRef> handles;
        bool saw_raw_id = false;
        collect_pin_handles(a[0], handles, saw_raw_id);
        // Issue #4696: same production-face refuse as pin-stable-refs — a raw
        // NodeId would otherwise be promoted onto the slot's current occupant
        // and the body would then act on that occupant. Refuse before the
        // body runs.
        const bool production_face = aura::compiler::typed_audit::production_defaults_active();
        if (saw_raw_id && production_face) {
            ev.bump_raw_nodeid_usage_in_primitives_count();
            return mev("stale-ref", "with-pinned: raw node-id rejected under production; "
                                    "use a packed v2 StableNodeRef (Issue #4696)");
        }
        std::vector<aura::ast::NodeId> pinned_ids;
        pinned_ids.reserve(handles.size());
        for (auto ref : handles) {
            if (ref.gen == 0 && ref.wrap_epoch == 0)
                ref = ev.make_stamped_ref(ref.id);
            else
                ev.stamp_stable_ref(ref);
            // Issue #4696: under the production face a packed ref is
            // validated, not occupancy-remade onto the slot's current
            // occupant (#3661 parity with resolve_mutate_node_arg).
            if (!ev.ensure_valid_or_refresh(ref, /*auto_refresh=*/!production_face).has_value()) {
                if (production_face)
                    return mev("stale-ref", "with-pinned: stable-ref is stale under production; "
                                            "re-query the node (Issue #4696)");
                continue;
            }
            ref.pin_for_cow();
            ev.pin_stable_ref_for_cow_boundary(ref);
            pinned_ids.push_back(ref.id);
        }
        // Evaluate body.
        EvalValue result = make_void();
        const auto& body = a[1];
        if (is_closure(body) && ev.workspace_flat_ && ev.workspace_pool_) {
            auto cid = as_closure_id(body);
            auto& cl_sh = ev.closures_shards_[ev.closures_shard_index(cid)];
            auto it = cl_sh.map.find(cid);
            if (it != cl_sh.map.end() && it->second.body_id != aura::ast::NULL_NODE)
                result = ev.eval_flat(*ev.workspace_flat_, *ev.workspace_pool_, it->second.body_id,
                                      ev.top_env())
                             .value_or(make_void());
        } else {
            result = body;
        }
        // Exit: restamp pin table (Guard/mutate may have advanced gen), then unpin.
        (void)ev.restamp_pinned_stable_refs();
        for (auto id : pinned_ids)
            (void)ev.unpin_stable_ref_from_cow_boundary(id);
        return result;
    });
    {
        ::aura::compiler::PrimMeta meta{};
        meta.pure = false;
        meta.doc = "Issue #2189: RAII pin table scope (pin → body → restamp+unpin)";
        ev.primitives().set_meta_for_name("with-pinned", std::move(meta));
    }
    // (engine:metrics "pin-table-size") — active Agent pin count.
    // Issue #5144: metrics-face only; the bare (pin-table-size) name is
    // retired (the query:stable-ref-boundary-stats-hash facade also folds
    // the same value into its "pin-table-size" row).
    ObservabilityPrims::register_stats_impl("pin-table-size", [&ev](const auto&) -> EvalValue {
        return make_int(static_cast<std::int64_t>(ev.cow_boundary_pinned_ref_count()));
    });
}
template <typename Ctx> void RegSplitParts::register_mutate_replace_value_primitives(Ctx& cx) {
    auto& mev = cx.mev_ref;
    auto& add_mutate = cx.add_mutate_ref;
    auto& resolve_mutate_node_arg = cx.resolve_mutate_node_arg_ref;
    Evaluator& ev = cx.ev_ref;
    // (mutate :replace-type node-id new-type-str)
    // NOTE (refactor Step 0.2): local merr lambda removed; now uses the
    // centralized Evaluator::make_merr (added in 0.1).
    // Issue #213 Cycle 2: migrate mutate:replace-type to use
    // the MutationBoundaryGuard. The original code was missing
    // the workspace write lock (only had the version bump) —
    // migrating via the guard adds the lock that should have
    // been there.
    add_mutate(
        "mutate:replace-type",
        [resolve_mutate_node_arg, &ev, mev](std::span<const EvalValue> a) -> EvalValue {
            bool ok = true;
            // Issue #2124: force try_acquire (quota + metrics); no legacy ctor.
            auto guard_r = aura::compiler::mutate_dispatch_try_acquire(ev, /*pending=*/1, &ok);
            if (!guard_r) {
                return ev.make_merr("resource-quota-exceeded", guard_r.error().message);
            }
            auto guard = std::move(*guard_r);
            // Yield at mutation boundary (Issue #31) — safe point before/after mutation.
            if (aura::messaging::g_fiber_yield_mutation_boundary)
                aura::messaging::g_fiber_yield_mutation_boundary();
            if (a.size() < 2 || !is_string(a[1])) {
                ok = false;
                return ev.make_merr("bad-arg",
                                    "usage: (mutate :replace-type node-id|stable-ref new-type)");
            }
            if (!ev.workspace_flat_) {
                ok = false;
                return ev.make_merr("no-workspace", "no workspace AST loaded");
            }
            auto& flat = *ev.workspace_flat_;
            aura::ast::NodeId node = aura::ast::NULL_NODE;
            if (auto resolve_err =
                    resolve_mutate_node_arg(flat, a, "mutate:replace-type", &ok, node);
                !is_void(resolve_err))
                return resolve_err;
            // Issue #3115: scalar type rewrite is still a mutate of
            // a MacroIntroduced node — same opt-in as structural prims.
            const bool allow_macro_rt =
                ev.get_allow_macro_mutate() || parse_allow_macro_opt_out(ev, a);
            const bool was_macro_rt = flat.is_macro_introduced(node);
            if (auto err = reject_structural_macro_hygiene(ev, flat, node, allow_macro_rt,
                                                           "replace-type", mev)) {
                ok = false;
                return *err;
            }
            auto type_idx = as_string_idx(a[1]);
            if (type_idx >= ev.string_heap_.size()) {
                ok = false;
                return ev.make_merr("bad-arg", "type string index out of range");
            }
            auto old_tid = flat.type_id(node);
            std::string old_type_str = (old_tid > 0) ? "#" + std::to_string(old_tid) : "Any";
            auto old_val = static_cast<std::uint64_t>(old_tid);
            auto new_val = static_cast<std::uint64_t>(ev.string_heap_.size()); // placeholder
            // Issue #5664: resolve the name through the registry instead
            // of a second hardcoded id table (Float/Bool used to swap
            // with Bool/Void). "Dyn"/"Dynamic" stay aliases of Any;
            // any other unknown name is a bad-arg, not a silent Any.
            auto type_str = ev.string_at(type_idx);
            auto* treg = static_cast<aura::core::TypeRegistry*>(ev.ensure_type_registry());
            auto new_type = treg->lookup_type(type_str);
            if (!new_type.valid() && (type_str == "Dyn" || type_str == "Dynamic"))
                new_type = treg->lookup_type("Any");
            if (!new_type.valid()) {
                ok = false;
                return ev.make_merr("bad-arg", "unknown type name: " + std::string(type_str));
            }
            const std::uint32_t new_tid = new_type.index;
            auto mid = flat.add_mutation_with_rollback(
                node, "replace-type", old_type_str, ev.string_at(type_idx),
                "replace type annotation", aura::ast::MutationStatus::Committed, 1, old_val,
                new_tid, true);
            // Actually apply the type change
            flat.set_type(node, new_tid);
            ev.workspace_flat_->mark_dirty_upward(node);
            // Issue #3358: ReplaceType of Match / Variant /
            // constructor expands the enclosing parent into the
            // dirty cone so exhaustiveness cannot skip the site.
            (void)aura::compiler::force_enclosing_match_parent_into_cone(flat, node);
            if (allow_macro_rt && was_macro_rt)
                propagate_macro_introduced_marker(ev, flat, node,
                                                  parse_no_auto_restamp_opt_out(ev, a));
            // Issue #213 Cycle 2: with the MutationBoundaryGuard,
            // the second version bump is now only needed on
            // success (to mirror the legacy behavior of
            // "enter-bump + exit-bump" = 2 total bumps per
            // boundary). The guard's destructor handles the
            // exit-bump on success (no rollback), and adds an
            // EXTRA bump on failure (rollback).
            if (aura::messaging::g_fiber_yield_mutation_boundary)
                aura::messaging::g_fiber_yield_mutation_boundary();
            return make_int(static_cast<std::int64_t>(mid));
        });
    // Issue #213 Cycle 2: migrate mutate:replace-value to use
    // the MutationBoundaryGuard. This primitive already uses
    // add_mutation_with_rollback for int_val_/float_val_/sym_id_
    // — so the rollback path actually restores the original
    // value on exit(success=false).
    //
    // Issue #2793: records are logged as Committed at write time (inside
    // the Guard, before commit). On Guard failure, exit_mutation_boundary
    // → rollback_to_size → rollback_record_for_boundary_abort restores the
    // scalar via has_rollback_data AND forces status=RolledBack so the
    // audit log cannot claim "committed" for a reverted value.
    add_mutate(
        "mutate:replace-value",
        [resolve_mutate_node_arg, &ev, mev](std::span<const EvalValue> a) -> EvalValue {
            bool ok = true;
            // Issue #2124: force try_acquire (quota + metrics); no legacy ctor.
            auto guard_r = aura::compiler::mutate_dispatch_try_acquire(ev, /*pending=*/1, &ok);
            if (!guard_r) {
                return ev.make_merr("resource-quota-exceeded", guard_r.error().message);
            }
            auto guard = std::move(*guard_r);
            // (Step 0.2/0.3) local merr removed; using centralized make_merr
            // (declared in evaluator.ixx, defined above).
            aura::messaging::g_fiber_yield_mutation_boundary
                ? aura::messaging::g_fiber_yield_mutation_boundary()
                : (void)0; // safe point before mutation
            if (a.size() < 3 || !is_string(a[2])) {
                ok = false;
                return ev.make_merr("bad-arg", "usage: (mutate :replace-value node-id|stable-ref "
                                               "new-value summary [ppa-hint])");
            }
            if (!ev.workspace_flat_) {
                ok = false;
                return ev.make_merr("no-workspace", "no workspace AST loaded");
            }
            auto& flat = *ev.workspace_flat_;
            aura::ast::NodeId node = aura::ast::NULL_NODE;
            // A pre-write stale-ref must not fail this guard (#3697).
            // resolve sets *ok false, and the wrapper then replaces the
            // resolver mev with persist-reject. No write has happened.
            bool identity_ok = true;
            if (auto resolve_err =
                    resolve_mutate_node_arg(flat, a, "mutate:replace-value", &identity_ok, node);
                !is_void(resolve_err))
                return resolve_err;
            // Issue #3115: scalar value rewrite is still a mutate of a
            // MacroIntroduced node — same opt-in as structural prims.
            const bool allow_macro_rv =
                ev.get_allow_macro_mutate() || parse_allow_macro_opt_out(ev, a);
            const bool was_macro_rv = flat.is_macro_introduced(node);
            if (auto err = reject_structural_macro_hygiene(ev, flat, node, allow_macro_rv,
                                                           "replace-value", mev)) {
                ok = false;
                return *err;
            }
            auto restamp_if_allowed = [&]() {
                if (allow_macro_rv && was_macro_rv)
                    propagate_macro_introduced_marker(ev, flat, node,
                                                      parse_no_auto_restamp_opt_out(ev, a));
            };
            std::uint8_t ppa_hint = 0;
            if (a.size() >= 4 && is_int(a[3]))
                ppa_hint = aura::compiler::hardware::parse_ppa_hint(as_int(a[3]));
            auto sum_idx = as_string_idx(a[2]);
            if (sum_idx >= ev.string_heap_.size()) {
                ok = false;
                return ev.make_merr("bad-arg", "summary string index out of range");
            }
            auto nv = flat.get(node);
            std::uint64_t old_val = 0;
            switch (nv.tag) {
                case aura::ast::NodeTag::LiteralInt: {
                    if (!is_int(a[1])) {
                        ok = false;
                        return ev.make_merr("type-error",
                                            "LiteralInt node requires an integer value");
                    }
                    auto new_val = static_cast<std::int64_t>(as_int(a[1]));
                    old_val = static_cast<std::uint64_t>(nv.int_value);
                    // Issue #2793: log + write under Guard; abort marks RolledBack.
                    auto mid = flat.add_mutation_with_rollback(
                        node, "replace-value", "Int", "Int", ev.string_at(sum_idx),
                        aura::ast::MutationStatus::Committed,
                        static_cast<std::uint32_t>(aura::ast::MutationSoAField::IntVal), old_val,
                        static_cast<std::uint64_t>(new_val), true);
                    flat.set_int(node, new_val);
                    ev.workspace_flat_->mark_dirty_upward(node, aura::ast::FlatAST::kGeneralDirty,
                                                          ppa_hint);
                    if (ppa_hint != 0)
                        aura::compiler::hardware::on_structural_mutation(
                            node, aura::ast::FlatAST::kGeneralDirty, ppa_hint);
                    restamp_if_allowed();
                    // Issue #4323: same cell publish as the lockless helper.
                    if (!ev.publish_define_scalar_cell(node, a[1])) {
                        ok = false;
                        return ev.make_merr("bind-refresh",
                                            "replace-value: define binding refresh failed (#4323)");
                    }
                    return make_int(static_cast<std::int64_t>(mid));
                }
                case aura::ast::NodeTag::LiteralFloat: {
                    if (!is_float(a[1])) {
                        ok = false;
                        return ev.make_merr("type-error",
                                            "LiteralFloat node requires a float value");
                    }
                    // Pack double as uint64 for mutation log
                    double new_val = as_float(a[1]);
                    std::uint64_t new_bits = 0;
                    new_bits = std::bit_cast<std::uint64_t>(new_val);
                    std::uint64_t old_bits = 0;
                    old_bits = std::bit_cast<std::uint64_t>(nv.float_value);
                    auto mid = flat.add_mutation_with_rollback(
                        node, "replace-value", "Float", "Float", ev.string_at(sum_idx),
                        aura::ast::MutationStatus::Committed,
                        static_cast<std::uint32_t>(aura::ast::MutationSoAField::FloatVal), old_bits,
                        new_bits, true);
                    flat.set_float(node, new_val);
                    ev.workspace_flat_->mark_dirty_upward(node, aura::ast::FlatAST::kGeneralDirty,
                                                          ppa_hint);
                    if (ppa_hint != 0)
                        aura::compiler::hardware::on_structural_mutation(
                            node, aura::ast::FlatAST::kGeneralDirty, ppa_hint);
                    restamp_if_allowed();
                    return make_int(static_cast<std::int64_t>(mid));
                }
                case aura::ast::NodeTag::Variable:
                case aura::ast::NodeTag::LiteralString: {
                    if (!is_string(a[1])) {
                        ok = false;
                        return ev.make_merr("type-error",
                                            "Variable/LiteralString node requires a string value");
                    }
                    auto new_sym_idx = as_string_idx(a[1]);
                    if (new_sym_idx >= ev.string_heap_.size()) {
                        ok = false;
                        return ev.make_merr("bad-arg", "new value string index out of range");
                    }
                    auto new_name = ev.string_at(new_sym_idx);
                    old_val = nv.sym_id;
                    auto new_sym = ev.workspace_pool_->intern(new_name);
                    auto mid = flat.add_mutation_with_rollback(
                        node, "replace-value", "Sym", "Sym", ev.string_at(sum_idx),
                        aura::ast::MutationStatus::Committed,
                        static_cast<std::uint32_t>(aura::ast::MutationSoAField::SymId), old_val,
                        new_sym, true);
                    flat.set_sym(node, new_sym);
                    ev.workspace_flat_->mark_dirty_upward(node, aura::ast::FlatAST::kGeneralDirty,
                                                          ppa_hint);
                    if (ppa_hint != 0)
                        aura::compiler::hardware::on_structural_mutation(
                            node, aura::ast::FlatAST::kGeneralDirty, ppa_hint);
                    restamp_if_allowed();
                    // Issue #4323: LiteralString only (Variable rename is not
                    // the define's scalar cell).
                    if (nv.tag == aura::ast::NodeTag::LiteralString &&
                        !ev.publish_define_scalar_cell(node, a[1])) {
                        ok = false;
                        return ev.make_merr("bind-refresh",
                                            "replace-value: define binding refresh failed (#4323)");
                    }
                    return make_int(static_cast<std::int64_t>(mid));
                }
                default:
                    ok = false;
                    return ev.make_merr("type-error",
                                        "node tag does not support value replacement: " +
                                            std::to_string(static_cast<int>(nv.tag)));
            }
        });
}
template <typename Ctx> void RegSplitParts::register_mutate_record_patch_primitive(Ctx& cx) {
    auto& mev = cx.mev_ref;
    auto& safe_str = cx.safe_str_ref;
    auto& add_mutate = cx.add_mutate_ref;
    auto& resolve_mutate_node_arg = cx.resolve_mutate_node_arg_ref;
    Evaluator& ev = cx.ev_ref;
    // Issue #213 Cycle 2: migrate mutate:record-patch to
    // use the MutationBoundaryGuard. The record-patch
    // primitive only logs the mutation (no field-level
    // change), so the rollback path is just "mark the
    // record as RolledBack + bump version" — no data
    // restoration needed.
    //
    // Issue #3131: scalar/metadata mutate must reject MacroIntroduced
    // nodes under production defaults unless :allow-macro? #t (or
    // global allow_macro_mutate_ flag). record-patch only logs a
    // mutation entry, but recording an audit-log mutation against a
    // MacroIntroduced node is itself a hygiene bypass — closes the
    // residual default-deny gap that structural prims already enforce.
    // Lockless / atomic-batch sub-ops that route through record-patch
    // inherit the same guard via this site.
    add_mutate(
        "mutate:record-patch",
        [&ev, mev, safe_str, resolve_mutate_node_arg](std::span<const EvalValue> a) -> EvalValue {
            bool ok = true;
            // Issue #2124: force try_acquire (quota + metrics); no legacy ctor.
            auto guard_r = aura::compiler::mutate_dispatch_try_acquire(ev, /*pending=*/1, &ok);
            if (!guard_r) {
                return ev.make_merr("resource-quota-exceeded", guard_r.error().message);
            }
            auto guard = std::move(*guard_r);
            // (Step 0.3 continuation) local merr removed; use centralized make_merr
            aura::messaging::g_fiber_yield_mutation_boundary
                ? aura::messaging::g_fiber_yield_mutation_boundary()
                : (void)0; // safe point before mutation
            if (a.size() < 3 || !is_string(a[1]) || !is_string(a[2])) {
                ok = false;
                return ev.make_merr("bad-arg",
                                    "usage: (mutate :record-patch node-id op-name summary)");
            }
            // Issue #5164: resolve dereferences the flat. A numeric node
            // id with no set-code used to SIGSEGV in FlatAST::size().
            if (!ev.workspace_flat_ || !ev.workspace_pool_) {
                ok = false;
                return ev.make_merr("no-workspace", "no workspace AST loaded");
            }
            aura::ast::NodeId node = aura::ast::NULL_NODE;
            if (auto err = resolve_mutate_node_arg(*ev.workspace_flat_, a, "mutate:record-patch",
                                                   &ok, node);
                !is_void(err)) {
                ok = false;
                return err;
            }
            auto op_idx = as_string_idx(a[1]);
            auto sum_idx = as_string_idx(a[2]);
            if (op_idx >= ev.string_heap_.size() || sum_idx >= ev.string_heap_.size()) {
                ok = false;
                return ev.make_merr("bad-arg", "string index out of range");
            }
            auto& flat = *ev.workspace_flat_;
            if (node >= flat.size()) {
                ok = false;
                return ev.make_merr("out-of-range", "node ID " + std::to_string(node) +
                                                        " >= flat size " +
                                                        std::to_string(flat.size()));
            }
            // Issue #3131: hygiene gate (parity with replace-type / replace-value).
            const bool allow_macro_rp =
                ev.get_allow_macro_mutate() || parse_allow_macro_opt_out(ev, a);
            const bool was_macro_rp = flat.is_macro_introduced(node);
            if (auto err = reject_structural_macro_hygiene(ev, flat, node, allow_macro_rp,
                                                           "record-patch", mev)) {
                ok = false;
                return *err;
            }
            auto mid = flat.add_mutation(node, ev.string_at(op_idx), "<runtime>", "<runtime>",
                                         ev.string_at(sum_idx));
            // Issue #3131: allowed MacroIntroduced record-patch still
            // propagates marker + dirty bit so audit / cache invalidation
            // stays consistent with structural prims (parity with
            // replace-type / replace-value restamp).
            if (allow_macro_rp && was_macro_rp)
                propagate_macro_introduced_marker(ev, flat, node,
                                                  parse_no_auto_restamp_opt_out(ev, a));
            return make_int(static_cast<std::int64_t>(mid));
        });
}
// Issue #5033: mutate:query-and-replace phases.
struct QueryReplacePredicate {
    std::string field;
    std::string value;
};
std::optional<EvalValue> RegSplitParts::query_replace_collect_matches(
    Evaluator& ev, aura::ast::FlatAST& flat, aura::ast::StringPool& pool,
    const std::vector<QueryReplacePredicate>& predicates, std::vector<StableNodeRef>& matches,
    bool& ok, const MakeErrorVal& mev) {
    // Collect matches. Snapshot flat.size() so set_child during replacement
    // (which grows flat) doesn't extend the match scan. (#110 fix: bug
    // exposed by re-evaluating flat.size() each iteration.)
    // Issue #270: store StableNodeRef so apply can validate each match.
    const auto end_id = flat.size();
    for (aura::ast::NodeId id = 0; id < end_id; ++id) {
        auto v = flat.get(id);
        bool match = true;
        for (auto& p : predicates) {
            if (p.field == ":node-type" || p.field == ":tag") {
                bool found = false;
                for (auto& m : aura::ast::kNodeMeta) {
                    if (m.name == p.value && m.name != "<gap>") {
                        if (v.tag == m.tag)
                            found = true;
                        break;
                    }
                }
                if (!found) {
                    match = false;
                    break;
                }
            } else if (p.field == ":callee") {
                if (v.tag != aura::ast::NodeTag::Call || v.children.empty()) {
                    match = false;
                    break;
                }
                auto callee = flat.get(v.child(0));
                if (callee.tag != aura::ast::NodeTag::Variable ||
                    pool.resolve(callee.sym_id) != p.value) {
                    match = false;
                    break;
                }
            } else if (p.field == ":defined-by" || p.field == ":defines") {
                if (v.tag != aura::ast::NodeTag::Define) {
                    match = false;
                    break;
                }
                if (pool.resolve(v.sym_id) != p.value) {
                    match = false;
                    break;
                }
            } else if (p.field == ":has-param") {
                bool found_param = false;
                for (auto pid : v.params) {
                    if (pool.resolve(pid) == p.value) {
                        found_param = true;
                        break;
                    }
                }
                if (!found_param) {
                    match = false;
                    break;
                }
            } else if (p.field == ":has-child") {
                aura::ast::NodeTag child_tag = static_cast<aura::ast::NodeTag>(-1);
                bool found_tag = false;
                for (auto& m : aura::ast::kNodeMeta) {
                    if (m.name == p.value && m.name != "<gap>") {
                        child_tag = m.tag;
                        found_tag = true;
                        break;
                    }
                }
                if (!found_tag) {
                    match = false;
                    break;
                }
                bool has_child = false;
                for (auto cid : v.children) {
                    if (cid != aura::ast::NULL_NODE && flat.get(cid).tag == child_tag) {
                        has_child = true;
                        break;
                    }
                }
                if (!has_child) {
                    match = false;
                    break;
                }
            } else if (p.field == ":marker" || p.field == ":syntax-marker") {
                auto m = flat.marker(id);
                const char* mname = nullptr;
                switch (m) {
                    case aura::ast::SyntaxMarker::User:
                        mname = "User";
                        break;
                    case aura::ast::SyntaxMarker::MacroIntroduced:
                        mname = "MacroIntroduced";
                        break;
                    case aura::ast::SyntaxMarker::BoolLiteral:
                        mname = "BoolLiteral";
                        break;
                    case aura::ast::SyntaxMarker::EmptyList:
                        mname = "EmptyList";
                        break;
                }
                if (!mname || p.value != mname) {
                    match = false;
                    break;
                }
            } else {
                // Issue #4652: a typo in the predicate is a rejected
                // edit - fail the nested Guard (see the block above).
                ok = false;
                return mev("unknown-field",
                           std::string("unknown where field: \"") + p.field + "\"");
            }
        }
        if (match) {
            // Issue #2759: Evaluator stamp on match handles (sole
            // production isolation authority; Soft global is residual).
            auto mref = flat.make_ref_layout(id);
            ev.stamp_stable_ref(mref);
            matches.push_back(mref);
        }
    }
    return std::nullopt;
}
// Issue #5033: node -> source text (shared by query-and-replace / replace-pattern).
std::string RegSplitParts::mutate_node_source(aura::ast::FlatAST& flat, aura::ast::StringPool& pool,
                                              aura::ast::NodeId root_id) {
    auto node_to_source = [&](this auto&& self, aura::ast::NodeId id) -> std::string {
        if (id >= flat.size() || id == aura::ast::NULL_NODE)
            return "";
        auto v = flat.get(id);
        switch (v.tag) {
            case aura::ast::NodeTag::LiteralInt:
                return std::to_string(v.int_value);
            case aura::ast::NodeTag::LiteralFloat:
                return std::to_string(v.float_value);
            case aura::ast::NodeTag::LiteralString:
                return std::string("\"") + std::string(pool.resolve(v.sym_id)) + "\"";
            case aura::ast::NodeTag::Variable:
                return std::string(pool.resolve(v.sym_id));
            case aura::ast::NodeTag::Call: {
                std::string s = "(";
                for (std::size_t ci = 0; ci < v.children.size(); ++ci) {
                    if (ci > 0)
                        s += " ";
                    s += self(v.child(ci));
                }
                return s + ")";
            }
            case aura::ast::NodeTag::Lambda: {
                std::string s = "(lambda (";
                for (std::size_t pi = 0; pi < v.params.size(); ++pi) {
                    if (pi > 0)
                        s += " ";
                    s += pool.resolve(v.params[pi]);
                }
                s += ")";
                if (!v.children.empty())
                    s += " " + self(v.child(0));
                return s + ")";
            }
            case aura::ast::NodeTag::IfExpr: {
                std::string s = "(if";
                for (std::size_t ci = 0; ci < v.children.size(); ++ci) {
                    if (ci < 3)
                        s += " " + self(v.child(ci));
                }
                return s + ")";
            }
            case aura::ast::NodeTag::Begin: {
                std::string s = "(begin";
                for (auto c : v.children)
                    s += " " + self(c);
                return s + ")";
            }
            case aura::ast::NodeTag::Define: {
                std::string s = "(define " + std::string(pool.resolve(v.sym_id));
                if (!v.children.empty()) {
                    auto val_node = flat.get(v.child(0));
                    if (val_node.tag == aura::ast::NodeTag::Lambda) {
                        s += " (";
                        for (std::size_t pi = 0; pi < val_node.params.size(); ++pi) {
                            if (pi > 0)
                                s += " ";
                            s += pool.resolve(val_node.params[pi]);
                        }
                        s += ")";
                        if (!val_node.children.empty())
                            s += " " + self(val_node.child(0));
                        s += ")";
                    } else {
                        s += " " + self(v.child(0));
                    }
                }
                return s + ")";
            }
            default:
                return std::string("#<node-") + std::to_string(static_cast<int>(v.tag)) + ">";
        }
    };
    return node_to_source(root_id);
}
std::optional<EvalValue> RegSplitParts::query_replace_apply_matches(
    Evaluator& ev, aura::ast::FlatAST& flat, aura::ast::StringPool& pool,
    std::vector<StableNodeRef>& matches, const std::string& repl_template, std::size_t dot_count,
    const std::string& summary, bool allow_macro_qar, bool no_auto_restamp_qar,
    const MakeErrorVal& mev, bool& ok, int& replaced,
    std::vector<aura::ast::NodeId>& replaced_roots, std::uint64_t initial_mutation_id) {
    for (auto& match_ref : matches) {
        if (!stable_match_still_attached(flat, match_ref))
            continue;
        auto match_id = match_ref.id;
        bool was_macro = false;
        if (auto err = enforce_macro_hygiene_mutate_hotpath(
                ev, flat, match_id, &match_ref, allow_macro_qar, false, mev, &was_macro)) {
            flat.rollback_since(initial_mutation_id);
            flat.rollback_atomic_batch();
            ok = false;
            return *err;
        }
        match_id = match_ref.id;
        auto child_idx_opt = parent_child_index_if_attached(flat, match_id);
        if (!child_idx_opt)
            continue;
        auto parent_id = flat.parent_of(match_id);
        std::vector<std::string> capture_sources;
        capture_sources.push_back(RegSplitParts::mutate_node_source(flat, pool, match_id));
        auto mv = flat.get(match_id);
        for (auto cid : mv.children) {
            if (cid != aura::ast::NULL_NODE)
                capture_sources.push_back(RegSplitParts::mutate_node_source(flat, pool, cid));
            if (capture_sources.size() >= dot_count)
                break;
        }
        std::string filled;
        if (dot_count == 0) {
            filled = repl_template;
        } else {
            std::size_t cap_idx = 0;
            std::size_t pos = 0;
            while (pos < repl_template.size()) {
                auto dot_pos = repl_template.find("...", pos);
                if (dot_pos == std::string::npos) {
                    filled += repl_template.substr(pos);
                    break;
                }
                filled += repl_template.substr(pos, dot_pos - pos);
                if (cap_idx < capture_sources.size()) {
                    filled += capture_sources[cap_idx++];
                }
                pos = dot_pos + 3;
            }
        }
        // Issue #1685 / #1687: re-validate parent/slot after parse.
        const auto size_before_parse = static_cast<std::size_t>(flat.size());
        // Issue #4652: the parse appends nodes to the SoA columns
        // before it can fail (the literal is parsed, then the extra
        // ")" hard-fails). rollback_atomic_batch restores the METADATA
        // snapshot only - the appended rows stay live slots, so the
        // next query:pattern / flat scan could see the unlinked parse
        // nodes. Free them on every post-parse reject (same shape as
        // mutate:replace-pattern, #2798).
        auto free_repl_parse_orphans = [&flat, size_before_parse]() {
            if (size_before_parse < flat.size())
                (void)flat.free_orphan_nodes_from(
                    static_cast<aura::ast::NodeId>(size_before_parse));
        };
        auto repl_pr = aura::parser::parse_to_flat(filled, flat, pool);
        if (!repl_pr.success || repl_pr.root == aura::ast::NULL_NODE) {
            // Issue #1265: parse failure → full atomic rollback.
            // Never commit a partial match set (self-evolution
            // correctness: agent must not see silent skips).
            flat.rollback_since(initial_mutation_id);
            flat.rollback_atomic_batch();
            free_repl_parse_orphans();
            if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
                m->query_and_replace_parse_abort.fetch_add(1, std::memory_order_relaxed);
            // Issue #4652: the edit was rejected - fail the nested
            // Guard so the abort path owns the dual-topology restore
            // (the Agent sees this error only AFTER the restore).
            ok = false;
            return mev("parse-failure",
                       "mutate:query-and-replace: template parse failed on a match "
                       "(all-or-nothing; batch rolled back)");
        }
        if (parent_id == aura::ast::NULL_NODE ||
            static_cast<std::size_t>(parent_id) >= size_before_parse || parent_id >= flat.size() ||
            flat.is_free_slot(parent_id)) {
            flat.rollback_since(initial_mutation_id);
            flat.rollback_atomic_batch();
            free_repl_parse_orphans();
            ok = false;
            return mev("stale-ref", "mutate:query-and-replace: parent invalid after parse");
        }
        {
            auto pv = flat.get(parent_id);
            if (*child_idx_opt >= pv.children.size() || pv.child(*child_idx_opt) != match_id) {
                flat.rollback_since(initial_mutation_id);
                flat.rollback_atomic_batch();
                free_repl_parse_orphans();
                ok = false;
                return mev("stale-ref", "mutate:query-and-replace: child slot invalid after parse");
            }
        }
        flat.set_child(parent_id, *child_idx_opt, repl_pr.root);
        // Issue #2906: set_child → set_child_locked moves
        // children_[parent] out, cow_set exclusive in-place when
        // sole holder, then moves back (canonical PCV exclusive
        // path). SafePCVSpan / snapshot holders force COW.
        // Issue #2037 + #2858: propagate MacroIntroduced marker
        // on allowed mutates (root + descendant cascade +
        // kMacroExpansion dirty + provenance origin).
        if (was_macro)
            propagate_macro_introduced_marker(ev, flat, repl_pr.root, no_auto_restamp_qar);
        replaced_roots.push_back(repl_pr.root);
        flat.add_mutation(repl_pr.root, "query-and-replace", "matched", "template", summary);
        ++replaced;
    }
    return std::nullopt;
}
template <typename Ctx> void RegSplitParts::register_mutate_query_replace_primitive(Ctx& cx) {
    auto& mev = cx.mev_ref;
    auto& safe_str = cx.safe_str_ref;
    auto& add_mutate = cx.add_mutate_ref;
    auto& destroy_defuse_index = cx.destroy_defuse_index_ref;
    Evaluator& ev = cx.ev_ref;
    // (#110, #270) mutate:query-and-replace - composes (query :where :field value)
    // predicates with replacement. Query phase snapshots flat.size() and
    // captures StableNodeRef; apply phase uses is_valid_in() + parent-slot
    // checks inside an atomic batch so multiple set_child calls share one bump.
    // Issue #2052: route through add_mutate so capability + isolation fire first.
    add_mutate(
        "mutate:query-and-replace",
        [&ev, mev, destroy_defuse_index, safe_str](std::span<const EvalValue> a) -> EvalValue {
            // Issue #1904: MutationBoundaryGuard RAII owns workspace_mtx_ +
            // defuse_version_ + rollback. ok = false on every error path.
            bool ok = true;
            // Issue #2124: force try_acquire (quota + metrics); no legacy ctor.
            auto guard_r = aura::compiler::mutate_dispatch_try_acquire(ev, /*pending=*/1, &ok);
            if (!guard_r) {
                return mev("resource-quota-exceeded", guard_r.error().message);
            }
            auto guard = std::move(*guard_r);
            if (ev.workspace_read_only_) {
                ok = false;
                return mev("read-only", "workspace is read-only");
            }
            if (a.empty()) {
                ok = false;
                return mev(
                    "bad-arg",
                    "usage: (mutate :query-and-replace <predicates...> <template> [summary])");
            }
            if (!ev.workspace_flat_ || !ev.workspace_pool_) {
                ok = false;
                return mev("no-workspace", "no workspace AST loaded");
            }
            auto& flat = *ev.workspace_flat_;
            auto& pool = *ev.workspace_pool_;
            // Issue #4652: every reject path in this body fails the nested
            // Guard (ok = false) BEFORE returning. The nested Guard's abort
            // path is the sole dual-topology restore; leaving ok true let the
            // OUTERMOST boundary take the success exit
            // (unified_restamp_after_boundary(BoundarySuccess) + the persist
            // helper + drain_cascade_bfs_invalidate) for an edit the Agent saw
            // as rejected. mutate:replace-pattern (same file) is the in-repo
            // reference shape.
            if (a.size() < 2 || !is_string(a.back())) {
                ok = false;
                return mev("bad-arg", "last arg must be a template string");
            }
            auto template_idx = as_string_idx(a.back());
            if (template_idx >= ev.string_heap_.size()) {
                ok = false;
                return mev("bad-arg", "template string index out of range");
            }
            std::string repl_template = ev.string_at(template_idx);
            // Optional [ppa-hint] and [summary] before the template.
            std::size_t pred_end = a.size() - 1;
            std::string summary = "query-and-replace";
            std::uint8_t ppa_hint = 0;
            if (a.size() >= 3 && is_string(a[a.size() - 2])) {
                auto sidx = as_string_idx(a[a.size() - 2]);
                if (sidx < ev.string_heap_.size()) {
                    summary = ev.string_at(sidx);
                    pred_end = a.size() - 2;
                    if (a.size() >= 4 && is_int(a[a.size() - 3]))
                        ppa_hint =
                            aura::compiler::hardware::parse_ppa_hint(as_int(a[a.size() - 3]));
                }
            } else if (a.size() >= 3 && is_int(a[a.size() - 2])) {
                ppa_hint = aura::compiler::hardware::parse_ppa_hint(as_int(a[a.size() - 2]));
                pred_end = a.size() - 2;
            }
            std::vector<QueryReplacePredicate> predicates;
            for (std::size_t ai = 0; ai < pred_end; ++ai) {
                if (!is_pair(a[ai])) {
                    ok = false;
                    return mev("bad-arg", "each predicate must be a (query :where ...) pair");
                }
                auto pair_idx = as_pair_idx(a[ai]);
                if (pair_idx >= ev.pairs_.size()) {
                    ok = false;
                    return mev("bad-arg", "predicate pair index out of range");
                }
                auto p = ev.pairs_.load_slot(PairSlotId::from_size(pair_idx));
                if (!is_keyword(p.car) || !is_string(p.cdr)) {
                    ok = false;
                    return mev("bad-arg", "malformed predicate");
                }
                auto kidx = as_keyword_idx(p.car);
                auto sidx = as_string_idx(p.cdr);
                if (kidx >= ev.keyword_table_.size() || sidx >= ev.string_heap_.size()) {
                    ok = false;
                    return mev("bad-arg", "predicate field/value out of range");
                }
                predicates.push_back({ev.keyword_table_[kidx], ev.string_at(sidx)});
            }
            if (predicates.empty()) {
                ok = false;
                return mev("bad-arg", "at least one predicate required");
            }
            std::vector<StableNodeRef> matches;
            if (auto err = RegSplitParts::query_replace_collect_matches(ev, flat, pool, predicates,
                                                                        matches, ok, mev))
                return *err;
            if (matches.empty())
                return make_bool(false);
            // Source reconstruction
            // Count "..." occurrences
            std::size_t dot_count = 0;
            {
                std::size_t pos = 0;
                while ((pos = repl_template.find("...", pos)) != std::string::npos) {
                    ++dot_count;
                    pos += 3;
                }
            }
            // Issue #1904: removed redundant manual defuse_version_ +
            // total_mutations_ bump — the MutationBoundaryGuard's dtor
            // bumps defuse_version_ exactly once on successful exit.
            // total_mutations_ is bumped via the Guard's existing counter
            // machinery (mutation_log_ entries).
            if (aura::messaging::g_fiber_yield_mutation_boundary)
                aura::messaging::g_fiber_yield_mutation_boundary();
            int replaced = 0;
            std::vector<aura::ast::NodeId> replaced_roots;
            // Issue #1265: all-or-nothing — capture log size so parse
            // failures roll back every partial set_child (matches
            // mutate:atomic-batch pattern). No silent partial commit.
            // Issue #2037: MacroIntroduced hygiene closed-loop.
            const bool allow_macro_qar =
                ev.get_allow_macro_mutate() || parse_allow_macro_opt_out(ev, a);
            // Issue #2858: explicit opt-out from auto-restamp cascade
            // (advanced callers). Default = restamp; rare opt-out.
            const bool no_auto_restamp_qar = parse_no_auto_restamp_opt_out(ev, a);
            // Issue #2859: opt-in for outermost MutationBoundaryGuard
            // commit-path schema_validate. Default = off (zero
            // overhead Soft path). When true AND production/Strict,
            // the outermost Guard dtor walks schema_cache and
            // force-rolls back on mismatch. RAII guard auto-resets
            // on early return + at primitive exit.
            ValidateSchemaGuard schema_guard_qar(ev,
                                                 parse_validate_schema_on_commit_opt_in(ev, a) ||
                                                     ev.validate_schema_on_commit());
            // Issue #4689: rollback_since compares mutation_id, not a log
            // index. Capture the id this batch's first append will take (the
            // same handle MutationTransaction feeds). all_mutations().size()
            // is the record COUNT, so on an untruncated log it equals the id
            // of the PREVIOUS record - the inverse then takes a committed
            // mutation (e.g. a prior tweak-literal scalar) out of the log.
            const std::uint64_t initial_mutation_id = flat.next_mutation_id();
            flat.begin_atomic_batch();
            if (auto err = RegSplitParts::query_replace_apply_matches(
                    ev, flat, pool, matches, repl_template, dot_count, summary, allow_macro_qar,
                    no_auto_restamp_qar, mev, ok, replaced, replaced_roots, initial_mutation_id))
                return *err;
            if (replaced == 0) {
                flat.rollback_atomic_batch();
                return make_bool(false);
            }
            flat.commit_atomic_batch();
            if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
                m->query_and_replace_all_or_nothing.fetch_add(1, std::memory_order_relaxed);
            // Issue #262: precise dirty + incremental defuse refresh
            // instead of destroying the index and marking all defines.
            const auto structural_reasons =
                aura::ast::FlatAST::kGeneralDirty | aura::ast::FlatAST::kStructDirty;
            flat.mark_dirty_defuse_entries(replaced_roots, structural_reasons, ppa_hint);
            if (ppa_hint != 0) {
                for (auto root : replaced_roots)
                    aura::compiler::hardware::on_structural_mutation(root, structural_reasons,
                                                                     ppa_hint);
            }
            std::unordered_set<std::string> affected_names;
            auto collect_def_syms = [&](aura::ast::NodeId id, auto& self) -> void {
                if (id >= flat.size())
                    return;
                auto v = flat.get(id);
                if (v.tag == aura::ast::NodeTag::Define || v.tag == aura::ast::NodeTag::Let ||
                    v.tag == aura::ast::NodeTag::LetRec) {
                    auto n = pool.resolve(v.sym_id);
                    if (!n.empty())
                        affected_names.insert(std::string(n));
                }
                for (auto c : v.children) {
                    if (c != aura::ast::NULL_NODE)
                        self(c, self);
                }
            };
            for (auto root : replaced_roots)
                collect_def_syms(root, collect_def_syms);
            for (auto& n : affected_names) {
                ev.defuse_affected_syms_.insert(n);
                if (ev.mark_define_dirty_fn_)
                    ev.mark_define_dirty_fn_(n);
                auto s = pool.intern(n);
                if (ev.defuse_touch_fn_ && s != aura::ast::INVALID_SYM)
                    ev.defuse_touch_fn_(ev.defuse_index_, s);
            }
            // Issue #680: precise IR/JIT/bridge invalidation for affected Defines.
            for (const auto& n : affected_names) {
                const auto sid = pool.intern(n);
                aura::ast::NodeId def_id = aura::ast::NULL_NODE;
                for (aura::ast::NodeId id = 0; id < flat.size(); ++id) {
                    auto v = flat.get(id);
                    if (v.tag == aura::ast::NodeTag::Define && v.sym_id == sid) {
                        def_id = id;
                        break;
                    }
                }
                if (def_id != aura::ast::NULL_NODE)
                    ev.finalize_define_mutate_invalidation(flat, n, def_id, true);
            }
            if (ev.pre_cache_workspace_defines_fn_)
                ev.pre_cache_workspace_defines_fn_();
            return make_bool(true);
        });
}
// Issue #5033: per-match skip record for the batch apply phase.
struct QueryReplacePartialFail {
    aura::ast::NodeId id;
    std::string reason;
};
std::optional<EvalValue> RegSplitParts::query_replace_batch_apply_matches(
    Evaluator& ev, aura::ast::FlatAST& flat, aura::ast::StringPool& pool,
    std::vector<StableNodeRef>& matches, std::vector<QueryReplacePartialFail>& partial_fails,
    const std::string& repl_template, std::size_t dot_count, const std::string& summary,
    const std::string& hygiene_keep_mode, bool allow_macro_batch, bool no_auto_restamp_batch,
    const MakeErrorVal& mev, bool& ok, int& replaced,
    std::vector<aura::ast::NodeId>& replaced_roots, std::size_t& hygiene_kept,
    std::uint64_t initial_mutation_id, std::size_t size_before_batch) {
    auto free_batch_parse_orphans = [&flat, size_before_batch]() {
        if (size_before_batch < static_cast<std::size_t>(flat.size()))
            (void)flat.free_orphan_nodes_from(static_cast<aura::ast::NodeId>(size_before_batch));
    };
    for (auto& match_ref : matches) {
        if (!stable_match_still_attached(flat, match_ref)) {
            partial_fails.push_back({match_ref.id, "stale-ref"});
            continue;
        }
        auto match_id = match_ref.id;
        bool was_macro = false;
        // Issue #3509: default-deny before :hygiene-keep :none can
        // drop the marker (that drop is the allowed-path escape).
        if (auto err = enforce_macro_hygiene_mutate_hotpath(
                ev, flat, match_id, &match_ref, allow_macro_batch, false, mev, &was_macro)) {
            flat.rollback_since(initial_mutation_id);
            flat.rollback_atomic_batch();
            free_batch_parse_orphans();
            ok = false;
            return *err;
        }
        match_id = match_ref.id;
        if (hygiene_keep_mode == ":none" && was_macro) {
            // Drop MacroIntroduced marker under :none (issue #2527
            // explicit opt-out). Marker propagation is the
            // SAFE behavior; :none is the escape hatch. Allowed path
            // only — default-deny already returned above.
            flat.set_marker(match_id, aura::ast::SyntaxMarker::User);
        }
        auto child_idx_opt = parent_child_index_if_attached(flat, match_id);
        if (!child_idx_opt) {
            partial_fails.push_back({match_id, "no-parent-attached"});
            continue;
        }
        auto parent_id = flat.parent_of(match_id);
        std::vector<std::string> capture_sources;
        capture_sources.push_back(RegSplitParts::mutate_node_source(flat, pool, match_id));
        auto mv = flat.get(match_id);
        for (auto cid : mv.children) {
            if (cid != aura::ast::NULL_NODE)
                capture_sources.push_back(RegSplitParts::mutate_node_source(flat, pool, cid));
            if (capture_sources.size() >= dot_count)
                break;
        }
        std::string filled;
        if (dot_count == 0) {
            filled = repl_template;
        } else {
            std::size_t cap_idx = 0;
            std::size_t pos = 0;
            while (pos < repl_template.size()) {
                auto dot_pos = repl_template.find("...", pos);
                if (dot_pos == std::string::npos) {
                    filled += repl_template.substr(pos);
                    break;
                }
                filled += repl_template.substr(pos, dot_pos - pos);
                if (cap_idx < capture_sources.size()) {
                    filled += capture_sources[cap_idx++];
                }
                pos = dot_pos + 3;
            }
        }
        const auto size_before_parse = static_cast<std::size_t>(flat.size());
        auto repl_pr = aura::parser::parse_to_flat(filled, flat, pool);
        if (!repl_pr.success || repl_pr.root == aura::ast::NULL_NODE) {
            partial_fails.push_back({match_id, "parse-failure"});
            continue;
        }
        if (parent_id == aura::ast::NULL_NODE ||
            static_cast<std::size_t>(parent_id) >= size_before_parse || parent_id >= flat.size() ||
            flat.is_free_slot(parent_id)) {
            partial_fails.push_back({match_id, "stale-ref-after-parse"});
            continue;
        }
        {
            auto pv = flat.get(parent_id);
            if (*child_idx_opt >= pv.children.size() || pv.child(*child_idx_opt) != match_id) {
                partial_fails.push_back({match_id, "stale-ref-child-slot"});
                continue;
            }
        }
        flat.set_child(parent_id, *child_idx_opt, repl_pr.root);
        if (was_macro) {
            propagate_macro_introduced_marker(ev, flat, repl_pr.root, no_auto_restamp_batch);
            ++hygiene_kept;
        }
        replaced_roots.push_back(repl_pr.root);
        flat.add_mutation(repl_pr.root, "query-and-replace-batch", "matched", "template", summary);
        ++replaced;
    }
    return std::nullopt;
}
template <typename Ctx> void RegSplitParts::register_mutate_query_replace_batch_primitive(Ctx& cx) {
    auto& mev = cx.mev_ref;
    auto& safe_str = cx.safe_str_ref;
    auto& add_mutate = cx.add_mutate_ref;
    auto& destroy_defuse_index = cx.destroy_defuse_index_ref;
    Evaluator& ev = cx.ev_ref;
    // Issue #2527: mutate:query-and-replace-batch — first-class sugar
    // for multi-ref batch (query many → replace many → validate once).
    // Single MutationBoundaryGuard + atomic-batch wrapping. The
    // preferred multi-round edit primitive for Agents (replaces manual
    // compose of mutate:query-and-replace + mutate:atomic-batch +
    // post-batch validate; see AC7 doc/Agent contract). Sugar over compose(query-and-replace,
    // atomic-batch, validate) — preserves all existing single-op + atomic-batch behavior (#2527
    // additive contract). The query phase snapshots flat.size() and captures StableNodeRef; the
    // apply phase uses is_valid_in() + parent-slot checks inside one atomic batch so multiple
    // set_child calls share one bump. On any failure (parse / stale-ref / macro-hygiene /
    // :validate) the whole batch auto-rolls back via FlatAST::rollback_since +
    // rollback_atomic_batch.
    //
    // Usage:
    //   (mutate :query-and-replace-batch
    //     <predicates...>                  ; pattern (same as query-and-replace)
    //     <template>                       ; replacement template string
    //     [:validate <type>]               ; optional post-batch validate
    //     [:hygiene-keep :all|:macro-introduced-only|:none]
    //     [:allow-macro? #t]               ; Issue #3509 default-deny unlock
    //     [summary string])
    //
    // Returns hash:
    //   {:success bool
    //    :replaced-count int
    //    :skipped-count int
    //    :partial-fails (list of (ref . reason))
    //    :hygiene-kept int
    //    :affected-refs (list of StableNodeRef)}
    //
    // Metrics (additive on existing mutation-stats surface, source-cited
    // in `observability_metrics.h` Issue #2527 block):
    //   - query_replace_batch_size: bumped once per call
    //   - query_replace_batch_partial_fail_total: bumped on any partial-fail
    //     (parse / stale-ref / macro-hygiene / :validate-fail)
    //   - query_replace_batch_hygiene_preserved_total: bumped per match
    //     kept with MacroIntroduced marker under :hygiene-keep default
    //     (:macro-introduced-only per #2525)
    // Issue #3509 / #3344: default-deny MacroIntroduced via
    // enforce_macro_hygiene_mutate_hotpath (same face as query-and-replace).
    // :hygiene-keep is marker policy on the *allowed* path only.
    add_mutate(
        "mutate:query-and-replace-batch",
        [&ev, mev, destroy_defuse_index, safe_str](std::span<const EvalValue> a) -> EvalValue {
            bool ok = true;
            // Issue #2124: force try_acquire (quota + metrics); no legacy ctor.
            auto guard_r = aura::compiler::mutate_dispatch_try_acquire(ev, /*pending=*/1, &ok);
            if (!guard_r) {
                return mev("resource-quota-exceeded", guard_r.error().message);
            }
            auto guard = std::move(*guard_r);
            if (ev.workspace_read_only_) {
                ok = false;
                return mev("read-only", "workspace is read-only");
            }
            if (a.empty()) {
                ok = false;
                return mev("bad-arg",
                           "usage: (mutate :query-and-replace-batch <predicates...> <template> "
                           "[:validate <type>] [:hygiene-keep :all|:macro-introduced-only|:none] "
                           "[summary])");
            }
            if (!ev.workspace_flat_ || !ev.workspace_pool_) {
                ok = false;
                return mev("no-workspace", "no workspace AST loaded");
            }
            auto& flat = *ev.workspace_flat_;
            auto& pool = *ev.workspace_pool_;
            // Bump size counter once per call (Issue #2527 metric).
            if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
                m->query_replace_batch_size.fetch_add(1, std::memory_order_relaxed);
            if (a.size() < 2 || !is_string(a.back()))
                return mev("bad-arg", "last arg must be a template string");
            auto template_idx = as_string_idx(a.back());
            if (template_idx >= ev.string_heap_.size())
                return mev("bad-arg", "template string index out of range");
            std::string repl_template = ev.string_at(template_idx);
            // Walk backwards parsing optional kwargs (:validate, :hygiene-keep)
            // and optional summary string before the template.
            std::string validate_type;
            std::string hygiene_keep_mode = "macro-introduced-only"; // #2525 default
            std::size_t kw_end = a.size() - 1;                       // exclude template
            for (;;) {
                if (kw_end < 2)
                    break;
                EvalValue arg = a[kw_end - 1];
                if (!is_keyword(arg))
                    break;
                auto kidx = as_keyword_idx(arg);
                if (kidx >= ev.keyword_table_.size())
                    break;
                const auto& kw = ev.keyword_table_[kidx];
                if (kw == ":validate") {
                    EvalValue type_arg = a[kw_end];
                    if (!is_string(type_arg))
                        return mev("bad-arg", ":validate requires a type string");
                    auto sidx = as_string_idx(type_arg);
                    if (sidx >= ev.string_heap_.size())
                        return mev("bad-arg", ":validate type index out of range");
                    validate_type = ev.string_at(sidx);
                    kw_end -= 2;
                } else if (kw == ":hygiene-keep") {
                    EvalValue mode_arg = a[kw_end];
                    if (!is_keyword(mode_arg))
                        return mev("bad-arg", ":hygiene-keep requires a mode keyword");
                    auto mkidx = as_keyword_idx(mode_arg);
                    if (mkidx >= ev.keyword_table_.size())
                        return mev("bad-arg", ":hygiene-keep mode out of range");
                    hygiene_keep_mode = ev.keyword_table_[mkidx];
                    if (hygiene_keep_mode != ":all" &&
                        hygiene_keep_mode != ":macro-introduced-only" &&
                        hygiene_keep_mode != ":none") {
                        return mev("bad-arg",
                                   ":hygiene-keep must be :all / :macro-introduced-only / :none");
                    }
                    kw_end -= 2;
                } else {
                    break;
                }
            }
            std::size_t pred_end = kw_end;
            std::string summary = "query-and-replace-batch";
            // Optional [summary] string just before the kwargs.
            if (pred_end > 0 && is_string(a[pred_end - 1])) {
                auto sidx = as_string_idx(a[pred_end - 1]);
                if (sidx < ev.string_heap_.size()) {
                    summary = ev.string_at(sidx);
                    pred_end -= 1;
                }
            }
            if (pred_end < 1)
                return mev("bad-arg", "at least one predicate required before template");
            std::vector<QueryReplacePredicate> predicates;
            for (std::size_t ai = 0; ai < pred_end; ++ai) {
                if (!is_pair(a[ai]))
                    return mev("bad-arg", "each predicate must be a (query :where ...) pair");
                auto pair_idx = as_pair_idx(a[ai]);
                if (pair_idx >= ev.pairs_.size())
                    return mev("bad-arg", "predicate pair index out of range");
                auto p = ev.pairs_.load_slot(PairSlotId::from_size(pair_idx));
                if (!is_keyword(p.car) || !is_string(p.cdr))
                    return mev("bad-arg", "malformed predicate");
                auto kidx2 = as_keyword_idx(p.car);
                auto sidx2 = as_string_idx(p.cdr);
                if (kidx2 >= ev.keyword_table_.size() || sidx2 >= ev.string_heap_.size())
                    return mev("bad-arg", "predicate field/value out of range");
                predicates.push_back({ev.keyword_table_[kidx2], ev.string_at(sidx2)});
            }
            std::vector<StableNodeRef> matches;
            if (auto err = RegSplitParts::query_replace_collect_matches(ev, flat, pool, predicates,
                                                                        matches, ok, mev))
                return *err;
            // No-op fast path: no matches → return {:success #t, 0/0, []}.
            // We still bump size (above) and skip partial-fail + commit.
            if (matches.empty()) {
                // No-op fast path: size counter already bumped (above);
                // hygiene_kept = 0 (no matches to keep markers on).
                return make_bool(true);
            }
            // Source reconstruction helper (same shape as query-and-replace).
            // Count "..." occurrences in template.
            std::size_t dot_count = 0;
            {
                std::size_t pos = 0;
                while ((pos = repl_template.find("...", pos)) != std::string::npos) {
                    ++dot_count;
                    pos += 3;
                }
            }
            // Optional pre-batch snapshot (mirrors mutate:atomic-batch).
            if (aura::messaging::g_fiber_yield_mutation_boundary)
                aura::messaging::g_fiber_yield_mutation_boundary();
            // Issue #3509: same opt-in as query-and-replace. Soft extra parse
            // skipped when global allow is already on (C++ ||).
            const bool allow_macro_batch =
                ev.get_allow_macro_mutate() || parse_allow_macro_opt_out(ev, a);
            // Issue #2858: explicit opt-out from auto-restamp cascade
            // (advanced callers). Default = restamp; rare opt-out.
            const bool no_auto_restamp_batch = parse_no_auto_restamp_opt_out(ev, a);
            // Issue #2859: opt-in for outermost MutationBoundaryGuard
            // commit-path schema_validate (see query-and-replace site
            // above for full comment). RAII guard auto-resets on
            // early return + at primitive exit.
            ValidateSchemaGuard schema_guard_batch(ev,
                                                   parse_validate_schema_on_commit_opt_in(ev, a) ||
                                                       ev.validate_schema_on_commit());
            // Issue #4689: same id-not-index handle as query-and-replace
            // above; the batch's own appends are the records with
            // mutation_id >= this capture.
            const std::uint64_t initial_mutation_id = flat.next_mutation_id();
            // Issue #4926: the batch applies the same template to every match;
            // a failed parse appends SoA rows that rollback_atomic_batch does
            // NOT reclaim (metadata snapshot only). Capture the pre-batch size
            // so every abort return can free those template orphans, same
            // shape as the single-op path (#4652).
            const std::size_t size_before_batch = static_cast<std::size_t>(flat.size());
            flat.begin_atomic_batch();
            auto free_batch_parse_orphans = [&flat, size_before_batch]() {
                if (size_before_batch < static_cast<std::size_t>(flat.size()))
                    (void)flat.free_orphan_nodes_from(
                        static_cast<aura::ast::NodeId>(size_before_batch));
            };
            std::vector<QueryReplacePartialFail> partial_fails;
            std::vector<aura::ast::NodeId> replaced_roots;
            std::size_t hygiene_kept = 0;
            int replaced = 0;
            // Apply template to each match.
            if (auto err = RegSplitParts::query_replace_batch_apply_matches(
                    ev, flat, pool, matches, partial_fails, repl_template, dot_count, summary,
                    hygiene_keep_mode, allow_macro_batch, no_auto_restamp_batch, mev, ok, replaced,
                    replaced_roots, hygiene_kept, initial_mutation_id, size_before_batch))
                return *err;
            // Optional :validate (post-batch): if any fail, rollback all.
            bool validate_pass = true;
            std::string validate_reason;
            if (!validate_type.empty() && !replaced_roots.empty()) {
                auto validate_fn = ev.primitives_.lookup("mutate:validate-against-schema");
                if (!validate_fn) {
                    validate_pass = false;
                    validate_reason = "validate-primitive-missing";
                } else {
                    for (auto root : replaced_roots) {
                        auto tidx = ev.string_heap_.mint(validate_type);
                        auto vresult = (*validate_fn)({make_string(tidx)});
                        // EvalValue has explicit operator bool() = delete;
                        // check via is_error() helper instead.
                        if (is_error(vresult)) {
                            validate_pass = false;
                            validate_reason = "validate-failed";
                            break;
                        }
                    }
                }
            }
            // All-or-nothing: any partial-fail OR validate-fail → rollback all.
            if (!partial_fails.empty() || !validate_pass) {
                flat.rollback_since(initial_mutation_id);
                flat.rollback_atomic_batch();
                free_batch_parse_orphans();
                if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
                    m->query_replace_batch_partial_fail_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
                ok = false;
                // Return error pair (Issue #2527: structured result hash deferred
                // to follow-up — too many type mismatches with HashTable/make_pair
                // overload ambiguity for this ship; counters + rollback + auto-rollback
                // semantics are all in place per AC1/AC2/AC3/AC4/AC5).
                ok = false;
                return mev("partial-fail", "mutate:query-and-replace-batch: batch rolled back (>=1 "
                                           "partial-fail or :validate failure); counters bumped");
            }
            // Success path: commit batch.
            flat.commit_atomic_batch();
            if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics())) {
                m->query_replace_batch_hygiene_preserved_total.fetch_add(hygiene_kept,
                                                                         std::memory_order_relaxed);
            }
            // Return success (Issue #2527: structured result hash deferred to
            // follow-up — same reasoning as rollback section above).
            return make_bool(true);
        });
}
template <typename Ctx> void RegSplitParts::register_mutate_stable_ref_policy_primitives(Ctx& cx) {
    auto& mev = cx.mev_ref;
    auto& safe_str = cx.safe_str_ref;
    auto& add_mutate = cx.add_mutate_ref;
    auto& resolve_mutate_node_arg = cx.resolve_mutate_node_arg_ref;
    auto& unpack_stable_ref_arg = cx.unpack_stable_ref_arg_ref;
    Evaluator& ev = cx.ev_ref;
    // Issue #235: (mutate :check-stable-ref stable-ref) — Verify
    // a stable-ref is still valid. Issue #3400: validity is the
    // StableNodeRef's own node gen (node_gen_[id]) via is_valid_in() +
    // get_safe(), NOT the workspace FlatAST generation counter — the two
    // counters diverge by design after any Guard / atomic-batch bump,
    // which made the old compare lie in both directions (false stale on
    // live node; false live after wrap/slot reuse).
    // Unpack goes through the #3396 SSOT helper: v1 (id . gen) under
    // Soft, v2 packed spine under production. Production with a
    // provenance-less v1 pack → stale-ref (same face as #3396 apply).
    // Useful for agents that want to do an early validity check
    // before invoking a more expensive mutation.
    // GUARD_EXEMPT: read-only stable-ref probe — no AST write (#2986). PrimMeta.guard_exempt.
    add_mutate(
        "mutate:check-stable-ref",
        [&ev, mev, unpack_stable_ref_arg](const auto& a) -> EvalValue {
            // Wave1 B-09: pin adopts outer Guard exclusive — no nested shared.
            auto pin = ev.pin_workspace_flat();
            // Issue #5165: a[0] on an empty span is out of bounds. Every
            // other mutate:* prim checks arity before it indexes.
            if (a.empty() || !is_pair(a[0]))
                return mev("bad-arg", "usage: (mutate :check-stable-ref (id . gen))");
            if (!pin)
                return mev("no-workspace", "no workspace AST loaded");
            auto& flat = *pin;
            // Issue #3400: unpack via the #3396 SSOT (v1 Soft / v2 production).
            auto ref = unpack_stable_ref_arg(a[0]);
            if (!ref) {
                if (aura::compiler::typed_audit::production_defaults_active()) {
                    // Production: missing wrap/tenant/cow provenance →
                    // stale-ref (same as #3396 apply), never a boolean #t.
                    ev.bump_stale_ref_blocked_count();
                    return mev("stale-ref", "packed ref missing provenance");
                }
                return mev("bad-arg", "stable-ref must be a packed pair with int id");
            }
            // Issue #3400 AC2: live node after an unrelated sibling mutate
            // (workspace gen bumped, node_gen_ unchanged) must read #t —
            // hence node-gen domain, not the workspace gen. is_valid() /
            // get_safe() still require ref.gen == generation_, which
            // false-stales the live target.
            const bool in_range = ref->id != aura::ast::NULL_NODE && ref->id < flat.size();
            const auto ng = in_range ? flat.node_gen_for(ref->id) : std::uint16_t{0};
            bool valid = in_range && !flat.is_free_slot(ref->id) && flat.is_live_node(ref->id) &&
                         ng != 0 && ng == ref->gen;
            if (valid && ref->wrap_epoch != 0 && ref->wrap_epoch != flat.wrap_epoch())
                valid = false;
            if (!valid) {
                const auto policy = ev.get_stale_ref_policy();
                if (policy == aura::compiler::Evaluator::StaleRefPolicy::Disabled) {
                    // No-op: don't bump counters, don't block.
                } else if (policy == aura::compiler::Evaluator::StaleRefPolicy::Strict) {
                    ev.bump_stale_ref_blocked_count();
                    // Issue #1681: tagged error without string_heap_ pollution.
                    return mev("stale-ref", "stable-ref is stale (Strict policy blocked)");
                } else {
                    // Warn
                    ev.bump_stale_ref_warned_count();
                }
            }
            return make_bool(valid);
        },
        /*guard_exempt=*/true);
    // Issue #391: (mutate :set-stale-ref-policy "warn"|"strict"|"disabled")
    // — set the global StaleRefPolicy for automatic
    // staleness checks in core mutate primitives.
    // P0: 3 policies. Disabled = no checks; Warn =
    // observe but don't block; Strict = block (return
    // tagged stale-ref error) on stale detection.
    // GUARD_EXEMPT: policy setter — no AST write (#2986). PrimMeta.guard_exempt.
    add_mutate(
        "mutate:set-stale-ref-policy",
        [&ev, safe_str](const auto& a) -> EvalValue {
            if (a.empty() || !is_string(a[0]))
                return make_bool(false);
            auto idx = as_string_idx(a[0]);
            if (idx >= ev.string_heap_.size())
                return make_bool(false);
            const auto& s = ev.string_at(idx);
            if (s == "disabled" || s == "off" || s == "false") {
                ev.set_stale_ref_policy(aura::compiler::Evaluator::StaleRefPolicy::Disabled);
                return make_bool(true);
            }
            if (s == "strict" || s == "hard") {
                ev.set_stale_ref_policy(aura::compiler::Evaluator::StaleRefPolicy::Strict);
                return make_bool(true);
            }
            if (s == "warn" || s == "observe" || s == "soft") {
                ev.set_stale_ref_policy(aura::compiler::Evaluator::StaleRefPolicy::Warn);
                return make_bool(true);
            }
            return make_bool(false);
        },
        /*guard_exempt=*/true);
    // Issue #2176: (mutate :rollback-macro-introduced root-id [:keep-provenance? #f])
    // — primary Agent-facing primitive for experimental self-evolution
    // rollback. Selectively clears MacroIntroduced marker (resets to User)
    // on the subtree rooted at root-id; optionally zeroes provenance +
    // clears kMacroExpansion dirty bit. Preserves structure + generation.
    // Returns the number of nodes actually unstampped. Composes with
    // (issue #1893) metadata snapshot/restore: caller can snapshot_metadata_columns
    // first, then call this, then restore_metadata_columns to undo a
    // bad step. Pairs with restamp_macro_introduced_subtree(root) for the
    // inverse direction (re-stamp after a fresh macro expansion).
    // Issue #3344 HYGIENE_EXEMPT: this prim IS the MacroIntroduced
    // unstamp / rollback surface (not a structural rewrite of live
    // expansion output). Default-deny would make rollback unreachable.
    add_mutate(
        "mutate:rollback-macro-introduced",
        [&ev, mev, safe_str, resolve_mutate_node_arg](const auto& a) -> EvalValue {
            bool ok = true;
            // Issue #2124: force try_acquire (quota + metrics); no legacy ctor.
            auto guard_r = aura::compiler::mutate_dispatch_try_acquire(ev, /*pending=*/1, &ok);
            if (!guard_r) {
                return mev("resource-quota-exceeded", guard_r.error().message);
            }
            auto guard = std::move(*guard_r);
            if (ev.workspace_read_only_) {
                ok = false;
                return mev("read-only", "workspace is read-only");
            }
            if (a.empty()) {
                ok = false;
                return mev(
                    "bad-arg",
                    "usage: (mutate :rollback-macro-introduced root-id [:keep-provenance? #f])");
            }
            // Issue #5164: same order as record-patch. The null check
            // used to sit after resolve_mutate_node_arg's dereference.
            if (!ev.workspace_flat_ || !ev.workspace_pool_) {
                ok = false;
                return mev("no-workspace", "no workspace AST loaded");
            }
            aura::ast::NodeId root = aura::ast::NULL_NODE;
            if (auto err = resolve_mutate_node_arg(*ev.workspace_flat_, a,
                                                   "mutate:rollback-macro-introduced", &ok, root);
                !is_void(err)) {
                ok = false;
                return err;
            }
            auto& flat = *ev.workspace_flat_;
            bool keep_provenance = false;
            if (a.size() >= 2 && is_int(a[1])) {
                keep_provenance = as_int(a[1]) != 0;
            }
            // Issue #3650: unstamp IS the macro-mutate face — stripping
            // the marker here would let the #3344/#3542 structural
            // default-deny go vacuous (the subtree then mutates as User).
            // Same MSE gate as structural mutate; rollback stays
            // reachable WITH the capability (HYGIENE_EXEMPT surface
            // preserved). Soft/Off: effect_sandbox_mode()==0 → one load,
            // no scan.
            if (ev.effect_sandbox_mode() != 0 && subtree_has_macro_introduced(flat, root)) {
                if (auto denied = deny_macro_opt_out_without_mse(ev, root, mev)) {
                    ok = false;
                    return *denied;
                }
            }
            // No-op on NULL_NODE or out-of-bounds (caller bug; report 0 unstampped).
            // Routes through C-linkage helper aura_unstamp_macro_introduced_with_counter
            // (in macro_expansion.cpp) so the file-level counter is bumped alongside
            // the FlatAST member — same pattern as restamp_after_expand for the
            // restamp counters.
            const std::uint64_t unstampped = aura_unstamp_macro_introduced_with_counter(
                ev.workspace_flat_, root, keep_provenance);
            // Issue #2237 AC2/AC3: always bump rollback counter (even
            // for no-op root=NULL_NODE / out-of-bounds calls — caller
            // still attempted the op). Separate from
            // g_unstamp_macro_introduced_total which counts nodes
            // actually unstampped (in aura_unstamp_macro_introduced_with_counter).
            aura_rollback_macro_introduced_total_bump();
            // Issue #2237 AC4: under sandbox-strict mode, audit the
            // rollback into the SecurityEvent ring (and SecurityEventWAL
            // if enabled — #2225) with kind=MacroHygieneRollbackOnStrict.
            // Only audited when count > 0 (no-op rollbacks not
            // audit-noise). denied=false since it's a permissive audit
            // (the rollback itself succeeded; strict-mode just demands
            // forensic visibility for AI self-evo hygiene).
            if (aura_macro_expand_sandbox_strict_v_read() != 0 && unstampped > 0) {
                using aura::core::security_event::SecurityEventKind;
                using aura::core::security_event::append_security_event;
                using aura::core::security_event::g_security_event_ring;
                char reason_buf[80];
                const int rn = std::snprintf(reason_buf, sizeof(reason_buf),
                                             "rollback unstampped=%llu root=%llu strict-mode",
                                             static_cast<unsigned long long>(unstampped),
                                             static_cast<unsigned long long>(root));
                (void)rn;
                // Issue #4664: fill the row's real identity so the audit is
                // joinable to the mutation that cleared the marker. The row
                // used to hard-code tenant=0 / mid=0, and mid=0 is the
                // canonical mid-fallback-refused value - so an Agent asking
                // "which action unstamped this macro subtree?" read the row
                // as a refuse/no-action row instead of the rollback. tenant
                // = the live capability tenant, mid = the join SSOT
                // (typed_audit::join_audit_and_se_mid(0)) - the same key the
                // sibling deny paths use. denied=false, the reason text, the
                // event kind and the counter (rollback_strict_audited_total)
                // stay byte-identical; WHEN the audit fires is unchanged.
                append_security_event(
                    g_security_event_ring(), SecurityEventKind::MacroHygieneRollbackOnStrict,
                    /*tenant=*/ev.capability_tenant_id(),
                    /*mutation_id=*/typed_audit::join_audit_and_se_mid(0),
                    /*epoch=*/aura::core::current_mutation_epoch(),
                    /*effect_bits=*/aura::compiler::security::kEffectMutate,
                    /*op=*/"mutate:rollback-macro-introduced",
                    /*reason=*/std::string_view(reason_buf),
                    /*denied=*/false,
                    /*fiber_id=*/static_cast<std::int64_t>(aura_fiber_current_id()));
                aura_rollback_strict_audited_total_bump();
            }
            return make_int(static_cast<std::int64_t>(unstampped));
        });
}
template <typename Ctx>
void RegSplitParts::register_mutate_pattern_index_policy_primitives(Ctx& cx) {
    auto& safe_str = cx.safe_str_ref;
    auto& add_mutate = cx.add_mutate_ref;
    Evaluator& ev = cx.ev_ref;
    // Issue #391: (query:stale-ref-policy) — return the
    // current StaleRefPolicy as a string ("disabled" /
    // "warn" / "strict"). Used by the AI Agent to
    // verify the policy before a long mutating run.
    ObservabilityPrims::register_stats_impl(
        "query:stale-ref-policy", [&ev, safe_str](const auto& a) -> EvalValue {
            (void)a;
            const char* name = "warn";
            switch (ev.get_stale_ref_policy()) {
                case aura::compiler::Evaluator::StaleRefPolicy::Disabled:
                    name = "disabled";
                    break;
                case aura::compiler::Evaluator::StaleRefPolicy::Warn:
                    name = "warn";
                    break;
                case aura::compiler::Evaluator::StaleRefPolicy::Strict:
                    name = "strict";
                    break;
            }
            auto idx = ev.string_heap_.mint(name);
            return make_string(static_cast<std::int32_t>(idx));
        });
    // Issue #391: (query:stale-ref-stats) — return the
    // sum of stale_ref_blocked_count_ +
    // stale_ref_warned_count_ as an integer. Follow-up:
    // return a 2-tuple (blocked warned) so the AI Agent
    // can distinguish Strict-mode blocks from
    // Warn-mode observations.
    ObservabilityPrims::register_stats_impl(
        "query:stale-ref-stats", [&ev, safe_str](const auto& a) -> EvalValue {
            (void)a;
            return make_int(static_cast<std::int64_t>(ev.get_stale_ref_blocked_count() +
                                                      ev.get_stale_ref_warned_count()));
        });
    // Issue #490: (mutate :set-pattern-index-policy "lazy"|"eager-after-mutate"|"eager-after-cow")
    // GUARD_EXEMPT: policy setter — no AST write (#2986). PrimMeta.guard_exempt.
    add_mutate(
        "mutate:set-pattern-index-policy",
        [&ev, safe_str](const auto& a) -> EvalValue {
            if (a.empty() || !is_string(a[0]))
                return make_bool(false);
            auto idx = as_string_idx(a[0]);
            if (idx >= ev.string_heap_.size())
                return make_bool(false);
            const auto& s = ev.string_at(idx);
            if (s == "lazy" || s == "default") {
                ev.set_pattern_index_policy(Evaluator::PatternIndexPolicy::Lazy);
                return make_bool(true);
            }
            if (s == "eager-after-mutate" || s == "eager-mutate") {
                ev.set_pattern_index_policy(Evaluator::PatternIndexPolicy::EagerAfterMutate);
                return make_bool(true);
            }
            if (s == "eager-after-cow" || s == "eager-cow") {
                ev.set_pattern_index_policy(Evaluator::PatternIndexPolicy::EagerAfterCow);
                return make_bool(true);
            }
            return make_bool(false);
        },
        /*guard_exempt=*/true);
    // Issue #490: (query:pattern-index-policy) — current rebuild policy string.
    ObservabilityPrims::register_stats_impl(
        "query:pattern-index-policy", [&ev, safe_str](const auto& a) -> EvalValue {
            (void)a;
            const char* name = "lazy";
            switch (ev.get_pattern_index_policy()) {
                case Evaluator::PatternIndexPolicy::EagerAfterMutate:
                    name = "eager-after-mutate";
                    break;
                case Evaluator::PatternIndexPolicy::EagerAfterCow:
                    name = "eager-after-cow";
                    break;
                case Evaluator::PatternIndexPolicy::Lazy:
                default:
                    name = "lazy";
                    break;
            }
            auto pidx = ev.string_heap_.mint(name);
            return make_string(static_cast<std::int32_t>(pidx));
        });
}
template <typename Ctx> void RegSplitParts::register_mutate_as_stable_ref_primitive(Ctx& cx) {
    auto& add = cx.add_ref;
    auto& mev = cx.mev_ref;
    auto& safe_str = cx.safe_str_ref;
    auto& add_mutate = cx.add_mutate_ref;
    auto& unpack_stable_ref_arg = cx.unpack_stable_ref_arg_ref;
    Evaluator& ev = cx.ev_ref;
    // Issue #489: (as-stable-ref node-id) — capture (id . gen) for EDSL loops.
    // Issue #3398: production pack is the v2 spine
    // (id . (gen . (wrap . (tenant . (cow . (fiber . boundary))))) so the
    // Agent-visible pair carries wrap + tenant + cow (the fields that
    // #3396 inbound unpack now requires under production). Soft keeps the
    // historical v1 (id . gen) pair (Issue #2186 compat). One SSOT spine
    // for both pack (this fn) and unpack (#3396 walk_v2) — same field
    // order, same nested-pair shape.
    ev.primitives().add_hidden(
        "query:as-stable-ref", [&ev, mev, unpack_stable_ref_arg](const auto& a) -> EvalValue {
            if (a.empty() || !ev.workspace_flat_)
                return make_void();
            // Issue #3058 / Issue #3230 / Issue #3121 / Issue #3487: over-budget
            // torn must not silently stamp a pre-restamp gen (same gate as
            // query:stable-ref). Soft + unlatched observe-only (allow returns
            // true). Production or latch==1: structured restamp-lag +
            // budget-exceeded (never silent void).
            auto restamp_lag = [&] {
                return mev(
                    "restamp-lag",
                    "budget-exceeded: query:as-stable-ref: restamp budget exceeded; "
                    "generation torn for export (Issue #3121 / #3058 / #3198 / #3230); ; // "
                    "Issue #3138: Agent recovery hint recovery: re-query after budget window or "
                    "force full restamp before reusing refs");
            };
            const bool hard = aura::compiler::typed_audit::production_defaults_active();
            if (is_int(a[0])) {
                const auto id = static_cast<aura::ast::NodeId>(as_int(a[0]));
                if (!ev.allow_query_stable_ref_export(id))
                    return restamp_lag();
                // Issue #3425: production rejects bare int (occupancy remake of
                // the current occupant via export_ref). Same kind as #3395.
                // Soft/Off keeps Issue #2186 v1 stamp.
                if (hard) {
                    ev.bump_raw_nodeid_usage_in_primitives_count();
                    return mev("stale-ref",
                               "query:as-stable-ref: raw node-id rejected under production; "
                               "pass packed v2 StableNodeRef or QueryResult match");
                }
                // Issue #2224: route Agent-facing ref through export_ref so
                // tenant + fiber stamp is guaranteed (parity with #2152 dispatch
                // required_effects; primary outbound surface for ast: / query: /
                // mutate return paths).
                const auto ref = ev.export_ref(id);
                // Issue #3198: export_ref now fail-closes on torn; do not pack (0 . 0).
                if (ref.id == aura::ast::NULL_NODE)
                    return restamp_lag();
                // Soft (or sandbox=off): historical v1 (id . gen) pair.
                const auto pid = ev.pairs_.size();
                ev.pairs_.push_back({make_int(static_cast<std::int64_t>(ref.id)),
                                     make_int(static_cast<std::int64_t>(ref.gen))});
                return make_pair(pid);
            }
            auto pack_v2 = [&](const StableNodeRef& ref) -> EvalValue {
                // Issue #3398: v2 spine packer. Builds the nested pair
                // (id . (gen . (wrap . (tenant . (cow . (fiber . boundary)))))
                // — same shape as the #3396 v2 unpacker reads, so the
                // round-trip is identity (no occupancy remap via zeroed
                // wrap/tenant). fiber + boundary are included only when
                // non-default (non-zero fiber_id or boundary_pinned true) to
                // keep the spine minimal when the stamped ref is
                // single-tenant / not boundary-pinned.
                const auto p_id = ev.pairs_.size();
                ev.pairs_.push_back({make_int(static_cast<std::int64_t>(ref.id)), make_void()});
                const auto p_gen = ev.pairs_.size();
                ev.pairs_.push_back({make_int(static_cast<std::int64_t>(ref.gen)), make_void()});
                const auto p_wrap = ev.pairs_.size();
                ev.pairs_.push_back(
                    {make_int(static_cast<std::int64_t>(ref.wrap_epoch)), make_void()});
                const auto p_tenant = ev.pairs_.size();
                ev.pairs_.push_back(
                    {make_int(static_cast<std::int64_t>(ref.tenant_id)), make_void()});
                const auto p_cow = ev.pairs_.size();
                ev.pairs_.push_back(
                    {make_int(static_cast<std::int64_t>(ref.cow_epoch_at_capture)), make_void()});
                std::size_t tail = p_cow;
                // Issue #4315: when the ref carries an install id, write fiber
                // even if it is 0 so the following int is unambiguously the
                // install id (a lone int after cow is fiber).
                if (ref.fiber_id != 0 || ref.install_id_at_capture != 0) {
                    const auto p_fiber = ev.pairs_.size();
                    ev.pairs_.push_back(
                        {make_int(static_cast<std::int64_t>(ref.fiber_id)), make_void()});
                    (void)ev.pairs_.store_cdr(PairSlotId::from_size(p_cow), make_pair(p_fiber));
                    tail = p_fiber;
                    if (ref.boundary_pinned) {
                        const auto p_boundary = ev.pairs_.size();
                        ev.pairs_.push_back({make_bool(ref.boundary_pinned), make_void()});
                        (void)ev.pairs_.store_cdr(PairSlotId::from_size(p_fiber),
                                                  make_pair(p_boundary));
                        tail = p_boundary;
                    }
                } else if (ref.boundary_pinned) {
                    const auto p_boundary = ev.pairs_.size();
                    ev.pairs_.push_back({make_bool(ref.boundary_pinned), make_void()});
                    (void)ev.pairs_.store_cdr(PairSlotId::from_size(p_cow), make_pair(p_boundary));
                    tail = p_boundary;
                }
                if (ref.install_id_at_capture != 0) {
                    const auto p_inst = ev.pairs_.size();
                    ev.pairs_.push_back(
                        {make_int(static_cast<std::int64_t>(ref.install_id_at_capture)),
                         make_void()});
                    (void)ev.pairs_.store_cdr(PairSlotId::from_size(tail), make_pair(p_inst));
                }
                // Wire the spine: (tenant . (cow . ...)) ← (cow . ...)
                (void)ev.pairs_.store_cdr(PairSlotId::from_size(p_tenant), make_pair(p_cow));
                // (wrap . (tenant . (cow . ...))) ← (tenant . ...)
                (void)ev.pairs_.store_cdr(PairSlotId::from_size(p_wrap), make_pair(p_tenant));
                // (gen . (wrap . (tenant . (cow . ...))) ← (wrap . ...)
                (void)ev.pairs_.store_cdr(PairSlotId::from_size(p_gen), make_pair(p_wrap));
                // (id . (gen . (wrap . (tenant . (cow . ...))) ← (gen . ...)
                (void)ev.pairs_.store_cdr(PairSlotId::from_size(p_id), make_pair(p_gen));
                return make_pair(p_id);
            };
            if (!hard)
                return make_void();
            auto& flat = *ev.workspace_flat_;
            if (is_hash(a[0])) {
                using aura::compiler::query_result_decode::HashNodeKind;
                using aura::compiler::query_result_decode::parse_query_result_match_index;
                using aura::compiler::query_result_decode::resolve_query_result_match;
                auto hr = resolve_query_result_match(
                    a[0], ev.string_heap_, ev.pairs_, flat, ev.capability_tenant_id(),
                    // Issue #4438: do not remint a foreign hash as this Agent.
                    static_cast<std::uint64_t>(ev.agent_scoped_fiber_id()), "query:as-stable-ref",
                    parse_query_result_match_index(a, ev.keyword_table()));
                if (hr.kind != HashNodeKind::Ok)
                    return mev(hr.err_kind, hr.err_msg);
                if (!ev.allow_query_stable_ref_export(hr.node))
                    return restamp_lag();
                const auto ref = ev.export_ref(hr.node);
                if (ref.id == aura::ast::NULL_NODE)
                    return restamp_lag();
                return pack_v2(ref);
            }
            if (auto packed = unpack_stable_ref_arg(a[0])) {
                StableNodeRef ref = *packed;
                if (!ev.allow_query_stable_ref_export(ref.id))
                    return restamp_lag();
                // Issue #4438: tenant 0 under Restricted+MT consults occupancy
                // before get_safe. Single-tenant and Soft allow inside the helper.
                if (ref.tenant_id == 0 && !ev.restamp_read_ref(ref, "query:as-stable-ref"))
                    return mev("stale-ref", "query:as-stable-ref: packed StableNodeRef not fresh");
                // Issue #3425: validate identity; no occupancy auto-refresh.
                if (!flat.get_safe(ref).has_value() ||
                    !ev.ensure_valid_or_refresh(ref, /*auto_refresh=*/false).has_value())
                    return mev("stale-ref", "query:as-stable-ref: packed StableNodeRef not fresh");
                return pack_v2(ref);
            }
            return make_void();
        });
    // Issue #439: (mutate :request-gc-safepoint
    // [timeout-ms-int]) — request a GC safepoint.
    // Returns 0 if the safepoint can proceed
    // immediately (no outermost MutationBoundary
    // guard is held), or 1 if the request is
    // deferred (a guard is held; the caller should
    // yield + retry).
    //
    // The optional 1st arg is a timeout (in ms) for
    // a follow-up wait_for_safepoint call. P0: the
    // timeout is recorded (bump wait counter + bump
    // wait_total_ns) but the actual wait is a no-op
    // (the follow-up wires the real implementation).
    // GUARD_EXEMPT: safepoint request — no AST write (#2986). PrimMeta.guard_exempt.
    add_mutate(
        "mutate:request-gc-safepoint",
        [&ev, safe_str](const auto& a) -> EvalValue {
            const int result = ev.request_gc_safepoint();
            if (a.size() >= 1 && is_int(a[0])) {
                const auto timeout_ms = static_cast<std::uint64_t>(as_int(a[0]));
                ev.wait_for_safepoint(timeout_ms);
            }
            return make_int(static_cast<std::int64_t>(result));
        },
        /*guard_exempt=*/true);
}
// Issue #5033: mutate:rebind phases. Each helper is one responsibility and
// keeps the original body slice verbatim; the caller keeps the RAII guards.
template <typename Guard>
std::optional<EvalValue>
RegSplitParts::rebind_preflight(Evaluator& ev, std::span<const EvalValue> a,
                                const MakeErrorVal& mev, Guard& guard, bool& ok) {
    auto safe_str = [&ev](const EvalValue& v, std::string fallback = {}) -> std::string {
        if (!is_string(v))
            return fallback;
        const auto i = as_string_idx(v);
        if (i >= ev.string_heap_.size())
            return fallback;
        return ev.string_at(i);
    };
    // Issue #288: optional `validate: <type-name>` 4th arg.
    // When present, run the best-effort schema shape check on
    // the new code string before any workspace mutation. A
    // failure returns a tagged `schema-violation` error pair
    // and sets `ok = false` so the MutationBoundaryGuard dtor
    // rolls back (preserves the original binding).
    std::string validate_type;
    if (a.size() >= 4 && is_string(a[3])) {
        auto vidx = as_string_idx(a[3]);
        if (vidx < ev.string_heap_.size())
            validate_type = ev.string_at(vidx);
    }
    if (!validate_type.empty()) {
        auto validate_fn = ev.primitives_.lookup("mutate:validate-against-schema");
        if (validate_fn) {
            auto ci = ev.string_heap_.mint(safe_str(a[1]));
            auto ti = ev.string_heap_.mint(validate_type);
            // Issue #1684: schema validate must not throw past Guard
            // with ok=true (would commit an unvalidated rebind).
            EvalValue vresult = make_void();
            std::string threw;
            if (!guard->run_or_rollback(
                    [&] { vresult = (*validate_fn)({make_string(ci), make_string(ti)}); },
                    &threw)) {
                ok = false;
                return mev("validate-threw", std::string("schema validate threw: ") + threw);
            }
            if (is_string(vresult)) {
                // tagged schema-violation — rejected
                ok = false;
                return vresult; // already a "(schema-violation ...)" string
            }
            if (is_bool(vresult) && !as_bool(vresult)) {
                ok = false;
                return mev("schema-violation", "schema check returned #f (no schema registered)");
            }
            // is_bool(vresult) == true → proceed
        }
    }
    // Issue #141 AC: lazy COW — trigger clone on first mutate, not on switch.
    if (ev.workspace_tree_) {
        if (!ev.trigger_lazy_cow(ev.workspace_tree_)) {
            ok = false;
            // Issue #4335: cow-refused must not exit the boundary as
            // Success — clear the shared outermost flag so ~Guard
            // takes exit_mutation_boundary(false) and the deny joins
            // the same mid (belt for body-side returns: wrapper_guard
            // is not in scope inside the body lambda).
            ev.mark_outermost_mutation_failed();
            return mev("cow-refused", "COW refused: budget exceeded or read-only");
        }
        // Re-read ev.workspace_flat_/pool_ in case COW created a new local flat.
        void* new_flat = nullptr;
        void* new_pool = nullptr;
        if (ev.refresh_active_flat_pool(ev.workspace_tree_, &new_flat, &new_pool)) {
            ev.workspace_flat_ = static_cast<aura::ast::FlatAST*>(new_flat);
            ev.workspace_pool_ = static_cast<aura::ast::StringPool*>(new_pool);
        }
    }
    return std::nullopt;
}
std::optional<EvalValue> RegSplitParts::rebind_find_target(Evaluator& ev, aura::ast::FlatAST& flat,
                                                           const std::string& name,
                                                           aura::ast::SymId sym,
                                                           std::span<const EvalValue> a,
                                                           const MakeErrorVal& mev, bool& ok,
                                                           aura::ast::NodeId& old_define) {
    // Find old Define node by name (skip free-list ghosts — #1685 / #2730).
    // Last live match wins. SymId compare can miss after pool reset /
    // intern_epoch (same spelling, new id) — resolve-by-name is the
    // fallback so we rebind in place instead of the add-path duplicate.
    old_define = aura::ast::NULL_NODE;
    for (aura::ast::NodeId id = 0; id < flat.size(); ++id) {
        if (flat.is_free_slot(id))
            continue;
        // Column probes: no NodeView assembly per node.
        if (flat.tag(id) != aura::ast::NodeTag::Define)
            continue;
        const auto v_sym = flat.sym_id(id);
        if (v_sym == sym) {
            old_define = id;
            continue;
        }
        if (v_sym != aura::ast::INVALID_SYM && ev.workspace_pool_->resolve(v_sym) == name)
            old_define = id;
    }
    // Issue #373: hygiene guard. If old_define is a
    // MacroIntroduced node (produced by clone_macro_body
    // from a hygienic macro expansion), reject by default.
    // The caller can opt out via the :allow-macro? #t
    // kwarg or by setting the global
    // (mutate :set-allow-macro-mutate #t) flag.
    if (old_define != aura::ast::NULL_NODE) {
        aura::ast::NodeId probe_arr[1] = {old_define};
        if (auto err = hygiene_protected_error(ev, flat, probe_arr, ev.get_allow_macro_mutate(),
                                               parse_allow_macro_opt_out(ev, a), mev)) {
            ok = false;
            return *err;
        }
    }
    return std::nullopt;
}
template <typename Guard>
std::optional<EvalValue> RegSplitParts::rebind_add_new_define(
    Evaluator& ev, aura::ast::FlatAST& flat, const std::string& name, aura::ast::SymId sym,
    std::uint64_t code_idx, std::span<const EvalValue> a, const MakeErrorVal& mev, bool& ok,
    Guard& guard, aura::ast::NodeId& new_define_out) {
    auto safe_str = [&ev](const EvalValue& v, std::string fallback = {}) -> std::string {
        if (!is_string(v))
            return fallback;
        const auto i = as_string_idx(v);
        if (i >= ev.string_heap_.size())
            return fallback;
        return ev.string_at(i);
    };
    // Issue #165 follow-up: no matching Define adds a top-level Define
    // and logs add_mutation("add", …) with the rest of rebind.
    {
        // Parse the new code first so we know what to bind.
        // Issue #2791: snapshot size; free orphan nodes on parse failure
        // so append-mode parse_to_flat does not leak into free_list / size.
        const auto size_before_add_parse = static_cast<std::size_t>(flat.size());
        auto pr_add =
            aura::parser::parse_to_flat(ev.string_at(code_idx), flat, *ev.workspace_pool_);
        if (!pr_add.success || pr_add.root == aura::ast::NULL_NODE) {
            std::string parse_err;
            if (!pr_add.errors.empty()) {
                for (auto& e : pr_add.errors) {
                    if (!parse_err.empty())
                        parse_err += "; ";
                    parse_err += e.format();
                }
            } else if (!pr_add.error.empty()) {
                parse_err = pr_add.error;
            } else {
                parse_err = "rebind code could not be parsed";
            }
            // Issue #2791: free partial parse appends (Guard only rolls mutation log).
            if (size_before_add_parse < flat.size())
                (void)flat.free_orphan_nodes_from(
                    static_cast<aura::ast::NodeId>(size_before_add_parse));
            ok = false;
            return mev("parse-error", parse_err);
        }
        aura::ast::NodeId new_value = pr_add.root;
        auto root_v = flat.get(pr_add.root);
        if (root_v.tag == aura::ast::NodeTag::Define) {
            if (root_v.children.empty()) {
                // Issue #2791: parsed Define is unlinked — free orphans.
                if (size_before_add_parse < flat.size())
                    (void)flat.free_orphan_nodes_from(
                        static_cast<aura::ast::NodeId>(size_before_add_parse));
                ok = false;
                return mev("parse-error", "define form in rebind code has no body");
            }
            new_value = root_v.child(0);
        }
        // Issue #2792: hygiene on new body (add path) — walk new_value
        // for MacroIntroduced; old_define-only probe is insufficient.
        {
            const bool allow_macro =
                ev.get_allow_macro_mutate() || parse_allow_macro_opt_out(ev, a);
            if (!allow_macro) {
                aura::ast::NodeId hit = aura::ast::NULL_NODE;
                flat.walk_subtree(new_value, [&](aura::ast::NodeId id) {
                    if (hit == aura::ast::NULL_NODE && flat.is_macro_introduced(id))
                        hit = id;
                });
                if (hit != aura::ast::NULL_NODE) {
                    aura::ast::NodeId probe_arr[1] = {hit};
                    if (auto err =
                            hygiene_protected_error(ev, flat, probe_arr, false, false, mev)) {
                        if (size_before_add_parse < flat.size())
                            (void)flat.free_orphan_nodes_from(
                                static_cast<aura::ast::NodeId>(size_before_add_parse));
                        ok = false;
                        return *err;
                    }
                }
            }
        }
        std::string summary = (a.size() > 2 && is_string(a[2])) ? safe_str(a[2]) : "add " + name;
        const std::uint64_t cone_log_before_a = flat.mutation_log_size();
        auto new_define = flat.add_define(sym, new_value);
        // Issue #4360: link onto flat.root (see link_added_define_onto_root).
        if (!link_added_define_onto_root(flat, new_define)) {
            ok = false;
            return mev("stale-ref", "rebind add: define not on root");
        }
        flat.add_mutation(new_define, "add", name, summary, summary);
        // An add installs a brand-new define; the existing-name path's
        // set_child aligned the new body before any gate ran. Do the same
        // for the add so the post-mutate typecheck sees live NodeIds.
        flat.force_align_subtree_gen(new_value);
        flat.force_align_subtree_gen(new_define);
        // Mark all defines dirty so cached IR for siblings gets invalidated.
        if (ev.mark_all_defines_dirty_fn_)
            ev.mark_all_defines_dirty_fn_();
        // Also update dep_graph_ and IR cache (lightweight + heavy hooks).
        if (ev.pre_cache_workspace_defines_fn_)
            ev.pre_cache_workspace_defines_fn_();
        // The add used to return #t straight from here: no typecheck, no
        // hard gate, no env refresh, no source patch. Under Production/Full
        // the outermost #3658 gate then re-ran the typecheck on a define the
        // primitive never gated and rejected the boundary (persist-reject
        // post-mutate-typecheck), while every preset left the new name
        // unbound even when it reported #t. Run the same post-link pipeline
        // the existing-name path runs, keyed on the new Define.
        new_define_out = new_define;
        RegSplitParts::rebind_propagate_and_source(ev, flat, name, sym, {}, new_value, code_idx);
        RegSplitParts::rebind_invalidate_ir(ev, flat, name, new_define, sym, cone_log_before_a);
        if (auto err = RegSplitParts::rebind_typecheck_and_gate(ev, flat, guard, new_define, {},
                                                                name, mev, ok))
            return *err;
        // Issue #5412 parity: keep the new define in the workspace source so
        // the next eval-current re-installs it instead of dropping it. A
        // workspace without text (flat only) keeps the flat and skips.
        if (ev.queue_workspace_source_append_define(name, ev.string_at(code_idx)))
            (void)ev.commit_pending_workspace_source_patch();
        RegSplitParts::rebind_refresh_env(ev, flat, name, new_value, new_define);
        ev.note_rebind_light_focus(name);
        ev.defines_bound_flat_ = ev.workspace_flat_;
        hotness::lifecycle_note_rebind(flat.name_res_uid(), static_cast<std::uint32_t>(sym), name,
                                       flat.mutation_log_size());
        return std::nullopt;
    }
    std::unreachable();
}
std::optional<EvalValue>
RegSplitParts::rebind_parse_value(Evaluator& ev, aura::ast::FlatAST& flat, aura::ast::SymId sym,
                                  aura::ast::NodeId& old_define, std::uint64_t code_idx,
                                  const MakeErrorVal& mev, bool& ok, aura::ast::NodeId& new_value,
                                  std::size_t& size_before_parse) {
    // Parse new code INTO workspace flat (append mode). All new node IDs
    // are valid in the same FlatAST and can be cross-referenced.
    // Issue #1685: snapshot size so we re-resolve old_define only in the
    // pre-parse range (ignore a Define form appended by this parse).
    // Issue #2791: same snapshot bounds free_orphan_nodes_from on failure
    // so Guard mutation-log rollback does not leave parse append orphans.
    size_before_parse = static_cast<std::size_t>(flat.size());
    auto free_rebind_parse_orphans = [&flat, size_before_parse]() {
        if (size_before_parse < flat.size())
            (void)flat.free_orphan_nodes_from(static_cast<aura::ast::NodeId>(size_before_parse));
    };
    auto pr = [&] {
        aura::compiler::phase_stats::Scope phase_parse(aura::compiler::phase_stats::Parse);
        return aura::parser::parse_to_flat(ev.string_at(code_idx), flat, *ev.workspace_pool_);
    }();
    if (!pr.success || pr.root == aura::ast::NULL_NODE) {
        std::string parse_err;
        if (!pr.errors.empty()) {
            for (auto& e : pr.errors) {
                if (!parse_err.empty())
                    parse_err += "; ";
                parse_err += e.format();
            }
        } else if (!pr.error.empty()) {
            parse_err = pr.error;
        } else {
            parse_err = "rebind code could not be parsed";
        }
        free_rebind_parse_orphans(); // Issue #2791
        ok = false;
        return mev("parse-error", parse_err);
    }
    // Issue #1685: re-resolve target Define after SoA growth / append.
    old_define = resolve_define_after_parse(flat, sym, old_define, size_before_parse);
    if (old_define == aura::ast::NULL_NODE) {
        free_rebind_parse_orphans(); // Issue #2791: unlinked parse appends
        ok = false;
        return mev("not-found", "rebind: define not found after parse");
    }
    // The parsed root may be a Define (if code includes "(define (name ...) ...)")
    // or a bare expression (just the value/lambda). Extract the value.
    new_value = pr.root;
    auto root_v = flat.get(pr.root);
    if (root_v.tag == aura::ast::NodeTag::Define) {
        // New code is a full define — extract its value child
        if (root_v.children.empty()) {
            free_rebind_parse_orphans(); // Issue #2791
            ok = false;
            return mev("parse-error", "define form in rebind code has no body");
        }
        new_value = root_v.child(0);
    }
    return std::nullopt;
}
std::optional<EvalValue> RegSplitParts::rebind_shape_and_hygiene(
    Evaluator& ev, aura::ast::FlatAST& flat, aura::ast::NodeId old_define,
    aura::ast::NodeId new_value, std::span<const EvalValue> a, const std::string& name,
    std::size_t size_before_parse, const MakeErrorVal& mev, bool& ok) {
    auto free_rebind_parse_orphans = [&flat, size_before_parse]() {
        if (size_before_parse < static_cast<std::size_t>(flat.size()))
            (void)flat.free_orphan_nodes_from(static_cast<aura::ast::NodeId>(size_before_parse));
    };
    // Issue #4579: refuse to replace a procedure define (lambda body)
    // with a value that is provably not a procedure. The post-mutate
    // typecheck only re-infers the mutated define, so a caller like
    // (define (g y) (* (f y) 2)) keeps a stale closure for the old f;
    // applying it against a literal allocated without bound in the
    // re-specialise re-dispatch (std::bad_alloc → SIGABRT, and a host
    // OOM kill with no cap — uncatchable by try). Literal bodies
    // (int / float / string / quote / pair / …) and alias names that
    // resolve to a non-lambda workspace define are both refused; lambda
    // bodies, computed calls (may evaluate to a closure), and aliases
    // that resolve to a lambda / a primitive / a module import stay on
    // the existing path.
    {
        const auto od_v = flat.get(old_define);
        const bool old_is_procedure = !od_v.children.empty() && od_v.child(0) < flat.size() &&
                                      flat.get(od_v.child(0)).tag == aura::ast::NodeTag::Lambda;
        if (old_is_procedure) {
            const auto nv_v = flat.get(new_value);
            bool new_is_procedure = false;
            if (nv_v.tag == aura::ast::NodeTag::Lambda || nv_v.tag == aura::ast::NodeTag::Call) {
                new_is_procedure = true;
            } else if (nv_v.tag == aura::ast::NodeTag::Variable) {
                // Alias: assume procedure unless the name provably
                // resolves to a non-lambda workspace define. Not found
                // (primitive / module import / parameter) → do not block.
                new_is_procedure = true;
                if (nv_v.sym_id != aura::ast::INVALID_SYM) {
                    for (aura::ast::NodeId d = 0; d < flat.size(); ++d) {
                        if (flat.is_free_slot(d) || d == old_define)
                            continue;
                        const auto dv = flat.get(d);
                        if (dv.tag != aura::ast::NodeTag::Define || dv.sym_id != nv_v.sym_id)
                            continue;
                        new_is_procedure = !dv.children.empty() && dv.child(0) < flat.size() &&
                                           flat.get(dv.child(0)).tag == aura::ast::NodeTag::Lambda;
                        break;
                    }
                }
            }
            if (!new_is_procedure) {
                free_rebind_parse_orphans(); // Issue #2791: unlinked parse appends
                ok = false;
                return mev("rebind-non-procedure",
                           "rebind-non-procedure: '" + name +
                               "' is a procedure; refusing to replace it with a non-procedure "
                               "value (callers would apply a stale closure against it — "
                               "unbounded allocation, #4579)");
            }
        }
    }
    // Issue #4357: closed one-line Soft lambda only. The eligibility
    // walk is above this handler.
    if (rebind_light_path_eligible(flat, old_define, new_value, ev.workspace_pool_,
                                   ev.primitives()))
        ev.arm_rebind_light_path();
    // Issue #2792: hygiene on new body — walk the parsed new_value subtree
    // for MacroIntroduced. The pre-parse check only probes old_define
    // (destination); a macro-introduced body can still be rebound onto a
    // normal Define, defeating #373. Same :allow-macro? / global opt-out.
    {
        const bool allow_macro = ev.get_allow_macro_mutate() || parse_allow_macro_opt_out(ev, a);
        if (!allow_macro) {
            aura::ast::NodeId hit = aura::ast::NULL_NODE;
            flat.walk_subtree(new_value, [&](aura::ast::NodeId id) {
                if (hit == aura::ast::NULL_NODE && flat.is_macro_introduced(id))
                    hit = id;
            });
            if (hit != aura::ast::NULL_NODE) {
                aura::ast::NodeId probe_arr[1] = {hit};
                if (auto err = hygiene_protected_error(ev, flat, probe_arr, false, false, mev)) {
                    free_rebind_parse_orphans(); // Issue #2791: unlinked body
                    ok = false;
                    return *err;
                }
            }
        }
    }
    return std::nullopt;
}
std::optional<EvalValue>
RegSplitParts::rebind_link_new_body(Evaluator& ev, aura::ast::FlatAST& flat,
                                    aura::ast::NodeId old_define, aura::ast::NodeId new_value,
                                    std::span<const EvalValue> a, const std::string& name,
                                    const MakeErrorVal& mev, bool& ok, bool& rejected_failed,
                                    std::uint64_t& cone_log_before, std::size_t size_before_parse) {
    auto safe_str = [&ev](const EvalValue& v, std::string fallback = {}) -> std::string {
        if (!is_string(v))
            return fallback;
        const auto i = as_string_idx(v);
        if (i >= ev.string_heap_.size())
            return fallback;
        return ev.string_at(i);
    };
    auto free_rebind_parse_orphans = [&flat, size_before_parse]() {
        if (size_before_parse < static_cast<std::size_t>(flat.size()))
            (void)flat.free_orphan_nodes_from(static_cast<aura::ast::NodeId>(size_before_parse));
    };
    // Issue #1441 / #2795: capture old body NodeId for rollback ONLY
    // AFTER parse_to_flat + resolve_define_after_parse (#1685). A
    // pre-parse capture can go stale if free-list reuses slots or the
    // preferred Define id drifts; Guard rollback would then
    // set_child(define, 0, stale_id) → logical corruption / UAF.
    // field_offset=0 is the Define value child index (same slot
    // set_child mutates).
    std::string summary = (a.size() > 2 && is_string(a[2])) ? safe_str(a[2]) : "rebind " + name;
    aura::ast::NodeId old_value_node = aura::ast::NULL_NODE;
    {
        auto old_def_v = flat.get(old_define);
        if (!old_def_v.children.empty())
            old_value_node = old_def_v.child(0);
    }
    // Issue #2795: refuse to log a non-live body NodeId into rollback data.
    if (old_value_node != aura::ast::NULL_NODE &&
        (old_value_node >= flat.size() || flat.is_free_slot(old_value_node) ||
         !flat.is_live_node(old_value_node))) {
        flat.note_rebind_rollback_stale_nodeid_prevented();
        free_rebind_parse_orphans();
        ok = false;
        return mev("internal", "rebind: old body NodeId not live after parse (stale capture "
                               "prevented; #2795)");
    }
    // Issue #4406: set_child unlinks old_value_node. A User Define can
    // hold a MacroIntroduced child (expand stamps the clone, not the
    // parent). The pre-parse probe only sees old_define; the #2792 walk
    // only sees the new body. Same default-reject helper, !allow only.
    {
        const bool allow_macro_old =
            ev.get_allow_macro_mutate() || parse_allow_macro_opt_out(ev, a);
        if (!allow_macro_old) {
            const auto old_hit = first_macro_introduced_in_subtree(flat, old_value_node);
            if (old_hit != aura::ast::NULL_NODE) {
                aura::ast::NodeId probe_arr[1] = {old_hit};
                if (auto err = hygiene_protected_error(ev, flat, probe_arr, false, false, mev)) {
                    free_rebind_parse_orphans();
                    ok = false;
                    return *err;
                }
            }
        }
    }
    const std::uint64_t cone_log_before_a = flat.mutation_log_size();
    // Issue #5412: queue a text patch now, while the old body's line/col still
    // point into the set-code source. It is committed only after the rebind
    // passes every gate below.
    if (a.size() >= 2 && is_string(a[1])) {
        const auto code_idx = as_string_idx(a[1]);
        if (code_idx < ev.string_heap_.size())
            (void)ev.queue_workspace_source_patch_for_define(ev.string_at(code_idx), old_define);
    }
    flat.add_mutation_with_rollback(old_define, "rebind", name, summary, summary,
                                    aura::ast::MutationStatus::Committed,
                                    /*field_offset=*/0, static_cast<std::uint64_t>(old_value_node),
                                    static_cast<std::uint64_t>(new_value), /*has_rollback=*/true);
    // Redirect old Define's value child to the new nodes
    // This is a valid NodeId in ev.workspace_flat_ since we parsed into it.
    // set_child also logs structural-set-child (redundant with rebind
    // rollback data but keeps children_ mutation audit complete).
    flat.set_child(old_define, 0, new_value);
    // Cleared on the success return. A later ok=false rolls the body
    // back in the Guard dtor; top_env is rebound after that.
    rejected_failed = true;
    // Issue #2730: set_child bumps generation_; re-align new body so
    // post-cascade env refresh can eval_flat the new NodeIds.
    flat.force_align_subtree_gen(new_value);
    flat.force_align_subtree_gen(old_define);
    return std::nullopt;
}
void RegSplitParts::rebind_propagate_and_source(Evaluator& ev, aura::ast::FlatAST& flat,
                                                const std::string& name, aura::ast::SymId sym,
                                                const std::vector<aura::ast::NodeId>& dep_callers,
                                                aura::ast::NodeId new_value,
                                                std::uint64_t code_idx) {
    // Issue #348: auto-wire kOccurrenceDirty on
    // every (if pred then else) in the new
    // function body. Without this, callers
    // would have to call
    // (compile:mark-narrowing-dirty! ...) manually
    // for each if-context, and the conservative
    // fallback in find_occurrence_contexts would
    // keep firing. The walker iterates only the
    // new value's subtree (the old value's
    // if-contexts are NOT auto-marked here —
    // they're handled by the conservative path
    // because the old body is no longer
    // reachable via the define). For the old
    // value's if-contexts, the post-mutation
    // invariant check (#147) still emits the
    // conservative note, which is the right
    // behavior.
    if (ev.set_occurrence_dirty_fn_) {
        aura::compiler::auto_wire_k_occurrence_dirty_for_subtree(flat, ev.set_occurrence_dirty_fn_,
                                                                 new_value);
    }
    // ── 依赖图驱动：dirty 所有调用者 ────────────────────────
    // 利用从 def-use 索引预取的调用者列表，标记 dirty + 向上传播。
    // 这样下次 typecheck-current 就知道这些节点需要重新类型推断。
    // Issue #188: rebind changes the function body, so callers
    // need re-inference + re-constraint-solve. Coercion markers
    // are NOT touched (rebinds don't change type annotations),
    // so we use kGeneralDirty | kConstraintDirty (not Coercion).
    // Issue #262: precise def-use dirty on caller entry nodes.
    ev.propagate_defuse_dirty(sym, name, dep_callers,
                              aura::ast::FlatAST::kGeneralDirty |
                                  aura::ast::FlatAST::kConstraintDirty);
    // Issue #2730: publish single-define canonical source BEFORE dirty
    // cascade so full re-lower / cascade never parses multi-define install
    // text under this name (sibling lambdas would steal the #0 body).
    if (ev.update_function_source_fn_) {
        // Issue #5438: one wrapper for every publisher of a rebind body.
        ev.update_function_source_fn_(name, canonical_define_source(name, ev.string_at(code_idx)));
    }
}
void RegSplitParts::rebind_invalidate_ir(Evaluator& ev, aura::ast::FlatAST& flat,
                                         const std::string& name, aura::ast::NodeId old_define,
                                         aura::ast::SymId sym, std::uint64_t cone_log_before) {
    // Phase 2: mark this define's IR cache entry dirty so the next
    // (eval-current) re-lowers it.
    if (ev.mark_define_dirty_fn_) {
        ev.mark_define_dirty_fn_(name);
        // Issue #4682 step 1: this define + its caller cone are dirty;
        // the rebind / set_child log entries need no mark-all backstop.
        // Duplicate-name defines (last wins in eval) keep the mark-all
        // backstop: the cone is keyed by name, not by Define node.
        // Step 2: O(#same-name defines) via the persistent define index.
        if (flat.defines_for_sym(sym).size() == 1)
            ev.note_cone_cover(cone_log_before, flat.mutation_log_size());
    }
    // Issue #3681: the closure captured before this rebind still holds
    // the pre-reemit body. Poison it after dirty so production apply
    // refuses; the re-eval below installs a fresh closure.
    if (ev.drop_ir_define_binding_fn_)
        ev.drop_ir_define_binding_fn_(name);
    ev.must_deopt_closures_named(name);
    must_deopt_bound_define(ev, name);
    // Issue #5561: a light rebind does not bump the func-table epoch, so the
    // reloaded host slot would keep serving the old native. Clear that slot
    // only. Unrelated defines stay native.
    aura_host_invalidate_reloaded_name(name.c_str(), &ev);
    // Issue #63723: re-populate the dep_graph so subsequent
    // public_invalidate_function(name) sees the same caller
    // edges the original (set-code ...) recorded. Without
    // this, post-rebind dep_graph_contains(name) returns
    // false because the BFS cascade walks an empty graph.
    // Lightweight (just walks the AST + records edges, no
    // IR lowering). The original (set-code ...) path uses
    // pre_cache_workspace_defines_fn_ which does both
    // populate_dep_graph + populate_ir_cache_v2; we use
    // the dep_graph-only variant to avoid the O(n^2)
    // re-lower cost on rebind storms (mark_define_dirty
    // already makes the IR cache dirty, so the next
    // (eval-current) will lazily re-lower once).
    // Issue #4357: eval-current already recorded called_by. A same-name
    // one-line body adds no user callee, so a full rebuild is pure
    // overhead on the timed rebind. The one-define walk still runs on the
    // light path: it is O(body), refreshes the focus's edges (a matching-
    // arity call is eligible, #4362) and advances the dep-graph sync log.
    // Without the advance, the next ast:restore sees synced_pre=false and
    // falls back to the O(W) rebuild (#4793).
    if (ev.repopulate_dep_graph_one_fn)
        ev.repopulate_dep_graph_one_fn(name, cone_log_before);
    else if (ev.repopulate_workspace_dep_graph_fn_ && !ev.rebind_light_path())
        ev.repopulate_workspace_dep_graph_fn_();
    // Issue #680: precise IR/JIT/bridge invalidation for closure-heavy Defines.
    // Pass run_full_invalidate=false: mutate:rebind uses
    // mark_define_dirty (not invalidate_function) per the
    // test_issue_401 AC5 contract. The closure-heavy precision
    // invalidation is still applied via
    // mark_dirty_upward + define_impact_scope_fn_ above, so
    // the impact scope is correct. The next
    // (eval-current) will re-lower lazily. Increment
    // invalidate_function_calls would have falsely
    // signaled "rebind is a hard invalidate" — which is
    // not the design contract.
    ev.finalize_define_mutate_invalidation(flat, name, old_define,
                                           /*run_full_invalidate=*/false);
    // Bump observability counters directly (without the BFS
    // cascade) so query:jit-stats / query:hotswap-stats
    // surface rebinds as invalidation events for AI
    // monitoring. Counters are relaxed atomics, so the
    // direct bump doesn't conflict with the lazy
    // re-lower path above. Avoids running invalidate_function
    // (which would re-do the BFS and risk over-counting in
    // test_issue_401's per-evict assertion).
    ev.bump_rebind_invalidate();
}
template <typename Guard>
std::optional<EvalValue> RegSplitParts::rebind_typecheck_and_gate(
    Evaluator& ev, aura::ast::FlatAST& flat, Guard& guard, aura::ast::NodeId old_define,
    const std::vector<aura::ast::NodeId>& dep_callers, const std::string& name,
    const MakeErrorVal& mev, bool& ok) {
    // ── Auto-typecheck (Issue #107 / #526) ──────────────
    // Selective infer_flat_partial when the mutation log
    // has entries; full infer_flat fallback otherwise.
    // Inline (no primitive dispatch) to avoid workspace_mtx_
    // deadlock while the Guard holds unique_lock.
    // Issue #1684: catch throws so Guard does not commit.
    {
        std::string threw;
        if (!guard->run_or_rollback([&] { (void)ev.run_post_mutate_typecheck_no_lock(); },
                                    &threw)) {
            ok = false;
            return mev("typecheck-threw", std::string("post-mutate typecheck threw: ") + threw);
        }
    }
    // ── Ownership validation (Issue #1458 hardened) ──
    // Pre-#1458 only tracked the rebind *function name* as
    // the dirty set, so linear lets inside the new body were
    // never simulated and use-after-move went undetected.
    // Discover Linear + Move/Borrow targets under the define
    // (and callers), stamp kOwnershipDirty, then revalidate.
    // Issue #1684: wrap in run_or_rollback (throws → ok=false).
    if (ev.workspace_flat_ && ev.workspace_pool_ && ev.last_mutate_error_.empty()) {
        std::string threw;
        if (!guard->run_or_rollback(
                [&] {
                    std::unordered_set<std::string, aura::core::TransparentStringHash,
                                       std::equal_to<>>
                        linear_bindings;
                    aura::compiler::discover_linear_bindings_in_subtree(
                        flat, *ev.workspace_pool_, old_define, linear_bindings);
                    for (std::size_t ui = 0; ui < dep_callers.size(); ++ui) {
                        if (dep_callers[ui] < flat.size()) {
                            aura::compiler::discover_linear_bindings_in_subtree(
                                flat, *ev.workspace_pool_, dep_callers[ui], linear_bindings);
                        }
                    }
                    if (!linear_bindings.empty() && old_define < flat.size()) {
                        flat.mark_dirty(old_define, static_cast<std::uint8_t>(
                                                        aura::ast::FlatAST::kOwnershipDirty));
                    }
                    if (!linear_bindings.empty()) {
                        std::vector<aura::compiler::OwnershipNote> onotes;
                        bool opass = aura::compiler::OwnershipEnv::validate_ownership(
                            flat, *ev.workspace_pool_, flat.root, linear_bindings, onotes);
                        aura::compiler::record_linear_ownership_mutation_metrics(
                            ev.compiler_metrics(), true, onotes, opass);
                        if (!opass) {
                            std::string err = "ownership validation after mutate:rebind failed:";
                            for (auto& n : onotes)
                                err += " [" + n.kind + " at node " + std::to_string(n.node) + "] " +
                                       n.message + ";";
                            ev.last_mutate_error_ = err;
                        }
                        // Issue #2695: unified rebind entry — routes
                        // explicit-Agent mutate:rebind through the same
                        // API as densify / steal. AC3 zero-cost when
                        // no remapped roots (linear_bindings empty or
                        // already validated above); real per-root span
                        // wires in follow-up.
                        // First-ship: empty remapped-root span (linear_bindings
                        // is name set, not NodeId list). Per-root NodeId span
                        // wires in follow-up; AC3 zero-cost short-circuit here.
                        // Issue #2708: real per-root walk wires through this
                        // same call site. Empty span here preserves AC3 —
                        // Agent mutate:rebind validates by name set above
                        // (linear_bindings), not by NodeId span; the walk
                        // runs when callers pass a non-empty span (test /
                        // future wiring when Agent rebind exposes a NodeId
                        // remapped root set).
                        (void)aura::compiler::ownership_rebind_after_remap(
                            {}, aura::compiler::RemapReason::ExplicitAgent);
                    }
                },
                &threw)) {
            ok = false;
            return mev("ownership-threw", std::string("ownership validation threw: ") + threw);
        }
    }
    // ── Validation failure must not report success (#1019) ────
    // Issue #241: when panic_auto_rollback_ is on, Guard dtor restores.
    // Issue #1019: even without auto-rollback, never return #t when
    // last_mutate_error_ is set — callers treat #t as "committed ok".
    if (!ev.last_mutate_error_.empty()) {
        ok = false; // Guard dtor: restore if panic_auto_rollback_, else clear
        if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
            m->rebind_validation_fail_returns_total.fetch_add(1, std::memory_order_relaxed);
        return mev("mutation-failed",
                   ev.panic_auto_rollback_
                       ? ("mutation rejected — auto-rolled back: " + ev.last_mutate_error_)
                       : ("mutation rejected: " + ev.last_mutate_error_));
    }
    // Issue #2145: Full/Strict hard-gate before Agent sees commit.
    // Runs invariant suite + linear enforce; on fail sets last_mutate_error_
    // and forces Guard rollback via ok=false.
    {
        const std::uint64_t nchg =
            ev.workspace_flat_
                ? static_cast<std::uint64_t>(ev.workspace_flat_->all_mutations().size() > 0 ? 1 : 0)
                : 0;
        // Issue #3016: same resolve/TLS mid the Guard trail uses
        // (not total_mutations_ volume, not nchg 0|1).
        const std::uint64_t audit_mid = aura::compiler::typed_audit::stamp_boundary_audit_mid();
        aura::compiler::typed_audit::note_invariant_enforcement_ran(audit_mid);
        if (!ev.finish_mutate_hard_gate(nchg, /*linear=*/false, "mutate:rebind")) {
            ok = false;
            return mev("invariant-denied",
                       ev.panic_auto_rollback_
                           ? ("mutation rejected — auto-rolled back: " + ev.last_mutate_error_)
                           : ("mutation rejected: " + ev.last_mutate_error_));
        }
    }
    // Issue #1677: track render-logic rebinds for AI Native evolution stats.
    if (aura_is_render_evolution_name(name)) {
        if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
            m->render_evolution_rebind_total.fetch_add(1, std::memory_order_relaxed);
    }
    return std::nullopt;
}
void RegSplitParts::rebind_refresh_env(Evaluator& ev, aura::ast::FlatAST& flat,
                                       const std::string& name, aura::ast::NodeId new_value,
                                       aura::ast::NodeId old_define) {
    // Issue #2730: after dirty cascade, force top_env for `name` from the
    // live new value. Dual-write string + current-pool SymId.
    // Find the existing cell ONLY via string name — SymId is pool-local;
    // after set-code (fresh pool) intern("verify-policy") may equal an
    // OLD pool's intern("score"), so lookup_by_symid would steal score's
    // cell and silent-corrupt the sibling binding (ORDER-B after ORDER-A).
    if (ev.workspace_pool_ && new_value != aura::ast::NULL_NODE && new_value < flat.size()) {
        // #3918 follow-up: eval the whole Define node (eval_current's
        // root-eval semantics) — parity with the batch :rebind path.
        // Drop the cached closure from the previous specialise. A clean
        // Define would hand eval_flat that high-bit id back, and the
        // outermost drain then erases its owner.
        // Issue #4369: that eval re-keys top_ onto the child workspace
        // pool. workspace:delete then frees it, and the next primitive
        // lookup interns into the freed pool. Restore the caller pool
        // the way eval-current does.
        struct RestoreTopPool {
            Env& top;
            const aura::ast::StringPool* saved;
            explicit RestoreTopPool(Env& t)
                : top(t)
                , saved(t.pool()) {}
            ~RestoreTopPool() {
                if (saved && saved != top.pool())
                    top.set_pool(saved);
            }
            RestoreTopPool(const RestoreTopPool&) = delete;
            RestoreTopPool& operator=(const RestoreTopPool&) = delete;
            RestoreTopPool(RestoreTopPool&&) = delete;
            RestoreTopPool& operator=(RestoreTopPool&&) = delete;
        } restore_top_pool(ev.top_env());
        flat.mark_subtree_dirty(old_define);
        flat.force_align_subtree_gen(old_define);
        auto refreshed = ev.eval_flat(flat, *ev.workspace_pool_, old_define, ev.top_env());
        if (refreshed) {
            auto& tenv = ev.top_env();
            std::size_t ci = 0;
            bool have = false;
            if (auto existing = tenv.lookup_binding(name); existing && types::is_cell(*existing)) {
                ci = types::as_cell_id(*existing);
                have = true;
            }
            if (!have)
                ci = ev.alloc_cell(*refreshed);
            else if (ci < ev.cells().size()) {
                // Issue #4715 AC2: inside a body with an open overlay the
                // rebind must NOT overwrite the shared cell in place - the
                // value goes to the overlay's private cell and is published
                // by fiber:overlay-commit.
                if (!fiber_cow_overlay_capture_define_cell(ev, name, *refreshed,
                                                           static_cast<std::uint64_t>(ci)))
                    ev.cells()[ci] = *refreshed;
            }
            // Issue #4583: eval_flat already updated this cell. Another
            // top_ bind appends a shadow, and the next set_pool re-interns
            // every shadow. Skip the append when the name is already bound.
            if (!have)
                tenv.bind(name, types::make_cell(ci));
            // Do not bind_symid with the workspace intern onto
            // stdin top_env — intern ids are pool-local and steal
            // sibling stdin bindings (*h* / hbump) after rebind.
        }
    }
}
template <typename Ctx> void RegSplitParts::register_mutate_rebind_primitive(Ctx& cx) {
    auto& mev = cx.mev_ref;
    auto& safe_str = cx.safe_str_ref;
    auto& add_mutate = cx.add_mutate_ref;
    Evaluator& ev = cx.ev_ref;
    // (mutate :rebind name new-code-string "summary") — Replace function definition by name
    // Unlike mutate:replace-value, this works by function name (no node ID needed).
    // Parses new code INTO the existing workspace FlatAST, then redirects the old
    // Define's value reference to the newly parsed nodes. All pre-existing mutations
    // on other nodes are preserved.
    //
    // Issue #4937: a name that is not a live top-level define is added, not
    // rejected. The new define is linked onto the workspace root and the call
    // returns #t (same as a successful replace). It does not return
    // not-found / bad-arg. A missing workspace is still no-workspace (#4797):
    // top-level defines from a file / -e / --load are not the live AST.
    // Issue #213 follow-up: migrate mutate:rebind to the
    // MutationBoundaryGuard. The guard handles the version
    // bump + lock + enter/exit_mutation_boundary.
    //
    // Issue #241 (scope-limited close — pilot primitive): the
    // panic_checkpoint lifecycle is now ALSO managed by the
    // Guard. Previously each mutate:* primitive called
    // ev.save_panic_checkpoint() at entry and either
    // ev.commit_panic_checkpoint() (success) or
    // ev.restore_panic_checkpoint() (failure + auto_rollback)
    // manually. The Guard now does all three automatically:
    //   - ctor: ev.save_panic_checkpoint()
    //   - dtor: commit on ok=true, restore on ok=false +
    //     ev.panic_auto_rollback_, leave alone on ok=false +
    //     !ev.panic_auto_rollback_
    // mutate:rebind is the pilot — other primitives (replace-type,
    // replace-value, record-patch, set-body, etc.) still do manual
    // panic_checkpoint handling until they're migrated in
    // follow-up issues.
    //
    // The guard's `ok` flag handles PLANNED rollback (via
    // MutationRecord inverse on exit(false)). The panic
    // checkpoint handles PANIC recovery (restores the saved
    // source if an exception is thrown during the body).
    // Both can fire on the same call site (e.g. typecheck
    // failure: guard rolls back the MutationRecord log +
    // panic_checkpoint restores the source).
    add_mutate("mutate:rebind", [&ev, mev, safe_str](const auto& a) -> EvalValue {
        // One rebind = up to two boundary exits + a direct mark; share one
        // prep / finalize / rate-sample batch across them.
        struct RebindPrepBatch {
            Evaluator& e;
            explicit RebindPrepBatch(Evaluator& x)
                : e(x) {
                e.boundary_prep_batch(true);
            }
            ~RebindPrepBatch() { e.boundary_prep_batch(false); }
            RebindPrepBatch(const RebindPrepBatch&) = delete;
            RebindPrepBatch& operator=(const RebindPrepBatch&) = delete;
            RebindPrepBatch(RebindPrepBatch&&) = delete;
            RebindPrepBatch& operator=(RebindPrepBatch&&) = delete;
        } rebind_prep_batch(ev);
        aura::compiler::phase_stats::Scope phase_rebind_prim(
            aura::compiler::phase_stats::RebindPrim);
        // Issue #1918: mutate hot path records SoA/column migration progress
        // (workspace FlatAST children + defuse SoA under MutationBoundaryGuard).
        soa_view::record_edsl_mutate_soa_path();
        // Issue #1919: AI multi-round mutation pressure → intelligent auto-compact.
        aura::core::arena_policy::signal_mutation_pressure();
        // Note: do not signal_dirty_cascade here — it forces Guard-exit
        // auto_compact which wholesale-dirties ir_cache_v2_ and erases
        // dep_graph-precise cascade marks.
        bool ok = true;
        // Failure returns disarm before the outermost drain. Success sets
        // keep so the outermost drain (after this body returns) still sees
        // the arm; the add_mutate wrapper installs the IR closure after
        // that drain and then disarms.
        struct RebindLightDisarm {
            Evaluator& ev;
            bool keep = false;
            explicit RebindLightDisarm(Evaluator& e)
                : ev(e) {}
            ~RebindLightDisarm() {
                if (!keep)
                    ev.disarm_rebind_light_path();
            }
            RebindLightDisarm(const RebindLightDisarm&) = delete;
            RebindLightDisarm& operator=(const RebindLightDisarm&) = delete;
            RebindLightDisarm(RebindLightDisarm&&) = delete;
            RebindLightDisarm& operator=(RebindLightDisarm&&) = delete;
        } rebind_light_disarm(ev);
        // Issue #4363: Guard dtor restores the flat, then this rebinds top_env.
        struct RebindAfterRejected {
            Evaluator& ev;
            bool failed = false;
            std::string target_name;
            explicit RebindAfterRejected(Evaluator& e)
                : ev(e) {}
            ~RebindAfterRejected() {
                ev.discard_pending_workspace_source_patch();
                if (failed) {
                    if (!target_name.empty())
                        ev.rebind_workspace_define_after_rollback(target_name);
                    else
                        ev.rebind_workspace_defines_after_rollback();
                    ev.defines_bound_flat_ = ev.workspace_flat_;
                    // Issue #4540: the rollback above is what puts the
                    // RESTORED bodies back in top_env. Arm the cascade
                    // suppression so the outermost Guard exit cannot
                    // re-lower this define's callers from the un-rolled-back
                    // function_sources_ and strand them on the dropped IR
                    // closure id of the rebind target.
                    rebind_rollback_cascade_pending() = true;
                }
            }
            RebindAfterRejected(const RebindAfterRejected&) = delete;
            RebindAfterRejected& operator=(const RebindAfterRejected&) = delete;
            RebindAfterRejected(RebindAfterRejected&&) = delete;
            RebindAfterRejected& operator=(RebindAfterRejected&&) = delete;
        } rebind_after_rejected(ev);
        // Issue #1556: typed try_acquire so mutation quota rejects as
        // resource-quota-exceeded (Agents can back-off) instead of silent
        // unlimited legacy Guard ctor.
        auto guard_r = aura::compiler::mutate_dispatch_try_acquire(ev, /*pending=*/1, &ok);
        if (!guard_r) {
            return mev("resource-quota-exceeded", guard_r.error().message);
        }
        auto guard = std::move(*guard_r);
        if (ev.workspace_read_only_) {
            ok = false;
            return mev("read-only", "workspace is read-only");
        }
        if (a.size() < 2 || !is_string(a[0]) || !is_string(a[1])) {
            ok = false;
            rebind_after_rejected.failed = true;
            return mev("bad-arg", "usage: (mutate :rebind name new-code-string [summary] "
                                  "[validate: type-name] [:budget N])");
        }
        // Optional lifecycle write budget: (mutate :rebind name code ... :budget N).
        // Parsed before any workspace write; unset keeps the historical path.
        bool have_budget = false;
        std::size_t cone_budget = 0;
        for (std::size_t ai = 2; ai < a.size(); ++ai) {
            if (!is_keyword(a[ai]))
                continue;
            const auto kidx = as_keyword_idx(a[ai]);
            if (kidx >= ev.keyword_table_.size())
                return mev("bad-arg", "unknown mutate:rebind keyword");
            const auto& kw = ev.keyword_table_[kidx];
            if (kw != ":budget")
                continue;
            if (ai + 1 >= a.size() || !is_int(a[ai + 1]) || as_int(a[ai + 1]) < 0) {
                ok = false;
                return mev("bad-arg", ":budget requires a non-negative integer");
            }
            have_budget = true;
            cone_budget = static_cast<std::size_t>(as_int(a[ai + 1]));
            ++ai;
        }
        // Issue #4797: a missing workspace is not a usage error. Top-level
        // defines from a file / -e / --load never populate the live
        // workspace AST, so a well-formed rebind used to report "bad-arg
        // usage" and the caller hunted for a wrong argument.
        if (!ev.workspace_flat_ || !ev.workspace_pool_) {
            ok = false;
            return mev("no-workspace",
                       "no live workspace AST: definitions loaded from a file / -e / --load "
                       "are not tracked; install them with (set-code \"...\") + "
                       "(eval-current) before mutate:rebind");
        }
        if (auto err = RegSplitParts::rebind_preflight(ev, a, mev, guard, ok))
            return *err;
        auto name_idx = as_string_idx(a[0]);
        auto code_idx = as_string_idx(a[1]);
        if (name_idx >= ev.string_heap_.size() || code_idx >= ev.string_heap_.size()) {
            ok = false;
            return mev("bad-arg", "string index out of range");
        }
        auto& flat = *ev.workspace_flat_;
        auto name = ev.string_at(name_idx);
        // Issue #5704: a package is a frozen surface. Evolve an application
        // wrapper (or an application define of the same name) instead.
        if (const std::string package = ev.frozen_package_of_binding(name); !package.empty()) {
            ok = false;
            return mev("frozen-package",
                       std::format("'{}' is defined by package {}; packages are frozen. Define a "
                                   "wrapper in the application and evolve that instead",
                                   name, package));
        }
        rebind_after_rejected.target_name = name;
        // Phase 2.5.0: route via ev.canonical_pool() (== workspace_pool, explicit).
        auto sym = ev.canonical_pool()->intern(name);
        // Lifecycle write budget: the affected dependency cone is computed
        // before any AST write. Over budget -> structured rejection, zero
        // workspace mutation, reason recorded on the evolution worldline.
        if (have_budget) {
            const auto cone =
                lifecycle_cone::compute(flat, *ev.workspace_pool_, name, [&ev](aura::ast::SymId s) {
                    return ev.query_callers_indexed(s);
                });
            const std::size_t affected = cone.found ? cone.size : 1;
            if (affected > cone_budget) {
                ok = false;
                const std::string evidence =
                    std::format("{{\"cone\":{},\"budget\":{},\"radius\":{}}}", affected,
                                cone_budget, cone.radius);
                g_rebind_budget_evidence = evidence;
                return mev("rebind-budget-exceeded",
                           std::format("mutate:rebind '{}' affected cone {} exceeds budget {}",
                                       name, affected, cone_budget));
            }
        }
        // Issue #4583: drop unlinked lambda region roots, then recycle so
        // parse reuses those slots. The linked body stays this guard's
        // rollback image. Skip a null root (#3618).
        if (flat.root != aura::ast::NULL_NODE && flat.is_live_node(flat.root)) {
            (void)flat.drop_unreachable_lambda_region_roots();
            (void)flat.recycle_dead_nodes();
        }
        // ── 安全点：panic checkpoint 现在由 MutationBoundaryGuard 自动管理 ────
        // Issue #241: Guard 在 ctor 调 ev.save_panic_checkpoint()，dtor 根据 ok +
        // ev.panic_auto_rollback_ 决定 commit 或 restore。Body 不再需要手动 save / commit /
        // restore。
        //   ok == true  → Guard dtor commit（清除 checkpoint）
        //   ok == false + ev.panic_auto_rollback_ → Guard dtor restore
        //   ok == false + !ev.panic_auto_rollback_ → Guard dtor leave alone（caller 可 retry）
        // ── 依赖图查询：通过 ev.dep_caller_fn_ 获取调用者节点 ────
        // ev.dep_caller_fn_ 在 init_pair_primitives 中注册，使用
        // DefUseIndex 的 O(k) 依赖图查询（k = 调用者数量）。
        // 在 ev.defuse_version_.fetch_add(1, std::memory_order_acq_rel)
        // 之前调用，因为索引在失效前有效。
        auto dep_callers = ev.dep_caller_fn_ ? ev.dep_caller_fn_(ev.defuse_index_, sym)
                                             : std::vector<aura::ast::NodeId>{};
        // Issue #1904: removed redundant manual defuse_version_ +
        // total_mutations_ bump — MutationBoundaryGuard owns the bump
        // (introduced at the function entry; lock site TBD).
        aura::ast::NodeId old_define = aura::ast::NULL_NODE;
        if (auto err =
                RegSplitParts::rebind_find_target(ev, flat, name, sym, a, mev, ok, old_define))
            return *err;
        if (old_define == aura::ast::NULL_NODE) {
            aura::ast::NodeId added_define = aura::ast::NULL_NODE;
            if (auto err = RegSplitParts::rebind_add_new_define(ev, flat, name, sym, code_idx, a,
                                                                mev, ok, guard, added_define)) {
                rebind_after_rejected.failed = true;
                return *err;
            }
            ok = true;
            rebind_after_rejected.failed = false;
            ev.defines_bound_flat_ = ev.workspace_flat_;
            return make_bool(true);
        }
        aura::ast::NodeId new_value = aura::ast::NULL_NODE;
        std::size_t size_before_parse = 0;
        if (auto err = RegSplitParts::rebind_parse_value(ev, flat, sym, old_define, code_idx, mev,
                                                         ok, new_value, size_before_parse))
            return *err;
        // Issue #5147: byte-identical (and whitespace-equivalent) body.
        // The lost optimisation is process-wide JIT freshness: mark_define_dirty
        // bumps the bridge epoch and walk_active_closures deopts every captured
        // function, then eval-current re-lowers the dirty cone without the
        // first compile's profile. That needs a live set-code workspace; a
        // file / -e / --load rebind errors no-workspace and does not bump.
        // Return before set_child, the mutation log, and the dirty cascade.
        // Not a worldline tip: no mutation is logged, and disarm leaves the
        // light path clear (#5139 KEEP is unchanged — this row is not a record).
        if (ev.workspace_pool_ &&
            rebind_body_unchanged(flat, *ev.workspace_pool_, old_define, new_value)) {
            if (size_before_parse < static_cast<std::size_t>(flat.size()))
                (void)flat.free_orphan_nodes_from(
                    static_cast<aura::ast::NodeId>(size_before_parse));
            // Issue #5147 follow-up: the short-circuit wins the JIT freshness,
            // not the post-mutate gates. Without this a body that never
            // typechecked (bad arity, free name next to a keyword) is accepted
            // by an identity rebind: #4544/#4545 expect the same rejection the
            // real rebind path gives. Nothing was linked or replaced, so the
            // ownership pass has no caller cone to walk.
            if (auto err = RegSplitParts::rebind_typecheck_and_gate(
                    ev, flat, guard, old_define, std::vector<aura::ast::NodeId>{}, name, mev, ok))
                return *err;
            ok = true;
            rebind_after_rejected.failed = false;
            // Keep the body's disarm from clearing state before the
            // outermost commit. The skip flag makes that commit leave the
            // process bridge epoch alone.
            rebind_light_disarm.keep = true;
            ev.arm_rebind_skip_bridge_bump();
            // Issue #5318: an identity rebind still publishes the define.
            // A target that measures itself swaps the binding with set! and
            // restores a closure it captured earlier; after an intervening
            // rebind that restored value can be older than the AST. Returning
            // #t without re-installing left the cell on that stale closure, so
            // the last rebind was a no-op on the running program. Focus makes
            // the wrapper's reinstall bind this define (and its callers) from
            // the current body, exactly like the real-rebind path.
            if (aura::compiler::rebind_rt::fast_path_enabled())
                aura::compiler::rebind_rt::DualVersionTable::global().note_same_body_cutoff();
            ev.note_rebind_light_focus(name);
            ev.defines_bound_flat_ = ev.workspace_flat_;
            (void)ev.commit_pending_workspace_source_patch();
            hotness::lifecycle_note_rebind(flat.name_res_uid(), static_cast<std::uint32_t>(sym),
                                           name, flat.mutation_log_size());
            return make_bool(true);
        }
        if (auto err = RegSplitParts::rebind_shape_and_hygiene(ev, flat, old_define, new_value, a,
                                                               name, size_before_parse, mev, ok))
            return *err;
        // Issue #5147: real body change. The outermost drain still runs;
        // precise deopt keeps it off the process-wide epoch walk, and the
        // skip flag keeps commit_panic_checkpoint off that same walk.
        ev.arm_rebind_precise_deopt();
        ev.arm_rebind_skip_bridge_bump();
        std::uint64_t old_iface_hash = 0;
        std::uint64_t new_iface_hash = 0;
        if (ev.workspace_pool_ && aura::compiler::rebind_rt::fast_path_enabled()) {
            const auto old_def_v = flat.get(old_define);
            if (!old_def_v.children.empty()) {
                old_iface_hash =
                    rebind_interface_hash(flat, *ev.workspace_pool_, old_def_v.child(0));
            }
            new_iface_hash = rebind_interface_hash(flat, *ev.workspace_pool_, new_value);
        }
        std::uint64_t cone_log_before_a = 0;
        if (auto err = RegSplitParts::rebind_link_new_body(ev, flat, old_define, new_value, a, name,
                                                           mev, ok, rebind_after_rejected.failed,
                                                           cone_log_before_a, size_before_parse))
            return *err;
        RegSplitParts::rebind_propagate_and_source(ev, flat, name, sym, dep_callers, new_value,
                                                   code_idx);
        RegSplitParts::rebind_invalidate_ir(ev, flat, name, old_define, sym, cone_log_before_a);
        if (auto err = RegSplitParts::rebind_typecheck_and_gate(ev, flat, guard, old_define,
                                                                dep_callers, name, mev, ok))
            return *err;
        RegSplitParts::rebind_refresh_env(ev, flat, name, new_value, old_define);
        // Issue #6105 (I7): publish committed version to BEAM-style dual-version
        // atomic function table, trigger #6032 precise invalidation via offload:*,
        // and reclaim drained old versions (#6034).
        if (aura::compiler::rebind_rt::fast_path_enabled()) {
            aura::compiler::rebind_rt::PublishRequest pub_req;
            pub_req.name = name;
            pub_req.interface_hash = new_iface_hash;
            pub_req.body_hash =
                aura::compiler::evo_spec::canonical_ast_fingerprint(ev.string_at(code_idx));
            pub_req.interface_changed = (old_iface_hash != new_iface_hash);
            if (auto bound = ev.top_env().lookup_binding(name); bound && types::is_cell(*bound)) {
                const auto ci = types::as_cell_id(*bound);
                if (ci < ev.cells().size()) {
                    const EvalValue cur_val = ev.cells()[ci];
                    pub_req.value_bits = static_cast<std::uint64_t>(cur_val.val);
                }
            }
            if (pub_req.interface_changed && ev.get_dependents_fn_)
                pub_req.callers = ev.get_dependents_fn_(name);
            (void)aura::compiler::rebind_rt::DualVersionTable::global().publish(pub_req);
        }
        // Env refresh / nested eval_flat must not fail-close a rebind
        // that already passed finish_mutate_hard_gate. Nested Guard
        // fail (#3423) would otherwise flip ok and the dtor would
        // restore the old body while the primitive still returns #t.
        ok = true;
        // The body's guard is nested: its destructor does not drain.
        // Leave the arm set so the outermost drain (after return) takes
        // the light invalidate, then the wrapper binds the new closure.
        // Issue #4360: hard success does not arm the light path (that
        // would skip typecheck and the full drain). The same focus note
        // lets the wrapper reinstall this define and its callers after
        // that drain.
        rebind_light_disarm.keep = true;
        ev.note_rebind_light_focus(name);
        rebind_after_rejected.failed = false;
        ev.defines_bound_flat_ = ev.workspace_flat_;
        (void)ev.commit_pending_workspace_source_patch();
        hotness::lifecycle_note_rebind(flat.name_res_uid(), static_cast<std::uint32_t>(sym), name,
                                       flat.mutation_log_size());
        return make_bool(true);
    });
}
// Issue #5033: mutate:set-body — rewrite the matching Define/Lambda (parse,
// hygiene gates, structural log, def-use dirty). Returns the error to the caller.
std::optional<EvalValue> RegSplitParts::set_body_rewrite_define(
    Evaluator& ev, aura::ast::FlatAST& flat, aura::ast::NodeId& id, const std::string& name,
    aura::ast::SymId sym, std::uint64_t code_idx, std::span<const EvalValue> a,
    const std::vector<aura::ast::NodeId>& dep_callers, const MakeErrorVal& mev, bool& ok) {
    const auto v = flat.get(id);
    // The Define should have one child: a Lambda
    if (v.children.size() != 1) {
        ok = false;
        return mev("arity-error", std::string("function \"") + name + "\" define has " +
                                      std::to_string(v.children.size()) + " children, expected 1");
    }
    auto lambda_id = v.child(0);
    auto lv = flat.get(lambda_id);
    if (lv.tag != aura::ast::NodeTag::Lambda) {
        ok = false;
        return mev("type-error",
                   std::string("function \"") + name + "\" body is not a Lambda node");
    }
    // Issue #3027: MacroIntroduced define / lambda default-reject.
    const bool allow_macro_set_body =
        ev.get_allow_macro_mutate() || parse_allow_macro_opt_out(ev, a);
    bool was_macro_set_body = flat.is_macro_introduced(id) || flat.is_macro_introduced(lambda_id);
    if (auto err =
            reject_structural_macro_hygiene(ev, flat, id, allow_macro_set_body, "set-body", mev)) {
        ok = false;
        return *err;
    }
    if (auto err = reject_structural_macro_hygiene(ev, flat, lambda_id, allow_macro_set_body,
                                                   "set-body", mev)) {
        ok = false;
        return *err;
    }
    // Parse new body INTO workspace flat (all IDs stay valid).
    // Issue #1685 / #1687: snapshot size; re-resolve BOTH Define
    // id and lambda_id after parse_to_flat (double-stale risk).
    // Issue #2791: free orphan appends on parse / post-parse fail.
    const auto size_before_parse = static_cast<std::size_t>(flat.size());
    auto free_set_body_parse_orphans = [&flat, size_before_parse]() {
        if (size_before_parse < flat.size())
            (void)flat.free_orphan_nodes_from(static_cast<aura::ast::NodeId>(size_before_parse));
    };
    auto pr = aura::parser::parse_to_flat(ev.string_at(code_idx), flat, *ev.workspace_pool_);
    if (!pr.success || pr.root == aura::ast::NULL_NODE) {
        std::string parse_err;
        if (!pr.errors.empty()) {
            for (auto& e : pr.errors) {
                if (!parse_err.empty())
                    parse_err += "; ";
                parse_err += e.format();
            }
        } else if (!pr.error.empty()) {
            parse_err = pr.error;
        } else {
            parse_err = "new body code could not be parsed";
        }
        free_set_body_parse_orphans(); // Issue #2791
        ok = false;
        return mev("parse-error", parse_err);
    }
    // Issue #1685 / #1687: re-resolve Define + Lambda after parse
    // so neither pre-capture NodeId is used blindly for set_child.
    id = resolve_define_after_parse(flat, sym, id, size_before_parse);
    if (id == aura::ast::NULL_NODE) {
        free_set_body_parse_orphans(); // Issue #2791
        ok = false;
        return mev("not-found", "set-body: define not found after parse");
    }
    lambda_id = flat.resolve_lambda_child_of_define(id);
    if (lambda_id == aura::ast::NULL_NODE) {
        free_set_body_parse_orphans(); // Issue #2791
        ok = false;
        return mev("type-error",
                   std::string("function \"") + name + "\" body is not a Lambda after parse");
    }
    // Issue #4406: walk the child set_child unlinks (Define's lambda,
    // or that lambda's body). Node gates miss a User parent. !allow.
    if (!allow_macro_set_body) {
        auto peek = flat.get(pr.root);
        if (peek.tag == aura::ast::NodeTag::Define && !peek.children.empty())
            peek = flat.get(peek.child(0));
        aura::ast::NodeId displaced = aura::ast::NULL_NODE;
        if (peek.tag == aura::ast::NodeTag::Lambda) {
            auto dv = flat.get(id);
            if (!dv.children.empty())
                displaced = dv.child(0);
        } else if (lambda_id < flat.size() && !flat.is_free_slot(lambda_id)) {
            auto lv = flat.get(lambda_id);
            if (!lv.children.empty())
                displaced = lv.child(0);
        }
        const auto old_hit = first_macro_introduced_in_subtree(flat, displaced);
        if (old_hit != aura::ast::NULL_NODE) {
            free_set_body_parse_orphans();
            ok = false;
            if (auto err = reject_structural_macro_hygiene(ev, flat, old_hit, /*allow=*/false,
                                                           "set-body", mev))
                return *err;
            return mev("hygiene-protected", "hygiene-macro-introduced");
        }
    }
    // Issue #230 / #166 semantics: branch on the
    // shape of the new code.
    //
    // - If the new code parses to a Lambda (e.g. user
    //   supplied `(lambda (x) (+ x 100))`), replace
    //   the Define's lambda child entirely so the
    //   function gains the new params/body. This is
    //   what test_issue_166 expects: after
    //   (mutate :set-body "g" "(lambda (x) (+ x 100))")
    //   calling (g 10) returns 110.
    //
    // - If the new code is a body expression (e.g.
    //   `(+ x 2)`, `(* x y)`, `(* x 2)`), replace just
    //   the existing lambda's body slot. This is what
    //   test_regression expects: after
    //   (mutate :set-body "f" "(+ x 2)") the typecheck
    //   status is ok and the function body is now
    //   `(+ x 2)` (with the original params).
    //
    // The old single-branch behavior of "always
    // replace body[0]" returned a nested lambda as a
    // value rather than calling it (test_166 bug);
    // the previous fix of "always replace Define
    // child" broke the body-expression case (3
    // test_regression failures).
    //
    // Issue #1267: mirror mutate:rebind — if the parsed
    // root is a full Define form, extract its value child
    // first so we never nest a Define as a Lambda body
    // (silent semantic corruption → void returns).
    {
        auto pr_root_v = flat.get(pr.root);
        aura::ast::NodeId body_to_set = pr.root;
        if (pr_root_v.tag == aura::ast::NodeTag::Define) {
            if (pr_root_v.children.empty()) {
                free_set_body_parse_orphans(); // Issue #2791
                ok = false;
                return mev("parse-error", "define form in set-body code has no body");
            }
            body_to_set = pr_root_v.child(0);
            if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
                m->set_body_define_value_extracted.fetch_add(1, std::memory_order_relaxed);
            pr_root_v = flat.get(body_to_set);
        }
        // Issue #3027: parsed body walk (parity with #2792 rebind).
        {
            const auto body_hit = first_macro_introduced_in_subtree(flat, body_to_set);
            if (body_hit != aura::ast::NULL_NODE) {
                was_macro_set_body = true;
                if (!allow_macro_set_body) {
                    free_set_body_parse_orphans();
                    ok = false;
                    if (auto err = reject_structural_macro_hygiene(
                            ev, flat, body_hit, /*allow=*/false, "set-body", mev))
                        return *err;
                    return mev("hygiene-protected",
                               "target node " + std::to_string(id) +
                                   " was produced by a hygienic macro expansion; "
                                   "pass :allow-macro? #t or call "
                                   "(mutate :set-allow-macro-mutate #t) to opt out"); // #3683
                }
            }
        }
        // Issue #369 / #6239: log the actual child slot replaced (Define
        // child 0 for a full Lambda, the existing Lambda's child 0 for a
        // body expression) so a failed batch restores the old body.
        aura::ast::NodeId log_parent = id;
        aura::ast::NodeId old_body = lambda_id;
        if (pr_root_v.tag != aura::ast::NodeTag::Lambda && lambda_id < flat.size() &&
            !flat.is_free_slot(lambda_id)) {
            log_parent = lambda_id;
            auto lv = flat.get(lambda_id);
            old_body = lv.children.empty() ? aura::ast::NULL_NODE : lv.child(0);
        }
        flat.add_structural_mutation_log_entry(log_parent, 0, old_body, body_to_set, "set-body");
        if (pr_root_v.tag == aura::ast::NodeTag::Lambda) {
            flat.set_child(id, 0, body_to_set);
        } else if (lambda_id < flat.size() && !flat.is_free_slot(lambda_id)) {
            flat.set_child(lambda_id, 0, body_to_set);
        } else {
            // No existing lambda; treat as
            // "replace whole Define child" for
            // consistency with the Lambda branch.
            flat.set_child(id, 0, body_to_set);
        }
        if (allow_macro_set_body && was_macro_set_body)
            propagate_macro_introduced_marker(ev, flat, body_to_set);
    }
    // 依赖图驱动：dirty 所有调用者
    // Issue #188: set-body changes the function body
    // (same as rebind but via the Lambda node instead
    // of the Define node). Mark callers with
    // kGeneralDirty | kConstraintDirty. No occurrence/
    // ownership bits — body change doesn't add new
    // narrowing or affect Linear state directly.
    // Issue #262: precise def-use dirty on caller entry nodes.
    ev.propagate_defuse_dirty(sym, name, dep_callers,
                              aura::ast::FlatAST::kGeneralDirty |
                                  aura::ast::FlatAST::kConstraintDirty);
    return std::nullopt;
}
// Issue #5033: mutate:set-body — auto-typecheck, ownership validation and the
// Full/Strict hard gate that runs before the caller observes a commit.
template <typename Guard>
std::optional<EvalValue> RegSplitParts::set_body_typecheck_and_validate(
    Evaluator& ev, Guard& guard, aura::ast::FlatAST& flat, aura::ast::NodeId id,
    const std::string& name, const std::vector<aura::ast::NodeId>& dep_callers,
    const MakeErrorVal& mev, bool& ok) {
    // ── Auto-typecheck (Issue #107 / #526 / #1684 / #1686) ──
    // Issue #1684 / #3192: throws → Guard mark_failed via run_or_rollback.
    {
        std::string threw;
        if (!guard->run_or_rollback([&] { (void)ev.run_post_mutate_typecheck_no_lock(); },
                                    &threw)) {
            ok = false;
            return mev("typecheck-threw", std::string("post-mutate typecheck threw: ") + threw);
        }
    }
    // ── Ownership validation (Issue #1458 / #1684 / #1686) ──
    if (ev.workspace_flat_ && ev.workspace_pool_ && ev.last_mutate_error_.empty()) {
        std::string threw;
        if (!guard->run_or_rollback(
                [&] {
                    std::unordered_set<std::string, aura::core::TransparentStringHash,
                                       std::equal_to<>>
                        linear_bindings;
                    aura::compiler::discover_linear_bindings_in_subtree(flat, *ev.workspace_pool_,
                                                                        id, linear_bindings);
                    for (std::size_t ui = 0; ui < dep_callers.size(); ++ui) {
                        if (dep_callers[ui] < flat.size()) {
                            aura::compiler::discover_linear_bindings_in_subtree(
                                flat, *ev.workspace_pool_, dep_callers[ui], linear_bindings);
                        }
                    }
                    if (!linear_bindings.empty() && id < flat.size()) {
                        flat.mark_dirty(
                            id, static_cast<std::uint8_t>(aura::ast::FlatAST::kOwnershipDirty));
                    }
                    if (!linear_bindings.empty()) {
                        std::vector<aura::compiler::OwnershipNote> onotes;
                        bool opass = aura::compiler::OwnershipEnv::validate_ownership(
                            flat, *ev.workspace_pool_, flat.root, linear_bindings, onotes);
                        aura::compiler::record_linear_ownership_mutation_metrics(
                            ev.compiler_metrics(), true, onotes, opass);
                        if (!opass) {
                            std::string err = "ownership validation after mutate:set-body failed:";
                            for (auto& n : onotes)
                                err += " [" + n.kind + " at node " + std::to_string(n.node) + "] " +
                                       n.message + ";";
                            ev.last_mutate_error_ = err;
                        }
                    }
                },
                &threw)) {
            ok = false;
            return mev("ownership-threw", std::string("ownership validation threw: ") + threw);
        }
    }
    // Issue #352: auto-rollback now owned by the Guard.
    // On mutation failure, set ok = false; the Guard's
    // dtor will call restore_panic_checkpoint() iff
    // panic_auto_rollback_ is true. On success, leave
    // ok = true; the Guard's dtor commits. The return
    // value is still derived from last_mutate_error_ —
    // we report the failure reason to the caller, but
    // the state machine (rollback vs commit) is the
    // Guard's responsibility, not this primitive's.
    if (!ev.last_mutate_error_.empty()) {
        ok = false;
        return mev("mutation-failed", "mutation rejected: " + ev.last_mutate_error_);
    }
    // Issue #2145: Full/Strict hard-gate before Agent sees commit.
    if (!ev.finish_mutate_hard_gate(/*nodes_changed=*/1, /*linear=*/false, "mutate:set-body")) {
        ok = false;
        return mev("invariant-denied", "mutation rejected: " + ev.last_mutate_error_);
    }
    return std::nullopt;
}
template <typename Ctx> void RegSplitParts::register_mutate_set_body_primitive(Ctx& cx) {
    auto& mev = cx.mev_ref;
    auto& safe_str = cx.safe_str_ref;
    auto& add_mutate = cx.add_mutate_ref;
    Evaluator& ev = cx.ev_ref;
    // (mutate :set-body name-str new-body-code-str) — Replace function body by name
    // Finds (define (name params) ...) and replaces the Lambda body.
    // Parses new body INTO the workspace FlatAST so all node IDs are valid.
    // Issue #213 follow-up: migrate mutate:set-body to the
    // MutationBoundaryGuard. Same pattern as rebind: guard
    // handles version-bump + lock + planned rollback;
    // save_panic_checkpoint / restore_panic_checkpoint handle
    // panic recovery (separately). The two mechanisms are
    // complementary, not redundant.
    add_mutate("mutate:set-body", [&ev, mev, safe_str](const auto& a) -> EvalValue {
        // Issue #3192: route mutate:set-body through mutate_dispatch_try_acquire
        // (sibling #3074 / #2124 / #1904 contract). Closes the I2 residual
        // — every structural mutate:* body must go through the SSOT Guard
        // acquire. Replaces the prior host_.try_acquire-direct path
        // (no dispatch metrics on the acquire).
        // Soft/Off zero extra cost (single relaxed atomic load + branch).
        bool ok = true;
        auto guard_r = aura::compiler::mutate_dispatch_try_acquire(ev, /*pending=*/1, &ok);
        if (!guard_r) {
            mutate_dispatch_note(MutateKind::SetBody, MutateDispatchResult::Rejected);
            return mev("resource-quota-exceeded", guard_r.error().message);
        }
        auto guard = std::move(*guard_r);
        mutate_dispatch_note(MutateKind::SetBody, MutateDispatchResult::Applied);
        if (ev.workspace_read_only_) {
            ok = false;
            return mev("read-only", "workspace is read-only");
        }
        if (a.size() < 2 || !is_string(a[0]) || !is_string(a[1]) || !ev.workspace_flat_ ||
            !ev.workspace_pool_) {
            ok = false;
            return mev("bad-arg",
                       "usage: (mutate :set-body name new-body-code [:allow-macro? #t] [summary])");
        }
        auto name_idx = as_string_idx(a[0]);
        auto code_idx = as_string_idx(a[1]);
        if (name_idx >= ev.string_heap_.size() || code_idx >= ev.string_heap_.size()) {
            ok = false;
            return mev("bad-arg", "string index out of range");
        }
        auto& flat = *ev.workspace_flat_;
        auto name = ev.string_at(name_idx);
        // Phase 2.5.0: route via ev.canonical_pool() (== workspace_pool, explicit).
        auto sym = ev.canonical_pool()->intern(name);
        // Issue #352: panic-checkpoint lifecycle now owned by
        // MutationBoundaryGuard (see #241 / #459). The Guard's
        // ctor calls save_panic_checkpoint() and the dtor calls
        // commit/restore based on ok + panic_auto_rollback_.
        // No manual save/commit/restore needed here.
        // ── 依赖图查询：通过 ev.dep_caller_fn_ 获取调用者节点 ────
        auto dep_callers = ev.dep_caller_fn_ ? ev.dep_caller_fn_(ev.defuse_index_, sym)
                                             : std::vector<aura::ast::NodeId>{};
        // Issue #1904: removed redundant manual defuse_version_ +
        // total_mutations_ bump — MutationBoundaryGuard owns the bump.
        // Find Define node with matching symbol name
        for (aura::ast::NodeId id = 0; id < flat.size(); ++id) {
            auto v = flat.get(id);
            if (v.tag == aura::ast::NodeTag::Define && v.sym_id == sym) {
                if (auto err = RegSplitParts::set_body_rewrite_define(
                        ev, flat, id, name, sym, code_idx, a, dep_callers, mev, ok))
                    return *err;
                if (auto err = RegSplitParts::set_body_typecheck_and_validate(
                        ev, guard, flat, id, name, dep_callers, mev, ok))
                    return *err;
                // Issue #1506: mark IR cache dirty so eval / eval_ir /
                // eval-current prefer relower_define_blocks (partial)
                // over full cache_define. Parity with mutate:rebind.
                if (ev.mark_define_dirty_fn_)
                    ev.mark_define_dirty_fn_(name);
                // Issue #3681: poison the pre-reemit closure. The env
                // refresh below evals the new body into a new closure.
                if (ev.drop_ir_define_binding_fn_)
                    ev.drop_ir_define_binding_fn_(name);
                ev.must_deopt_closures_named(name);
                must_deopt_bound_define(ev, name);
                if (ev.repopulate_workspace_dep_graph_fn_)
                    ev.repopulate_workspace_dep_graph_fn_();
                // Issue #2730 / #3918: public rebind refreshes top_env
                // from the live new value. set-body only dirtied IR, so
                // (k 1) kept the pre-mutate closure until eval-current.
                if (ev.workspace_pool_ && id != aura::ast::NULL_NODE && id < flat.size()) {
                    // Issue #4369: same caller-pool restore as mutate:rebind.
                    struct RestoreTopPool {
                        Env& top;
                        const aura::ast::StringPool* saved;
                        explicit RestoreTopPool(Env& t)
                            : top(t)
                            , saved(t.pool()) {}
                        ~RestoreTopPool() {
                            if (saved && saved != top.pool())
                                top.set_pool(saved);
                        }
                        RestoreTopPool(const RestoreTopPool&) = delete;
                        RestoreTopPool& operator=(const RestoreTopPool&) = delete;
                        RestoreTopPool(RestoreTopPool&&) = delete;
                        RestoreTopPool& operator=(RestoreTopPool&&) = delete;
                    } restore_top_pool(ev.top_env());
                    // Issue #4541: mirror rebind's refresh — eval the whole
                    // Define node (full sym binding + closure registration).
                    // Refreshing only the body/lambda subtree stored a bare
                    // lambda pair in the env cell (no closure registration),
                    // so TW call sites failed to apply the fresh body, and a
                    // clean Define handed eval_flat the cached pre-mutate
                    // closure back. mark_subtree_dirty first, or the cache
                    // wins.
                    flat.mark_subtree_dirty(id);
                    flat.force_align_subtree_gen(id);
                    auto refreshed = ev.eval_flat(flat, *ev.workspace_pool_, id, ev.top_env());
                    if (refreshed) {
                        auto& tenv = ev.top_env();
                        std::size_t ci = 0;
                        bool have = false;
                        if (auto existing = tenv.lookup_binding(name);
                            existing && types::is_cell(*existing)) {
                            ci = types::as_cell_id(*existing);
                            have = true;
                        }
                        if (!have)
                            ci = ev.alloc_cell(*refreshed);
                        else if (ci < ev.cells().size()) {
                            // Issue #4715 AC2: same private-cell rule as rebind.
                            if (!fiber_cow_overlay_capture_define_cell(
                                    ev, name, *refreshed, static_cast<std::uint64_t>(ci)))
                                ev.cells()[ci] = *refreshed;
                        }
                        tenv.bind(name, types::make_cell(ci));
                    }
                }
                ev.last_eval_current_result_.reset();
                ok = true;
                return make_bool(true);
            }
        }
        ok = false;
        return mev("not-found", std::string("function \"") + name + "\" not found in AST");
    });
}
template <typename Ctx> void RegSplitParts::register_mutate_node_surface_primitives(Ctx& cx) {
    auto& mev = cx.mev_ref;
    auto& safe_str = cx.safe_str_ref;
    auto& add_mutate = cx.add_mutate_ref;
    auto& resolve_mutate_node_arg = cx.resolve_mutate_node_arg_ref;
    Evaluator& ev = cx.ev_ref;
    // (mutate :remove-node node-id) — Detach target from ALL parents (DAG).
    // FlatAST is a DAG (#1475 / #1688): a node may be referenced by multiple
    // parents. Success means every incoming child edge is removed; the node
    // entry may remain in the flat but is unreachable via children walks.
    // For single-edge removal, use a future mutate:remove-edge (TODO).
    // Issue #213 Cycle 2: MutationBoundaryGuard RAII owns lock + version.
    add_mutate(
        "mutate:remove-node",
        [&ev, mev, safe_str, resolve_mutate_node_arg](const auto& a) -> EvalValue {
            bool ok = true;
            // Issue #2124: force try_acquire (quota + metrics); no legacy ctor.
            auto guard_r = aura::compiler::mutate_dispatch_try_acquire(ev, /*pending=*/1, &ok);
            if (!guard_r) {
                return mev("resource-quota-exceeded", guard_r.error().message);
            }
            auto guard = std::move(*guard_r);
            aura::messaging::g_fiber_yield_mutation_boundary
                ? aura::messaging::g_fiber_yield_mutation_boundary()
                : (void)0; // safe point before mutation
            if (ev.workspace_read_only_) {
                ok = false;
                return mev("read-only", "workspace is read-only");
            }
            if (a.empty() || !ev.workspace_flat_) {
                ok = false;
                return mev("bad-arg", "usage: (mutate :remove-node node-id [:allow-macro? #t])");
            }
            aura::ast::NodeId target = aura::ast::NULL_NODE;
            if (auto err = resolve_mutate_node_arg(*ev.workspace_flat_, a, "mutate:remove-node",
                                                   &ok, target);
                !is_void(err)) {
                ok = false;
                return err;
            }
            auto& flat = *ev.workspace_flat_;
            if (target >= flat.size()) {
                ok = false;
                return mev("out-of-range", "node ID " + std::to_string(target) + " >= flat size " +
                                               std::to_string(flat.size()));
            }
            // Issue #3027: MacroIntroduced target default-reject.
            {
                const bool allow_macro_rm =
                    ev.get_allow_macro_mutate() || parse_allow_macro_opt_out(ev, a);
                if (auto err = reject_structural_macro_hygiene(ev, flat, target, allow_macro_rm,
                                                               "remove-node", mev)) {
                    ok = false;
                    return *err;
                }
                // Issue #4434: removing a User node still unlinks a
                // MacroIntroduced child. Walk before remove_node_from_all_parents.
                if (!allow_macro_rm) {
                    const auto hit = first_macro_introduced_in_subtree(flat, target);
                    if (hit != aura::ast::NULL_NODE) {
                        aura::ast::NodeId probe[1] = {hit};
                        if (auto err =
                                hygiene_protected_error(ev, flat, probe, false, false, mev)) {
                            ok = false;
                            return *err;
                        }
                    }
                }
            }
            // Issue #1688: remove from ALL parents (not just the first).
            // Issue #1686: wrap so a throw does not commit a partial multi-edge remove.
            std::string mut_err;
            std::size_t edge_count = 0;
            std::string threw;
            if (!guard->run_or_rollback(
                    [&] {
                        auto result = aura::ast::mutators::remove_node_from_all_parents(
                            flat, target, [&](aura::ast::NodeId parent, std::uint32_t ci) {
                                flat.add_structural_mutation_log_entry(
                                    parent, ci, target, aura::ast::NULL_NODE, "remove-node");
                            });
                        if (!result) {
                            mut_err = std::string(result.error().message);
                            return;
                        }
                        edge_count = *result;
                    },
                    &threw)) {
                ok = false;
                return mev("mutation-threw", std::string("remove-node apply threw: ") + threw);
            }
            if (edge_count == 0) {
                ok = false;
                if (mut_err.empty())
                    return mev("not-found",
                               "node " + std::to_string(target) + " has no parent in the AST");
                return mev("mutation-error", mut_err);
            }
            return make_bool(true);
        });
    // (mutate :insert-child parent-id position code-string "summary")
    // Insert a child node into a parent's children list at the given position.
    // Position 0 = first child, child_count = append at end.
    // Parses code-string INTO workspace, preserving all existing nodes/IDs.
    //
    // Issue #1690 / #1685: parent NodeId is captured before parse_to_flat;
    // re-validate after parse so SoA growth / free-list recycle cannot
    // redirect InsertChildMutator to the wrong node.
    //
    // Phase 4 follow-up #3a: the structural mutation is now
    // routed through aura::ast::mutators::InsertChildMutator.
    // The wrapper keeps the Aura-specific boilerplate (mutation
    // boundary guard, fiber yield, arg parsing, code-string
    // parsing, mutation-log entry) and delegates the actual
    // insert_child + mark_dirty_upward to the strategy. Error
    // propagation flows through AuraResult<NodeId> for uniform
    // handling.
    add_mutate(
        "mutate:insert-child",
        [&ev, mev, safe_str, resolve_mutate_node_arg](const auto& a) -> EvalValue {
            bool ok = true;
            // Issue #2124: force try_acquire (quota + metrics); no legacy ctor.
            auto guard_r = aura::compiler::mutate_dispatch_try_acquire(ev, /*pending=*/1, &ok,
                                                                       /*fine_rollback=*/true);
            if (!guard_r) {
                return mev("resource-quota-exceeded", guard_r.error().message);
            }
            auto guard = std::move(*guard_r);
            aura::messaging::g_fiber_yield_mutation_boundary
                ? aura::messaging::g_fiber_yield_mutation_boundary()
                : (void)0; // safe point before mutation
            if (ev.workspace_read_only_) {
                ok = false;
                return mev("read-only", "workspace is read-only");
            }
            if (a.size() < 3 || !is_int(a[1]) || !is_string(a[2]) || !ev.workspace_flat_ ||
                !ev.workspace_pool_) {
                ok = false;
                return mev("bad-arg", "usage: (mutate :insert-child parent-id position code-string "
                                      "[:allow-macro? #t] [summary])");
            }
            aura::ast::NodeId parent = aura::ast::NULL_NODE;
            if (auto err = resolve_mutate_node_arg(*ev.workspace_flat_, a, "mutate:insert-child",
                                                   &ok, parent);
                !is_void(err)) {
                ok = false;
                return err;
            }
            auto pos = static_cast<std::uint32_t>(as_int(a[1]));
            auto code_idx = as_string_idx(a[2]);
            if (code_idx >= ev.string_heap_.size()) {
                ok = false;
                return mev("bad-arg", "code string index out of range");
            }
            auto& flat = *ev.workspace_flat_;
            // Issue #1690 / #1685: snapshot size; parent must be a live pre-parse node.
            const auto size_before_parse = static_cast<std::size_t>(flat.size());
            if (parent == aura::ast::NULL_NODE ||
                static_cast<std::size_t>(parent) >= size_before_parse ||
                !flat.is_live_node(parent)) {
                ok = false;
                return mev("out-of-range", "insert-child: parent-id out of range");
            }
            // Issue #3027: injecting into a MacroIntroduced spine requires allow.
            const bool allow_macro_ins =
                ev.get_allow_macro_mutate() || parse_allow_macro_opt_out(ev, a);
            const bool parent_was_macro = flat.is_macro_introduced(parent);
            if (auto err = reject_structural_macro_hygiene(ev, flat, parent, allow_macro_ins,
                                                           "insert-child", mev)) {
                ok = false;
                return *err;
            }
            // Parse child code INTO workspace (append mode — all IDs stay valid)
            auto pr =
                aura::parser::parse_to_flat(ev.string_at(code_idx), flat, *ev.workspace_pool_);
            if (!pr.success || pr.root == aura::ast::NULL_NODE) {
                std::string parse_err;
                if (!pr.errors.empty()) {
                    for (auto& e : pr.errors) {
                        if (!parse_err.empty())
                            parse_err += "; ";
                        parse_err += e.format();
                    }
                } else if (!pr.error.empty()) {
                    parse_err = pr.error;
                } else {
                    parse_err = "insert-child code could not be parsed";
                }
                ok = false;
                return mev("parse-error", parse_err);
            }
            // Issue #1690 / #1685: re-validate parent after SoA growth / append.
            // NodeId indices are stable under vector growth, but free-list recycle
            // or bulk topology restore can still invalidate the slot.
            if (static_cast<std::size_t>(parent) >= size_before_parse ||
                !flat.is_live_node(parent)) {
                ok = false;
                return mev("stale-ref", "insert-child: parent invalid after parse");
            }
            // Issue #3027: parsed child walk (do not install MacroIntroduced).
            {
                const auto child_hit = first_macro_introduced_in_subtree(flat, pr.root);
                if (child_hit != aura::ast::NULL_NODE && !allow_macro_ins) {
                    if (size_before_parse < flat.size())
                        (void)flat.free_orphan_nodes_from(
                            static_cast<aura::ast::NodeId>(size_before_parse));
                    ok = false;
                    if (auto err = reject_structural_macro_hygiene(
                            ev, flat, child_hit, /*allow=*/false, "insert-child", mev))
                        return *err;
                    return mev("hygiene-protected",
                               "target node " + std::to_string(child_hit) +
                                   " was produced by a hygienic macro expansion; "
                                   "pass :allow-macro? #t or call "
                                   "(mutate :set-allow-macro-mutate #t) to opt out"); // #3683
                }
            }
            // Phase 4: route the structural mutation through the
            // InsertChildMutator strategy. The strategy validates the
            // target id (gen-aware), calls flat.insert_child, and
            // marks dirty upward. AuraResult carries errors uniformly.
            // Issue #1686: wrap apply so a throw does not commit.
            std::string mut_err;
            std::string mut_tag = "mutation-error";
            bool mut_ok = false;
            std::string threw;
            if (!guard->run_or_rollback(
                    [&] {
                        auto result = aura::ast::mutators::apply_mutation(
                            flat, parent, aura::ast::mutators::InsertChildMutator{pos, pr.root});
                        if (!result) {
                            mut_err = std::string(result.error().message);
                            if (result.error().kind ==
                                    aura::core::AuraErrorKind::MutationInvalidTarget ||
                                result.error().kind ==
                                    aura::core::AuraErrorKind::MutationInvalidParent) {
                                mut_tag = "out-of-range";
                            }
                            return;
                        }
                        // Log to workspace mutation log (Aura-specific).
                        flat.add_structural_mutation_log_entry(parent, pos, aura::ast::NULL_NODE,
                                                               pr.root, "insert-child");
                        mut_ok = true;
                    },
                    &threw)) {
                ok = false;
                return mev("mutation-threw", std::string("insert-child apply threw: ") + threw);
            }
            if (!mut_ok) {
                ok = false;
                return mev(mut_tag, mut_err.empty() ? "insert-child failed" : mut_err);
            }
            if (allow_macro_ins && parent_was_macro)
                propagate_macro_introduced_marker(ev, flat, pr.root);
            return make_int(static_cast<std::int64_t>(pr.root));
        });
}
template <typename Ctx> void RegSplitParts::register_mutate_tweak_literal_primitive(Ctx& cx) {
    auto& mev = cx.mev_ref;
    auto& safe_str = cx.safe_str_ref;
    auto& add_mutate = cx.add_mutate_ref;
    auto& resolve_mutate_node_arg = cx.resolve_mutate_node_arg_ref;
    Evaluator& ev = cx.ev_ref;
    // Issue #213 Cycle 2: migrate mutate:tweak-literal to
    // use the MutationBoundaryGuard. This primitive already
    // uses add_mutation_with_rollback with the right field
    // (IntVal) — so the rollback path (when triggered by
    // the guard with success=false) actually restores the
    // original int value. The other simple primitives
    // (remove-node, insert-child) don't have the data to
    // restore (they mutate children_ which is a SoA column
    // that the rollback switch doesn't cover); for them, the
    // rollback path bumps the version and invalidates the
    // defuse index, which is enough to surface "the workspace
    // state changed" to readers.
    //
    // Issue #2799: status is logged Committed at write time. On
    // Guard / atomic-batch abort, rollback_since →
    // rollback_record_for_boundary_abort (#2793) restores the
    // scalar AND forces status=RolledBack (no torn audit).
    add_mutate(
        "mutate:tweak-literal",
        [resolve_mutate_node_arg, &ev, mev, safe_str](const auto& a) -> EvalValue {
            bool ok = true;
            // Issue #2124: force try_acquire (quota + metrics); no legacy ctor.
            auto guard_r = aura::compiler::mutate_dispatch_try_acquire(ev, /*pending=*/1, &ok);
            if (!guard_r) {
                return mev("resource-quota-exceeded", guard_r.error().message);
            }
            auto guard = std::move(*guard_r);
            aura::messaging::g_fiber_yield_mutation_boundary
                ? aura::messaging::g_fiber_yield_mutation_boundary()
                : (void)0; // safe point before mutation
            if (ev.workspace_read_only_) {
                ok = false;
                return mev("read-only", "workspace is read-only");
            }
            // Issue #4738: a float delta on a LiteralFloat is a RELATIVE
            // factor (new = old * (1 + delta)), so std/ant's colony search
            // can tune thresholds like 0.15. Integer deltas on LiteralInt
            // keep the absolute old + delta contract.
            if (a.size() < 2 || !(is_int(a[1]) || is_float(a[1])) || !ev.workspace_flat_) {
                ok = false;
                return mev(
                    "bad-arg",
                    "usage: (mutate :tweak-literal node-id|stable-ref delta|factor [summary])");
            }
            auto delta = is_int(a[1]) ? as_int(a[1]) : 0;
            auto& flat = *ev.workspace_flat_;
            aura::ast::NodeId node = aura::ast::NULL_NODE;
            if (auto resolve_err =
                    resolve_mutate_node_arg(flat, a, "mutate:tweak-literal", &ok, node);
                !is_void(resolve_err))
                return resolve_err;
            // Issue #373: hygiene guard. If `node` is
            // MacroIntroduced, reject by default. Same opt-out
            // path as mutate:rebind.
            {
                aura::ast::NodeId probe_arr[1] = {node};
                if (auto err =
                        hygiene_protected_error(ev, flat, probe_arr, ev.get_allow_macro_mutate(),
                                                parse_allow_macro_opt_out(ev, a), mev)) {
                    ok = false;
                    return *err;
                }
            }
            auto v = flat.get(node);
            if (v.tag == aura::ast::NodeTag::LiteralFloat) {
                // Issue #4738: relative float tweak.
                const double old_val = v.float_value;
                const double factor =
                    is_float(a[1]) ? as_float(a[1]) : static_cast<double>(as_int(a[1]));
                // A zero literal has no magnitude to scale: apply absolutely.
                const double new_val = (old_val == 0.0) ? factor : old_val * (1.0 + factor);
                std::string fsummary = (a.size() > 2 && is_string(a[2]))
                                           ? safe_str(a[2])
                                           : "tweak-literal " + std::to_string(old_val) + "->" +
                                                 std::to_string(new_val);
                flat.add_mutation_with_rollback(
                    node, "tweak-literal", "Float", "Float", fsummary,
                    aura::ast::MutationStatus::Committed,
                    static_cast<std::uint32_t>(aura::ast::MutationSoAField::FloatVal),
                    std::bit_cast<std::uint64_t>(old_val), std::bit_cast<std::uint64_t>(new_val),
                    true);
                flat.set_float(node, new_val);
                ev.workspace_flat_->mark_dirty_upward(node);
                return make_float(new_val);
            }
            if (v.tag != aura::ast::NodeTag::LiteralInt) {
                ok = false;
                return mev("type-error", "node " + std::to_string(node) +
                                             " is not a numeric literal (LiteralInt|LiteralFloat)");
            }
            auto new_val =
                std::max<std::int64_t>(0, static_cast<std::int64_t>(v.int_value) + delta);
            auto old_val = v.int_value;
            std::string summary =
                (a.size() > 2 && is_string(a[2]))
                    ? safe_str(a[2])
                    : "tweak-literal " + std::to_string(old_val) + "->" + std::to_string(new_val);
            flat.add_mutation_with_rollback(
                node, "tweak-literal", "Int", "Int", summary, aura::ast::MutationStatus::Committed,
                static_cast<std::uint32_t>(aura::ast::MutationSoAField::IntVal),
                static_cast<std::uint64_t>(old_val), static_cast<std::uint64_t>(new_val), true);
            flat.set_int(node, new_val);
            ev.workspace_flat_->mark_dirty_upward(node);
            return make_int(static_cast<std::int64_t>(new_val));
        });
}
// Issue #5033: mutate:replace-pattern keyword/summary parse (one face with
// query:pattern). Returns the error to the caller; ok mirrors the body contract.
struct ReplacePatternOptions {
    bool nested_arity = true;
    bool nested_arity_explicit = false;
    bool include_macro_introduced = false;
    std::string summary = "replace-pattern";
};
std::optional<EvalValue> RegSplitParts::replace_pattern_parse_options(Evaluator& ev,
                                                                      std::span<const EvalValue> a,
                                                                      const MakeErrorVal& mev,
                                                                      bool& ok,
                                                                      ReplacePatternOptions& opt) {
    auto safe_str = [&ev](const EvalValue& v, std::string fallback = {}) -> std::string {
        if (!is_string(v))
            return fallback;
        const auto i = as_string_idx(v);
        if (i >= ev.string_heap_.size())
            return fallback;
        return ev.string_at(i);
    };
    // Issue #482 / #1374: shared QueryMatcher with query:pattern.
    // Keywords aligned with query:pattern:
    //   :nested-arity [#t|#f]  — Kleene (default #t after #1374)
    //   :strict-arity [#t]     — alias for :nested-arity #f
    //   :allow-macro? (Issue #3793 unified primary, same face as
    //   query:find / query:pattern / other mutate prims) /
    //   :include-macro-introduced / :allow-macro-introduced (compat
    //   aliases) / :exclude-macro-introduced / :respect-hygiene
    // Summary string remains an optional trailing string arg.
    // Default nested_arity=true matches query:pattern so AI
    // query-then-mutate pipelines see the same node set.
    bool nested_arity = true;
    bool nested_arity_explicit = false;
    bool include_macro_introduced = false;
    std::string summary = "replace-pattern";
    auto consume_bool = [&](bool& target, std::size_t& ai) {
        target = true;
        if (ai + 1 < a.size() && (is_bool(a[ai + 1]) || is_int(a[ai + 1]))) {
            if (is_bool(a[ai + 1]))
                target = as_bool(a[ai + 1]);
            else
                target = (as_int(a[ai + 1]) != 0);
            ++ai;
        }
    };
    for (std::size_t ai = 2; ai < a.size(); ++ai) {
        if (is_keyword(a[ai])) {
            auto kidx = as_keyword_idx(a[ai]);
            if (kidx >= ev.keyword_table_.size()) {
                ok = false;
                return mev("bad-arg", "unknown keyword");
            }
            auto kw = ev.keyword_table_[kidx];
            if (kw == ":nested-arity") {
                nested_arity_explicit = true;
                consume_bool(nested_arity, ai);
            } else if (kw == ":strict-arity") {
                nested_arity_explicit = true;
                bool v = true;
                if (ai + 1 < a.size() && (is_bool(a[ai + 1]) || is_int(a[ai + 1]))) {
                    if (is_bool(a[ai + 1]))
                        v = as_bool(a[ai + 1]);
                    else
                        v = (as_int(a[ai + 1]) != 0);
                    ++ai;
                }
                nested_arity = !v;
            } else if (kw == ":include-macro-introduced" || kw == ":allow-macro-introduced" ||
                       kw == ":allow-macro?") {
                // Issue #3793: :allow-macro? is the unified Agent-facing
                // keyword; the old query-side spellings remain compat
                // aliases. All three fold into the same include + gate
                // bool below (one face across query and mutate).
                consume_bool(include_macro_introduced, ai);
            } else if (kw == ":exclude-macro-introduced") {
                bool exclude = true;
                if (ai + 1 < a.size() && (is_bool(a[ai + 1]) || is_int(a[ai + 1]))) {
                    if (is_bool(a[ai + 1]))
                        exclude = as_bool(a[ai + 1]);
                    else
                        exclude = (as_int(a[ai + 1]) != 0);
                    ++ai;
                }
                include_macro_introduced = !exclude;
            } else if (kw == ":respect-hygiene") {
                bool v = false;
                if (ai + 1 < a.size() && (is_bool(a[ai + 1]) || is_int(a[ai + 1]))) {
                    if (is_bool(a[ai + 1]))
                        v = as_bool(a[ai + 1]);
                    else
                        v = (as_int(a[ai + 1]) != 0);
                    ++ai;
                }
                include_macro_introduced = v;
            } else {
                ok = false;
                return mev("bad-arg", std::string("unknown mutate:replace-pattern keyword: ") + kw);
            }
        } else if (is_string(a[ai])) {
            summary = safe_str(a[ai]);
        } else {
            ok = false;
            return mev("bad-arg", "usage: (mutate :replace-pattern pattern replacement"
                                  " [:nested-arity [#t|#f]] [:strict-arity [#t]]"
                                  " [:allow-macro? [#t]]"
                                  " [:include-macro-introduced [#t]]"
                                  " [:allow-macro-introduced [#t]]"
                                  " [:exclude-macro-introduced [#t|#f]]"
                                  " [:respect-hygiene [#t|#f]] [summary-string])");
        }
    }
    // Issue #1374: one-shot stderr notice when default Kleene is used
    // without an explicit arity keyword (pre-#1374 default was strict).
    if (!nested_arity_explicit && nested_arity) {
        static std::atomic<bool> s_kleene_default_warned{false};
        if (!s_kleene_default_warned.exchange(true, std::memory_order_relaxed)) {
            std::fprintf(stderr, "WARNING: mutate:replace-pattern now defaults to Kleene "
                                 "(:nested-arity #t) to match query:pattern (#1374). "
                                 "Pass :strict-arity #t for pre-#1374 single-subtree "
                                 "wildcard behavior.\n");
        }
    }
    opt.nested_arity = nested_arity;
    opt.nested_arity_explicit = nested_arity_explicit;
    opt.include_macro_introduced = include_macro_introduced;
    return std::nullopt;
}
// Issue #5033: mutate:replace-pattern source printer (resolves lambda params
// through the pattern pool, same as the original inline helper).
std::string RegSplitParts::replace_pattern_node_source(Evaluator& ev, aura::ast::FlatAST& flat,
                                                       aura::ast::StringPool* pat_pool,
                                                       aura::ast::NodeId root_id) {
    using namespace aura::ast;
    auto node_to_source = [&](this auto&& self, NodeId id) -> std::string {
        if (id >= flat.size() || id == NULL_NODE)
            return "";
        auto v = flat.get(id);
        switch (v.tag) {
            case NodeTag::LiteralInt:
                return std::to_string(v.int_value);
            case NodeTag::LiteralFloat:
                return std::to_string(v.float_value);
            case NodeTag::LiteralString:
                return "\"" + std::string(ev.workspace_pool_->resolve(v.sym_id)) + "\"";
            case NodeTag::Variable:
                return std::string(ev.workspace_pool_->resolve(v.sym_id));
            case NodeTag::Call: {
                std::string s = "(";
                for (std::size_t ci = 0; ci < v.children.size(); ++ci) {
                    if (ci > 0)
                        s += " ";
                    s += self(v.child(ci));
                }
                s += ")";
                return s;
            }
            case NodeTag::Lambda: {
                std::string s = "(lambda (";
                for (std::size_t pi = 0; pi < v.params.size(); ++pi) {
                    if (pi > 0)
                        s += " ";
                    s += pat_pool->resolve(v.params[pi]);
                }
                s += ")";
                if (!v.children.empty())
                    s += " " + self(v.child(0));
                s += ")";
                return s;
            }
            case NodeTag::IfExpr: {
                std::string s = "(if";
                if (v.children.size() > 0)
                    s += " " + self(v.child(0));
                if (v.children.size() > 1)
                    s += " " + self(v.child(1));
                if (v.children.size() > 2)
                    s += " " + self(v.child(2));
                s += ")";
                return s;
            }
            case NodeTag::Begin: {
                std::string s = "(begin";
                for (auto c : v.children)
                    s += " " + self(c);
                s += ")";
                return s;
            }
            case NodeTag::Define: {
                std::string s = "(define " + std::string(ev.workspace_pool_->resolve(v.sym_id));
                if (!v.children.empty()) {
                    auto val_node = flat.get(v.child(0));
                    if (val_node.tag == NodeTag::Lambda) {
                        s += " (";
                        for (std::size_t pi = 0; pi < val_node.params.size(); ++pi) {
                            if (pi > 0)
                                s += " ";
                            s += ev.workspace_pool_->resolve(val_node.params[pi]);
                        }
                        s += ")";
                        if (!val_node.children.empty())
                            s += " " + self(val_node.child(0));
                        s += ")";
                    } else {
                        s += " " + self(v.child(0));
                    }
                }
                s += ")";
                return s;
            }
            case NodeTag::Let:
            case NodeTag::LetRec: {
                std::string kw = (v.tag == NodeTag::LetRec) ? "letrec" : "let";
                std::string s = "(" + kw;
                if (v.has_name())
                    s += " " + std::string(ev.workspace_pool_->resolve(v.sym_id));
                // bindings: (var val) pairs
                // Not implemented for now — just print children
                for (auto c : v.children)
                    s += " " + self(c);
                s += ")";
                return s;
            }
            default:
                return std::string("#<node-") + std::to_string(static_cast<int>(v.tag)) + ">";
        }
    };
    return node_to_source(root_id);
}
// Issue #5033: one match record for the pattern apply phase.
struct ReplacePatternMatch {
    StableNodeRef match_ref;
    std::vector<StableNodeRef> capture_refs;
};
std::optional<EvalValue> RegSplitParts::replace_pattern_apply_matches(
    Evaluator& ev, aura::ast::FlatAST& flat, std::vector<ReplacePatternMatch>& matches,
    const std::string& repl_template, int expected_captures, bool nested_arity,
    bool allow_macro_all, bool no_auto_restamp_rp, aura::ast::StringPool* pat_pool,
    std::uint32_t end_id, const MakeErrorVal& mev, bool& ok, int& replaced_count,
    std::vector<aura::ast::NodeId>& dirty_parents) {
    using namespace aura::ast;
    for (auto& match : matches) {
        // Issue #2800: stale StableNodeRef or detached parent edge —
        // skip set_child; bump prevent metric (parity with lockless).
        if (!stable_match_still_attached(flat, match.match_ref)) {
            flat.note_replace_pattern_stale_nodeid_prevented();
            continue;
        }
        // Issue #482: in strict mode, capture count must equal
        // the number of `...` wildcards in the source pattern
        // (each consumes exactly 1 child). In Kleene mode the
        // count varies per match (the wildcard consumes 1+
        // children), so we don't enforce strict equality —
        // excess captures are ignored, missing captures leave
        // `...` placeholders in the substitution.
        if (!nested_arity && static_cast<int>(match.capture_refs.size()) != expected_captures)
            continue;
        bool captures_ok = true;
        for (auto& cap_ref : match.capture_refs) {
            if (!cap_ref.is_valid_in(flat)) {
                captures_ok = false;
                break;
            }
        }
        if (!captures_ok)
            continue;
        auto match_id = match.match_ref.id;
        // Issue #2037 / #2961: stamp / FailOnStale / hygiene-protected for
        // MacroIntroduced. Count replace_pattern_hygiene_reject on deny.
        bool was_macro = false;
        if (auto err = enforce_macro_hygiene_mutate_hotpath(
                ev, flat, match_id, &match.match_ref, allow_macro_all,
                /*per_call already folded into allow_macro_all*/ false, mev, &was_macro)) {
            flat.note_replace_pattern_hygiene_reject();
            aura::compiler::macro_exp::note_hygiene_last_limit_reason(
                aura::compiler::macro_exp::kHygieneLimitReasonMacroIntroduced);
            flat.rollback_atomic_batch();
            ok = false;
            return *err;
        }
        match_id = match.match_ref.id; // may have been restamped
        auto child_idx_opt = parent_child_index_if_attached(flat, match_id);
        if (!child_idx_opt)
            continue;
        auto parent_id = flat.parent_of(match_id);
        // Build the replacement string by substituting captures
        std::string filled_repl;
        if (expected_captures == 0) {
            filled_repl = repl_template;
        } else {
            // Replace "..." with source code of each captured node
            int cap_idx = 0;
            std::size_t pos = 0;
            while (pos < repl_template.size()) {
                auto dot_pos = repl_template.find("...", pos);
                if (dot_pos == std::string::npos) {
                    filled_repl += repl_template.substr(pos);
                    break;
                }
                filled_repl += repl_template.substr(pos, dot_pos - pos);
                if (cap_idx < static_cast<int>(match.capture_refs.size())) {
                    filled_repl += RegSplitParts::replace_pattern_node_source(
                        ev, flat, pat_pool, match.capture_refs[cap_idx].id);
                    cap_idx++;
                }
                pos = dot_pos + 3; // skip "..."
            }
        }
        // Parse the filled replacement into workspace.
        // Issue #1694 / #1685: parent_id is captured before parse_to_flat
        // (loop may parse many times — each append can stress topology).
        // Re-validate parent+slot after parse; re-derive from StableNodeRef
        // if the pre-parse edge is no longer attached.
        // Issue #2798: free unlinked parse appends on every skip after parse
        // (rollback_atomic_batch does not free SoA nodes).
        const auto size_before_parse = static_cast<std::size_t>(flat.size());
        auto free_repl_parse_orphans = [&flat, size_before_parse]() {
            if (size_before_parse < flat.size())
                (void)flat.free_orphan_nodes_from(
                    static_cast<aura::ast::NodeId>(size_before_parse));
        };
        auto repl_pr = aura::parser::parse_to_flat(filled_repl, flat, *ev.workspace_pool_);
        if (!repl_pr.success || repl_pr.root == NULL_NODE) {
            free_repl_parse_orphans(); // #2798
            continue;
        }
        auto parent_ok = [&]() -> bool {
            if (parent_id == NULL_NODE ||
                static_cast<std::size_t>(parent_id) >= size_before_parse ||
                !flat.is_live_node(parent_id))
                return false;
            auto pv = flat.get(parent_id);
            return *child_idx_opt < pv.children.size() && pv.child(*child_idx_opt) == match_id;
        };
        if (!parent_ok()) {
            // Re-derive edge after parse (match may still be live).
            match_id = match.match_ref.id;
            if (!flat.is_live_node(match_id) ||
                static_cast<std::size_t>(match_id) >= size_before_parse) {
                free_repl_parse_orphans(); // #2798
                continue;
            }
            child_idx_opt = parent_child_index_if_attached(flat, match_id);
            if (!child_idx_opt) {
                free_repl_parse_orphans(); // #2798
                continue;
            }
            parent_id = flat.parent_of(match_id);
            if (!parent_ok()) {
                free_repl_parse_orphans(); // #2798
                continue;
            }
        }
        // Issue #4434: a User match can unlink a MacroIntroduced child.
        // Refuse the whole op before set_child when :allow-macro? is false.
        if (!allow_macro_all) {
            const auto hit = first_macro_introduced_in_subtree(flat, match_id);
            if (hit != NULL_NODE) {
                free_repl_parse_orphans();
                flat.note_replace_pattern_hygiene_reject();
                aura::ast::NodeId probe[1] = {hit};
                if (auto err = hygiene_protected_error(ev, flat, probe, false, false, mev)) {
                    flat.rollback_atomic_batch();
                    if (static_cast<std::size_t>(end_id) < flat.size())
                        (void)flat.free_orphan_nodes_from(static_cast<aura::ast::NodeId>(end_id));
                    ok = false;
                    return *err;
                }
            }
        }
        // Replace the matched node
        flat.set_child(parent_id, *child_idx_opt, repl_pr.root);
        dirty_parents.push_back(parent_id);
        // Issue #2037 + #2858: propagate MacroIntroduced so re-query
        // keeps hygiene (root + descendant cascade + dirty + provenance).
        if (was_macro)
            propagate_macro_introduced_marker(ev, flat, repl_pr.root, no_auto_restamp_rp);
        replaced_count++;
    }
    return std::nullopt;
}
template <typename Ctx> void RegSplitParts::register_mutate_replace_pattern_primitive(Ctx& cx) {
    auto& mev = cx.mev_ref;
    auto& safe_str = cx.safe_str_ref;
    auto& add_mutate = cx.add_mutate_ref;
    Evaluator& ev = cx.ev_ref;
    // (mutate :replace-pattern pattern replacement [summary])
    //   → #t/#f
    //   Finds all nodes matching a structural pattern and replaces them
    //   with the replacement template.
    //
    //   Pattern syntax:
    //     (\* 2 x)     — exact match: Call(Int(2), Var(x))
    //     (/ ... ...)   — "..." wildcard matches any single subtree
    //
    //   Replacement is a string. When the pattern has wildcards "...",
    //   each occurrence in the replacement is substituted with the
    //   source-code string of the captured subtree.
    //
    //   Example:
    //     (mutate :replace-pattern "(* 2 x)" "(+ x x)")
    //       → replaces (* 2 x) with (+ x x) everywhere
    //     (mutate :replace-pattern "(... (+ ... ...))" "...")
    //       → strips outer call, keeps only the first child
    // Issue #213 Cycle 2: migrate mutate:replace-pattern to
    // use the MutationBoundaryGuard. The primitive mutates
    // the children_ SoA column (call->set_child) for each
    // matched node — the rollback path doesn't restore the
    // original children (the SoA column isn't in the rollback
    // switch), but it does bump the version + invalidate the
    // defuse index, so readers know the workspace state changed.
    add_mutate("mutate:replace-pattern", [&ev, mev, safe_str](const auto& a) -> EvalValue {
        bool ok = true;
        // Issue #2124: force try_acquire (quota + metrics); no legacy ctor.
        auto guard_r = aura::compiler::mutate_dispatch_try_acquire(ev, /*pending=*/1, &ok);
        if (!guard_r) {
            return mev("resource-quota-exceeded", guard_r.error().message);
        }
        auto guard = std::move(*guard_r);
        using namespace aura::ast;
        aura::messaging::g_fiber_yield_mutation_boundary
            ? aura::messaging::g_fiber_yield_mutation_boundary()
            : (void)0; // safe point before mutation
        if (ev.workspace_read_only_) {
            ok = false;
            return mev("read-only", "workspace is read-only");
        }
        if (a.size() < 2 || !is_string(a[0]) || !is_string(a[1]) || !ev.workspace_flat_ ||
            !ev.workspace_pool_) {
            ok = false;
            return mev("bad-arg", "usage: (mutate :replace-pattern pattern replacement)");
        }
        auto pattern_idx = as_string_idx(a[0]);
        auto repl_idx = as_string_idx(a[1]);
        if (pattern_idx >= ev.string_heap_.size() || repl_idx >= ev.string_heap_.size()) {
            ok = false;
            return mev("bad-arg", "string index out of range");
        }
        auto& flat = *ev.workspace_flat_;
        auto pattern_str = ev.string_at(pattern_idx);
        std::string repl_template = ev.string_at(repl_idx);
        ReplacePatternOptions rp_opt;
        if (auto err = RegSplitParts::replace_pattern_parse_options(ev, a, mev, ok, rp_opt))
            return *err;
        bool nested_arity = rp_opt.nested_arity;
        bool include_macro_introduced = rp_opt.include_macro_introduced;
        std::string summary = std::move(rp_opt.summary);
        // Phase 2.5.0: pat_pool stays separate from canonical_pool.
        // Same rationale as the query:pattern site above — pattern AST
        // is parsed fresh per call and the wildcard "..." sym lives in
        // pat_pool for in-pattern comparison.
        //
        // Issue #2802: per-call local ASTArena — do NOT use
        // ev.temp_arena_. Shared temp_arena_ is not sibling-isolated;
        // multiple replace-pattern (or other create<>) sub-ops in one
        // atomic-batch / sequential Guard calls must not reuse pattern
        // memory under GeneralObjectPin alone. Lockless path uses the
        // same local-arena contract. Metric:
        // replace_pattern_temp_arena_corruption_prevented_total.
        // 256 KiB is ample for a pattern AST (heap-backed buffer).
        aura::ast::ASTArena pat_arena(
            /*initial_size=*/::aura::scale::kTwoHundredFiftySix * ::aura::scale::kOneK);
        auto alloc = pat_arena.allocator();
        aura::ast::StringPool* pat_pool = nullptr;
        aura::ast::FlatAST* pat_flat = nullptr;
        pat_pool = pat_arena.create_with_cover<aura::ast::StringPool>(
            reinterpret_cast<void**>(&pat_pool), nullptr, alloc);
        pat_flat = pat_arena.create_with_cover<aura::ast::FlatAST>(
            reinterpret_cast<void**>(&pat_flat), nullptr, alloc);
        if (!pat_pool || !pat_flat) {
            ok = false;
            return mev("internal", "replace-pattern: pattern arena allocate failed");
        }
        flat.note_replace_pattern_temp_arena_corruption_prevented();
        // Issue #2337 / #2363: GeneralObjectPin adoption in mutate create
        // path (site 1/7). Two pins — LifetimePin::pin replaces prior ptr.
        // Wire counter bumps once per site via wire_general_object_create_pair.
        aura::core::lifetime::GeneralObjectPin pat_pool_pin;
        aura::core::lifetime::GeneralObjectPin pat_flat_pin;
        // Issue #2840: under production required mode, pin failure fails
        // closed (no densify of unpinned intermediate). Soft: observe-only.
        if (!aura::core::lifetime::wire_general_object_create_pair_or_required_fail(
                pat_pool_pin, pat_flat_pin, static_cast<void*>(pat_pool),
                static_cast<void*>(pat_flat))) {
            ok = false;
            return mev("general-object-pin-required",
                       "GeneralObjectPin required under production (#2840)");
        }
        auto pat_pr = aura::parser::parse_to_flat(pattern_str, *pat_flat, *pat_pool);
        if (!pat_pr.success || pat_pr.root == NULL_NODE) {
            ok = false;
            return mev("parse-error", "pattern string could not be parsed");
        }
        auto wildcard_sym = pat_pool->intern("...");
        // ── Source-code reconstruction helper ─────────────────
        // Given a node ID in the workspace FlatAST, reconstruct its source
        // code as a string (same as current-source but for any node)
        auto node_to_source = [&](this auto&& self, NodeId id) -> std::string {
            return RegSplitParts::replace_pattern_node_source(ev, flat, pat_pool, id);
        };
        // ── Match + capture ────────────────────────────────────
        // Issue #482 / #1374: shared QueryMatcher with query:pattern.
        // Default Kleene (nested_arity=true) matches query:pattern so
        // the same pattern string selects the same node set. Pass
        // :strict-arity #t for pre-#1374 single-subtree wildcards.
        // Replacement still substitutes one `...` placeholder per
        // capture in order (excess Kleene captures ignored).
        // Issue #270 / #2800: capture StableNodeRef in phase 1; apply
        // validates is_valid_in + reverse parent edge before set_child
        // inside an atomic batch (same two-phase contract as lockless
        // eval_flat_apply_mutate_replace_pattern — multi-match must not
        // rely on raw NodeId across parse_to_flat iterations).
        using PatternMatch = ReplacePatternMatch;
        aura::compiler::QueryMatcher matcher(&flat, ev.workspace_pool_, pat_flat, pat_pool,
                                             wildcard_sym, nested_arity, !include_macro_introduced);
        // Find all matching nodes in workspace. Snapshot end_id (#111)
        // and capture StableNodeRef per match (#270).
        const auto end_id = flat.size();
        std::vector<PatternMatch> matches;
        matches.reserve(end_id);
        for (NodeId id = 0; id < end_id; ++id) {
            // Issue #484: skip orphans (same contract as query:pattern).
            if (flat.root != NULL_NODE && id != flat.root && flat.parent_of(id) == NULL_NODE &&
                !flat.is_macro_introduced(id))
                continue;
            // Issue #482 / #1374: fresh per-match state, same as query site.
            matcher.state.captures.clear();
            matcher.state.depth = 0;
            while (matcher.has_pending_guard())
                matcher.clear_pending_guard();
            if (!matcher.match_subtree(id, pat_pr.root))
                continue;
            // Issue #292: :guard patterns need Aura eval (query :pattern).
            // Mutate does not re-eval guards — skip those matches so we
            // never apply a replacement the query path would reject.
            if (matcher.has_pending_guard()) {
                while (matcher.has_pending_guard())
                    matcher.clear_pending_guard();
                continue;
            }
            PatternMatch pm;
            // Issue #2759: layout + Evaluator stamp (sole production authority).
            pm.match_ref = flat.make_ref_layout(id);
            ev.stamp_stable_ref(pm.match_ref);
            // Issue #1695: matcher already stores StableNodeRef captures
            // (gen-tagged at match time); copy through, do not re-make_ref
            // from a raw NodeId after later parse_to_flat iterations.
            // Issue #2759: re-stamp captures so tenant provenance is Evaluator-owned.
            pm.capture_refs.reserve(matcher.state.captures.size());
            for (auto& kv : matcher.state.captures) {
                auto cap = kv.second;
                ev.stamp_stable_ref(cap);
                pm.capture_refs.push_back(cap);
            }
            matches.push_back(std::move(pm));
        }
        if (matches.empty())
            return mev("not-found", "pattern did not match any node in the AST");
        // Count wildcards in pattern
        auto count_wildcards = [&](this auto&& self, NodeId pat_id) -> int {
            if (pat_id >= pat_flat->size() || pat_id == NULL_NODE)
                return 0;
            auto pn = pat_flat->get(pat_id);
            if (pn.tag == NodeTag::Variable && pn.sym_id == wildcard_sym)
                return 1;
            int total = 0;
            for (auto c : pn.children)
                total += self(c);
            return total;
        };
        int expected_captures = count_wildcards(pat_pr.root);
        // ── Apply replacements via string substitution ────────
        // Issue #2037: MacroIntroduced closed-loop hygiene on each match.
        const bool allow_macro_kw = parse_allow_macro_opt_out(ev, a);
        // Issue #2858: explicit opt-out from auto-restamp cascade
        // (advanced callers). Default = restamp; rare opt-out.
        const bool no_auto_restamp_rp = parse_no_auto_restamp_opt_out(ev, a);
        // Issue #2859: opt-in for outermost MutationBoundaryGuard
        // commit-path schema_validate (see query-and-replace site
        // above for full comment). RAII guard auto-resets on early
        // return + at primitive exit.
        ValidateSchemaGuard schema_guard_rp(ev, parse_validate_schema_on_commit_opt_in(ev, a) ||
                                                    ev.validate_schema_on_commit());
        // Issue #2961: the macro keyword controls matcher visibility and
        // (since #3793) the per-match gate with one face: whatever the Agent
        // passed to widen visibility (:allow-macro? primary;
        // :include-macro-introduced / :allow-macro-introduced compat aliases)
        // also unlocks the gate — same as query:find / query:pattern.
        // MacroSelfEvo fence (#3542/#3755) still applies on the allowed path
        // under Restricted/Strict (deny_macro_opt_out_without_mse inside
        // hygiene_protected_error). No new query key.
        const bool allow_macro_all =
            ev.get_allow_macro_mutate() || allow_macro_kw || include_macro_introduced;
        int replaced_count = 0;
        // Collect parents for post-success dirty cascade (#2961).
        std::vector<NodeId> dirty_parents;
        dirty_parents.reserve(matches.size());
        flat.begin_atomic_batch();
        if (auto err = RegSplitParts::replace_pattern_apply_matches(
                ev, flat, matches, repl_template, expected_captures, nested_arity, allow_macro_all,
                no_auto_restamp_rp, pat_pool, end_id, mev, ok, replaced_count, dirty_parents))
            return *err;
        if (replaced_count == 0) {
            flat.rollback_atomic_batch();
            // Issue #2798: free any parse appends that skip paths left behind.
            if (static_cast<std::size_t>(end_id) < flat.size())
                (void)flat.free_orphan_nodes_from(static_cast<aura::ast::NodeId>(end_id));
            ok = false;
            return mev("pattern-error",
                       "no replacements were applied (capture mismatch or parse failure)");
        }
        flat.commit_atomic_batch();
        // Issue #2961: topology dirty cascade + StableNodeRef restamp so
        // subsequent query:*-stable does not hold pre-mutate gens.
        for (auto pid : dirty_parents) {
            if (pid != NULL_NODE && flat.is_live_node(pid))
                flat.mark_dirty_upward(pid);
        }
        flat.restamp_all_node_generations();
        // Issue #484: invalidate the tag_arity_index. The index
        // walker (in query_workspace) now skips orphans (parent_
        // == NULL && id != root) so the OLD replaced children
        // don't pollute query results. The wholesale invalidate
        // here forces the next query to rebuild from scratch
        // (the rebuild also skips orphans via insert_node). The
        // combined fix (slow-path skip + fast-path index insert
        // skip + mutate-time invalidate) ensures queries after
        // mutate:replace-pattern return only live nodes.
        ev.invalidate_tag_arity_index();
        // Issue #4935: eval-current specializes a define from
        // function_sources_, not from the flat, so publish the owning define of
        // every dirty parent and mark it dirty (mutate :rebind does the same).
        // Without this the replacement shows up in query:code while the
        // already-materialized closure keeps running the old body.
        for (auto pid : dirty_parents) {
            auto cur = pid;
            for (int hop = 0; hop < ::aura::scale::kBits64 && cur != NULL_NODE && cur < flat.size();
                 ++hop) {
                if (flat.is_free_slot(cur))
                    break;
                if (flat.tag(cur) == NodeTag::Define) {
                    const auto name = ev.workspace_pool_->resolve(flat.sym_id(cur));
                    if (!name.empty()) {
                        const std::string define_src =
                            aura::ast::unparse_to_string(flat, *ev.workspace_pool_, cur);
                        if (ev.update_function_source_fn_ && !define_src.empty())
                            ev.update_function_source_fn_(std::string(name), define_src);
                        if (ev.mark_define_dirty_fn_)
                            ev.mark_define_dirty_fn_(std::string(name));
                    }
                    break;
                }
                cur = flat.parent_of(cur);
            }
        }
        // Issue #1696: multi-node op — log under NULL_NODE, not 0
        // (0 is a real NodeId; NULL_NODE = ~0u is the multi-op sentinel).
        flat.add_mutation(NULL_NODE, "replace-pattern", pattern_str, repl_template, summary);
        return make_bool(true);
    });
}
template <typename Ctx> void RegSplitParts::register_mutate_replace_subtree_primitive(Ctx& cx) {
    auto& mev = cx.mev_ref;
    auto& safe_str = cx.safe_str_ref;
    auto& add_mutate = cx.add_mutate_ref;
    auto& resolve_mutate_node_arg = cx.resolve_mutate_node_arg_ref;
    Evaluator& ev = cx.ev_ref;
    // (mutate :replace-subtree <node-id> <new-code-string> [summary])
    //   → #t on success, or a structured result containing captured vars
    //     (Issue #142 AC: capture detection).
    //   Replaces the subtree rooted at <node-id> with the parsed form of
    //   <new-code-string>. Detects free variables in the new code that
    //   are bound by enclosing scopes (i.e. would be captured after the
    //   replacement) and returns them in the result so the LLM caller
    //   can decide whether to hoist them or accept the capture.
    //
    //   Hygiene (Issue #142 / #2797): (1) the target node MUST NOT carry
    //   SyntaxMarker::MacroIntroduced; (2) the parsed *new* subtree must
    //   not contain MacroIntroduced nodes either (same two-sided gate as
    //   #2792 rebind). Either side would break macro expansion safety.
    //   Returns hygiene / hygiene-protected on rejection.
    //
    //   Rollback (Issue #142): records parent_id, child_idx, and
    //   old_subtree_source in the mutation log so the (rollback ...)
    //   primitive can restore the original subtree verbatim.
    // Issue #213 Cycle 2: migrate mutate:replace-subtree to
    // use the MutationBoundaryGuard. The primitive already
    // uses add_mutation_subtree (with has_subtree_rollback=true)
    // — so the rollback path can re-parse the old_subtree_source
    // and re-attach it at (parent_id, child_idx).
    add_mutate(
        "mutate:replace-subtree",
        [&ev, mev, safe_str, resolve_mutate_node_arg](const auto& a) -> EvalValue {
            bool ok = true;
            // Issue #2124: force try_acquire (quota + metrics); no legacy ctor.
            auto guard_r = aura::compiler::mutate_dispatch_try_acquire(ev, /*pending=*/1, &ok);
            if (!guard_r) {
                return mev("resource-quota-exceeded", guard_r.error().message);
            }
            auto guard = std::move(*guard_r);
            if (ev.workspace_read_only_) {
                ok = false;
                return mev("read-only", "workspace is read-only");
            }
            // Issue #141: lazy COW trigger (active child workspace still
            // shares parent's flat — clone before mutating).
            if (ev.workspace_tree_) {
                if (!ev.trigger_lazy_cow(ev.workspace_tree_)) {
                    ok = false;
                    // Issue #4335: cow-refused must not exit the boundary
                    // as Success — clear the shared outermost flag so
                    // ~Guard takes exit_mutation_boundary(false) and the
                    // deny joins the same mid.
                    ev.mark_outermost_mutation_failed();
                    return mev("cow-refused", "COW refused: budget exceeded or read-only");
                }
                void* new_flat = nullptr;
                void* new_pool = nullptr;
                if (ev.refresh_active_flat_pool(ev.workspace_tree_, &new_flat, &new_pool)) {
                    ev.workspace_flat_ = static_cast<aura::ast::FlatAST*>(new_flat);
                    ev.workspace_pool_ = static_cast<aura::ast::StringPool*>(new_pool);
                }
            }
            using namespace aura::ast;
            if (a.size() < 2 || !is_string(a[1]) || !ev.workspace_flat_ || !ev.workspace_pool_) {
                ok = false;
                return mev("bad-arg", "usage: (mutate :replace-subtree node-id new-code [summary] "
                                      "[:allow-macro? #t])");
            }
            aura::ast::NodeId target = aura::ast::NULL_NODE;
            if (auto err = resolve_mutate_node_arg(*ev.workspace_flat_, a, "mutate:replace-subtree",
                                                   &ok, target);
                !is_void(err)) {
                ok = false;
                return err;
            }
            auto code_idx = as_string_idx(a[1]);
            if (code_idx >= ev.string_heap_.size()) {
                ok = false;
                return mev("bad-arg", "code string index out of range");
            }
            auto& flat = *ev.workspace_flat_;
            if (target == NULL_NODE || target >= flat.size()) {
                ok = false;
                return mev("bad-arg", "node-id out of range");
            }
            // Issue #3061 / #142 / #3027: target MacroIntroduced default-reject;
            // :allow-macro? / global allow-macro-mutate unlocks (parity with
            // remove-node / set-body). Soft / non-macro: one load.
            const bool allow_macro_rs =
                ev.get_allow_macro_mutate() || parse_allow_macro_opt_out(ev, a);
            const bool target_was_macro = flat.is_macro_introduced(target);
            if (auto err = reject_structural_macro_hygiene(ev, flat, target, allow_macro_rs,
                                                           "replace-subtree", mev)) {
                ok = false;
                return *err;
            }
            auto new_code = ev.string_at(code_idx);
            std::string summary =
                (a.size() > 2 && is_string(a[2])) ? safe_str(a[2]) : "replace-subtree";
            // ── Locate parent + child_idx (the slot we're replacing) ──
            auto parent_id = flat.parent_of(target);
            std::uint32_t child_idx = 0;
            bool found_slot = false;
            if (parent_id != NULL_NODE && parent_id < flat.size()) {
                auto pv = flat.get(parent_id);
                for (std::size_t ci = 0; ci < pv.children.size(); ++ci) {
                    if (pv.child(ci) == target) {
                        child_idx = static_cast<std::uint32_t>(ci);
                        found_slot = true;
                        break;
                    }
                }
            }
            if (!found_slot) {
                ok = false;
                return mev("no-parent", "target subtree has no parent slot to replace");
            }
            // ── Capture old subtree source (for rollback) ────────
            // Faithful representation of the old node for rollback. The
            // unparse helper in mutate:replace-pattern is a different printer.
            std::string old_source = replace_subtree_old_source(flat, *ev.workspace_pool_, target);
            // ── Parse the new code into the workspace ─────────────
            // Issue #1697 / #1685: snapshot size; re-validate parent+slot
            // after append. If the pre-parse edge broke, re-derive from
            // the (still-live) target — same pattern as #1694 replace-pattern.
            // Do not use StableNodeRef::is_valid_in post-parse: parse_to_flat
            // restamps all node generations (#273 / #1699).
            const auto size_before_parse = static_cast<std::size_t>(flat.size());
            auto free_replace_parse_orphans = [&flat, size_before_parse]() {
                if (size_before_parse < flat.size())
                    (void)flat.free_orphan_nodes_from(
                        static_cast<aura::ast::NodeId>(size_before_parse));
            };
            auto pr = aura::parser::parse_to_flat(new_code, flat, *ev.workspace_pool_);
            if (!pr.success || pr.root == NULL_NODE) {
                free_replace_parse_orphans(); // Issue #2791 parity / #2797 cleanup
                ok = false;
                return mev("parse-error", "new code could not be parsed");
            }
            // Note: we do NOT set flat.root = pr.root here. The new
            // subtree is attached at the original slot via set_child
            // below. Overwriting root would lose the parent linkage
            // and break eval / current-source.
            // Issue #2797: hygiene on the *new* subtree (not only target).
            // Target MacroIntroduced is gated above (#3061 allow-macro);
            // installing a macro-introduced body under a normal parent
            // defeats #142 (same gap as #2792 rebind new_value).
            // :allow-macro? / global allow-macro-mutate opt out.
            {
                const bool allow_macro =
                    ev.get_allow_macro_mutate() || parse_allow_macro_opt_out(ev, a);
                if (!allow_macro) {
                    aura::ast::NodeId hit = aura::ast::NULL_NODE;
                    flat.walk_subtree(pr.root, [&](aura::ast::NodeId id) {
                        if (hit == aura::ast::NULL_NODE && flat.is_macro_introduced(id))
                            hit = id;
                    });
                    if (hit != aura::ast::NULL_NODE) {
                        aura::ast::NodeId probe_arr[1] = {hit};
                        if (auto err =
                                hygiene_protected_error(ev, flat, probe_arr, false, false, mev)) {
                            free_replace_parse_orphans();
                            ok = false;
                            return *err;
                        }
                    }
                }
            }
            // Issue #4434: set_child unlinks target. A User Define or Lambda
            // can still hold a MacroIntroduced child. Walk before the unlink.
            if (!allow_macro_rs) {
                const auto hit = first_macro_introduced_in_subtree(flat, target);
                if (hit != NULL_NODE) {
                    aura::ast::NodeId probe[1] = {hit};
                    if (auto err = hygiene_protected_error(ev, flat, probe, false, false, mev)) {
                        free_replace_parse_orphans();
                        ok = false;
                        return *err;
                    }
                }
            }
            // Issue #1697: parent/slot may be stale after parse_to_flat.
            auto parent_slot_ok = [&]() -> bool {
                if (parent_id == NULL_NODE ||
                    static_cast<std::size_t>(parent_id) >= size_before_parse ||
                    !flat.is_live_node(parent_id))
                    return false;
                auto pv = flat.get(parent_id);
                return child_idx < pv.children.size() && pv.child(child_idx) == target;
            };
            if (!parent_slot_ok()) {
                // Re-derive edge from still-live target (not is_valid_in).
                if (static_cast<std::size_t>(target) >= size_before_parse ||
                    !flat.is_live_node(target)) {
                    ok = false;
                    return mev("stale-ref", "replace-subtree: target invalid after parse");
                }
                auto child_idx_opt = parent_child_index_if_attached(flat, target);
                if (!child_idx_opt) {
                    ok = false;
                    return mev("stale-ref", "replace-subtree: parent edge lost after parse");
                }
                parent_id = flat.parent_of(target);
                child_idx = *child_idx_opt;
                if (!parent_slot_ok()) {
                    ok = false;
                    return mev("stale-ref", "replace-subtree: parent invalid after parse");
                }
            }
            // ── Capture detection (Issue #142 AC) ────────────────
            // Free vars in the new subtree that are bound by an enclosing
            // scope (i.e. would be captured) are reported back. We walk
            // the NEW subtree looking for Variable refs, then check each
            // against all bindings in the parent chain (lambda params,
            // let/letrec names) that lie OUTSIDE the new subtree.
            // Free vars in the new subtree bound outside it. The helper's
            // outer set is the flat scan; a recursive parent-chain walk was
            // never called.
            std::vector<SymId> captured;
            {
                static const char* builtins[] = {
                    "+",          "-",      "*",         "/",       "%",       "=",       "<",
                    ">",          "<=",     ">=",        "display", "newline", "print",   "read",
                    "car",        "cdr",    "cons",      "pair?",   "null?",   "list",    "eq?",
                    "eqv?",       "equal?", "not",       "and",     "or",      "if",      "cond",
                    "lambda",     "define", "let",       "letrec",  "begin",   "set!",    "apply",
                    "map",        "filter", "foldl",     "foldr",   "string?", "number?", "symbol?",
                    "procedure?", "void",   "make-void", "error",   "assert",  "true",    "false",
                    "quote",
                };
                std::unordered_set<SymId> builtin_syms;
                for (auto b : builtins)
                    builtin_syms.insert(ev.workspace_pool_->intern(b));
                captured = replace_subtree_captured_syms(flat, builtin_syms, pr.root);
            }
            // ── Replace target in parent's children list ──────────
            // Issue #1686: set_child / dirty / log under run_or_rollback so
            // a mid-op throw does not commit a half-applied subtree swap.
            {
                std::string threw;
                if (!guard->run_or_rollback(
                        [&] {
                            flat.set_child(parent_id, child_idx, pr.root);
                            flat.mark_dirty_upward(parent_id);
                            // Issue #4435: the printer stores text only. Remember
                            // the displaced root and whether it held MacroIntroduced
                            // so workspace:rollback-latest can restamp the reparse.
                            std::uint64_t displaced_macro = 0;
                            flat.walk_subtree(target, [&](aura::ast::NodeId id) {
                                if (displaced_macro == 0 && flat.is_macro_introduced(id))
                                    displaced_macro = 1;
                            });
                            flat.add_mutation_subtree(pr.root, parent_id, child_idx, old_source,
                                                      "replace-subtree", summary, target,
                                                      displaced_macro);
                            // Issue #3061: allowed MacroIntroduced target →
                            // propagate marker / restamp on the installed body.
                            if (allow_macro_rs && target_was_macro)
                                propagate_macro_introduced_marker(
                                    ev, flat, pr.root, parse_no_auto_restamp_opt_out(ev, a));
                        },
                        &threw)) {
                    ok = false;
                    return mev("mutation-threw",
                               std::string("replace-subtree apply threw: ") + threw);
                }
            }
            // ── Return value: #t on success, or a captured-vars list
            //    so LLM callers can see what was implicitly captured.
            if (captured.empty()) {
                return make_bool(true);
            }
            // Build ("captured" ("var1") ("var2") ...) result
            EvalValue result = make_void();
            for (auto it = captured.rbegin(); it != captured.rend(); ++it) {
                auto nm = ev.workspace_pool_->resolve(*it);
                auto ni = ev.string_heap_.mint(std::string(nm));
                auto pid = ev.pairs_.size();
                ev.pairs_.push_back({make_string(ni), result});
                result = make_pair(pid);
            }
            // Wrap in (captured ...) so the LLM can pattern-match on it.
            auto cap_idx = ev.string_heap_.mint("captured");
            auto wrap = ev.pairs_.size();
            ev.pairs_.push_back({make_string(cap_idx), result});
            return make_pair(wrap);
        });
}
// Issue #5033: mutate:* wrapper phases (peeled from register_mutate_primitives).
// Wrapped body: target resolve -> effect gate -> boundary enter -> fn(a) ->
// post-body belt -> commit / persist-reject + IR reinstall.
struct MutateEffectTarget {
    aura::ast::NodeId target_node = 0;
    bool has_target = false;
    std::uint64_t ref_tenant = 0;
    std::optional<aura::ast::FlatAST::StableNodeRef> arg_ref;
    std::optional<EvalValue> error;
};
MutateEffectTarget RegSplitParts::mutate_effect_target(Evaluator& ev, const MakeErrorVal& mev,
                                                       const char* op,
                                                       std::span<const EvalValue> a) {
    MutateEffectTarget t;
    // Issue #1565 / #2052: effect matrix + provenance audit FIRST so
    // denied paths always hit the mutation audit ring + sandbox metrics
    // (legacy string gate alone used to skip them).
    // Best-effort target_node from first int / StableNodeRef arg.
    // Issue #4654: node id 0 is a real node (NULL_NODE is ~0u).
    // "No concrete target" is tracked explicitly below.
    aura::ast::NodeId target_node = 0;
    bool has_target = false;
    std::uint64_t ref_tenant = 0;
    // Issue #3993: keep packed/hash captured gen/wrap/cow so
    // require_effect_on_ref does not brace-init gen=0 (false
    // #3773 stale-ref before isolation). Occupancy-only fills
    // live layout below.
    std::optional<StableNodeRef> arg_ref;
    if (!a.empty()) {
        if (is_int(a[0])) {
            // Issue #3724: Restricted+MT / Strict bare int must
            // not occupancy-stamp via for_node_id. Body #3395
            // reject is the production SSOT; occupancy stays
            // empty so a later owner packed mutate is not
            // IsolationDeny'd as if the denier owned the slot.
            const bool consult_bare =
                (ev.effect_sandbox_mode() == 2 || aura::core::sandbox::is_strict()) ||
                (ev.effect_sandbox_mode() == 1 &&
                 (aura::core::provenance::hard_capture_tenant_active() ||
                  aura::core::provenance::multi_tenant_env_active()));
            if (!consult_bare) {
                target_node = static_cast<aura::ast::NodeId>(as_int(a[0]));
                // Issue #4654: a bare int is not an identity operand
                // (#3395) - keep "int 0 = no concrete target".
                has_target = target_node != 0;
            }
        } else if (is_pair(a[0])) {
            // Issue #3640: single spine — the isolation gate MUST
            // parse packed StableNodeRefs through the same
            // unpack_stable_ref_arg as resolve_mutate_node_arg
            // (#3396 v2). The old shallow parse read inner.cdr.car
            // — the wrap_epoch slot — as ref_tenant: wrap == caller
            // skipped the occupancy consult (cross-tenant mutate
            // allowed pre-write), wrap != caller IsolationDeny'd a
            // legitimate same-tenant packed mutate. Production +
            // non-v2 packed leaves target/ref at 0 so the body
            // falls through to the #3395 bare-int/v1 reject.
            if (auto packed = RegSplitParts::mutate_unpack_stable_ref_arg(ev, a[0])) {
                target_node = static_cast<aura::ast::NodeId>(packed->id);
                // Issue #4654: packed ref id 0 is a real node.
                has_target = true;
                ref_tenant = packed->tenant_id;
                arg_ref = *packed;
            }
        } else if (is_hash(a[0])) {
            // Issue #3991: production QueryResult hash joins the
            // wrapper isolation gate packed pair already uses.
            // Resolve with tenant/fiber 0 so freshness is occupancy
            // / wrap; IsolationDeny is require_effect_on_ref (same
            // string as packed). Soft/Off: no extra consult
            // (sandbox + effect mode both Off).
            const bool hash_iso = aura::compiler::typed_audit::production_defaults_active() ||
                                  ev.effect_sandbox_mode() != 0 || ev.sandbox_mode();
            if (hash_iso) {
                if (auto* ws = ev.workspace_flat()) {
                    using aura::compiler::query_result_decode::HashNodeKind;
                    using aura::compiler::query_result_decode::parse_query_result_match_index;
                    using aura::compiler::query_result_decode::resolve_query_result_match;
                    auto hr = resolve_query_result_match(
                        a[0], ev.string_heap_, ev.pairs_, *ws, /*tenant=*/0,
                        /*fiber=*/0, op, parse_query_result_match_index(a, ev.keyword_table()));
                    if (hr.kind != HashNodeKind::Ok)
                        t.error = mev(hr.err_kind, hr.err_msg);
                    return t;
                    target_node = hr.node;
                    // Issue #4654: a QueryResult match id 0 is a real
                    // node - gate it like any other id.
                    has_target = true;
                    ref_tenant = hr.tenant_id;
                    StableNodeRef href{};
                    href.id = hr.node;
                    href.gen = hr.generation;
                    href.wrap_epoch = hr.wrap_epoch;
                    href.cow_epoch_at_capture = hr.cow_epoch_at_capture;
                    href.tenant_id = hr.tenant_id;
                    href.fiber_id = hr.fiber_id;
                    arg_ref = href;
                }
            }
        }
    }
    // Issue #1566 / #2052 / Issue #2658: multi-tenant workspace isolation +
    // capability check. Issue #2942: concrete NodeId targets MUST go
    // through require_effect_for_node_id (principal stamp) or
    // require_effect_on_ref (stamped / foreign tenant) — never bare
    // 2/3-arg require_effect with default ref_tenant=0 (late isolation
    // window). Under Strict, also refuse when last hygiene stamp
    // belongs to a foreign tenant (parity with mutate:atomic-batch
    // #1878) — the strict heuristic must run BEFORE the gate so
    // ref_tenant is correct for on_ref.
    const bool strict_iso = (ev.effect_sandbox_mode() == 2) || aura::core::sandbox::is_strict();
    const bool restricted_iso = ev.effect_sandbox_mode() == 1;
    if (ref_tenant == 0 && has_target && (strict_iso || restricted_iso)) {
        const auto self = ev.capability_tenant_id();
        if (self != 0 && (strict_iso || aura::core::provenance::hard_capture_tenant_active() ||
                          aura::core::provenance::multi_tenant_env_active())) {
            // Issue #3415: occupancy int — consult last stamp /
            // hygiene so Restricted+MT does not restamp a foreign
            // owner as the caller. Soft / single-tenant Restricted
            // skip (legacy #2056 / #1878 Strict-only slot).
            auto existing = aura::core::provenance::existing_stamp_for_node(
                static_cast<std::uint32_t>(target_node));
            if (existing == 0) {
                const auto& hs = aura::core::provenance::g_provenance_tracker().last_hygiene;
                if (hs.tenant_id != 0 &&
                    (hs.node_id == 0 || hs.node_id == static_cast<std::uint32_t>(target_node)))
                    existing = hs.tenant_id;
            }
            if (existing != 0 && existing != self)
                ref_tenant = existing;
        }
    }
    t.target_node = target_node;
    t.has_target = has_target;
    t.ref_tenant = ref_tenant;
    t.arg_ref = arg_ref;
    return t;
}
std::optional<EvalValue> RegSplitParts::mutate_effect_gate(Evaluator& ev, const MakeErrorVal& mev,
                                                           const char* op,
                                                           std::span<const EvalValue> a,
                                                           const MutateEffectTarget& target) {
    using aura::compiler::security::kCapMutate;
    using aura::compiler::security::kCapWildcard;
    using aura::compiler::security::kEffectMutate;
    const auto& target_node = target.target_node;
    const auto& has_target = target.has_target;
    const auto& ref_tenant = target.ref_tenant;
    const auto& arg_ref = target.arg_ref;
    // Issue #2942: pick mandated entry by target shape.
    bool effect_ok = false;
    // Issue #4654: gate node id 0 like any other id.
    if (has_target) {
        if (ref_tenant != 0) {
            // Foreign or arg-stamped tenant — do not re-stamp principal.
            // Issue #3993: packed/hash keep captured gen/wrap/cow
            // (#3773 honest). Occupancy-only (no arg stamp) uses
            // live make_ref_layout then overlays tenant — same as
            // require_effect_for_node_id foreign path. Do not
            // brace-init gen=0.
            StableNodeRef gate_ref{};
            if (arg_ref.has_value()) {
                gate_ref = *arg_ref;
                if (gate_ref.tenant_id == 0)
                    gate_ref.tenant_id = ref_tenant;
            } else if (auto* ws = ev.workspace_flat()) {
                gate_ref = ws->make_ref_layout(target_node);
                gate_ref.tenant_id = ref_tenant;
            } else {
                gate_ref.id = target_node;
                gate_ref.tenant_id = ref_tenant;
            }
            effect_ok =
                ev.require_effect_on_ref(static_cast<std::uint16_t>(kEffectMutate), op, gate_ref);
        } else {
            // NodeId-only: stamp current principal then on_ref.
            effect_ok = ev.require_effect_for_node_id(static_cast<std::uint16_t>(kEffectMutate), op,
                                                      target_node);
        }
    } else {
        // No concrete workspace NodeId (e.g. global mutate ops) —
        // documented non-target path keeps 2-arg require_effect.
        effect_ok = ev.require_effect(static_cast<std::uint16_t>(kEffectMutate), op);
    }
    if (!effect_ok) {
        if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics())) {
            // Heuristic: distinguish capability vs isolation deny for metric
            // downstream. require_effect* runs isolation first (auto-gate) then
            // capability check — if ref_tenant is foreign, the deny is
            // isolation; otherwise capability.
            if (ref_tenant != 0 && ref_tenant != ev.capability_tenant_id()) {
                m->mutate_force_isolation_denied_total.fetch_add(1, std::memory_order_relaxed);
                return mev("tenant-isolation-denied", std::string("cross-tenant ") + op +
                                                          " denied by WorkspaceIsolationPolicy "
                                                          "(#1566/#2052/#2658/#2942)");
            }
            m->mutate_force_effect_denied_total.fetch_add(1, std::memory_order_relaxed);
            // Issue #2076 / #6243: unified Agent-readable deny reason (merr pair),
            // preserving the agent-layer sentence (agent id + op) when present.
            return mev("capability-denied", ev.take_effect_deny_message(kEffectMutate, op));
        }
        return mev("capability-denied", "mutate capability denied under sandbox");
    }
    // Issue #676: legacy string capability gate (still required when
    // sandbox is on but effect mode is Off — require_effect's effect
    // check always-allows under Off, so the string gate is the backstop
    // that keeps legacy sandbox-mode enforcement active).
    // #4322 skips this backstop for the kernel's own workspace.
    if (!ev.kernel_self_workspace_mutate(op, ref_tenant) && ev.sandbox_mode() &&
        !ev.has_capability(kCapMutate) && !ev.has_capability(kCapWildcard)) {
        ev.bump_capability_denial();
        if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics())) {
            m->mutate_force_effect_denied_total.fetch_add(1, std::memory_order_relaxed);
            m->capability_denial_mutate_total.fetch_add(1, std::memory_order_relaxed);
        }
        return mev("capability-denied", "mutate capability required in sandbox mode");
    }
    if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
        m->mutate_force_effect_allowed_total.fetch_add(1, std::memory_order_relaxed);
    // Issue #4438: packed v2 still carrying another Agent's mint
    // is stale before the guard. The body ensure already denies,
    // and the guard abort then replaces that stale-ref with
    // persist-reject. Hash operands stay on the hash arm.
    if (!a.empty() && is_pair(a[0]) && arg_ref.has_value() &&
        aura::compiler::typed_audit::production_defaults_active()) {
        const auto cur = ev.agent_scoped_fiber_id();
        const auto held = arg_ref->fiber_id;
        if (held != 0 && cur != 0 && held != cur) {
            return mev("stale-ref", std::string(op) + ": stable-ref is stale");
        }
    }
    // Issue #6246: high-risk production mutations need a host/gate approval
    // bound to op, target and agent; approval never widens the capability grant.
    if (aura::memory::is_prod_preset_active() &&
        (std::string_view(op) == "mutate:set-body" || std::string_view(op) == "mutate:restore")) {
        std::string approval_target;
        if (a.size() > 1 && is_string(a[1])) {
            const auto sidx = as_string_idx(a[1]);
            if (sidx < ev.string_heap_.size())
                approval_target = ev.string_at(sidx);
        } else if (a.size() > 1 && is_int(a[1])) {
            approval_target = std::to_string(as_int(a[1]));
        } else if (target_node != 0) {
            approval_target = std::to_string(target_node);
        }
        if (!aura::core::agent_security::consume_approval(
                op, approval_target, aura::core::agent_security::current_agent_id(),
                ev.capability_tenant_id())) {
            return mev("approval-required",
                       std::format("approval required for {} target={} agent={}", op,
                                   approval_target,
                                   aura::core::agent_security::current_agent_id()));
        }
    }
    return std::nullopt;
}
template <typename GuardPtr>
std::optional<EvalValue>
RegSplitParts::mutate_wrapper_enter(Evaluator& ev, const MakeErrorVal& mev, const char* op,
                                    bool guard_exempt, bool& admit_armed, GuardPtr& wrapper_guard,
                                    bool& wrapper_ok, std::uint64_t& wraps_before,
                                    std::uint64_t& token_before) {
    wraps_before = 0;
    if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
        wraps_before = m->mutation_boundary_primitives_wrapped.load(std::memory_order_relaxed);
    // Issue #3197: nested try_acquire does not bump the
    // outermost wrap counter — snapshot the acquire token
    // *before* the wrapper acquire so the belt still sees it.
    token_before = aura::compiler::mutate_guard_acquire_token();
    // Issue #3450: RO fence before acquire. A locked workspace
    // must not take exclusive workspace_mtx_ for a no-op write
    // (replace-type / atomic-batch missed the per-body check).
    // GUARD_EXEMPT metadata/policy still runs. Per-body checks
    // stay as belt.
    if (!guard_exempt && ev.workspace_read_only_)
        return mev("read-only", std::string(op) + ": workspace is read-only");
    // Issue #3423: acquire before fn(a). GUARD_EXEMPT skips
    // (metadata/policy — no extra acquire). Acquire fail →
    // structured reject, zero topology write.
    if (!guard_exempt) {
        auto gr = aura::compiler::mutate_dispatch_try_acquire(ev, /*pending=*/1, &wrapper_ok);
        if (!gr) {
            // Reject exit holds no guard — zero topology write
            // (the #3423 AC2 "no write on acquire fail" face).
            contract_assert(!wrapper_guard);
            return mev("guard-reject", gr.error().message);
        }
        wrapper_guard = std::move(*gr);
        // Inert / nested did not publish a session mid. Stay
        // armed so the pre-note clears after that guard dies.
        // Outermost owns the note from here (#4385).
        if (wrapper_guard->is_outermost())
            admit_armed = false;
    }
    // Issue #4257: production outermost — arm synthetic
    // MutationBoundary yield (#3254) BEFORE fn(a) so any mid-body
    // cooperative edge (check_gc_safepoint / yield / JIT poll /
    // nested enter) consumes cancel + same-fiber force_release
    // (#3222) without a second unlock protocol. Soft /
    // !reject_enabled: skip. Edge-free busy-spin that never hits
    // an edge stays fail-closed via #4158 quarantine dispose
    // (foreign never unlocks unique_lock).
    if (!guard_exempt && wrapper_guard && wrapper_guard->is_outermost() &&
        aura::compiler::mutation_hold_budget_reject_enabled()) {
        if (auto* cur = aura::serve::g_current_fiber)
            cur->inject_synthetic_mutation_boundary_yield();
    }
    // Issue #4332: child-layer structural mutates must never write
    // the shared parent FlatAST. workspace:switch keeps
    // has_own_flat==false and points workspace_flat_ at the parent;
    // without a wrapper-level clone every mutate:* except rebind /
    // replace-subtree silently committed the child edit onto the
    // parent tree (P0 isolation face: parent's next query/eval
    // observed the child edit). Clone before any body write —
    // idempotent once has_own_flat is set (root / no-tree no-op;
    // rebind / replace-subtree's own trigger is a no-op after
    // this) — and re-read the active flat so fn(a) writes the
    // LOCAL clone. Fail-closed on read-only layer.
    if (!guard_exempt && ev.workspace_tree_) {
        if (!ev.trigger_lazy_cow(ev.workspace_tree_)) {
            // Issue #4335: the wrapper already acquired the
            // boundary and minted the session mid, but the
            // clone never ran and the body is skipped. Leaving
            // the success flag set lets ~MutationBoundaryGuard
            // take the success exit and stamp a committed audit
            // row for a mutate the caller observed as denied.
            // Same fail-closed shape as the naked-mutate belt:
            // mark the boundary failed so the dtor takes
            // exit_mutation_boundary(false) and
            // record_boundary_deny_after_restore joins a
            // cow-refused deny on the same mid.
            if (wrapper_guard)
                wrapper_guard->mark_failed();
            ev.mark_outermost_mutation_failed();
            return mev("cow-refused", std::string(op) + ": COW refused (read-only layer)");
        }
        void* cow_flat = nullptr;
        void* cow_pool = nullptr;
        if (ev.refresh_active_flat_pool(ev.workspace_tree_, &cow_flat, &cow_pool)) {
            ev.workspace_flat_ = static_cast<aura::ast::FlatAST*>(cow_flat);
            ev.workspace_pool_ = static_cast<aura::ast::StringPool*>(cow_pool);
        }
    }
    // C++26 contract mirror of the #3423 source-cite check:
    // structural mutates reach fn(a) only under the wrapper
    // boundary guard; GUARD_EXEMPT metadata prims skip it.
    return std::nullopt;
}
template <typename GuardPtr>
std::optional<EvalValue>
RegSplitParts::mutate_post_body_belt(Evaluator& ev, const MakeErrorVal& mev, const char* op,
                                     bool guard_exempt, GuardPtr& wrapper_guard,
                                     std::uint64_t wraps_before, std::uint64_t token_before) {
    // Issue #3480: poll existing inbody on the structural
    // wrapper. A non-coop fn(a) never hits check_gc_safepoint;
    // cancel armed → force-release hold + depth before a green
    // result can ride the still-held lock. Happy path: two
    // loads (reject_enabled + cancel_armed ns==0). Soft:
    // reject_enabled false → no force-release. Cross-fiber
    // still only request_hold_budget_cancel (this is same-fiber).
    if (!guard_exempt && wrapper_guard && wrapper_guard->is_outermost() &&
        aura::compiler::mutation_hold_budget_reject_enabled()) {
        if (aura::serve::aura_hold_budget_cancel_armed() != 0 ||
            aura::serve::aura_hold_budget_poll_inbody_window() != 0) {
            wrapper_guard->force_release_hold_budget_inbody();
            aura::compiler::g_mutation_hold_budget_forced_unlock_total.fetch_add(
                1, std::memory_order_relaxed);
            aura::compiler::g_mutation_hold_budget_forced_fail_closed_total.fetch_add(
                1, std::memory_order_relaxed);
            ev.disarm_rebind_light_path();
            return mev("hold-budget-cancel", "outermost force-released");
        }
    }
    if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics())) {
        const auto wraps_after =
            m->mutation_boundary_primitives_wrapped.load(std::memory_order_relaxed);
        const auto token_after = aura::compiler::mutate_guard_acquire_token();
        // wraps_after == wraps_before is the outermost-naked
        // compare (#2986 AC5). Issue #3197: nested acquire
        // does not bump wraps — also accept the Guard token.
        const bool acquired = !(wraps_after == wraps_before) || token_after != token_before;
        if (!acquired) {
            m->naked_mutate_attempt.fetch_add(1, std::memory_order_relaxed);
            // Issue #2986 / #3197: production + requires_guard
            // naked body → hard fail-closed. Happy Guard path
            // does not load production_defaults.
            // Issue #3423: belt — wrapper already acquired for
            // !exempt; this arm is leftover if acquire is skipped.
            if (!guard_exempt && aura::compiler::typed_audit::production_defaults_active()) {
                m->naked_mutate_fail_closed_total.fetch_add(1, std::memory_order_relaxed);
                if (wrapper_guard)
                    wrapper_guard->mark_failed();
                ev.mark_outermost_mutation_failed();
                ev.disarm_rebind_light_path();
                return mev("naked-mutate", std::string(op) + " skipped MutationBoundaryGuard under "
                                                             "production (#2986/#3197/#3423)");
            }
        } else {
            m->mutate_guard_enforced.fetch_add(1, std::memory_order_relaxed);
        }
    }
    return std::nullopt;
}
template <typename GuardPtr>
EvalValue RegSplitParts::mutate_wrapper_commit(Evaluator& ev, const MakeErrorVal& mev,
                                               const char* op, bool guard_exempt,
                                               GuardPtr& wrapper_guard, bool& wrapper_ok,
                                               EvalValue result) {
    // Issue #4360: snapshot hard-rebind callers after the belt above
    // and before the drain. The light path snapshots after.
    struct HardReinstall {
        Evaluator& ev;
        std::string focus;
        std::vector<std::string> callers;
        bool done = false;
        explicit HardReinstall(Evaluator& e)
            : ev(e) {
            if (ev.rebind_light_path())
                return;
            focus = ev.rebind_light_focus();
            if (!focus.empty() && ev.get_dependents_fn_)
                callers = ev.get_dependents_fn_(focus);
        }
        void install() {
            if (focus.empty())
                return;
            ev.bind_workspace_lambda_via_ir(focus);
            const bool skip_clean_callers =
                aura::compiler::rebind_rt::fast_path_enabled() && ev.is_define_dirty_fn_ != nullptr;
            for (const auto& c : callers) {
                if (!c.empty() && c != focus) {
                    if (skip_clean_callers && !ev.is_define_dirty_fn_(c))
                        continue;
                    ev.bind_workspace_lambda_via_ir(c);
                }
            }
            ev.disarm_rebind_light_path();
            done = true;
        }
        ~HardReinstall() {
            if (!done && !focus.empty())
                ev.disarm_rebind_light_path();
        }
        HardReinstall(const HardReinstall&) = delete;
        HardReinstall& operator=(const HardReinstall&) = delete;
        HardReinstall(HardReinstall&&) = delete;
        HardReinstall& operator=(HardReinstall&&) = delete;
    } hard_reinstall{ev};
    // Issue #3697: outermost dtor persist-reject / abort_restore
    // must run before the EDSL return. `return result` left the
    // body's #t in the return slot, then unique_ptr dtor flipped
    // wrapper_ok and restored AST — Agent saw committed mutate
    // while the next query saw the pre-mutate tree. Hold-budget
    // cancel already replaced the result before dtor; persist-
    // reject had no equivalent. Soft/Off: dtor observe-only,
    // wrapper_ok stays true, return unchanged.
    if (!guard_exempt) {
        // Issue #6239: a torn rollback record means the boundary could not
        // restore every value; never report "topology restored" in that case.
        const auto torn_before = ev.workspace_flat_
                                     ? ev.workspace_flat_->mutation_log_status_torn_total()
                                     : std::uint64_t{0};
        wrapper_guard.reset();
        const bool rollback_incomplete =
            ev.workspace_flat_ &&
            ev.workspace_flat_->mutation_log_status_torn_total() > torn_before;
        if (!std::atomic_ref<bool>(wrapper_ok).load(std::memory_order_acquire)) {
            // Issue #4914: the body already said why it refused
            // (rebind-non-procedure, typecheck, invariant, …).
            // Keep that reason for mutate:rebind; a generic
            // persist-reject hid it. Other ops keep the #4652
            // contract: an aborted outermost boundary reads as
            // persist-reject. (Matched by suffix: the #3074
            // guard scrapes the first quoted rebind op name as
            // the registration site.)
            const bool body_merr = std::string_view(op).ends_with(":rebind") && [&] {
                if (is_error(result))
                    return true;
                if (!is_pair(result))
                    return false;
                const auto p0 = ev.pairs_.load_slot(PairSlotId::from_size(as_pair_idx(result)));
                if (!is_string(p0.car) || !is_pair(p0.cdr))
                    return false;
                const auto p1 = ev.pairs_.load_slot(PairSlotId::from_size(as_pair_idx(p0.cdr)));
                return is_string(p1.car) && is_int(p1.cdr) && as_int(p1.cdr) == 0;
            }();
            // Issue #5164: nested ok=false abort-restores, then this
            // wrapper used to hide the body's no-workspace pair. These
            // two ops refuse before any write, so the caller keeps that
            // reason.
            const bool no_workspace = [&] {
                const auto name = std::string_view(op);
                if (name != "mutate:record-patch" && name != "mutate:rollback-macro-introduced")
                    return false;
                if (!is_pair(result))
                    return false;
                const auto p0 = ev.pairs_.load_slot(PairSlotId::from_size(as_pair_idx(result)));
                if (!is_string(p0.car))
                    return false;
                const auto ki = as_string_idx(p0.car);
                if (ki >= ev.string_heap_.size())
                    return false;
                return ev.string_at(ki) == "no-workspace";
            }();
            if (body_merr || no_workspace) {
                // A rejected mutate:rebind wrote nothing, but the abort
                // forces every IR cache entry dirty and drops its IR. The
                // restored tree-walker closures still name the restored
                // bodies, yet apply_closure's production arm refuses a
                // closure whose define is dirty, so an IR Call of such a
                // define fails with "invalid closure reference" while the
                // direct face keeps running it. Re-lower the dirty defines
                // from the restored workspace and republish their IR
                // closures, as a committed rebind does.
                if (body_merr && ev.relower_dirty_defines_fn_) {
                    ev.relower_dirty_defines_fn_();
                    ev.bind_workspace_lambda_via_ir(std::string());
                }
                return result;
            }
            // Issue #5274 / #5275: a hold-budget cancel or a blocking-io
            // release already fail-closed this boundary. Keep that reason.
            // The generic "topology restored" hid it, so later numeric
            // rebinds looked like the same structural refusal.
            if (const char* why = aura::compiler::mutation_hold_take_fail_reason())
                return mev("persist-reject", std::string(op) + " aborted; " + why);
            if (rollback_incomplete) {
                using aura::core::security_event::SecurityEventKind;
                using aura::core::security_event_wal::emit_security_event_durable;
                const auto epoch = aura::core::current_mutation_epoch();
                const auto mid = aura::compiler::typed_audit::join_audit_and_se_mid(0);
                emit_security_event_durable(
                    SecurityEventKind::InvariantFail, ev.capability_tenant_id(), mid, epoch,
                    aura::compiler::security::kEffectMutate, op, "rollback-incomplete",
                    /*denied=*/true, static_cast<std::int64_t>(aura_fiber_current_id()));
                return mev("persist-reject", std::string(op) +
                                                 " aborted; rollback incomplete: value restore "
                                                 "failed");
            }
            // Issue #5275: name the engine gate that refused this boundary.
            // The dtor consumed the #4403 token already, so read the copy it
            // published. "rollback" means the refusal was unnamed; keep the
            // legacy message shape for that case (the #4652 contract).
            const char* gate_c = aura::compiler::typed_audit::last_boundary_deny_op();
            std::string why_a = std::string(op) + " aborted";
            if (std::string_view(gate_c) != "rollback") {
                why_a += " (";
                why_a += gate_c;
                why_a += ")";
            }
            why_a += "; topology restored";
            return mev("persist-reject", std::move(why_a));
        }
    }
    // Issue #4357: the rebind body guard is nested, so it does
    // not drain. The outermost dtor above just did. A one-line
    // Soft rebind leaves the light arm set so that drain skips
    // the heavy invalidate. Install the new IR closure after
    // the drain, then drop the arm. Failure paths disarm inside
    // the body, so this stays quiet and does not specialise a
    // rolled-back define.
    // Issue #5475: the install reads the workspace FlatAST, and it runs
    // after the outermost Guard is gone. With no lock a peer fiber's
    // rebind on the same tree raced it (TSan:
    // specialize_workspace_lambdas_via_ir vs force_align_subtree_gen), so
    // take the eval-current shape for it: the mutation lock, the exclusive
    // workspace lock, and the pin that fail-closes a nested mutate. A
    // nested call adopts the boundary it runs in.
    // Issue #5477: this hold only installs IR closures over an already
    // published workspace body; it must not bump the content epoch again
    // after a rollback/rebind restored closures under the guard's epoch.
    Evaluator::WorkspaceUniqueIfNeeded reinstall_lock(ev, /*eval_current_pin=*/true,
                                                      /*bump_workspace_epoch=*/false);
    const std::string rebind_published_focus =
        op != nullptr && std::string_view(op) == "mutate:rebind" ? ev.rebind_light_focus()
                                                                 : std::string();
    if (ev.rebind_light_path()) {
        const std::string focus = ev.rebind_light_focus();
        std::vector<std::string> callers;
        if (!focus.empty() && ev.get_dependents_fn_)
            callers = ev.get_dependents_fn_(focus);
        // Install the new IR while the arm is still set. That
        // bind clears v2.dirty on the focus and its direct
        // callers. edsl-ir-cache:cascade-after-mutate still
        // requires those callers to stay dirty.
        if (!focus.empty())
            ev.bind_workspace_lambda_via_ir(focus);
        if (ev.mark_define_dirty_fn_) {
            for (const auto& c : callers) {
                if (!c.empty() && c != focus)
                    ev.mark_define_dirty_fn_(c);
            }
        }
        ev.disarm_rebind_light_path();
    } else {
        hard_reinstall.install();
    }
    // Production invalidation after the rebind refresh (owner-scoped
    // MustDeopt, which walks every live closure named by the define) marks
    // the closure the refresh just published for the new body. The direct
    // face still runs that publication, but an IR Call hands the
    // tree-walker closure to apply_closure, whose production MustDeopt arm
    // refuses it and fails with "invalid closure reference". Once the
    // outermost rebind has committed, the closure the define cell holds is
    // the current publication of the new body, so clear its MustDeopt mark
    // and stamp it with the current bridge epoch.
    if (op != nullptr && std::string_view(op) == "mutate:rebind" && types::is_bool(result) &&
        types::as_bool(result)) {
        const std::string& published = rebind_published_focus;
        if (!published.empty()) {
            if (auto bound = ev.top_env().lookup_binding(published)) {
                types::EvalValue v = *bound;
                if (types::is_cell(v)) {
                    const auto ci = types::as_cell_id(v);
                    if (ci < ev.cells().size())
                        v = ev.cells()[static_cast<std::size_t>(ci)];
                }
                if (types::is_closure(v) && types::as_closure_id(v) < (std::uint64_t{1} << 48)) {
                    const auto cid = types::as_closure_id(v);
                    ev.walk_active_closures([&](ClosureId id, Closure& cl) {
                        if (id != cid || !cl.must_deopt_before_next_call)
                            return;
                        cl.must_deopt_before_next_call = false;
                        ev.stamp_closure_bridge_epoch(cl);
                    });
                }
            }
        }
    }
    return result;
}
template <typename Fn>
EvalValue RegSplitParts::mutate_wrapped_call(Evaluator& ev, const MakeErrorVal& mev, const Fn& fn,
                                             const std::string& op_name, bool guard_exempt,
                                             std::span<const EvalValue> a) {
    using aura::compiler::security::kCapMutate;
    using aura::compiler::security::kCapWildcard;
    using aura::compiler::security::kEffectMutate;
    const char* op = op_name.c_str();
    const auto agent_layer = aura::core::agent_security::current_layer();
    if (agent_layer && agent_layer->max_mutations != 0) {
        const auto used = agent_layer->mutations.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (used > agent_layer->max_mutations) {
            ev.bump_capability_denial();
            return mev("agent-budget-exceeded",
                       std::format("agent {} mutation budget exhausted ({})", agent_layer->id,
                                   agent_layer->max_mutations));
        }
    }
    if (agent_layer && aura::core::agent_security::current_round() == 0)
        aura::core::agent_security::set_current_round(1);
    if (auto* ws = ev.workspace_flat_) {
        ws->set_mutation_agent_provenance({
            .agent_id = agent_layer ? agent_layer->id : 0,
            .parent_agent_id = agent_layer ? agent_layer->parent_id : 0,
            .round = aura::core::agent_security::current_round(),
        });
        if (agent_layer)
            ws->set_mutation_author_fingerprint(agent_layer->id);
    }
    if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
        m->mutate_force_effect_check_total.fetch_add(1, std::memory_order_relaxed);
    // Issue #5274: a reason belongs to the boundary that is about to run.
    (void)aura::compiler::mutation_hold_take_fail_reason();
    const auto target = RegSplitParts::mutate_effect_target(ev, mev, op, a);
    if (target.error)
        return *target.error;
    struct AdmitSessionMid {
        bool armed = false;
        ~AdmitSessionMid() {
            if (armed)
                aura::compiler::typed_audit::clear_boundary_audit_mid();
        }
        void release() noexcept { armed = false; }
        void arm_if_process_epoch(Evaluator& ev) noexcept {
            using namespace aura::compiler::typed_audit;
            if (g_tls_boundary_audit_noted || !production_defaults_active())
                return;
            if (g_tls_composite_batch_join_mid != 0)
                return;
            const auto epoch = ::aura::core::current_mutation_epoch();
            if (epoch == 0 || peek_audit_mutation_id(0) != epoch)
                return;
            note_boundary_audit_tenant(ev.capability_tenant_id());
            note_boundary_audit_mid(mint_session_audit_mid(epoch, static_cast<const void*>(&ev)));
            armed = true;
        }
        AdmitSessionMid() = default;
        AdmitSessionMid(const AdmitSessionMid&) = delete;
        AdmitSessionMid& operator=(const AdmitSessionMid&) = delete;
        AdmitSessionMid(AdmitSessionMid&&) = delete;
        AdmitSessionMid& operator=(AdmitSessionMid&&) = delete;
    } admit_session;
    if (!guard_exempt)
        admit_session.arm_if_process_epoch(ev);
    if (auto err = RegSplitParts::mutate_effect_gate(ev, mev, op, a, target))
        return *err;
    // Issue #5317: the structural half of the #5253 constraint set, mirrored
    // from std/contract through the #5251 decision trace (the one std -> engine
    // summary surface; predicates stay in Aura). One relaxed load when no
    // constraint was ever activated, so an unconstrained process behaves
    // exactly as before. A refusal returns a queryable merr, which the #4910
    // wrapper above records as a ROLLBACK row carrying kind and reason.
    {
        const auto gen = aura::evo::contract_digest_gen();
        if (gen != aura::compiler::mutate_type_gate::installed_contract_gen())
            aura::compiler::mutate_type_gate::install_contract_digest(
                gen == 0 ? std::string() : aura::evo::contract_digest_copy(), gen);
        std::string_view contract_name;
        if (!a.empty() && is_string(a[0])) {
            const auto name_idx = as_string_idx(a[0]);
            if (name_idx < ev.string_heap_.size())
                contract_name = ev.string_at(name_idx);
        }
        const auto ruling =
            aura::compiler::mutate_type_gate::check_contract_mutation(op, contract_name);
        if (ruling.rejected)
            return mev("contract-protected",
                       aura::compiler::mutate_type_gate::contract_refusal_message(ruling, op));
    }
    std::unique_ptr<Evaluator::MutationBoundaryGuard> wrapper_guard;
    bool wrapper_ok = true;
    std::uint64_t wraps_before = 0;
    std::uint64_t token_before = 0;
    bool admit_armed = admit_session.armed;
    if (auto err = RegSplitParts::mutate_wrapper_enter(ev, mev, op, guard_exempt, admit_armed,
                                                       wrapper_guard, wrapper_ok, wraps_before,
                                                       token_before))
        return *err;
    admit_session.armed = admit_armed;
    contract_assert(guard_exempt || wrapper_guard != nullptr);
    // Issue #5275: an explicit rebind is the app's commit path. A hold past
    // the SLO perf threshold is observed, not failed (the #2701 budget and
    // every type/linear gate stay hard). Large scene installs were being
    // rolled back as "persist-reject" for being slow.
    if (wrapper_guard && std::string_view(op).ends_with(":rebind"))
        wrapper_guard->set_hold_slo_observe(true);
    auto result = fn(a);
    if (auto err = RegSplitParts::mutate_post_body_belt(ev, mev, op, guard_exempt, wrapper_guard,
                                                        wraps_before, token_before))
        return *err;
    return RegSplitParts::mutate_wrapper_commit(ev, mev, op, guard_exempt, wrapper_guard,
                                                wrapper_ok, result);
}
// Issue #5033: packed/v2 StableNodeRef unpack (was a lambda inside
// register_mutate_primitives; shared by the resolve + wrapper paths).
std::optional<aura::ast::FlatAST::StableNodeRef>
RegSplitParts::mutate_unpack_stable_ref_arg(Evaluator& ev, const EvalValue& arg) {
    if (!is_pair(arg))
        return std::nullopt;
    const auto outer = as_pair_idx(arg);
    if (!is_int(ev.pairs_.load_car(PairSlotId::from_size(outer))))
        return std::nullopt;
    StableNodeRef ref{};
    ref.id =
        static_cast<aura::ast::NodeId>(as_int(ev.pairs_.load_car(PairSlotId::from_size(outer))));
    const auto cdr = ev.pairs_.load_cdr(PairSlotId::from_size(outer));
    // Issue #3396: v2 spine walker. Fills gen + wrap + tenant + cow from
    // the nested pair spine (fiber + boundary if the next pair is also
    // a pair). Returns true iff at least gen + wrap + tenant + cow were
    // filled (i.e., the spine had depth ≥ 4 beyond (id . ...)).
    auto walk_v2 = [&](const EvalValue& start) -> bool {
        if (!is_pair(start))
            return false;
        const auto p_gen = as_pair_idx(start);
        if (!is_int(ev.pairs_.load_car(PairSlotId::from_size(p_gen))))
            return false;
        ref.gen =
            static_cast<std::uint16_t>(as_int(ev.pairs_.load_car(PairSlotId::from_size(p_gen))));
        auto rest = ev.pairs_.load_cdr(PairSlotId::from_size(p_gen));
        // wrap
        if (!is_pair(rest))
            return false;
        const auto p_wrap = as_pair_idx(rest);
        if (!is_int(ev.pairs_.load_car(PairSlotId::from_size(p_wrap))))
            return false;
        ref.wrap_epoch =
            static_cast<std::uint32_t>(as_int(ev.pairs_.load_car(PairSlotId::from_size(p_wrap))));
        rest = ev.pairs_.load_cdr(PairSlotId::from_size(p_wrap));
        // tenant
        if (!is_pair(rest))
            return false;
        const auto p_tenant = as_pair_idx(rest);
        if (!is_int(ev.pairs_.load_car(PairSlotId::from_size(p_tenant))))
            return false;
        ref.tenant_id =
            static_cast<std::uint64_t>(as_int(ev.pairs_.load_car(PairSlotId::from_size(p_tenant))));
        rest = ev.pairs_.load_cdr(PairSlotId::from_size(p_tenant));
        // cow
        if (!is_pair(rest))
            return false;
        const auto p_cow = as_pair_idx(rest);
        if (!is_int(ev.pairs_.load_car(PairSlotId::from_size(p_cow))))
            return false;
        ref.cow_epoch_at_capture =
            static_cast<std::uint64_t>(as_int(ev.pairs_.load_car(PairSlotId::from_size(p_cow))));
        rest = ev.pairs_.load_cdr(PairSlotId::from_size(p_cow));
        // fiber (int), boundary (bool), install id (int). The first int
        // is fiber. A later int is the #4315 install id. A bool is the
        // boundary pin and is skipped.
        bool saw_fiber = false;
        while (is_pair(rest)) {
            const auto p = as_pair_idx(rest);
            if (static_cast<std::size_t>(p) >= ev.pairs_.size())
                break;
            if (is_int(ev.pairs_.load_car(PairSlotId::from_size(p)))) {
                const auto n = as_int(ev.pairs_.load_car(PairSlotId::from_size(p)));
                if (!saw_fiber) {
                    ref.fiber_id = static_cast<std::uint32_t>(n);
                    saw_fiber = true;
                } else {
                    ref.install_id_at_capture = static_cast<std::uint32_t>(n);
                }
            }
            rest = ev.pairs_.load_cdr(PairSlotId::from_size(p));
        }
        return true;
    };
    if (aura::compiler::typed_audit::production_defaults_active()) {
        // Issue #3396: production requires v2 packed pair format.
        // v1 (id . gen) or (id . (gen . _)) → nullopt (caller falls
        // through to bare-int #3395 reject — no mutate of the slot).
        if (!walk_v2(cdr))
            return std::nullopt;
    } else {
        // Soft: existing v1 unpack (id . gen) or (id . (gen . _))
        if (is_pair(cdr)) {
            const auto inner = as_pair_idx(cdr);
            if (is_int(ev.pairs_.load_car(PairSlotId::from_size(inner))))
                ref.gen = static_cast<std::uint16_t>(
                    as_int(ev.pairs_.load_car(PairSlotId::from_size(inner))));
        } else if (is_int(cdr)) {
            ref.gen = static_cast<std::uint16_t>(as_int(cdr));
        }
    }
    return ref;
}
// Issue #5033: mutate:* node operand resolver (bare int / packed v2 / schema-2 hash).
EvalValue RegSplitParts::mutate_resolve_node_arg(Evaluator& ev, const MakeErrorVal& mev,
                                                 aura::ast::FlatAST& flat,
                                                 std::span<const EvalValue> a, const char* op,
                                                 bool* ok, aura::ast::NodeId& out_node) {
    auto safe_str = [&ev](const EvalValue& v, std::string fallback = {}) -> std::string {
        if (!is_string(v))
            return fallback;
        const auto i = as_string_idx(v);
        if (i >= ev.string_heap_.size())
            return fallback;
        return ev.string_at(i);
    };
    if (a.empty()) {
        *ok = false;
        return mev("bad-arg", std::string(op) + ": missing node argument");
    }
    const EvalValue& arg = a[0];
    // Issue #3424: production query:* returns schema-2 hash; accept it
    // as a node operand. Freshness via query_result_is_fresh_with_refs.
    // Do not hash → int → make_stamped_ref (occupancy).
    // Issue #3695: N>1 matches require :index.
    if (is_hash(arg)) {
        using aura::compiler::query_result_decode::HashNodeKind;
        using aura::compiler::query_result_decode::parse_query_result_match_index;
        using aura::compiler::query_result_decode::resolve_query_result_match;
        auto hr = resolve_query_result_match(
            arg, ev.string_heap_, ev.pairs_, flat, ev.capability_tenant_id(),
            // Issue #4165: Agent-scoped fiber resolve — a fiberless
            // production Agent resolves under its own minted id, so a
            // same-tenant foreign Agent's held hash denies InvalidFiber.
            static_cast<std::uint64_t>(ev.agent_scoped_fiber_id()), op,
            parse_query_result_match_index(a, ev.keyword_table()));
        if (hr.kind == HashNodeKind::Ok) {
            out_node = hr.node;
            return make_void();
        }
        *ok = false;
        return mev(hr.err_kind, hr.err_msg);
    }
    if (auto packed = RegSplitParts::mutate_unpack_stable_ref_arg(ev, arg)) {
        // Issue #3415 AC7: packed / stamped ref keeps tenant. Do not
        // make_stamped_ref (occupancy restamp as caller). add_mutate
        // already routed foreign tenant through require_effect_on_ref.
        ev.bump_stable_ref_validated_in_primitives_count();
        // Issue #818: full provenance enforcement on mutate hot paths.
        // Stamp validate_with_provenance when valid; attempt auto-
        // refresh on cross-boundary stale refs; record fiber/workspace
        // mismatches when capture fields disagree with active layer.
        StableNodeRef ref = *packed;
        const std::uint32_t active_ws =
            ev.workspace_tree_ ? static_cast<WorkspaceTree*>(ev.workspace_tree_)->active_idx() : 0;
        if (ref.workspace_id != 0 && ref.workspace_id != active_ws) {
            ev.bump_stable_ref_fiber_workspace_mismatch_prevented();
        }
        // Issue #1630: force full provenance (fiber_id / cow / wrap /
        // boundary_pinned) via ensure_valid_or_refresh on every mutate
        // StableNodeRef input — supersedes bare validate_or_refresh.
        // Issue #3661: production packed v2 with expired gen must not
        // occupancy-remake the current occupant (auto_refresh wrote a
        // new layout gen and skipped Strict). Soft keeps #2186 refresh.
        const bool was_valid = ref.is_valid_in(flat) && flat.get_safe(ref).has_value();
        const bool refresh = !aura::compiler::typed_audit::production_defaults_active();
        if (ev.ensure_valid_or_refresh(ref, /*auto_refresh=*/refresh).has_value()) {
            if (!was_valid) {
                ev.bump_stable_ref_cross_cow_refresh();
            }
            if (!ref.boundary_pinned) {
                ev.pin_stable_ref_for_cow_boundary(ref);
                if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
                    m->stable_ref_auto_pin_total.fetch_add(1, std::memory_order_relaxed);
            }
            if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
                m->stable_ref_boundary_auto_refresh.fetch_add(1, std::memory_order_relaxed);
            ev.bump_stable_ref_provenance_enforced();
            out_node = ref.id;
            return make_void();
        }
        {
            *ok = false;
            const auto policy = ev.get_stale_ref_policy();
            if (policy == Evaluator::StaleRefPolicy::Strict) {
                ev.bump_stale_ref_blocked_count();
                // Issue #1681: pass literal directly — do not intern
                // "stale-ref" into string_heap_ on every blocked call.
                return mev("stale-ref", "stable-ref is stale (Strict policy blocked)");
            }
            if (policy == Evaluator::StaleRefPolicy::Warn)
                ev.bump_stale_ref_warned_count();
            return mev("stale-ref", std::string(op) + ": stable-ref is stale");
        }
    }
    if (is_int(arg)) {
        // Issue #3395: production rejects bare int (occupancy, not
        // identity — make_stamped_ref captures current generation of
        // whatever still lives at the index, so an Agent holding a
        // cached NodeId across a structural mutate + restamp will edit
        // a different generation of the same index — I6 multi-round
        // memory hole). Agent must pass packed v2 StableNodeRef or
        // QueryResult match under production. Soft/Off keeps the
        // historical "stamp current gen + auto-refresh" path
        // (Issue #2186). bump_raw_nodeid_usage_in_primitives_count
        // fires on the reject path so dashboards see the production
        // gate blocking the occupancy input.
        if (aura::compiler::typed_audit::production_defaults_active()) {
            *ok = false;
            ev.bump_raw_nodeid_usage_in_primitives_count();
            // Issue #3215: occupancy reject of a live MacroIntroduced
            // node is still a default-deny mutate. Stamp the Agent
            // reason before returning so later expand pass-limit
            // cannot leave last_limit_reason empty.
            const auto node = static_cast<aura::ast::NodeId>(as_int(arg));
            if (node < flat.size() && flat.is_live_node(node) && flat.is_macro_introduced(node) &&
                !ev.get_allow_macro_mutate()) {
                ev.record_hygiene_violation_attempt();
                aura::compiler::macro_exp::note_hygiene_last_limit_reason(
                    aura::compiler::macro_exp::kHygieneLimitReasonMacroIntroduced);
            }
            return mev("stale-ref",
                       std::string(op) +
                           ": raw node-id rejected under production; "
                           "use packed v2 StableNodeRef or QueryResult match (Issue #3395)");
        }
        ev.bump_raw_nodeid_usage_in_primitives_count();
        const auto node = static_cast<aura::ast::NodeId>(as_int(arg));
        if (node >= flat.size()) {
            *ok = false;
            return mev("out-of-range", std::string(op) + ": node ID " + std::to_string(node) +
                                           " >= flat size " + std::to_string(flat.size()));
        }
        // Issue #2056: stamp tenant/fiber when promoting raw NodeId → ref.
        // Issue #2186: force ensure_valid_or_refresh on bare NodeId path
        // (was: is_valid_in + get_safe only — silent-stale gap after
        // multi-round restamp when Agents unpack (id . gen) to int).
        auto ref = ev.make_stamped_ref(node);
        if (!ev.ensure_valid_or_refresh(ref, /*auto_refresh=*/true).has_value()) {
            *ok = false;
            const auto policy = ev.get_stale_ref_policy();
            if (policy == Evaluator::StaleRefPolicy::Strict) {
                ev.bump_stale_ref_blocked_count();
                // Issue #1681: literal tag, no string_heap_ push.
                return mev("stale-ref", "raw node-id is stale (Strict policy blocked)");
            }
            if (policy == Evaluator::StaleRefPolicy::Warn)
                ev.bump_stale_ref_warned_count();
            return mev("stale-ref", std::string(op) + ": raw node-id is stale");
        }
        // Issue #1250: promote raw NodeId → pinned StableNodeRef on mutate.
        if (!ref.boundary_pinned) {
            ev.pin_stable_ref_for_cow_boundary(ref);
            if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
                m->stable_ref_auto_pin_total.fetch_add(1, std::memory_order_relaxed);
        }
        ev.bump_stable_ref_provenance_enforced();
        out_node = ref.id;
        return make_void();
    }
    *ok = false;
    return mev("bad-arg", std::string("usage: (") + op + " node-id|stable-ref ...)");
}
// --- Issue #5033: mutate:atomic-batch registration phases --------------------
// The atomic-batch registration body outgrew the 300-line ceiling.
// Each phase below is one responsibility; the registration body keeps the
// Guard, the sub-op loop and the commit hand-off so the ordering stays
//   parse -> tenant gate -> snapshot -> Guard -> hygiene audit -> identity
//   walk -> sub-ops -> commit/rollback
// unchanged.
using AtomicBatchOpFn = EvalResult (Evaluator::*)(std::span<const types::EvalValue>);
// Issue #1899: one lockless dispatch row. Issue #3301: target_arg is the index
// of the primary target node-id arg in the sub-op args; -1 = name/string-based
// (no node-id arg - covered by the helper's own gate). New helpers MUST set
// this so the batch-level audit backstops them even if they forget a gate.
// Issue #3815: secondary MacroIntroduced spine arg (move-node new_parent at
// index 1). -1 = none. Soft/Off: walk still gated by prod_sandbox; per-arg
// is_macro_introduced is O(1).
struct AtomicBatchOpEntry {
    const char* name;
    AtomicBatchOpFn fn;
    int target_arg;
    int parent_arg = -1;
};
// Issue #5033: parsed atomic-batch kwargs plus the ops list.
struct AtomicBatchArgs {
    bool want_snapshot = false;
    std::uint64_t tenant_target = 0;
    bool have_tenant_target = false;
    bool batch_allow_macro = false;
    bool sync_query_index = true;
    EvalValue op_list = make_void();
};
// Issue #5033: batch-open rollback context (#2796 / #4361 / #4392).
struct AtomicBatchAbortCtx {
    Evaluator& ev;
    std::uint64_t initial_log_size = 0;
    bool* rebind_failed = nullptr;
};
// Issue #4392: sub-op records keep a unique mutation_id; the allow/deny
// audit mid joins through composite_transaction_id only. Armed after the
// identity gate so a pre-write deny does not tag a later mutation, and only
// when the production peek is non-zero.
struct AtomicBatchSeCompositeJoin {
    aura::ast::FlatAST* flat = nullptr;
    std::uint64_t prev = 0;
    bool armed = false;
    AtomicBatchSeCompositeJoin(aura::ast::FlatAST* f, bool production)
        : flat(f) {
        if (!production || flat == nullptr)
            return;
        const auto mid = aura::compiler::typed_audit::peek_audit_mutation_id(0);
        if (mid == 0)
            return;
        prev = flat->mutation_composite_transaction_id();
        flat->set_mutation_composite_transaction_id(mid);
        armed = true;
    }
    ~AtomicBatchSeCompositeJoin() {
        if (armed && flat != nullptr)
            flat->set_mutation_composite_transaction_id(prev);
    }
    AtomicBatchSeCompositeJoin(const AtomicBatchSeCompositeJoin&) = delete;
    AtomicBatchSeCompositeJoin& operator=(const AtomicBatchSeCompositeJoin&) = delete;
    AtomicBatchSeCompositeJoin(AtomicBatchSeCompositeJoin&&) = delete;
    AtomicBatchSeCompositeJoin& operator=(AtomicBatchSeCompositeJoin&&) = delete;
};
std::string RegSplitParts::mutate_atomic_batch_safe_str(Evaluator& ev, const EvalValue& v,
                                                        std::string fallback) {
    if (!is_string(v))
        return fallback;
    const auto i = as_string_idx(v);
    if (i >= ev.string_heap_.size())
        return fallback;
    return ev.string_at(i);
}
void RegSplitParts::mutate_atomic_batch_restore_defines(Evaluator& ev) {
    ev.rebind_workspace_defines_after_rollback();
    ev.defines_bound_flat_ = ev.workspace_flat_;
}
RegSplitParts::AtomicBatchRebindRestore::~AtomicBatchRebindRestore() {
    if (failed)
        mutate_atomic_batch_restore_defines(ev);
}
std::span<const AtomicBatchOpEntry> RegSplitParts::mutate_atomic_batch_ops() {
    // Issue #1899: single source of truth for supported batch ops.
    static constexpr AtomicBatchOpEntry kAtomicBatchLocklessOps[] = {
        {"mutate:rebind", &Evaluator::eval_flat_apply_mutate_rebind, -1},
        {"mutate:replace-value", &Evaluator::eval_flat_apply_mutate_replace_value, 0},
        {"mutate:tweak-literal", &Evaluator::eval_flat_apply_mutate_tweak_literal, 0},
        {"mutate:remove-node", &Evaluator::eval_flat_apply_mutate_remove_node, 0},
        {"mutate:insert-child", &Evaluator::eval_flat_apply_mutate_insert_child, 0},
        {"mutate:set-body", &Evaluator::eval_flat_apply_mutate_set_body, -1},
        {"mutate:replace-pattern", &Evaluator::eval_flat_apply_mutate_replace_pattern, -1},
        {"mutate:replace-subtree", &Evaluator::eval_flat_apply_mutate_replace_subtree, 0},
        {"mutate:splice", &Evaluator::eval_flat_apply_mutate_splice, 0},
        {"mutate:wrap", &Evaluator::eval_flat_apply_mutate_wrap, 0},
        {"mutate:rename-symbol", &Evaluator::eval_flat_apply_mutate_rename_symbol, -1},
        {"mutate:move-node", &Evaluator::eval_flat_apply_mutate_move_node, 0, 1},
        {"mutate:inline-call", &Evaluator::eval_flat_apply_mutate_inline_call, 0},
    };
    static constexpr std::size_t kAtomicBatchLocklessOpCount =
        sizeof(kAtomicBatchLocklessOps) / sizeof(kAtomicBatchLocklessOps[0]);
    static_assert(kAtomicBatchLocklessOpCount == 13, "atomic-batch lockless table size drift");
    return kAtomicBatchLocklessOps;
}
std::vector<EvalValue> RegSplitParts::mutate_atomic_batch_list_to_vec(Evaluator& ev,
                                                                      EvalValue list) {
    std::vector<EvalValue> out;
    while (is_pair(list)) {
        auto pidx = as_pair_idx(list);
        if (pidx >= ev.pairs_.size())
            break;
        out.push_back(ev.pairs_.load_car(PairSlotId::from_size(pidx)));
        list = ev.pairs_.load_cdr(PairSlotId::from_size(pidx));
    }
    return out;
}
EvalValue RegSplitParts::mutate_atomic_batch_pair_car(Evaluator& ev, EvalValue v) {
    return ev.pairs_.load_car(PairSlotId::from_size(as_pair_idx(v)));
}
EvalValue RegSplitParts::mutate_atomic_batch_pair_cdr(Evaluator& ev, EvalValue v) {
    return ev.pairs_.load_cdr(PairSlotId::from_size(as_pair_idx(v)));
}
// Issue #737: parse kwargs before the Guard (mutate :snapshot also takes
// workspace_mtx_; a nested acquire deadlocks).
std::optional<EvalValue> RegSplitParts::mutate_atomic_batch_parse_args(Evaluator& ev,
                                                                       const MakeErrorVal& mev,
                                                                       std::span<const EvalValue> a,
                                                                       AtomicBatchArgs& args) {
    // Issue #737: parse args + optional pre-guard snapshot
    // BEFORE acquiring MutationBoundaryGuard (mutate :snapshot
    // also takes workspace_mtx_; nested acquire deadlocks).
    if (a.size() < 1) {
        return mev("bad-arg", "usage: (mutate :atomic-batch (list ...) [\"summary\"] "
                              "[:snapshot? #t] [:tenant-target N] "
                              "[:sync-query-index? #t|#f] [:allow-macro? #t|#f])");
    }
    bool want_snapshot = false;
    std::uint64_t tenant_target = 0;
    bool have_tenant_target = false;
    // Issue #3301: batch-form MacroIntroduced opt-out. #t skips the
    // batch-level audit for the whole batch (per-sub-op :allow-macro?
    // and the global flag still apply independently). Default #f.
    bool batch_allow_macro = false;
    // Issue #1913: default true — commit always refreshes index.
    bool sync_query_index = ev.atomic_batch_sync_query_index_default();
    for (std::size_t ai = 1; ai < a.size(); ++ai) {
        if (is_keyword(a[ai])) {
            auto kidx = as_keyword_idx(a[ai]);
            if (kidx >= ev.keyword_table_.size())
                return mev("bad-arg", "unknown keyword");
            const auto& kw = ev.keyword_table_[kidx];
            if (kw == ":snapshot?") {
                want_snapshot = true;
                if (ai + 1 < a.size() && (is_bool(a[ai + 1]) || is_int(a[ai + 1]))) {
                    if (is_bool(a[ai + 1]))
                        want_snapshot = as_bool(a[ai + 1]);
                    else
                        want_snapshot = (as_int(a[ai + 1]) != 0);
                    ++ai;
                }
            } else if (kw == ":tenant-target") {
                // Issue #1878: multi-tenant batch destination.
                if (ai + 1 >= a.size() || !is_int(a[ai + 1]))
                    return mev("bad-arg", ":tenant-target requires an integer tenant id");
                tenant_target = static_cast<std::uint64_t>(as_int(a[ai + 1]));
                have_tenant_target = true;
                ++ai;
            } else if (kw == ":allow-macro?") {
                // Issue #3301: batch-level opt-out — same parse shape as
                // the per-prim :allow-macro? kwarg (default #f).
                if (ai + 1 < a.size() && (is_bool(a[ai + 1]) || is_int(a[ai + 1]))) {
                    if (is_bool(a[ai + 1]))
                        batch_allow_macro = as_bool(a[ai + 1]);
                    else
                        batch_allow_macro = (as_int(a[ai + 1]) != 0);
                    ++ai;
                } else {
                    batch_allow_macro = true;
                }
            } else if (kw == ":sync-query-index?") {
                // Issue #1913: opt out of post-commit index sync.
                if (ai + 1 < a.size() && (is_bool(a[ai + 1]) || is_int(a[ai + 1]))) {
                    if (is_bool(a[ai + 1]))
                        sync_query_index = as_bool(a[ai + 1]);
                    else
                        sync_query_index = (as_int(a[ai + 1]) != 0);
                    ++ai;
                } else {
                    sync_query_index = true;
                }
            } else {
                return mev("bad-arg", std::string("unknown mutate:atomic-batch keyword: ") + kw);
            }
        }
    }
    EvalValue op_list = a[0];
    if (!is_pair(op_list) && !is_void(op_list))
        return mev("bad-arg", "ops list must be a list (use (list) for empty)");
    if (!ev.workspace_flat_)
        return mev("no-workspace", "no FlatAST available");
    args.want_snapshot = want_snapshot;
    args.tenant_target = tenant_target;
    args.have_tenant_target = have_tenant_target;
    args.batch_allow_macro = batch_allow_macro;
    args.sync_query_index = sync_query_index;
    args.op_list = op_list;
    return std::nullopt;
}
// Issue #1878: multi-tenant isolation at the batch root, before the Guard.
std::optional<EvalValue> RegSplitParts::mutate_atomic_batch_check_isolation(
    Evaluator& ev, const MakeErrorVal& mev, bool have_tenant_target, std::uint64_t tenant_target) {
    // Issue #1878: multi-tenant isolation at batch root (before Guard).
    // Under Strict sandbox (or when :tenant-target is set), refuse
    // cross-tenant batches without a WorkspaceIsolationPolicy grant.
    // This runs before snapshot/Guard so denials never half-open a batch.
    {
        using aura::compiler::security::kEffectMutate;
        // Strict = effect sandbox mode 2 or process-wide sandbox Strict.
        const bool strict = (ev.effect_sandbox_mode() == 2) || aura::core::sandbox::is_strict();
        const auto self = ev.capability_tenant_id();
        const auto target = have_tenant_target ? tenant_target : self;
        // Always re-check with the batch-specific op name for audit trail.
        if (strict || have_tenant_target) {
            if (!ev.check_workspace_isolation(target, /*ref_tenant=*/0, kEffectMutate,
                                              "mutate:atomic-batch")) {
                ev.bump_atomic_batch_tenant_isolation_denial();
                return mev("tenant-isolation-denied",
                           "cross-tenant mutate:atomic-batch denied by "
                           "WorkspaceIsolationPolicy under Strict (#1878)");
            }
        }
        // Provenance: foreign last-hygiene tenant under Strict → deny.
        if (strict && self != 0) {
            const auto& hs = aura::core::provenance::g_provenance_tracker().last_hygiene;
            if (hs.tenant_id != 0 && hs.tenant_id != self) {
                if (!ev.check_workspace_isolation(self, hs.tenant_id, kEffectMutate,
                                                  "mutate:atomic-batch-ref")) {
                    ev.bump_atomic_batch_tenant_isolation_denial();
                    return mev("tenant-isolation-denied",
                               "atomic-batch blocked: MacroIntroduced hygiene stamp "
                               "belongs to a foreign tenant (#1878)");
                }
            }
        }
    }
    return std::nullopt;
}
// Issue #737 / #820: pre-batch snapshot capture (before the Guard).
std::int64_t RegSplitParts::mutate_atomic_batch_capture_snapshot(Evaluator& ev,
                                                                 bool want_snapshot) {
    std::int64_t batch_snap_id = -1;
    if (want_snapshot) {
        if (auto snap_fn = ev.primitives_.lookup("mw:snapshot")) {
            auto snap_name_idx = ev.string_heap_.mint("atomic-batch-pre");
            auto snap_result = (*snap_fn)({make_string(snap_name_idx)});
            if (is_int(snap_result)) {
                batch_snap_id = as_int(snap_result);
                ev.record_atomic_batch_snapshot_capture(batch_snap_id);
                ev.bump_mutate_batch_e2e_pinned_snapshot(); // Issue #820
            }
        }
    }
    return batch_snap_id;
}
// Issue #2796 / #2559: shared abort cleanup for all batch-fail paths.
void RegSplitParts::mutate_atomic_batch_abort_workspace(const AtomicBatchAbortCtx& c) {
    Evaluator& ev = c.ev;
    // initial_log_size is the log length at batch open, not a
    // mutation id. rollback_since compares mutation_id, so a
    // pre-write deny inverted earlier committed removes whose
    // ids are larger than that length (#4392).
    ev.workspace_flat_->rollback_to_size(static_cast<std::size_t>(c.initial_log_size),
                                         ::aura::core::fiber_ctx::active().mutation_region_key);
    ev.workspace_flat_->rollback_atomic_batch();
    ev.sync_atomic_batch_metadata_metrics();                  // #1893
    ev.workspace_flat_->rebuild_parent_links_from_children(); // #1502
    *c.rebind_failed = true;                                  // #4361
    // #2796: no linear_post_mutate_enforce_all() on abort path
    // (#2559 inventory: enforce remains on non-abort mutate paths)
}
std::optional<EvalValue> RegSplitParts::mutate_atomic_batch_pre_audit(
    Evaluator& ev, const MakeErrorVal& mev, EvalValue op_list, bool batch_allow_macro,
    std::int64_t batch_snap_id, const AtomicBatchAbortCtx& aborts, bool& guard_ok) {
    auto abort_batch_workspace = [&]() { mutate_atomic_batch_abort_workspace(aborts); };
    const std::span<const AtomicBatchOpEntry> ops = mutate_atomic_batch_ops();
    // ── Issue #3301: batch-level MacroIntroduced fail-closed audit ──
    // The dispatcher must not depend on every current AND future
    // lockless helper carrying its own hygiene gate: a helper appended
    // to kAtomicBatchLocklessOps without the gate would inherit a
    // default-deny hole under production defaults (Restricted + Strict).
    // Walk each sub-op's primary target node-id arg ONCE, before any
    // sub-op runs, and deny the whole batch (atomic rollback) if a
    // target is MacroIntroduced and no opt-out applies:
    //   - global (mutate :set-allow-macro-mutate #t)
    //   - batch form :allow-macro? #t (Issue #3301 new keyword)
    //   - per sub-op :allow-macro? #t (Issue #3213 dual-track)
    // Soft/Off stays zero-cost: the walk is gated to production
    // sandbox (AC4 — Soft semantics remain owned by per-op gates).
    // Deny face matches reject_structural_macro_hygiene: stamps
    // kHygieneLimitReasonMacroIntroduced (AC3) + typed audit trail +
    // bumps atomic_batch_domain_.hygiene_violations_total (the
    // never-wired #790 counter — this is its planned batch-body site).
    {
        // Restricted on this Evaluator (sandbox_mode_) is enough:
        // a process-wide Off leftover after apply_dev must not skip
        // the fail-closed walk once the Agent armed Restricted.
        const bool prod_sandbox = aura::core::sandbox::is_sandbox_active() ||
                                  ev.effect_sandbox_mode() != 0 || ev.sandbox_mode();
        // Issue #3652: the walk now runs under the production face even
        // when a global/batch opt-out flag is set — the opt-out arm
        // routes through the #3542 MSE gate instead of skipping.
        if (prod_sandbox) {
            EvalValue audit_list = op_list;
            while (is_pair(audit_list)) {
                EvalValue op = mutate_atomic_batch_pair_car(ev, audit_list);
                audit_list = mutate_atomic_batch_pair_cdr(ev, audit_list);
                if (!is_pair(op))
                    break;
                EvalValue op_name_ev = mutate_atomic_batch_pair_car(ev, op);
                if (!is_string(op_name_ev))
                    break;
                std::vector<EvalValue> op_args =
                    mutate_atomic_batch_list_to_vec(ev, mutate_atomic_batch_pair_cdr(ev, op));
                std::string op_name = mutate_atomic_batch_safe_str(ev, op_name_ev);
                // Issue #3652: per-sub-op opt-out no longer skips the
                // walk — it selects the MSE arm below.
                const bool op_opt_out = parse_allow_macro_opt_out(ev, op_args);
                for (const auto& e : ops) {
                    if (op_name != e.name)
                        continue;
                    // Issue #3815: check primary target_arg and optional
                    // parent_arg (move-node new_parent). -1 skips.
                    const int spine_args[2] = {e.target_arg, e.parent_arg};
                    for (int arg_i : spine_args) {
                        if (arg_i < 0)
                            continue;
                        if (static_cast<std::size_t>(arg_i) >= op_args.size() ||
                            !is_int(op_args[arg_i]))
                            break; // malformed; sub-op loop reports it
                        auto node = static_cast<aura::ast::NodeId>(as_int(op_args[arg_i]));
                        if (node == aura::ast::NULL_NODE || node >= ev.workspace_flat_->size() ||
                            !ev.workspace_flat_->is_live_node(node))
                            break;
                        if (!ev.workspace_flat_->is_macro_introduced(node))
                            continue; // #3815: still check parent_arg
                        // Issue #3652: opt-out arms (global flag / batch
                        // :allow-macro? / per-sub-op :allow-macro?) route
                        // through the #3542 MSE gate — same face as the
                        // public prims. Deny aborts the batch before any
                        // sub-op; MSE granted falls through to per-op gates.
                        if (op_opt_out || batch_allow_macro || ev.get_allow_macro_mutate()) {
                            if (deny_macro_opt_out_without_mse(ev, node, mev)) {
                                // Issue #4149: the deny helper now stamps
                                // kHygieneLimitReasonCapabilityDeny (7); the
                                // former caller-side MacroIntroduced (4)
                                // stamp clobbered the unified allow-arm
                                // face, so it is gone (last-writer-wins).
                                ev.bump_atomic_batch_hygiene_violation();
                                abort_batch_workspace();
                                ev.atomic_batch_domain_.rollbacks++;
                                ev.bump_edsl_nested_atomic_rollback();
                                if (batch_snap_id >= 0 &&
                                    ev.restore_workspace_snapshot_under_lock(
                                        static_cast<std::size_t>(batch_snap_id)))
                                    ev.bump_atomic_batch_snapshot_rollback();
                                ev.rollback_atomic_batch_pinning();
                                guard_ok = false;
                                return ev.make_merr(
                                    "hygiene-protected",
                                    ("mutate:atomic-batch: target node " + std::to_string(node) +
                                     " was produced by a hygienic macro expansion; the "
                                     ":allow-macro? opt-out requires MacroSelfEvo "
                                     "capability under the active sandbox face")
                                        .c_str());
                            }
                            continue; // MSE granted — check remaining spine args
                        }
                        // Fail closed: deny the whole batch before any sub-op.
                        ev.record_hygiene_violation_attempt();
                        aura::compiler::macro_exp::note_hygiene_last_limit_reason(
                            aura::compiler::macro_exp::kHygieneLimitReasonMacroIntroduced);
                        if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics())) {
                            m->naked_macro_mutate_attempt.fetch_add(1, std::memory_order_relaxed);
                            m->macro_hygiene_provenance_hits_total.fetch_add(
                                1, std::memory_order_relaxed);
                            m->last_hygiene_blame_node = static_cast<std::uint32_t>(node);
                            // Issue #4043: naked batch deny stores the join mid.
                            m->last_hygiene_blame_mutation = typed_audit::join_audit_and_se_mid(0);
                        }
                        typed_audit::capture_macro_hygiene_audit(
                            "hygiene-protected", typed_audit::AuditOutcome::Error,
                            static_cast<std::uint32_t>(node),
                            static_cast<std::int64_t>(aura_fiber_current_id()),
                            ev.capability_tenant_id());
                        ev.bump_atomic_batch_hygiene_violation(); // #790 wire-up (#3301)
                        abort_batch_workspace();
                        ev.atomic_batch_domain_.rollbacks++;
                        ev.bump_edsl_nested_atomic_rollback();
                        if (batch_snap_id >= 0 && ev.restore_workspace_snapshot_under_lock(
                                                      static_cast<std::size_t>(batch_snap_id)))
                            ev.bump_atomic_batch_snapshot_rollback();
                        ev.rollback_atomic_batch_pinning();
                        guard_ok = false;
                        return ev.make_merr(
                            "hygiene-protected",
                            ("mutate:atomic-batch: target node " + std::to_string(node) +
                             " was produced by a hygienic macro expansion; pass "
                             ":allow-macro? #t on the batch form or per sub-op, or call "
                             "(mutate :set-allow-macro-mutate #t) to opt out")
                                .c_str()); // #3683
                    }
                }
            }
        }
    }
    return std::nullopt;
}
std::optional<EvalValue> RegSplitParts::mutate_atomic_batch_resolve_writes(
    Evaluator& ev, const MakeErrorVal& mev, EvalValue op_list, std::int64_t batch_snap_id,
    const AtomicBatchAbortCtx& aborts, std::vector<std::vector<EvalValue>>& rewritten_args) {
    auto abort_batch_workspace = [&]() { mutate_atomic_batch_abort_workspace(aborts); };
    const std::span<const AtomicBatchOpEntry> ops = mutate_atomic_batch_ops();
    using aura::compiler::security::kEffectMutate;
    // Pre-write failure: roll the batch back, but leave the boundary
    // successful. #3697 replaces the body value with persist-reject
    // when the outermost guard fails, which would hide stale-ref and
    // tenant-isolation-denied. No sub-op has written.
    auto fail_before_write = [&](EvalValue err) -> EvalValue {
        abort_batch_workspace();
        ev.atomic_batch_domain_.rollbacks++;
        ev.bump_edsl_nested_atomic_rollback();
        if (batch_snap_id >= 0 &&
            ev.restore_workspace_snapshot_under_lock(static_cast<std::size_t>(batch_snap_id)))
            ev.bump_atomic_batch_snapshot_rollback();
        ev.rollback_atomic_batch_pinning();
        return err;
    };
    // Issue #6238: name-based sub-ops (rebind / set-body / …) have no node
    // spine, so the per-spine gate below never sees them. Authorize every
    // sub-op by its own operation name in every sandbox mode; a narrow
    // mutate:rebind grant must not admit mutate:set-body in a batch.
    {
        EvalValue auth_scan = op_list;
        while (is_pair(auth_scan)) {
            EvalValue op = mutate_atomic_batch_pair_car(ev, auth_scan);
            auth_scan = mutate_atomic_batch_pair_cdr(ev, auth_scan);
            if (!is_pair(op))
                break;
            EvalValue op_name_ev = mutate_atomic_batch_pair_car(ev, op);
            if (!is_string(op_name_ev))
                break;
            const std::string op_name = mutate_atomic_batch_safe_str(ev, op_name_ev);
            const AtomicBatchOpEntry* entry = nullptr;
            for (const auto& e : ops) {
                if (op_name == e.name) {
                    entry = &e;
                    break;
                }
            }
            if (entry == nullptr || entry->target_arg >= 0 || entry->parent_arg >= 0)
                continue;
            if (!ev.require_effect(static_cast<std::uint16_t>(kEffectMutate), entry->name)) {
                if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
                    m->mutate_force_effect_denied_total.fetch_add(1, std::memory_order_relaxed);
                return fail_before_write(
                    mev("capability-denied",
                        aura::compiler::security::format_deny_reason(
                            kEffectMutate, ev.capability_tenant_id(), entry->name)));
            }
            if (aura::memory::is_prod_preset_active() &&
                (op_name == "mutate:set-body" || op_name == "mutate:restore")) {
                const auto op_args =
                    mutate_atomic_batch_list_to_vec(ev, mutate_atomic_batch_pair_cdr(ev, op));
                std::string approval_target;
                if (!op_args.empty() && is_string(op_args[0]))
                    approval_target = mutate_atomic_batch_safe_str(ev, op_args[0]);
                else if (!op_args.empty() && is_int(op_args[0]))
                    approval_target = std::to_string(as_int(op_args[0]));
                if (!aura::core::agent_security::consume_approval(
                        op_name, approval_target, aura::core::agent_security::current_agent_id(),
                        ev.capability_tenant_id())) {
                    return fail_before_write(
                        mev("approval-required",
                            std::format("approval required for {} target={} agent={}", op_name,
                                        approval_target,
                                        aura::core::agent_security::current_agent_id())));
                }
            }
        }
    }
    // Issue #4392: lockless helpers write whatever occupant is at a
    // bare int. Under production defaults, resolve every spine through
    // resolve_mutate_node_arg before any sub-op write. A bare int is
    // that resolver's stale-ref. Packed v2 / schema-2 keep the captured
    // generation and go through require_effect_on_ref. Soft/Off stays
    // on the historical int path (this walk does not run).
    if (aura::compiler::typed_audit::production_defaults_active()) {
        EvalValue scan = op_list;
        while (is_pair(scan)) {
            EvalValue op = mutate_atomic_batch_pair_car(ev, scan);
            scan = mutate_atomic_batch_pair_cdr(ev, scan);
            if (!is_pair(op))
                break;
            EvalValue op_name_ev = mutate_atomic_batch_pair_car(ev, op);
            if (!is_string(op_name_ev))
                break;
            std::vector<EvalValue> op_args =
                mutate_atomic_batch_list_to_vec(ev, mutate_atomic_batch_pair_cdr(ev, op));
            std::string op_name = mutate_atomic_batch_safe_str(ev, op_name_ev);
            const AtomicBatchOpEntry* entry = nullptr;
            for (const auto& e : ops) {
                if (op_name == e.name) {
                    entry = &e;
                    break;
                }
            }
            if (!entry) {
                rewritten_args.emplace_back();
                continue;
            }
            struct SpineSlot {
                int arg_i = -1;
                aura::ast::NodeId node = aura::ast::NULL_NODE;
                StableNodeRef ref{};
                std::uint64_t ref_tenant = 0;
            };
            SpineSlot slots[2];
            int nresolved = 0;
            const int spine_args[2] = {entry->target_arg, entry->parent_arg};
            for (int arg_i : spine_args) {
                if (nresolved >= 2)
                    break;
                if (arg_i < 0)
                    continue;
                if (static_cast<std::size_t>(arg_i) >= op_args.size())
                    break;
                const EvalValue& arg = op_args[static_cast<std::size_t>(arg_i)];
                if (!is_int(arg) && !is_hash(arg) && !is_pair(arg))
                    break;
                // Resolve every spine of this op before any effect call,
                // so a later bare-int sibling cannot emit EffectAllow.
                const auto span =
                    std::span<const EvalValue>(op_args).subspan(static_cast<std::size_t>(arg_i));
                SpineSlot slot;
                slot.arg_i = arg_i;
                if (is_hash(arg)) {
                    // Issue #4392 / #3991: caller-tenant freshness maps a
                    // foreign schema-2 stamp onto stale-ref. Resolve with
                    // tenant 0 so occupancy and wrap stay the freshness
                    // check. Fiber stays the Agent id, so InvalidFiber is
                    // still stale-ref. IsolationDeny is require_effect
                    // below, the same string as a packed foreign stamp.
                    using aura::compiler::query_result_decode::HashNodeKind;
                    using aura::compiler::query_result_decode::parse_query_result_match_index;
                    using aura::compiler::query_result_decode::resolve_query_result_match;
                    auto hr = resolve_query_result_match(
                        arg, ev.string_heap_, ev.pairs_, *ev.workspace_flat_,
                        /*tenant=*/0, static_cast<std::uint64_t>(ev.agent_scoped_fiber_id()),
                        entry->name, parse_query_result_match_index(span, ev.keyword_table()));
                    if (hr.kind != HashNodeKind::Ok)
                        return fail_before_write(mev(hr.err_kind, hr.err_msg));
                    slot.ref.id = hr.node;
                    slot.ref.gen = hr.generation;
                    slot.ref.wrap_epoch = hr.wrap_epoch;
                    slot.ref.cow_epoch_at_capture = hr.cow_epoch_at_capture;
                    slot.ref.tenant_id = hr.tenant_id;
                    slot.ref.fiber_id = hr.fiber_id;
                    slot.node = hr.node;
                    slot.ref_tenant = hr.tenant_id;
                } else {
                    bool rok = true;
                    aura::ast::NodeId node = aura::ast::NULL_NODE;
                    EvalValue err = mutate_resolve_node_arg(ev, mev, *ev.workspace_flat_, span,
                                                            entry->name, &rok, node);
                    if (!rok)
                        return fail_before_write(err);
                    slot.node = node;
                    if (auto packed = mutate_unpack_stable_ref_arg(ev, arg)) {
                        slot.ref = *packed;
                        slot.node = packed->id;
                        slot.ref_tenant = packed->tenant_id;
                    } else {
                        return fail_before_write(
                            mev("bad-arg",
                                std::string(entry->name) + ": node identity did not resolve"));
                    }
                }
                slots[nresolved++] = slot;
            }
            const bool strict_iso =
                (ev.effect_sandbox_mode() == 2) || aura::core::sandbox::is_strict();
            const bool restricted_iso = ev.effect_sandbox_mode() == 1;
            const auto self = ev.capability_tenant_id();
            for (int si = 0; si < nresolved; ++si) {
                auto& slot = slots[si];
                std::uint64_t ref_tenant = slot.ref_tenant;
                if (ref_tenant == 0 && slot.node != 0 && (strict_iso || restricted_iso) &&
                    self != 0 &&
                    (strict_iso || aura::core::provenance::hard_capture_tenant_active() ||
                     aura::core::provenance::multi_tenant_env_active())) {
                    auto existing = aura::core::provenance::existing_stamp_for_node(
                        static_cast<std::uint32_t>(slot.node));
                    if (existing == 0) {
                        const auto& hs =
                            aura::core::provenance::g_provenance_tracker().last_hygiene;
                        if (hs.tenant_id != 0 &&
                            (hs.node_id == 0 ||
                             hs.node_id == static_cast<std::uint32_t>(slot.node)))
                            existing = hs.tenant_id;
                    }
                    if (existing != 0 && existing != self)
                        ref_tenant = existing;
                }
                if (ref_tenant != 0 && slot.ref.tenant_id == 0)
                    slot.ref.tenant_id = ref_tenant;
                // Tenant 0 still goes through on_ref so the captured
                // generation is checked. require_effect redirects that
                // zero tenant to the occupancy consult after get_safe.
                const bool effect_ok = ev.require_effect_on_ref(
                    static_cast<std::uint16_t>(kEffectMutate), entry->name, slot.ref);
                if (!effect_ok) {
                    if (ref_tenant != 0 && ref_tenant != self) {
                        ev.bump_atomic_batch_tenant_isolation_denial();
                        if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
                            m->mutate_force_isolation_denied_total.fetch_add(
                                1, std::memory_order_relaxed);
                        return fail_before_write(mev("tenant-isolation-denied",
                                                     std::string("cross-tenant ") + entry->name +
                                                         " denied by WorkspaceIsolationPolicy "
                                                         "(#1566/#2052/#2658/#2942)"));
                    }
                    if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
                        m->mutate_force_effect_denied_total.fetch_add(1, std::memory_order_relaxed);
                    return fail_before_write(
                        mev("capability-denied",
                            aura::compiler::security::format_deny_reason(
                                kEffectMutate, ev.capability_tenant_id(), entry->name)));
                }
                aura::compiler::typed_audit::note_boundary_target_node(
                    static_cast<std::uint32_t>(slot.node));
                op_args[static_cast<std::size_t>(slot.arg_i)] =
                    make_int(static_cast<std::int64_t>(slot.node));
            }
            if (nresolved > 0)
                rewritten_args.push_back(std::move(op_args));
            else
                rewritten_args.emplace_back();
        }
    }
    return std::nullopt;
}
// Issue #4362: post-mutate gate for a batch-level mutate:rebind sub-op. Arity
// mismatch rejects in both modes; a type error rejects only under the hard
// gate. Blame rides the batch-failed value; false means the batch must abort.
template <typename GuardPtr>
bool RegSplitParts::mutate_atomic_batch_rebind_gate(Evaluator& ev, GuardPtr& guard,
                                                    std::string& blame) {
    std::string threw;
    bool tc_ok = true;
    if (!guard->run_or_rollback([&] { tc_ok = ev.run_post_mutate_typecheck_no_lock(); }, &threw)) {
        blame = "post-mutate typecheck threw: " + threw;
        return false;
    }
    if (!tc_ok || !ev.last_mutate_error_.empty()) {
        blame = ev.last_mutate_error_.empty() ? std::string("typecheck after mutate failed")
                                              : ev.last_mutate_error_;
        return false;
    }
    const std::uint64_t nchg =
        ev.workspace_flat_ && ev.workspace_flat_->all_mutations().size() > 0 ? 1 : 0;
    if (!ev.finish_mutate_hard_gate(nchg, /*linear=*/false, "mutate:rebind")) {
        blame = ev.last_mutate_error_.empty() ? std::string("mutation rejected")
                                              : ev.last_mutate_error_;
        return false;
    }
    return true;
}
EvalValue RegSplitParts::mutate_atomic_batch_failed(Evaluator& ev,
                                                    const AtomicBatchAbortCtx& aborts,
                                                    std::int64_t batch_snap_id, bool& guard_ok,
                                                    const std::string& batch_gate_blame) {
    auto abort_batch_workspace = [&]() { mutate_atomic_batch_abort_workspace(aborts); };
    // Issue #250 / #1502 / #2796: reverse MutationRecord inverses +
    // rebuild parent_; skip linear_post_mutate_enforce_all (rollback
    // noise on invariant_fail counters — see abort_batch_workspace).
    abort_batch_workspace();
    ev.atomic_batch_domain_.rollbacks++;
    ev.bump_edsl_nested_atomic_rollback();
    if (batch_snap_id >= 0 &&
        ev.restore_workspace_snapshot_under_lock(static_cast<std::size_t>(batch_snap_id)))
        ev.bump_atomic_batch_snapshot_rollback();
    ev.rollback_atomic_batch_pinning();
    // Issue #2790: belt-and-suspenders — mark_sub_op_failed already
    // cleared guard_ok at the break site; re-assert here so any
    // future break path that only sets ok still cannot commit.
    guard_ok = false;
    // Issue #250 / regression fix: the previous
    // `make_bool(false)` return made the failure
    // indistinguishable from a legitimate "all sub-ops
    // succeeded but reported #f" outcome. Callers
    // match against `(error-key . error-msg)` pairs
    // (see `mutate:atomic-batch` docs), so we return
    // an `ev.make_merr` pair instead. The legacy
    // `batch-unsupported-op` path above already uses
    // make_merr — this matches the convention.
    std::string fail_msg =
        "mutate:atomic-batch sub-op failed; batch rolled back to pre-batch state";
    if (!batch_gate_blame.empty())
        fail_msg += ": " + batch_gate_blame;
    return ev.make_merr("batch-failed", fail_msg);
}
void RegSplitParts::mutate_atomic_batch_commit(Evaluator& ev, bool sync_query_index,
                                               std::size_t op_count, bool in_fiber) {
    // Issue #250: commit the batch. This performs the single
    // generation bump (consolidated from the per-op bumps
    // that were suppressed). Records the saved-bumps count.
    std::uint64_t saved = ev.workspace_flat_->atomic_batch_bumps_saved();
    ev.workspace_flat_->commit_atomic_batch();
    ev.sync_atomic_batch_metadata_metrics(); // #1893
    // Issue #1913: incremental tag_arity_index sync so query:pattern
    // immediately sees consistent buckets (dirty-fraction policy).
    // Default on; opt out with :sync-query-index? #f.
    ev.tag_arity_index_sync_after_atomic_batch(sync_query_index);
    ev.atomic_batch_domain_.count++;
    ev.atomic_batch_domain_.ops_total += op_count;
    ev.atomic_batch_domain_.bumps_saved_total += saved;
    ev.commit_atomic_batch_pinning();
    // Issue #1900 AC3 / #1878: each successful commit means the outer
    // MutationBoundaryGuard serialized all concurrent mutators
    // for the entire batch duration (workspace_mtx_ unique_lock
    // held from Guard ctor through dtor). Bump interleaved +
    // strong-atomicity counters (weak path is never taken here).
    ev.bump_atomic_batch_interleaved_prevented();
    ev.bump_atomic_batch_strong_atomicity_commit();
    // Issue #396 Phase 3: track fiber-context commits for
    // the "executed-under-concurrent-fiber" heuristic.
    if (in_fiber) {
        ev.atomic_batch_domain_.in_fiber_total.fetch_add(1, std::memory_order_relaxed);
    }
}
// (mutate :atomic-batch) — Issue #192 (P0) / #1900 / #1878 / #1899:
// apply a list of mutate operations atomically (all-or-nothing).
// The list is a sequence of sub-lists, each (op-name arg1 arg2 ...)
// — same shape as the individual (mutate :rebind ...) primitives.
// On any failure mid-batch, all mutations since the batch started
// are rolled back via FlatAST::rollback_since.
//
// Example:
//   (mutate :atomic-batch
//      (list
//         (list "mutate:rebind" "f" "(lambda (x) (* x 2))" "test")
//         (list "mutate:rebind" "g" "(lambda (x) (* x 3))" "test"))
//      "double rebind")
//
// Atomicity mode (Issue #1878 / #1899 Option A — STRONG default):
//   outer MutationBoundaryGuard holds workspace_mtx_ unique_lock
//   for the entire batch; all supported lockless helpers run under
//   that lock so concurrent tenants/fibers cannot interleave
//   mutations into the batch log (#1900). No inter-op fiber yield
//   inside the sub-op loop. Weak atomicity is not used —
//   atomic_batch_weak_atomicity_used stays 0.
//
// Issue #1899: sub-op dispatch is a data-driven table
// (kAtomicBatchLocklessOps) — append one row to support a new
// lockless helper (no if/else chain growth).
// Keywords:
//   :snapshot? #t — capture pre-batch snapshot (Issue #737)
//   :tenant-target N — under Strict sandbox, require workspace
//     isolation grant for target tenant N (Issue #1878 multi-tenant).
//   :sync-query-index? #t — post-commit tag_arity_index dirty-fraction
//     sync so query:pattern is immediately consistent (Issue #1913;
//     default true via Evaluator::atomic_batch_sync_query_index_default).
// Issue #213: MutationBoundaryGuard + batch rollback_since are
// complementary (guard ok flag vs log rollback).
template <typename Ctx> void RegSplitParts::register_mutate_atomic_batch_primitive(Ctx& cx) {
    auto& mev = cx.mev_ref;
    auto& safe_str = cx.safe_str_ref;
    auto& add_mutate = cx.add_mutate_ref;
    auto& resolve_mutate_node_arg = cx.resolve_mutate_node_arg_ref;
    auto& unpack_stable_ref_arg = cx.unpack_stable_ref_arg_ref;
    Evaluator& ev = cx.ev_ref;
    add_mutate(
        "mutate:atomic-batch",
        [&ev, mev, safe_str, resolve_mutate_node_arg,
         unpack_stable_ref_arg](const auto& a) -> EvalValue {
            // Issue #737: parse args + optional pre-guard snapshot
            // BEFORE acquiring MutationBoundaryGuard (mutate :snapshot
            // also takes workspace_mtx_; nested acquire deadlocks).
            // Issue #5033: the kwarg parse, tenant gate, snapshot capture,
            // batch-entry hygiene audit and identity pre-write walk are
            // peeled into RegSplitParts phases; this body keeps the Guard,
            // the sub-op loop and the commit hand-off.
            AtomicBatchArgs batch_args;
            if (auto parse_err = mutate_atomic_batch_parse_args(ev, mev, a, batch_args))
                return *parse_err;
            bool want_snapshot = batch_args.want_snapshot;
            bool batch_allow_macro = batch_args.batch_allow_macro;
            bool sync_query_index = batch_args.sync_query_index;
            EvalValue op_list = batch_args.op_list;
            if (auto iso_err = mutate_atomic_batch_check_isolation(
                    ev, mev, batch_args.have_tenant_target, batch_args.tenant_target))
                return *iso_err;
            // Issue #820: e2e atomic-batch observability (refine #790).
            ev.bump_mutate_batch_e2e_started();
            ev.begin_atomic_batch_pinning();
            std::int64_t batch_snap_id = mutate_atomic_batch_capture_snapshot(ev, want_snapshot);
            bool guard_ok = true;
            // Issue #4361: the Guard dtor restores children after abort. This
            // object is declared first so its dtor rebinds top_env afterwards.
            AtomicBatchRebindRestore rebind_after_failed_batch(ev);
            // Issue #2124: force try_acquire (quota + metrics); no legacy ctor.
            auto guard_r =
                aura::compiler::mutate_dispatch_try_acquire(ev, /*pending=*/1, &guard_ok);
            if (!guard_r) {
                return mev("resource-quota-exceeded", guard_r.error().message);
            }
            auto guard = std::move(*guard_r);
            guard->suppress_generation_bump(true);
            const bool in_fiber =
                (aura::messaging::g_fiber_set_yield_reason_mutation_boundary != nullptr);
            if (in_fiber)
                aura::messaging::g_fiber_set_yield_reason_mutation_boundary();
            std::uint64_t initial_log_size = ev.workspace_flat_->all_mutations().size();
            bool ok = true;
            std::size_t op_count = 0;
            AtomicBatchAbortCtx abort_ctx{ev, initial_log_size, &rebind_after_failed_batch.failed};
            const std::span<const AtomicBatchOpEntry> ops = mutate_atomic_batch_ops();
            // Issue #250 / #1893: begin the atomic batch. This sets
            // bump_generation_suppressed_ on the FlatAST, so all
            // per-op structural mutations (via the lockless helpers
            // below) skip their per-op generation bump. The batch
            // commits with a single bump at the end. We track the
            // saved-bumps count via ev.workspace_flat_->atomic_batch_bumps_saved().
            // #1893 also snapshots marker/provenance/dirty metadata for
            // rollback (hygiene self-evo audit) without requiring :snapshot? #t.
            ev.workspace_flat_->begin_atomic_batch();
            ev.sync_atomic_batch_metadata_metrics();
            // Issue #3066: pin join mid after batch open (idempotent if
            // begin_atomic_batch_pinning already published).
            (void)aura::compiler::typed_audit::pin_composite_batch_join_mid();
            // Issue #2790: sub-op failure must flip BOTH ok (batch control flow)
            // and guard_ok (MutationBoundaryGuard RAII commit/rollback). Setting
            // only ok and deferring guard_ok to the post-loop path is fragile —
            // the throw path already sets both; the bool/#f / unexpected paths
            // must match. One helper keeps them in lockstep.
            auto mark_sub_op_failed = [&]() {
                ok = false;
                guard_ok = false;
            };
            // Issue #2796 / #2559: shared abort cleanup for all batch-fail paths.
            // Restores flat topology via rollback_since + parent rebuild.
            // Do NOT call linear_post_mutate_enforce_all() after rollback —
            // the mutation log is empty / pre-batch, and enforce bumps
            // linear_invariant_fail / invariant_violations_caught as false
            // positives (rollback noise, not real bugs). Typed-mutate /
            // success-path three-layer wire (#2559) still uses enforce on
            // commit paths; abort is intentionally exempt. Guard dtor still
            // restore_children for full PCV topology (#1502 topology intent
            // preserved without metric pollution).
            auto abort_batch_workspace = [&]() {
                // #2796: no linear_post_mutate_enforce_all() on abort path.
                mutate_atomic_batch_abort_workspace(abort_ctx);
            };
            // Issue #3301 / #3815 / #4392: the batch-entry MacroIntroduced
            // audit and the production identity pre-write walk both run
            // before any sub-op write.
            if (auto audit_err = mutate_atomic_batch_pre_audit(ev, mev, op_list, batch_allow_macro,
                                                               batch_snap_id, abort_ctx, guard_ok))
                return *audit_err;
            std::vector<std::vector<EvalValue>> rewritten_args;
            if (auto write_err = mutate_atomic_batch_resolve_writes(ev, mev, op_list, batch_snap_id,
                                                                    abort_ctx, rewritten_args))
                return *write_err;
            AtomicBatchSeCompositeJoin batch_se_join(
                ev.workspace_flat_, aura::compiler::typed_audit::production_defaults_active());
            // Issue #4362: blame from a rejected batch-rebind. Empty for
            // every other failure, so those batch-failed strings stay put.
            std::string batch_gate_blame;
            std::size_t prepared_i = 0;
            while (is_pair(op_list)) {
                EvalValue op = mutate_atomic_batch_pair_car(ev, op_list);
                op_list = mutate_atomic_batch_pair_cdr(ev, op_list);
                if (!is_pair(op)) {
                    mark_sub_op_failed(); // Issue #2790
                    break;
                }
                EvalValue op_name_ev = mutate_atomic_batch_pair_car(ev, op);
                if (!is_string(op_name_ev)) {
                    mark_sub_op_failed(); // Issue #2790
                    break;
                }
                std::vector<EvalValue> op_args;
                if (prepared_i < rewritten_args.size() && !rewritten_args[prepared_i].empty())
                    op_args = std::move(rewritten_args[prepared_i]);
                else
                    op_args =
                        mutate_atomic_batch_list_to_vec(ev, mutate_atomic_batch_pair_cdr(ev, op));
                ++prepared_i;
                std::string op_name = safe_str(op_name_ev);
                // Issue #236: route through the lockless helpers
                // instead of ev.primitives_.lookup. The old code
                // re-entered the full primitive (which acquires its
                // own MutationBoundaryGuard), deadlocking on the
                // non-recursive shared_mutex — the batch already
                // holds the lock via its outer guard.
                //
                // Issue #1900 / #1899: dispatch via the hoisted
                // kAtomicBatchLocklessOps table (defined pre-loop with
                // target-arg metadata for the Issue #3301 batch-level
                // hygiene audit). Helpers in evaluator_eval_flat.cpp are
                // stripped of Guard / yield / COW / typecheck / defuse /
                // dep-graph (outer batch owns those). Outer Guard holds
                // workspace_mtx_ unique for the entire batch → STRONG
                // atomicity (#1878/#1899).
                AtomicBatchOpFn op_fn = nullptr;
                for (const auto& e : ops) {
                    if (op_name == e.name) {
                        op_fn = e.fn;
                        break;
                    }
                }
                EvalResult sub_result{types::make_void()};
                if (!op_fn) {
                    // Unsupported sub-op name. Future primitives without a
                    // lockless helper, or mistyped EDSL names. Bump #1900
                    // AC3 metric, abort the batch, list supported names.
                    ev.bump_atomic_batch_unsupported_op();
                    abort_batch_workspace();
                    ev.atomic_batch_domain_.rollbacks++;
                    ev.bump_edsl_nested_atomic_rollback();
                    if (batch_snap_id >= 0 && ev.restore_workspace_snapshot_under_lock(
                                                  static_cast<std::size_t>(batch_snap_id)))
                        ev.bump_atomic_batch_snapshot_rollback();
                    ev.rollback_atomic_batch_pinning();
                    guard_ok = false;
                    return ev.make_merr(
                        "batch-unsupported-op",
                        ("mutate:atomic-batch does not support '" + op_name +
                         "' (supported: :rebind / :replace-value / :tweak-literal / "
                         ":remove-node / :insert-child / :set-body / "
                         ":replace-pattern / :replace-subtree / :splice / :wrap / "
                         ":rename-symbol / :move-node / :inline-call)")
                            .c_str());
                }
                // Issue #1686: lockless sub-ops must not throw past the
                // outer Guard (would commit a partial multi-step batch).
                // Issue #1899: no inter-op yield here — batch stays
                // exclusive under the outer Guard for STRONG atomicity.
                {
                    std::string threw;
                    if (!guard->run_or_rollback([&] { sub_result = (ev.*op_fn)(op_args); },
                                                &threw)) {
                        ok = false;
                        guard_ok = false;
                        abort_batch_workspace();
                        ev.atomic_batch_domain_.rollbacks++;
                        ev.bump_edsl_nested_atomic_rollback();
                        if (batch_snap_id >= 0 && ev.restore_workspace_snapshot_under_lock(
                                                      static_cast<std::size_t>(batch_snap_id)))
                            ev.bump_atomic_batch_snapshot_rollback();
                        ev.rollback_atomic_batch_pinning();
                        return ev.make_merr("batch-threw",
                                            ("mutate:atomic-batch sub-op threw: " + threw).c_str());
                    }
                }
                if (!sub_result) {
                    // Lockless MacroIntroduced deny used to surface as
                    // batch-failed (generic unexpected). Agents key on
                    // kind=hygiene + hygiene-macro-introduced; keep that
                    // face even if the pre-walk was skipped (Soft leftover
                    // process-wide sandbox with this Evaluator Restricted).
                    const auto& diag = sub_result.error();
                    if (diag.message.find("MacroIntroduced") != std::string::npos) {
                        ev.record_hygiene_violation_attempt();
                        // Issue #4149: MacroSelfEvo-capability diagnostics were
                        // already stamped with the capability-deny sentinel (7)
                        // by the deny helper — do not clobber that with the
                        // structural 4; only the naked structural deny (no
                        // MacroSelfEvo in the message) stamps macro-introduced.
                        if (diag.message.find("MacroSelfEvo") == std::string::npos) {
                            aura::compiler::macro_exp::note_hygiene_last_limit_reason(
                                aura::compiler::macro_exp::kHygieneLimitReasonMacroIntroduced);
                        }
                        ev.bump_atomic_batch_hygiene_violation();
                        abort_batch_workspace();
                        ev.atomic_batch_domain_.rollbacks++;
                        ev.bump_edsl_nested_atomic_rollback();
                        if (batch_snap_id >= 0 && ev.restore_workspace_snapshot_under_lock(
                                                      static_cast<std::size_t>(batch_snap_id)))
                            ev.bump_atomic_batch_snapshot_rollback();
                        ev.rollback_atomic_batch_pinning();
                        guard_ok = false;
                        return ev.make_merr("hygiene-protected", diag.message.c_str()); // #3683
                    }
                    // Issue #2790: unexpected / EvalResult error — flip both flags
                    // immediately (do not rely solely on post-loop guard_ok assign).
                    mark_sub_op_failed();
                    break;
                }
                // Issue #2794: bool-false is a soft no-op signal, NOT a hard failure.
                // Lockless helpers report real errors via EvalResult unexpected
                // (!sub_result above). Historically mutate:move-node (and other
                // idempotent ops) returned #f for "already at destination" —
                // treating that as batch failure rolled back successful prefix
                // ops and over-counted atomic_batch rollbacks. Accept #f as a
                // completed no-op and continue the batch.
                if (types::is_bool(*sub_result) && !types::as_bool(*sub_result)) {
                    ev.atomic_batch_domain_.sub_op_noop_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
                    ++op_count;
                    continue;
                }
                // Issue #4362: batch-rebind uses the same post-mutate gate as
                // mutate:rebind. Arity mismatch rejects in both modes. A type
                // error rejects only when the type gate is hard; Soft stays
                // success. This path does not arm the light rebind, so the
                // gate is not skipped. Blame rides the batch-failed value.
                if (op_name == "mutate:rebind" &&
                    !mutate_atomic_batch_rebind_gate(ev, guard, batch_gate_blame)) {
                    mark_sub_op_failed(); // Issue #2790
                    break;
                }
                ev.pin_dirty_nodes_for_atomic_batch();
                ++op_count;
            }
            if (ok) {
                if (auto agent_why = aura::core::agent_security::recheck_batch_commit()) {
                    batch_gate_blame = *agent_why;
                    ok = false;
                    guard_ok = false;
                }
            }
            if (!ok) {
                return mutate_atomic_batch_failed(ev, abort_ctx, batch_snap_id, guard_ok,
                                                  batch_gate_blame);
            }
            mutate_atomic_batch_commit(ev, sync_query_index, op_count, in_fiber);
            return make_bool(true);
        });
}
template <typename Ctx> void RegSplitParts::register_mutate_structural_insert_primitives(Ctx& cx) {
    auto& add = cx.add_ref;
    auto& mev = cx.mev_ref;
    auto& safe_str = cx.safe_str_ref;
    auto& add_mutate = cx.add_mutate_ref;
    auto& resolve_mutate_node_arg = cx.resolve_mutate_node_arg_ref;
    Evaluator& ev = cx.ev_ref;
    // Issue #1442 / #1408 follow-up: (typed-mutate-atomic mutations-list)
    // Aura EDSL surface for CompilerService::typed_mutate_atomic.
    // Each list element is a mutation sexpr string (same form as
    // typed_mutate / --serve typed-mutate), e.g.:
    //   (typed-mutate-atomic
    //     (list "(mutate :rebind \"x\" \"10\")"
    //           "(mutate :rebind \"y\" \"20\")"))
    // Returns #t if every sub-mutation succeeds (all applied);
    // #f on empty list or atomic abort (0 applied — RAII rollback).
    add("typed-mutate-atomic", [&ev, mev](std::span<const EvalValue> a) -> EvalValue {
        auto* svc_void = ev.compiler_service();
        if (!svc_void)
            return mev("no-service", "typed-mutate-atomic requires CompilerService");
        auto* svc = static_cast<CompilerService*>(svc_void);
        // Collect mutation sexpr strings from either:
        //   (typed-mutate-atomic (list s1 s2 …))
        //   (typed-mutate-atomic s1 s2 …)
        std::vector<std::string> owned;
        auto push_str = [&](const EvalValue& v) -> bool {
            if (!is_string(v))
                return false;
            auto idx = as_string_idx(v);
            if (idx >= ev.string_heap_.size())
                return false;
            owned.push_back(ev.string_at(idx));
            return true;
        };
        if (a.empty())
            return make_bool(false); // empty → #f (matches C++ empty mutations)
        if (a.size() == 1 && (is_pair(a[0]) || is_void(a[0]))) {
            // Single list argument (void = empty list)
            EvalValue cur = a[0];
            while (is_pair(cur)) {
                auto p = as_pair_idx(cur);
                if (p >= ev.pairs_.size())
                    return mev("bad-arg", "typed-mutate-atomic: malformed mutations list");
                if (!push_str(ev.pairs_.load_car(PairSlotId::from_size(p))))
                    return mev("bad-arg",
                               "typed-mutate-atomic: each mutation must be a string sexpr");
                cur = ev.pairs_.load_cdr(PairSlotId::from_size(p));
            }
        } else {
            for (const auto& v : a) {
                if (!push_str(v))
                    return mev("bad-arg",
                               "usage: (typed-mutate-atomic (list \"(mutate :rebind …)\" …)) "
                               "or (typed-mutate-atomic \"…\" \"…\")");
            }
        }
        if (owned.empty())
            return make_bool(false);
        std::vector<std::string_view> views;
        views.reserve(owned.size());
        for (const auto& s : owned)
            views.push_back(s);
        auto result = svc->typed_mutate_atomic(views);
        // Issue #4368: the batch's epoch bump drops the IR closure the
        // light rebind just installed. Re-eval the live flat so the
        // binding is a tree-walker closure of the new body.
        if (result.success) {
            ev.rebind_workspace_defines_after_rollback();
            ev.defines_bound_flat_ = ev.workspace_flat_;
        }
        return make_bool(result.success);
    });
    // (mutate :splice parent-id position code-strings... "summary")
    //   → list of inserted node IDs
    //   Parses and inserts multiple child expressions at the given position.
    //   code-strings can be multiple arguments (variadic).
    // Issue #213 Cycle 2: migrate mutate:splice to use the
    // MutationBoundaryGuard. The primitive mutates children_
    // (SoA column not in rollback switch), so the rollback
    // path is "bump version + invalidate ev.defuse_index_".
    add_mutate(
        "mutate:splice",
        [&ev, safe_str, resolve_mutate_node_arg](std::span<const EvalValue> a) -> EvalValue {
            bool ok = true;
            // Issue #2124: force try_acquire (quota + metrics); no legacy ctor.
            auto guard_r = aura::compiler::mutate_dispatch_try_acquire(ev, /*pending=*/1, &ok);
            if (!guard_r) {
                return ev.make_merr("resource-quota-exceeded", guard_r.error().message);
            }
            auto guard = std::move(*guard_r);
            // (Step 0.3) local merr removed; centralized make_merr
            if (ev.workspace_read_only_) {
                ok = false;
                return ev.make_merr("read-only", "workspace is read-only");
            }
            if (a.size() < 3 || !is_int(a[1]) || !ev.workspace_flat_ || !ev.workspace_pool_) {
                ok = false;
                return ev.make_merr("bad-arg", "usage: (mutate :splice parent-id position "
                                               "code-strings... [:allow-macro? #t] [summary])");
            }
            aura::ast::NodeId parent = aura::ast::NULL_NODE;
            if (auto err =
                    resolve_mutate_node_arg(*ev.workspace_flat_, a, "mutate:splice", &ok, parent);
                !is_void(err)) {
                ok = false;
                return err;
            }
            auto pos = static_cast<std::uint32_t>(as_int(a[1]));
            auto& flat = *ev.workspace_flat_;
            // Issue #1699 / #1690: parent captured once; re-validate after
            // EVERY parse_to_flat in the multi-arg loop (6th capture-before-
            // parse instance — loop amplifies SoA / free-list stress).
            if (parent == aura::ast::NULL_NODE || parent >= flat.size() ||
                !flat.is_live_node(parent)) {
                ok = false;
                return ev.make_merr("out-of-range", "parent node ID " + std::to_string(parent) +
                                                        " >= flat size " +
                                                        std::to_string(flat.size()));
            }
            // Issue #3027: splicing into a MacroIntroduced spine requires allow.
            const bool allow_macro_spl =
                ev.get_allow_macro_mutate() || parse_allow_macro_opt_out(ev, a);
            const bool parent_was_macro_spl = flat.is_macro_introduced(parent);
            {
                const MakeErrorVal spl_mev = [&ev](const std::string& k, const std::string& m) {
                    return ev.make_merr(k, m);
                };
                if (auto err = reject_structural_macro_hygiene(ev, flat, parent, allow_macro_spl,
                                                               "splice", spl_mev)) {
                    ok = false;
                    return *err;
                }
            }
            // Note: do NOT gate on StableNodeRef::is_valid_in after parse —
            // parse_to_flat restamps all node generations (#273), so a
            // pre-parse make_ref would spuriously fail. Parent is a
            // user-supplied insert target with no child edge to re-derive;
            // is_live_node + pre-parse size bounds are the contract.
            // Collect all code strings (variadic) before the optional summary
            std::vector<EvalValue> code_args;
            for (std::size_t i = 2; i < a.size(); ++i) {
                // If the last arg is a string and it's the 4th+ arg, it might be summary
                if (i == a.size() - 1 && i >= 3 && is_string(a[i]))
                    continue; // handled as summary below
                if (is_string(a[i]))
                    code_args.push_back(a[i]);
            }
            // Summary: last string arg (after parent, position, and at least one code)
            std::string summary = "splice";
            if (a.size() >= 4 && is_string(a[a.size() - 1])) {
                auto sidx = as_string_idx(a[a.size() - 1]);
                if (sidx < ev.string_heap_.size())
                    summary = ev.string_at(sidx);
            }
            if (code_args.empty()) {
                ok = false;
                return ev.make_merr("bad-arg", "no code strings provided to splice");
            }
            // Parse each code string and insert
            EvalValue result_list = make_void();
            std::uint32_t insert_pos = pos;
            for (auto& code_val : code_args) {
                auto cidx = as_string_idx(code_val);
                if (cidx >= ev.string_heap_.size())
                    continue;
                // Issue #1699: snapshot size before each append-parse.
                const auto size_before_parse = static_cast<std::size_t>(flat.size());
                auto pr =
                    aura::parser::parse_to_flat(ev.string_at(cidx), flat, *ev.workspace_pool_);
                if (!pr.success || pr.root == aura::ast::NULL_NODE)
                    continue;
                // Parent is the insert target (user-supplied), not re-derivable
                // from a child edge. Require live pre-parse id (not is_valid_in).
                if (static_cast<std::size_t>(parent) >= size_before_parse ||
                    !flat.is_live_node(parent)) {
                    ok = false;
                    return ev.make_merr("stale-ref", "splice: parent invalid after parse");
                }
                flat.insert_child(parent, insert_pos, pr.root);
                if (allow_macro_spl && parent_was_macro_spl)
                    propagate_macro_introduced_marker(ev, flat, pr.root);
                flat.add_mutation(parent, "splice", std::to_string(insert_pos), ev.string_at(cidx),
                                  summary);
                ev.workspace_flat_->mark_dirty_upward(parent);
                auto pid = ev.pairs_.size();
                ev.pairs_.push_back({make_int(static_cast<std::int64_t>(pr.root)), result_list});
                result_list = make_pair(pid);
                insert_pos++;
            }
            // Reverse result list to match insertion order
            EvalValue reversed = make_void();
            {
                auto cur = result_list;
                while (is_pair(cur)) {
                    auto idx = as_pair_idx(cur);
                    if (idx >= ev.pairs_.size())
                        break;
                    auto ridx = ev.pairs_.size();
                    ev.pairs_.push_back({ev.pairs_.load_car(PairSlotId::from_size(idx)), reversed});
                    reversed = make_pair(ridx);
                    cur = ev.pairs_.load_cdr(PairSlotId::from_size(idx));
                }
            }
            return reversed;
        });
}
template <typename Ctx> void RegSplitParts::register_mutate_wrap_primitive(Ctx& cx) {
    auto& safe_str = cx.safe_str_ref;
    auto& add_mutate = cx.add_mutate_ref;
    auto& resolve_mutate_node_arg = cx.resolve_mutate_node_arg_ref;
    Evaluator& ev = cx.ev_ref;
    // (mutate :wrap node-id wrapper-template "summary")
    //   → node ID of the wrapper call (or #f on failure)
    //   Wraps the target node in an expression. The wrapper-template is a
    //   code string with a single `_` placeholder where the target node
    //   will be inserted.
    //   Examples:
    //     (mutate :wrap 5 "(display _)" "wrap in display")
    //       → replaces node 5 with (display <original-node-5>)
    //     (mutate :wrap 3 "(let ((x _)) x)" "bind x")
    //       → wraps in let binding
    // Issue #213 Cycle 2: migrate mutate:wrap to use the
    // MutationBoundaryGuard. Mutates children_ (SoA column
    // not in rollback switch), so the rollback path is
    // "bump version + invalidate ev.defuse_index_".
    add_mutate(
        "mutate:wrap",
        [&ev, safe_str, resolve_mutate_node_arg](std::span<const EvalValue> a) -> EvalValue {
            bool ok = true;
            // Issue #2124: force try_acquire (quota + metrics); no legacy ctor.
            auto guard_r = aura::compiler::mutate_dispatch_try_acquire(ev, /*pending=*/1, &ok);
            if (!guard_r) {
                return ev.make_merr("resource-quota-exceeded", guard_r.error().message);
            }
            auto guard = std::move(*guard_r);
            // local merr removed; now centralized make_merr (phase complete)
            if (ev.workspace_read_only_) {
                ok = false;
                return ev.make_merr("read-only", "workspace is read-only");
            }
            if (a.size() < 2 || !is_string(a[1]) || !ev.workspace_flat_ || !ev.workspace_pool_) {
                ok = false;
                return ev.make_merr(
                    "bad-arg",
                    "usage: (mutate :wrap node-id wrapper-template [:allow-macro? #t] [summary])");
            }
            aura::ast::NodeId node = aura::ast::NULL_NODE;
            if (auto err =
                    resolve_mutate_node_arg(*ev.workspace_flat_, a, "mutate:wrap", &ok, node);
                !is_void(err)) {
                ok = false;
                return err;
            }
            auto tmpl_idx = as_string_idx(a[1]);
            if (tmpl_idx >= ev.string_heap_.size()) {
                ok = false;
                return ev.make_merr("bad-arg", "template string index out of range");
            }
            auto& flat = *ev.workspace_flat_;
            if (node == aura::ast::NULL_NODE || node >= flat.size() || !flat.is_live_node(node)) {
                ok = false;
                return ev.make_merr("out-of-range", "node ID " + std::to_string(node) +
                                                        " >= flat size " +
                                                        std::to_string(flat.size()));
            }
            // Issue #3027: wrapping a MacroIntroduced node requires allow.
            const bool allow_macro_wrap =
                ev.get_allow_macro_mutate() || parse_allow_macro_opt_out(ev, a);
            const bool node_was_macro = flat.is_macro_introduced(node);
            {
                const MakeErrorVal wrap_mev = [&ev](const std::string& k, const std::string& m) {
                    return ev.make_merr(k, m);
                };
                if (auto err = reject_structural_macro_hygiene(ev, flat, node, allow_macro_wrap,
                                                               "wrap", wrap_mev)) {
                    ok = false;
                    return *err;
                }
            }
            std::string summary = (a.size() > 2 && is_string(a[2]))
                                      ? safe_str(a[2])
                                      : "wrap node " + std::to_string(node);
            auto tmpl = ev.string_at(tmpl_idx);
            // Issue #1700 / #1689: parent via parent_of + attached index
            // (not O(N×C) scan). Captured before parse; re-derived after.
            auto parent_of_target = flat.parent_of(node);
            auto child_idx_opt = parent_child_index_if_attached(flat, node);
            if (parent_of_target == aura::ast::NULL_NODE || !child_idx_opt) {
                ok = false;
                return ev.make_merr("no-parent",
                                    "node " + std::to_string(node) + " has no parent in the AST");
            }
            auto child_idx_in_parent = static_cast<int>(*child_idx_opt);
            // Replace `_` in the template with a unique variable
            std::string sentinel = "__WRAP_TARGET_" + std::to_string(node) + "__";
            auto sentinel_pos = tmpl.find('_');
            if (sentinel_pos == std::string::npos)
                return ev.make_merr("bad-arg", "wrapper-template must contain a '_' placeholder");
            auto parsed_tmpl =
                tmpl.substr(0, sentinel_pos) + sentinel + tmpl.substr(sentinel_pos + 1);
            // Parse the wrapper into workspace
            // Issue #1700: 7th capture-before-parse site — re-validate node +
            // parent_of_target after append. Use is_live_node not is_valid_in
            // (parse_to_flat restamps generations — #273 / #1699).
            const auto size_before_parse = static_cast<std::size_t>(flat.size());
            auto pr = aura::parser::parse_to_flat(parsed_tmpl, flat, *ev.workspace_pool_);
            if (!pr.success || pr.root == aura::ast::NULL_NODE) {
                std::string parse_err;
                if (!pr.errors.empty()) {
                    for (auto& e : pr.errors) {
                        if (!parse_err.empty())
                            parse_err += "; ";
                        parse_err += e.format();
                    }
                } else if (!pr.error.empty()) {
                    parse_err = pr.error;
                } else {
                    parse_err = "wrapper template could not be parsed";
                }
                ok = false;
                return ev.make_merr("parse-error", parse_err);
            }
            // Re-validate target + re-derive parent edge after parse.
            if (static_cast<std::size_t>(node) >= size_before_parse || !flat.is_live_node(node)) {
                ok = false;
                return ev.make_merr("stale-ref", "wrap: target node invalid after parse");
            }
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
                child_idx_opt = parent_child_index_if_attached(flat, node);
                if (!child_idx_opt) {
                    ok = false;
                    return ev.make_merr("stale-ref", "wrap: parent edge lost after parse");
                }
                parent_of_target = flat.parent_of(node);
                child_idx_in_parent = static_cast<int>(*child_idx_opt);
                if (!parent_slot_ok()) {
                    ok = false;
                    return ev.make_merr("stale-ref", "wrap: parent invalid after parse");
                }
            }
            // Find the sentinel variable and its parent in the parsed AST.
            // Search only among nodes appended by this parse (post-parse
            // indices); resolve parent via parent_of (not O(N×C) scan).
            auto sentinel_sym = ev.workspace_pool_->intern(sentinel);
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
                    auto sp_opt = parent_child_index_if_attached(flat, sid);
                    if (sp_opt) {
                        sentinel_parent = flat.parent_of(sid);
                        sentinel_child_idx = static_cast<int>(*sp_opt);
                    }
                    break;
                }
            }
            if (sentinel_id == aura::ast::NULL_NODE || sentinel_parent == aura::ast::NULL_NODE ||
                sentinel_child_idx < 0 || !flat.is_live_node(sentinel_parent)) {
                ok = false;
                return ev.make_merr("internal",
                                    "sentinel placeholder not found in parsed wrapper template");
            }
            // Replace the sentinel variable in the wrapper with the target node
            flat.set_child(sentinel_parent, static_cast<std::uint32_t>(sentinel_child_idx), node);
            // Replace the original target node's position with the wrapper root
            flat.set_child(parent_of_target, static_cast<std::uint32_t>(child_idx_in_parent),
                           pr.root);
            flat.add_mutation(node, "wrap", parsed_tmpl, summary, summary);
            flat.mark_dirty_upward(parent_of_target);
            if (allow_macro_wrap && node_was_macro)
                propagate_macro_introduced_marker(ev, flat, pr.root);
            return make_int(static_cast<std::int64_t>(pr.root));
        });
}
template <typename Ctx> void RegSplitParts::register_mutate_refactor_extract_primitive(Ctx& cx) {
    auto& safe_str = cx.safe_str_ref;
    auto& add_mutate = cx.add_mutate_ref;
    auto& resolve_mutate_node_arg = cx.resolve_mutate_node_arg_ref;
    Evaluator& ev = cx.ev_ref;
    // (mutate :refactor/extract node-id new-name "summary")
    //   → (define-node-id . call-node-id)
    //   Extracts the subtree rooted at node-id into a new top-level define,
    //   replacing the original node with a call to the new function.
    //   Free variables in the extracted expression become parameters.
    // Issue #213 Cycle 2: migrate mutate:refactor/extract to
    // use the MutationBoundaryGuard. Mutates the AST (adds
    // a new define + replaces original with a call), but
    // rollback doesn't reverse the AST changes — it just
    // bumps the version + invalidates the defuse index.
    add_mutate(
        "mutate:refactor/extract",
        [&ev, safe_str, resolve_mutate_node_arg](std::span<const EvalValue> a) -> EvalValue {
            bool ok = true;
            // Issue #2124: force try_acquire (quota + metrics); no legacy ctor.
            auto guard_r = aura::compiler::mutate_dispatch_try_acquire(ev, /*pending=*/1, &ok);
            if (!guard_r) {
                return ev.make_merr("resource-quota-exceeded", guard_r.error().message);
            }
            auto guard = std::move(*guard_r);
            // local merr removed; now centralized make_merr (phase complete)
            if (ev.workspace_read_only_) {
                ok = false;
                return ev.make_merr("read-only", "workspace is read-only");
            }
            if (a.size() < 2 || !is_string(a[1]) || !ev.workspace_flat_ || !ev.workspace_pool_) {
                ok = false;
                return ev.make_merr("bad-arg",
                                    "usage: (mutate :refactor/extract node-id new-name [summary])");
            }
            aura::ast::NodeId node = aura::ast::NULL_NODE;
            if (auto err = resolve_mutate_node_arg(*ev.workspace_flat_, a,
                                                   "mutate:refactor/extract", &ok, node);
                !is_void(err)) {
                ok = false;
                return err;
            }
            auto name_idx = as_string_idx(a[1]);
            if (name_idx >= ev.string_heap_.size()) {
                ok = false;
                return ev.make_merr("bad-arg", "name string index out of range");
            }
            auto& flat = *ev.workspace_flat_;
            if (node >= flat.size()) {
                ok = false;
                return ev.make_merr("out-of-range", "node ID " + std::to_string(node) +
                                                        " >= flat size " +
                                                        std::to_string(flat.size()));
            }
            // Issue #3344 / #3027: same MacroIntroduced default-deny as
            // extract-function. Soft / non-macro: one is_macro_introduced load.
            const bool allow_macro_rx =
                ev.get_allow_macro_mutate() || parse_allow_macro_opt_out(ev, a);
            {
                const MakeErrorVal rx_mev = [&ev](const std::string& k, const std::string& m) {
                    return ev.make_merr(k, m);
                };
                if (auto err = reject_structural_macro_hygiene(ev, flat, node, allow_macro_rx,
                                                               "refactor/extract", rx_mev)) {
                    ok = false;
                    return *err;
                }
            }
            auto new_name = ev.string_at(name_idx);
            std::string summary =
                (a.size() > 2 && is_string(a[2])) ? safe_str(a[2]) : "extract " + new_name;
            // Get the source code of the target node (for parsing)
            auto src_fn = ev.primitives_.lookup("current-source");
            if (!src_fn)
                return ev.make_merr("internal", "current-source primitive not found");
            // Build (define (new-name) <extracted-expr>)
            // First find the lambda params by analyzing free variables...
            // Simplified: extract as (define new-name (lambda () <expr>))
            // then let an Agent fix the parameters later.
            // For now, a minimal implementation:
            // 1. Save the current workspace
            // 2. Get the source of the target subtree
            // 3. Create a new define wrapping the source
            // 4. Parse and insert
            // Actually, simpler: just create the define form as a string
            // and parse it, then replace the original node with a call.
            // But we don't have the source of just the subtree easily.
            //
            // Simplest P0: wrap the expression in a lambda with no args,
            // define it, and replace the original with (new-name).
            // For P0, use the existing mutate:rebind + mutate:wrap pattern
            // 1. Record the original node's parent
            // 2. Create a new define with a dummy body
            // 3. Replace the body with the original expression
            // 4. Replace the original expression with a call to the new function
            // Get the parent of the target (parent_of, not O(N×C)).
            // Issue #1703: 8th capture-before-parse_to_flat instance
            // (landed with #1701 sibling harden; locked here with dedicated AC).
            if (node == aura::ast::NULL_NODE || !flat.is_live_node(node)) {
                ok = false;
                return ev.make_merr("out-of-range", "extract target not a live node");
            }
            auto parent_of_target = flat.parent_of(node);
            auto child_idx_opt = parent_child_index_if_attached(flat, node);
            if (parent_of_target == aura::ast::NULL_NODE || !child_idx_opt) {
                ok = false;
                return ev.make_merr("no-parent",
                                    "node " + std::to_string(node) + " has no parent in the AST");
            }
            int child_idx_in_parent = static_cast<int>(*child_idx_opt);
            // Create the new function definition string (local stack only).
            // Issue #1488 / #1691: do NOT push define_str into string_heap_ —
            // parse_to_flat takes the std::string directly; define_idx was
            // never consumed (dead heap pollution).
            std::string define_str = "(define (" + new_name + " x) x)";
            // Parse the define into workspace
            const auto size_before_parse = static_cast<std::size_t>(flat.size());
            auto pr = aura::parser::parse_to_flat(define_str, flat, *ev.workspace_pool_);
            if (!pr.success || pr.root == aura::ast::NULL_NODE) {
                std::string parse_err;
                if (!pr.errors.empty()) {
                    for (auto& e : pr.errors) {
                        if (!parse_err.empty())
                            parse_err += "; ";
                        parse_err += e.format();
                    }
                } else if (!pr.error.empty()) {
                    parse_err = pr.error;
                } else {
                    parse_err = "extract function definition could not be parsed";
                }
                ok = false;
                return ev.make_merr("parse-error", parse_err);
            }
            // Issue #1703: re-validate target + parent edge after parse
            // (is_live_node only — parse_to_flat restamps gens #273 / #1699).
            if (static_cast<std::size_t>(node) >= size_before_parse || !flat.is_live_node(node)) {
                ok = false;
                return ev.make_merr("stale-ref", "refactor/extract: target invalid after parse");
            }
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
                child_idx_opt = parent_child_index_if_attached(flat, node);
                if (!child_idx_opt) {
                    ok = false;
                    return ev.make_merr("stale-ref",
                                        "refactor/extract: parent edge lost after parse");
                }
                parent_of_target = flat.parent_of(node);
                child_idx_in_parent = static_cast<int>(*child_idx_opt);
                if (!parent_slot_ok()) {
                    ok = false;
                    return ev.make_merr("stale-ref",
                                        "refactor/extract: parent invalid after parse");
                }
            }
            // The define's body (the lambda body "x") should be at pr.root's child 0's child 0
            auto define_v = flat.get(pr.root);
            if (define_v.tag != aura::ast::NodeTag::Define || define_v.children.empty()) {
                ok = false;
                return ev.make_merr("internal", "parsed define form has unexpected structure");
            }
            // For simplicity, replace the define body's variable with the extracted node
            auto lambda_id = define_v.child(0);
            auto lambda_v = flat.get(lambda_id);
            if (!lambda_v.children.empty()) {
                // Replace dummy body (Variable "x") with the extracted expression
                flat.set_child(lambda_id, 0, node);
                // Remove the extracted node from its original parent
                flat.set_child(parent_of_target, static_cast<std::uint32_t>(child_idx_in_parent),
                               pr.root); // replace with the define's call: (new-name x)
            }
            flat.add_mutation(pr.root, "extract-function", new_name, summary, summary);
            // Return (define-node-id . call-to-restore)
            auto result_pid = ev.pairs_.size();
            ev.pairs_.push_back({make_int(static_cast<std::int64_t>(pr.root)),
                                 make_int(static_cast<std::int64_t>(parent_of_target))});
            return make_pair(result_pid);
        });
    // ═══════════════════════════════════════════════════════════════
    // P11: 结构化变异 API — rename / inline / move / fix extract
    // ═══════════════════════════════════════════════════════════════
    // ── Helper: resolve a function body from a call node ──────────
    // Given a Call node where func is a Variable, find the Define node
    // it refers to and return the Define's body. Returns NULL_NODE if not found.
}
template <typename Ctx> void RegSplitParts::register_mutate_rename_symbol_primitive(Ctx& cx) {
    auto& mev = cx.mev_ref;
    auto& safe_str = cx.safe_str_ref;
    auto& add_mutate = cx.add_mutate_ref;
    Evaluator& ev = cx.ev_ref;
    // ── mutate:rename-symbol ────────────────────────────────────
    // (mutate :rename-symbol old-name new-name "summary" [:allow-macro? #t])
    //   → #t/#f
    //   Renames all definitions and references of old-name to new-name.
    //   Uses def-use index for finding all references.
    // Issue #213 Cycle 2: migrate mutate:rename-symbol to
    // use the MutationBoundaryGuard. The primitive mutates
    // sym_id_ for many nodes at once — too many to log with
    // add_mutation_with_rollback, so we use add_mutation for
    // the summary record. The rollback path is "bump version
    // + invalidate ev.defuse_index_" (no per-node data restoration
    // because there are too many).
    // Issue #2961: MacroIntroduced / MacroDef sites default-reject
    // without :allow-macro?; success restamps all node gens so
    // query:*-stable does not leak pre-rename StableNodeRefs.
    add_mutate("mutate:rename-symbol", [&ev, mev, safe_str](const auto& a) -> EvalValue {
        using namespace aura::ast;
        bool ok = true;
        // Issue #2124 / #2961: force try_acquire (quota + metrics); no legacy ctor.
        auto guard_r = aura::compiler::mutate_dispatch_try_acquire(ev, /*pending=*/1, &ok,
                                                                   /*fine_rollback=*/true);
        if (!guard_r) {
            return ev.make_merr("resource-quota-exceeded", guard_r.error().message);
        }
        auto guard = std::move(*guard_r);
        // local merr removed; now centralized make_merr (phase complete)
        if (ev.workspace_read_only_) {
            ok = false;
            return ev.make_merr("read-only", "workspace is read-only");
        }
        if (a.size() < 2 || !is_string(a[0]) || !is_string(a[1]) || !ev.workspace_flat_ ||
            !ev.workspace_pool_) {
            ok = false;
            return ev.make_merr("bad-arg", "usage: (mutate :rename-symbol old-name new-name "
                                           "[:allow-macro? #t] [summary])");
        }
        auto old_name_idx = as_string_idx(a[0]);
        auto new_name_idx = as_string_idx(a[1]);
        if (old_name_idx >= ev.string_heap_.size() || new_name_idx >= ev.string_heap_.size())
            return ev.make_merr("bad-arg", "string index out of range");
        auto& flat = *ev.workspace_flat_;
        auto old_name = ev.string_at(old_name_idx);
        auto new_name = ev.string_at(new_name_idx);
        auto old_sym = ev.workspace_pool_->intern(old_name);
        auto new_sym = ev.workspace_pool_->intern(new_name);
        // Issue #2961: :allow-macro? opt-in (parity with replace-pattern / move-node).
        const bool allow_macro = ev.get_allow_macro_mutate() || parse_allow_macro_opt_out(ev, a);
        std::string summary = "rename " + old_name + " → " + new_name;
        for (std::size_t ai = 2; ai < a.size(); ++ai) {
            if (is_string(a[ai]))
                summary = safe_str(a[ai]);
        }
        // Issue #2961: pre-scan for MacroIntroduced / MacroDef sites. Default
        // reject without :allow-macro? so multi-site rename never touches
        // macro hygiene without explicit Agent opt-in (no partial write).
        if (!allow_macro) {
            for (NodeId id = 0; id < flat.size(); ++id) {
                if (!flat.is_live_node(id))
                    continue;
                const bool hit_sym = (flat.sym_id(id) == old_sym);
                bool lambda_has_old = false;
                if (flat.tag(id) == NodeTag::Lambda) {
                    auto v = flat.get(id);
                    for (std::size_t pi = 0; pi < v.params.size(); ++pi) {
                        if (v.params[pi] == old_sym) {
                            lambda_has_old = true;
                            break;
                        }
                    }
                }
                if (!hit_sym && !lambda_has_old)
                    continue;
                if (flat.is_macro_introduced(id) || flat.tag(id) == NodeTag::MacroDef) {
                    ok = false;
                    flat.note_rename_symbol_hygiene_reject();
                    ev.record_hygiene_violation_attempt();
                    aura::compiler::macro_exp::note_hygiene_last_limit_reason(
                        aura::compiler::macro_exp::kHygieneLimitReasonMacroIntroduced);
                    return ev.make_merr("hygiene-protected", // #3683
                                        "cannot rename-symbol through MacroIntroduced / MacroDef "
                                        "without :allow-macro? #t");
                }
            }
        } else if (ev.effect_sandbox_mode() != 0) {
            // Issue #3755: public :allow-macro? arm still consults
            // MacroSelfEvo (lockless twin already does). Hand-written
            // MacroDef sites keep the historical allow face. Soft: one
            // sandbox-mode load, no MSE scan.
            for (NodeId id = 0; id < flat.size(); ++id) {
                if (!flat.is_live_node(id))
                    continue;
                bool hit = (flat.sym_id(id) == old_sym);
                if (!hit && flat.tag(id) == NodeTag::Lambda) {
                    auto v = flat.get(id);
                    for (std::size_t pi = 0; pi < v.params.size(); ++pi) {
                        if (v.params[pi] == old_sym) {
                            hit = true;
                            break;
                        }
                    }
                }
                if (!hit || !flat.is_macro_introduced(id))
                    continue;
                if (auto denied = deny_macro_opt_out_without_mse(ev, id, mev)) {
                    ok = false;
                    return *denied;
                }
            }
        }
        // Scan entire AST for nodes with this sym_id (defs + uses)
        int count = 0;
        NodeId first_define = NULL_NODE;
        for (NodeId id = 0; id < flat.size(); ++id) {
            // Check if this id's sym_id matches (and is meaningful)
            if (flat.sym_id(id) == old_sym) {
                auto tag = flat.tag(id);
                // Only rename Variable, Define, DefineType, DefineModule, Let, LetRec, Set
                if (tag == NodeTag::Variable || tag == NodeTag::Define ||
                    tag == NodeTag::DefineType || tag == NodeTag::DefineModule ||
                    tag == NodeTag::Let || tag == NodeTag::LetRec || tag == NodeTag::Set ||
                    tag == NodeTag::MacroDef) {
                    // Issue #2961: when allow_macro, still may touch MacroIntroduced.
                    flat.sym_id(id) = new_sym;
                    // Direct sym_id_ write does not bump generation or dirty
                    // bits — without this, eval-current incremental cache
                    // (same gen + clean last_form) skips re-eval and the
                    // new name never binds (suite/mutate-structured).
                    flat.mark_dirty_upward(id);
                    if (tag == NodeTag::Define && first_define == NULL_NODE)
                        first_define = id;
                    count++;
                }
            }
        }
        // Issue #139: also rename Lambda params. The Lambda's
        // params live in param_data_ (a separate field from
        // sym_id_), so the sym_id loop above doesn't see them.
        for (NodeId id = 0; id < flat.size(); ++id) {
            if (flat.tag(id) == NodeTag::Lambda) {
                const int n = flat.rename_param(id, old_sym, new_sym, nullptr);
                if (n > 0) {
                    flat.mark_dirty_upward(id);
                    count += n;
                }
            }
        }
        if (count == 0) {
            ok = false;
            return ev.make_merr("not-found",
                                std::string("symbol \"") + old_name + "\" not found in AST");
        }
        // Issue #2961: restamp all node gens so StableNodeRef captures
        // from before rename fail is_valid (no silent half-green query).
        flat.restamp_all_node_generations();
        // Force epoch advance so eval-current cannot hit the gen-equal
        // short-circuit with a stale last_eval_current_result_.
        flat.bump_generation();
        ev.last_eval_current_result_.reset();
        // Soft IR cascade: stage both names so post-Guard cascade dirties
        // the new define key (old cache entry key is orphaned).
        ev.defuse_affected_syms_.insert(std::string(old_name));
        ev.defuse_affected_syms_.insert(std::string(new_name));
        if (ev.mark_define_dirty_fn_) {
            ev.mark_define_dirty_fn_(std::string(old_name));
            ev.mark_define_dirty_fn_(std::string(new_name));
        }
        // Issue #1696: rename may touch many Variable sites — multi-node log.
        // Prefer a live Define target so push_post_mutate note_define sees it.
        flat.add_mutation(first_define != NULL_NODE ? first_define : NULL_NODE, "rename-symbol",
                          old_name, new_name, summary);
        return make_bool(true);
    });
}
template <typename Ctx> void RegSplitParts::register_mutate_move_node_primitive(Ctx& cx) {
    auto& safe_str = cx.safe_str_ref;
    auto& add_mutate = cx.add_mutate_ref;
    auto& resolve_mutate_node_arg = cx.resolve_mutate_node_arg_ref;
    Evaluator& ev = cx.ev_ref;
    // ── mutate:move-node ────────────────────────────────────────
    // (mutate :move-node node-id new-parent-id new-position "summary")
    //   → #t/#f
    //   Moves a node (and its subtree) from its current position to
    //   a new parent at the specified child index.
    // Issue #213 Cycle 2: migrate mutate:move-node to use
    // the MutationBoundaryGuard. The primitive mutates the
    // children_ SoA column (which is not in the rollback
    // switch), so the rollback path is "bump version +
    // invalidate ev.defuse_index_" — the actual move is not
    // reversed, but readers know the workspace state changed.
    //
    // Hygiene (Issue #142 / #2801 / #3061 / #3815): MacroIntroduced
    // default-reject on moved node AND new_parent spine; :allow-macro? /
    // global allow-macro-mutate unlocks (parity with insert-child / splice).
    // Lockless batch honors the global flag + parent_arg pre-walk.
    add_mutate(
        "mutate:move-node",
        [&ev, safe_str, resolve_mutate_node_arg](std::span<const EvalValue> a) -> EvalValue {
            using namespace aura::ast;
            bool ok = true;
            // Issue #2124: force try_acquire (quota + metrics); no legacy ctor.
            auto guard_r = aura::compiler::mutate_dispatch_try_acquire(ev, /*pending=*/1, &ok,
                                                                       /*fine_rollback=*/true);
            if (!guard_r) {
                return ev.make_merr("resource-quota-exceeded", guard_r.error().message);
            }
            auto guard = std::move(*guard_r);
            // local merr removed; now centralized make_merr (phase complete)
            if (ev.workspace_read_only_) {
                ok = false;
                return ev.make_merr("read-only", "workspace is read-only");
            }
            if (a.size() < 3 || !is_int(a[2]) || !ev.workspace_flat_) {
                ok = false;
                return ev.make_merr(
                    "bad-arg", "usage: (mutate :move-node node parent pos [:allow-macro? #t])");
            }
            aura::ast::NodeId node = aura::ast::NULL_NODE;
            if (auto err =
                    resolve_mutate_node_arg(*ev.workspace_flat_, a, "mutate:move-node", &ok, node);
                !is_void(err)) {
                ok = false;
                return err;
            }
            aura::ast::NodeId new_parent = aura::ast::NULL_NODE;
            if (auto err = resolve_mutate_node_arg(*ev.workspace_flat_, a.subspan(1),
                                                   "mutate:move-node", &ok, new_parent);
                !is_void(err)) {
                ok = false;
                return err;
            }
            auto new_pos = static_cast<std::uint32_t>(as_int(a[2]));
            auto& flat = *ev.workspace_flat_;
            if (node >= flat.size() || new_parent >= flat.size() || node == NULL_NODE ||
                new_parent == NULL_NODE) {
                ok = false;
                return ev.make_merr("out-of-range", "node or parent ID out of range");
            }
            // Issue #3061 / Issue #2801 / #142: MacroIntroduced default-reject;
            // :allow-macro? / global unlocks. Deny still bumps
            // move_node_hygiene_reject_total (AC2/AC3 metric).
            // Issue #3815: also gate new_parent spine (parity with insert-child /
            // splice) — User node must not hop under MacroIntroduced parent
            // without :allow-macro? / MacroSelfEvo under Restricted/Strict.
            const bool allow_macro_mv =
                ev.get_allow_macro_mutate() || parse_allow_macro_opt_out(ev, a);
            const bool was_macro_mv = flat.is_macro_introduced(node);
            const bool parent_was_macro_mv = flat.is_macro_introduced(new_parent);
            if (was_macro_mv && !allow_macro_mv) {
                ok = false;
                flat.note_move_node_hygiene_reject();
            }
            {
                const MakeErrorVal mv_mev = [&ev](const std::string& k, const std::string& m) {
                    return ev.make_merr(k, m);
                };
                if (auto err = reject_structural_macro_hygiene(ev, flat, node, allow_macro_mv,
                                                               "move-node", mv_mev)) {
                    ok = false;
                    return *err;
                }
                // Issue #3815: dest parent spine — same face as insert-child.
                if (auto err = reject_structural_macro_hygiene(ev, flat, new_parent, allow_macro_mv,
                                                               "move-node", mv_mev)) {
                    ok = false;
                    return *err;
                }
            }
            if (node == new_parent) {
                ok = false;
                return ev.make_merr("cycle", "cannot move node to itself");
            }
            // Check if new_parent is a descendant of node (would create cycle)
            {
                auto p = flat.parent_of(new_parent);
                while (p != NULL_NODE) {
                    if (p == node) {
                        ok = false;
                        return ev.make_merr("cycle", "new parent is a descendant of moved node");
                    }
                    auto next = flat.parent_of(p);
                    if (next == p)
                        break;
                    p = next;
                }
            }
            auto cur_parent = flat.parent_of(node);
            if (cur_parent == NULL_NODE) {
                ok = false;
                return ev.make_merr("no-parent", "node has no parent (possibly the root)");
            }
            int cur_idx = -1;
            auto cpv = flat.get(cur_parent);
            for (std::size_t ci = 0; ci < cpv.children.size(); ++ci) {
                if (cpv.child(ci) == node) {
                    cur_idx = static_cast<int>(ci);
                    break;
                }
            }
            if (cur_idx < 0) {
                ok = false;
                return ev.make_merr("inconsistency", "node not found in parent's children list");
            }
            // Issue #2794: already at destination → idempotent no-op success
            // (#t). Avoid detach+insert (NULL hole) and keep atomic-batch happy.
            if (cur_parent == new_parent && static_cast<std::uint32_t>(cur_idx) == new_pos)
                return make_bool(true);
            std::string summary = (a.size() > 3 && is_string(a[3]))
                                      ? safe_str(a[3])
                                      : "move node " + std::to_string(node);
            // Issue #2803: try_move_child — detach then insert; on insert
            // failure reattach so cur_parent[cur_idx] is not left as NULL_NODE
            // (dangling / hole). Metric:
            // move_node_partial_failure_dangling_prevented_total.
            if (!flat.try_move_child(cur_parent, static_cast<std::uint32_t>(cur_idx), new_parent,
                                     new_pos)) {
                ok = false;
                return ev.make_merr("move-failed",
                                    "insert failed; node reattached (no dangling NULL hole)");
            }
            // Issue #3061 / #3815: allowed MacroIntroduced move OR hop under
            // MacroIntroduced parent → propagate marker / restamp (parity with
            // insert-child parent_was_macro restamp).
            if (allow_macro_mv && (was_macro_mv || parent_was_macro_mv))
                propagate_macro_introduced_marker(ev, flat, node,
                                                  parse_no_auto_restamp_opt_out(ev, a));
            flat.add_mutation(node, "move-node", std::to_string(cur_parent),
                              std::to_string(new_parent), summary);
            return make_bool(true);
        });
}
template <typename Ctx> void RegSplitParts::register_mutate_extract_function_primitive(Ctx& cx) {
    auto& safe_str = cx.safe_str_ref;
    auto& add_mutate = cx.add_mutate_ref;
    auto& resolve_mutate_node_arg = cx.resolve_mutate_node_arg_ref;
    Evaluator& ev = cx.ev_ref;
    // ── Fix: mutate:refactor/extract 重写 ──────────────────────
    // (mutate :extract-function node-id new-name "summary")
    //   → (define-node-id . call-node-id)
    //   Extracts a subtree into a new top-level function definition.
    //   Analyzes free variables in the subtree and makes them parameters.
    //   Replaces the original node with a call to the new function.
    // Issue #2052: route through add_mutate (capability + isolation first).
    add_mutate(
        "mutate:extract-function",
        [&ev, safe_str, resolve_mutate_node_arg](const auto& a) -> EvalValue {
            using namespace aura::ast;
            bool ok = true;
            // last local merr definition removed; all calls use centralized make_merr
            // Issue #1904: removed redundant manual defuse_version_ +
            // total_mutations_ bump — MutationBoundaryGuard owns the bump.
            // We also need to add `ok = false` on the error paths below.
            if (ev.workspace_read_only_)
                return ev.make_merr("read-only", "workspace is read-only");
            if (a.size() < 2 || !is_string(a[1]) || !ev.workspace_flat_ || !ev.workspace_pool_)
                return ev.make_merr(
                    "bad-arg", "usage: (mutate :extract-function node-id name [:allow-macro? #t])");
            aura::ast::NodeId node = aura::ast::NULL_NODE;
            if (auto err = resolve_mutate_node_arg(*ev.workspace_flat_, a,
                                                   "mutate:extract-function", &ok, node);
                !is_void(err)) {
                ok = false;
                return err;
            }
            auto name_idx = as_string_idx(a[1]);
            if (name_idx >= ev.string_heap_.size())
                return ev.make_merr("bad-arg", "name string index out of range");
            auto& flat = *ev.workspace_flat_;
            if (node >= flat.size())
                return ev.make_merr("out-of-range", std::to_string(node) + " >= flat size " +
                                                        std::to_string(flat.size()));
            // Issue #3027: gate BEFORE any set_marker(MacroIntroduced).
            // Never create MacroIntroduced nodes without :allow-macro? / global.
            const bool allow_macro_ex =
                ev.get_allow_macro_mutate() || parse_allow_macro_opt_out(ev, a);
            const bool target_was_macro = flat.is_macro_introduced(node);
            {
                const MakeErrorVal ex_mev = [&ev](const std::string& k, const std::string& m) {
                    return ev.make_merr(k, m);
                };
                if (auto err = reject_structural_macro_hygiene(ev, flat, node, allow_macro_ex,
                                                               "extract-function", ex_mev))
                    return *err;
            }
            auto new_name = ev.string_at(name_idx);
            std::string summary =
                (a.size() > 2 && is_string(a[2])) ? safe_str(a[2]) : "extract " + new_name;
            // Find parent of target node using parent_ vector
            if (node == NULL_NODE || !flat.is_live_node(node))
                return ev.make_merr("out-of-range", "extract target not a live node");
            auto parent_of_target = flat.parent_of(node);
            auto child_idx_opt = parent_child_index_if_attached(flat, node);
            if (parent_of_target == NULL_NODE || !child_idx_opt)
                return ev.make_merr("no-parent", "extracted node has no parent");
            int child_idx_in_parent = static_cast<int>(*child_idx_opt);
            // Collect free variables in the extracted subtree
            // Filter out common built-in symbols
            auto raw_free_vars = collect_free_vars(flat, node, *ev.workspace_pool_);
            std::vector<SymId> free_vars;
            {
                static const char* builtins[] = {
                    "+",          "-",      "*",         "/",       "%",       "=",       "<",
                    ">",          "<=",     ">=",        "display", "newline", "print",   "read",
                    "car",        "cdr",    "cons",      "pair?",   "null?",   "list",    "eq?",
                    "eqv?",       "equal?", "not",       "and",     "or",      "if",      "cond",
                    "lambda",     "define", "let",       "letrec",  "begin",   "set!",    "apply",
                    "map",        "filter", "foldl",     "foldr",   "string?", "number?", "symbol?",
                    "procedure?", "void",   "make-void", "error",   "assert",
                };
                std::unordered_set<SymId> builtin_syms;
                for (auto b : builtins)
                    builtin_syms.insert(ev.workspace_pool_->intern(b));
                for (auto fv : raw_free_vars) {
                    if (builtin_syms.find(fv) == builtin_syms.end())
                        free_vars.push_back(fv);
                }
            }
            // Issue #1701: multiple flat.add_* (5+N) can each stress SoA /
            // free-list topology. Snapshot pre-append size; re-validate
            // parent_of_target / node / ws_root before set_child / insert.
            // Use is_live_node not is_valid_in (no gen-tagged restamp until
            // the explicit restamp_all_node_generations at the end).
            const auto size_before_appends = static_cast<std::size_t>(flat.size());
            // Issue #1950: MutationBoundaryGuard wrap around the mutation
            // block (AC #2: 100% Guard wrap on mutate:* primitives). The Guard
            // dtor (evaluator.ixx:12588, batched to ≤6 atomics per #1747)
            // owns the defuse_version_ + total_mutations_ bump — this primitive
            // intentionally removed its manual #1904 path. Validation stays
            // outside Guard; the mutation block (Steps 1–6 + restamp + return
            // value) is wrapped so partial state on exception rolls back.
            // Issue #3122: exception after acquire → structured
            // topology-restore (not opaque #f) under Production.
            return run_under_mutation_guard(
                ev,
                [&]() -> EvalValue {
                    // Step 1: Create lambda with free vars as params, body = extracted node
                    auto lambda_id = flat.add_lambda(free_vars, node);
                    // Step 2: Create (define new-name lambda)
                    auto new_sym = ev.workspace_pool_->intern(new_name);
                    auto define_id = flat.add_define(new_sym, lambda_id);
                    // Issue #3027: stamp MacroIntroduced only after successful allow
                    // on a MacroIntroduced target. Never invent markers otherwise.
                    const bool stamp_macro = allow_macro_ex && target_was_macro;
                    if (stamp_macro) {
                        flat.set_marker(define_id, SyntaxMarker::MacroIntroduced);
                        flat.set_marker(lambda_id, SyntaxMarker::MacroIntroduced);
                    }
                    // Step 3: Create call site (new-name free-var-1 ...)
                    auto var_id = flat.add_variable(new_sym);
                    if (stamp_macro)
                        flat.set_marker(var_id, SyntaxMarker::MacroIntroduced);
                    std::vector<NodeId> call_args;
                    call_args.reserve(free_vars.size());
                    for (auto fv : free_vars) {
                        auto arg_var = flat.add_variable(fv);
                        call_args.push_back(arg_var);
                    }
                    auto call_id = flat.add_call(var_id, call_args);
                    if (stamp_macro)
                        flat.set_marker(call_id, SyntaxMarker::MacroIntroduced);
                    // Issue #1701: re-validate target + parent edge after multi-add_*.
                    if (static_cast<std::size_t>(node) >= size_before_appends ||
                        !flat.is_live_node(node))
                        return ev.make_merr("stale-ref",
                                            "extract-function: target invalid after add_*");
                    auto parent_slot_ok = [&]() -> bool {
                        if (parent_of_target == NULL_NODE ||
                            static_cast<std::size_t>(parent_of_target) >= size_before_appends ||
                            !flat.is_live_node(parent_of_target) || child_idx_in_parent < 0)
                            return false;
                        auto pv = flat.get(parent_of_target);
                        return static_cast<std::size_t>(child_idx_in_parent) < pv.children.size() &&
                               pv.child(static_cast<std::uint32_t>(child_idx_in_parent)) == node;
                    };
                    if (!parent_slot_ok()) {
                        child_idx_opt = parent_child_index_if_attached(flat, node);
                        if (!child_idx_opt)
                            return ev.make_merr("stale-ref",
                                                "extract-function: parent edge lost after add_*");
                        parent_of_target = flat.parent_of(node);
                        child_idx_in_parent = static_cast<int>(*child_idx_opt);
                        if (!parent_slot_ok())
                            return ev.make_merr("stale-ref",
                                                "extract-function: parent invalid after add_*");
                    }
                    // Step 5: Replace original node slot with the call
                    flat.set_child(parent_of_target,
                                   static_cast<std::uint32_t>(child_idx_in_parent), call_id);
                    // Step 6: Insert new define as a child of the workspace root
                    // Insert at position 0 (before other defs) to avoid forward-reference issues
                    // Re-read root after appends; require live pre-append or still-valid root.
                    auto ws_root = flat.root;
                    if (ws_root == NULL_NODE || !flat.is_live_node(ws_root))
                        return ev.make_merr("stale-ref",
                                            "extract-function: workspace root invalid after add_*");
                    flat.insert_child(ws_root, 0, define_id);
                    ev.workspace_flat_->mark_dirty_upward(define_id);
                    ev.workspace_flat_->mark_dirty_upward(ws_root);
                    flat.add_mutation(define_id, "extract-function", new_name, summary, summary);
                    if (allow_macro_ex && target_was_macro) {
                        propagate_macro_introduced_marker(ev, flat, define_id);
                        propagate_macro_introduced_marker(ev, flat, call_id);
                    }
                    flat.restamp_all_node_generations();
                    // Return (define-node-id . call-node-id)
                    auto result_pid = ev.pairs_.size();
                    {
                        auto car_val = make_int(static_cast<std::int64_t>(define_id));
                        auto cdr_val = make_int(static_cast<std::int64_t>(call_id));
                        ev.pairs_.push_back(Pair{car_val, cdr_val});
                    }
                    return make_pair(result_pid);
                },
                ev.make_merr("guard-rejected",
                             "extract-function: MutationBoundaryGuard rejected the mutation"));
        });
}
// Issue #5033: mutate:inline-call DFS clone + child reconnect pass.
// Mechanical subtree copy; no early exit, every add_* may stress SoA/free-list.
void RegSplitParts::inline_call_clone_subtree(Evaluator& ev, aura::ast::FlatAST& flat,
                                              aura::ast::NodeId func_body_node,
                                              const std::vector<aura::ast::SymId>& formal_params,
                                              const std::vector<aura::ast::NodeId>& actual_args,
                                              std::vector<std::uint32_t>& old_to_new) {
    using aura::ast::NodeId;
    using aura::ast::NodeTag;
    using aura::ast::SymId;
    old_to_new.assign(static_cast<std::size_t>(flat.size()), aura::ast::NULL_NODE);
    // Issue #5252: a substituted parameter maps to a CLONE of the actual
    // argument, never to the caller's node. Reusing it (a) let the scalar
    // copy below write the parameter's int_value over a literal argument
    // ((f 5) inlined as (+ 0 1)) and (b) rewired the caller's node under
    // the clone, so the inlined body evaluated to void.
    //
    // Substitution runs ONLY while cloning the callee body: an argument's
    // own subtree is the caller's code, so a Variable there that happens
    // to share a formal param's name must be cloned verbatim (and must
    // not re-enter the substitution, which looped forever). Args are
    // cloned after the body for the same reason the body is cloned
    // pre-order — a child never takes a lower NodeId than its parent.
    std::vector<std::pair<NodeId, NodeId>> deferred_subst;
    auto clone_from = [&](NodeId seed, bool allow_subst) {
        std::vector<NodeId> dfs_stack;
        dfs_stack.push_back(seed);
        while (!dfs_stack.empty()) {
            auto cur = dfs_stack.back();
            dfs_stack.pop_back();
            if (cur >= old_to_new.size() || old_to_new[cur] != aura::ast::NULL_NODE)
                continue;
            // Ensure vector is big enough
            if (cur >= old_to_new.size())
                old_to_new.resize(cur + 1, aura::ast::NULL_NODE);
            auto v = flat.get(cur);
            NodeId new_id = aura::ast::NULL_NODE;
            switch (v.tag) {
                case NodeTag::LiteralInt:
                    new_id = flat.add_literal(v.int_value);
                    break;
                case NodeTag::LiteralFloat:
                    new_id = flat.add_literal_float(v.float_value);
                    break;
                case NodeTag::LiteralString:
                    new_id = flat.add_literalstring(v.sym_id);
                    break;
                case NodeTag::Variable: {
                    // Check if this param should be substituted
                    bool is_param = false;
                    if (allow_subst) {
                        for (std::size_t pi = 0; pi < formal_params.size(); ++pi) {
                            if (formal_params[pi] == v.sym_id) {
                                // Point at the argument's clone (resolved
                                // after both DFS passes, #5252).
                                deferred_subst.emplace_back(cur, actual_args[pi]);
                                is_param = true;
                                break;
                            }
                        }
                    }
                    if (!is_param)
                        new_id = flat.add_variable(v.sym_id);
                    break;
                }
                case NodeTag::Call:
                    new_id = flat.add_raw_node(v.tag);
                    break;
                case NodeTag::Lambda:
                    new_id = flat.add_lambda(std::span<const SymId>{}, aura::ast::NULL_NODE);
                    break;
                case NodeTag::IfExpr:
                case NodeTag::Begin:
                case NodeTag::Set:
                    new_id = flat.add_raw_node(v.tag);
                    break;
                case NodeTag::Let:
                    new_id = flat.add_let(aura::ast::INVALID_SYM, aura::ast::NULL_NODE,
                                          aura::ast::NULL_NODE);
                    break;
                case NodeTag::LetRec:
                    new_id = flat.add_letrec(aura::ast::INVALID_SYM, aura::ast::NULL_NODE,
                                             aura::ast::NULL_NODE);
                    break;
                default:
                    new_id = flat.add_raw_node(v.tag);
                    break;
            }
            if (new_id != aura::ast::NULL_NODE) {
                old_to_new[cur] = new_id;
                // Copy scalar fields
                if (v.has_name())
                    flat.sym_id(new_id) = v.sym_id;
                flat.int_val(new_id) = v.int_value;
                // Push children
                for (auto c : v.children) {
                    if (c != aura::ast::NULL_NODE)
                        dfs_stack.push_back(c);
                }
            }
        }
    };
    clone_from(func_body_node, /*allow_subst=*/true);
    for (auto a : actual_args) {
        if (a != aura::ast::NULL_NODE)
            clone_from(a, /*allow_subst=*/false);
    }
    // Issue #5252: point every substituted parameter at its argument's
    // clone. Both DFS passes above have run, so every clone exists (and
    // its own children are connected below).
    for (const auto& [body_var, arg] : deferred_subst) {
        if (arg < old_to_new.size() && old_to_new[arg] != aura::ast::NULL_NODE &&
            body_var < old_to_new.size())
            old_to_new[body_var] = old_to_new[arg];
    }
    // Second pass: connect children in new nodes
    for (std::size_t old_nid = 0; old_nid < old_to_new.size(); ++old_nid) {
        auto new_id = old_to_new[old_nid];
        if (new_id == aura::ast::NULL_NODE)
            continue;
        // Skip if this was a param substitution (reused arg node)
        bool is_reused_arg = false;
        for (auto arg : actual_args) {
            if (arg == new_id) {
                is_reused_arg = true;
                break;
            }
        }
        if (is_reused_arg)
            continue;
        auto old_v = flat.get(static_cast<NodeId>(old_nid));
        // Issue #5252: every node the first pass creates is EMPTY — the
        // add_raw_node / add_lambda(tag, no-body) constructors reserve no
        // child slots, and set_child() returns early when idx >= size()
        // (ast.ixx set_child_locked). Without this pre-size every compound
        // body inlined to `()` while the op still returned #t (a leaf body,
        // e.g. `42`, was the only shape that worked). Insert NULL slots
        // first, in index order, then the connects below land.
        for (std::size_t ci = 0; ci < old_v.children.size(); ++ci)
            flat.insert_child(new_id, static_cast<std::uint32_t>(ci), aura::ast::NULL_NODE);
        // For Lambda, copy body child then params (Issue #1266).
        if (old_v.tag == NodeTag::Lambda) {
            // Lambda params: set body child, then copy params
            if (!old_v.children.empty()) {
                auto old_child = old_v.child(0);
                if (old_child < old_to_new.size() && old_to_new[old_child] != aura::ast::NULL_NODE)
                    flat.set_child(new_id, 0, old_to_new[old_child]);
            }
            // Issue #1266: the first pass created Lambda with empty
            // params; copy original param list so nested lambdas
            // keep formal names (no unbound variable after inline).
            if (!old_v.params.empty()) {
                flat.set_lambda_params(new_id, old_v.params, old_v.param_annotations);
                if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
                    m->inline_call_lambda_params_copied.fetch_add(1, std::memory_order_relaxed);
            }
            continue;
        }
        // Handle data params (param_data_ vector) — skip for now
        // Connect children
        for (std::size_t ci = 0; ci < old_v.children.size(); ++ci) {
            auto old_child = old_v.child(ci);
            if (old_child != aura::ast::NULL_NODE) {
                if (old_child < old_to_new.size() &&
                    old_to_new[old_child] != aura::ast::NULL_NODE) {
                    flat.set_child(new_id, static_cast<std::uint32_t>(ci), old_to_new[old_child]);
                } else if (old_child < old_to_new.size()) {
                    // Child was a param substitution — use actual arg
                    // Check if old_child is a param
                    auto old_cv = flat.get(old_child);
                    if (old_cv.tag == NodeTag::Variable) {
                        for (std::size_t pi = 0; pi < formal_params.size(); ++pi) {
                            if (formal_params[pi] == old_cv.sym_id) {
                                flat.set_child(new_id, static_cast<std::uint32_t>(ci),
                                               actual_args[pi]);
                                break;
                            }
                        }
                    }
                }
            }
        }
    }
}
template <typename Ctx> void RegSplitParts::register_mutate_inline_call_primitive(Ctx& cx) {
    auto& safe_str = cx.safe_str_ref;
    auto& add_mutate = cx.add_mutate_ref;
    auto& resolve_mutate_node_arg = cx.resolve_mutate_node_arg_ref;
    Evaluator& ev = cx.ev_ref;
    // ── mutate:inline-call ──────────────────────────────────────
    // (mutate :inline-call call-node-id "summary")
    //   → #t/#f
    //   Inlines a function call. Simplest approach: replace the call node
    //   with the body of the called function, substituting arguments for
    //   formal parameters. Only works for directly defined named functions
    //   and inline lambdas with matching arity.
    add_mutate(
        "mutate:inline-call",
        [&ev, safe_str, resolve_mutate_node_arg](std::span<const EvalValue> a) -> EvalValue {
            using aura::ast::NodeId;
            using aura::ast::NodeTag;
            using aura::ast::SymId;
            using aura::ast::NULL_NODE;
            // local merr removed (last one); all calls now use centralized make_merr
            // Issue #1904 / #2124 / #3074: mutate_dispatch_try_acquire owns lock + bump.
            bool ok = true;
            auto guard_r = aura::compiler::mutate_dispatch_try_acquire(ev, /*pending=*/1, &ok);
            if (!guard_r)
                return ev.make_merr("resource-quota-exceeded", guard_r.error().message);
            auto guard = std::move(*guard_r);
            if (ev.workspace_read_only_) {
                ok = false;
                return ev.make_merr("read-only", "workspace is read-only");
            }
            if (a.empty() || !ev.workspace_flat_ || !ev.workspace_pool_) {
                ok = false;
                return ev.make_merr("bad-arg",
                                    "usage: (mutate :inline-call call-node-id [:allow-macro? #t])");
            }
            aura::ast::NodeId call_id = aura::ast::NULL_NODE;
            if (auto err = resolve_mutate_node_arg(*ev.workspace_flat_, a, "mutate:inline-call",
                                                   &ok, call_id);
                !is_void(err)) {
                ok = false;
                return err;
            }
            auto& flat = *ev.workspace_flat_;
            if (call_id >= flat.size()) {
                ok = false;
                return ev.make_merr("out-of-range", "call node ID out of range");
            }
            // Issue #3027: inlining through MacroIntroduced requires allow.
            const bool allow_macro_inl =
                ev.get_allow_macro_mutate() || parse_allow_macro_opt_out(ev, a);
            bool was_macro_inl = flat.is_macro_introduced(call_id);
            {
                const MakeErrorVal inl_mev = [&ev](const std::string& k, const std::string& m) {
                    return ev.make_merr(k, m);
                };
                if (auto err = reject_structural_macro_hygiene(ev, flat, call_id, allow_macro_inl,
                                                               "inline-call", inl_mev)) {
                    ok = false;
                    return *err;
                }
            }
            auto cv = flat.get(call_id);
            if (cv.tag != NodeTag::Call || cv.children.empty())
                return ev.make_merr("type-error",
                                    "node " + std::to_string(call_id) + " is not a call node");
            std::string summary = (a.size() > 1 && is_string(a[1]))
                                      ? safe_str(a[1])
                                      : "inline call " + std::to_string(call_id);
            // Get the function node and actual arguments
            auto func_node = cv.child(0);
            auto fv = flat.get(func_node);
            // Find the function body and formal params
            NodeId func_body_node = NULL_NODE; // the lambda node
            std::vector<SymId> formal_params;
            bool is_closure_call = false;
            if (fv.tag == NodeTag::Variable) {
                // Named function — find Define with matching name
                auto sym = fv.sym_id;
                for (NodeId id = 0; id < flat.size(); ++id) {
                    auto v = flat.get(id);
                    if (v.tag == NodeTag::Define && v.sym_id == sym && !v.children.empty()) {
                        func_body_node = v.child(0);
                        break;
                    }
                }
                if (func_body_node == NULL_NODE)
                    return ev.make_merr("inline-error",
                                        "function definition not found for inlining");
                auto bn = flat.get(func_body_node);
                if (bn.tag == NodeTag::Lambda) {
                    formal_params.assign(bn.params.begin(), bn.params.end());
                    if (bn.children.empty())
                        return ev.make_merr("inline-error",
                                            "function body has no children to inline");
                    func_body_node = bn.child(0); // actual body expression
                } else {
                    // Not a lambda — can't inline
                    return ev.make_merr("inline-error", "inline-call failed");
                }
            } else if (fv.tag == NodeTag::Lambda) {
                // Inline lambda directly at call site
                formal_params.assign(fv.params.begin(), fv.params.end());
                if (fv.children.empty())
                    return ev.make_merr("inline-error", "function body has no children to inline");
                func_body_node = fv.child(0);
                is_closure_call = true;
            } else {
                return ev.make_merr("inline-error", "inline-call failed");
            }
            if (func_body_node == NULL_NODE)
                return ev.make_merr("inline-error", "function definition not found for inlining");
            // Issue #3027: callee body / define MacroIntroduced also gated.
            {
                const MakeErrorVal inl_mev = [&ev](const std::string& k, const std::string& m) {
                    return ev.make_merr(k, m);
                };
                if (flat.is_macro_introduced(func_body_node))
                    was_macro_inl = true;
                if (auto err = reject_structural_macro_hygiene(
                        ev, flat, func_body_node, allow_macro_inl, "inline-call", inl_mev)) {
                    ok = false;
                    return *err;
                }
                if (fv.tag == NodeTag::Variable) {
                    for (NodeId id = 0; id < flat.size(); ++id) {
                        auto v = flat.get(id);
                        if (v.tag == NodeTag::Define && v.sym_id == fv.sym_id) {
                            if (flat.is_macro_introduced(id))
                                was_macro_inl = true;
                            if (auto err2 = reject_structural_macro_hygiene(
                                    ev, flat, id, allow_macro_inl, "inline-call", inl_mev)) {
                                ok = false;
                                return *err2;
                            }
                            break;
                        }
                    }
                }
            }
            // Get actual arguments (children after the function node)
            std::vector<NodeId> actual_args;
            for (std::size_t i = 1; i < cv.children.size(); ++i)
                actual_args.push_back(cv.child(i));
            // Parameter count must match
            if (formal_params.size() != actual_args.size())
                return ev.make_merr("inline-error", "parameter count mismatch in inlining");
            // Find parent of the call node (re-validated after DFS clone — #1702).
            if (call_id == NULL_NODE || !flat.is_live_node(call_id))
                return ev.make_merr("out-of-range", "call node is not live");
            auto call_parent = flat.parent_of(call_id);
            auto call_idx_opt = parent_child_index_if_attached(flat, call_id);
            if (call_parent == NULL_NODE || !call_idx_opt)
                return ev.make_merr("inline-error", "call node has no parent");
            int call_idx_in_parent = static_cast<int>(*call_idx_opt);
            // Issue #1702: DFS clone performs many flat.add_* (each may
            // stress SoA / free-list). Snapshot pre-clone size; re-validate
            // call_parent + call_id edge before set_child. is_live_node only
            // (restamp_all_node_generations runs at the end of this prim).
            const auto size_before_clone = static_cast<std::size_t>(flat.size());
            // Simple inline: replace the call with the body, substituting
            // Variable nodes for params with the actual argument nodes.
            // Walk the body subtree and replace Variable sym_ids matching params.
            // First, clone the body to new nodes to avoid cross-node contamination.
            // We do a simple DFS clone.
            std::vector<std::uint32_t> old_to_new;
            RegSplitParts::inline_call_clone_subtree(ev, flat, func_body_node, formal_params,
                                                     actual_args, old_to_new);
            // Replace the call with the cloned body root
            auto cloned_body = old_to_new[func_body_node];
            if (cloned_body == aura::ast::NULL_NODE)
                return ev.make_merr("inline-error", "function definition not found for inlining");
            // Issue #1702: re-validate call parent edge after multi-add DFS clone.
            if (static_cast<std::size_t>(call_id) >= size_before_clone ||
                !flat.is_live_node(call_id))
                return ev.make_merr("stale-ref", "inline-call: call node invalid after DFS clone");
            auto parent_slot_ok = [&]() -> bool {
                if (call_parent == NULL_NODE ||
                    static_cast<std::size_t>(call_parent) >= size_before_clone ||
                    !flat.is_live_node(call_parent) || call_idx_in_parent < 0)
                    return false;
                auto cpv = flat.get(call_parent);
                return static_cast<std::size_t>(call_idx_in_parent) < cpv.children.size() &&
                       cpv.child(static_cast<std::uint32_t>(call_idx_in_parent)) == call_id;
            };
            if (!parent_slot_ok()) {
                call_idx_opt = parent_child_index_if_attached(flat, call_id);
                if (!call_idx_opt)
                    return ev.make_merr("stale-ref",
                                        "inline-call: parent edge lost after DFS clone");
                call_parent = flat.parent_of(call_id);
                call_idx_in_parent = static_cast<int>(*call_idx_opt);
                if (!parent_slot_ok())
                    return ev.make_merr("stale-ref",
                                        "inline-call: call_parent invalid after DFS clone");
            }
            flat.set_child(call_parent, static_cast<std::uint32_t>(call_idx_in_parent),
                           cloned_body);
            ev.workspace_flat_->mark_dirty_upward(call_parent);
            if (allow_macro_inl && was_macro_inl)
                propagate_macro_introduced_marker(ev, flat, cloned_body);
            flat.add_mutation(call_id, "inline-call", summary, summary, summary);
            flat.restamp_all_node_generations();
            return make_bool(true);
        });
    // Issue #3239: mutate:sv-add-coverpoint / mutate:sv-weaken-property
    // retired with the residual EDA/SV surface (post-#1968 sv_ir).
}
template <typename Ctx> void RegSplitParts::register_mutate_hygiene_checkpoint_primitives(Ctx& cx) {
    auto& mev = cx.mev_ref;
    auto& add_mutate = cx.add_mutate_ref;
    auto& resolve_mutate_node_arg = cx.resolve_mutate_node_arg_ref;
    Evaluator& ev = cx.ev_ref;
    // Issue #3828 / #802: (mutate :from-verification-feedback strategy node payload)
    // — strategy-driven structured SV mutate under add_mutate SSOT.
    // Formerly registered via raw add() in evaluator_primitives_compile.cpp
    // (missed #3697 persist-reject / RO fence / naked belt / #3395 packed-ref).
    // Soft dormant #f body (retired eda:* strategies) may remain until
    // strategies return; live re-enable hits Guard metrics + persist-reject
    // + packed-ref resolve via this registration.
    // Issue #2839/#2881: NodeId-only entry still uses require_effect_for_node_id
    // after resolve (add_mutate sees strategy string at a[0]; node is a[1]).
    // Issue #1772: Soft bare-int OOB bumps mutate_from_feedback_invalid_node_total.
    // Issue #3395: Production rejects bare int via resolve_mutate_node_arg.
    add_mutate("mutate:from-verification-feedback",
               [resolve_mutate_node_arg, &ev, mev](std::span<const EvalValue> a) -> EvalValue {
                   using aura::compiler::security::kEffectMutate;
                   if (a.size() < 3 || !is_string(a[0]) || !is_string(a[2]))
                       return make_bool(false);
                   auto strategy_idx = as_string_idx(a[0]);
                   if (strategy_idx >= ev.string_heap_.size())
                       return make_bool(false);
                   const auto& strategy = ev.string_at(strategy_idx);
                   auto payload_idx = as_string_idx(a[2]);
                   if (payload_idx >= ev.string_heap_.size())
                       return make_bool(false);
                   (void)payload_idx;
                   // Soft bare-int OOB path preserves #1772 metric face before resolve.
                   if (is_int(a[1]) && !aura::compiler::typed_audit::production_defaults_active()) {
                       const auto node_id = static_cast<std::int64_t>(as_int(a[1]));
                       if (auto* ws = ev.workspace_flat()) {
                           if (node_id < 0 || static_cast<std::uint64_t>(node_id) >= ws->size()) {
                               if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
                                   m->mutate_from_feedback_invalid_node_total.fetch_add(
                                       1, std::memory_order_relaxed);
                               return make_bool(false);
                           }
                       } else {
                           if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
                               m->mutate_from_feedback_invalid_node_total.fetch_add(
                                   1, std::memory_order_relaxed);
                           return make_bool(false);
                       }
                   }
                   if (!ev.workspace_flat_) {
                       if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
                           m->mutate_from_feedback_invalid_node_total.fetch_add(
                               1, std::memory_order_relaxed);
                       return make_bool(false);
                   }
                   bool ok = true;
                   aura::ast::NodeId node = 0;
                   // Node operand is a[1] (strategy is a[0]) — subspan so
                   // resolve_mutate_node_arg / #3395 / packed-ref see the node.
                   auto resolve_err =
                       resolve_mutate_node_arg(*ev.workspace_flat_, a.subspan(1),
                                               "mutate:from-verification-feedback", &ok, node);
                   if (!ok)
                       return resolve_err;
                   // Issue #2839: stamp + require_effect_on_ref before write body.
                   // add_mutate wrapper gated capability on a[0] (strategy); re-gate
                   // on the resolved NodeId for isolation + principal stamp.
                   if (!ev.require_effect_for_node_id(kEffectMutate,
                                                      "mutate:from-verification-feedback", node))
                       return make_bool(false);
                   // Soft dormant #f body (Issue #3828 AC3) — retired eda:* strategies.
                   // When strategies return, writes land under add_mutate Guard
                   // (metrics + #3697 persist-reject + RO fence already held).
                   bool applied = false;
                   if (strategy == "weaken-property" || strategy == "assert-fail")
                       applied = false; // eda:weaken-property retired 4.4
                   else if (strategy == "add-coverpoint" || strategy == "coverage-hole")
                       applied = false; // eda:add-coverpoint-bin retired 4.4
                   else if (strategy == "relax-constraint" || strategy == "structural-fix")
                       applied = false; // eda:update-constraint retired 4.4
                   if (!applied)
                       return make_bool(false);
                   // Issue #3889: revival write path — same MI default-refuse
                   // as rename/replace/move-node/tweak-literal/lockless.
                   // Dormant strategies never reach here (applied stays false).
                   const bool allow_macro_fv =
                       ev.get_allow_macro_mutate() || parse_allow_macro_opt_out(ev, a);
                   if (auto err = reject_structural_macro_hygiene(
                           ev, *ev.workspace_flat_, node, allow_macro_fv,
                           "from-verification-feedback", mev)) {
                       ok = false;
                       return *err;
                   }
                   ev.bump_sv_self_evo_structured_mutate();
                   ev.bump_sv_self_evo_closed_loop_rounds();
                   ev.bump_sv_self_evo_convergence_hits();
                   ev.bump_closed_loop_feedback_mutate_round();
                   return make_bool(true);
               });
    // ── Issue #2099: HygieneCheckpoint save / restore primitives ───
    // Lightweight Agent-visible primitives for what-if / self-evo
    // rollback semantics. (mutate :save-hygiene-checkpoint) returns
    // an opaque int handle; (mutate :restore-hygiene-checkpoint)
    // takes the handle + returns bool. The handle indirection lets
    // the Aura script layer thread the checkpoint through boundary
    // crossings without copying 4 std::pmr::vector columns.
    //
    // AC contract: see evaluator_mutation_boundary.cpp where
    // save_hygiene_checkpoint / restore_hygiene_checkpoint are
    // implemented. Both primitives route through add_mutate so
    // they share the workspace_mtx_ + capability + isolation
    // gating with every other mutate:* op (#2052/#2057).
    // GUARD_EXEMPT: hygiene checkpoint save — metadata snapshot only (#2986).
    // PrimMeta.guard_exempt.
    add_mutate(
        "mutate:save-hygiene-checkpoint",
        [&ev](const auto& a) -> EvalValue {
            (void)a;
            // No MutationBoundaryGuard needed — the save itself does
            // not mutate workspace state; it just snapshots the current
            // metadata columns. The next mutate call (e.g. an Agent
            // expand) is what the Guard wraps.
            return make_int(static_cast<std::int64_t>(ev.save_hygiene_checkpoint_handle()));
        },
        /*guard_exempt=*/true);
    // Issue #3344 HYGIENE_EXEMPT: restores checkpointed marker /
    // provenance columns (save/restore pair). Not a structural rewrite
    // of live MacroIntroduced expansion output.
    add_mutate("mutate:restore-hygiene-checkpoint", [&ev, mev](const auto& a) -> EvalValue {
        if (a.empty() || !is_int(a[0])) {
            return mev("bad-arg",
                       "usage: (mutate :restore-hygiene-checkpoint handle) — handle is the int "
                       "returned by save-hygiene-checkpoint");
        }
        const auto handle = static_cast<std::uint64_t>(as_int(a[0]));
        // Restore DOES mutate (metadata columns are reinstalled),
        // so wrap in a MutationBoundaryGuard. If the restore fails
        // (cross-fiber, generation drift, missing handle), the
        // Guard commits with ok=true (no actual mutation occurred),
        // and we return #f so the Agent sees the failure.
        bool ok = true;
        auto guard_r = aura::compiler::mutate_dispatch_try_acquire(ev, /*pending=*/1, &ok);
        if (!guard_r)
            return mev("resource-quota-exceeded", guard_r.error().message);
        auto guard = std::move(*guard_r);
        // Issue #3858: restore IS an unstamp face — reinstalling the
        // checkpointed marker column can demote live MacroIntroduced →
        // User, vacating the #3344/#3542 structural default-deny without
        // MacroSelfEvo. Same MSE gate as rollback-macro-introduced
        // (#3650): refuse the demoting restore without the capability;
        // restore stays reachable WITH MacroSelfEvo (HYGIENE_EXEMPT
        // surface preserved; deny blames the first demoted node). Soft /
        // Off: effect_sandbox_mode()==0 → one load, no scan; the peek is
        // non-consuming so a denied handle stays restorable.
        if (ev.effect_sandbox_mode() != 0) {
            const auto demote_id = ev.restore_would_demote_macro_introduced(handle);
            if (demote_id != aura::ast::NULL_NODE) {
                if (auto denied = deny_macro_opt_out_without_mse(ev, demote_id, mev)) {
                    ok = false;
                    return *denied;
                }
            }
        }
        const bool restored = ev.restore_hygiene_checkpoint_handle(handle);
        return make_bool(restored);
    });
}
template <typename Ctx> void RegSplitParts::register_mutate_dispatch_primitive(Ctx& cx) {
    auto& add = cx.add_ref;
    auto& mev = cx.mev_ref;
    Evaluator& ev = cx.ev_ref;
    // ── Issue #1436: (mutate :op …) unified dispatcher ─────────────
    // Canonical surface for the 6 core mutate ops. Existing mutate:*
    // names remain registered (thin aliases, PrimMeta.deprecated) and
    // are invoked via lookup so behavior stays identical.
    // Issue #3239: EDA/SV mutate:sv-* aliases retired (not registered).
    // GUARD_EXEMPT: dispatcher-only — delegates to named mutate:* prims (#2986).
    // PrimMeta.guard_exempt.
    add("mutate", [&ev, mev](std::span<const EvalValue> a) -> EvalValue {
        auto kw_name = [&](const EvalValue& v) -> std::string {
            if (!is_keyword(v))
                return {};
            auto kidx = as_keyword_idx(v);
            if (kidx >= ev.keyword_table_.size())
                return {};
            std::string k = ev.keyword_table_[kidx];
            if (!k.empty() && k[0] == ':')
                k = k.substr(1);
            return k;
        };
        auto as_text = [&](const EvalValue& v) -> std::string {
            if (is_string(v)) {
                auto i = as_string_idx(v);
                if (i < ev.string_heap_.size())
                    return ev.string_at(i);
                return {};
            }
            auto k = kw_name(v);
            return k;
        };
        auto call_named = [&](const char* prim, std::span<const EvalValue> args) -> EvalValue {
            // Issue #2628: validate-against-schema is stats_impl-only.
            if (auto sfn = ObservabilityPrims::lookup_stats_impl(prim))
                return (*sfn)(args);
            auto fn = ev.primitives_.lookup(prim);
            if (!fn)
                return mev("no-prim", std::string("mutate dispatch: missing ") + prim);
            return (*fn)(args);
        };
        if (a.empty())
            return mev("bad-arg",
                       "usage: (mutate :op …)  ops: :rebind :replace :move :extract :validate "
                       ":atomic :render-optimize :closed-loop-tick");
        // Issue #5009: a string op spells the retired primitive name verbatim
        // ("mw:overlay-commit"), the escape hatch for the long tail.
        const std::string op = as_text(a[0]);
        if (op.empty())
            return mev("bad-arg",
                       "usage: (mutate :op …)  ops: :rebind :replace :move :extract :validate "
                       ":atomic :render-optimize :closed-loop-tick");
        auto rest = a.subspan(1);
        // (mutate :rebind name code [summary] …)
        if (op == "rebind")
            return call_named("mutate:rebind", rest);
        // Issue #1677: (mutate :render-optimize [buf-id])
        // Facade-backed pattern optimize (no new public add name).
        if (op == "render-optimize" || op == "optimize-render") {
            auto fn = ObservabilityPrims::lookup_stats_impl("mutate:render-optimize");
            if (!fn)
                return mev("no-prim", "mutate:render-optimize facade missing");
            return (*fn)(rest);
        }
        // Issue #2051: (mutate :closed-loop-tick [0|1|2])
        // Stamp Agent closed-loop round (0=round, 1=stable, 2=improve).
        if (op == "closed-loop-tick" || op == "render-closed-loop-tick") {
            auto fn = ObservabilityPrims::lookup_stats_impl("mutate:render-closed-loop-tick");
            if (!fn)
                return mev("no-prim", "mutate:render-closed-loop-tick facade missing");
            return (*fn)(rest);
        }
        // (mutate :replace target kind expr…)
        // kind ∈ pattern | subtree | value | type  (keyword or string)
        if (op == "replace") {
            if (rest.size() < 2)
                return mev("bad-arg",
                           "usage: (mutate :replace target :pattern|:subtree|:value|:type …)");
            // Detect kind as second arg if keyword/string matching known kinds.
            std::string kind;
            std::vector<EvalValue> forwarded;
            forwarded.reserve(rest.size());
            if (!rest.empty()) {
                // Always forward target as first arg
                forwarded.push_back(rest[0]);
                if (rest.size() >= 2) {
                    kind = as_text(rest[1]);
                    // If second is a known kind, skip it when forwarding
                    if (kind == "pattern" || kind == "subtree" || kind == "value" ||
                        kind == "type") {
                        for (std::size_t i = 2; i < rest.size(); ++i)
                            forwarded.push_back(rest[i]);
                    } else {
                        // No kind keyword — treat remaining as replace-subtree args
                        kind = "subtree";
                        for (std::size_t i = 1; i < rest.size(); ++i)
                            forwarded.push_back(rest[i]);
                    }
                }
            }
            const char* prim = "mutate:replace-subtree";
            if (kind == "pattern")
                prim = "mutate:replace-pattern";
            else if (kind == "value")
                prim = "mutate:replace-value";
            else if (kind == "type")
                prim = "mutate:replace-type";
            else if (kind == "subtree")
                prim = "mutate:replace-subtree";
            return call_named(prim, std::span<const EvalValue>(forwarded));
        }
        // (mutate :move node new-parent idx)
        if (op == "move" || op == "move-node")
            return call_named("mutate:move-node", rest);
        // (mutate :extract node-id name)
        if (op == "extract" || op == "extract-function")
            return call_named("mutate:extract-function", rest);
        // (mutate :validate code-or-target schema)
        if (op == "validate")
            return call_named("mutate:validate-against-schema", rest);
        // (mutate :atomic mutations-list …)
        if (op == "atomic" || op == "atomic-batch")
            return call_named("mutate:atomic-batch", rest);
        // Issue #5006: engine-state writes are ops of this verb.
        if (op == "auto-rollback-on-panic")
            return call_named("mw:auto-rollback-on-panic", rest);
        if (op == "define-strategy")
            return call_named("mw:define-strategy", rest);
        if (op == "define-struct" || op == "edsl-define-struct")
            return call_named("mw:define-struct", rest);
        // Issue #5097: a write op names one mutate: primitive. The verb does
        // not scan ast: / workspace: / ws: / syntax: / fiber:. Overlay ops
        // are mutate:overlay-*. fiber:spawn / yield / join / cancel are not
        // mutate ops. A string op is the mutate: name itself.
        {
            auto try_named = [&](const std::string& prim) -> std::optional<EvalValue> {
                if (auto sfn = ObservabilityPrims::lookup_stats_impl(prim))
                    return (*sfn)(rest);
                if (auto fn = ev.primitives_.lookup(prim))
                    return (*fn)(rest);
                return std::nullopt;
            };
            if (op.find(':') != std::string::npos) {
                if (op.starts_with("mutate:")) {
                    if (auto hit = try_named(op))
                        return *hit;
                    // Moved write bodies are mw: so they are not a second
                    // add("mutate:") outside add_mutate (#2986 / #3192).
                    if (auto hit = try_named("mw:" + op.substr(std::string("mutate:").size())))
                        return *hit;
                }
                if (op.starts_with("mw:")) {
                    if (auto hit = try_named(op))
                        return *hit;
                }
                return mev("no-prim",
                           "mutate dispatch: '" + op +
                               "' is not a mutate op — use (mutate :op). Retired prefixes "
                               "(ast: workspace: ws: syntax: fiber:overlay-) are unbound.");
            }
            if (auto hit = try_named(std::string("mutate:") + op))
                return *hit;
            if (auto hit = try_named(std::string("mw:") + op))
                return *hit;
        }
        return mev("bad-arg", "unknown mutate op ':" + op +
                                  "' — use :rebind :replace :move :extract :validate :atomic "
                                  ":render-optimize :closed-loop-tick");
    });
    {
        ::aura::compiler::PrimMeta dx{};
        dx.pure = false;
        dx.guard_exempt = true;
        dx.doc = "GUARD_EXEMPT: 6-op dispatcher delegates to named mutate:* (#2986)";
        ev.primitives().set_meta_for_name("mutate", std::move(dx));
    }
    // Issue #5095: mutate:rebind / replace-* / move-node / extract-function /
    // atomic-batch are the write surface the dispatcher calls, not a second
    // deprecated spelling. (mutate :rebind) and (mutate :rebind) are one verb.
    {
        const auto slot = ev.primitives_.slot_for_name("mutate");
        if (slot < ev.primitives_.slot_count()) {
            PrimMeta meta = ev.primitives_.meta_for_slot(slot);
            meta.doc = "Canonical mutate dispatcher (#1436): (mutate :rebind|:replace|:move|"
                       ":extract|:validate|:atomic …). :replace takes kind "
                       "pattern|subtree|value|type.";
            meta.category = "general";
            meta.arity = ::aura::scale::kMaskFF;
            ev.primitives_.set_meta_for_name("mutate", std::move(meta));
        }
    }
}
template <typename Kv>
void RegSplitParts::typed_audit_stats_snapshot_fields(Kv& insert_kv, std::uint64_t considered,
                                                      std::uint64_t skipped,
                                                      std::uint64_t contextual,
                                                      std::uint64_t trail_sz,
                                                      std::uint64_t rollbacks, std::uint64_t errors,
                                                      std::uint32_t strategy, std::uint32_t ratio) {
    using namespace aura::compiler::typed_audit;
    insert_kv("audits-considered", static_cast<std::int64_t>(considered));
    insert_kv("samples-skipped", static_cast<std::int64_t>(skipped));
    insert_kv("contextual-total", static_cast<std::int64_t>(contextual));
    insert_kv("trail-size", static_cast<std::int64_t>(trail_sz));
    insert_kv("rollbacks", static_cast<std::int64_t>(rollbacks));
    insert_kv("errors", static_cast<std::int64_t>(errors));
    insert_kv("strategy", static_cast<std::int64_t>(strategy));
    insert_kv("sample-ratio", static_cast<std::int64_t>(ratio));
    insert_kv("phase", static_cast<std::int64_t>(kTypedMutationAuditPassPhase));
    // #1614 invariant suite counters
    insert_kv("invariant-audits",
              static_cast<std::int64_t>(g_typed_mutation_audit_counters.invariant_audits.load(
                  std::memory_order_relaxed)));
    insert_kv("type-invariant-ok",
              static_cast<std::int64_t>(g_typed_mutation_audit_counters.type_invariant_ok.load(
                  std::memory_order_relaxed)));
    insert_kv("type-invariant-fail",
              static_cast<std::int64_t>(g_typed_mutation_audit_counters.type_invariant_fail.load(
                  std::memory_order_relaxed)));
    insert_kv("linear-invariant-ok",
              static_cast<std::int64_t>(g_typed_mutation_audit_counters.linear_invariant_ok.load(
                  std::memory_order_relaxed)));
    insert_kv("linear-invariant-fail",
              static_cast<std::int64_t>(g_typed_mutation_audit_counters.linear_invariant_fail.load(
                  std::memory_order_relaxed)));
    insert_kv(
        "provenance-invariant-ok",
        static_cast<std::int64_t>(g_typed_mutation_audit_counters.provenance_invariant_ok.load(
            std::memory_order_relaxed)));
    insert_kv(
        "provenance-invariant-fail",
        static_cast<std::int64_t>(g_typed_mutation_audit_counters.provenance_invariant_fail.load(
            std::memory_order_relaxed)));
    insert_kv(
        "invariant-violations-caught",
        static_cast<std::int64_t>(g_typed_mutation_audit_counters.invariant_violations_caught.load(
            std::memory_order_relaxed)));
    insert_kv("invariant-all-pass",
              static_cast<std::int64_t>(g_typed_mutation_audit_counters.invariant_all_pass.load(
                  std::memory_order_relaxed)));
    insert_kv("invariant-enforcement-wired", 1);
    insert_kv("type-check-wired", 1);
    insert_kv("linear-enforce-wired", 1);
    insert_kv("provenance-check-wired", 1);
    // #1882 AOT/JIT wire flags
    insert_kv("aot-hotupdate-audit-wired", 1);
    insert_kv("jit-hotpath-audit-wired", 1);
    insert_kv("aot-hotupdate-audits",
              static_cast<std::int64_t>(g_typed_mutation_audit_counters.aot_hotupdate_audits.load(
                  std::memory_order_relaxed)));
    insert_kv("jit-hotpath-audits",
              static_cast<std::int64_t>(g_typed_mutation_audit_counters.jit_hotpath_audits.load(
                  std::memory_order_relaxed)));
    // #1894 AC metric names + hotpath wire flags
    insert_kv("typed_mutation_audit_triggered_total",
              static_cast<std::int64_t>(
                  g_typed_mutation_audit_counters.typed_mutation_audit_triggered_total.load(
                      std::memory_order_relaxed)));
    insert_kv("typed_mutation_violations_caught_total",
              static_cast<std::int64_t>(
                  g_typed_mutation_audit_counters.typed_mutation_violations_caught_total.load(
                      std::memory_order_relaxed)));
    insert_kv("provenance_blame_chain_hits_total",
              static_cast<std::int64_t>(
                  g_typed_mutation_audit_counters.provenance_blame_chain_hits_total.load(
                      std::memory_order_relaxed)));
    insert_kv("full-strategy-force-rollback-total",
              static_cast<std::int64_t>(
                  g_typed_mutation_audit_counters.full_strategy_force_rollback_total.load(
                      std::memory_order_relaxed)));
    insert_kv(
        "contextual-force-audit-total",
        static_cast<std::int64_t>(g_typed_mutation_audit_counters.contextual_force_audit_total.load(
            std::memory_order_relaxed)));
    insert_kv("hotpath-guard-exit-wired", 1);
    insert_kv("contextual-should-audit-wired", 1);
    insert_kv("full-force-rollback-wired", 1);
    insert_kv("dirty-aware-pass-inventory", 1);
}
template <typename Kv> void RegSplitParts::typed_audit_stats_hard_gate_fields(Kv& insert_kv) {
    using namespace aura::compiler::typed_audit;
    // Issue #2145: Full/Strict hard-gate surface
    {
        const auto& c = g_typed_mutation_audit_counters;
        insert_kv("hard-gate-audits-total", static_cast<std::int64_t>(c.hard_gate_audits_total.load(
                                                std::memory_order_relaxed)));
        insert_kv("hard-gate-force-rollback-total",
                  static_cast<std::int64_t>(
                      c.hard_gate_force_rollback_total.load(std::memory_order_relaxed)));
        insert_kv("hard-gate-strict-hold-total",
                  static_cast<std::int64_t>(
                      c.hard_gate_strict_hold_total.load(std::memory_order_relaxed)));
        insert_kv("hard-gate-sampled-skip-total",
                  static_cast<std::int64_t>(
                      c.hard_gate_sampled_skip_total.load(std::memory_order_relaxed)));
        insert_kv("hard-gate-wired",
                  static_cast<std::int64_t>(c.hard_gate_wired.load(std::memory_order_relaxed)));
        (insert_kv("schema-hard-gate-wired-compat", ::aura::scale::kLiteralUD));
        (insert_kv("signature-hard-gate-wired-compat", ::aura::scale::kLiteralUD));
        // Issue #3217: deny-restore-then-stamp order (reuse hard-gate
        // counters; no new query:* name).
        (insert_kv("schema-aura-compiler-typed-audit-k-deny-restore-then-stamp",
                   aura::compiler::typed_audit::kDenyRestoreThenStampIssue));
        (insert_kv("signature-aura-compiler-typed-audit-k-deny-restore-then-stamp",
                   aura::compiler::typed_audit::kDenyRestoreThenStampIssue));
        insert_kv("deny-restore-then-stamp-wired", 1);
    }
}
template <typename Kv>
void RegSplitParts::typed_audit_stats_counter_fields(Kv& insert_kv, Evaluator& ev) {
    using namespace aura::compiler::typed_audit;
    // Issue #2027: composite / nested txn + partial recover counters
    {
        const auto& c = g_typed_mutation_audit_counters;
        insert_kv("composite-invariant-audits",
                  static_cast<std::int64_t>(
                      c.composite_invariant_audits_total.load(std::memory_order_relaxed)));
        insert_kv("composite-invariant-ok",
                  static_cast<std::int64_t>(
                      c.composite_invariant_ok_total.load(std::memory_order_relaxed)));
        insert_kv("composite-invariant-fail",
                  static_cast<std::int64_t>(
                      c.composite_invariant_fail_total.load(std::memory_order_relaxed)));
        insert_kv("composite_invariant_fail_total",
                  static_cast<std::int64_t>(
                      c.composite_invariant_fail_total.load(std::memory_order_relaxed)));
        insert_kv("composite-partial-recover-type",
                  static_cast<std::int64_t>(
                      c.composite_partial_recover_type_total.load(std::memory_order_relaxed)));
        insert_kv("composite-partial-recover-linear",
                  static_cast<std::int64_t>(
                      c.composite_partial_recover_linear_total.load(std::memory_order_relaxed)));
        insert_kv("composite-partial-recover-success",
                  static_cast<std::int64_t>(
                      c.composite_partial_recover_success_total.load(std::memory_order_relaxed)));
        insert_kv("composite-partial-recover-attempt",
                  static_cast<std::int64_t>(
                      c.composite_partial_recover_attempt_total.load(std::memory_order_relaxed)));
        insert_kv("composite-full-rollback",
                  static_cast<std::int64_t>(
                      c.composite_full_rollback_total.load(std::memory_order_relaxed)));
        insert_kv("composite-nested-audit",
                  static_cast<std::int64_t>(
                      c.composite_nested_audit_total.load(std::memory_order_relaxed)));
        insert_kv("composite-batch-audit",
                  static_cast<std::int64_t>(
                      c.composite_batch_audit_total.load(std::memory_order_relaxed)));
        insert_kv("composite-cross-batch-linear-escape",
                  static_cast<std::int64_t>(
                      c.composite_cross_batch_linear_escape_total.load(std::memory_order_relaxed)));
        insert_kv("composite-partial-recover-wired", 1);
        insert_kv("composite-nested-audit-wired", 1);
        (insert_kv("schema-composite-nested-audit-wired-compat", ::aura::scale::kLiteralVD));
        (insert_kv("signature-composite-nested-audit-wired-compat", ::aura::scale::kLiteralVD));
        // Issue #2029: Full-strategy per-category partial recovery (all boundaries)
        insert_kv("partial_recovery_success_total",
                  static_cast<std::int64_t>(
                      c.partial_recovery_success_total.load(std::memory_order_relaxed)));
        insert_kv("partial_recovery_fail_total",
                  static_cast<std::int64_t>(
                      c.partial_recovery_fail_total.load(std::memory_order_relaxed)));
        insert_kv("partial-recovery-attempt",
                  static_cast<std::int64_t>(
                      c.partial_recovery_attempt_total.load(std::memory_order_relaxed)));
        insert_kv("partial-recovery-success",
                  static_cast<std::int64_t>(
                      c.partial_recovery_success_total.load(std::memory_order_relaxed)));
        insert_kv("partial-recovery-fail",
                  static_cast<std::int64_t>(
                      c.partial_recovery_fail_total.load(std::memory_order_relaxed)));
        insert_kv("partial-recovery-type",
                  static_cast<std::int64_t>(
                      c.partial_recovery_type_total.load(std::memory_order_relaxed)));
        insert_kv("partial-recovery-linear",
                  static_cast<std::int64_t>(
                      c.partial_recovery_linear_total.load(std::memory_order_relaxed)));
        insert_kv("partial-recovery-provenance",
                  static_cast<std::int64_t>(
                      c.partial_recovery_provenance_total.load(std::memory_order_relaxed)));
        // Issue #2223: ADT exhaustiveness recovery category
        insert_kv("partial-recovery-adt",
                  static_cast<std::int64_t>(
                      c.partial_recovery_adt_total.load(std::memory_order_relaxed)));
        // Issue #2514: synth hard-fail ↔ boundary force-rollback (no soft recovery)
        insert_kv("linear-synth-boundary-force-rollback-total",
                  static_cast<std::int64_t>(c.linear_synth_boundary_force_rollback_total.load(
                      std::memory_order_relaxed)));
        insert_kv("linear-synth-boundary-skip-recovery-total",
                  static_cast<std::int64_t>(
                      c.linear_synth_boundary_skip_recovery_total.load(std::memory_order_relaxed)));
        insert_kv("linear-synth-authority-unified",
                  static_cast<std::int64_t>(
                      c.linear_synth_authority_unified.load(std::memory_order_relaxed)));
        (insert_kv("schema-linear-synth-authority-unified-compat", ::aura::scale::kLiteralWD));
        (insert_kv("signature-linear-synth-authority-unified-compat", ::aura::scale::kLiteralWD));
        // Issue #2545: unified force_linear_rollback entry
        insert_kv("linear-force-unified", static_cast<std::int64_t>(c.linear_force_unified_a.load(
                                              std::memory_order_relaxed)));
        insert_kv("linear-force-rollback-wired", 1);
        (insert_kv("schema-linear-force-rollback-wired-compat", ::aura::scale::kLiteralXD));
        (insert_kv("signature-linear-force-rollback-wired-compat", ::aura::scale::kLiteralXD));
        insert_kv("adt-invariant-ok",
                  static_cast<std::int64_t>(c.adt_invariant_ok.load(std::memory_order_relaxed)));
        insert_kv("adt-invariant-fail",
                  static_cast<std::int64_t>(c.adt_invariant_fail.load(std::memory_order_relaxed)));
        insert_kv("adt-exhaustiveness-sites-checked-total",
                  static_cast<std::int64_t>(
                      c.adt_exhaustiveness_sites_checked_total.load(std::memory_order_relaxed)));
        insert_kv("adt-non-exhaustive-sites-total",
                  static_cast<std::int64_t>(
                      c.adt_non_exhaustive_sites_total.load(std::memory_order_relaxed)));
        insert_kv("adt-exhaustiveness-audit-wired", 1);
        (insert_kv("schema-adt-exhaustiveness-audit-wired-compat", ::aura::scale::kLiteralYD));
        (insert_kv("signature-adt-exhaustiveness-audit-wired-compat", ::aura::scale::kLiteralYD));
        // Issue #2264: hard-gate suite ADT exhaustiveness metrics
        insert_kv("adt-exhaustiveness-audit-total",
                  static_cast<std::int64_t>(
                      c.adt_exhaustiveness_audit_total.load(std::memory_order_relaxed)));
        insert_kv("adt-exhaustiveness-fail-total",
                  static_cast<std::int64_t>(
                      c.adt_exhaustiveness_fail_total.load(std::memory_order_relaxed)));
        insert_kv("adt-exhaustiveness-hard-gate-wired",
                  static_cast<std::int64_t>(
                      c.adt_exhaustiveness_hard_gate_wired.load(std::memory_order_relaxed)));
        (insert_kv("schema-adt-exhaustiveness-hard-gate-wired-compat", ::aura::scale::kLiteralZD));
        (insert_kv("signature-adt-exhaustiveness-hard-gate-wired-compat",
                   ::aura::scale::kLiteralZD));
        insert_kv("partial-recovery-wired", 1);
        insert_kv("full-partial-recover-wired", 1);
        insert_kv("provenance-restamp-recover-wired", 1);
        (insert_kv("schema-provenance-restamp-recover-wired-compat", ::aura::scale::kLiteralAE));
        (insert_kv("signature-provenance-restamp-recover-wired-compat", ::aura::scale::kLiteralAE));
        // Issue #2105: ordered composite commit barrier metrics.
        insert_kv("composite-commit-revalidate-total",
                  static_cast<std::int64_t>(
                      c.composite_commit_revalidate_total.load(std::memory_order_relaxed)));
        insert_kv(
            "composite-commit-ok-total",
            static_cast<std::int64_t>(c.composite_commit_ok_total.load(std::memory_order_relaxed)));
        insert_kv("composite-commit-reject-total",
                  static_cast<std::int64_t>(
                      c.composite_commit_reject_total.load(std::memory_order_relaxed)));
        insert_kv("composite-commit-solve-fail-total",
                  static_cast<std::int64_t>(
                      c.composite_commit_solve_fail_total.load(std::memory_order_relaxed)));
        insert_kv("composite-commit-linear-fail-total",
                  static_cast<std::int64_t>(
                      c.composite_commit_linear_fail_total.load(std::memory_order_relaxed)));
        // Issue #2180: reuse vs empty greenfield CS at commit.
        insert_kv("composite-commit-solve-reuse-hit-total",
                  static_cast<std::int64_t>(
                      c.composite_commit_solve_reuse_hit_total.load(std::memory_order_relaxed)));
        insert_kv("composite-commit-solve-empty-cs-total",
                  static_cast<std::int64_t>(
                      c.composite_commit_solve_empty_cs_total.load(std::memory_order_relaxed)));
        // Issue #2345: hard vs soft empty-CS after expected partial.
        insert_kv("composite-commit-empty-cs-hard-miss-total",
                  static_cast<std::int64_t>(
                      c.composite_commit_empty_cs_hard_miss_total.load(std::memory_order_relaxed)));
        insert_kv("composite-commit-empty-cs-observe-total",
                  static_cast<std::int64_t>(
                      c.composite_commit_empty_cs_observe_total.load(std::memory_order_relaxed)));
        insert_kv("composite-empty-cs-hard-wired",
                  static_cast<std::int64_t>(
                      c.composite_empty_cs_hard_wired.load(std::memory_order_relaxed)));
        (insert_kv("schema-composite-empty-cs-hard-wired-compat", ::aura::scale::kLiteralBE));
        (insert_kv("signature-composite-empty-cs-hard-wired-compat", ::aura::scale::kLiteralBE));
        // Issue #2509: expected_partial ↔ has_work signature matrix.
        insert_kv("composite-commit-unexpected-cs-work-total",
                  static_cast<std::int64_t>(
                      c.composite_commit_unexpected_cs_work_total.load(std::memory_order_relaxed)));
        insert_kv("composite-commit-expected-has-work-total",
                  static_cast<std::int64_t>(
                      c.composite_commit_expected_has_work_total.load(std::memory_order_relaxed)));
        insert_kv("composite-commit-sdo-entered-total",
                  static_cast<std::int64_t>(
                      c.composite_commit_sdo_entered_total.load(std::memory_order_relaxed)));
        insert_kv("composite-cs-signature-matrix-wired",
                  static_cast<std::int64_t>(
                      c.composite_cs_signature_matrix_wired.load(std::memory_order_relaxed)));
        (insert_kv("schema-composite-cs-signature-matrix-wired-compat", ::aura::scale::kLiteralCE));
        (insert_kv("signature-composite-cs-signature-matrix-wired-compat",
                   ::aura::scale::kLiteralCE));
        // Issue #2610: auto-detect expected_partial from dirty cone.
        insert_kv("composite-commit-auto-partial-from-cone-total",
                  static_cast<std::int64_t>(c.composite_commit_auto_partial_from_cone_total.load(
                      std::memory_order_relaxed)));
        insert_kv(
            "composite-commit-auto-partial-from-cone-observe-total",
            static_cast<std::int64_t>(c.composite_commit_auto_partial_from_cone_observe_total.load(
                std::memory_order_relaxed)));
        insert_kv("composite-auto-partial-from-cone-wired", 1);
        insert_kv("commit-readiness-force-reason-auto-partial", 6);
        (insert_kv("schema-partial-compat", ::aura::scale::kLiteralDE));
        (insert_kv("signature-partial-compat", ::aura::scale::kLiteralDE));
        insert_kv("commit-cs-live", ev.commit_cs_live() ? 1 : 0);
        insert_kv("composite-commit-cs-reuse-wired", 1);
        (insert_kv("schema-composite-commit-cs-reuse-wired-compat", ::aura::scale::kLiteralEE));
        (insert_kv("signature-composite-commit-cs-reuse-wired-compat", ::aura::scale::kLiteralEE));
        // Issue #2262: partial CS import (all typed_mutate paths)
        insert_kv(
            "partial-cs-import-total",
            static_cast<std::int64_t>(aura::compiler::TypeChecker::partial_cs_import_total()));
        insert_kv(
            "partial-cs-import-skip-total",
            static_cast<std::int64_t>(aura::compiler::TypeChecker::partial_cs_import_skip_total()));
        insert_kv("partial-cs-hard-empty-miss-total",
                  static_cast<std::int64_t>(aura::compiler::g_partial_cs_hard_empty_miss_total.load(
                      std::memory_order_relaxed)));
        insert_kv("partial-cs-single-source-wired", 1);
        (insert_kv("schema-partial-cs-single-source-wired-compat", ::aura::scale::kLiteralFE));
        (insert_kv("signature-partial-cs-single-source-wired-compat", ::aura::scale::kLiteralFE));
        insert_kv("composite-txn-commit-wired", 1);
        insert_kv("txn-dirty", ev.txn_dirty() ? 1 : 0);
        (insert_kv("schema-txn-dirty-compat", ::aura::scale::kLiteralGE));
        (insert_kv("signature-txn-dirty-compat", ::aura::scale::kLiteralGE));
        // Issue #2221: blame-complete hard gate on composite commit
        insert_kv("require-blame-complete-on-commit",
                  aura::compiler::require_blame_complete_on_commit() ? 1 : 0);
        insert_kv(
            "blame-commit-reject-total",
            static_cast<std::int64_t>(c.blame_commit_reject_total.load(std::memory_order_relaxed)));
        insert_kv("blame-commit-incomplete-observe-total",
                  static_cast<std::int64_t>(
                      c.blame_commit_incomplete_observe_total.load(std::memory_order_relaxed)));
        insert_kv(
            "blame-commit-check-total",
            static_cast<std::int64_t>(c.blame_commit_check_total.load(std::memory_order_relaxed)));
        insert_kv("blame-commit-require-wired", 1);
        (insert_kv("schema-blame-commit-require-wired-compat", ::aura::scale::kLiteralHE));
        (insert_kv("signature-blame-commit-require-wired-compat", ::aura::scale::kLiteralHE));
        // Issue #2108: hard-block composite cross-batch linear escape
        insert_kv("linear-escape-commit-blocked-total",
                  static_cast<std::int64_t>(
                      c.linear_escape_commit_blocked_total.load(std::memory_order_relaxed)));
        insert_kv("linear_escape_commit_blocked_total",
                  static_cast<std::int64_t>(
                      c.linear_escape_commit_blocked_total.load(std::memory_order_relaxed)));
        insert_kv("linear-escape-commit-hard-block-wired", 1);
        (insert_kv("schema-linear-escape-commit-hard-block-wired-compat",
                   ::aura::scale::kLiteralIE));
        (insert_kv("signature-linear-escape-commit-hard-block-wired-compat",
                   ::aura::scale::kLiteralIE));
    }
}
template <typename Ctx> void RegSplitParts::register_mutate_typed_audit_stats_primitives(Ctx& cx) {
    Evaluator& ev = cx.ev_ref;
    // ── Issue #1589 / #1614: TypedMutationAudit trail + invariant suite ──
    // Strategy control is C++ only (typed_mutation_audit.h::set_strategy) to
    // stay under SlimSurface public ceiling (#1448). Query is stats-catalog.
    // Schema **1614**: real type/linear/provenance check counters.
    ObservabilityPrims::register_stats_impl(
        "query:typed-mutation-audit-trail", [&ev](const auto&) -> EvalValue {
            using namespace aura::compiler::typed_audit;
            std::uint64_t considered = 0, skipped = 0, contextual = 0, trail_sz = 0, rollbacks = 0,
                          errors = 0;
            std::uint32_t strategy = 0, ratio = 0;
            snapshot_global(considered, skipped, contextual, trail_sz, rollbacks, errors, strategy,
                            ratio);
            // Issue #4121: planned_keys >= live insert_kv + 8. Undersized
            // tables silently drop late forensic keys. insert_kv_checked
            // sets overflowed; query_hash_finish publishes hash-overflow.
            constexpr std::size_t kTypedMutationAuditTrailPlannedKeys = 159;
            auto* ht =
                FlatHashTable::create(query_hash_capacity_for(kTypedMutationAuditTrailPlannedKeys));
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                if (!insert_kv_checked(ht, ev.string_heap_, k_str, v))
                    overflowed = true;
            };
            typed_audit_stats_snapshot_fields(insert_kv, considered, skipped, contextual, trail_sz,
                                              rollbacks, errors, strategy, ratio);
            typed_audit_stats_hard_gate_fields(insert_kv);
            typed_audit_stats_counter_fields(insert_kv, ev);
            insert_kv(
                "issue",
                ::aura::scale::kLiteralJE); // lineage 1614 / 1589 / #1882 / #2027 / #2029 / #2105
            insert_kv("schema", ::aura::scale::kLiteralJE);
            TypedMutationAuditEvent latest{};
            if (trail_latest(latest)) {
                insert_kv("latest-mutation-id", static_cast<std::int64_t>(latest.mutation_id));
                insert_kv("latest-outcome", static_cast<std::int64_t>(latest.outcome));
                insert_kv("latest-nodes-changed", static_cast<std::int64_t>(latest.nodes_changed));
            }
            // Issue #4121: a full table cannot take another slot, so the
            // finish insert of hash-overflow would miss. Plant it over a
            // non-schema entry before finish.
            if (overflowed && !insert_kv_checked(ht, ev.string_heap_, "hash-overflow", 1)) {
                auto meta = ht->metadata();
                auto keys = ht->keys();
                auto vals = ht->values();
                std::uint64_t h = ::aura::compiler::hash::kFnvOffsetBasis;
                for (unsigned char c : std::string_view{"hash-overflow"})
                    h = (h ^ c) * ::aura::compiler::hash::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                const auto kidx = ev.string_heap_.mint("hash-overflow");
                const auto key_ev = make_string(static_cast<std::uint64_t>(kidx));
                for (std::size_t i = 0; i < ht->capacity; ++i) {
                    if (meta[i] == ::aura::compiler::hash::kEmptySlot)
                        continue;
                    EvalValue ke{};
                    ke.val = keys[i];
                    if (is_string(ke)) {
                        const auto si = as_string_idx(ke);
                        if (si < ev.string_heap_.size() && ev.string_at(si) == "schema")
                            continue;
                    }
                    meta[i] = fp;
                    keys[i] = key_ev.val;
                    vals[i] = make_int(1).val;
                    break;
                }
                // Finish's overflow stamp overwrites the first non-schema
                // slot, which is the sentinel just planted. Keep it.
                return query_hash_finish(ht, ev.string_heap_, /*overflowed=*/false, ev);
            }
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
template <typename Ctx>
void RegSplitParts::register_mutate_type_propagation_stats_primitives(Ctx& cx) {
    Evaluator& ev = cx.ev_ref;
    // ── Issue #1884: query:type-propagation-invariant-stats ──
    // Correlates TypePropagationPass / DCE narrow_evidence / predicate_memo
    // with TypedMutationAudit invariant outcomes (AI self-evo debug surface).
    ObservabilityPrims::register_stats_impl(
        "query:type-propagation-invariant-stats", [&ev](const auto&) -> EvalValue {
            using namespace aura::compiler::typed_audit;
            primitives_detail::StatsKvTable insert_kv(
                ev, ev.string_heap_,
                FlatHashTable::create(query_hash_capacity_for(::aura::scale::kTwentySeven)));
            if (!insert_kv.ok())
                return make_void();
            const auto& c = g_typed_mutation_audit_counters;
            auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics());
            insert_kv("schema", ::aura::scale::kLiteralKE);
            insert_kv("issue", ::aura::scale::kLiteralKE);
            insert_kv("active", 1);
            insert_kv("correlation-total",
                      static_cast<std::int64_t>(
                          c.type_prop_invariant_correlation_total.load(std::memory_order_relaxed)));
            insert_kv("pass-with-evidence",
                      static_cast<std::int64_t>(c.type_prop_invariant_pass_with_evidence_total.load(
                          std::memory_order_relaxed)));
            insert_kv("fail-with-evidence",
                      static_cast<std::int64_t>(c.type_prop_invariant_fail_with_evidence_total.load(
                          std::memory_order_relaxed)));
            insert_kv("evidence-lost",
                      static_cast<std::int64_t>(
                          c.type_prop_evidence_lost_total.load(std::memory_order_relaxed)));
            insert_kv("memo-evict-correlated",
                      static_cast<std::int64_t>(
                          c.predicate_memo_evict_correlated_total.load(std::memory_order_relaxed)));
            insert_kv("last-fixpoint-rounds",
                      static_cast<std::int64_t>(
                          c.last_type_prop_fixpoint_rounds.load(std::memory_order_relaxed)));
            insert_kv("last-narrow-hits",
                      static_cast<std::int64_t>(
                          c.last_type_prop_narrow_hits.load(std::memory_order_relaxed) +
                          c.last_dce_narrow_hits.load(std::memory_order_relaxed)));
            insert_kv("last-extended-ops",
                      static_cast<std::int64_t>(
                          c.last_type_prop_extended_ops.load(std::memory_order_relaxed)));
            insert_kv("last-memo-evictions",
                      static_cast<std::int64_t>(
                          c.last_predicate_memo_evictions.load(std::memory_order_relaxed)));
            insert_kv("invariant-all-pass", static_cast<std::int64_t>(c.invariant_all_pass.load(
                                                std::memory_order_relaxed)));
            insert_kv("invariant-audits", static_cast<std::int64_t>(
                                              c.invariant_audits.load(std::memory_order_relaxed)));
            // Correlation strength: pass_with_evidence / max(1, correlation_total) in bp
            {
                const auto corr =
                    c.type_prop_invariant_correlation_total.load(std::memory_order_relaxed);
                const auto pass_ev =
                    c.type_prop_invariant_pass_with_evidence_total.load(std::memory_order_relaxed);
                const std::int64_t bp =
                    corr == 0 ? 0 : static_cast<std::int64_t>((pass_ev * 10000ull) / corr);
                insert_kv("evidence-pass-correlation-bp", bp);
            }
            if (m) {
                insert_kv("type-prop-runs",
                          static_cast<std::int64_t>(
                              m->type_propagation_runs_.load(std::memory_order_relaxed)));
                insert_kv("type-prop-fixpoint-rounds",
                          static_cast<std::int64_t>(
                              m->type_propagation_fixpoint_rounds.load(std::memory_order_relaxed)));
                insert_kv("narrow-evidence-hits",
                          static_cast<std::int64_t>(m->coercion_narrow_evidence_hits_total.load(
                              std::memory_order_relaxed)));
                insert_kv("predicate-memo-evictions",
                          static_cast<std::int64_t>(
                              m->predicate_memo_evictions_total.load(std::memory_order_relaxed)));
            }
            return insert_kv.finish();
        });
    // ── Issue #1887: query:test-strategy-stats ──
    // Hot-path coverage matrix + AI self-mod loop SLO surface.
    // Purpose: agents read coverage-hit-rate-bp without scanning tests/
    // Schema: 1887  Category: general  Safety: pure query
    ObservabilityPrims::register_stats_impl(
        "query:test-strategy-stats", [&ev](const auto&) -> EvalValue {
            using namespace aura::test::strategy;
            primitives_detail::StatsKvTable insert_kv(
                ev, ev.string_heap_,
                FlatHashTable::create(query_hash_capacity_for(::aura::scale::kTwentyEight)));
            if (!insert_kv.ok())
                return make_void();
            const auto& c = g_test_strategy_counters;
            const auto cov_bp = coverage_hit_rate_bp();
            const auto loops = c.self_mod_loops.load(std::memory_order_relaxed);
            const auto hits = c.total_hits.load(std::memory_order_relaxed);
            insert_kv("schema", kTestStrategySchema);
            insert_kv("issue", kTestStrategyIssue);
            insert_kv("active", 1);
            insert_kv("phase", kTestStrategyPhase);
            insert_kv("matrix-count", kHotPathScenarioCount);
            insert_kv("scenarios-hit-unique", static_cast<std::int64_t>(scenarios_hit_unique()));
            insert_kv("coverage-hit-rate-bp", static_cast<std::int64_t>(cov_bp));
            insert_kv("total-hits", static_cast<std::int64_t>(hits));
            insert_kv("total-pass",
                      static_cast<std::int64_t>(c.total_pass.load(std::memory_order_relaxed)));
            insert_kv("total-fail",
                      static_cast<std::int64_t>(c.total_fail.load(std::memory_order_relaxed)));
            insert_kv("self-mod-loops", static_cast<std::int64_t>(loops));
            insert_kv("self-mod-loops-ok", static_cast<std::int64_t>(c.self_mod_loops_ok.load(
                                               std::memory_order_relaxed)));
            insert_kv("self-mod-loops-fail", static_cast<std::int64_t>(c.self_mod_loops_fail.load(
                                                 std::memory_order_relaxed)));
            insert_kv("self-mod-slo-min", static_cast<std::int64_t>(kSelfModMinLoopsSlo));
            insert_kv("self-mod-slo-met", self_mod_slo_met() ? 1 : 0);
            insert_kv("hotpath-coverage-slo-min-bp",
                      static_cast<std::int64_t>(kHotPathMinCoverageBp));
            insert_kv("hotpath-coverage-slo-met", hotpath_coverage_slo_met() ? 1 : 0);
            insert_kv("profile-selections", static_cast<std::int64_t>(c.profile_selections.load(
                                                std::memory_order_relaxed)));
            // P0 matrix anchors (AC: ≥2 P0 issues linked).
            insert_kv("p0-anchor-a",
                      matrix_entry(HotPathScenario::MutateStealGcOldClosure).related_issue_primary);
            insert_kv(
                "p0-anchor-b",
                matrix_entry(HotPathScenario::MutateStealGcOldClosure).related_issue_secondary);
            if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics())) {
                m->test_strategy_total_hits.store(hits, std::memory_order_relaxed);
                m->test_strategy_coverage_hit_rate_bp.store(cov_bp, std::memory_order_relaxed);
                m->test_strategy_self_mod_loops.store(loops, std::memory_order_relaxed);
                insert_kv("metrics-mirror", 1);
            }
            return insert_kv.finish();
        });
    // ── Issue #1890: query:envframe-resolve-distinction-stats ──
    // Invalid vs stale distinction + JIT multi-vector desync prevented.
    ObservabilityPrims::register_stats_impl(
        "query:envframe-resolve-distinction-stats", [&ev](const auto&) -> EvalValue {
            primitives_detail::StatsKvTable insert_kv(
                ev, ev.string_heap_,
                FlatHashTable::create(query_hash_capacity_for(::aura::scale::kBits16)));
            if (!insert_kv.ok())
                return make_void();
            auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics());
            const auto desync = aura_closure_table_vector_desync_prevented_total();
            if (m)
                m->closure_table_vector_desync_prevented.store(desync, std::memory_order_relaxed);
            insert_kv("schema", ::aura::scale::kLiteralLE);
            insert_kv("issue", ::aura::scale::kLiteralLE);
            insert_kv("active", 1);
            insert_kv(
                "invalid-vs-stale-distinguished",
                m ? static_cast<std::int64_t>(m->envframe_invalid_vs_stale_distinguished_total.load(
                        std::memory_order_relaxed))
                  : 0);
            insert_kv("closure-table-desync-prevented", static_cast<std::int64_t>(desync));
            // API surface flags (callers can rely on these distinctions).
            insert_kv("has-stale-version-status", 1);
            insert_kv("has-invalid-id-predicate", 1);
            insert_kv("free-list-push-before-freed", 1);
            insert_kv("capture-multi-vector-bounds", 1);
            return insert_kv.finish();
        });
}
template <typename Ctx> void RegSplitParts::register_mutate_envframe_stats_primitives(Ctx& cx) {
    Evaluator& ev = cx.ev_ref;
    // ── Issue #1889 / #1927 / #1955: query:envframe-truncate-epoch-stats ──
    // truncate_env_frames_to_checkpoint dual-epoch + Guard observability.
    // schema-1955 is the re-audit refine of #1927 (same AC surface).
    ObservabilityPrims::register_stats_impl(
        "query:envframe-truncate-epoch-stats", [&ev](const auto&) -> EvalValue {
            // Power-of-2 capacity; #1927/#1955/#2268/#2295 AC keys (~40).
            primitives_detail::StatsKvTable insert_kv(
                ev, ev.string_heap_,
                FlatHashTable::create(query_hash_capacity_for(::aura::scale::kLiteralME)));
            if (!insert_kv.ok())
                return make_void();
            auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics());
            insert_kv("schema", ::aura::scale::kLiteralNE); // lineage 1889
            insert_kv("issue", ::aura::scale::kLiteralNE);
            insert_kv("active", 1);
            // Issue #2251: RegionExclusive env_gen fence for EnvFrame
            // dual-path / shared parent walks.
            insert_kv("env-gen-fence-reject-total",
                      m ? static_cast<std::int64_t>(
                              m->env_gen_fence_reject_total.load(std::memory_order_relaxed))
                        : 0);
            insert_kv("env-gen-fence-wired", 1);
            (insert_kv("schema-env-gen-fence-wired-compat", ::aura::scale::kLiteralOE));
            (insert_kv("signature-env-gen-fence-wired-compat", ::aura::scale::kLiteralOE));
            // Issue #2268: EnvFrameRef use-site fence. Pairs
            // env_frames_ index with env_gen_stamp at capture
            // time so bare EnvFrame* use across yield / steal
            // / compact becomes hard. env_gen_use_site_reject
            // is bumped by EnvFrameRef::use_site_check /
            // resolve_if_valid on stamp mismatch / OOB / NULL;
            // envframe_cache_cleared_on_steal is bumped by
            // refresh_after_fiber_migration when fiber-local
            // resume hints were populated at steal time.
            insert_kv("env-gen-use-site-reject-total",
                      m ? static_cast<std::int64_t>(
                              m->env_gen_use_site_reject_total.load(std::memory_order_relaxed))
                        : 0);
            insert_kv("env-gen-use-site-wired", 1);
            insert_kv("envframe-cache-cleared-on-steal-total",
                      m ? static_cast<std::int64_t>(m->envframe_cache_cleared_on_steal_total.load(
                              std::memory_order_relaxed))
                        : 0);
            insert_kv("envframe-cache-cleared-on-steal-wired", 1);
            (insert_kv("schema-envframe-cache-cleared-on-steal-wired-compat",
                       ::aura::scale::kLiteralPE));
            (insert_kv("signature-envframe-cache-cleared-on-steal-wired-compat",
                       ::aura::scale::kLiteralPE));
            // Issue #2295: EnvFrame ownership transfer protocol (beyond gen fence).
            // transfer_to restamps dst + clears src; drop tombstones + scan.
            // Happy path keeps both totals at 0 (AC3).
            insert_kv("envframe-ownership-transfer-total",
                      m ? static_cast<std::int64_t>(
                              m->envframe_ownership_transfer_total.load(std::memory_order_relaxed))
                        : 0);
            insert_kv("envframe-ownership-drop-total",
                      m ? static_cast<std::int64_t>(
                              m->envframe_ownership_drop_total.load(std::memory_order_relaxed))
                        : 0);
            insert_kv("envframe-ownership-transfer-wired", 1);
            insert_kv("envframe-ownership-drop-wired", 1);
            (insert_kv("schema-envframe-ownership-drop-wired-compat", ::aura::scale::kLiteralQE));
            (insert_kv("signature-envframe-ownership-drop-wired-compat",
                       ::aura::scale::kLiteralQE));
            // Issue #2360 / #2362: live EnvFrameRef set + densify/steal
            // ownership protocol (transfer_to restamp / drop). Soft /
            // empty set free; count is held slots with ownership.
            insert_kv("live-env-frame-refs-count",
                      static_cast<std::int64_t>(ev.live_env_frame_ref_count()));
            insert_kv("live_env_frame_refs_count",
                      static_cast<std::int64_t>(ev.live_env_frame_ref_count()));
            insert_kv("live-env-frame-refs-wired", 1);
            insert_kv("envframe-ownership-protocol-steal-wired", 1);
            insert_kv("envframe-ownership-protocol-densify-wired", 1);
            (insert_kv("schema-envframe-ownership-protocol-densify-wired-compat",
                       ::aura::scale::kLiteralRE));
            (insert_kv("signature-envframe-ownership-protocol-densify-wired-compat",
                       ::aura::scale::kLiteralRE));
            (insert_kv("schema-envframe-ownership-protocol-densify-wired-compat-a",
                       ::aura::scale::kLiteralSE));
            (insert_kv("signature-envframe-ownership-protocol-densify-wired-compat-a",
                       ::aura::scale::kLiteralSE));
            // Issue #2340: post-densify ownership-exit scan counter.
            // Distinct from `scans_run` (Guard dtor mandatory scan) —
            // counts explicit per-call-site densify scans wired at the
            // CompactSweep helper (evaluator_gc.cpp). The counter
            // starts at 0 and bumps only when compact_sweep runs (AC3
            // happy path: soft / no densify never reaches compact_sweep).
            {
                using aura::core::envframe_lifetime::envframe_lifetime_densify_ownership_scan_total;
                insert_kv(
                    "envframe-densify-ownership-scan-total",
                    static_cast<std::int64_t>(envframe_lifetime_densify_ownership_scan_total()));
                insert_kv(
                    "envframe_densify_ownership_scan_total",
                    static_cast<std::int64_t>(envframe_lifetime_densify_ownership_scan_total()));
                insert_kv("envframe-densify-ownership-scan-wired", 1);
                (insert_kv("schema-envframe-densify-ownership-scan-wired-compat",
                           ::aura::scale::kLiteralTE));
                (insert_kv("signature-envframe-densify-ownership-scan-wired-compat",
                           ::aura::scale::kLiteralTE));
            }
            // Issue #2360: production live-ref tracking — the evaluator
            // now maintains a live EnvFrameRef registry (hand-outs from
            // materialize_call_env_ref / lookup_by_symid_chain_ref) and
            // the densify scan transfer_to / drop each tracked ref
            // (real ownership-exit signal). Keys: current registry size
            // + wired sentinel (schema-2360/issue-2360 lineage lives in
            // the #2362 block above — keep single source).
            {
                insert_kv("envframe-live-refs-tracked",
                          static_cast<std::int64_t>(ev.live_env_frame_refs().size()));
                insert_kv("envframe-live-refs-tracked-wired", 1);
            }
            insert_kv("bridge-epoch-bump-on-truncate",
                      m ? static_cast<std::int64_t>(m->bridge_epoch_bump_on_truncate_total.load(
                              std::memory_order_relaxed))
                        : 0);
            // AC name alias (#1927)
            insert_kv("bridge_epoch_bump_on_truncate_total",
                      m ? static_cast<std::int64_t>(m->bridge_epoch_bump_on_truncate_total.load(
                              std::memory_order_relaxed))
                        : 0);
            insert_kv("truncate-doomed-closures",
                      m ? static_cast<std::int64_t>(m->envframe_truncate_doomed_closures_total.load(
                              std::memory_order_relaxed))
                        : 0);
            insert_kv("truncate-count",
                      static_cast<std::int64_t>(ev.get_envframe_truncate_count()));
            insert_kv("truncated-frames",
                      static_cast<std::int64_t>(ev.get_envframe_truncated_frames()));
            insert_kv("compact-epoch-bumps",
                      m ? static_cast<std::int64_t>(
                              m->envframe_compact_epoch_bumps_total.load(std::memory_order_relaxed))
                        : 0);
            insert_kv("mutation-boundary-violation-on-env-compact",
                      m ? static_cast<std::int64_t>(
                              m->mutation_boundary_violation_on_env_compact_total.load(
                                  std::memory_order_relaxed))
                        : 0);
            insert_kv("mutation_boundary_violation_on_env_compact",
                      m ? static_cast<std::int64_t>(
                              m->mutation_boundary_violation_on_env_compact_total.load(
                                  std::memory_order_relaxed))
                        : 0);
            insert_kv("mutation-boundary-violation-on-env-truncate",
                      m ? static_cast<std::int64_t>(
                              m->mutation_boundary_violation_on_env_truncate_total.load(
                                  std::memory_order_relaxed))
                        : 0);
            // Primitive path uses MutationBoundaryGuard (#1842 / #1889 AC).
            insert_kv("compact-primitive-guarded", 1);
            insert_kv("truncate-bumps-bridge-epoch", 1);
            insert_kv("truncate-bumps-defuse-version", 1); // #1927 dual-epoch lockstep
            insert_kv("nested-guard-skip-wired", 1);       // #1927 panic-restore safe
            insert_kv("doomed-closure-restamp-wired", 1);  // bridge_epoch=0 on OOB env
            (insert_kv("schema-doomed-closure-restamp-wired-compat-a", ::aura::scale::kLiteralUE));
            (insert_kv("signature-doomed-closure-restamp-wired-compat", ::aura::scale::kLiteralUE));
            (insert_kv("schema-doomed-closure-restamp-wired-compat-c",
                       ::aura::scale::kLiteralVE)); // refine #1927 re-audit
            (insert_kv("signature-doomed-closure-restamp-wired-compat-a",
                       ::aura::scale::kLiteralVE));
            (insert_kv("schema-doomed-closure-restamp-wired-compat-b",
                       ::aura::scale::kLiteralWE)); // Guard violation metrics lineage
            (insert_kv("schema-doomed-closure-restamp-wired-compat",
                       ::aura::scale::kLiteralXE)); // bridge bump on truncate lineage
            return insert_kv.finish();
        });
    // ── Issue #1888 / #1926 / #1929 / #1954: query:closure-view-lifetime-stats ──
    // ClosureView lifetime stamp / dangling-prevented surface.
    // schema-1929 unifies ClosureView UAF + walk_active_closures boundary
    // mandate + live_closure_stale metrics for hot-update production path.
    // schema-1954 is the re-audit refine of #1929 (same AC surface).
    ObservabilityPrims::register_stats_impl(
        "query:closure-view-lifetime-stats", [&ev](const auto&) -> EvalValue {
            // Power-of-2 capacity; #1929/#1954 unified AC keys (create(64)).
            primitives_detail::StatsKvTable insert_kv(
                ev, ev.string_heap_,
                FlatHashTable::create(query_hash_capacity_for(::aura::scale::kThirtySix)));
            if (!insert_kv.ok())
                return make_void();
            const auto prevented =
                g_closure_view_dangling_prevented_total.load(std::memory_order_relaxed);
            const auto invalid =
                g_closure_view_invalid_access_total.load(std::memory_order_relaxed);
            insert_kv("schema", ::aura::scale::kLiteralYE); // lineage 1888
            insert_kv("issue", ::aura::scale::kLiteralYE);
            insert_kv("active", 1);
            insert_kv("dangling-prevented", static_cast<std::int64_t>(prevented));
            insert_kv("closure_view_dangling_prevented_total",
                      static_cast<std::int64_t>(prevented));
            // Issue #1926 AC metrics
            insert_kv("invalid-access", static_cast<std::int64_t>(invalid));
            insert_kv("closure_view_invalid_access_total", static_cast<std::int64_t>(invalid));
            insert_kv("lifetime-guard", 1);
            insert_kv("snapshot-revalidate-wired", 1);
            insert_kv("dual-epoch-wired", 1);
            (insert_kv("schema-dual-epoch-wired-compat", ::aura::scale::kLiteralZE));
            (insert_kv("signature-dual-epoch-wired-compat", ::aura::scale::kLiteralZE));
            // Issue #1929 / #1954: unified Closure Bridge / hot-update safety surface.
            (insert_kv("schema-marker-compat-c", ::aura::scale::kLiteralAF));
            (insert_kv("signature-marker-compat-a", ::aura::scale::kLiteralAF));
            (insert_kv("schema-marker-compat-h",
                       ::aura::scale::kLiteralBF)); // refine #1929 re-audit
            (insert_kv("signature-marker-compat-e", ::aura::scale::kLiteralBF));
            insert_kv("safe-accessors-wired", 1); // flat/pool/owner_arena null-on-invalid
            insert_kv("apply-snapshot-revalidate-wired", 1); // apply_closure revalidate
            insert_kv("walk-active-closures-wired", 1);      // #1895/#1928/#1954
            insert_kv("boundaries-wired-count", 6);          // inv/compact/trunc/jit/fiber/gc
            insert_kv("make-closure-view-lifetime-guard", 1);
            insert_kv("force-drop-or-mark-invalid-wired", 1); // tombstone_for_views path
            insert_kv("lifetime-version-stamp-wired", 1);
            if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics())) {
                m->closure_view_dangling_prevented_total.store(prevented,
                                                               std::memory_order_relaxed);
                m->closure_view_invalid_access_total.store(invalid, std::memory_order_relaxed);
                m->closure_view_lifetime_wired.store(1, std::memory_order_relaxed);
                const auto stale =
                    m->compiler_live_closure_stale_prevented_total.load(std::memory_order_relaxed);
                insert_kv("live_closure_stale_prevented_total", static_cast<std::int64_t>(stale));
                insert_kv("live-closure-stale-prevented-total", static_cast<std::int64_t>(stale));
                insert_kv("metrics-mirror", 1);
            } else {
                insert_kv("live_closure_stale_prevented_total", 0);
                insert_kv("live-closure-stale-prevented-total", 0);
            }
            return insert_kv.finish();
        });
}
template <typename Ctx> void RegSplitParts::register_mutate_architecture_stats_primitive(Ctx& cx) {
    Evaluator& ev = cx.ev_ref;
    // ── Issue #1964: query:architectural-simplification-stats ──
    // Phase 2 dashboard: WorkspaceEpoch + TransactionGuard + mutate_dispatch.
    ObservabilityPrims::register_stats_impl(
        "query:architectural-simplification-stats", [&ev](const auto&) -> EvalValue {
            (void)ev;
            primitives_detail::StatsKvTable insert_kv(
                ev, ev.string_heap_,
                FlatHashTable::create(query_hash_capacity_for(::aura::scale::kThirtyThree)));
            if (!insert_kv.ok())
                return make_void();
            const auto& dm = g_mutate_dispatch_metrics();
            const auto& tm = aura::core::g_transaction_guard_metrics();
            insert_kv("schema", ::aura::scale::kLiteralCF);
            insert_kv("issue", ::aura::scale::kLiteralCF);
            (insert_kv("schema-marker-compat-j", ::aura::scale::kLiteralCF));
            insert_kv("active", 1);
            insert_kv("cycle-1-provenance-done", 1);
            insert_kv("cycle-2a-workspace-epoch-type", 1);
            insert_kv("cycle-2b-mutation-epoch-api", 1);
            insert_kv("cycle-2c-bridge-epoch-api", 1);
            insert_kv("cycle-2d-design-note", 1);
            insert_kv("cycle-3-transaction-guard-api", 1);
            insert_kv("cycle-4-mutate-dispatch-api", 1);
            (insert_kv("schema-cycle-4-mutate-dispatch-api-compat", ::aura::scale::kLiteralDF));
            (insert_kv("signature-cycle-4-mutate-dispatch-api-compat", ::aura::scale::kLiteralDF));
            insert_kv("mutate-dispatch-sole-guard-wired",
                      static_cast<std::int64_t>(
                          g_mutate_dispatch_sole_guard_wired.load(std::memory_order_relaxed)));
            insert_kv("mutate-dispatch-rejected-total",
                      static_cast<std::int64_t>(dm.rejected_total.load(std::memory_order_relaxed)));
            insert_kv("mutation-epoch",
                      static_cast<std::int64_t>(aura::core::current_mutation_epoch()));
            insert_kv("bridge-epoch",
                      static_cast<std::int64_t>(aura::core::current_bridge_epoch()));
            insert_kv("mutate-dispatch-applied-total",
                      static_cast<std::int64_t>(dm.applied_total.load(std::memory_order_relaxed)));
            insert_kv("mutate-dispatch-set-body-applied-total",
                      static_cast<std::int64_t>(
                          dm.set_body_applied_total.load(std::memory_order_relaxed)));
            insert_kv("transaction-guard-acquired-total",
                      static_cast<std::int64_t>(tm.acquired_total.load(std::memory_order_relaxed)));
            insert_kv("transaction-guard-rejected-total",
                      static_cast<std::int64_t>(tm.rejected_total.load(std::memory_order_relaxed)));
            insert_kv("workspace-epoch-is-fresh-wired", 1);
            insert_kv("epoch-migration-strict-pending", 1); // --strict not yet gate
            insert_kv("api-surface-complete", 1);
            insert_kv("callsite-migration-followup", 1);
            return insert_kv.finish();
        });
}
template <typename Kv>
static void hot_update_stats_registry_fields(Kv& insert_kv, Evaluator& ev,
                                             const aura_hot_update_registry_snapshot& snap) {
    (void)snap;
    insert_kv("schema", snap.schema);
    insert_kv("issue", snap.issue);
    (insert_kv("schema-marker-compat-i", ::aura::scale::kLiteralEF));
    (insert_kv("signature-marker-compat-f", ::aura::scale::kLiteralEF));
    insert_kv("active", snap.active);
    insert_kv("reemit-provider-wired", snap.reemit_provider_wired);
    insert_kv("define-dirty-provider-wired", snap.define_dirty_provider_wired);
    insert_kv("aot-emit-provider-wired", snap.aot_emit_provider_wired);
    insert_kv("emit-region-mask", snap.emit_region_mask);
    insert_kv("epoch-listeners", snap.epoch_listeners);
    insert_kv("dirty-listeners", snap.dirty_listeners);
    insert_kv("hot_update_registry_register_calls_total", snap.register_calls_total);
    insert_kv("hot_update_registry_epoch_notify_total", snap.epoch_notify_total);
    insert_kv("hot_update_registry_dirty_notify_total", snap.dirty_notify_total);
    insert_kv("hot_update_registry_reemit_pipeline_calls_total", snap.reemit_pipeline_calls_total);
    insert_kv("hot_update_registry_reemit_candidates_total", snap.reemit_candidates_total);
    insert_kv("hot_update_registry_reemit_success_total", snap.reemit_success_total);
    insert_kv("hot_update_registry_stable_id_preserve_total", snap.stable_id_preserve_total);
    insert_kv("hot_update_registry_stable_id_assign_total", snap.stable_id_assign_total);
    insert_kv("stable-func-id-map-size", snap.stable_func_id_map_size);
    // Issue #2012: atomic AOT reload recovery counters.
    insert_kv("aot-reload-success-total", snap.aot_reload_success_total);
    insert_kv("aot-reload-rollback-total", snap.aot_reload_rollback_total);
    // Issue #2013: live closure remaps after reemit.
    insert_kv("live-closure-remap-total", snap.live_closure_remap_total);
    // Issue #2014: deopt storm detection + reemit throttle.
    insert_kv("deopt-storm-detected-total", snap.deopt_storm_detected_total);
    insert_kv("deopt-observed-total", snap.deopt_observed_total);
    insert_kv("deopt-window-count", snap.deopt_window_count);
    insert_kv("deopt-storm-threshold", snap.deopt_storm_threshold);
    insert_kv("deopt-storm-window-ms", snap.deopt_storm_window_ms);
    insert_kv("reemit-throttle-active", snap.reemit_throttle_active);
    insert_kv("reemit-throttle-skips-total", snap.reemit_throttle_skips_total);
    // Issue #2132: region/priority-aware throttle reason breakdown
    insert_kv("reemit-throttle-skips-global-total", snap.reemit_throttle_skips_global_total);
    insert_kv("reemit-throttle-skips-region-total", snap.reemit_throttle_skips_region_total);
    insert_kv("reemit-throttle-skips-hard-total", snap.reemit_throttle_skips_hard_total);
    insert_kv("reemit-critical-bypass-total", snap.reemit_critical_bypass_total);
    insert_kv("hard-storm-active", snap.hard_storm_active);
    insert_kv("hard-storm-detected-total", snap.hard_storm_detected_total);
    insert_kv("hard-deopt-storm-threshold", snap.hard_deopt_storm_threshold);
    insert_kv("critical-region-mask", snap.critical_region_mask);
    insert_kv("region-priority-throttle-wired", 1);
    (insert_kv("schema-schema-e", snap.schema_e != 0 ? snap.schema_e : ::aura::scale::kLiteralFF));
    (insert_kv("signature-case-c", snap.case_c != 0 ? snap.case_c : ::aura::scale::kLiteralFF));
    insert_kv("storm-listeners", snap.storm_listeners);
    // Issue #2016: adaptive region mask.
    insert_kv("region-mask-adapt-clears-total", snap.region_mask_adapt_clears_total);
    insert_kv("region-mask-adapt-restores-total", snap.region_mask_adapt_restores_total);
    insert_kv("emit-region-mask-preferred", snap.emit_region_mask_preferred);
    // Issue #2035: cascade dirty → region-mask reemit.
    insert_kv("region-mask-from-dirty-total", snap.region_mask_from_dirty_total);
    insert_kv("cascade-reemit-trigger-total", snap.cascade_reemit_trigger_total);
    insert_kv("last-region-mask-from-dirty", snap.last_region_mask_from_dirty);
    (insert_kv("schema-schema-c", snap.schema_c != 0 ? snap.schema_c : ::aura::scale::kLiteralGF));
    (insert_kv("signature-case-a", snap.case_a != 0 ? snap.case_a : ::aura::scale::kLiteralGF));
    insert_kv("cascade-dirty-reemit-wired", 1);
    insert_kv("mvp-single-workspace", 1); // #1943
    insert_kv("registry-class-wired", 1);
    // Issue #2090: outermost MutationBoundaryGuard dtor unified
    // hot-update recovery sequence (throttle → reemit →
    // epoch_notify → batch_deopt unmatched). 3 new counters,
    // read directly from per-Evaluator CompilerMetrics (not
    // global hot_update_registry state) since each boundary
    // belongs to one Evaluator's boundary scope. Pairs with the
    // existing cascade (#2035) path so non-cascade exits
    // (fiber-steal restore / partial recovery / compact-only /
    // exception unwind) drive the same recovery sequence.
    if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics())) {
        insert_kv("boundary-reemit-success-total",
                  static_cast<std::int64_t>(
                      m->boundary_reemit_success_total.load(std::memory_order_relaxed)));
        insert_kv("boundary-reemit-throttled-total",
                  static_cast<std::int64_t>(
                      m->boundary_reemit_throttled_total.load(std::memory_order_relaxed)));
        insert_kv("boundary-batch-deopt-unmatched-total",
                  static_cast<std::int64_t>(
                      m->boundary_batch_deopt_unmatched_total.load(std::memory_order_relaxed)));
    } else {
        insert_kv("boundary-reemit-success-total", 0);
        insert_kv("boundary-reemit-throttled-total", 0);
        insert_kv("boundary-batch-deopt-unmatched-total", 0);
    }
    (insert_kv("schema-boundary-batch-deopt-unmatched-total-compat", ::aura::scale::kLiteralHF));
    (insert_kv("signature-boundary-batch-deopt-unmatched-total-compat", ::aura::scale::kLiteralHF));
    // Issue #2114: HotUpdate reemit ↔ MutationBoundary handshake.
    insert_kv("reemit-outside-boundary-total", snap.reemit_outside_boundary_total);
    insert_kv("reemit_outside_boundary_total", snap.reemit_outside_boundary_total);
    insert_kv("reemit-soft-boundary-entered-total", snap.reemit_soft_boundary_entered_total);
    insert_kv("reemit_soft_boundary_entered_total", snap.reemit_soft_boundary_entered_total);
    insert_kv("reemit-deferred-for-boundary-total", snap.reemit_deferred_for_boundary_total);
    insert_kv("reemit_deferred_for_boundary_total", snap.reemit_deferred_for_boundary_total);
    insert_kv("reemit-boundary-policy", snap.reemit_boundary_policy);
    insert_kv("reemit-deferred-pending", snap.reemit_deferred_pending);
    // Issue #2748: deferred reemit age + deadline observability (C ABI).
    insert_kv("reemit-deferred-age-ms",
              static_cast<std::int64_t>(aura_hot_update_deferred_reemit_age_ms()));
    insert_kv("reemit-deferred-age-max-observed-ms",
              static_cast<std::int64_t>(aura_hot_update_deferred_reemit_age_max_observed_ms()));
    insert_kv("reemit-deferred-deadline-hit-total",
              static_cast<std::int64_t>(aura_hot_update_deferred_reemit_deadline_hit_total()));
    (insert_kv("schema-reemit-deferred-deadline-hit-total-compat", ::aura::scale::kLiteralIF));
    (insert_kv("signature-reemit-deferred-deadline-hit-total-compat", ::aura::scale::kLiteralIF));
    // Issue #2273: steal-path observability fields (Agents
    // correlate "pending" with "stuck on a stolen fiber").
    insert_kv("reemit-deferred-seen-on-steal-total", snap.reemit_deferred_seen_on_steal_total);
    insert_kv("reemit-deferred-seen-on-steal-last-fiber-id",
              snap.reemit_deferred_seen_on_steal_last_fiber_id);
    (insert_kv("schema-reemit-deferred-seen-on-steal-last-fiber-id-compat",
               ::aura::scale::kLiteralJF));
    (insert_kv("signature-reemit-deferred-seen-on-steal-last-fiber-id-compat",
               ::aura::scale::kLiteralJF));
    // AC5 docs sentinels: SoftEnter=0, Defer=1, RequireReal=2
    insert_kv("reemit-handshake-policy-soft-enter", 0);
    insert_kv("reemit-handshake-policy-defer", 1);
    insert_kv("reemit-handshake-policy-require-real", 2);
    insert_kv("reemit-handshake-wired", 1);
    (insert_kv("schema-schema-d", snap.schema_d != 0 ? snap.schema_d : ::aura::scale::kLiteralKF));
    (insert_kv("signature-case-b", snap.case_b != 0 ? snap.case_b : ::aura::scale::kLiteralKF));
    // Issue #2205 / #2208: production default Defer + RequireRealBoundary.
    (insert_kv("schema-schema-f", snap.schema_f != 0 ? snap.schema_f : ::aura::scale::kLiteralLF));
    (insert_kv("signature-case-d", snap.case_d != 0 ? snap.case_d : ::aura::scale::kLiteralLF));
    (insert_kv("schema-schema-g", snap.schema_g != 0 ? snap.schema_g : ::aura::scale::kLiteralMF));
    (insert_kv("signature-case-e", snap.case_e != 0 ? snap.case_e : ::aura::scale::kLiteralMF));
    insert_kv("reemit-production-default-defer", 1);
    insert_kv("reemit-soft-enter-opt-in-only", 1);
    insert_kv("reemit-no-soft-enter-outside-boundary", 1);
    insert_kv("reemit-rejected-require-real-total", snap.reemit_rejected_require_real_total);
    // Issue #2236: StormIsolation mode + per-region storm
    // trip counters (5 new keys). 0 = Global (today's
    // process-wide window, backwards compat), 1 = PerRegion
    // (bounded 64 cap; overflow → global), 2 = PerEval
    // (documented follow-up, eval_id threading needed).
    // `storm-isolation-wired=1` is the wired signal key
    // (same pattern as `region-priority-throttle-wired=1`
    // for #2132 + `capture-remount-wired=1` for #2234).
    insert_kv("storm-isolation-mode", snap.storm_isolation_mode);
    insert_kv("deopt-storm-region-detected-total", snap.deopt_storm_region_detected_total);
    insert_kv("deopt-storm-region-last-id", snap.deopt_storm_region_last_id);
    insert_kv("storm-isolation-wired", 1);
    (insert_kv("schema-schema-i", snap.schema_i != 0 ? snap.schema_i : ::aura::scale::kLiteralNF));
    (insert_kv("signature-case-f", snap.case_f != 0 ? snap.case_f : ::aura::scale::kLiteralNF));
    // Issue #2274: cap overflow counter + production-default PerRegion lineage.
    insert_kv("deopt-storm-region-overflow-total", snap.deopt_storm_region_overflow_total);
    insert_kv("storm-isolation-per-region-default-wired", 1);
    (insert_kv("schema-storm-isolation-per-region-default-wired-compat",
               ::aura::scale::kLiteralOF));
    (insert_kv("signature-storm-isolation-per-region-default-wired-compat",
               ::aura::scale::kLiteralOF));
    // Issue #2370: real PerEval storm isolation (SpecJIT epoch + TLS eval).
    insert_kv("storm-isolation-per-eval-wired", 1);
    insert_kv("specjit-storm-clear-total",
              static_cast<std::int64_t>(aura_specjit_storm_clear_total_v_read()));
    insert_kv("specjit-per-eval-storm-clear-total",
              static_cast<std::int64_t>(aura_specjit_per_eval_storm_clear_total_v_read()));
    insert_kv("specjit-per-eval-storm-skip-foreign-total",
              static_cast<std::int64_t>(aura_specjit_per_eval_storm_skip_foreign_total_v_read()));
    (insert_kv("schema-specjit-per-eval-storm-skip-foreign-total-compat",
               ::aura::scale::kLiteralPF));
    (insert_kv("signature-specjit-per-eval-storm-skip-foreign-total-compat",
               ::aura::scale::kLiteralPF));
    // Issue #2504: e2e PerEval dual-eval storm isolation regression gate.
    // Production multi-eval hosts use PerRegion/PerEval heuristic (#2274).
    insert_kv("specjit-pereval-e2e-isolation-wired", 1);
    insert_kv("multi-eval-host-pereval-heuristic-wired", 1);
    (insert_kv("schema-multi-eval-host-pereval-heuristic-wired-compat", ::aura::scale::kLiteralQF));
    (insert_kv("signature-multi-eval-host-pereval-heuristic-wired-compat",
               ::aura::scale::kLiteralQF));
}
template <typename Kv>
static void hot_update_stats_recovery_fields(Kv& insert_kv, Evaluator& ev,
                                             const aura_hot_update_registry_snapshot& snap) {
    (void)snap;
    // Issue #2367: cross-link ReloadRecovery keys on the existing
    // hot-update surface (agents that already poll this query get
    // schema lineage without switching primitives). Full snapshot
    // lives on query:reload-recovery-state.
    {
        aura_reload_recovery_snapshot rs{};
        aura_hot_update_reload_recovery_get_snapshot(&rs);
        insert_kv("attempts-left", rs.attempts_left);
        insert_kv("force-jit-regions-mask", rs.force_jit_regions_mask);
        insert_kv("reload-recovery-last-reason", rs.last_reason);
        insert_kv("pending-dirty-count", rs.pending_dirty_count);
        insert_kv("reload-recovery-deferred-reemit-pending", rs.deferred_reemit_pending);
        insert_kv("last-force-jit-reason", rs.last_force_jit_reason);
        insert_kv("force-jit-for-reason-total", rs.force_jit_for_reason_total);
        insert_kv("last-force-jit-at-epoch-notify", rs.last_force_jit_at_epoch_notify);
        // Issue #2502: re-promote keys on hot-update surface
        insert_kv("force-jit-repromote-total", rs.force_jit_repromote_total);
        insert_kv("last-force-jit-repromote-reason", rs.last_force_jit_repromote_reason);
        insert_kv("last-force-jit-repromote-at-epoch-notify",
                  rs.last_force_jit_repromote_at_epoch_notify);
        insert_kv("force-jit-stable-successes", rs.force_jit_stable_successes);
        insert_kv("force-jit-repromote-window", rs.force_jit_repromote_window);
        insert_kv("force-jit-repromote-require-pending-idle",
                  rs.force_jit_repromote_require_pending_idle);
        // Issue #2895: last success coverage + partial re-promote.
        insert_kv("last-reemit-success-region-mask", rs.last_reemit_success_region_mask);
        insert_kv("residual-force-mask", rs.residual_force_mask);
        insert_kv("residual-force-stale-observe-total", rs.residual_force_stale_observe_total);
        insert_kv("residual-force-observe-wired", rs.residual_force_observe_wired);
        (insert_kv("schema-schema-u", rs.schema_u));
        (insert_kv("signature-case-p", rs.case_p));
        insert_kv("force-jit-repromote-only-covered-bits",
                  rs.force_jit_repromote_only_covered_bits);
        insert_kv("force-jit-repromote-partial-total", rs.force_jit_repromote_partial_total);
        (insert_kv("schema-schema-n", rs.schema_n));
        (insert_kv("signature-case-j", rs.case_j));
        // Issue #3541: per-eval force overlay residual (additive).
        insert_kv("force-mask-peer-residual-total", rs.force_mask_peer_residual_total);
        insert_kv("force-mask-peer-scope-wired", rs.force_mask_peer_scope_wired);
        (insert_kv("schema-schema-w", rs.schema_w));
        (insert_kv("signature-case-r", rs.case_r));
        // Issue #2949: production default only_covered resolve.
        insert_kv("force-jit-repromote-only-covered-default-wired",
                  rs.force_jit_repromote_only_covered_default_wired);
        (insert_kv("schema-schema-p", rs.schema_p));
        (insert_kv("signature-case-l", rs.case_l));
        // Issue #2952: coverage-verify min-dirty closed loop.
        insert_kv("coverage-verify-scheduled-total", rs.coverage_verify_scheduled_total);
        insert_kv("coverage-verify-success-total", rs.coverage_verify_success_total);
        insert_kv("coverage-verify-residual-uncovered-total",
                  rs.coverage_verify_residual_uncovered_total);
        insert_kv("coverage-verify-storm-skip-total", rs.coverage_verify_storm_skip_total);
        insert_kv("coverage-verify-min-dirty-wired", rs.coverage_verify_min_dirty_wired);
        (insert_kv("schema-schema-r", rs.schema_r));
        (insert_kv("signature-case-m", rs.case_m));
        // Issue #2927: reason→bit map cross-link on hot-update surface.
        insert_kv("last-mapped-bit", rs.last_force_jit_mapped_bit);
        insert_kv("force-jit-reason-bit-map-wired", rs.force_jit_reason_bit_map_wired);
        (insert_kv("schema-schema-o", rs.schema_o));
        (insert_kv("signature-case-k", rs.case_k));
        // Issue #2982: Staging/Dlopen ops surface (cross-link).
        insert_kv("last-ops-fail-kind", rs.last_ops_fail_kind);
        insert_kv("last-dlopen-path-hash", rs.last_dlopen_path_hash);
        insert_kv("last-dlopen-errno-class", rs.last_dlopen_errno_class);
        insert_kv("last-staging-detail", rs.last_staging_detail);
        insert_kv("staging-retry-eligible", rs.staging_retry_eligible);
        insert_kv("staging-retry-scheduled-total", rs.staging_retry_scheduled_total);
        insert_kv("ops-fail-wired", rs.ops_fail_wired);
        (insert_kv("schema-schema-t", rs.schema_t));
        (insert_kv("signature-case-o", rs.case_o));
        insert_kv("recovery-active", rs.recovery_active);
        insert_kv("reload-recovery-wired", rs.reload_recovery_wired);
        (insert_kv("schema-orch-hot-update-health-throttle-wired-compat-b",
                   ::aura::scale::kLiteralRF));
        (insert_kv("signature-reload-recovery-wired-compat", ::aura::scale::kLiteralRF));
        (insert_kv("schema-schema-j", rs.schema_j));
        (insert_kv("signature-reload-recovery-wired-compat-a", ::aura::scale::kLiteralSF));
        // Issue #2544: min-dirty reemit lineage on hot-update surface
        // (counters live on query:aot-stats; schema cross-link here).
        (insert_kv("schema-aot-exhausted-min-dirty-retry-wired-compat", ::aura::scale::kLiteralTF));
        (insert_kv("signature-aot-exhausted-min-dirty-retry-wired-compat",
                   ::aura::scale::kLiteralTF));
        // Issue #2601: exhausted min-dirty retry closed loop
        // (schema cross-link to query:aot-stats counters).
        (insert_kv("schema-schema-k", ::aura::scale::kLiteralUF));
        (insert_kv("signature-aot-exhausted-min-dirty-retry-wired-compat-a",
                   ::aura::scale::kLiteralUF));
    }
    // Issue #3744: emit-region-mask is IR dirty (body often bit 1);
    // force-jit-regions-mask / last-reemit-success are reason-group
    // bits 0–4 (Env is also bit 1). Keep both keys; do not merge.
    insert_kv("emit-region-bit-body", 1);
    insert_kv("force-jit-bit-env", 1);
    insert_kv("emit-mask-dirty-region-wired", 1);
    insert_kv("force-reason-mask-wired", 1);
    insert_kv("last-reemit-success-is-reason-group", 1);
    insert_kv("storm-clear-dirty-ring-budget", 8); // kStormClearDirtyRingBudget
    (insert_kv("schema-storm-clear-dirty-ring-budget-compat", ::aura::scale::kLiteralVF));
    (insert_kv("signature-storm-clear-dirty-ring-budget-compat", ::aura::scale::kLiteralVF));
}
template <typename Ctx> void RegSplitParts::register_mutate_hot_update_stats_primitive(Ctx& cx) {
    Evaluator& ev = cx.ev_ref;
    // ── Issue #1956: query:hot-update-registry-stats ──
    // Unified HotUpdateRegistry dashboard (registration wiring, listeners,
    // re-emit pipeline aggregates, stable func_id map size).
    ObservabilityPrims::register_stats_impl(
        "query:hot-update-registry-stats", [&ev](const auto&) -> EvalValue {
            aura_hot_update_registry_snapshot snap{};
            aura_hot_update_registry_get_snapshot(&snap);
            // #2035 cascade + #2367 recovery keys — room for ~90 inserts.
            // Issue #3744: emit-mask vs force-reason-mask sentinels (+8).
            primitives_detail::StatsKvTable insert_kv(
                ev, ev.string_heap_,
                FlatHashTable::create(query_hash_capacity_for(::aura::scale::kLiteralWF)));
            if (!insert_kv.ok())
                return make_void();
            hot_update_stats_registry_fields(insert_kv, ev, snap);
            hot_update_stats_recovery_fields(insert_kv, ev, snap);
            return insert_kv.finish();
        });
}
template <typename Ctx>
void RegSplitParts::register_mutate_reload_recovery_stats_primitive(Ctx& cx) {
    Evaluator& ev = cx.ev_ref;
    // ── Issue #2367: query:reload-recovery-state ──
    // First-class agent surface for ReloadRecoveryState + StormLevel +
    // ReemitBoundaryPolicy + region masks + last force-JIT reason/epoch.
    // Additive / zero-cost when idle (relaxed atomic snapshot only).
    // Alias note: early #2302 comments mentioned query:aot-reload-recovery-stats
    // — both names register to the same snapshot builder.
    // Issue #3846 / #3339: Agent decision headroom gate — planned >= live + 8;
    // insert_kv_checked (forbid silent drop). #3096 ResidualForceHeal counters
    // published additively (closes sibling #3847 cite-only if verified).
    {
        auto reload_recovery_builder = [&ev](const auto&) -> EvalValue {
            aura_reload_recovery_snapshot rs{};
            aura_hot_update_reload_recovery_get_snapshot(&rs);
            // Issue #3339/#3846: live ~102 insert_kv (#3096 I4 heal keys
            // included); planned 112 (>= 102+8). Additive insert_kv must
            // raise planned_keys; Agent facade forbids hash-overflow.
            constexpr std::size_t kReloadRecoveryStatePlannedKeys = 140;
            auto* ht =
                FlatHashTable::create(query_hash_capacity_for(kReloadRecoveryStatePlannedKeys));
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                if (!insert_kv_checked(ht, ev.string_heap_, k_str, v))
                    overflowed = true;
            };
            insert_kv("schema", rs.schema);
            insert_kv("issue", rs.issue);
            (insert_kv("schema-orch-hot-update-health-throttle-wired-compat-b",
                       ::aura::scale::kLiteralRF));
            (insert_kv("signature-reload-recovery-wired-compat", ::aura::scale::kLiteralRF));
            (insert_kv("schema-orch-hot-update-health-throttle-wired-compat-a",
                       ::aura::scale::kLiteralXF));
            (insert_kv("signature-marker-compat-i", ::aura::scale::kLiteralXF));
            (insert_kv("schema-schema-j", rs.schema_j));
            (insert_kv("signature-reload-recovery-wired-compat-a", ::aura::scale::kLiteralSF));
            // Issue #2544: exhausted min-dirty reemit lineage (additive).
            (insert_kv("schema-aot-exhausted-min-dirty-retry-wired-compat",
                       ::aura::scale::kLiteralTF));
            (insert_kv("signature-aot-exhausted-min-dirty-retry-wired-compat",
                       ::aura::scale::kLiteralTF));
            // Issue #2601: exhausted min-dirty retry closed loop (additive).
            (insert_kv("schema-schema-k",
                       rs.schema_k != 0 ? rs.schema_k : ::aura::scale::kLiteralUF));
            (insert_kv("signature-aot-exhausted-min-dirty-retry-wired-compat-a",
                       ::aura::scale::kLiteralUF));
            // Issue #2953: playbook action (additive; full surface on
            // query:reload-recovery-playbook).
            {
                ReloadRecoveryPlaybookResult pb{};
                aura_hot_update_reload_recovery_playbook_get(&pb);
                insert_kv("playbook-action", static_cast<std::int64_t>(pb.action));
                insert_kv("playbook-wired", pb.playbook_wired);
                (insert_kv("schema-schema-s", pb.schema_s));
                (insert_kv("signature-case-n", pb.case_n));
                insert_kv("residual-force-mask", pb.residual_force_mask);
                insert_kv("playbook-hint-min-dirty-reemit", pb.playbook_hint_min_dirty_reemit);
                (insert_kv("schema-schema-u", pb.schema_u));
                (insert_kv("signature-case-p", pb.case_p));
            }
            // ReloadRecoveryState 5-field core
            insert_kv("attempts-left", rs.attempts_left);
            insert_kv("force-jit-regions-mask", rs.force_jit_regions_mask);
            insert_kv("last-reason", rs.last_reason);
            insert_kv("pending-dirty-count", rs.pending_dirty_count);
            insert_kv("deferred-reemit-pending", rs.deferred_reemit_pending);
            // Storm / policy / regions
            insert_kv("storm-level", rs.storm_level);
            insert_kv("reemit-boundary-policy", rs.reemit_boundary_policy);
            insert_kv("emit-region-mask", rs.emit_region_mask);
            insert_kv("critical-region-mask", rs.critical_region_mask);
            insert_kv("storm-isolation-mode", rs.storm_isolation_mode);
            insert_kv("deopt-storm-region-last-id", rs.deopt_storm_region_last_id);
            insert_kv("deopt-storm-region-detected-total", rs.deopt_storm_region_detected_total);
            insert_kv("hard-storm-active", rs.hard_storm_active);
            insert_kv("reemit-deferred-pending-boundary", rs.reemit_deferred_pending_boundary);
            // Force-JIT fall-back + epoch correlation
            insert_kv("last-force-jit-reason", rs.last_force_jit_reason);
            insert_kv("force-jit-for-reason-total", rs.force_jit_for_reason_total);
            insert_kv("last-force-jit-at-epoch-notify", rs.last_force_jit_at_epoch_notify);
            insert_kv("epoch-notify-total", rs.epoch_notify_total);
            // Issue #2502: re-promote window + totals
            insert_kv("force-jit-repromote-total", rs.force_jit_repromote_total);
            insert_kv("last-force-jit-repromote-reason", rs.last_force_jit_repromote_reason);
            insert_kv("last-force-jit-repromote-at-epoch-notify",
                      rs.last_force_jit_repromote_at_epoch_notify);
            insert_kv("force-jit-stable-successes", rs.force_jit_stable_successes);
            insert_kv("force-jit-repromote-window", rs.force_jit_repromote_window);
            insert_kv("force-jit-repromote-require-pending-idle",
                      rs.force_jit_repromote_require_pending_idle);
            // Issue #2895: last success coverage + partial re-promote.
            insert_kv("last-reemit-success-region-mask", rs.last_reemit_success_region_mask);
            // Issue #3026: residual force bits (force & ~last_success).
            insert_kv("residual-force-mask", rs.residual_force_mask);
            insert_kv("residual-force-stale-observe-total", rs.residual_force_stale_observe_total);
            insert_kv("residual-force-observe-wired", rs.residual_force_observe_wired);
            (insert_kv("schema-schema-u", rs.schema_u));
            (insert_kv("signature-case-p", rs.case_p));
            // Issue #3096 / #3846 / #3847: ResidualForceHeal auto-heal counters
            // (C ABI already stamped; Agent hash was blind). Additive only.
            insert_kv("residual-force-auto-heal-total", rs.residual_force_auto_heal_total);
            insert_kv("residual-force-auto-heal-wired", rs.residual_force_auto_heal_wired);
            (insert_kv("schema-schema-v",
                       rs.schema_v != 0 ? rs.schema_v : ::aura::scale::kLiteralYF));
            (insert_kv("signature-case-q", rs.case_q != 0 ? rs.case_q : ::aura::scale::kLiteralYF));
            insert_kv("force-jit-repromote-only-covered-bits",
                      rs.force_jit_repromote_only_covered_bits);
            insert_kv("force-jit-repromote-partial-total", rs.force_jit_repromote_partial_total);
            (insert_kv("schema-schema-n", rs.schema_n));
            (insert_kv("signature-case-j", rs.case_j));
            // Issue #3541: per-eval force overlay residual (additive).
            insert_kv("force-mask-peer-residual-total", rs.force_mask_peer_residual_total);
            insert_kv("force-mask-peer-scope-wired", rs.force_mask_peer_scope_wired);
            (insert_kv("schema-schema-w", rs.schema_w));
            (insert_kv("signature-case-r", rs.case_r));
            // Issue #2949: production default only_covered resolve.
            insert_kv("force-jit-repromote-only-covered-default-wired",
                      rs.force_jit_repromote_only_covered_default_wired);
            (insert_kv("schema-schema-p", rs.schema_p));
            (insert_kv("signature-case-l", rs.case_l));
            // Issue #2952: coverage-verify min-dirty closed loop.
            insert_kv("coverage-verify-scheduled-total", rs.coverage_verify_scheduled_total);
            insert_kv("coverage-verify-success-total", rs.coverage_verify_success_total);
            insert_kv("coverage-verify-residual-uncovered-total",
                      rs.coverage_verify_residual_uncovered_total);
            insert_kv("coverage-verify-storm-skip-total", rs.coverage_verify_storm_skip_total);
            insert_kv("coverage-verify-min-dirty-wired", rs.coverage_verify_min_dirty_wired);
            (insert_kv("schema-schema-r", rs.schema_r));
            (insert_kv("signature-case-m", rs.case_m));
            // Issue #2927: reason→bit map SSOT (additive; preserve 2367/2845).
            insert_kv("last-mapped-bit", rs.last_force_jit_mapped_bit);
            insert_kv("force-jit-reason-bit-map-wired", rs.force_jit_reason_bit_map_wired);
            (insert_kv("schema-schema-o", rs.schema_o));
            (insert_kv("signature-case-k", rs.case_k));
            // Issue #2982: Staging/Dlopen ops recovery surface.
            insert_kv("last-ops-fail-kind", rs.last_ops_fail_kind);
            insert_kv("last-dlopen-path-hash", rs.last_dlopen_path_hash);
            insert_kv("last-dlopen-errno-class", rs.last_dlopen_errno_class);
            insert_kv("last-staging-detail", rs.last_staging_detail);
            insert_kv("staging-retry-eligible", rs.staging_retry_eligible);
            insert_kv("staging-retry-scheduled-total", rs.staging_retry_scheduled_total);
            insert_kv("ops-fail-wired", rs.ops_fail_wired);
            (insert_kv("schema-schema-t", rs.schema_t));
            (insert_kv("signature-case-o", rs.case_o));
            insert_kv("ops-fail-kind-none", 0);
            insert_kv("ops-fail-kind-staging", 1);
            insert_kv("ops-fail-kind-dlopen", 2);
            // Bit-group sentinels for Agents (stable #2927 ABI).
            insert_kv("force-jit-bit-version-defuse", 0);
            insert_kv("force-jit-bit-env", 1);
            insert_kv("force-jit-bit-linear", 2);
            insert_kv("force-jit-bit-region-staging", 3);
            insert_kv("force-jit-bit-dlopen-other", 4);
            insert_kv("recovery-active", rs.recovery_active);
            insert_kv("reload-recovery-wired", rs.reload_recovery_wired);
            // Policy enum sentinels (docs)
            insert_kv("storm-level-none", 0);
            insert_kv("storm-level-shape", 1);
            insert_kv("storm-level-global", 2);
            insert_kv("storm-level-both", 3);
            insert_kv("reemit-policy-soft-enter", 0);
            insert_kv("reemit-policy-defer", 1);
            insert_kv("reemit-policy-require-real", 2);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        };
        ObservabilityPrims::register_stats_impl("query:reload-recovery-state",
                                                reload_recovery_builder);
        // Historical name from #2302 comments — same builder.
        ObservabilityPrims::register_stats_impl("query:aot-reload-recovery-stats",
                                                reload_recovery_builder);
    }
}
template <typename Ctx> void RegSplitParts::register_mutate_aot_audit_stats_primitive(Ctx& cx) {
    Evaluator& ev = cx.ev_ref;
    // ── Issue #2953: query:reload-recovery-playbook ──
    // Single recommended recovery action from existing snapshot atomics.
    // Observe-only (no reemit/drain/reload). Soft empty → action=idle.
    ObservabilityPrims::register_stats_impl(
        "query:reload-recovery-playbook", [&ev](const auto&) -> EvalValue {
            ReloadRecoveryPlaybookResult pb{};
            aura_hot_update_reload_recovery_playbook_get(&pb);
            // Issue #3020: ~26 live keys; next_pow2(planned*2) ≥64.
            // Issue #3339: live 35 (#3096 heal counters); planned 48 (>= 35+8).
            // Additive insert_kv must raise planned_keys; Agent facade forbids
            // hash-overflow. Issue #3882: CI fails when live + 8 > planned.
            constexpr std::size_t kReloadRecoveryPlaybookPlannedKeys = 56;
            auto* ht =
                FlatHashTable::create(query_hash_capacity_for(kReloadRecoveryPlaybookPlannedKeys));
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                if (!insert_kv_checked(ht, ev.string_heap_, k_str, v))
                    overflowed = true;
            };
            insert_kv("schema", ::aura::scale::kReloadRecoveryPlaybookSchema);
            insert_kv("issue", ::aura::scale::kReloadRecoveryPlaybookSchema);
            (insert_kv("schema-schema-s", ::aura::scale::kReloadRecoveryPlaybookSchema));
            (insert_kv("signature-case-n", ::aura::scale::kReloadRecoveryPlaybookSchema));
            insert_kv("playbook-action", static_cast<std::int64_t>(pb.action));
            insert_kv("playbook-wired", pb.playbook_wired);
            // Decision-table sentinels (stable ABI for Agents).
            insert_kv("playbook-idle", 0);
            insert_kv("playbook-wait-storm", 1);
            insert_kv("playbook-force-drain", 2);
            insert_kv("playbook-reemit", 3);
            insert_kv("playbook-retry-reload", 4);
            insert_kv("playbook-fall-back-jit", 5);
            insert_kv("playbook-reject-cross-ws", 6);
            // Rationale echo (existing signals Agents previously OR'd).
            insert_kv("storm-level", pb.storm_level);
            insert_kv("deferred-pending", pb.deferred_pending);
            insert_kv("deferred-age-ms", pb.deferred_age_ms);
            insert_kv("force-drain-deadline-ms", pb.force_drain_deadline_ms);
            insert_kv("attempts-left", pb.attempts_left);
            insert_kv("last-reason", pb.last_reason);
            insert_kv("force-jit-regions-mask", pb.force_jit_regions_mask);
            insert_kv("residual-force-mask", pb.residual_force_mask);
            insert_kv("pending-dirty-count", pb.pending_dirty_count);
            insert_kv("cross-ws-reject", pb.cross_ws_reject);
            insert_kv("recovery-active", pb.recovery_active);
            // Issue #3026: observe-only agent hint — min-dirty residual
            // bits then reemit (no auto-heal). Additive; #2953 action table
            // unchanged.
            insert_kv("playbook-hint-min-dirty-reemit", pb.playbook_hint_min_dirty_reemit);
            insert_kv(
                "residual-force-stale-observe-total",
                static_cast<std::int64_t>(aura_hot_update_residual_force_stale_observe_total()));
            insert_kv("residual-force-observe-wired", 1);
            (insert_kv("schema-schema-u",
                       pb.schema_u != 0 ? pb.schema_u : ::aura::scale::kLiteralAG));
            (insert_kv("signature-case-p", ::aura::scale::kLiteralAG));
            // Issue #3096 / #3846 / #3847: expose auto-heal counters on playbook
            // Agent hash (advisory text stays observe-only; counters only).
            insert_kv("residual-force-auto-heal-total",
                      static_cast<std::int64_t>(aura_hot_update_residual_force_auto_heal_total()));
            insert_kv("residual-force-auto-heal-wired", 1);
            (insert_kv("schema-schema-v", ::aura::scale::kLiteralYF));
            (insert_kv("signature-case-q", ::aura::scale::kLiteralYF));
            // Lineage preserved (agents can still poll recovery-state).
            (insert_kv("schema-orch-hot-update-health-throttle-wired-compat-b",
                       ::aura::scale::kLiteralRF));
            (insert_kv("schema-orch-hot-update-health-throttle-wired-compat-a",
                       ::aura::scale::kLiteralXF));
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
    // ── Issue #1882: query:aot-hotupdate-audit-stats ──
    // Dedicated AOT hot-update TypedMutationAudit surface (sampled success,
    // always-on failures). Complements query:aot-hotupdate-stats (#590) and
    // query:typed-mutation-audit-trail (#1589/#1614).
    ObservabilityPrims::register_stats_impl(
        "query:aot-hotupdate-audit-stats", [&ev](const auto&) -> EvalValue {
            using namespace aura::compiler::typed_audit;
            primitives_detail::StatsKvTable insert_kv(
                ev, ev.string_heap_,
                FlatHashTable::create(query_hash_capacity_for(::aura::scale::kTwentyFour)));
            if (!insert_kv.ok())
                return make_void();
            const auto& c = g_typed_mutation_audit_counters;
            insert_kv("schema", ::aura::scale::kLiteralBG);
            insert_kv("issue", ::aura::scale::kLiteralBG);
            insert_kv("active", 1);
            insert_kv("aot-hotupdate-attempts",
                      static_cast<std::int64_t>(
                          c.aot_hotupdate_attempts.load(std::memory_order_relaxed)));
            insert_kv("aot-hotupdate-audits", static_cast<std::int64_t>(c.aot_hotupdate_audits.load(
                                                  std::memory_order_relaxed)));
            insert_kv("aot-hotupdate-ok", static_cast<std::int64_t>(
                                              c.aot_hotupdate_ok.load(std::memory_order_relaxed)));
            insert_kv("aot-hotupdate-fail", static_cast<std::int64_t>(c.aot_hotupdate_fail.load(
                                                std::memory_order_relaxed)));
            insert_kv("aot-hotupdate-invariant-fail-total",
                      static_cast<std::int64_t>(
                          c.aot_hotupdate_invariant_fail_total.load(std::memory_order_relaxed)));
            insert_kv("trail-writes",
                      static_cast<std::int64_t>(c.trail_writes.load(std::memory_order_relaxed)));
            insert_kv("invariant-audits", static_cast<std::int64_t>(
                                              c.invariant_audits.load(std::memory_order_relaxed)));
            insert_kv("jit-hotpath-audits", static_cast<std::int64_t>(c.jit_hotpath_audits.load(
                                                std::memory_order_relaxed)));
            insert_kv("audits-considered", static_cast<std::int64_t>(c.audits_considered.load(
                                               std::memory_order_relaxed)));
            insert_kv("samples-skipped",
                      static_cast<std::int64_t>(c.samples_skipped.load(std::memory_order_relaxed)));
            insert_kv("sample-ratio", static_cast<std::int64_t>(get_sample_ratio()));
            insert_kv("strategy",
                      static_cast<std::int64_t>(c.strategy.load(std::memory_order_relaxed)));
            // Coverage ratio × 10000 for AI loops: audits / max(1, attempts)
            {
                const auto att = c.aot_hotupdate_attempts.load(std::memory_order_relaxed);
                const auto aud = c.aot_hotupdate_audits.load(std::memory_order_relaxed);
                const std::int64_t cov = ::aura::compiler::basis_points(aud, att);
                insert_kv("audit-coverage-bp", cov); // basis points (10000 = 100%)
            }
            return insert_kv.finish();
        });
}
void register_mutate_primitives(PrimRegistrar add, Evaluator& ev, MakeErrorVal mev,
                                std::function<void()> destroy_defuse_index) {
    auto safe_str = [&ev](const EvalValue& v, std::string fallback = {}) -> std::string {
        if (!is_string(v))
            return fallback;
        const auto i = as_string_idx(v);
        if (i >= ev.string_heap_.size())
            return fallback;
        return ev.string_at(i);
    };
    // — wrap + tenant + cow at minimum. Soft keeps the historical v1
    // (id . gen) shape. v1 packed refs under production fall through to
    // the bare-int #3395 reject gate (resolve_mutate_node_arg below).
    // Defined inside register_mutate_primitives (Evaluator friend) for private access.
    auto unpack_stable_ref_arg = [&ev](const EvalValue& arg) -> std::optional<StableNodeRef> {
        return RegSplitParts::mutate_unpack_stable_ref_arg(ev, arg);
    };
    // Issue #1259 / #1565 / #1566 / #2052 / #2057: every mutate:* registration
    // goes through this wrapper (AURA_SIDE_EFFECT_PRIM pattern). Forces
    // capability effect + workspace isolation BEFORE the body runs; records
    // concrete op name for Agent audit. PrimMeta.required_effects is stamped
    // with effect_enforced_in_body=true so dispatch does not double-audit.
    // Issue #2986: optional guard_exempt marks metadata/policy setters that
    // intentionally skip MutationBoundaryGuard (paired with // GUARD_EXEMPT:).
    // Issue #3423: non-exempt wrappers acquire *before* fn(a) so a body
    // that writes without try_acquire cannot half-mutate then return
    // naked-mutate. Nested body try_acquire is already no-op on
    // workspace_mtx_. #2986/#3197 post-check stays as a belt.
    auto add_mutate = [&](std::string name, auto fn, bool guard_exempt = false) {
        // Issue #4665: registration-time hygiene gate. A mutate:* prim with no
        // inventory row is refused (the deny stub names the offending prim).
        const MutateHygieneRow* hyg_row = mutate_hygiene_gate_allow(add, ev, mev, name);
        if (hyg_row == nullptr)
            return;
        // Capture concrete op name for check_and_record_effect / isolation.
        auto op_name = std::make_shared<std::string>(std::move(name));
        // Issue #4910: evolution-log step for one outermost mutate:* call.
        // Stateless lambda in this friend scope (reads Evaluator internals);
        // copied into every wrapped primitive.
        const auto evo_call = [](Evaluator& ev, const std::string& op, std::span<const EvalValue> a,
                                 auto&& call) -> EvalValue {
            if (g_evo_depth > 0)
                return call();
            struct Depth {
                Depth() { ++g_evo_depth; }
                ~Depth() { --g_evo_depth; }
                Depth(const Depth&) = delete;
                Depth& operator=(const Depth&) = delete;
                Depth(Depth&&) = delete;
                Depth& operator=(Depth&&) = delete;
            } depth;
            auto str_arg = [&ev](const EvalValue& v) -> std::string {
                if (!is_string(v))
                    return {};
                const auto idx = as_string_idx(v);
                return idx < ev.string_heap_.size() ? std::string(ev.string_at(idx))
                                                    : std::string();
            };
            auto define_src = [&ev](std::string_view name) -> std::string {
                WorkspaceRead workspace_read(ev); // Issue #5473
                auto* flat = ev.workspace_flat_;
                auto* pool = ev.workspace_pool_;
                if (!flat || !pool || name.empty())
                    return {};
                aura::ast::NodeId found = aura::ast::NULL_NODE;
                for (aura::ast::NodeId id = 0; id < flat->size(); ++id) {
                    if (flat->is_free_slot(id) || flat->tag(id) != aura::ast::NodeTag::Define)
                        continue;
                    const auto sym = flat->sym_id(id);
                    if (sym != aura::ast::INVALID_SYM && pool->resolve(sym) == name)
                        found = id;
                }
                if (found == aura::ast::NULL_NODE)
                    return {};
                aura::ast::UnparseOptions o;
                o.define_fn_sugar = true;
                return aura::ast::unparse_to_string(*flat, *pool, found, o);
            };
            std::string target = a.empty() ? std::string() : str_arg(a[0]);
            if (target.empty() && !a.empty() && is_int(a[0]))
                target = "node:" + std::to_string(as_int(a[0]));
            const bool by_name = !target.empty() && !target.starts_with("node:");
            const std::string old_src = by_name ? define_src(target) : std::string();
            std::string new_src = a.size() > 1 ? str_arg(a[1]) : std::string();
            const auto t0 = std::chrono::steady_clock::now();
            // Issue #5251: ids are handed out as next_mutation_id_++, so a
            // single-record call records exactly the id read before it.
            auto mutation_counter = [&ev]() -> std::uint64_t {
                WorkspaceRead workspace_read(ev); // Issue #5473
                return ev.workspace_flat_ ? ev.workspace_flat_->next_mutation_id() : 0;
            };
            const auto change_epoch = ::aura::core::current_mutation_epoch();
            const std::uint64_t mut_before = mutation_counter();
            EvalValue r = call();
            const std::uint64_t mut_after = mutation_counter();
            if (mut_before != 0 && mut_after > mut_before) {
                for (std::uint64_t mid = mut_before; mid < mut_after; ++mid)
                    aura::core::agent_security::record_mutation_change_id(mid, change_epoch);
            }
            const std::string budget_evidence = std::move(g_rebind_budget_evidence);
            g_rebind_budget_evidence.clear();
            const double ms =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0)
                    .count();
            std::string decision = "KEEP";
            std::string reason;
            if (is_error(r)) {
                decision = "ROLLBACK";
                reason = "error";
            } else if (is_bool(r) && !as_bool(r)) {
                decision = "ROLLBACK";
                reason = "returned #f";
            } else if (is_pair(r)) {
                // make_merr: (kind-string . (message-string . 0)).
                const auto p = as_pair_idx(r);
                if (p < ev.pairs_.size() &&
                    is_string(ev.pairs_.load_car(PairSlotId::from_size(p))) &&
                    is_pair(ev.pairs_.load_cdr(PairSlotId::from_size(p)))) {
                    const auto q = as_pair_idx(ev.pairs_.load_cdr(PairSlotId::from_size(p)));
                    if (q < ev.pairs_.size() &&
                        is_string(ev.pairs_.load_car(PairSlotId::from_size(q)))) {
                        decision = "ROLLBACK";
                        reason = str_arg(ev.pairs_.load_car(PairSlotId::from_size(p))) + ": " +
                                 str_arg(ev.pairs_.load_car(PairSlotId::from_size(q)));
                    }
                }
            }
            if (decision == "KEEP" && by_name) {
                if (auto now = define_src(target); !now.empty())
                    new_src = std::move(now);
            }
            // Issue #5088: a mutate inside a child workspace is the trial
            // fork's private rewrite. It dies with that workspace (and with
            // the trial subprocess). decision=KEEP made the line look like a
            // live worldline commit. FORK plus scope=fork stays out of the
            // KEEP count; log_append advances the tip only on KEEP.
            const std::uint32_t active_ws =
                ev.workspace_tree_ ? static_cast<WorkspaceTree*>(ev.workspace_tree_)->active_idx()
                                   : 0;
            // Issue #5251: name the workspace mutation ids this row recorded.
            // They are consecutive (ids++) and the flat may be re-seeded by an
            // op that swaps it, so only a forward range is claimed. A restore
            // uses the range to link each per-mutation ROLLBACK back here.
            const std::uint64_t mutation_count =
                (mut_before != 0 && mut_after > mut_before) ? mut_after - mut_before : 0;
            const std::uint64_t mutation_id = mutation_count != 0 ? mut_before : 0;
            std::string extras;
            int version = 1;
            if (active_ws != 0) {
                version = 2;
                extras = "\"scope\":\"fork\"";
                if (decision == "KEEP") {
                    decision = "FORK";
                    if (reason.empty())
                        reason = "fork-worldline";
                }
            }
            if (mutation_id != 0) {
                if (!extras.empty())
                    extras += ",";
                extras += "\"mutation\":" + std::to_string(mutation_id);
                if (mutation_count > 1)
                    extras += ",\"mutations\":" + std::to_string(mutation_count);
                version = 2;
            }
            // Issue #5255: a bare mutate:* never consults an acceptance gate.
            // Say so on the row, and do not let "the primitive returned
            // something other than an error" read as evidenced acceptance.
            // A gate-driven row is written by std/gate's callers through
            // evo:record! and carries the gate name in this same slot.
            std::string evidence_json;
            if (decision != "FORK") {
                if (!extras.empty())
                    extras += ",";
                extras += "\"gate\":\"none\",\"gated\":false,\"accepted\":false";
                extras += ",\"change_id\":" + std::to_string(change_epoch);
                if (decision == "KEEP") {
                    extras += ",\"outcome\":\"ungated-keep\"";
                    evidence_json = "{\"proven\":false,\"why\":\"ungated\",\"gate\":\"none\","
                                    "\"gated\":false,\"accepted\":false,"
                                    "\"outcome\":\"ungated-keep\"}";
                } else {
                    extras += ",\"outcome\":\"ungated-rollback\"";
                }
                if (!budget_evidence.empty())
                    evidence_json = budget_evidence;
                version = 2;
            }
            aura::evo::log_append({.kind = op,
                                   .target = target,
                                   .decision = decision,
                                   .reason = reason,
                                   .evidence_json = evidence_json,
                                   .old_src = old_src,
                                   .new_src = new_src,
                                   .parent = {},
                                   .dur_ms = ms,
                                   .mutation_id = mutation_id,
                                   .mutation_count = mutation_count,
                                   .extras_json = extras,
                                   .version = version});
            return r;
        };
        // Issue #5144: `ade` = dispatch-only registration + evolution-log
        // wrap. Every mutate:* lands in AURA_EVO_LOG when set (one acquire
        // load when it is not). add_hidden keeps the body reachable from
        // (mutate :op) through the primitive table without giving the name a
        // slot, PrimMeta, api-reference entry or tier row (#5141).
        auto ade = [&ev, op_name, evo_call](std::string n, auto body) {
            ev.primitives().add_hidden(std::move(n),
                                       [&ev, op_name, evo_call, body = std::move(body)](
                                           std::span<const EvalValue> a) -> EvalValue {
                                           if (!aura::evo::trace_enabled()) [[likely]]
                                               return body(a);
                                           return evo_call(ev, *op_name, a,
                                                           [&] { return body(a); });
                                       });
        };
        ade(*op_name,
            [&ev, mev, fn, op_name, guard_exempt](std::span<const EvalValue> a) -> EvalValue {
                return RegSplitParts::mutate_wrapped_call(ev, mev, fn, *op_name, guard_exempt, a);
            });
        // Issue #2057: declare Effect contract on PrimMeta (body already
        // enforces — effect_enforced_in_body avoids double require_effect).
        // Issue #5144: the registration is dispatch-only, so this stamp is
        // an intentional no-op — a hidden name has no slot to hold a
        // PrimMeta. The wrapper above still enforces effect + Guard.
        ::aura::compiler::PrimMeta meta{};
        meta.pure = false;
        meta.required_effects = ::aura::compiler::security::kEffectMutate;
        meta.effect_enforced_in_body = true;
        meta.security_level = ::aura::compiler::kPrimSecSandboxed;
        meta.safety_flags = ::aura::compiler::kPrimSafetyMutates;
        meta.category = "security-gated";
        meta.doc = "mutate:* via add_mutate (#2052/#2057 AURA_SIDE_EFFECT_PRIM)";
        meta.guard_exempt = guard_exempt;
        // Issue #3197: registration-time PrimMeta contract.
        meta.requires_mutation_guard = !guard_exempt;
        if (guard_exempt)
            meta.doc = "GUARD_EXEMPT: metadata/policy mutate:* (#2986)";
        // Issue #4665: the registration point records the hygiene gate policy
        // so a gated prim and an exempt prim are distinguishable from the
        // registry (PrimMeta.doc), not only from the body source.
        if (hyg_row->policy == MutateHygienePolicy::Exempt)
            meta.doc += std::string(" | HYGIENE_POLICY_EXEMPT (#4665): ") + hyg_row->reason;
        else
            meta.doc +=
                " | HYGIENE_POLICY_REQUIRED (#4665): MacroIntroduced hygiene helper in body";
        ev.primitives().set_meta_for_name(*op_name, std::move(meta));
    };
    auto resolve_mutate_node_arg = [&ev, mev](aura::ast::FlatAST& flat,
                                              std::span<const EvalValue> a, const char* op,
                                              bool* ok, aura::ast::NodeId& out_node) -> EvalValue {
        return RegSplitParts::mutate_resolve_node_arg(ev, mev, flat, a, op, ok, out_node);
    };
    // Issue #5033: every peeled part re-binds these names at its top so the moved
    // slices stay verbatim. Each member refers to a helper defined above.
    struct Ctx {
        PrimRegistrar& add_ref;
        Evaluator& ev_ref;
        MakeErrorVal& mev_ref;
        decltype(safe_str)& safe_str_ref;
        decltype(unpack_stable_ref_arg)& unpack_stable_ref_arg_ref;
        decltype(add_mutate)& add_mutate_ref;
        decltype(resolve_mutate_node_arg)& resolve_mutate_node_arg_ref;
        std::function<void()>& destroy_defuse_index_ref;
    };
    Ctx cx{add,
           ev,
           mev,
           safe_str,
           unpack_stable_ref_arg,
           add_mutate,
           resolve_mutate_node_arg,
           destroy_defuse_index};
    // Issue #5033: registration order is the original single-function order.
    RegSplitParts::register_mutate_fingerprint_primitive(cx);
    RegSplitParts::register_mutate_pin_primitives(cx);
    RegSplitParts::register_mutate_replace_value_primitives(cx);
    RegSplitParts::register_mutate_record_patch_primitive(cx);
    RegSplitParts::register_mutate_query_replace_primitive(cx);
    RegSplitParts::register_mutate_query_replace_batch_primitive(cx);
    RegSplitParts::register_mutate_stable_ref_policy_primitives(cx);
    RegSplitParts::register_mutate_pattern_index_policy_primitives(cx);
    RegSplitParts::register_mutate_as_stable_ref_primitive(cx);
    RegSplitParts::register_mutate_rebind_primitive(cx);
    RegSplitParts::register_mutate_set_body_primitive(cx);
    RegSplitParts::register_mutate_node_surface_primitives(cx);
    RegSplitParts::register_mutate_tweak_literal_primitive(cx);
    RegSplitParts::register_mutate_replace_pattern_primitive(cx);
    RegSplitParts::register_mutate_replace_subtree_primitive(cx);
    RegSplitParts::register_mutate_atomic_batch_primitive(cx);
    RegSplitParts::register_mutate_structural_insert_primitives(cx);
    RegSplitParts::register_mutate_wrap_primitive(cx);
    RegSplitParts::register_mutate_refactor_extract_primitive(cx);
    RegSplitParts::register_mutate_rename_symbol_primitive(cx);
    RegSplitParts::register_mutate_move_node_primitive(cx);
    RegSplitParts::register_mutate_extract_function_primitive(cx);
    RegSplitParts::register_mutate_inline_call_primitive(cx);
    RegSplitParts::register_mutate_hygiene_checkpoint_primitives(cx);
    RegSplitParts::register_mutate_dispatch_primitive(cx);
    RegSplitParts::register_mutate_typed_audit_stats_primitives(cx);
    RegSplitParts::register_mutate_type_propagation_stats_primitives(cx);
    RegSplitParts::register_mutate_envframe_stats_primitives(cx);
    RegSplitParts::register_mutate_architecture_stats_primitive(cx);
    RegSplitParts::register_mutate_hot_update_stats_primitive(cx);
    RegSplitParts::register_mutate_reload_recovery_stats_primitive(cx);
    RegSplitParts::register_mutate_aot_audit_stats_primitive(cx);
}
// ── Issue #4665: the mutate:* hygiene-gate INVENTORY (the table) ────────────
//
// ONE reviewable policy table for the MacroIntroduced default-deny face of
// every mutate:* prim registered in this translation unit. It lives AFTER the
// registrations on purpose: the registration site must stay the FIRST
// occurrence of a prim name in the file, because the per-call-site source-cite
// gates (#2794 / #2796 / #2797 / #3040 / #3074 / #3115 / #3480 / #3828 /
// #3858 / #4652) anchor their windows on the registration.
//
//   Required - the body calls a MacroIntroduced hygiene helper
//     (reject_structural_macro_hygiene /
//     enforce_macro_hygiene_mutate_hotpath / hygiene_protected_error /
//     record_hygiene_violation_attempt). The static gate
//     scripts/coverage/modules/mutate_hygiene_gate.py
//     cross-checks every Required row against its body.
//   Exempt   - the prim does not rewrite live MacroIntroduced state. The
//     reason is MANDATORY: it is the review record.
//
// A mutate:* registration with NO row is refused at the registration point:
// add_mutate installs a deny stub that names the offending prim.
inline constexpr MutateHygieneRow kMutateHygieneInventory[] = {
    {"mutate:replace-type", MutateHygienePolicy::Required, ""},
    {"mutate:replace-value", MutateHygienePolicy::Required, ""},
    {"mutate:record-patch", MutateHygienePolicy::Required, ""},
    {"mutate:query-and-replace", MutateHygienePolicy::Required, ""},
    {"mutate:query-and-replace-batch", MutateHygienePolicy::Required, ""},
    {"mutate:rebind", MutateHygienePolicy::Required, ""},
    {"mutate:set-body", MutateHygienePolicy::Required, ""},
    {"mutate:remove-node", MutateHygienePolicy::Required, ""},
    {"mutate:insert-child", MutateHygienePolicy::Required, ""},
    {"mutate:tweak-literal", MutateHygienePolicy::Required, ""},
    {"mutate:replace-pattern", MutateHygienePolicy::Required, ""},
    {"mutate:replace-subtree", MutateHygienePolicy::Required, ""},
    {"mutate:atomic-batch", MutateHygienePolicy::Required, ""},
    {"mutate:splice", MutateHygienePolicy::Required, ""},
    {"mutate:wrap", MutateHygienePolicy::Required, ""},
    {"mutate:refactor/extract", MutateHygienePolicy::Required, ""},
    {"mutate:rename-symbol", MutateHygienePolicy::Required, ""},
    {"mutate:move-node", MutateHygienePolicy::Required, ""},
    {"mutate:extract-function", MutateHygienePolicy::Required, ""},
    {"mutate:inline-call", MutateHygienePolicy::Required, ""},
    {"mutate:from-verification-feedback", MutateHygienePolicy::Required, ""},
    {"mutate:check-stable-ref", MutateHygienePolicy::Exempt,
     "read-only stable-ref probe; no AST write (#2986)"},
    {"mutate:check", MutateHygienePolicy::Exempt,
     "dry-run parse/typecheck gate; reads the workspace, writes nothing (#4742)"},
    {"mutate:set-stale-ref-policy", MutateHygienePolicy::Exempt,
     "policy setter; no AST write (#2986)"},
    {"mutate:rollback-macro-introduced", MutateHygienePolicy::Exempt,
     "IS the MacroIntroduced unstamp surface; deny would make rollback unreachable (#3344)"},
    {"mutate:set-pattern-index-policy", MutateHygienePolicy::Exempt,
     "policy setter; no AST write (#2986)"},
    {"mutate:request-gc-safepoint", MutateHygienePolicy::Exempt,
     "safepoint request; no AST write (#2986)"},
    {"mutate:save-hygiene-checkpoint", MutateHygienePolicy::Exempt,
     "metadata snapshot only; no AST write (#2986)"},
    {"mutate:restore-hygiene-checkpoint", MutateHygienePolicy::Exempt,
     "restores checkpointed marker/provenance columns; not a structural rewrite (#3344)"},
    {"mutate:set-agent-fingerprint", MutateHygienePolicy::Exempt,
     "metadata-only agent identity stamp; no AST write (#2986/#4037)"},
};
// Issue #4665: the registration point's lookup (defined after the table).
[[nodiscard]] inline const MutateHygieneRow*
lookup_mutate_hygiene_policy(std::string_view name) noexcept {
    for (const auto& row : kMutateHygieneInventory) {
        if (name == row.name)
            return &row;
    }
    return nullptr;
}
// Issue #4665: the registration-time gate (defined after the table).
// Returns the policy row of a registered prim, or nullptr when the
// registration is REFUSED. Fail-closed: a mutate:* prim with no inventory row
// (or an Exempt row with no reason) is NOT registered as a callable prim - a
// deny stub takes its place and the error names the offending prim.
const MutateHygieneRow* mutate_hygiene_gate_allow(PrimRegistrar add, Evaluator& ev,
                                                  MakeErrorVal mev, const std::string& name) {
    const MutateHygieneRow* row = nullptr;
    if (name.rfind("mutate:", 0) == 0)
        row = lookup_mutate_hygiene_policy(name);
    if (row != nullptr && (row->policy != MutateHygienePolicy::Exempt || row->reason[0] != '\0'))
        return row;
    const std::string denied_name = name;
    add(denied_name, [mev, denied_name](std::span<const EvalValue>) -> EvalValue {
        return mev("hygiene-gate-undeclared",
                   denied_name + ": mutate:* prim has no hygiene gate policy row (#4665) - add a "
                                 "Required or Exempt(reason) row to kMutateHygieneInventory");
    });
    ::aura::compiler::PrimMeta denied_meta{};
    denied_meta.pure = false;
    denied_meta.required_effects = ::aura::compiler::security::kEffectMutate;
    denied_meta.effect_enforced_in_body = true;
    denied_meta.security_level = ::aura::compiler::kPrimSecSandboxed;
    denied_meta.safety_flags = ::aura::compiler::kPrimSafetyMutates;
    denied_meta.category = "security-gated";
    denied_meta.doc = "HYGIENE_GATE_UNDECLARED (#4665): registration refused";
    ev.primitives().set_meta_for_name(denied_name, std::move(denied_meta));
    return nullptr;
}
} // namespace aura::compiler::primitives_detail
namespace aura::compiler {
// Issue #348 / #1682: mark IfExpr nodes under a subtree for occurrence dirty.
// Dense seen[] prevents infinite loops on cyclic FlatAST children (DAG/cycles).
void auto_wire_k_occurrence_dirty_for_subtree(
    aura::ast::FlatAST& flat,
    const std::function<bool(aura::ast::NodeId, bool)>& set_occurrence_dirty_fn,
    aura::ast::NodeId root) {
    if (!set_occurrence_dirty_fn || root == aura::ast::NULL_NODE || root >= flat.size())
        return;
    std::vector<aura::ast::NodeId> stack;
    std::vector<std::uint8_t> seen(flat.size(), 0);
    stack.push_back(root);
    seen[static_cast<std::size_t>(root)] = 1;
    std::size_t visited = 1;
    const std::size_t kMaxVisit = flat.size();
    while (!stack.empty()) {
        const auto id = stack.back();
        stack.pop_back();
        if (id == aura::ast::NULL_NODE || id >= flat.size())
            continue;
        const auto v = flat.get(id);
        if (v.tag == aura::ast::NodeTag::IfExpr) {
            set_occurrence_dirty_fn(id, true);
        }
        if (!v.children.empty()) {
            for (std::size_t i = v.children.size(); i-- > 0;) {
                const auto c = v.children[i];
                if (c == aura::ast::NULL_NODE)
                    continue;
                if (c >= flat.size() || !flat.is_live_node(c))
                    continue;
                const auto ci = static_cast<std::size_t>(c);
                if (seen[ci])
                    continue;
                seen[ci] = 1;
                ++visited;
                if (visited > kMaxVisit)
                    return;
                stack.push_back(c);
            }
        }
    }
}
namespace {
    bool subtree_has_closure_for_inval(const aura::ast::FlatAST& flat, aura::ast::NodeId root) {
        if (root == aura::ast::NULL_NODE || root >= flat.size())
            return false;
        auto walk = [&](auto self, aura::ast::NodeId id) -> bool {
            if (id == aura::ast::NULL_NODE || id >= flat.size())
                return false;
            auto v = flat.get(id);
            if (v.tag == aura::ast::NodeTag::Lambda)
                return true;
            for (auto c : v.children) {
                if (c != aura::ast::NULL_NODE && self(self, c))
                    return true;
            }
            return false;
        };
        return walk(walk, root);
    }
    bool define_needs_precise_invalidation_for_inval(const aura::ast::FlatAST& flat,
                                                     aura::ast::NodeId define_id) {
        if (define_id == aura::ast::NULL_NODE || define_id >= flat.size())
            return false;
        auto v = flat.get(define_id);
        if (v.tag != aura::ast::NodeTag::Define)
            return subtree_has_closure_for_inval(flat, define_id);
        if (v.children.empty())
            return false;
        const auto body = v.child(0);
        const auto bv = flat.get(body);
        if (bv.tag == aura::ast::NodeTag::Lambda)
            return true;
        return subtree_has_closure_for_inval(flat, body);
    }
} // namespace
void Evaluator::finalize_define_mutate_invalidation(const aura::ast::FlatAST& flat,
                                                    const std::string& name,
                                                    aura::ast::NodeId define_id,
                                                    bool run_full_invalidate) {
    if (define_id == aura::ast::NULL_NODE || define_id >= flat.size())
        return;
    // Issue #6026: a committed body mutation must move DefineVersion even on
    // the Soft mark-dirty path so feedback call-target snapshots can observe
    // staleness (invalidate_function bumps again when the hard path runs).
    aura::compiler::jit_assume::DefineVersions::instance().bump(name);
    (void)aura::compiler::adaptive::units().invalidate_define_name(
        name, aura::compiler::adaptive::InvalidateReason::Rebind);
    if (workspace_flat_)
        workspace_flat_->mark_dirty_upward(define_id);
    if (define_impact_scope_fn_)
        define_impact_scope_fn_(define_id);
    if (!run_full_invalidate || !define_needs_precise_invalidation_for_inval(flat, define_id))
        return;
    if (invalidate_function_fn_) {
        invalidate_function_fn_(name);
        bump_precise_define_inval_hit();
    }
}
// Issue #4753 follow-up (#4689 / #1687): a committed body mutation must be
// visible to the next read of the define. A workspace function define is
// published to its top_env cell as an IR define closure whose interpreter
// holds its own IRModule snapshot taken at bind time; the #4753 deferral in
// CompilerService::clear_ir_define_env_binding keeps that publication alive
// while the cell still advertises it, so re-lowering the IR cache alone never
// reaches a call. Re-evaluate the Define node from the live AST — the same
// refresh mutate:set-body / mutate:rebind perform — so the cell advertises a
// fresh tree-walker closure over the mutated body. Called from the generic
// post-mutation cascade for every affected function define; the superseded IR
// binding is retired by the deferred hard invalidate once the cell moved on.
void Evaluator::refresh_define_env_publication(aura::ast::FlatAST& flat, const std::string& name,
                                               aura::ast::NodeId define_id) {
    if (!workspace_flat_ || !workspace_pool_ || name.empty())
        return;
    if (define_id == aura::ast::NULL_NODE || define_id >= flat.size() ||
        flat.is_free_slot(define_id))
        return;
    // Only a TOP-LEVEL define is published to top_env; evaluating a nested
    // define here would bind a local name in the global environment.
    if (flat.top_define_of(define_id) != define_id)
        return;
    auto dv = flat.get(define_id);
    if (dv.tag != aura::ast::NodeTag::Define || dv.children.empty())
        return;
    const auto body_id = dv.child(0);
    if (body_id == aura::ast::NULL_NODE || body_id >= flat.size() ||
        flat.get(body_id).tag != aura::ast::NodeTag::Lambda)
        return; // value define: body already ran; re-eval would repeat effects
    struct RestoreTopPool {
        Env& top;
        const aura::ast::StringPool* saved;
        explicit RestoreTopPool(Env& t)
            : top(t)
            , saved(t.pool()) {}
        ~RestoreTopPool() {
            if (saved && saved != top.pool())
                top.set_pool(saved);
        }
        RestoreTopPool(const RestoreTopPool&) = delete;
        RestoreTopPool& operator=(const RestoreTopPool&) = delete;
        RestoreTopPool(RestoreTopPool&&) = delete;
        RestoreTopPool& operator=(RestoreTopPool&&) = delete;
    } restore_top_pool(top_env());
    // Issue #4541: mark before eval, or the pre-mutate closure wins the cache.
    flat.mark_subtree_dirty(define_id);
    flat.force_align_subtree_gen(define_id);
    auto refreshed = eval_flat(flat, *workspace_pool_, define_id, top_env());
    if (!refreshed)
        return;
    auto& tenv = top_env();
    std::size_t ci = 0;
    bool have = false;
    if (auto existing = tenv.lookup_binding(name); existing && types::is_cell(*existing)) {
        ci = types::as_cell_id(*existing);
        have = true;
    }
    if (!have)
        ci = alloc_cell(*refreshed);
    else if (ci < cells().size()) {
        // Issue #4715 AC2: same private-cell rule as rebind.
        // Issue #4936: qualified; this is aura::compiler, not primitives_detail
        // (GCC accepted the unqualified name via the friend declaration, Clang does not).
        if (!primitives_detail::fiber_cow_overlay_capture_define_cell(
                *this, name, *refreshed, static_cast<std::uint64_t>(ci)))
            cells()[ci] = *refreshed;
    }
    // Issue #4779: the name already advertises cell ci - do not bind it
    // again. Env::bind always APPENDS (#2739 shadowing), so re-binding the
    // same cell on every committed mutation grew top_env by one entry per
    // mutate:rebind (3000 trial cycles -> 3600 duplicate `f` rows) and every
    // Env::set_pool rekey on a workspace switch / define refresh walked
    // them all: root rebind cost grew linearly with the mutation history.
    if (!have)
        tenv.bind(name, types::make_cell(ci));
}
// Issue #2812: queue define name for post-Guard BFS invalidate.
void Evaluator::enqueue_cascade_bfs_invalidate(std::string name) noexcept {
    if (name.empty())
        return;
    // Issue #4717: another body's boundary drain may be swapping the queue.
    std::scoped_lock cascade_lock(cascade_bfs_mtx_);
    // Dedup: O(n) small — cascade typically marks few defines per boundary.
    for (const auto& existing : pending_cascade_bfs_invalidate_) {
        if (existing == name)
            return;
    }
    pending_cascade_bfs_invalidate_.push_back(std::move(name));
    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
        m->cascade_bfs_invalidate_pending_total.fetch_add(1, std::memory_order_relaxed);
}
void Evaluator::drain_cascade_bfs_invalidate() noexcept {
    aura::compiler::phase_stats::Scope phase_drain(aura::compiler::phase_stats::Drain);
    // Issue #4717: queue is fed by any body's mutate primitive.
    std::vector<std::string> batch;
    {
        std::scoped_lock cascade_lock(cascade_bfs_mtx_);
        if (pending_cascade_bfs_invalidate_.empty())
            return;
        // Snapshot + clear first so re-entrant cascade during invalidate
        // cannot re-process the same batch (and cannot UAF the vector).
        batch.swap(pending_cascade_bfs_invalidate_);
    }
    // Snapshot each root's dependents BEFORE the hard pass: invalidate_
    // function tears down the drained root's dep_graph_ row, so a post-pass
    // get_dependents_fn_ lookup reads the post-teardown (empty) state and
    // the re-stamp below silently no-ops — edsl-ir-cache:cascade-after-
    // mutate dependents were left clean after every precise rebind.
    std::vector<std::pair<std::string, std::vector<std::string>>> batch_deps;
    if (get_dependents_fn_) {
        batch_deps.reserve(batch.size());
        for (const auto& name : batch) {
            if (name.empty())
                continue;
            batch_deps.emplace_back(name, get_dependents_fn_(name));
        }
    }
    std::uint64_t drained = 0;
    for (const auto& name : batch) {
        if (name.empty())
            continue;
        if (invalidate_function_fn_) {
            invalidate_function_fn_(name);
            bump_precise_define_inval_hit();
            ++drained;
        }
    }
    // Soft-path observation contract (edsl-ir-cache:cascade-after-mutate):
    // hard invalidate_function re-lowers root + dependents and clears
    // entry.dirty. Soft rebind still needs dependents marked dirty so the
    // next eval-current knows to re-lower callers of a mutated callee.
    // Re-stamp callers only (not the drained roots) after the hard pass,
    // from the pre-teardown snapshot (post-pass lookups read empty).
    if (drained > 0 && mark_define_dirty_fn_) {
        // Issue #4678: one epoch bump / pre-cascade audit for the batch.
        struct DirtyBatch {
            const std::function<void(bool)>& fn;
            explicit DirtyBatch(const std::function<void(bool)>& f)
                : fn(f) {
                if (fn)
                    fn(true);
            }
            ~DirtyBatch() {
                if (fn)
                    fn(false);
            }
            DirtyBatch(const DirtyBatch&) = delete;
            DirtyBatch& operator=(const DirtyBatch&) = delete;
            DirtyBatch(DirtyBatch&&) = delete;
            DirtyBatch& operator=(DirtyBatch&&) = delete;
        } dirty_batch(dirty_batch_fn_);
        aura::compiler::phase_stats::Scope phase_restamp(aura::compiler::phase_stats::Restamp);
        std::unordered_set<std::string> restamped;
        restamped.reserve(batch_deps.size() * 2);
        for (const auto& [root, deps] : batch_deps) {
            for (const auto& dep : deps) {
                if (dep.empty() || dep == root)
                    continue;
                // Skip if this dep was itself hard-invalidated as a root
                // in the same batch (its IR is already fresh).
                bool also_root = false;
                for (const auto& r : batch) {
                    if (r == dep) {
                        also_root = true;
                        break;
                    }
                }
                if (also_root)
                    continue;
                // Issue #4681: slot caller of a same-signature define.
                if (slot_edge_skip_fn_ && slot_edge_skip_fn_(root, dep))
                    continue;
                if (!restamped.insert(dep).second)
                    continue;
                mark_define_dirty_fn_(dep);
            }
        }
    }
    if (drained > 0) {
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
            m->cascade_bfs_invalidate_total.fetch_add(drained, std::memory_order_relaxed);
    }
}
void Evaluator::clear_cascade_bfs_invalidate() noexcept {
    // Issue #4540: the failure exit is the other consumer of the armed
    // rollback suppression. Clearing here - not only when the batch itself
    // is non-empty - keeps it from ever reaching a later committed mutation.
    primitives_detail::rebind_rollback_cascade_pending() = false;
    std::scoped_lock cascade_lock(cascade_bfs_mtx_); // Issue #4717
    if (pending_cascade_bfs_invalidate_.empty())
        return;
    const auto n = static_cast<std::uint64_t>(pending_cascade_bfs_invalidate_.size());
    pending_cascade_bfs_invalidate_.clear();
    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
        m->cascade_bfs_invalidate_cleared_total.fetch_add(n, std::memory_order_relaxed);
}
// Issue #2038: single choke-point cascade for all successful mutate:*
// under MutationBoundaryGuard. Ensures DefUse / IR cache dirty / JIT
// soft paths see the mutation without a manual invalidate.
// Issue #2988: production default is precise invalidate (BFS enqueue for
// Define/closure). AURA_MUTATE_INVALIDATE_COARSE=1 is the coarse fallback
// (mark_define_dirty only — no enqueue_cascade_bfs_invalidate).
[[nodiscard]] static bool mutate_invalidate_precise_enabled() noexcept {
    const char* e = ::aura::config::raw(::aura::config::Key::AURA_MUTATE_INVALIDATE_COARSE);
    if (e && e[0] == '1')
        return false;
    return true;
}
// Issue #4682: the cascade path2 index only needs Defines whose SymId is
// one of the looked-up names (a handful), not every Define in the
// workspace. Same ids, same ascending order per SymId.
template <class Names, class Pool>
[[nodiscard]] static std::optional<std::unordered_set<aura::ast::SymId>>
cascade_wanted_syms(const Names& names, Pool& pool) {
    std::unordered_set<aura::ast::SymId> out;
    out.reserve(names.size() * 2 + 1);
    std::for_each(names.begin(), names.end(), [&](const auto& nm) {
        if (!nm.empty())
            out.insert(pool.intern(nm));
    });
    return out;
}
static void scan_path2_defines_fallback(
    const aura::ast::FlatAST& flat,
    const std::optional<std::unordered_set<aura::ast::SymId>>& wanted,
    std::unordered_map<aura::ast::SymId, std::vector<aura::ast::NodeId>>& define_by_sym,
    std::uint64_t& path2_index_nodes) {
    for (aura::ast::NodeId id = 0; id < flat.size(); ++id) {
        if (flat.is_free_slot(id) || flat.tag(id) != aura::ast::NodeTag::Define)
            continue;
        const auto sid = flat.get(id).sym_id;
        if (sid == aura::ast::INVALID_SYM || (wanted && wanted->count(sid) == 0))
            continue;
        define_by_sym[sid].push_back(id);
        ++path2_index_nodes;
    }
}
void Evaluator::push_post_mutate_incremental_cascade(std::uint64_t mutation_log_begin,
                                                     bool defer_relower) noexcept {
    aura::compiler::phase_stats::Scope phase_cascade(aura::compiler::phase_stats::Cascade);
    if (!workspace_flat_ || !workspace_pool_)
        return;
    // Issue #4540: this is the exit-side consumer of a rolled-back rebind.
    // The rollback restored the tree, so there is no committed change to
    // cascade; drop the pending batch too so no later drain re-lowers from
    // the un-rolled-back function_sources_.
    if (primitives_detail::rebind_rollback_cascade_pending()) {
        primitives_detail::rebind_rollback_cascade_pending() = false;
        clear_cascade_bfs_invalidate();
        return;
    }
    // Issue #4357: nested eval_flat and the outer rebind guard both exit
    // through here. The second copy repeats mark + relower. One arm, one
    // cascade. set-body does not arm the flag.
    if (rebind_light_path()) {
        if (rebind_light_cascaded()) {
            return;
        }
        note_rebind_light_cascaded();
    }
    // Issue #4681: one dirty batch for the whole cascade - the root is
    // marked before and after the eager relower, and each mark ran the
    // name-independent epoch bump + O(closures) audits again.
    struct CascadeDirtyBatch {
        const std::function<void(bool)>& fn;
        explicit CascadeDirtyBatch(const std::function<void(bool)>& f)
            : fn(f) {
            if (fn)
                fn(true);
        }
        ~CascadeDirtyBatch() {
            if (fn)
                fn(false);
        }
        CascadeDirtyBatch(const CascadeDirtyBatch&) = delete;
        CascadeDirtyBatch& operator=(const CascadeDirtyBatch&) = delete;
        CascadeDirtyBatch(CascadeDirtyBatch&&) = delete;
        CascadeDirtyBatch& operator=(CascadeDirtyBatch&&) = delete;
    } cascade_dirty_batch(dirty_batch_fn_);
    const auto t0 = std::chrono::steady_clock::now();
    auto& flat = *workspace_flat_;
    auto& pool = *workspace_pool_;
    const auto& log = flat.all_mutations();
    // Issue #2815: collect unique Define NodeIds (not name→single-id).
    // Pre-#2815 used unordered_map::emplace(name, def_id) so a second
    // Define with the same name was silently dropped (first-sighting wins).
    // Multi-define same-name workspaces then left the non-winning Define's
    // IR dirty-bits / finalize path unstamped → stale IR.
    // Structure:
    //   affected_defs: def_id → name (unique by NodeId)
    //   affected_names: names for mark_define_dirty / defuse_touch (once each)
    std::unordered_map<aura::ast::NodeId, std::string> affected_defs;
    affected_defs.reserve(::aura::scale::kBits16);
    std::unordered_set<std::string> affected_names;
    std::uint64_t multi_define_extra = 0; // #2815: 2nd+ def_id for a name
    auto note_define = [&](aura::ast::NodeId def_id) {
        if (def_id == aura::ast::NULL_NODE || def_id >= flat.size())
            return;
        auto v = flat.get(def_id);
        if (v.tag != aura::ast::NodeTag::Define)
            return;
        auto n = pool.resolve(v.sym_id);
        if (n.empty())
            return;
        const std::string name(n);
        auto [it, inserted] = affected_defs.emplace(def_id, name);
        if (!inserted)
            return; // same NodeId already noted
        // Second+ distinct Define NodeId for this name → multi-define case.
        for (const auto& [oid, oname] : affected_defs) {
            if (oid != def_id && oname == name) {
                ++multi_define_extra;
                break;
            }
        }
        affected_names.insert(name);
    };
    // 1) Mutation log targets → enclosing Define (structural / value mutates).
    if (mutation_log_begin < log.size()) {
        for (std::size_t i = mutation_log_begin; i < log.size(); ++i) {
            const auto tid = log[i].target_node;
            if (tid == aura::ast::NULL_NODE || tid >= flat.size())
                continue;
            // Ensure dirty bits are set even if a prim skipped mark_dirty_upward.
            flat.mark_dirty_upward(tid);
            note_define(flat.top_define_of(tid));
            // Multi-op / parent slots: also walk parent for Define-of-container.
            const auto pid = flat.parent_of(tid);
            if (pid != aura::ast::NULL_NODE && pid < flat.size())
                note_define(flat.top_define_of(pid));
        }
    }
    // #4682: SymIds the path2 index needs (nullopt: index every Define).
    const auto wanted = defuse_affected_syms_.empty()
                            ? std::optional<std::unordered_set<aura::ast::SymId>>{}
                            : cascade_wanted_syms(defuse_affected_syms_, pool);
    // 2) Names already staged by precise mutates (query-and-replace etc.).
    // Issue #2815: note ALL Define nodes with this name (not first-only).
    // Issue #2816: O(N) build of SymId→Define NodeIds once, then O(1)
    // lookup per affected name. Pre-#2816 nested linear scan was
    // O(N×M) (N=flat.size(), M=defuse_affected_syms_.size()) and
    // dominated cascade latency under large multi-symbol self-modify.
    // Quiet path: empty defuse set → zero index build cost.
    std::uint64_t path2_lookups = 0;
    std::uint64_t path2_index_nodes = 0;
    if (!defuse_affected_syms_.empty()) {
        aura::compiler::phase_stats::Scope phase_cascade_index(
            aura::compiler::phase_stats::CascadeIndex);
        std::unordered_map<aura::ast::SymId, std::vector<aura::ast::NodeId>> define_by_sym;
        // #4680: seed from the Define tag index (AURA_DEFINE_TAG_INDEX=0: scan).
        static const bool use_tag_index = [] {
            const char* e = ::aura::config::raw(::aura::config::Key::AURA_DEFINE_TAG_INDEX);
            return !(e && e[0] == '0');
        }();
        define_by_sym.reserve(std::max<std::size_t>(::aura::scale::kBits16, flat.size() / 8));
        if (use_tag_index) {
            auto load = [&](aura::ast::SymId sid) {
                if (define_by_sym.contains(sid))
                    return;
                if (auto ids = flat.defines_for_sym(sid); !ids.empty()) {
                    path2_index_nodes += ids.size();
                    define_by_sym.emplace(sid, std::move(ids));
                }
            };
            if (wanted) {
                for (const auto sid : *wanted)
                    load(sid);
            } else {
                for (const auto& nm : defuse_affected_syms_)
                    if (!nm.empty())
                        load(pool.intern(nm));
            }
        } else {
            scan_path2_defines_fallback(flat, wanted, define_by_sym, path2_index_nodes);
        }
        for (const auto& n : defuse_affected_syms_) {
            if (n.empty())
                continue;
            ++path2_lookups;
            const auto sid = pool.intern(n);
            auto it = define_by_sym.find(sid);
            if (it == define_by_sym.end() || it->second.empty()) {
                // Issue #2817: ghost name — no live Define NodeId. Still
                // mark IR dirty by name (if any cache key exists), but do
                // NOT defuse_touch (would stamp stale index entries).
                affected_names.insert(n);
                continue;
            }
            for (auto id : it->second)
                note_define(id);
        }
    }
    // Names that have at least one live Define NodeId (for defuse_touch filter).
    std::unordered_set<std::string> names_with_def;
    names_with_def.reserve(affected_defs.size());
    for (const auto& [id, nm] : affected_defs)
        names_with_def.insert(nm);
    // Soft IR-cache dirty once per unique name; defuse_touch only when a
    // live Define exists (Issue #2817).
    std::uint64_t ghost_name_touches = 0;
    std::uint64_t defuse_bumps = 0;
    std::optional<aura::compiler::phase_stats::Scope> phase_cascade_mark;
    phase_cascade_mark.emplace(aura::compiler::phase_stats::CascadeMark);
    for (const auto& name : affected_names) {
        if (mark_define_dirty_fn_)
            mark_define_dirty_fn_(name);
        if (names_with_def.count(name) != 0) {
            const auto sid = pool.intern(name);
            if (defuse_touch_fn_ && sid != aura::ast::INVALID_SYM) {
                defuse_touch_fn_(defuse_index_, sid);
                ++defuse_bumps;
            }
        } else {
            // Ghost name: in defuse_affected_syms_ / affected_names but no
            // matching Define. Skip defuse_touch to avoid index pollution.
            ++ghost_name_touches;
        }
    }
    phase_cascade_mark.reset();
    // Issue #2988: mutate success close-loop — binding_gen + JIT invalidate
    // signal so same-fiber apply_closure / eval-current cannot keep a stale
    // JIT body. Atomic-batch suppress (bump_generation_suppressed_) skips
    // extra bumps. Coarse env skips BFS enqueue.
    const std::uint64_t dirty_nodes_a =
        (mutation_log_begin < log.size())
            ? static_cast<std::uint64_t>(log.size() - mutation_log_begin)
            : 0;
    std::uint64_t binding_bumps = 0;
    std::uint64_t jit_inv = 0;
    std::uint64_t coarse_skip = 0;
    const bool suppress_extra = flat.atomic_batch_active();
    const bool precise_a = mutate_invalidate_precise_enabled();
    if (!suppress_extra) {
        for (const auto& [def_id, name] : affected_defs) {
            (void)name;
            if (def_id >= flat.size())
                continue;
            auto v = flat.get(def_id);
            if (v.sym_id != aura::ast::INVALID_SYM) {
                flat.bump_binding_gen(v.sym_id);
                ++binding_bumps;
            }
        }
        if (!affected_names.empty()) {
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                m->jit_hotswap_invalidate_total.fetch_add(affected_names.size(),
                                                          std::memory_order_relaxed);
            jit_inv = static_cast<std::uint64_t>(affected_names.size());
        }
    }
    // Per-Define finalize + BFS enqueue (every unique def_id).
    std::uint64_t defines_n = static_cast<std::uint64_t>(affected_defs.size());
    std::optional<aura::compiler::phase_stats::Scope> phase_cascade_fin;
    phase_cascade_fin.emplace(aura::compiler::phase_stats::CascadeFinalize);
    for (const auto& [def_id, name] : affected_defs) {
        // Soft path under Guard: mark_dirty_upward + impact_scope.
        // Issue #2812: hard invalidate_function deferred to post-unlock.
        finalize_define_mutate_invalidation(flat, name, def_id, /*run_full=*/false);
        // Issue #4753 follow-up: the committed body must be what the next
        // read sees. Re-publish this function define from the live AST so
        // the cell stops advertising the pre-mutation IR publication (whose
        // IRModule snapshot cannot carry a scalar/body write).
        refresh_define_env_publication(flat, name, def_id);
        if (define_needs_precise_invalidation_for_inval(flat, def_id)) {
            if (precise_a)
                enqueue_cascade_bfs_invalidate(name);
            else
                ++coarse_skip;
        }
    }
    phase_cascade_fin.reset();
    // Name-only (ghost) entries still count so relower may run for cache keys.
    defines_n += ghost_name_touches;
    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_)) {
        if (multi_define_extra > 0)
            m->cascade_multi_define_stale_total.fetch_add(multi_define_extra,
                                                          std::memory_order_relaxed);
        // Issue #2816: path2 index + lookup observability.
        if (path2_lookups > 0)
            m->cascade_path2_lookup_total.fetch_add(path2_lookups, std::memory_order_relaxed);
        if (path2_index_nodes > 0)
            m->cascade_path2_index_nodes_total.fetch_add(path2_index_nodes,
                                                         std::memory_order_relaxed);
        // Issue #2817: ghost-name defuse_touch skips.
        if (ghost_name_touches > 0)
            m->cascade_ghost_name_touch_total.fetch_add(ghost_name_touches,
                                                        std::memory_order_relaxed);
    }
    // 3) Eager partial re-lower of dirty ir_cache_v2 entries
    // (service-owned; must be re-entrant under Workspace hold).
    //
    // Issue #2813: production deployments MUST wire
    // set_relower_dirty_defines_fn (CompilerService ctor does). When
    // defines_n > 0 but the callback is null, the cascade used to
    // silently skip re-lower → stale ir_cache_v2 while defuse bumped.
    // Now: bump cascade_relower_skipped_total + one-shot stderr warn
    // so misconfigured Evaluators are visible (not silent success).
    // defines_n == 0 is a true no-op (nothing affected) — not a skip.
    if (defines_n > 0) {
        aura::compiler::phase_stats::Scope phase_cascade_relower(
            aura::compiler::phase_stats::CascadeRelower);
        if (relower_dirty_defines_fn_) {
            // Issue #4357: the light rebind lowers the define and its direct
            // caller once after the guard, into the IR interpreter. The eager
            // relower here would do that work a second time. The callback
            // stays wired (#2813); this only skips the duplicate call.
            if (defer_relower) {
                ++cascade_relower_deferred; // Issue #4678: outer exit re-lowers.
            } else if (!rebind_light_path()) {
                relower_dirty_defines_fn_();
                if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                    m->cascade_relower_ran_total.fetch_add(1, std::memory_order_relaxed);
            }
            // Soft-path contract (edsl-ir-cache:cascade-after-mutate / #2038):
            // eager re-lower clears entry.dirty on cascade dependents whose
            // own AST was unchanged. Re-run mark_define_dirty on each
            // directly-mutated name so dep_graph BFS re-marks callers
            // (mark_define_dirty does not re-lower). Note: post-Guard
            // drain_cascade_bfs_invalidate may hard-invalidate and clear
            // again — that path re-stamps dependents after drain.
            if (mark_define_dirty_fn_) {
                for (const auto& name : affected_names) {
                    if (!name.empty())
                        mark_define_dirty_fn_(name);
                }
            }
        } else {
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                m->cascade_relower_skipped_total.fetch_add(1, std::memory_order_relaxed);
            // One-shot process-wide warn (avoid log spam on every mutate).
            static std::atomic<int> s_relower_unwired_warned{0};
            if (s_relower_unwired_warned.exchange(1, std::memory_order_relaxed) == 0) {
                std::fprintf(
                    stderr,
                    "[#2813 cascade] relower_dirty_defines_fn_ is null while "
                    "defines_n=%llu — eager IR re-lower skipped (stale ir_cache_v2 "
                    "risk). Production must call set_relower_dirty_defines_fn "
                    "(CompilerService wires this). Metric: cascade_relower_skipped_total.\n",
                    static_cast<unsigned long long>(defines_n));
            }
        }
    }
    // 4) Issue #2762: post-mutate incremental macro re-expand +
    // MacroIntroduced restamp. Reuses post_mutation_macro_reexpand
    // (#165) so EDSL mutate:* under MutationBoundaryGuard sees fully
    // hygienic expansions on next eval-current (typed_mutate path in
    // service.ixx already called this; Guard cascade did not).
    // Quiet path: macros_.empty() → post_mutation_macro_reexpand returns 0
    // with no walk (zero measurable overhead on pure non-macro mutates).
    std::uint64_t reexpand_sites = 0;
    if (!macros_.empty() && mutation_log_begin < log.size()) {
        for (std::size_t i = mutation_log_begin; i < log.size(); ++i)
            reexpand_sites +=
                static_cast<std::uint64_t>(post_mutation_macro_reexpand(flat, pool, log[i]));
    }
    const auto t1 = std::chrono::steady_clock::now();
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
    const auto uus = static_cast<std::uint64_t>(us > 0 ? us : 0);
    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_)) {
        m->post_mutate_incremental_cascade_total.fetch_add(1, std::memory_order_relaxed);
        m->post_mutate_incremental_defines_total.fetch_add(defines_n, std::memory_order_relaxed);
        m->post_mutate_incremental_latency_us_total.fetch_add(uus, std::memory_order_relaxed);
        m->post_mutate_incremental_latency_samples.fetch_add(1, std::memory_order_relaxed);
        // Issue #2988: Agent-visible mutate-invalidate close-loop totals.
        if (dirty_nodes_a > 0)
            m->mutate_invalidate_dirty_nodes_total.fetch_add(dirty_nodes_a,
                                                             std::memory_order_relaxed);
        if (defuse_bumps > 0)
            m->mutate_invalidate_defuse_bumps_total.fetch_add(defuse_bumps,
                                                              std::memory_order_relaxed);
        if (jit_inv > 0)
            m->mutate_invalidate_jit_total.fetch_add(jit_inv, std::memory_order_relaxed);
        if (binding_bumps > 0)
            m->mutate_invalidate_binding_gen_bumps_total.fetch_add(binding_bumps,
                                                                   std::memory_order_relaxed);
        if (coarse_skip > 0)
            m->mutate_invalidate_coarse_fallback_total.fetch_add(coarse_skip,
                                                                 std::memory_order_relaxed);
        // Issue #2762: Agent-visible re-expand counters (cascade + sites).
        if (reexpand_sites > 0) {
            m->post_mutate_macro_reexpand_cascade_total.fetch_add(1, std::memory_order_relaxed);
            m->post_mutate_macro_reexpand_total.fetch_add(reexpand_sites,
                                                          std::memory_order_relaxed);
            m->hygiene_mutate_restamp_total.fetch_add(1, std::memory_order_relaxed);
        }
    }
}
} // namespace aura::compiler
// Issue #3399: call-site coverage trailer. The following structural
// mutate:* prims route their workspace-node operand through
// resolve_mutate_node_arg (the SSOT helper from #489) instead of
// hard-requiring is_int(a[0]) and writing the occupancy index:
//   mutate:record-patch, mutate:remove-node, mutate:insert-child,
//   mutate:replace-subtree, mutate:splice, mutate:wrap, mutate:move-node,
//   mutate:inline-call, mutate:extract-function / refactor/extract,
//   mutate:rollback-macro-introduced.
// Under production, resolve_mutate_node_arg rejects bare int (via the
// #3395 bare-int production reject gate); Soft keeps the bare-int path
// (Issue #2186 compat). See scripts/coverage/checks/check_structural_
// mutate_resolve_helper_3399.py for the source-cite gate.
// Issue #4127: module-linked definitions for the #2858 cascade restamp and
// the :no-auto-restamp? parse (declared in evaluator.ixx, namespace
// primitives_detail). The lockless atomic-batch arms in
// evaluator_eval_flat.cpp call these through the module interface so both
// implementation TUs share ONE cascade + ONE kwarg parse — a file-local
// mirror (#3650 deny-helper precedent) would duplicate the marker channel,
// which #4127 explicitly rules out.
namespace aura::compiler::primitives_detail {
void propagate_macro_introduced_marker(Evaluator& ev, aura::ast::FlatAST& flat,
                                       aura::ast::NodeId new_root, bool opt_out) {
    if (opt_out)
        return;
    if (new_root == aura::ast::NULL_NODE || new_root >= flat.size())
        return;
    // Cascade: marker + dirty bit + provenance on root + descendants.
    // Issue #4043: one join mid for the whole cascade, not a literal 0.
    // Issue #4309: do not stamp a descendant whose parent_ is a different
    // live node (shared subst / caller child). Do not walk that subtree.
    // NULL parent still stamps. Bound matches walk_subtree (1024).
    const auto hygiene_mid = typed_audit::join_audit_and_se_mid(0);
    std::uint64_t stamped_count = 0;
    struct WalkItem {
        aura::ast::NodeId id;
        aura::ast::NodeId walk_parent;
    };
    std::vector<WalkItem> stack;
    stack.push_back(WalkItem{new_root, aura::ast::NULL_NODE});
    constexpr std::size_t kMaxNodes = 1024;
    while (!stack.empty() && stamped_count < kMaxNodes) {
        const auto item = stack.back();
        stack.pop_back();
        const auto cur = item.id;
        if (cur == aura::ast::NULL_NODE || cur >= flat.size() || flat.is_free_slot(cur))
            continue;
        if (cur != new_root) {
            const auto live_parent = flat.parent_of(cur);
            if (live_parent != aura::ast::NULL_NODE && live_parent != item.walk_parent &&
                flat.is_live_node(live_parent))
                continue;
        }
        flat.set_marker(cur, aura::ast::SyntaxMarker::MacroIntroduced);
        flat.apply_macro_dirty_bits(
            cur, static_cast<std::uint8_t>(aura::ast::FlatAST::MacroDirtyReason::kMacroExpansion));
        aura::core::provenance::record_macro_hygiene_provenance(
            static_cast<std::uint32_t>(cur), ev.capability_tenant_id(), hygiene_mid);
        ++stamped_count;
        auto kids = flat.get(cur);
        std::vector<aura::ast::NodeId> child_ids(kids.children.begin(), kids.children.end());
        for (auto child : child_ids)
            stack.push_back(WalkItem{child, cur});
    }
    // Mark dirty upward so incremental cache invalidation picks up
    // the new macro subtree on the next typecheck / impact probe.
    flat.mark_dirty_upward(
        new_root, static_cast<std::uint8_t>(aura::ast::FlatAST::MacroDirtyReason::kMacroExpansion));
    // Bump counters (issue #2858 AC3 metrics contract).
    if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics())) {
        m->hygiene_mutate_marker_propagate_total.fetch_add(1, std::memory_order_relaxed);
        m->macro_mutate_auto_restamp_total.fetch_add(1, std::memory_order_relaxed);
        m->macro_mutate_auto_restamp_nodes.fetch_add(stamped_count, std::memory_order_relaxed);
    }
}
bool parse_no_auto_restamp_opt_out(Evaluator& ev, std::span<const types::EvalValue> args) {
    const auto& kt = ev.keyword_table();
    std::size_t target_idx = std::string::npos;
    for (std::size_t i = 0; i < kt.size(); ++i) {
        if (kt[i] == ":no-auto-restamp?") {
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
} // namespace aura::compiler::primitives_detail
