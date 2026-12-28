module;
#include "core/scale_constants.hh"
#include "core/ownership.hh" // Issue #4936: immortal<T>
// Issue #5269 pilot: std declarations come from the module import below;
// keep only headers whose macros/types are needed in the GMF.
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include "core/transparent_string_hash.hh" // C++20 heterogeneous-lookup hash for std::unordered_map<std::string, V>
#include "compiler/typed_mutation_audit.h" // Issue #2277: typed_audit namespace + g_typed_mutation_audit_counters (C++20 modules do NOT transit .ixx purview includes to .cpp impl units, so include directly here).
#include "compiler/mutate_type_gate.hh"    // Issue #4363: GMF so is_hard() shares the process gate
#include "compiler/arith_prim_names.hh"    // Issue #4936: constexpr + - * / and comparisons
#include "hash_meta.h"                     // FNV constants (#901)
#include "core/runtime_config.hh"
module aura.compiler.type_checker;
import std;
// Issue #5269: headers included below (in the module purview) must not
// re-include std headers; they honour this macro.
#define AURA_HAVE_STD_MODULE 1
import aura.core.mutation;
import aura.compiler.dirty_propagation; // Issue #2191: type cone ↔ DepGraph
// Issue #411 fu1 follow-up #3: per-DefUseIndex tracker
// for O(uses) re-inference routing. The header is shared
// with CompilerService (see per_defuse_index.h).
#include "per_defuse_index.h"
extern "C" std::size_t aura_evaluator_mutation_boundary_depth();
// Issue #409: full CompilerMetrics definition so
// solve_delta_impl can bump the new per-#409 counters
// (delta_constraints_processed_total /
// delta_constraints_total). The forward decl in the
// type_checker.ixx is sufficient for the metrics_
// pointer, but the fetch_add on the atomic needs the
// full type.
#include "observability_metrics.h"
#include "ownership_escape_lowering_gate.h" // Issue #2263: set_escape_move_elision_gate
// Issue #1872: shared LRU victim helper for predicate_memo_ overflow.
// Issue #3557: production force-escalate on cap-hit residual (sibling of
// TypedMutationAuditCounters::solver_budget_full_escalate_total; file-scope
// only — NOT inserted in CompilerMetrics or TypedMutationAuditCounters
// per AC2). Bumped when solve_delta_impl detects production_defaults_active()
// && last_reverify_truncated_ && !pending_full_solve_roots_.empty() (the
// cap-hit BFS push at :1205-1209 enqueued frontier roots into the pending
// set; under production we want immediate full-escalate, not wait for next
// delta). Soft / Off path: keep current behavior (cap residual in
// pending_full_solve_roots_ for next delta).
namespace aura_test_solve_delta { // Issue #3557 file-scope atomic + accessors
std::atomic<std::uint64_t> g_solve_delta_full_solve_force_escalate_total{0};
[[nodiscard]] std::uint64_t g_solve_delta_full_solve_force_escalate_total_v_read() noexcept {
    return g_solve_delta_full_solve_force_escalate_total.load(std::memory_order_relaxed);
}
void bump_solve_delta_full_solve_force_escalate_total() noexcept {
    g_solve_delta_full_solve_force_escalate_total.fetch_add(1, std::memory_order_relaxed);
}
void bump_solve_delta_full_solve_force_escalate_total_for_test() noexcept {
    g_solve_delta_full_solve_force_escalate_total.fetch_add(1, std::memory_order_relaxed);
}
void reset_solve_delta_full_solve_force_escalate_total_for_test() noexcept {
    g_solve_delta_full_solve_force_escalate_total.store(0, std::memory_order_relaxed);
}
} // namespace aura_test_solve_delta
// ── Issue #2560: partial re-infer cone soft/hard caps ───────────────────
// Env: AURA_PARTIAL_CONE_SOFT (default 256), AURA_PARTIAL_CONE_HARD (2048),
// AURA_TYPE_DEP_FANOUT_CAP (default 64 per TypeId expand step).
// Zero extra work when cone under soft cap (AC3).
namespace {
// Issue #4682: TypeChecker::solve_delta_cs_ lives for the whole session
// and every infer_flat_partial imports the engine's dirty constraints
// into it. Nothing ever dropped them, so constraints_ grew by one
// boundary's worth per rebind and solve_delta scanned O(history).
// import_delta_marks_from now drops solved EQUAL/CONSISTENT rows.
[[nodiscard]] std::size_t partial_cone_soft_cap() noexcept {
    static const std::size_t v = []() noexcept -> std::size_t {
        const char* e = ::aura::config::raw(::aura::config::Key::AURA_PARTIAL_CONE_SOFT);
        if (e && *e) {
            char* end = nullptr;
            const auto n = std::strtoull(e, &end, 10);
            if (end != e && n > 0 && n <= 1'000'000ull)
                return static_cast<std::size_t>(n);
        }
        return ::aura::scale::kTwoHundredFiftySix;
    }();
    return v;
}
[[nodiscard]] std::size_t partial_cone_hard_cap() noexcept {
    static const std::size_t v = []() noexcept -> std::size_t {
        const char* e = ::aura::config::raw(::aura::config::Key::AURA_PARTIAL_CONE_HARD);
        if (e && *e) {
            char* end = nullptr;
            const auto n = std::strtoull(e, &end, 10);
            if (end != e && n > 0 && n <= 10'000'000ull)
                return static_cast<std::size_t>(n);
        }
        return 2048;
    }();
    return v;
}
[[nodiscard]] std::size_t type_dep_fanout_cap() noexcept {
    static const std::size_t v = []() noexcept -> std::size_t {
        const char* e = ::aura::config::raw(::aura::config::Key::AURA_TYPE_DEP_FANOUT_CAP);
        if (e && *e) {
            char* end = nullptr;
            const auto n = std::strtoull(e, &end, 10);
            if (end != e && n > 0 && n <= ::aura::scale::kLiteralAVull)
                return static_cast<std::size_t>(n);
        }
        return 64;
    }();
    return v;
}
// Seed-preserving deterministic truncate: keep seeds first, then fill to
// limit with remaining nodes in stable order. Returns nodes dropped.
std::size_t truncate_partial_cone_seed_preserving(std::vector<aura::ast::NodeId>& affected,
                                                  std::span<const aura::ast::NodeId> seeds,
                                                  std::size_t limit) {
    if (affected.size() <= limit)
        return 0;
    std::unordered_set<aura::ast::NodeId> seed_set;
    seed_set.reserve(seeds.size() * 2 + 4);
    for (auto s : seeds) {
        if (s != aura::ast::NULL_NODE)
            seed_set.insert(s);
    }
    std::vector<aura::ast::NodeId> kept;
    kept.reserve(limit);
    std::unordered_set<aura::ast::NodeId> seen;
    seen.reserve(limit * 2);
    // Phase 1: seeds that appear in affected (preserve locality).
    for (auto id : affected) {
        if (seed_set.count(id) && seen.insert(id).second) {
            kept.push_back(id);
            if (kept.size() >= limit)
                break;
        }
    }
    // Phase 2: remaining affected in original order.
    if (kept.size() < limit) {
        for (auto id : affected) {
            if (seen.insert(id).second) {
                kept.push_back(id);
                if (kept.size() >= limit)
                    break;
            }
        }
    }
    const auto dropped = affected.size() - kept.size();
    affected = std::move(kept);
    return dropped;
}
} // namespace
#include "bounded_lru.h"
// Issue #1877: last hygiene provenance stamp for truncated blame frames.
#include "core/provenance_tracker.hh"
// Issue #1884: C bridge (avoid <mutex> from typed_mutation_audit.h in this module).
extern "C" void aura_typed_audit_note_predicate_memo_eviction(std::uint64_t n);
namespace aura::compiler {
using namespace aura::ast;
using namespace aura::core;
using namespace aura::diag;
static void collect_linear_bindings_under_nodes(
    const FlatAST& flat, const StringPool& pool, const std::vector<NodeId>& nodes,
    std::unordered_set<std::string, aura::core::TransparentStringHash, std::equal_to<>>& out);
static void bump_linear_occurrence_predicate_safe(void* metrics) {
    if (!metrics)
        return;
    static_cast<struct CompilerMetrics*>(metrics)->linear_occurrence_predicate_safe_total.fetch_add(
        1, std::memory_order_relaxed);
}
// Issue #6307: iterative check whether any (set! var ...) in root mutates var_name.
bool subtree_mutates_var(const FlatAST& flat, const StringPool& pool, NodeId root,
                         std::string_view var_name) {
    if (root == NULL_NODE || root >= flat.size())
        return false;
    std::vector<NodeId> stack;
    stack.push_back(root);
    while (!stack.empty()) {
        const NodeId nid = stack.back();
        stack.pop_back();
        if (nid == NULL_NODE || nid >= flat.size())
            continue;
        const auto nv = flat.get(nid);
        if (nv.tag == NodeTag::Set && nv.sym_id != INVALID_SYM &&
            pool.resolve(nv.sym_id) == var_name)
            return true;
        for (const NodeId ch : nv.children) {
            if (ch != NULL_NODE)
                stack.push_back(ch);
        }
    }
    return false;
}
bool subtree_has_linear_ops(const FlatAST& flat, NodeId root) {
    // Issue #4682 step 5b: exact short-circuit on the #4598 live counter.
    if (!flat.has_linear_ops_live())
        return false;
    // #4936 B4: deducing this, not a std::function that owns a copy of itself.
    auto walk = [&](this auto&& self, NodeId id) -> bool {
        if (id == NULL_NODE || id >= flat.size() || flat.is_free_slot(id))
            return false;
        const auto v = flat.get(id);
        if (v.tag == NodeTag::Linear || v.tag == NodeTag::Move || v.tag == NodeTag::Borrow ||
            v.tag == NodeTag::MutBorrow || v.tag == NodeTag::Drop)
            return true;
        for (auto c : v.children) {
            if (c != NULL_NODE && self(c))
                return true;
        }
        return false;
    };
    return walk(root);
}
// ── Edit distance for "did you mean" suggestions ────────────────
static std::size_t edit_distance(std::string_view a, std::string_view b) {
    auto m = a.size(), n = b.size();
    if (m == 0)
        return n;
    if (n == 0)
        return m;
    std::vector<std::size_t> prev(n + 1), cur(n + 1);
    for (std::size_t j = 0; j <= n; ++j)
        prev[j] = j;
    for (std::size_t i = 1; i <= m; ++i) {
        cur[0] = i;
        for (std::size_t j = 1; j <= n; ++j) {
            auto cost = (a[i - 1] == b[j - 1]) ? 0 : 1;
            cur[j] = std::min({prev[j] + 1, cur[j - 1] + 1, prev[j - 1] + cost});
        }
        std::swap(prev, cur);
    }
    return prev[n];
}
// Issue #102: Type hole detection. The two sentinels we accept
// in a TypeAnnotation's sym_id position: `_` and `:?`. Both are
// LLM-friendly ways to say "infer this type from context". Returns
// true if the type name is one of the sentinels, false otherwise.
// `_` is a single ASCII underscore; `:?` is a colon followed by a
// question mark. Both intern to distinct SymIds; the detection is
// by string content, not by SymId identity, because the parser
// interns the literal token text directly.
static bool is_type_hole(std::string_view type_name) {
    if (type_name.size() == 1 && type_name[0] == '_')
        return true;
    if (type_name.size() == 2 && type_name[0] == ':' && type_name[1] == '?')
        return true;
    return false;
}
// Issue #3698: TypeAnnotation on a let/define value is the binder sig.
// Holes (`_` / `:?`) are not a declared sig — caller synthesizes.
// #5279 pre-binds every lambda define to a naked type variable, so a
// recursive call never sees a parameter annotation and
// `(define (g (: x Int)) (g "s"))` typechecks. When a parameter
// annotation resolves, pre-bind that function type and leave the
// return as a fresh variable. No resolved annotation yields an
// invalid TypeId: the caller keeps the naked variable so unannotated
// recursion stays on the #5279 path (car/cdr join stays a variable).
static TypeId annotated_lambda_forward_type(ConstraintSystem& solver, TypeEnv& env,
                                            TypeRegistry& registry, const FlatAST& flat,
                                            const StringPool& pool, const NodeView& lambda_node) {
    if (lambda_node.tag != NodeTag::Lambda || lambda_node.params.empty())
        return {};
    std::vector<TypeId> param_types;
    param_types.reserve(lambda_node.params.size());
    bool any_annotated = false;
    for (std::size_t index = 0; index < lambda_node.params.size(); ++index) {
        TypeId param_type{};
        if (index < lambda_node.param_annotations.size() &&
            lambda_node.param_annotations[index] != NULL_NODE) {
            const auto annot = flat.get(lambda_node.param_annotations[index]);
            if (annot.tag == NodeTag::TypeAnnotation) {
                const auto type_name = pool.resolve(annot.sym_id);
                if (!type_name.empty() && !is_type_hole(type_name)) {
                    param_type = registry.lookup_type(std::string(type_name));
                    if (!param_type.valid()) {
                        const auto from_env = env.lookup(std::string(type_name));
                        if (from_env.valid())
                            param_type = from_env;
                    }
                }
            }
        }
        if (param_type.valid())
            any_annotated = true;
        param_types.push_back(param_type);
    }
    if (!any_annotated)
        return {};
    for (std::size_t index = 0; index < param_types.size(); ++index) {
        if (param_types[index].valid())
            continue;
        param_types[index] = solver.fresh_var_named(pool.resolve(lambda_node.params[index]));
    }
    const bool dotted = lambda_node.int_value != 0;
    return registry.register_func(std::move(param_types), solver.fresh_var(), dotted);
}
// Issue #5937: forward binding must be callable even with unannotated
// parameters; an unconstrained TYPE_VAR callee answers Any.
static TypeId lambda_forward_type(ConstraintSystem& solver, TypeEnv& env, TypeRegistry& registry,
                                  const FlatAST& flat, const StringPool& pool,
                                  const NodeView& lambda_node, bool name_recursive_return = false) {
    if (auto annotated =
            annotated_lambda_forward_type(solver, env, registry, flat, pool, lambda_node);
        annotated.valid())
        return annotated;
    if (lambda_node.tag != NodeTag::Lambda)
        return {};
    std::vector<TypeId> params;
    params.reserve(lambda_node.params.size());
    for (auto param : lambda_node.params)
        params.push_back(solver.fresh_var_named(pool.resolve(param)));
    const TypeId ret =
        name_recursive_return ? solver.fresh_var_named("__letrec_ret") : solver.fresh_var();
    return registry.register_func(std::move(params), ret, lambda_node.int_value != 0);
}
// Issue #5940: user-facing diagnostic type names never leak a solver
// type-variable name (a parameter hint like `acc`, or `?`). An unresolved
// variable renders as Any; composite types recurse so a function or Variant
// spelling cannot hide one.
static std::string diagnostic_type_name(TypeRegistry& reg, ConstraintSystem& cs, TypeId id,
                                        int depth = 0) {
    if (!id.valid() || depth > ::aura::scale::kBits16)
        return "Any";
    TypeId t = cs.find(id);
    if (!t.valid())
        return "Any";
    switch (reg.tag_of(t)) {
        case TypeTag::TYPE_VAR:
            return "Any";
        case TypeTag::FUNC: {
            auto* f = reg.func_of(t);
            if (f == nullptr)
                return "Any";
            std::string s = "(";
            for (std::size_t i = 0; i < f->args.size(); ++i) {
                if (i > 0)
                    s += " ";
                s += diagnostic_type_name(reg, cs, f->args[i], depth + 1);
            }
            s += " -> " + diagnostic_type_name(reg, cs, f->ret, depth + 1) + ")";
            return s;
        }
        case TypeTag::FORALL: {
            auto* f = reg.forall_of(t);
            return f == nullptr ? "Any" : diagnostic_type_name(reg, cs, f->body, depth + 1);
        }
        case TypeTag::LINEAR: {
            auto* l = reg.linear_of(t);
            return l == nullptr
                       ? "Any"
                       : "(Linear " + diagnostic_type_name(reg, cs, l->inner, depth + 1) + ")";
        }
        case TypeTag::VARIANT: {
            const auto vname = reg.name_of(t);
            if (!vname.empty() && !vname.starts_with("Variant{"))
                return std::string(vname);
            auto* v = reg.variant_of(t);
            if (v == nullptr)
                return std::string(reg.format_type(t));
            std::string s = "Variant{";
            for (std::size_t i = 0; i < v->variants.size(); ++i) {
                if (i > 0)
                    s += ", ";
                s += "(" + v->variants[i].first;
                for (auto ft : v->variants[i].second)
                    s += " " + diagnostic_type_name(reg, cs, ft, depth + 1);
                s += ")";
            }
            return s + "}";
        }
        default:
            return std::string(reg.format_type(t));
    }
}
static bool has_later_rebind_in_begin(const FlatAST& flat, const StringPool& pool, NodeId id,
                                      std::string_view name);
static bool has_preceding_type_signature(const FlatAST& flat, NodeId id, SymId sym);
static std::string closest_match(std::string_view name, const std::vector<std::string>& candidates,
                                 std::size_t max_dist = 3) {
    std::string best;
    std::size_t best_dist = max_dist + 1;
    for (auto& c : candidates) {
        // Issue #5235: same length/distance floor as the evaluator helper.
        if (name.size() < 3 || c.size() < 3)
            continue;
        const std::size_t longest = std::max(name.size(), c.size());
        const std::size_t allowed = longest <= 4 ? 1 : longest / 3;
        auto d = edit_distance(name, c);
        if (d <= allowed && d < best_dist) {
            best_dist = d;
            best = c;
        }
    }
    return best;
}
// ── Gradual typing: type_tag for CoercionNode ────────────
// Maps types to coercion tags used by CastOp at runtime.
// 0=Int, 1=String, 2=Bool, 3=Dynamic, 4=Float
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
        default:
            return 3; // DYNAMIC / unknown
    }
}
// ═══════════════════════════════════════════════════════════
// TypeEnv
// ═══════════════════════════════════════════════════════════
TypeEnv::TypeEnv(TypeRegistry& reg)
    : reg_(reg) {
    scopes_.emplace_back();
}
void TypeEnv::push_scope() {
    scopes_.emplace_back();
}
void TypeEnv::pop_scope() {
    if (scopes_.size() > 1)
        scopes_.pop_back();
}
void TypeEnv::bind(std::string name, TypeId type) {
    // Issue #71: auto-detect polymorphism. If the bound type is a
    // Forall wrapper, mark the binding as polymorphic so lookup
    // knows to instantiate it.
    bool is_poly = reg_.forall_of(type) != nullptr;
    scopes_.back()[std::move(name)] = Binding{type, is_poly, {}};
}
std::vector<std::pair<std::string, TypeId>> TypeEnv::top_bindings() const {
    std::vector<std::pair<std::string, TypeId>> out;
    if (scopes_.empty())
        return out;
    out.reserve(scopes_.front().size() + (base_ ? base_->size() : 0));
    for (const auto& [n, b] : scopes_.front())
        out.emplace_back(n, b.type);
    if (base_)
        for (const auto& [n, b] : *base_)
            if (!scopes_.front().contains(n))
                out.emplace_back(n, b.type);
    return out;
}
std::shared_ptr<const void> TypeEnv::snapshot_top_as_base() const {
    auto m = std::make_shared<ScopeMap>();
    if (base_)
        *m = *base_;
    if (!scopes_.empty())
        for (const auto& [n, b] : scopes_.front())
            (*m)[n] = b;
    return m;
}
TypeId TypeEnv::lookup(const std::string& name) {
    for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
        auto f = it->find(name);
        if (f != it->end()) {
            // Issue #71: let-polymorphism. If the binding is
            // polymorphic, return a fresh instantiation so each
            // use site gets its own copy. (Without this, bound
            // vars would leak across use sites and unification
            // would conflict.)
            if (f->second.is_poly) {
                return reg_.instantiate_forall(f->second.type, {});
            }
            return f->second.type;
        }
    }
    if (base_) {
        auto f = base_->find(name);
        if (f != base_->end())
            return f->second.is_poly ? reg_.instantiate_forall(f->second.type, {}) : f->second.type;
    }
    if (host_fallback_ && host_fallback_->contains(name))
        return host_fallback_type_;
    return TypeId{}; // invalid = not found
}
bool TypeEnv::is_bound(const std::string& name) const {
    for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it)
        if (it->count(name))
            return true;
    if (base_ && base_->contains(name))
        return true;
    return host_fallback_ && host_fallback_->contains(name);
}
bool TypeEnv::is_host_fallback_name(const std::string& name) const {
    for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it)
        if (it->contains(name))
            return false;
    if (base_ && base_->contains(name))
        return false;
    return host_fallback_ && host_fallback_->contains(name);
}
bool TypeEnv::bound_in_inner_scope(const std::string& name) const {
    for (std::size_t i = 1; i < scopes_.size(); ++i)
        if (scopes_[i].contains(name))
            return true;
    return false;
}
void TypeEnv::collect_names(std::vector<std::string>& out) const {
    for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it)
        for (auto& [name, _] : *it)
            out.push_back(name);
    const auto in_front = [&](const std::string& name) {
        return !scopes_.empty() && scopes_.front().contains(name);
    };
    if (base_)
        for (const auto& [name, _] : *base_)
            if (!in_front(name))
                out.push_back(name);
    if (host_fallback_) {
        for (const auto& name : *host_fallback_) {
            if (!in_front(name) && !(base_ && base_->contains(name)))
                out.push_back(name);
        }
    }
}
// ═══════════════════════════════════════════════════════════
// ConstraintSystem — Union-Find based
// ═══════════════════════════════════════════════════════════
ConstraintSystem::ConstraintSystem(TypeRegistry& reg)
    : reg_(reg) {}
void ConstraintSystem::add(Constraint c) {
    const auto lhs = c.lhs;
    const auto rhs = c.rhs;
    const auto new_idx = constraints_.size();
    constraints_.push_back(std::move(c));
    // Issue #148: keep constraint_dirty_ in sync with constraints_.
    // New constraints added via plain add() are NOT marked dirty
    // (they're committed to the full-solve path). add_delta() is
    // the entry point for incremental callers.
    if (constraint_dirty_.size() < constraints_.size())
        constraint_dirty_.resize(constraints_.size(), false);
    // Issue #409: maintain the var → constraints reverse map. Snapshot
    // lhs/rhs before move (parity with add_delta). Key by find().index
    // — same as add_delta / existing reverse-map readers.
    if (lhs.valid()) {
        auto rep = find(lhs).index;
        var_to_constraints_[rep].push_back(new_idx);
    }
    if (rhs.valid()) {
        auto rep = find(rhs).index;
        var_to_constraints_[rep].push_back(new_idx);
    }
}
// Issue #148: incremental constraint add. Same as add() but
// marks the new constraint dirty so solve_delta can pick it
// up. The dirty flag is append-only (no tombstoning); the
// constraint is simply excluded from subsequent solve()
// scans once mark_clean() or clear() is called.
std::uint32_t ConstraintSystem::union_find_rep_index(TypeId id) const {
    // Issue #4598: reps live in uf_sparse_, not a registry-sized parent_.
    if (!reg_.is_var(id))
        return UINT32_MAX;
    auto it = uf_sparse_.find(id.index);
    if (it == uf_sparse_.end() || it->second.parent < 0)
        return UINT32_MAX;
    auto p = static_cast<std::uint32_t>(it->second.parent);
    for (int guard = 0; guard < ::aura::scale::kOneMillion; ++guard) {
        auto pit = uf_sparse_.find(p);
        if (pit == uf_sparse_.end() || pit->second.parent < 0)
            break;
        const auto next = static_cast<std::uint32_t>(pit->second.parent);
        if (next == p)
            break;
        p = next;
    }
    return p;
}
void ConstraintSystem::note_touched_var(TypeId id) {
    const auto rep = union_find_rep_index(id);
    if (rep == UINT32_MAX)
        return;
    touched_roots_.insert(rep);
}
void ConstraintSystem::mark_touched_on_delta(TypeId var, bool occurrence_narrow, bool record_goal) {
    note_touched_var(var);
    if (occurrence_narrow && metrics_ && aura_evaluator_mutation_boundary_depth() > 0) {
        auto* m = static_cast<struct CompilerMetrics*>(metrics_);
        m->type_incremental_epoch_sync_hits_total.fetch_add(1, std::memory_order_relaxed);
    }
    if (!occurrence_narrow)
        return;
    const auto rep = union_find_rep_index(var);
    if (rep != UINT32_MAX) {
        occurrence_priority_roots_.insert(rep);
        // Issue #2278: append OccurrenceGoal record (epoch-tagged
        // for AC2 prune; survives clear_blame_context for AC1).
        // `refined` reads binding_[rep] at apply time — the concrete
        // type the var was narrowed to, replayable across deltas
        // even when Union-Find moves under further unify. pred/mut
        // come from the active context (active_predicate_cond_node_
        // may be 0 after a clear_blame_context — that's fine, the
        // goal still anchors var + refined for the replay path).
        // Issue #4583: replay must not append. solve_delta_occurrence
        // and try_goal_priority_reverify_before_full re-inject every
        // live goal; recording there doubled the table per pass
        // (4× per mutate:rebind, two passes) and OOM'd beside a
        // self-recursive define. Apply sites keep record_goal true.
        if (record_goal) {
            TypeId bound{};
            if (auto bit = uf_sparse_.find(rep); bit != uf_sparse_.end())
                bound = bit->second.binding;
            note_occurrence_goal(var, bound, active_predicate_cond_node_, active_mutation_id_,
                                 current_epoch_);
        }
    }
}
void ConstraintSystem::note_occurrence_goal(TypeId var, TypeId refined, std::uint32_t pred,
                                            std::uint64_t mut, std::uint64_t epoch) noexcept {
    OccurrenceGoal g;
    g.var = var;
    g.refined = refined;
    g.predicate_cond_node = pred;
    g.source_mutation_id = mut;
    g.epoch = epoch;
    occurrence_goals_.push_back(g);
}
// Issue #2564: default cap matches #2560 soft cone (256). Env override.
std::size_t ConstraintSystem::adt_goal_table_cap() noexcept {
    static const std::size_t v = []() noexcept -> std::size_t {
        const char* e = ::aura::config::raw(::aura::config::Key::AURA_ADT_GOAL_TABLE_CAP);
        if (e && *e) {
            char* end = nullptr;
            const auto n = std::strtoull(e, &end, 10);
            if (end != e && n > 0 && n <= 1'000'000ull)
                return static_cast<std::size_t>(n);
        }
        return ::aura::scale::kTwoHundredFiftySix;
    }();
    return v;
}
void ConstraintSystem::note_adt_match_goal(std::uint32_t match_node, std::uint32_t adt_type_id,
                                           std::uint64_t covered_variants_hash) noexcept {
    if (match_node == 0)
        return;
    // Upsert by match_node.
    for (auto& g : adt_match_goals_) {
        if (g.match_node == match_node) {
            g.adt_type_id = adt_type_id;
            g.covered_variants_hash = covered_variants_hash;
            g.epoch = current_epoch_;
            if (metrics_) {
                auto* m = static_cast<CompilerMetrics*>(metrics_);
                m->adt_goal_note_total.fetch_add(1, std::memory_order_relaxed);
            }
            return;
        }
    }
    const auto cap = adt_goal_table_cap();
    if (adt_match_goals_.size() >= cap) {
        // Cap pressure: drop oldest (front) — no full workspace walk (AC3).
        if (!adt_match_goals_.empty())
            adt_match_goals_.erase(adt_match_goals_.begin());
        if (metrics_) {
            auto* m = static_cast<CompilerMetrics*>(metrics_);
            m->adt_goal_cap_drop_total.fetch_add(1, std::memory_order_relaxed);
        }
    }
    AdtMatchGoal g;
    g.match_node = match_node;
    g.adt_type_id = adt_type_id;
    g.covered_variants_hash = covered_variants_hash;
    g.epoch = current_epoch_;
    adt_match_goals_.push_back(g);
    if (metrics_) {
        auto* m = static_cast<CompilerMetrics*>(metrics_);
        m->adt_goal_note_total.fetch_add(1, std::memory_order_relaxed);
    }
}
std::size_t ConstraintSystem::invalidate_adt_goals_for(std::uint32_t adt_type_id) noexcept {
    if (adt_type_id == 0 || adt_match_goals_.empty())
        return 0; // AC2: zero cost when no goals
    std::size_t n = 0;
    auto it = adt_match_goals_.begin();
    while (it != adt_match_goals_.end()) {
        if (it->adt_type_id == adt_type_id) {
            adt_reverify_roots_.insert(it->match_node);
            it = adt_match_goals_.erase(it);
            ++n;
        } else {
            ++it;
        }
    }
    // Metrics for invalidate/reverify-root are owned by the flat walk in
    // invalidate_match_exhaust_for_adt_type (no double-count when both run).
    return n;
}
std::vector<std::uint32_t> ConstraintSystem::drain_adt_reverify_roots() noexcept {
    std::vector<std::uint32_t> out;
    out.reserve(adt_reverify_roots_.size());
    for (auto id : adt_reverify_roots_)
        out.push_back(id);
    adt_reverify_roots_.clear();
    return out;
}
// Issue #3005: pattern-node mutate — match sites already in the dirty
// set must re-enter reverify roots even when the ADT type id is unchanged.
std::size_t ConstraintSystem::seed_adt_reverify_from_match_nodes(
    const std::vector<std::uint32_t>& nodes) noexcept {
    if (nodes.empty())
        return 0; // Quiet: empty input → zero cost
    std::size_t n = 0;
    for (auto id : nodes) {
        if (id == 0)
            continue;
        if (adt_reverify_roots_.insert(id).second)
            ++n;
    }
    return n;
}
void ConstraintSystem::note_adt_exhaust_dirty_type(std::uint32_t adt_type_id) noexcept {
    if (adt_type_id == 0)
        return;
    TypeId t{adt_type_id, 1};
    note_touched_var(t);
    const auto rep = union_find_rep_index(t);
    if (rep != UINT32_MAX)
        pending_full_solve_roots_.insert(rep);
    else
        pending_full_solve_roots_.insert(adt_type_id);
}
// Issue #3045: under-mark force — same insert as seed, distinct metric.
// Empty input → 0 (Quiet / AC3).
std::size_t ConstraintSystem::force_adt_exhaust_undermark_from_match_nodes(
    const std::vector<std::uint32_t>& nodes) noexcept {
    if (nodes.empty())
        return 0;
    const auto n = seed_adt_reverify_from_match_nodes(nodes);
    if (n > 0 && metrics_) {
        auto* m = static_cast<CompilerMetrics*>(metrics_);
        m->adt_exhaust_undermark_force_total.fetch_add(n, std::memory_order_relaxed);
    }
    return n;
}
// Issue #3083: complete seed from mutated ADT types. Listed match
// nodes may omit siblings of the same type; this inserts every goal
// whose adt_type_id is in the set and notes each type into
// pending_full_solve. Empty types / empty table → 0 (AC4).
std::size_t ConstraintSystem::seed_adt_matches_for_dirty_types(
    const std::vector<std::uint32_t>& adt_type_ids) noexcept {
    if (adt_type_ids.empty())
        return 0;
    std::unordered_set<std::uint32_t> types;
    types.reserve(adt_type_ids.size() * 2 + 2);
    for (auto t : adt_type_ids) {
        if (t != 0)
            types.insert(t);
    }
    if (types.empty())
        return 0;
    for (auto t : types)
        note_adt_exhaust_dirty_type(t);
    if (adt_match_goals_.empty())
        return 0;
    std::size_t n = 0;
    for (const auto& g : adt_match_goals_) {
        if (g.match_node == 0 || !types.contains(g.adt_type_id))
            continue;
        if (adt_reverify_roots_.insert(g.match_node).second)
            ++n;
    }
    if (n > 0 && metrics_) {
        auto* m = static_cast<CompilerMetrics*>(metrics_);
        m->adt_exhaust_complete_seed_total.fetch_add(n, std::memory_order_relaxed);
    }
    return n;
}
// Issue #2564: TLS pending match reverify roots filled by static ADT
// invalidate path (no CS* required). Absorbed into CS on partial/delta.
namespace {
    thread_local std::vector<std::uint32_t> g_adt_reverify_pending_tls;
} // namespace
void ConstraintSystem::absorb_pending_adt_reverify_roots() noexcept {
    for (auto id : g_adt_reverify_pending_tls)
        adt_reverify_roots_.insert(id);
    g_adt_reverify_pending_tls.clear();
}
std::size_t ConstraintSystem::prune_occurrence_goals(std::uint64_t min_epoch) noexcept {
    if (min_epoch == 0)
        return 0; // sentinel: don't touch untagged goals (preserves
                  // backward compat for tests / paths that never
                  // set current_epoch_).
    const auto before = occurrence_goals_.size();
    occurrence_goals_.erase(std::remove_if(occurrence_goals_.begin(), occurrence_goals_.end(),
                                           [min_epoch](const OccurrenceGoal& g) {
                                               return g.epoch > 0 && g.epoch < min_epoch;
                                           }),
                            occurrence_goals_.end());
    const auto dropped = before - occurrence_goals_.size();
    if (dropped > 0 && metrics_) {
        auto* m = static_cast<struct CompilerMetrics*>(metrics_);
        m->occurrence_goal_stale_drop_total.fetch_add(dropped, std::memory_order_relaxed);
    }
    return dropped;
}
// Issue #2622: drop goals keyed by dirty predicate_cond_node (memo joint).
std::size_t ConstraintSystem::drop_occurrence_goals_for_conds(
    std::span<const std::uint32_t> cond_nodes) noexcept {
    if (cond_nodes.empty() || occurrence_goals_.empty())
        return 0; // AC4: zero cost when empty
    std::unordered_set<std::uint32_t> set;
    set.reserve(cond_nodes.size() * 2 + 4);
    for (auto c : cond_nodes) {
        if (c != 0)
            set.insert(c);
    }
    if (set.empty())
        return 0;
    const auto before = occurrence_goals_.size();
    occurrence_goals_.erase(std::remove_if(occurrence_goals_.begin(), occurrence_goals_.end(),
                                           [&set](const OccurrenceGoal& g) {
                                               return g.predicate_cond_node != 0 &&
                                                      set.count(g.predicate_cond_node) != 0;
                                           }),
                            occurrence_goals_.end());
    const auto dropped = before - occurrence_goals_.size();
    if (dropped > 0 && metrics_) {
        auto* m = static_cast<struct CompilerMetrics*>(metrics_);
        m->occurrence_goal_stale_drop_total.fetch_add(dropped, std::memory_order_relaxed);
    }
    return dropped;
}
// Issue #3408: drop goals whose var field equals the given TypeId.
// Used by Set assignment hygiene to clear stale refinements of the
// assigned name (I4 «过期窄化仍能用» after set!). Bumps the same
// occurrence_goal_stale_drop_total counter as the conds variant.
// Zero cost when occurrence_goals_ is empty.
std::size_t
ConstraintSystem::drop_occurrence_goals_for_var_type(aura::core::TypeId var_type) noexcept {
    if (occurrence_goals_.empty())
        return 0;
    const auto before = occurrence_goals_.size();
    occurrence_goals_.erase(
        std::remove_if(occurrence_goals_.begin(), occurrence_goals_.end(),
                       [var_type](const OccurrenceGoal& g) { return g.var == var_type; }),
        occurrence_goals_.end());
    const auto dropped = before - occurrence_goals_.size();
    if (dropped > 0 && metrics_) {
        auto* m = static_cast<struct CompilerMetrics*>(metrics_);
        m->occurrence_goal_stale_drop_total.fetch_add(dropped, std::memory_order_relaxed);
    }
    return dropped;
}
// Issue #2608 / #2641 / #2896 / #2910: Soft default OFF (zero cost quiet).
// Soft vs production decision table (#2910 AC6 — code comments only):
//   Soft + goals        → opt-in only (env=1); default OFF zero writes
//   production/Full + goals → always persist on outermost success
//   empty goals         → zero cost (append early-returns)
// AURA_OCCURRENCE_PERSIST=0 forces off even under production (test override).
// Cap: AURA_OCCURRENCE_PERSIST_CAP (default 256, soft-cone discipline).
bool ConstraintSystem::occurrence_persist_enabled() noexcept {
    const char* e = ::aura::config::raw(::aura::config::Key::AURA_OCCURRENCE_PERSIST);
    if (e && *e) {
        if (e[0] == '0' || e[0] == 'f' || e[0] == 'F' || e[0] == 'n' || e[0] == 'N')
            return false;
        if (e[0] == '1' || e[0] == 't' || e[0] == 'T' || e[0] == 'y' || e[0] == 'Y')
            return true;
    }
    // Issue #2896 / #2910: production_defaults_active OR Full strategy
    // (same family as composite_empty_cs_hard_reject_enabled / face hard).
    return aura::compiler::typed_audit::production_defaults_active() ||
           aura::compiler::typed_audit::get_strategy() ==
               aura::compiler::typed_audit::AuditStrategy::Full;
}
std::size_t ConstraintSystem::occurrence_persist_cap() noexcept {
    static const std::size_t v = []() noexcept -> std::size_t {
        const char* e = ::aura::config::raw(::aura::config::Key::AURA_OCCURRENCE_PERSIST_CAP);
        if (e && *e) {
            char* end = nullptr;
            const auto n = std::strtoull(e, &end, 10);
            if (end != e && n > 0 && n <= 1'000'000ull)
                return static_cast<std::size_t>(n);
        }
        return ::aura::scale::kTwoHundredFiftySix; // #2560 soft-cone discipline
    }();
    return v;
}
// Issue #4533: occurrence goals are noted under the AST mutation-log id
// (InferenceEngine::set_active_mutation_id(rec.mutation_id) on the
// post-mutate reanalyze path), but the persist rows must join the session
// audit mid so rehydrate-with-preferred-mid does not skip them and Agent
// query:type sees one mid for the action. Production/Full only; goals with
// a zero source id keep the fallback (append_occurrence_snapshot's mid).
void ConstraintSystem::restamp_occurrence_goals_for_persist(std::uint64_t mid) noexcept {
    const bool hard = aura::compiler::typed_audit::production_defaults_active() ||
                      aura::compiler::typed_audit::get_strategy() ==
                          aura::compiler::typed_audit::AuditStrategy::Full;
    if (!hard || mid == 0)
        return;
    for (auto& g : occurrence_goals_)
        if (g.source_mutation_id != 0)
            g.source_mutation_id = mid;
}
std::size_t ConstraintSystem::append_occurrence_snapshot(std::uint64_t mutation_id) noexcept {
    if (!occurrence_persist_enabled())
        return 0; // AC2: soft zero cost
    if (occurrence_goals_.empty()) {
        // Issue #3512: production empty-live must not leave a prior mid's
        // persist log for steal rehydrate. Soft keeps the observe log.
        const bool hard = aura::compiler::typed_audit::production_defaults_active() ||
                          aura::compiler::typed_audit::get_strategy() ==
                              aura::compiler::typed_audit::AuditStrategy::Full;
        if (hard && !occurrence_persist_log_.empty())
            (void)clear_occurrence_persist_snapshot();
        return 0;
    }
    // Issue #3225: production seqlock around persist write so a concurrent
    // rehydrate can detect a torn copy (odd seq / gen change). Soft: no bump.
    aura::compiler::typed_audit::occurrence_persist_seq_begin_write();
    const auto mid = mutation_id != 0
                         ? mutation_id
                         : (active_mutation_id_ != 0 ? active_mutation_id_
                                                     : occurrence_goals_.back().source_mutation_id);
    const auto cap = occurrence_persist_cap();
    std::size_t written = 0;
    std::size_t truncated = 0;
    for (const auto& g : occurrence_goals_) {
        if (!g.var.valid())
            continue;
        if (occurrence_persist_log_.size() >= cap) {
            // Drop oldest (front) to make room — bounded side buffer.
            occurrence_persist_log_.erase(occurrence_persist_log_.begin());
            ++truncated;
        }
        OccurrencePersistEntry e;
        e.source_mutation_id = (g.source_mutation_id != 0) ? g.source_mutation_id : mid;
        e.var = g.var;
        e.refined = g.refined;
        e.predicate_cond_node = g.predicate_cond_node;
        e.stamp_epoch = g.epoch != 0 ? g.epoch : current_epoch_;
        occurrence_persist_log_.push_back(e);
        ++written;
    }
    if (metrics_) {
        auto* m = static_cast<struct CompilerMetrics*>(metrics_);
        if (written > 0)
            m->occurrence_persist_write_total.fetch_add(written, std::memory_order_relaxed);
        if (truncated > 0)
            m->occurrence_persist_trunc_total.fetch_add(truncated, std::memory_order_relaxed);
    }
    aura::compiler::typed_audit::occurrence_persist_seq_end_write();
    return written;
}
std::size_t
ConstraintSystem::rehydrate_occurrence_from_persist(std::uint64_t preferred_mid) noexcept {
    if (!occurrence_persist_enabled())
        return 0; // AC2
    // Issue #3193 / Issue #3232: nested abort / force-rollback hold. Concurrent
    // densify/steal must not mix persist into live CS while CoercionMap /
    // persist / TypeLinearCommitProof are being cleared. Nested in_flight
    // count keeps the block until the last abort end. Soft never arms
    // the hold (in_flight==0 → one acquire load, no skip).
    if (aura::compiler::typed_audit::abort_authority_blocks_rehydrate())
        return 0;
    // Issue #3281: mid-bound abort authority — a densify/steal rehydrate
    // for the SAME mid that has an outstanding abort-restore must refuse to
    // freeze a green proof / leave residual map entries (AC1). The
    // #3193/#3232 face above is process-wide (blocks ANY mid during ANY
    // abort); this adds the mid key so a rehydrate that starts after the
    // process face dropped but while the mid-bound slot is still held
    // (abort restore completing / interleave) refuses. Soft: slot never
    // armed → outstanding returns 0 → one extra relaxed load only.
    {
        const auto join_mid = aura::compiler::typed_audit::join_audit_and_se_mid(preferred_mid);
        if (aura::compiler::typed_audit::mid_abort_authority_outstanding(join_mid))
            return 0;
    }
    if (!occurrence_goals_.empty())
        return 0; // live table still authoritative
    if (occurrence_persist_log_.empty())
        return 0;
    // Issue #3225: seqlock read. Production: odd seq or gen change mid-copy
    // is a torn persist vs concurrent outermost write → miss (empty goals,
    // reject via existing empty-after-fence). Soft: skip seq (no structural
    // change). Quiet (disabled) already returned.
    const bool hard = aura::compiler::typed_audit::occurrence_persist_seq_hard();
    std::uint64_t g0 = 0;
    if (hard) {
        g0 = aura::compiler::typed_audit::g_occurrence_persist_seq.load(std::memory_order_acquire);
        if (g0 & 1ull) {
            if (metrics_) {
                auto* m = static_cast<struct CompilerMetrics*>(metrics_);
                m->occurrence_persist_rehydrate_miss_total.fetch_add(1, std::memory_order_relaxed);
            }
            aura::compiler::typed_audit::note_occurrence_empty_after_fence(true);
            (void)aura::compiler::typed_audit::invalidate_fast_path_on_rehydrate_miss();
            return 0;
        }
    }
    // Resolve which mid to rehydrate: preferred, else most-recent entry's mid.
    std::uint64_t mid = preferred_mid;
    if (mid == 0)
        mid = occurrence_persist_log_.back().source_mutation_id;
    std::vector<OccurrencePersistEntry> snap;
    const auto cap = occurrence_persist_cap();
    for (const auto& e : occurrence_persist_log_) {
        if (mid != 0 && e.source_mutation_id != mid && preferred_mid != 0)
            continue;
        // When preferred_mid==0 we rehydrate only the latest mid's entries
        // (first pass resolves mid from back; filter rest).
        if (preferred_mid == 0 && e.source_mutation_id != mid)
            continue;
        if (!e.var.valid())
            continue;
        if (snap.size() >= cap)
            break;
        snap.push_back(e);
    }
    if (hard) {
        const auto g1 =
            aura::compiler::typed_audit::g_occurrence_persist_seq.load(std::memory_order_acquire);
        if (g0 != g1) {
            if (metrics_) {
                auto* m = static_cast<struct CompilerMetrics*>(metrics_);
                m->occurrence_persist_rehydrate_miss_total.fetch_add(1, std::memory_order_relaxed);
            }
            aura::compiler::typed_audit::note_occurrence_empty_after_fence(true);
            (void)aura::compiler::typed_audit::invalidate_fast_path_on_rehydrate_miss();
            return 0;
        }
    }
    std::size_t n = 0;
    for (const auto& e : snap) {
        if (occurrence_goals_.size() >= cap) {
            if (metrics_) {
                auto* m = static_cast<struct CompilerMetrics*>(metrics_);
                m->occurrence_persist_trunc_total.fetch_add(1, std::memory_order_relaxed);
            }
            break;
        }
        // epoch=0 sentinel: never immediately pruned by current epoch fence.
        note_occurrence_goal(e.var, e.refined, e.predicate_cond_node, e.source_mutation_id,
                             /*epoch=*/0);
        ++n;
    }
    if (n > 0 && metrics_) {
        auto* m = static_cast<struct CompilerMetrics*>(metrics_);
        m->occurrence_rehydrate_total.fetch_add(n, std::memory_order_relaxed);
    }
    return n;
}
std::size_t ConstraintSystem::discard_provisional_occurrence_goals() noexcept {
    const auto dropped = occurrence_goals_.size();
    if (dropped == 0)
        return 0;
    occurrence_goals_.clear();
    // Restore last durable persist snapshot (if any). Empty persist
    // (Soft / first mutate fail) leaves live table empty.
    (void)rehydrate_occurrence_from_persist(0);
    return dropped;
}
// Issue #3170: clear the long-lived occurrence persist buffer (live
// occurrence_goals_ untouched). Called on abort / nested / force-rollback
// paths and when the outermost-success fingerprint guard rejects the
// staged snapshot (mismatch → treat as abort, I4 from 2026-08 type-
// system review — 半解不得出厂). Quiet path (no buffer entries) → 0.
std::size_t ConstraintSystem::clear_occurrence_persist_snapshot() noexcept {
    const auto dropped = occurrence_persist_log_.size();
    if (dropped == 0)
        return 0;
    occurrence_persist_log_.clear();
    return dropped;
}
void ConstraintSystem::mark_let_poly_dirty(TypeId var) {
    // Issue #1617: Let-Poly free / instantiation vars need
    // re-generalization priority in solve_delta + reverify.
    note_touched_var(var);
    const auto rep = union_find_rep_index(var);
    if (rep == UINT32_MAX)
        return;
    if (let_poly_dirty_roots_.insert(rep).second) {
        if (metrics_) {
            auto* m = static_cast<struct CompilerMetrics*>(metrics_);
            m->let_poly_dirty_roots_tracked_total.fetch_add(1, std::memory_order_relaxed);
        }
    }
}
std::size_t ConstraintSystem::effective_reverify_limit() const noexcept {
    // Issue #2146: test-only pin for truncation drain ACs.
    if (force_reverify_limit_ > 0)
        return std::min(force_reverify_limit_, kReverifyCleanScanMax);
    // Issue #1617 / #1871 / #2146: adaptive clean-reverify budget.
    //   effective = clamp(base_256 + k1*dirty + k2*occ + k3*let_poly
    //                            + k4*pending + k5*touched,
    //                     256, kReverifyCleanScanMax=4096)
    // Occurrence / let-poly inflate first so priority scan order stays hot.
    // reverify_adaptive_adjustments_total is bumped by the caller when
    // the returned limit exceeds base.
    const std::size_t impact = dirty_count_ * 8 + touched_roots_.size() * 4 +
                               occurrence_priority_roots_.size() * ::aura::scale::kBits16 +
                               let_poly_dirty_roots_.size() * 12 +
                               pending_full_solve_roots_.size() * 8;
    const std::size_t scaled = std::max(kReverifyCleanScanLimit, impact);
    return std::min(scaled, kReverifyCleanScanMax);
}
void ConstraintSystem::update_blame_chain_completeness_rate() noexcept {
    // Issue #1873: 0–100 rate = rich_complete / (rich_complete + incomplete).
    if (!metrics_)
        return;
    auto* m = static_cast<struct CompilerMetrics*>(metrics_);
    const auto rich = m->constraint_blame_chain_rich_complete_total.load(std::memory_order_relaxed);
    const auto incomplete = m->cross_delta_blame_incomplete_total.load(std::memory_order_relaxed);
    const auto denom = rich + incomplete;
    const std::uint64_t rate = denom > 0 ? (rich * 100u) / denom : 0;
    m->blame_chain_completeness_rate.store(rate, std::memory_order_relaxed);
}
void ConstraintSystem::record_cross_delta_blame_hit() {
    // Issue #1529 / #1873 / #2024: build a dumpable blame chain from stamped
    // delta constraints + active occurrence context, then bump
    // complete / incomplete / length metrics. Truncation and missing
    // provenance still leave a partial chain (never empty when any
    // context is available). Issue #2024: stitch retained mutation /
    // predicate from clear_blame_context for dirty-cascade continuity.
    const std::uint64_t eff_mut =
        active_mutation_id_ != 0 ? active_mutation_id_ : retained_mutation_id_;
    const std::uint32_t eff_pred = active_predicate_cond_node_ != 0 ? active_predicate_cond_node_
                                                                    : retained_predicate_cond_node_;
    last_blame_chain_ = {};
    last_blame_chain_.root_mutation_id = eff_mut;
    last_blame_chain_.truncated_reverify = last_reverify_truncated_;
    last_blame_chain_.unscanned_constraint_count = last_reverify_unscanned_;
    auto push_frame = [&](std::uint64_t mut, std::uint32_t pred, std::uint32_t node,
                          std::uint32_t cidx, std::uint8_t kind) {
        DeltaBlameFrame f;
        f.source_mutation_id = mut;
        f.predicate_cond_node = pred;
        f.affected_node = node;
        f.constraint_index = cidx;
        f.kind = kind;
        last_blame_chain_.frames.push_back(f);
        // Issue #1873: count frames that still lack the full triple
        // after context fill-in (partial chain observability).
        if (mut == 0 || pred == 0 || node == 0)
            ++last_blame_chain_.missing_provenance_frames;
    };
    // Prefer dirty constraints that already carry provenance.
    for (std::size_t i = 0; i < constraints_.size(); ++i) {
        const auto& c = constraints_[i];
        const bool dirty = i < constraint_dirty_.size() && constraint_dirty_[i];
        const bool has_prov =
            c.source_mutation_id != 0 || c.predicate_cond_node != 0 || c.affected_node != 0;
        if (!dirty && !has_prov)
            continue;
        if (!has_prov && eff_mut == 0)
            continue;
        push_frame(c.source_mutation_id != 0 ? c.source_mutation_id : eff_mut,
                   c.predicate_cond_node != 0 ? c.predicate_cond_node : eff_pred,
                   c.affected_node != 0 ? c.affected_node : active_affected_node_,
                   static_cast<std::uint32_t>(i), static_cast<std::uint8_t>(c.kind));
    }
    // Explicit affected NodeId sequence (from infer_flat_partial).
    for (auto nid : blame_affected_nodes_) {
        push_frame(eff_mut, eff_pred, nid, UINT32_MAX, 0);
    }
    // Fallback single frame so unit tests with only active_mutation_id
    // still produce a dumpable chain.
    if (last_blame_chain_.frames.empty() && eff_mut != 0) {
        push_frame(eff_mut, eff_pred, active_affected_node_, UINT32_MAX, 0);
    }
    // Issue #1873: even with zero active context, leave a synthetic
    // partial frame so truncation / conflict is never a silent empty chain.
    if (last_blame_chain_.frames.empty()) {
        push_frame(0, eff_pred, active_affected_node_, UINT32_MAX, 0);
        last_blame_chain_.partial = true;
    }
    bool has_mut = last_blame_chain_.root_mutation_id != 0;
    bool has_pred = false;
    bool has_node = false;
    for (const auto& f : last_blame_chain_.frames) {
        if (f.source_mutation_id != 0)
            has_mut = true;
        if (f.predicate_cond_node != 0)
            has_pred = true;
        if (f.affected_node != 0)
            has_node = true;
    }
    // Rich AC: mutation_id + predicate + affected NodeId sequence.
    last_blame_chain_.complete = has_mut && has_pred && has_node;
    // Issue #1873: partial when missing triple, truncated, or missing frames.
    last_blame_chain_.partial = !last_blame_chain_.complete || last_reverify_truncated_ ||
                                last_blame_chain_.missing_provenance_frames > 0;
    if (!metrics_)
        return;
    auto* m = static_cast<struct CompilerMetrics*>(metrics_);
    const auto len = last_blame_chain_.frames.size();
    m->constraint_blame_chain_length_total.fetch_add(len, std::memory_order_relaxed);
    m->type_incremental_blame_chain_length_total.fetch_add(len, std::memory_order_relaxed);
    if (last_reverify_truncated_) {
        m->reverify_truncation_partial_blame_total.fetch_add(1, std::memory_order_relaxed);
    }
    if (eff_mut == 0) {
        m->constraint_stale_blame_invalidation_total.fetch_add(1, std::memory_order_relaxed);
        m->cross_delta_blame_incomplete_total.fetch_add(1, std::memory_order_relaxed);
        // Issue #1924: conflict without mutation stamp is a propagation miss.
        m->blame_propagation_miss_total.fetch_add(1, std::memory_order_relaxed);
        update_blame_chain_completeness_rate();
        return;
    }
    // Legacy complete: effective mutation id set (preserves #745 / #690 ACs;
    // #2024 includes retained cross-delta continuity).
    m->constraint_blame_chain_complete_total.fetch_add(1, std::memory_order_relaxed);
    m->type_incremental_cross_delta_blame_complete_total.fetch_add(1, std::memory_order_relaxed);
    // Issue #1873: rich_complete only when is_complete() (triple present
    // AND not partial/truncated). Otherwise incomplete — drives
    // blame_chain_completeness_rate and lowers incomplete under better
    // stamping.
    if (last_blame_chain_.is_complete()) {
        m->constraint_blame_chain_rich_complete_total.fetch_add(1, std::memory_order_relaxed);
        // Issue #1924: AC metric alias for end-to-end complete dumps.
        m->blame_chain_complete_total.fetch_add(1, std::memory_order_relaxed);
    } else {
        m->cross_delta_blame_incomplete_total.fetch_add(1, std::memory_order_relaxed);
        m->blame_propagation_miss_total.fetch_add(1, std::memory_order_relaxed);
    }
    (void)has_pred;
    (void)has_node;
    update_blame_chain_completeness_rate();
}
void ConstraintSystem::record_truncated_partial_blame(std::size_t scanned, std::size_t candidates) {
    // Issue #1873: reverify hit the scan cap without a hard CONFLICT.
    // Still append a dumpable partial chain so AI self-repair can see
    // what was scanned vs left unscanned.
    last_reverify_truncated_ = true;
    // Issue #2939: dep-closure collection-cap can fill `candidates` exactly
    // to scan_limit so candidates-scanned==0 while frontier/pending residual
    // was already recorded in last_reverify_unscanned_. Do not clobber that.
    const auto ordered_residual = candidates > scanned ? candidates - scanned : 0;
    if (ordered_residual > last_reverify_unscanned_)
        last_reverify_unscanned_ = ordered_residual;
    if (last_reverify_unscanned_ == 0)
        last_reverify_unscanned_ = 1; // truncated always surfaces residual signal
    last_blame_chain_ = {};
    last_blame_chain_.root_mutation_id = active_mutation_id_;
    last_blame_chain_.partial = true;
    last_blame_chain_.truncated_reverify = true;
    last_blame_chain_.unscanned_constraint_count = last_reverify_unscanned_;
    last_blame_chain_.complete = false;
    DeltaBlameFrame f;
    f.source_mutation_id = active_mutation_id_;
    f.predicate_cond_node = active_predicate_cond_node_;
    f.affected_node = active_affected_node_;
    f.constraint_index = UINT32_MAX;
    f.kind = 0;
    last_blame_chain_.frames.push_back(f);
    if (f.source_mutation_id == 0 || f.predicate_cond_node == 0 || f.affected_node == 0)
        last_blame_chain_.missing_provenance_frames = 1;
    // Affected sequence still useful under truncation.
    for (auto nid : blame_affected_nodes_) {
        DeltaBlameFrame af;
        af.source_mutation_id = active_mutation_id_;
        af.predicate_cond_node = active_predicate_cond_node_;
        af.affected_node = nid;
        af.constraint_index = UINT32_MAX;
        last_blame_chain_.frames.push_back(af);
    }
    // Issue #1877: if a recent MacroIntroduced hygiene→provenance stamp
    // exists, append a hygiene frame so truncated reverify remains
    // traceable across hygiene gates (AI self-modify multi-tenant).
    // Prefer process-wide tracker; fall back to CompilerMetrics mirror
    // (always shared via set_metrics pointer across module boundaries).
    {
        std::uint32_t hy_node = 0;
        std::uint64_t hy_mut = 0;
        const auto& hs = aura::core::provenance::g_provenance_tracker().last_hygiene;
        if (hs.node_id != 0) {
            hy_node = hs.node_id;
            hy_mut = hs.source_mutation_id;
        } else if (metrics_) {
            auto* mm = static_cast<struct CompilerMetrics*>(metrics_);
            hy_node = mm->last_hygiene_blame_node;
            hy_mut = mm->last_hygiene_blame_mutation;
        }
        if (hy_node != 0) {
            if (hy_mut == 0)
                hy_mut = active_mutation_id_;
            last_blame_chain_.append_hygiene_frame(hy_node, hy_mut);
        }
    }
    if (!metrics_)
        return;
    auto* m = static_cast<struct CompilerMetrics*>(metrics_);
    m->reverify_truncation_partial_blame_total.fetch_add(1, std::memory_order_relaxed);
    m->constraint_blame_chain_length_total.fetch_add(last_blame_chain_.frames.size(),
                                                     std::memory_order_relaxed);
    // Truncation is incomplete by definition for rich completeness rate.
    m->cross_delta_blame_incomplete_total.fetch_add(1, std::memory_order_relaxed);
    if (last_blame_chain_.hygiene_frame_count > 0)
        m->blame_hygiene_frames_total.fetch_add(last_blame_chain_.hygiene_frame_count,
                                                std::memory_order_relaxed);
    update_blame_chain_completeness_rate();
}
void ConstraintSystem::append_hygiene_blame_frame(std::uint32_t node_id,
                                                  std::uint64_t mutation_id) {
    // Issue #1877: explicit hygiene frame for mutate gate / tests.
    if (mutation_id == 0)
        mutation_id = active_mutation_id_;
    if (last_blame_chain_.root_mutation_id == 0)
        last_blame_chain_.root_mutation_id = mutation_id;
    last_blame_chain_.append_hygiene_frame(node_id, mutation_id);
    if (!metrics_)
        return;
    auto* m = static_cast<struct CompilerMetrics*>(metrics_);
    m->blame_hygiene_frames_total.fetch_add(1, std::memory_order_relaxed);
    m->constraint_blame_chain_length_total.fetch_add(1, std::memory_order_relaxed);
}
int ConstraintSystem::constraint_reverify_priority(std::size_t idx) const {
    if (idx >= constraints_.size())
        return 0;
    const auto& c = constraints_[idx];
    int pri = 0;
    auto score_var = [&](TypeId id) {
        if (!id.valid())
            return;
        if (reg_.is_var(id)) {
            const auto raw_rep = union_find_rep_index(id);
            if (raw_rep != UINT32_MAX) {
                if (occurrence_priority_roots_.count(raw_rep) > 0)
                    pri = std::max(pri, 4);
                else if (let_poly_dirty_roots_.count(raw_rep) > 0)
                    pri = std::max(pri, 3); // Issue #1617: Let-Poly priority
                else if (touched_roots_.count(raw_rep) > 0)
                    pri = std::max(pri, 1);
                auto it = var_to_constraints_.find(raw_rep);
                if (it != var_to_constraints_.end()) {
                    const auto deg = static_cast<int>(std::min<std::size_t>(it->second.size(), 8));
                    pri += deg;
                }
            }
        }
        const auto norm = const_cast<ConstraintSystem*>(this)->find(id);
        if (!reg_.is_var(norm))
            return;
        const auto rep = union_find_rep_index(norm);
        if (rep == UINT32_MAX)
            return;
        if (occurrence_priority_roots_.count(rep) > 0)
            pri = std::max(pri, 4);
        else if (let_poly_dirty_roots_.count(rep) > 0)
            pri = std::max(pri, 3);
        else if (touched_roots_.count(rep) > 0)
            pri = std::max(pri, 1);
    };
    score_var(c.lhs);
    score_var(c.rhs);
    return pri;
}
bool ConstraintSystem::constraint_references_touched(const Constraint& c) const {
    auto refs_touched = [&](TypeId id) {
        if (!id.valid())
            return false;
        const auto norm = const_cast<ConstraintSystem*>(this)->find(id);
        if (!reg_.is_var(norm))
            return false;
        const auto rep = const_cast<ConstraintSystem*>(this)->find_var(norm);
        if (!reg_.is_var(rep))
            return false;
        return touched_roots_.count(rep.index) > 0;
    };
    return refs_touched(c.lhs) || refs_touched(c.rhs);
}
std::unordered_set<std::size_t> ConstraintSystem::collect_reverify_closure(std::size_t scan_limit) {
    std::unordered_set<std::size_t> to_check;
    to_check.reserve(std::min(scan_limit, static_cast<std::size_t>(::aura::scale::kBits64)));
    std::vector<std::uint32_t> frontier;
    frontier.reserve(touched_roots_.size() + occurrence_priority_roots_.size() +
                     let_poly_dirty_roots_.size() + pending_full_solve_roots_.size());
    std::unordered_set<std::uint32_t> roots_seen;
    auto seed_root = [&](std::uint32_t root) {
        if (roots_seen.insert(root).second)
            frontier.push_back(root);
    };
    for (auto root : touched_roots_)
        seed_root(root);
    // Issue #745: Occurrence-narrowed roots always seed the closure.
    for (auto root : occurrence_priority_roots_)
        seed_root(root);
    // Issue #1617: Let-Poly dirty roots force re-generalize checks.
    for (auto root : let_poly_dirty_roots_)
        seed_root(root);
    // Issue #2939 / #2146: pending residual must re-enter the closure seed
    // (was previously only used for limit scaling, not collection).
    for (auto root : pending_full_solve_roots_)
        seed_root(root);
    std::size_t closure_nodes = 0;
    std::size_t closure_edges = 0;
    bool closure_cap_hit = false;
    std::size_t fi = 0;
    auto enqueue_residual_frontier = [&](std::size_t from_i, std::uint32_t mid_root,
                                         bool include_mid) {
        // Residual roots must enter pending_full_solve — no silent starve (AC2).
        if (include_mid)
            pending_full_solve_roots_.insert(mid_root);
        for (std::size_t j = from_i; j < frontier.size(); ++j)
            pending_full_solve_roots_.insert(frontier[j]);
    };
    while (fi < frontier.size()) {
        if (to_check.size() >= scan_limit) {
            closure_cap_hit = true;
            enqueue_residual_frontier(fi, /*mid=*/0, /*include_mid=*/false);
            break;
        }
        const auto root = frontier[fi++];
        ++closure_nodes;
        auto it = var_to_constraints_.find(root);
        if (it == var_to_constraints_.end()) {
            // Issue #4251: a reverse-map miss is NOT an empty closure node.
            // Densify/steal remount (or a UF merge that retargeted the map
            // under r1 while a pending seed still named r2) can leave a live
            // constraint unindexed for this rep. The bare `continue` reported
            // that as a clean closure, so a later local / empty-dirty
            // solve_delta could return SOLVED without ever rechecking the
            // unmapped constraint — production truncated-BFS escalate
            // (#3511/#3557) never fired because a miss is not a cap hit.
            // Production/Full therefore takes the same fail-closed arm as a
            // cap hit: keep the rep as residual pending and latch truncation
            // so escalate_if_production full-solves (or the #3190/#3031 drain
            // rejects) instead of stamping green. Soft/Off keeps the
            // zero-cost observe-only continue.
            const bool hard_miss = aura::compiler::typed_audit::production_defaults_active() ||
                                   aura::compiler::typed_audit::get_strategy() ==
                                       aura::compiler::typed_audit::AuditStrategy::Full;
            if (hard_miss) {
                // Issue #4251 narrowing: the fail-closed arm applies only to a
                // rep that actually OWNS a constraint in the forward store —
                // the live-but-unindexed case the issue targets (densify/steal
                // remount, or a UF merge that retargeted the map under r1 while
                // a seed still named r2). A rep that owns no constraint is a
                // legitimately EMPTY closure node (the common touched/pending
                // root with no dirty constraint); latching truncation there
                // poisoned every later production commit_readiness with
                // AdmissionRejected: security-schedule:commit-not-ready.
                bool owns_constraint = false;
                for (const auto& c : constraints_) {
                    if (c.lhs.valid() && reg_.is_var(c.lhs) &&
                        union_find_rep_index(c.lhs) == root) {
                        owns_constraint = true;
                        break;
                    }
                    if (c.rhs.valid() && reg_.is_var(c.rhs) &&
                        union_find_rep_index(c.rhs) == root) {
                        owns_constraint = true;
                        break;
                    }
                }
                if (owns_constraint) {
                    pending_full_solve_roots_.insert(root);
                    last_reverify_truncated_ = true;
                    if (last_reverify_unscanned_ == 0)
                        last_reverify_unscanned_ = 1;
                }
            }
            continue;
        }
        bool mid_root_cap = false;
        for (auto idx : it->second) {
            ++closure_edges;
            if (idx >= constraints_.size())
                continue;
            // Dirty constraints already solved on the worklist pass — skip.
            if (idx < constraint_dirty_.size() && constraint_dirty_[idx])
                continue;
            if (!to_check.insert(idx).second)
                continue; // already in closure
            // Expand UF reps of constraint endpoints into the frontier.
            auto expand_endpoint = [&](TypeId id) {
                if (!id.valid() || !reg_.is_var(id))
                    return;
                const auto rep = union_find_rep_index(id);
                if (rep != UINT32_MAX && roots_seen.insert(rep).second)
                    frontier.push_back(rep);
            };
            expand_endpoint(constraints_[idx].lhs);
            expand_endpoint(constraints_[idx].rhs);
            if (to_check.size() >= scan_limit) {
                closure_cap_hit = true;
                mid_root_cap = true;
                break;
            }
        }
        if (closure_cap_hit) {
            enqueue_residual_frontier(fi, root, mid_root_cap);
            break;
        }
    }
    // Issue #1873 / #2939: cap hit is truncation for blame + anti-starve.
    const bool truncated = closure_cap_hit;
    if (truncated) {
        last_reverify_truncated_ = true;
        // Unscanned: remaining frontier + at least 1 when pending residual.
        last_reverify_unscanned_ = frontier.size() > fi ? frontier.size() - fi : 0;
        if (last_reverify_unscanned_ == 0)
            last_reverify_unscanned_ = std::max<std::size_t>(1, pending_full_solve_roots_.size());
    }
    if (metrics_) {
        auto* m = static_cast<struct CompilerMetrics*>(metrics_);
        m->delta_conflict_reverify_total.fetch_add(1, std::memory_order_relaxed);
        // Issue #2146: last limit + lifetime truncate counters for Agents.
        m->solve_delta_reverify_limit_used.store(static_cast<std::uint64_t>(scan_limit),
                                                 std::memory_order_relaxed);
        // Issue #2939: dep-closure observability (additive).
        m->delta_reverify_closure_nodes_total.fetch_add(closure_nodes, std::memory_order_relaxed);
        m->delta_reverify_closure_edges_total.fetch_add(closure_edges, std::memory_order_relaxed);
        if (closure_cap_hit) {
            m->delta_reverify_closure_cap_hit_total.fetch_add(1, std::memory_order_relaxed);
        }
        // Issue #1871: count adaptive budget growth above the base
        // kReverifyCleanScanLimit (dirty/touched/pending-driven).
        if (scan_limit > kReverifyCleanScanLimit) {
            m->reverify_adaptive_adjustments_total.fetch_add(1, std::memory_order_relaxed);
        }
        if (truncated) {
            m->reverify_truncated_total.fetch_add(1, std::memory_order_relaxed);
            m->solve_delta_reverify_truncated_total.fetch_add(1, std::memory_order_relaxed);
            if (aura_evaluator_mutation_boundary_depth() > 0) {
                m->type_incremental_reverify_truncated_under_guard_total.fetch_add(
                    1, std::memory_order_relaxed);
            }
        }
        if (!let_poly_dirty_roots_.empty()) {
            m->let_poly_regeneralize_check_total.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (!truncated && to_check.size() > kReverifyCleanScanLimit && metrics_) {
        auto* m = static_cast<struct CompilerMetrics*>(metrics_);
        m->constraint_reverify_timeout_prevented_total.fetch_add(1, std::memory_order_relaxed);
    }
    return to_check;
}
bool ConstraintSystem::reverify_clean_constraints_for_touched() {
    // Issue #2939: empty seeds (incl. pending) → zero cost.
    if (touched_roots_.empty() && occurrence_priority_roots_.empty() &&
        let_poly_dirty_roots_.empty() && pending_full_solve_roots_.empty())
        return true;
    // Issue #1873: reset truncation markers for this reverify pass.
    last_reverify_truncated_ = false;
    last_reverify_unscanned_ = 0;
    const bool saved_record = delta_record_mode_;
    delta_record_mode_ = false;
    const auto scan_limit = effective_reverify_limit();
    last_reverify_limit_used_ = scan_limit; // Issue #2146 Agent surface
    // Issue #2939: bounded dependency closure over var_to_constraints_ +
    // UF reps — not an unbounded collect of all clean constraints on seeds
    // that can explode under dense AI mutate and force anti-starve full solve.
    // Seed = touched ∪ occurrence ∪ let-poly ∪ pending_full_solve.
    // BFS expands constraint→endpoint-rep edges; hard cap = scan_limit.
    // Cap hit → remaining frontier roots enter pending_full_solve (no silent drop).
    auto to_check = collect_reverify_closure(scan_limit);
    // Closure-cap flag. collect_reverify_closure writes it onto
    // last_reverify_truncated_ (cleared just above) and later passes may
    // change that member; this local stays the cap result.
    const bool truncated = last_reverify_truncated_;
    std::vector<std::pair<int, std::size_t>> ordered;
    ordered.reserve(to_check.size());
    for (auto idx : to_check)
        ordered.emplace_back(constraint_reverify_priority(idx), idx);
    std::sort(ordered.begin(), ordered.end(),
              [](const auto& a, const auto& b) { return a.first > b.first; });
    auto refs_let_poly = [&](const Constraint& c) {
        auto check = [&](TypeId id) {
            if (!id.valid() || !reg_.is_var(id))
                return false;
            const auto rep = union_find_rep_index(id);
            return rep != UINT32_MAX && let_poly_dirty_roots_.count(rep) > 0;
        };
        return check(c.lhs) || check(c.rhs);
    };
    auto reverify_one = [&](int pri, std::size_t idx) -> bool {
        const auto& c = constraints_[idx];
        if (pri >= 4 && metrics_) {
            auto* m = static_cast<struct CompilerMetrics*>(metrics_);
            m->constraint_reverify_narrow_hits_total.fetch_add(1, std::memory_order_relaxed);
        }
        // Issue #1617: count clean reverify on Let-Poly dirty roots.
        if (metrics_ && refs_let_poly(c)) {
            auto* m = static_cast<struct CompilerMetrics*>(metrics_);
            m->let_poly_priority_reverify_hits_total.fetch_add(1, std::memory_order_relaxed);
        }
        bool ok = false;
        // Issue #2195 / #2607: SUBTYPE / INSTANCE reverify.
        if (c.kind == Constraint::EQUAL)
            ok = unify(c.lhs, c.rhs);
        else if (c.kind == Constraint::SUBTYPE)
            ok = consistent_subtype(c.lhs, c.rhs);
        else if (c.kind == Constraint::INSTANCE) {
            bool depth_capped = false;
            ok = consistent_instance(c.lhs, c.rhs, 0, &depth_capped);
            // Issue #4102: depth cap is not CONFLICT. Production/Full
            // must not look solved — record both endpoint reps and
            // latch truncation so solve_delta escalates. Soft/Off
            // returns true with no pending insert (one hard load).
            if (ok && depth_capped) {
                const bool hard = aura::compiler::typed_audit::production_defaults_active() ||
                                  aura::compiler::typed_audit::get_strategy() ==
                                      aura::compiler::typed_audit::AuditStrategy::Full;
                if (hard) {
                    auto note = [&](aura::core::TypeId id) {
                        if (!id.valid() || !reg_.is_var(id))
                            return;
                        const auto rep = union_find_rep_index(id);
                        if (rep != UINT32_MAX)
                            pending_full_solve_roots_.insert(rep);
                    };
                    note(c.lhs);
                    note(c.rhs);
                    last_reverify_truncated_ = true;
                    if (last_reverify_unscanned_ == 0)
                        last_reverify_unscanned_ = 1;
                }
                return true;
            }
        } else
            ok = consistent_unify(c.lhs, c.rhs);
        if (!ok) {
            if (metrics_) {
                auto* m = static_cast<struct CompilerMetrics*>(metrics_);
                m->delta_conflict_detected_total.fetch_add(1, std::memory_order_relaxed);
                if (c.kind == Constraint::SUBTYPE)
                    m->subtype_goal_conflict_total.fetch_add(1, std::memory_order_relaxed);
                if (c.kind == Constraint::INSTANCE)
                    m->instance_goal_conflict_total.fetch_add(1, std::memory_order_relaxed);
            }
            record_cross_delta_blame_hit();
            return false;
        }
        return true;
    };
    std::size_t scanned = 0;
    std::unordered_set<std::size_t> scanned_set;
    for (const auto& [pri, idx] : ordered) {
        if (scanned >= scan_limit)
            break;
        ++scanned;
        scanned_set.insert(idx);
        if (!reverify_one(pri, idx)) {
            delta_record_mode_ = saved_record;
            return false;
        }
    }
    // Issue #2356 / #1617: truncated reverify one-shot expand for
    // occurrence / let-poly priority roots. When the adaptive scan hits
    // the cap AND priority roots are non-empty, run exactly one expanded
    // pass over remaining high-pri constraints only:
    //   expand_limit = min(kReverifyCleanScanMax, max(limit*2, limit+|priority|))
    // AC2: empty priority roots → this path never taken (zero cost).
    // AC3: at most one expand per reverify/solve_delta (no loop).
    // Production TIMEOUT full-solve escalation (#2277) remains the final
    // backstop for still-truncated residual (pending_full_solve_roots_).
    if (truncated && (!let_poly_dirty_roots_.empty() || !occurrence_priority_roots_.empty())) {
        const std::size_t priority_n =
            occurrence_priority_roots_.size() + let_poly_dirty_roots_.size();
        const std::size_t expand_limit =
            std::min(kReverifyCleanScanMax, std::max(scan_limit * 2, scan_limit + priority_n));
        // Budget for the expand pass: additional scans beyond the first pass.
        const std::size_t expand_budget =
            expand_limit > scanned ? expand_limit - scanned : expand_limit;
        if (metrics_) {
            auto* m = static_cast<struct CompilerMetrics*>(metrics_);
            // #2356 primary counter (once per expand).
            m->delta_reverify_expand_total.fetch_add(1, std::memory_order_relaxed);
            // #1617 lineage: keep let-poly truncation fallback metric.
            m->let_poly_truncation_fallback_total.fetch_add(1, std::memory_order_relaxed);
        }
        std::size_t expand_n = 0;
        for (const auto& [pri, idx] : ordered) {
            if (scanned_set.count(idx) > 0)
                continue;
            // Only force remaining high-priority (occurrence / Let-Poly).
            if (pri < 3)
                continue;
            if (expand_n >= expand_budget)
                break;
            ++expand_n;
            if (!reverify_one(pri, idx)) {
                delta_record_mode_ = saved_record;
                return false;
            }
            scanned_set.insert(idx); // Issue #2146: avoid double-queue as pending
        }
        // Refresh unscanned after expand; clear truncated only if nothing
        // left in ordered AND no pending residual (#2939 collection-cap).
        last_reverify_unscanned_ =
            ordered.size() > scanned_set.size() ? ordered.size() - scanned_set.size() : 0;
        if (last_reverify_unscanned_ == 0 && pending_full_solve_roots_.empty())
            last_reverify_truncated_ = false;
        else if (last_reverify_unscanned_ == 0 && !pending_full_solve_roots_.empty())
            last_reverify_unscanned_ = std::max<std::size_t>(1, pending_full_solve_roots_.size());
        // AC3: do not re-enter expand — single if-block, no loop.
    }
    // Issue #2146 Phase B: on truncation, merge unscanned clean candidates'
    // Union-Find roots into pending_full_solve_roots_ so the next solve_delta
    // drains residual (no silent drop / starvation). Do not wholesale-clear.
    if (truncated) {
        std::size_t pending_added = 0;
        auto note_pending_from_constraint = [&](const Constraint& c) {
            auto note = [&](TypeId id) {
                if (!id.valid() || !reg_.is_var(id))
                    return;
                const auto rep = union_find_rep_index(id);
                if (rep != UINT32_MAX && pending_full_solve_roots_.insert(rep).second)
                    ++pending_added;
            };
            note(c.lhs);
            note(c.rhs);
        };
        for (const auto& [pri, idx] : ordered) {
            (void)pri;
            if (scanned_set.count(idx) > 0)
                continue;
            if (idx < constraints_.size())
                note_pending_from_constraint(constraints_[idx]);
        }
        // Refresh unscanned: prefer remaining ordered (scan-pass residual);
        // Issue #2939: collection-cap can leave ordered fully scanned while
        // frontier/pending still holds residual roots — force non-zero
        // unscanned so Agents see the cap (#2146 AC2 unscanned > 0).
        const auto ordered_residual =
            ordered.size() > scanned_set.size() ? ordered.size() - scanned_set.size() : 0;
        if (ordered_residual > 0)
            last_reverify_unscanned_ = ordered_residual;
        if (last_reverify_unscanned_ == 0) {
            last_reverify_unscanned_ = std::max<std::size_t>(1, pending_full_solve_roots_.size());
        }
        if (metrics_) {
            auto* m = static_cast<struct CompilerMetrics*>(metrics_);
            m->solve_delta_pending_full_solve_roots_last.store(
                static_cast<std::uint64_t>(pending_full_solve_roots_.size()),
                std::memory_order_relaxed);
            if (pending_added > 0) {
                m->solve_delta_pending_full_solve_enqueued_total.fetch_add(
                    pending_added, std::memory_order_relaxed);
            }
        }
    }
    // Issue #1873: truncated reverify with no hard CONFLICT still
    // leaves a partial blame trail (scanned vs unscanned) so AI
    // self-repair can observe the cap rather than a silent success.
    if (truncated) {
        record_truncated_partial_blame(scanned_set.size(), to_check.size());
    }
    // Issue #2146: always publish last pending size for Agent query.
    if (metrics_) {
        auto* m = static_cast<struct CompilerMetrics*>(metrics_);
        m->solve_delta_pending_full_solve_roots_last.store(
            static_cast<std::uint64_t>(pending_full_solve_roots_.size()),
            std::memory_order_relaxed);
        m->solve_delta_truncated_reverify_last.store(last_reverify_truncated_ ? 1 : 0,
                                                     std::memory_order_relaxed);
        m->solve_delta_unscanned_last.store(static_cast<std::uint64_t>(last_reverify_unscanned_),
                                            std::memory_order_relaxed);
    }
    delta_record_mode_ = saved_record;
    return true;
}
void ConstraintSystem::add_delta(Constraint c) {
    // Issue #1529: stamp active blame context when callers
    // (unit tests / synthesize) did not set provenance fields.
    if (c.source_mutation_id == 0)
        c.source_mutation_id = active_mutation_id_;
    if (c.predicate_cond_node == 0)
        c.predicate_cond_node = active_predicate_cond_node_;
    if (c.affected_node == 0)
        c.affected_node = active_affected_node_;
    // Issue #1873: still-missing provenance after stamp → warning
    // metric (degrade but keep partial chain on later conflict).
    if (metrics_ && c.source_mutation_id == 0 && c.predicate_cond_node == 0 &&
        c.affected_node == 0) {
        static_cast<struct CompilerMetrics*>(metrics_)
            ->blame_provenance_missing_warning_total.fetch_add(1, std::memory_order_relaxed);
    }
    const auto lhs = c.lhs;
    const auto rhs = c.rhs;
    if (delta_record_mode_) {
        if (lhs.valid() && reg_.is_var(lhs))
            note_touched_var(lhs);
        if (rhs.valid() && reg_.is_var(rhs))
            note_touched_var(rhs);
    }
    const auto new_idx = constraints_.size();
    constraints_.push_back(std::move(c));
    if (constraint_dirty_.size() <= new_idx)
        constraint_dirty_.resize(new_idx + 1, false);
    if (!constraint_dirty_[new_idx]) {
        constraint_dirty_[new_idx] = true;
        ++dirty_count_;
    }
    // Issue #409: also maintain the reverse map for
    // delta constraints. See add() above for rationale.
    if (lhs.valid()) {
        auto rep = find(lhs).index;
        var_to_constraints_[rep].push_back(new_idx);
    }
    if (rhs.valid()) {
        auto rep = find(rhs).index;
        var_to_constraints_[rep].push_back(new_idx);
    }
}
// Issue #4557: same Union-Find setup as fresh_var_named for a var a
// previous ConstraintSystem allocated (shared primitive env).
void ConstraintSystem::adopt_var(TypeId id, bool unnamed) {
    if (unnamed)
        ++fresh_counter_;
    // Issue #4598: one sparse slot. Do not resize parent_ to id.index.
    (void)uf_touch(id.index);
    if (first_free_var_ == 0 || id.index < first_free_var_)
        first_free_var_ = id.index;
}
TypeId ConstraintSystem::fresh_var() {
    return fresh_var_named("");
}
TypeId ConstraintSystem::fresh_var_named(std::string_view hint) {
    // Issue #79: if a hint is provided, use it (sanitized) as the var name
    // so error messages show the user's variable name. Otherwise fall back
    // to the auto-generated __t<N>.
    std::string name;
    if (!hint.empty()) {
        name.reserve(hint.size());
        for (char c : hint) {
            if (std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-')
                name.push_back(c);
            else
                name.push_back('_');
        }
    }
    if (name.empty())
        name = "__t" + std::to_string(fresh_counter_++);
    auto id = reg_.make_var(name);
    // Issue #4598: root slot in the sparse union-find. parent_ is the
    // test mirror only; sizing it to the global TypeId index made every
    // clear() walk the registry.
    (void)uf_touch(id.index);
    if (first_free_var_ == 0 || id.index < first_free_var_)
        first_free_var_ = id.index;
    if (fresh_log_)
        fresh_log_->push_back(id);
    return id;
}
// Find representative with path compression
std::int64_t find_rep(const std::vector<std::int64_t>& parent, std::int64_t idx) {
    while (idx >= 0 && static_cast<std::size_t>(idx) < parent.size() &&
           parent[static_cast<std::size_t>(idx)] >= 0 &&
           parent[static_cast<std::size_t>(idx)] != idx) {
        idx = parent[static_cast<std::size_t>(idx)];
    }
    return idx;
}
TypeId ConstraintSystem::find_var(TypeId id) {
    if (!reg_.is_var(id))
        return id;
    auto it = uf_sparse_.find(id.index);
    // Uninitialized variable — not yet used in any unification.
    if (it == uf_sparse_.end() || it->second.parent < 0)
        return TypeId{id.index, id.generation};
    auto root = static_cast<std::uint32_t>(it->second.parent);
    for (int guard = 0; guard < ::aura::scale::kOneMillion; ++guard) {
        auto rit = uf_sparse_.find(root);
        if (rit == uf_sparse_.end() || rit->second.parent < 0)
            break;
        const auto next = static_cast<std::uint32_t>(rit->second.parent);
        if (next == root)
            break;
        root = next;
    }
    // Compress path: make all nodes on the path point directly to root.
    auto q = id.index;
    for (int guard = 0; guard < ::aura::scale::kOneMillion; ++guard) {
        auto qit = uf_sparse_.find(q);
        if (qit == uf_sparse_.end() || qit->second.parent < 0)
            break;
        const auto next = static_cast<std::uint32_t>(qit->second.parent);
        if (next == q)
            break;
        qit->second.parent = static_cast<std::int64_t>(root);
        q = next;
    }
    auto bit = uf_sparse_.find(root);
    if (bit != uf_sparse_.end() && bit->second.binding.valid())
        return bit->second.binding;
    return TypeId{root, id.generation};
}
// Find with full type resolution (normalize via Union-Find)
TypeId ConstraintSystem::find(TypeId id) {
    if (reg_.is_var(id)) {
        auto it = uf_sparse_.find(id.index);
        if (it != uf_sparse_.end() && it->second.parent != -1) {
            auto found = find_var(id);
            if (found != id)
                return find(found);
            return found;
        }
    }
    // Recurse into compound types. Copy the payload first: a nested
    // register_* upgrades a ReadGuard and drops the shared lock, so the
    // FuncType* would dangle across find().
    if (auto* f = reg_.func_of(id)) {
        constexpr std::size_t kStack = 8;
        TypeId stack_args[kStack];
        const auto n = f->args.size();
        const bool variadic = f->variadic;
        const TypeId old_ret = f->ret;
        std::vector<TypeId> heap_args;
        const TypeId* old_args = nullptr;
        if (n <= kStack) {
            for (std::size_t i = 0; i < n; ++i)
                stack_args[i] = f->args[i];
            old_args = stack_args;
        } else {
            heap_args = f->args;
            old_args = heap_args.data();
        }
        bool changed = false;
        TypeId stack_new[kStack];
        std::vector<TypeId> heap_new;
        TypeId* new_args = stack_new;
        if (n > kStack) {
            heap_new.resize(n);
            new_args = heap_new.data();
        }
        for (std::size_t i = 0; i < n; ++i) {
            auto na = find(old_args[i]);
            new_args[i] = na;
            if (na != old_args[i])
                changed = true;
        }
        auto new_ret = find(old_ret);
        if (new_ret != old_ret)
            changed = true;
        if (changed) {
            std::vector<TypeId> owned;
            owned.reserve(n);
            for (std::size_t i = 0; i < n; ++i)
                owned.push_back(new_args[i]);
            return reg_.register_func(std::move(owned), new_ret, variadic);
        }
    }
    if (auto* ft = reg_.forall_of(id)) {
        const TypeId var = ft->var;
        const TypeId body = ft->body;
        auto new_body = find(body);
        if (new_body != body)
            return reg_.register_forall(var, new_body);
    }
    return id;
}
TypeId ConstraintSystem::normalize(TypeId id) {
    return find(id);
}
namespace {
    struct RecursionDepthGuard {
        std::uint32_t& depth;
        bool exceeded = false;
        RecursionDepthGuard(std::uint32_t& slot, std::uint32_t max_depth) noexcept
            : depth(slot)
            , exceeded(slot >= max_depth) {
            if (!exceeded)
                ++depth;
        }
        ~RecursionDepthGuard() noexcept {
            if (!exceeded)
                --depth;
        }
        RecursionDepthGuard(const RecursionDepthGuard&) = delete;
        RecursionDepthGuard& operator=(const RecursionDepthGuard&) = delete;
    };
} // namespace
bool ConstraintSystem::occurs_check(TypeId var, TypeId ty) {
    RecursionDepthGuard depth_guard(type_recursion_depth_, kMaxTypeRecursionDepth);
    if (depth_guard.exceeded)
        return true;
    if (!reg_.is_var(var))
        return false;
    ty = find(ty);
    if (var == ty)
        return true;
    // FuncType
    if (auto* f = reg_.func_of(ty)) {
        for (auto a : f->args)
            if (occurs_check(var, a))
                return true;
        return occurs_check(var, f->ret);
    }
    // ForallType
    if (auto* ft = reg_.forall_of(ty)) {
        return occurs_check(var, ft->body);
    }
    // LinearType
    if (auto* lt = reg_.linear_of(ty)) {
        return occurs_check(var, lt->inner);
    }
    // ModuleType
    if (auto* mt = reg_.module_of(ty)) {
        for (auto& [name, t] : mt->members)
            if (occurs_check(var, t))
                return true;
    }
    // VariantType
    if (auto* vt = reg_.variant_of(ty)) {
        for (auto& [name, args] : vt->variants)
            for (auto& a : args)
                if (occurs_check(var, a))
                    return true;
    }
    // RecordType
    if (auto* rt = reg_.record_of(ty)) {
        for (auto& [name, t] : rt->fields)
            if (occurs_check(var, t))
                return true;
    }
    return false;
}
// Issue #5782: how many leading parameter slots two function types share,
// or nullopt when their arities cannot meet. FuncType.variadic marks a
// dotted/optional tail (#2578): the value accepts args.size()-1 or more
// arguments, so it is a valid first-class value wherever a fixed-arity
// function of at least that many parameters is expected — the same rule
// the call site applies to a direct application. number->string /
// string->number carry an optional radix and are registered that way, so
// (map number->string xs) must meet map's (a -> b). Mirrors the call site:
// it unifies argument i against slot i for i < min(num_args, args.size())
// and leaves arguments past the registered slots unconstrained.
// `value_may_be_variadic` / `expected_may_be_variadic` choose which side may
// carry the tail: a fixed-arity value cannot stand in for a variadic one
// under subtyping, while unify / consistent_unify are symmetric.
static std::optional<std::size_t> shared_func_slots(const FuncType& value, const FuncType& expected,
                                                    bool expected_may_be_variadic) {
    if (value.variadic == expected.variadic) {
        if (value.args.size() != expected.args.size())
            return std::nullopt;
        return value.args.size();
    }
    const FuncType& var_side = value.variadic ? value : expected;
    const FuncType& fixed_side = value.variadic ? expected : value;
    if (!value.variadic && !expected_may_be_variadic)
        return std::nullopt;
    const std::size_t min_arity = var_side.args.empty() ? 0 : var_side.args.size() - 1;
    if (fixed_side.args.size() < min_arity)
        return std::nullopt;
    return std::min(fixed_side.args.size(), var_side.args.size());
}
bool ConstraintSystem::unify(TypeId t1, TypeId t2) {
    RecursionDepthGuard depth_guard(type_recursion_depth_, kMaxTypeRecursionDepth);
    if (depth_guard.exceeded)
        return false;
    t1 = find(t1);
    t2 = find(t2);
    if (t1 == t2)
        return true;
    // Assign variable to type
    if (reg_.is_var(t1)) {
        if (occurs_check(t1, t2))
            return false;
        // Issue #4598: slots, not parent_[global index]. Do not hold
        // UfSlot& across another insert — unordered_map may rehash.
        const auto idx = t1.index;
        (void)uf_touch(idx);
        auto rank_of = [this](std::uint32_t i) -> std::uint32_t {
            auto it = uf_sparse_.find(i);
            return it == uf_sparse_.end() ? 0 : it->second.rank;
        };
        auto binding_of = [this](std::uint32_t i) -> TypeId {
            auto it = uf_sparse_.find(i);
            return it == uf_sparse_.end() ? TypeId{} : it->second.binding;
        };
        if (!reg_.is_var(t2)) {
            // Bind variable to concrete type
            uf_sparse_[idx].binding = t2;
            note_touched_var(t1);
        } else {
            const auto idx2 = t2.index;
            (void)uf_touch(idx2);
            auto r1 = static_cast<std::size_t>(idx);
            auto r2 = static_cast<std::size_t>(idx2);
            // Find roots via find_var for proper path compression
            auto f1 = find_var(t1);
            auto f2 = find_var(t2);
            if (reg_.is_var(f1))
                r1 = static_cast<std::size_t>(f1.index);
            if (reg_.is_var(f2))
                r2 = static_cast<std::size_t>(f2.index);
            if (r1 == r2)
                return true;
            if (rank_of(static_cast<std::uint32_t>(r1)) < rank_of(static_cast<std::uint32_t>(r2))) {
                std::swap(r1, r2);
            }
            (void)uf_touch(static_cast<std::uint32_t>(r1));
            (void)uf_touch(static_cast<std::uint32_t>(r2));
            uf_sparse_[static_cast<std::uint32_t>(r2)].parent = static_cast<std::int64_t>(r1);
            if (rank_of(static_cast<std::uint32_t>(r1)) == rank_of(static_cast<std::uint32_t>(r2)))
                uf_sparse_[static_cast<std::uint32_t>(r1)].rank++;
            // Issue #745: preserve Occurrence-narrow priority across merges.
            if (occurrence_priority_roots_.count(static_cast<std::uint32_t>(r2)) > 0 ||
                occurrence_priority_roots_.count(static_cast<std::uint32_t>(r1)) > 0) {
                occurrence_priority_roots_.insert(static_cast<std::uint32_t>(r1));
                occurrence_priority_roots_.erase(static_cast<std::uint32_t>(r2));
            }
            // Issue #1617: preserve Let-Poly dirty priority across merges.
            if (let_poly_dirty_roots_.count(static_cast<std::uint32_t>(r2)) > 0 ||
                let_poly_dirty_roots_.count(static_cast<std::uint32_t>(r1)) > 0) {
                let_poly_dirty_roots_.insert(static_cast<std::uint32_t>(r1));
                let_poly_dirty_roots_.erase(static_cast<std::uint32_t>(r2));
            }
            // Issue #4251: a pending full-solve seed must follow the merge
            // too. occurrence/let-poly already retarget r2→r1; without the
            // same move a seed still named dead r2 makes the next dep-closure
            // BFS hit the reverse-map miss arm in
            // reverify_clean_constraints_for_touched while the constraints
            // actually live under r1 (cross-delta constraint leak).
            if (pending_full_solve_roots_.count(static_cast<std::uint32_t>(r2)) > 0 ||
                pending_full_solve_roots_.count(static_cast<std::uint32_t>(r1)) > 0) {
                pending_full_solve_roots_.insert(static_cast<std::uint32_t>(r1));
                pending_full_solve_roots_.erase(static_cast<std::uint32_t>(r2));
            }
            note_touched_var(TypeId{static_cast<std::uint32_t>(r1), 1});
            note_touched_var(TypeId{static_cast<std::uint32_t>(r2), 1});
            // Merge bindings: if r2 had a binding, move to r1
            const auto b2 = binding_of(static_cast<std::uint32_t>(r2));
            if (b2.valid()) {
                const auto b1 = binding_of(static_cast<std::uint32_t>(r1));
                if (!b1.valid()) {
                    uf_sparse_[static_cast<std::uint32_t>(r1)].binding = b2;
                } else if (b1 != b2) {
                    return false; // conflicting bindings
                }
            }
            // Issue #409: merge the var_to_constraints_
            // reverse maps. r2's constraints are now
            // r1's constraints (they reference the
            // same var rep). We append r2's vec to
            // r1's vec and erase r2's entry. Duplicate
            // indices are harmless (the worklist is
            // deduped by the solve loop). The
            // append-only pattern keeps the merge O(
            // |r2 entries|) — no need to rewrite r1's
            // vec.
            {
                auto it_r2 = var_to_constraints_.find(static_cast<std::uint32_t>(r2));
                if (it_r2 != var_to_constraints_.end()) {
                    auto& dst = var_to_constraints_[static_cast<std::uint32_t>(r1)];
                    dst.insert(dst.end(), it_r2->second.begin(), it_r2->second.end());
                    var_to_constraints_.erase(it_r2);
                }
            }
        }
        return true;
    }
    if (reg_.is_var(t2))
        return unify(t2, t1);
    // Function type decomposition
    auto* f1 = reg_.func_of(t1);
    auto* f2 = reg_.func_of(t2);
    if (f1 && f2) {
        const auto slots = shared_func_slots(*f1, *f2, /*expected_may_be_variadic=*/true);
        if (!slots)
            return false;
        for (std::size_t i = 0; i < *slots; i++)
            if (!unify(f1->args[i], f2->args[i]))
                return false;
        return unify(f1->ret, f2->ret);
    }
    // Nominal equality for non-variable, non-function types
    return t1 == t2;
}
// Issue #4409: same-tag grounds whose identity is the payload, not the tag.
// Scalar leaves stay out: type_equals' default is false when the ids differ,
// which would reject distinct interned Int/Bool/String ids. FORALL stays on
// consistent_instance (type_equals also requires the same var index).
static bool structural_same_tag_ground(TypeTag tag) noexcept {
    switch (tag) {
        case TypeTag::VARIANT:
        case TypeTag::LINEAR:
        case TypeTag::RECORD:
        case TypeTag::MODULE:
        case TypeTag::EFFECT:
        case TypeTag::CAPABILITY:
            return true;
        default:
            return false;
    }
}
bool ConstraintSystem::consistent_unify(TypeId t1, TypeId t2) {
    RecursionDepthGuard depth_guard(type_recursion_depth_, kMaxTypeRecursionDepth);
    if (depth_guard.exceeded)
        return false;
    // Issue #383: bump the consistent_unify counter
    // for observability. Every call (success or
    // failure) bumps it. The full #383 scope also
    // strengthens consistent_unify edge cases with
    // Dynamic + Forall + Occurrence mixtures; this
    // slice ships the observability foundation.
    if (metrics_full()) {
        auto* m = static_cast<struct CompilerMetrics*>(metrics_);
        m->consistent_unify_total.fetch_add(1, std::memory_order_relaxed);
    }
    // Issue #5688: unifying a type with itself is trivially true. Recording
    // it as a delta constraint left a dirty CONSISTENT(String,String) entry
    // that a later scoped solve prunes (not in the mutation cone) but never
    // clears, so the post-mutate production gate failed with "solve_delta
    // not SOLVED" for every rebind in a workspace that called string-index
    // (its 2-String signature unifies String with String on the second
    // pass). A self-unification carries no information; skip the record.
    if (t1 == t2)
        return true;
    const auto orig_lhs = t1;
    const auto orig_rhs = t2;
    if (delta_record_mode_)
        add_delta(Constraint{Constraint::CONSISTENT, orig_lhs, orig_rhs});
    t1 = find(t1);
    t2 = find(t2);
    // Issue #117: reject Any ~ Linear. Linear resources must
    // be statically tracked from allocation to consumption;
    // allowing them to flow through a Dynamic boundary would
    // silently erase the ownership invariant. The right
    // escape hatch is an explicit coercion (e.g. (cast x T))
    // which produces a CastOp at the boundary.
    if (t1 == reg_.dynamic_type() || t2 == reg_.dynamic_type()) {
        auto other_id = (t1 == reg_.dynamic_type()) ? t2 : t1;
        if (reg_.linear_of(other_id) != nullptr) {
            return false;
        }
    }
    // Any consistent with everything (sound gradual core)
    if (t1 == reg_.dynamic_type() || t2 == reg_.dynamic_type()) {
        // Issue #3622: Production face — Dynamic ~ T is not a silent
        // success. Issue #4009: fail-closed on production_hard_face
        // (Full strategy or production_defaults) OR (Strict ∧ defaults).
        // Cold-start Full (#2818) can precede apply_production_audit_defaults
        // while first-pass infer is still Balanced (#3430). Soft / Balanced
        // keep the gradual core (#2992 contract);
        // Dynamic ~ Linear already failed closed above (#117).
        const bool hard = aura::compiler::typed_audit::production_hard_face_active() ||
                          (unify_gradual_mode_ == GradualPermissiveness::Strict &&
                           aura::compiler::typed_audit::production_defaults_active());
        if (hard) {
            // Issue #3622: ground T ~ Dynamic fail-closed.
            // Issue #3921: a type variable still instantiates against
            // Dynamic (display of an Any-typed cell is ∀a. a → Void).
            const auto other_id = (t1 == reg_.dynamic_type()) ? t2 : t1;
            if (!reg_.is_var(other_id) && other_id != reg_.dynamic_type()) {
                if (metrics_ && active_mutation_id_ != 0) {
                    auto* m = static_cast<struct CompilerMetrics*>(metrics_);
                    m->dynamic_degrade_with_blame_total.fetch_add(1, std::memory_order_relaxed);
                }
                return false; // Production: Dynamic is not a silent success (#3622)
            }
        }
        // If one side is Any and the other is a type variable, bind the
        // variable to Any.  This prevents the free var from escaping into
        // let-polymorphism generalization where it would be ∀-quantified,
        // destroying the Any boundary (soundness fix, #18).
        if (reg_.is_var(t1))
            unify(t1, reg_.dynamic_type());
        else if (reg_.is_var(t2))
            unify(t2, reg_.dynamic_type());
        // Issue #2064: bump dynamic_degrade_with_blame_total when the
        // active mutation_id is non-zero (a non-zero provenance was
        // preserved through this Dynamic accept path) so Agents can
        // observe degrade coverage in TypedMutationAudit.
        if (metrics_ && active_mutation_id_ != 0) {
            auto* m = static_cast<struct CompilerMetrics*>(metrics_);
            m->dynamic_degrade_with_blame_total.fetch_add(1, std::memory_order_relaxed);
        }
        return true;
    }
    // Nominal equality
    if (t1 == t2)
        return true;
    // Issue #6308: mutable containers Vector<T> / Hash<K,V> are invariant.
    // Only untyped dynamic instances (Vector<Any> / Hash<Any,Any>) may
    // unify with bare Vector / Hash; typed containers like Vector<Int> must
    // not silently degrade to bare Vector where illegal writes could occur.
    const auto tag_a = reg_.tag_of(t1);
    const auto tag_b = reg_.tag_of(t2);
    if (tag_a == tag_b && (tag_a == TypeTag::VECTOR || tag_a == TypeTag::HASH)) {
        const auto name_a = reg_.name_of(t1);
        const auto name_b = reg_.name_of(t2);
        const bool base_a = (tag_a == TypeTag::VECTOR) ? (name_a == "Vector") : (name_a == "Hash");
        const bool base_b = (tag_a == TypeTag::VECTOR) ? (name_b == "Vector") : (name_b == "Hash");
        const bool dyn_inst_a =
            (tag_a == TypeTag::VECTOR) ? (name_a == "Vector<Any>") : (name_a == "Hash<Any,Any>");
        const bool dyn_inst_b =
            (tag_a == TypeTag::VECTOR) ? (name_b == "Vector<Any>") : (name_b == "Hash<Any,Any>");
        if ((base_a && dyn_inst_b) || (base_b && dyn_inst_a))
            return true;
    }
    // Strict unify for variables (via Union-Find)
    if (reg_.is_var(t1) || reg_.is_var(t2))
        return unify(t1, t2);
    // Function type decomposition (consistent)
    // Uses consistent_subtype with proper variance:
    //   (-> T1 T2) ~ (-> T1' T2')   when   T1' <:sub T1  AND  T2 <:sub T2'
    // i.e. parameter contravariance, return covariance
    auto* f1 = reg_.func_of(t1);
    auto* f2 = reg_.func_of(t2);
    if (f1 && f2) {
        const auto slots = shared_func_slots(*f1, *f2, /*expected_may_be_variadic=*/true);
        if (!slots)
            return false;
        // Parameter contravariance: T2_i <:sub T1_i
        for (std::size_t i = 0; i < *slots; i++)
            if (!consistent_subtype(f2->args[i], f1->args[i]))
                return false;
        // Return covariance: T1_ret <:sub T2_ret
        return consistent_subtype(f1->ret, f2->ret);
    }
    // Issue #4748: the polymorphic car/cdr binding models a pair as a
    // two-slot function type (env_.bind("car", forall a b. (a -> b) -> a) in
    // the primitive table), while `pair?` occurrence narrowing refines the
    // tested variable to the nominal Pair ground (#279). Both denote the same
    // value class — a pair whose component types are not yet known. Without
    // this arm the narrowed Pair met the instantiated pair shape as
    // "ground vs function", so consistent_unify returned false and the call
    // site reported a spurious TypeError ("argument 0: expected (__tN ->
    // __tM), got Pair") for (if (pair? r) (car r) r) on the set-code /
    // eval-current path. Only a shape whose slots are still free (or
    // Dynamic) matches: a concrete closure type (Int -> Int) stays a real
    // mismatch.
    if ((f1 == nullptr) != (f2 == nullptr)) {
        const auto* shape = f1 != nullptr ? f1 : f2;
        const auto other = f1 != nullptr ? t2 : t1;
        if (reg_.tag_of(other) == TypeTag::PAIR && shape->args.size() == 1 &&
            (reg_.is_var(shape->args[0]) || shape->args[0] == reg_.dynamic_type()) &&
            (reg_.is_var(shape->ret) || shape->ret == reg_.dynamic_type())) {
            return true;
        }
    }
    // Ground type consistency: any two ground/base types are CONSISTENT
    // (they may need runtime coercion, but the type system allows it).
    // Issue #3202: Production + Strict hard-reject Int~String (and similar
    // primitive pairs except Int↔Float) so Agents get early TypeError /
    // no CastOp. Quiet Balanced/Permissive: check unify_gradual_mode_
    // first — zero extra production_defaults_active load.
    if (!reg_.is_var(t1) && !reg_.is_var(t2) && !f1 && !f2) {
        if (unify_gradual_mode_ == GradualPermissiveness::Strict &&
            aura::compiler::typed_audit::production_defaults_active()) {
            const auto a = reg_.tag_of(t1);
            const auto b = reg_.tag_of(t2);
            const bool is_intentional_numeric_coercion =
                (a == TypeTag::INT && b == TypeTag::FLOAT) ||
                (a == TypeTag::FLOAT && b == TypeTag::INT);
            // Issue #3622: Production + Strict hard-rejects ANY two
            // concrete non-var grounds with unequal tags — not only
            // primitive pairs (List~Int, distinct ADT names, PAIR~VECTOR,
            // etc.). Int↔Float stays the single intentional numeric
            // coercion.
            // Issue #4409: equal tags are not a free pass when the TypeIds
            // differ. VARIANT / LINEAR / RECORD / MODULE / EFFECT /
            // CAPABILITY go through type_equals. Scalars do not.
            if (a != b && !is_intentional_numeric_coercion) {
                if (metrics_) {
                    auto* m = static_cast<struct CompilerMetrics*>(metrics_);
                    m->gradual_ground_incompatible_error_total.fetch_add(1,
                                                                         std::memory_order_relaxed);
                }
                return false; // hard TypeError — early Agent feedback
            }
            if (a == b && t1 != t2 && structural_same_tag_ground(a) && !reg_.type_equals(t1, t2)) {
                if (metrics_) {
                    auto* m = static_cast<struct CompilerMetrics*>(metrics_);
                    m->gradual_ground_incompatible_error_total.fetch_add(1,
                                                                         std::memory_order_relaxed);
                }
                return false;
            }
        }
        // Issue #2992: do NOT flip this boolean — program continues. Agent
        // feedback (Warning/TypeError) is emitted by
        // InferenceEngine::maybe_report_ground_inconsistency after a
        // successful unify at check/call sites.
        return true;
    }
    return false;
}
bool ConstraintSystem::consistent_subtype(TypeId sub, TypeId sup) {
    RecursionDepthGuard depth_guard(type_recursion_depth_, kMaxTypeRecursionDepth);
    if (depth_guard.exceeded)
        return false;
    // Issue #383: bump the consistent_subtype
    // counter for observability. See consistent_unify
    // above for the full rationale.
    if (metrics_full()) {
        auto* m = static_cast<struct CompilerMetrics*>(metrics_);
        m->consistent_subtype_total.fetch_add(1, std::memory_order_relaxed);
    }
    sub = find(sub);
    sup = find(sup);
    // Reflexivity first so Dynamic <: Dynamic stays true under production
    // (Issue #3768). Do not treat Dynamic as gradual top after find.
    if (sub == sup)
        return true;
    const bool dyn_sub = sub == reg_.dynamic_type();
    const bool dyn_sup = sup == reg_.dynamic_type();
    // Issue #4317: production_hard_face (Full before defaults) matches
    // consistent_unify. Soft/Balanced still accept and still record blame.
    // Dynamic <: Dynamic already returned above (sub == sup).
    const bool hard = aura::compiler::typed_audit::production_hard_face_active() ||
                      (unify_gradual_mode_ == GradualPermissiveness::Strict &&
                       aura::compiler::typed_audit::production_defaults_active());
    if (dyn_sub || dyn_sup) {
        // Issue #3768: function/ADT args are not the Dynamic singleton
        // at the unify root; without this gate `(-> Dynamic Int) ~
        // (-> Int Int)` slides via contravariance.
        if (hard && sub != sup) {
            if (metrics_ && active_mutation_id_ != 0) {
                auto* m = static_cast<struct CompilerMetrics*>(metrics_);
                m->dynamic_degrade_with_blame_total.fetch_add(1, std::memory_order_relaxed);
            }
            return false;
        }
        // Soft / Balanced: keep gradual top + infection; existing
        // blame counter when mutation_id is set (zero extra otherwise).
        if (metrics_ && active_mutation_id_ != 0) {
            auto* m = static_cast<struct CompilerMetrics*>(metrics_);
            m->dynamic_degrade_with_blame_total.fetch_add(1, std::memory_order_relaxed);
        }
        return true;
    }
    // Type variables: unify them (consistent assignment)
    if (reg_.is_var(sub) || reg_.is_var(sup))
        return unify(sub, sup);
    // Function subtype with variance
    auto* f_sub = reg_.func_of(sub);
    auto* f_sup = reg_.func_of(sup);
    if (f_sub && f_sup) {
        const auto slots = shared_func_slots(*f_sub, *f_sup, /*expected_may_be_variadic=*/false);
        if (!slots)
            return false;
        // Parameter contravariance: sup.args[k] <:sub sub.args[k]
        for (std::size_t i = 0; i < *slots; i++)
            if (!consistent_subtype(f_sup->args[i], f_sub->args[i]))
                return false;
        // Return covariance: sub.ret <:sub sup.ret
        return consistent_subtype(f_sub->ret, f_sup->ret);
    }
    // Issue #4317: non-function grounds are not silently consistent.
    // Function decomposition above calls this function, so unequal
    // parameter/return grounds (String vs Int) fail closed here.
    // Int↔Float stays the single numeric coercion. Mixed func/ground
    // falls through.
    if (!reg_.is_var(sub) && !reg_.is_var(sup) && !f_sub && !f_sup) {
        if (hard) {
            const auto a = reg_.tag_of(sub);
            const auto b = reg_.tag_of(sup);
            const bool numeric = (a == TypeTag::INT && b == TypeTag::FLOAT) ||
                                 (a == TypeTag::FLOAT && b == TypeTag::INT);
            if (a != b && !numeric)
                return false;
            // Issue #4409: same tag, different TypeId. Width/nominal
            // structure comes from is_subtype. Soft stays return true.
            if (a == b && sub != sup && structural_same_tag_ground(a) && !reg_.is_subtype(sub, sup))
                return false;
        }
        return true;
    }
    return true;
}
// Issue #2607: INSTANCE — peel ∀ from either side (bounded) then unify
// with the monomorphic counterpart. Depth cap does NOT return conflict;
// callers re-queue so solve/solve_delta end TIMEOUT with unresolved export.
// Issue #2643: when `hint_out` is non-null, fill hint_out->depth_used /
// depth_cap on cap hit so callers (solve_delta_occurrence) can complete
// the bounded sample without re-running the recursive peel. Additive
// parameter — existing callers default to nullptr.
bool ConstraintSystem::consistent_instance(TypeId poly_or_lhs, TypeId mono_or_rhs, int depth,
                                           bool* depth_capped_out, InstanceRepairHint* hint_out) {
    if (depth_capped_out)
        *depth_capped_out = false;
    if (metrics_full()) {
        auto* m = static_cast<struct CompilerMetrics*>(metrics_);
        m->instance_unify_total.fetch_add(1, std::memory_order_relaxed);
    }
    TypeId lhs = find(poly_or_lhs);
    TypeId rhs = find(mono_or_rhs);
    // Peel ∀ from whichever side carries a scheme. Prefer lhs (scheme
    // INSTANCE mono) then rhs (mono INSTANCE scheme — rare but allowed).
    auto* fl = reg_.forall_of(lhs);
    auto* fr = reg_.forall_of(rhs);
    if (fl || fr) {
        if (depth >= kInstanceDepthCap) {
            if (depth_capped_out)
                *depth_capped_out = true;
            // Issue #2643: fill hint depth fields on cap hit so the
            // caller can complete var_rep / poly / site_node. Caller
            // owns the bounded-sample append.
            if (hint_out) {
                hint_out->depth_used = static_cast<std::uint32_t>(depth);
                hint_out->depth_cap = static_cast<std::uint32_t>(kInstanceDepthCap);
            }
            if (metrics_) {
                auto* m = static_cast<struct CompilerMetrics*>(metrics_);
                m->instance_depth_cap_total.fetch_add(1, std::memory_order_relaxed);
            }
            // Soft: do not hard-fail — leave goal for TIMEOUT / escalate.
            return true;
        }
        auto peel = [&](TypeId scheme) -> TypeId {
            return reg_.instantiate(scheme, [this]() { return fresh_var(); });
        };
        if (fl && fr) {
            // Both schemes: peel both one layer, recurse.
            return consistent_instance(peel(lhs), peel(rhs), depth + 1, depth_capped_out, hint_out);
        }
        if (fl)
            return consistent_instance(peel(lhs), rhs, depth + 1, depth_capped_out, hint_out);
        return consistent_instance(lhs, peel(rhs), depth + 1, depth_capped_out, hint_out);
    }
    // No residual ∀: unify (strict) so Int INSTANCE Bool conflicts.
    // Use unify (not consistent_unify) so ground mismatch fails closed
    // for INSTANCE goals (polymorphic call-site correctness).
    return unify(lhs, rhs);
}
// Issue #118: returns SolveResult instead of bool. Distinguishes
// the three outcomes (SOLVED / CONFLICT / TIMEOUT) so the caller
// can react appropriately. On TIMEOUT, `unresolved_out` (if
// non-null) is filled with the constraints that remained on the
// worklist.
SolveResult ConstraintSystem::solve(std::vector<Constraint>* unresolved_out) {
    // Worklist: process all constraints, then re-process until fixpoint
    std::vector<std::size_t> worklist;
    for (std::size_t i = 0; i < constraints_.size(); i++)
        worklist.push_back(i);
    std::size_t max_passes = 10; // prevent infinite loops
    while (!worklist.empty() && max_passes-- > 0) {
        auto current = std::move(worklist);
        worklist.clear();
        for (auto idx : current) {
            auto& c = constraints_[idx];
            bool ok = false;
            // Issue #2195 / #2607: route by goal kind.
            if (c.kind == Constraint::EQUAL)
                ok = unify(c.lhs, c.rhs);
            else if (c.kind == Constraint::SUBTYPE)
                ok = consistent_subtype(c.lhs, c.rhs);
            else if (c.kind == Constraint::INSTANCE) {
                bool depth_capped = false;
                ok = consistent_instance(c.lhs, c.rhs, 0, &depth_capped);
                if (ok && depth_capped) {
                    // Cap → re-queue so pass limit yields TIMEOUT (AC2).
                    worklist.push_back(idx);
                    continue;
                }
                if (ok && metrics_full()) {
                    auto* m = static_cast<struct CompilerMetrics*>(metrics_);
                    m->instance_goal_solve_total.fetch_add(1, std::memory_order_relaxed);
                }
            } else
                ok = consistent_unify(c.lhs, c.rhs);
            if (!ok)
                return SolveResult::CONFLICT;
            // Re-check remaining constraints if we resolved new variables
        }
        // Re-add constraints whose variables were just resolved
        // In Union-Find, unification is persistent, so no need to re-check
        // unless there's a specific need. For completeness, we check if
        // any constraint's variables now resolve differently.
    }
    // Issue #118: distinguish TIMEOUT from SOLVED. Previously the
    // function returned `true` regardless of whether the worklist
    // was empty or not, which silently masked partial / under-
    // constrained programs. The new behavior: if the worklist is
    // non-empty when the pass limit is reached, return TIMEOUT
    // and (optionally) report the unresolved constraints to the
    // caller.
    if (!worklist.empty()) {
        if (unresolved_out) {
            for (auto idx : worklist) {
                unresolved_out->push_back(constraints_[idx]);
            }
        }
        return SolveResult::TIMEOUT;
    }
    return SolveResult::SOLVED;
}
// Issue #148: incremental solve. Iterates only the dirty
// subset of constraints_ (those added via add_delta since the
// last mark_clean / clear). Issue #432 / #466: post-pass
// reverify_clean_constraints_for_touched() catches cross-delta
// unification conflicts against clean constraints (bounded scan
// over var_to_constraints_ for touched Union-Find roots).
// Issue #2508: one elevated goal-priority reverify before anti-starve
// full solve. Seeds occurrence_priority_roots_ from live occurrence_goals_
// (epoch==0 untagged or epoch >= current), temporarily pins reverify limit
// at kReverifyCleanScanMax, runs reverify_clean_constraints_for_touched.
// Returns true when truncate cleared (recovered — no full solve needed).
// Zero cost when no goals and no priority / let-poly roots.
bool ConstraintSystem::try_goal_priority_reverify_before_full() noexcept {
    const bool have_goals = !occurrence_goals_.empty();
    const bool have_roots = !occurrence_priority_roots_.empty() || !let_poly_dirty_roots_.empty() ||
                            !pending_full_solve_roots_.empty();
    if (!have_goals && !have_roots)
        return false;
    // Replay live OccurrenceGoal vars into priority roots (sole authority
    // #2278 / #2307 — same filter as solve_delta_occurrence).
    if (have_goals) {
        const auto cur_epoch = current_epoch();
        // Index-based re-read: mark_touched_on_delta → note_occurrence_goal
        // may push_back into occurrence_goals_, reallocating the vector and
        // invalidating a live reference/iterator (ASAN heap-use-after-free,
        // 2026-09-02 batch run — same family as the solve_delta_occurrence
        // replay loop). Snapshot the size; fresh element reads per index.
        const auto goal_count = occurrence_goals_.size();
        for (std::size_t gi = 0; gi < goal_count; ++gi) {
            const auto var = occurrence_goals_[gi].var;
            const auto epoch = occurrence_goals_[gi].epoch;
            if (!var.valid())
                continue;
            if (epoch > 0 && epoch < cur_epoch)
                continue;
            // Issue #4583: re-inject priority only. Recording here
            // appended a copy of every live goal on each reverify.
            mark_touched_on_delta(var, /*occurrence_narrow=*/true, /*record_goal=*/false);
        }
    }
    // Also seed pending full-solve backlog into touched so reverify
    // collects clean constraints for residual unscanned roots (#2146).
    for (auto r : pending_full_solve_roots_)
        touched_roots_.insert(r);
    if (metrics_) {
        auto* m = static_cast<CompilerMetrics*>(metrics_);
        m->delta_truncate_goal_priority_reverify_total.fetch_add(1, std::memory_order_relaxed);
    }
    // Elevate clean-reverify budget to Max for this one pass (still ≤ Max).
    const auto saved_limit = force_reverify_limit_;
    force_reverify_limit_ = kReverifyCleanScanMax;
    const bool ok = reverify_clean_constraints_for_touched();
    force_reverify_limit_ = saved_limit;
    if (!ok) {
        // Conflict during goal reverify — leave truncated flag as-is /
        // conflict will surface via full solve path if needed.
        return false;
    }
    // Recovered if reverify no longer truncated.
    if (!last_reverify_truncated_) {
        if (metrics_) {
            auto* m = static_cast<CompilerMetrics*>(metrics_);
            m->delta_truncate_goal_priority_recovered_total.fetch_add(1, std::memory_order_relaxed);
        }
        return true;
    }
    return false;
}
// Issue #2318 / #2508: streak gate after solve_delta_impl.
// Returns true when caller should replace `prior` with `out_result`
// (force-full or goal-recovery). Returns false to keep `prior` unchanged
// (streak below threshold, or no truncate).
// Metrics: cast metrics_ (void*) inside this TU only — do not put
// CompilerMetrics* in the module interface (GMF/impl type identity).
bool ConstraintSystem::check_truncate_anti_starve_impl(std::vector<Constraint>* unresolved_out,
                                                       SolveResult prior, SolveResult& out_result) {
    auto* m = metrics_ ? static_cast<CompilerMetrics*>(metrics_) : nullptr;
    if (!last_reverify_truncated_) {
        truncate_streak_ = 0;
        if (m)
            m->delta_reverify_truncate_streak.store(0, std::memory_order_relaxed);
        return false; // keep prior (AC4 zero cost)
    }
    ++truncate_streak_;
    if (m) {
        m->delta_reverify_truncate_streak.store(static_cast<std::uint64_t>(truncate_streak_),
                                                std::memory_order_relaxed);
        m->delta_truncate_streak_threshold.store(delta_truncate_streak_threshold(),
                                                 std::memory_order_relaxed);
        m->delta_truncate_anti_starve_wired.store(1, std::memory_order_relaxed);
    }
    if (truncate_streak_ < delta_truncate_streak_threshold())
        return false; // keep prior; streak counting only
    // Streak at threshold: try goal-priority reverify first (#2508).
    if (try_goal_priority_reverify_before_full()) {
        truncate_streak_ = 0;
        if (m)
            m->delta_reverify_truncate_streak.store(0, std::memory_order_relaxed);
        // Recovered: prefer SOLVED when prior was SOLVED; otherwise prior.
        out_result = (prior == SolveResult::SOLVED) ? SolveResult::SOLVED : prior;
        return true;
    }
    // Still truncated (or no goals) → full solve (#2318).
    if (m)
        m->delta_truncate_force_full_solve_total.fetch_add(1, std::memory_order_relaxed);
    truncate_streak_ = 0;
    out_result = solve(unresolved_out);
    return true;
}
// Public declaration wrapper (tests source-cite check_truncate_anti_starve).
SolveResult ConstraintSystem::check_truncate_anti_starve(std::vector<Constraint>* unresolved_out) {
    SolveResult out = SolveResult::SOLVED;
    if (check_truncate_anti_starve_impl(unresolved_out, SolveResult::SOLVED, out))
        return out;
    return SolveResult::SOLVED;
}
SolveResult ConstraintSystem::solve_delta(std::vector<Constraint>* unresolved_out) {
    // Issue #258: time the delta solve into CompilerMetrics::delta_solve_time_us.
    // Issue #2318 / #2508: anti-starve streak + goal-priority reverify gate.
    // Issue #2913: locality SLO after local SOLVED residual (Soft observe /
    // production escalate).
    // Issue #3003: SSOT escalate for TIMEOUT paths impl returns raw
    // (force-timeout / dirty==0 truncated reverify). Leftover-worklist
    // escalate inside impl sets production_escalated_ so this is one-shot.
    // Issue #2993: skip chrono + time fetch_add in Minimal (default).
    SolveResult result = SolveResult::SOLVED;
    if (metrics_full()) {
        auto* m = static_cast<CompilerMetrics*>(metrics_);
        auto start = std::chrono::steady_clock::now();
        result = solve_delta_impl(unresolved_out);
        auto end = std::chrono::steady_clock::now();
        auto us = std::chrono::duration_cast<std::chrono::microseconds>(end - start).count();
        m->delta_solve_time_us.fetch_add(static_cast<std::uint64_t>(us), std::memory_order_relaxed);
    } else {
        result = solve_delta_impl(unresolved_out);
    }
    SolveResult replaced = result;
    if (check_truncate_anti_starve_impl(unresolved_out, result, replaced))
        result = replaced;
    // Issue #3003: Production TIMEOUT must escalate even when impl
    // returned raw TIMEOUT (no leftover-worklist path). Soft no-op.
    if (result == SolveResult::TIMEOUT && !production_escalated_ && !forced_timeout_this_call_)
        result = escalate_if_production(result, unresolved_out);
    result = escalate_locality_slo_if_production(result, unresolved_out);
    // Issue #3477: dirty-skip / cap-truncate leftover after local SOLVED
    // must latch the #3031 pending residual face BEFORE IR typed-entry can
    // ride the previous outermost Stamped proof. Persist #3190 drain remains
    // stamp authority. Soft: observe via note(..., hard=false) — do not drop
    // last-proof. Quiet clean local: three member reads, zero extra stores.
    if (last_reverify_truncated_ || dirty_count_ != 0 || !pending_full_solve_roots_.empty()) {
        using namespace aura::compiler::typed_audit;
        const auto n = static_cast<std::uint64_t>(pending_full_solve_roots_.size()) +
                       static_cast<std::uint64_t>(dirty_count_) +
                       (last_reverify_truncated_ ? 1ull : 0ull);
        const bool hard = production_defaults_active() || get_strategy() == AuditStrategy::Full;
        if (hard) {
            note_pending_full_solve_residual(n > 0 ? n : 1, /*hard=*/true);
            if (g_last_type_linear_proof_outcome.load(std::memory_order_relaxed) ==
                kTypeLinearProofOutcomeStamped)
                clear_type_linear_commit_proof_on_abort();
        } else {
            note_pending_full_solve_residual(n > 0 ? n : 1, /*hard=*/false);
        }
    }
    return result;
}
// Issue #258: solve_delta() body split out so the timer wrapper
// above can wrap it cleanly. The actual algorithm is unchanged
// from Issue #148 Phase 2 — only the structure is different
// (moved into a private impl method).
ConstraintSystem::DeltaWorklist ConstraintSystem::build_delta_worklist() {
    // Build the delta worklist from constraint_dirty_.
    // Issue #409: reverse-map path collects dirty constraints
    // referenced by at least one var rep.
    // Issue #1528: when touched_roots_ / occurrence_priority_roots_
    // are non-empty, further restrict the worklist to dirty
    // constraints that reference those roots (true O(delta)
    // local solve). Remaining dirty bits stay set for a later
    // pass / full solve — they are counted as pruned.
    std::vector<std::size_t> worklist;
    worklist.reserve(dirty_count_);
    std::size_t pruned = 0;
    std::vector<bool> seen;
    seen.resize(std::max(constraints_.size(), constraint_dirty_.size()), false);
    auto ensure_seen = [&](std::size_t idx) {
        if (idx >= seen.size())
            seen.resize(idx + 1, false);
    };
    auto push_dirty = [&](std::size_t idx) {
        if (idx >= constraints_.size() || idx >= constraint_dirty_.size())
            return;
        ensure_seen(idx);
        if (!constraint_dirty_[idx] || seen[idx])
            return;
        worklist.push_back(idx);
        seen[idx] = true;
    };
    const bool have_local_roots = !touched_roots_.empty() || !occurrence_priority_roots_.empty() ||
                                  !let_poly_dirty_roots_.empty() ||
                                  !pending_full_solve_roots_.empty();
    if (have_local_roots && !var_to_constraints_.empty()) {
        // Issue #1528 / #1617: primary worklist = dirty constraints on
        // occurrence-priority + Let-Poly roots first, then touched roots.
        // Issue #1871: also drain pending_full_solve_roots_ from prior
        // local prunes so residual dirty is not starved indefinitely.
        // Issue #3820: collect_for_root returns false on var_to_constraints_
        // miss without marking the root processed — Soft still clear-after-
        // offer; production/Full retain missed pending seeds (#3253 family).
        auto collect_for_root = [&](std::uint32_t root) -> bool {
            // Issue #2065: epoch skip — if this root was already
            // collected+processed in the current epoch, skip the
            // re-collection (avoids redundant dirty walks on the
            // same root within the same mutation epoch). Bumps
            // solve_delta_epoch_skip_total for observability.
            if (processed_roots_this_epoch_.count(root) > 0) {
                if (metrics_full()) {
                    auto* m = static_cast<struct CompilerMetrics*>(metrics_);
                    m->solve_delta_epoch_skip_total.fetch_add(1, std::memory_order_relaxed);
                }
                return true; // already offered this epoch
            }
            auto it = var_to_constraints_.find(root);
            if (it == var_to_constraints_.end())
                return false; // miss — do not mark processed (#3820)
            processed_roots_this_epoch_.insert(root);
            for (auto idx : it->second)
                push_dirty(idx);
            return true;
        };
        for (auto root : occurrence_priority_roots_)
            (void)collect_for_root(root);
        for (auto root : let_poly_dirty_roots_)
            (void)collect_for_root(root);
        for (auto root : touched_roots_)
            (void)collect_for_root(root);
        // Issue #3820: pending offer must not silently drop seeds on
        // var_to_constraints_ miss (densify/steal remount). Soft keeps
        // clear-after-offer; production/Full retain misses so the next
        // solve_delta (or #3477 residual latch) still sees them.
        {
            using namespace aura::compiler::typed_audit;
            const bool hard = production_hard_face_active();
            std::unordered_set<std::uint32_t> retain_miss;
            for (auto root : pending_full_solve_roots_) {
                if (!collect_for_root(root) && hard)
                    retain_miss.insert(root);
            }
            pending_full_solve_roots_.swap(retain_miss);
            // Soft / all-hits: retain_miss empty → clear-after-offer (existing).
            // Prod/Full miss: seeds survive; optional residual face via #3477.
        }
        // Also accept dirty constraints that still reference a
        // touched root after Union-Find normalize (covers reps
        // that shifted during a prior unify).
        for (std::size_t i = 0; i < constraint_dirty_.size(); ++i) {
            if (!constraint_dirty_[i] || seen[i] || i >= constraints_.size())
                continue;
            if (constraint_references_touched(constraints_[i])) {
                push_dirty(i);
                continue;
            }
            // Occurrence / Let-Poly priority roots not in touched_roots_ yet.
            bool priority = false;
            auto check_pri = [&](TypeId id) {
                if (!id.valid() || !reg_.is_var(id))
                    return;
                const auto rep = union_find_rep_index(id);
                if (rep == UINT32_MAX)
                    return;
                if (occurrence_priority_roots_.count(rep) > 0 ||
                    let_poly_dirty_roots_.count(rep) > 0)
                    priority = true;
            };
            check_pri(constraints_[i].lhs);
            check_pri(constraints_[i].rhs);
            if (priority) {
                push_dirty(i);
            } else {
                ++pruned; // dirty but not local to this delta
                // Issue #1871: remember roots so a later solve_delta
                // drains residual dirty without an immediate mark_clean.
                auto note_pending = [&](TypeId id) {
                    if (!id.valid() || !reg_.is_var(id))
                        return;
                    const auto rep = union_find_rep_index(id);
                    if (rep == UINT32_MAX)
                        return;
                    // Issue #3820: Soft keeps clear-after-offer — the #1871
                    // prune must not re-seed pending within the same
                    // solve_delta that just offered and cleared it. Prod/Full
                    // retain misses and non-local roots (#3253 family).
                    if (!aura::compiler::typed_audit::production_hard_face_active())
                        return;
                    pending_full_solve_roots_.insert(rep);
                };
                note_pending(constraints_[i].lhs);
                note_pending(constraints_[i].rhs);
            }
        }
    } else if (var_to_constraints_.empty()) {
        // Legacy path: process all dirty constraints.
        for (std::size_t i = 0; i < constraint_dirty_.size(); ++i) {
            if (constraint_dirty_[i])
                push_dirty(i);
        }
    } else {
        // Issue #409: reverse-map all dirty (no local roots yet).
        for (const auto& [rep, indices] : var_to_constraints_) {
            (void)rep;
            for (auto idx : indices)
                push_dirty(idx);
        }
        // Ground dirty constraints with no reverse-map entry.
        for (std::size_t i = 0; i < constraint_dirty_.size(); ++i) {
            if (constraint_dirty_[i] && !seen[i])
                push_dirty(i);
        }
    }
    // Issue #1528: process high-priority (occurrence / touched)
    // constraints first so fixpoint converges on the local delta.
    if (worklist.size() > 1) {
        // Issue #4681: score each constraint once (the comparator used to
        // recompute priority - hash probes + union-find - O(n log n) times).
        // Same keys + stable sort -> identical order.
        std::vector<std::pair<int, std::size_t>> keyed;
        keyed.reserve(worklist.size());
        for (auto idx : worklist)
            keyed.emplace_back(constraint_reverify_priority(idx), idx);
        std::stable_sort(keyed.begin(), keyed.end(),
                         [](const auto& a, const auto& b) { return a.first > b.first; });
        for (std::size_t k = 0; k < keyed.size(); ++k)
            worklist[k] = keyed[k].second;
    }
    DeltaWorklist out;
    out.worklist = std::move(worklist);
    out.seen = std::move(seen);
    out.pruned = pruned;
    out.have_local_roots = have_local_roots;
    return out;
}
std::optional<SolveResult>
ConstraintSystem::run_delta_worklist(DeltaWorklist& dw, std::vector<Constraint>* unresolved_out) {
    auto& worklist = dw.worklist;
    auto& seen = dw.seen;
    const auto pruned = dw.pruned;
    const bool have_local_roots = dw.have_local_roots;
    // Issue #2913: snapshot pruned residual for locality SLO (post-delta).
    last_locality_pruned_ = pruned;
    if (metrics_full()) {
        auto* m = static_cast<struct CompilerMetrics*>(metrics_);
        m->delta_constraints_processed_total.fetch_add(worklist.size(), std::memory_order_relaxed);
        m->delta_constraints_total.fetch_add(dirty_count_, std::memory_order_relaxed);
        if (pruned > 0) {
            m->solve_delta_worklist_pruned_total.fetch_add(pruned, std::memory_order_relaxed);
            // Issue #1871: locality miss — some dirty deferred.
            m->solve_delta_locality_misses_total.fetch_add(1, std::memory_order_relaxed);
        } else if (have_local_roots) {
            // Full local coverage of dirty set under root filter.
            m->solve_delta_locality_hits_total.fetch_add(1, std::memory_order_relaxed);
        }
        // Issue #1871: hit rate as percent of local solves (0–100).
        // Updated on each filtered solve for Agent dashboards.
        if (have_local_roots) {
            const auto hits = m->solve_delta_locality_hits_total.load(std::memory_order_relaxed);
            const auto misses =
                m->solve_delta_locality_misses_total.load(std::memory_order_relaxed);
            const auto denom = hits + misses;
            if (denom > 0) {
                m->incremental_locality_hit_rate.store((hits * ::aura::scale::kHundred) / denom,
                                                       std::memory_order_relaxed);
            }
        }
        // Issue #1617: track peak worklist size for mutation-load tuning.
        const auto wl = static_cast<std::uint64_t>(worklist.size());
        auto peak = m->solve_delta_worklist_size_peak.load(std::memory_order_relaxed);
        while (wl > peak && !m->solve_delta_worklist_size_peak.compare_exchange_weak(
                                peak, wl, std::memory_order_relaxed)) {
        }
        // Issue #1336: soft-cap is a metrics threshold only — never
        // truncate the worklist (incomplete delta solves break typed
        // mutate / nested-closure rebind under multi-define).
        const auto cap = m->solve_delta_worklist_soft_cap.load(std::memory_order_relaxed);
        if (cap > 0 && worklist.size() > cap) {
            m->solve_delta_worklist_limited_total.fetch_add(1, std::memory_order_relaxed);
        }
        if (!let_poly_dirty_roots_.empty()) {
            m->let_poly_regeneralize_check_total.fetch_add(1, std::memory_order_relaxed);
        }
    }
    // Issue #2900: Agent SolverBudget may tighten max_delta_passes.
    // 0 = default (10). Production escalate path is independent (#2277).
    std::size_t max_passes = solver_budget_.max_delta_passes > 0
                                 ? static_cast<std::size_t>(solver_budget_.max_delta_passes)
                                 : std::size_t{10};
    // Issue #383: worklist_restart detection. The
    // pre-#383 worklist was a single-pass per
    // worklist vector; if processing added new
    // constraints (e.g. via unify → consistent_unify
    // → register_forall), they'd sit in the
    // dirty set but not be processed until the
    // next solve_delta call. Post-#383, we
    // re-scan the dirty set at the end of each
    // pass and append any new entries to the
    // worklist (a "restart"). The restart count is
    // bumped into the lifetime counter for
    // observability.
    auto worklist_initial_size = worklist.size();
    while (!worklist.empty() && max_passes-- > 0) {
        auto current = std::move(worklist);
        worklist.clear();
        // Issue #383: capture the dirty set size
        // before the pass; if it grew, the pass
        // added new constraints and we need a
        // restart to process them.
        const auto dirty_before = dirty_count_;
        for (auto idx : current) {
            // Skip indices that are out of range (defensive: a
            // stale dirty bit for a constraint that was later
            // removed — shouldn't happen with add-only deltas
            // but the check is cheap).
            if (idx >= constraints_.size())
                continue;
            if (idx < seen.size())
                seen[idx] = true; // #1528: track processed for partial clean
            auto& c = constraints_[idx];
            bool ok = false;
            // Issue #2195 / #2607: SUBTYPE / INSTANCE goals (zero extra
            // work when no such dirty goals on the worklist).
            if (c.kind == Constraint::EQUAL)
                ok = unify(c.lhs, c.rhs);
            else if (c.kind == Constraint::SUBTYPE) {
                if (metrics_full()) {
                    auto* m = static_cast<struct CompilerMetrics*>(metrics_);
                    m->subtype_goal_solve_total.fetch_add(1, std::memory_order_relaxed);
                }
                ok = consistent_subtype(c.lhs, c.rhs);
            } else if (c.kind == Constraint::INSTANCE) {
                bool depth_capped = false;
                ok = consistent_instance(c.lhs, c.rhs, 0, &depth_capped);
                if (ok && depth_capped) {
                    // Cap → re-queue for TIMEOUT (AC2); soft, not CONFLICT.
                    worklist.push_back(idx);
                    continue;
                }
                if (ok && metrics_full()) {
                    auto* m = static_cast<struct CompilerMetrics*>(metrics_);
                    m->instance_goal_solve_total.fetch_add(1, std::memory_order_relaxed);
                }
            } else
                ok = consistent_unify(c.lhs, c.rhs);
            if (!ok) {
                if (metrics_) {
                    auto* m = static_cast<struct CompilerMetrics*>(metrics_);
                    m->delta_conflict_detected_total.fetch_add(1, std::memory_order_relaxed);
                    // Issue #2195 / #2607: last conflict goal kind for Agent export.
                    m->last_conflict_goal_kind.store(static_cast<std::uint8_t>(c.kind),
                                                     std::memory_order_relaxed);
                    if (c.kind == Constraint::SUBTYPE)
                        m->subtype_goal_conflict_total.fetch_add(1, std::memory_order_relaxed);
                    if (c.kind == Constraint::INSTANCE)
                        m->instance_goal_conflict_total.fetch_add(1, std::memory_order_relaxed);
                }
                // Issue #2107: include the failing constraint for Agent
                // diagnostics (AC3 — CONFLICT still returns conflict).
                // Kind (EQUAL/CONSISTENT/SUBTYPE/INSTANCE) is on the constraint.
                if (unresolved_out)
                    unresolved_out->push_back(c);
                record_cross_delta_blame_hit();
                if (!touched_roots_.empty() && on_cross_delta_conflict_)
                    on_cross_delta_conflict_();
                return SolveResult::CONFLICT;
            }
        }
        // Issue #383: worklist restart detection. If
        // the dirty set grew during the pass (new
        // constraints added by unify /
        // consistent_unify / register_forall), append
        // the new entries to the worklist for the
        // next pass. Bump the lifetime counter for
        // observability.
        if (dirty_count_ > dirty_before) {
            if (metrics_full()) {
                auto* m = static_cast<struct CompilerMetrics*>(metrics_);
                m->worklist_restart_total.fetch_add(1, std::memory_order_relaxed);
            }
            // Re-scan constraint_dirty_ for new
            // entries that weren't in the original
            // worklist. We walk the full dirty
            // vector (cheap) and pick up any new
            // dirty entries.
            // Issue #1528: when local-root filtering is active,
            // only restart-append constraints that reference
            // touched / occurrence roots (keep O(delta)).
            for (std::size_t i = 0; i < constraint_dirty_.size(); ++i) {
                if (!constraint_dirty_[i])
                    continue;
                bool already_in = std::find(worklist.begin(), worklist.end(), i) != worklist.end();
                bool was_in_initial = std::find(current.begin(), current.end(), i) != current.end();
                if (already_in || was_in_initial)
                    continue;
                if (have_local_roots && i < constraints_.size() &&
                    !constraint_references_touched(constraints_[i])) {
                    // New dirty but non-local — leave for later.
                    continue;
                }
                worklist.push_back(i);
                if (i < seen.size())
                    seen[i] = true;
            }
        }
    }
    return std::nullopt;
}
SolveResult ConstraintSystem::solve_delta_impl(std::vector<Constraint>* unresolved_out) {
    // Issue #4682: live constraint gauge (regression guard for the
    // per-rebind accumulation fixed by the solve_delta retract).
    if (metrics_) {
        static_cast<struct CompilerMetrics*>(metrics_)->solve_delta_constraints_live.store(
            constraints_.size(), std::memory_order_relaxed);
    }
    // Issue #2913: reset locality residual snapshot for this delta.
    last_locality_pruned_ = 0;
    // Issue #3003: one escalate cycle per solve_delta (wrapper skips
    // leftover-worklist re-escalate via production_escalated_).
    production_escalated_ = false;
    forced_timeout_this_call_ = false;
    // Issue #3757: production #3169 partial-clear zeros the worklist so
    // query:type cannot see leftover roots, but unsolved EQUALs stay in
    // constraints_. Without this latch the dirty_count_==0 path vacuous-
    // SOLVEs the next empty delta. Consume on leftover SOLVED only —
    // CONFLICT / TIMEOUT keep the latch so a later empty delta cannot
    // stamp green. Soft never sets the flag (helper no-op). Live
    // occurrence goals still fall through to #2647 after leftover SOLVED.
    if (pending_full_after_partial_clear_) {
        if (!constraints_.empty()) {
            const SolveResult leftover = solve(unresolved_out);
            if (leftover != SolveResult::SOLVED)
                return leftover;
            pending_full_after_partial_clear_ = false;
            mark_clean();
        } else {
            pending_full_after_partial_clear_ = false;
        }
    }
    // Issue #2647: empty dirty worklist is NOT proof of SOLVED when live
    // OccurrenceGoals (or residual priority roots) still need revalidation
    // against Union-Find. Vacuous green after clear_blame_context left goals
    // while constraint_dirty_ was zero — force goal-priority reverify first.
    if (dirty_count_ == 0) {
        const auto cur_epoch = current_epoch();
        bool live_goals = false;
        for (const auto& g : occurrence_goals_) {
            if (!g.var.valid())
                continue;
            if (g.epoch > 0 && g.epoch < cur_epoch)
                continue; // stale (same filter as solve_delta_occurrence)
            live_goals = true;
            break;
        }
        const bool have_roots = !occurrence_priority_roots_.empty() ||
                                !let_poly_dirty_roots_.empty() ||
                                !pending_full_solve_roots_.empty() || !touched_roots_.empty();
        if (!live_goals && !have_roots)
            return SolveResult::SOLVED; // AC4: zero extra reverify
        if (metrics_full()) {
            auto* m = static_cast<CompilerMetrics*>(metrics_);
            m->occurrence_goal_forced_reverify_total.fetch_add(1, std::memory_order_relaxed);
            if (live_goals) {
                m->occurrence_goal_vacuous_solve_prevented_total.fetch_add(
                    1, std::memory_order_relaxed);
            }
        }
        // Clear stale truncate markers for this reverify-only pass.
        last_reverify_truncated_ = false;
        last_reverify_unscanned_ = 0;
        const bool recovered = try_goal_priority_reverify_before_full();
        if (recovered)
            return SolveResult::SOLVED;
        // Conflict during reverify: try_goal_priority returns false with
        // truncate cleared when unify failed — escalate to full solve so
        // Agents get CONFLICT + unresolved (not silent SOLVED).
        if (!last_reverify_truncated_) {
            // Conflict path inside reverify_clean (returned false, no truncate).
            return solve(unresolved_out);
        }
        // Truncated reverify under goals pressure: TIMEOUT + anti-starve
        // gate on the outer solve_delta wrapper (#2318 / #2508 / #2277).
        if (unresolved_out && unresolved_out->empty()) {
            // Export residual unscanned signal via last_reverify_* already set.
        }
        return SolveResult::TIMEOUT;
    }
    // Issue #1873: truncation markers are only meaningful for the
    // reverify pass of this solve; clear so dirty-worklist conflicts
    // don't inherit a stale truncated_reverify flag.
    last_reverify_truncated_ = false;
    last_reverify_unscanned_ = 0;
    auto delta_work = build_delta_worklist();
    // Issue #2107: synthetic TIMEOUT for Agent self-repair tests —
    // export the built worklist as unresolved without processing.
    if (force_next_delta_timeout_) {
        force_next_delta_timeout_ = false;
        if (unresolved_out) {
            for (auto idx : delta_work.worklist) {
                if (idx < constraints_.size())
                    unresolved_out->push_back(constraints_[idx]);
            }
        }
        // Documented cap path: if worklist empty, report remaining dirty
        // as unscanned so Agents still get a machine-readable expand set.
        if (delta_work.worklist.empty() && dirty_count_ > 0) {
            last_reverify_truncated_ = true;
            last_reverify_unscanned_ = dirty_count_;
            last_blame_chain_.truncated_reverify = true;
            last_blame_chain_.unscanned_constraint_count = dirty_count_;
            last_blame_chain_.partial = true;
            if (unresolved_out) {
                for (std::size_t i = 0; i < constraints_.size(); ++i) {
                    if (i < constraint_dirty_.size() && constraint_dirty_[i])
                        unresolved_out->push_back(constraints_[i]);
                }
            }
        }
        clear_touched_roots();
        forced_timeout_this_call_ = true;
        return SolveResult::TIMEOUT;
    }
    // Process the delta worklist. Same pass-limit heuristic as
    // solve() — the delta set is small, so 10 passes is enough
    // for fixpoint in practice. If a delta is large enough to
    // need more, the caller can re-invoke solve() for a full pass.
    // Issue #409: bump the processed counter for the metric.
    // The counter is plumbed via metrics_ to
    // CompilerMetrics::delta_constraints_processed_total
    // by the caller (CompilerService). Pre-#409 the
    // counter didn't exist; the worklist size was the
    // signal but not surfaced.
    if (auto stopped = run_delta_worklist(delta_work, unresolved_out))
        return *stopped;
    // Issue #466: lightweight re-verify of clean constraints
    // whose vars intersect touched_roots_. Catches cross-delta
    // conflicts that dirty-only processing can miss.
    if (!touched_roots_.empty() && on_touched_roots_snapshot_)
        on_touched_roots_snapshot_(touched_roots_.size());
    if (!reverify_clean_constraints_for_touched()) {
        if (on_cross_delta_conflict_)
            on_cross_delta_conflict_();
        clear_touched_roots();
        return SolveResult::CONFLICT;
    }
    // Issue #3511: production/Full truncated clean reverify is not SOLVED.
    // Soft still observe-allows (wrapper #3477 hard=false). Drain remains
    // stamp authority for leftover pending.
    {
        const bool hard = aura::compiler::typed_audit::production_defaults_active() ||
                          aura::compiler::typed_audit::get_strategy() ==
                              aura::compiler::typed_audit::AuditStrategy::Full;
        // Issue #3557: production force-escalate on cap-hit residual
        // (the cap-hit BFS push at :1205-1209 enqueued frontier roots into
        // pending_full_solve_roots_; under strict production we want
        // immediate full-escalate, not wait for next delta). Bump new
        // counter; falls through to the existing #3511 hard check below
        // when condition is broader (e.g. Full strategy, or production
        // without cap-hit residual).
        if (aura::compiler::typed_audit::production_defaults_active() && last_reverify_truncated_ &&
            !pending_full_solve_roots_.empty()) {
            aura_test_solve_delta::bump_solve_delta_full_solve_force_escalate_total();
            clear_touched_roots();
            return escalate_if_production(SolveResult::TIMEOUT, unresolved_out);
        }
        if (hard && last_reverify_truncated_) {
            clear_touched_roots();
            return escalate_if_production(SolveResult::TIMEOUT, unresolved_out);
        }
    }
    clear_touched_roots();
    // Mark dirty constraints clean. Issue #1528: when the local
    // worklist pruned non-local dirty constraints, only clear
    // the indices we actually processed (seen[]), so pruned
    // dirty bits remain for a later full/local solve.
    if (delta_work.pruned > 0) {
        for (std::size_t i = 0; i < constraint_dirty_.size(); ++i) {
            if (constraint_dirty_[i] && i < delta_work.seen.size() && delta_work.seen[i]) {
                constraint_dirty_[i] = false;
                if (dirty_count_ > 0)
                    --dirty_count_;
            }
        }
    } else {
        // Full delta commit — no remaining local prune.
        mark_clean();
    }
    if (!delta_work.worklist.empty()) {
        if (unresolved_out) {
            for (auto idx : delta_work.worklist) {
                if (idx < constraints_.size())
                    unresolved_out->push_back(constraints_[idx]);
            }
        }
        // Issue #2277 AC1: under production defaults a delta TIMEOUT is
        // escalated to a one-shot full fixpoint (Option A). If the full
        // solve still does not reach SOLVED, the caller must treat the
        // call as failed — never as half-solved. Sandbox/dev stays a pure
        // pass-through (full_solve_total unchanged, TIMEOUT propagates
        // with the worklist as #2107 unresolved export — AC3).
        return escalate_if_production(SolveResult::TIMEOUT, unresolved_out);
    }
    return SolveResult::SOLVED;
}
// Issue #2963: local instance repair over dirty + pending_full_solve roots.
// No full constraint scan — only dirty worklist for local roots (or all
// residual dirty when no local roots). Zero-cost when no dirty and no
// pending/local roots (returns TIMEOUT so caller may full-escalate).
// Issue #3253: production reindexes unmapped INSTANCE/SUBTYPE (densify/
// steal remount can leave var_to_constraints_ incomplete) and refuses
// SOLVED while unprocessed dirty remains. Soft/Off: no extra scan.
SolveResult
ConstraintSystem::try_instance_repair_before_full(std::vector<Constraint>* unresolved_out) {
    using namespace aura::compiler::typed_audit;
    const bool hard = production_defaults_active() || get_strategy() == AuditStrategy::Full;
    if (hard) {
        // AC3: force residual dirty + reindex for remapped INSTANCE/SUBTYPE
        // endpoints missing from var_to_constraints_. Soft skips (AC4).
        const auto n = std::min(constraints_.size(), constraint_dirty_.size());
        for (std::size_t i = 0; i < n; ++i) {
            const auto& cons = constraints_[i];
            if (cons.kind != Constraint::INSTANCE && cons.kind != Constraint::SUBTYPE)
                continue;
            auto ensure = [&](TypeId id) {
                if (!id.valid())
                    return;
                const auto rep = find(id).index;
                auto& vec = var_to_constraints_[rep];
                if (std::find(vec.begin(), vec.end(), i) != vec.end())
                    return;
                vec.push_back(i);
                if (!constraint_dirty_[i]) {
                    constraint_dirty_[i] = true;
                    ++dirty_count_;
                }
                pending_full_solve_roots_.insert(rep);
            };
            ensure(cons.lhs);
            ensure(cons.rhs);
        }
    }
    const bool have_local_roots = !touched_roots_.empty() || !occurrence_priority_roots_.empty() ||
                                  !let_poly_dirty_roots_.empty() ||
                                  !pending_full_solve_roots_.empty();
    // AC4: zero cost when no TIMEOUT residual work.
    if (dirty_count_ == 0 && !have_local_roots)
        return SolveResult::TIMEOUT;
    std::vector<std::size_t> worklist;
    worklist.reserve(dirty_count_ > 0 ? dirty_count_ : 8);
    std::vector<bool> seen;
    seen.resize(std::max(constraints_.size(), constraint_dirty_.size()), false);
    auto push_dirty = [&](std::size_t idx) {
        if (idx >= constraints_.size() || idx >= constraint_dirty_.size())
            return;
        if (!constraint_dirty_[idx] || seen[idx])
            return;
        worklist.push_back(idx);
        seen[idx] = true;
    };
    if (have_local_roots && !var_to_constraints_.empty()) {
        auto collect_for_root = [&](std::uint32_t root) {
            auto it = var_to_constraints_.find(root);
            if (it == var_to_constraints_.end())
                return;
            for (auto idx : it->second)
                push_dirty(idx);
        };
        for (auto root : occurrence_priority_roots_)
            collect_for_root(root);
        for (auto root : let_poly_dirty_roots_)
            collect_for_root(root);
        for (auto root : touched_roots_)
            collect_for_root(root);
        for (auto root : pending_full_solve_roots_)
            collect_for_root(root);
        // Residual dirty still set after delta TIMEOUT — include for repair.
        for (std::size_t i = 0; i < constraint_dirty_.size(); ++i) {
            if (constraint_dirty_[i] && !seen[i])
                push_dirty(i);
        }
    } else {
        for (std::size_t i = 0; i < constraint_dirty_.size(); ++i) {
            if (constraint_dirty_[i])
                push_dirty(i);
        }
    }
    if (worklist.empty())
        return SolveResult::TIMEOUT;
    if (worklist.size() > 1) {
        // Issue #4681: score each constraint once (the comparator used to
        // recompute priority - hash probes + union-find - O(n log n) times).
        // Same keys + stable sort -> identical order.
        std::vector<std::pair<int, std::size_t>> keyed;
        keyed.reserve(worklist.size());
        for (auto idx : worklist)
            keyed.emplace_back(constraint_reverify_priority(idx), idx);
        std::stable_sort(keyed.begin(), keyed.end(),
                         [](const auto& a, const auto& b) { return a.first > b.first; });
        for (std::size_t k = 0; k < keyed.size(); ++k)
            worklist[k] = keyed[k].second;
    }
    std::size_t max_passes = solver_budget_.max_delta_passes > 0
                                 ? static_cast<std::size_t>(solver_budget_.max_delta_passes)
                                 : std::size_t{10};
    while (!worklist.empty() && max_passes-- > 0) {
        auto current = std::move(worklist);
        worklist.clear();
        const auto dirty_before = dirty_count_;
        for (auto idx : current) {
            if (idx >= constraints_.size())
                continue;
            if (idx < seen.size())
                seen[idx] = true;
            auto& cons = constraints_[idx];
            bool ok = false;
            if (cons.kind == Constraint::EQUAL)
                ok = unify(cons.lhs, cons.rhs);
            else if (cons.kind == Constraint::SUBTYPE)
                ok = consistent_subtype(cons.lhs, cons.rhs);
            else if (cons.kind == Constraint::INSTANCE) {
                bool depth_capped = false;
                ok = consistent_instance(cons.lhs, cons.rhs, 0, &depth_capped);
                if (ok && depth_capped) {
                    worklist.push_back(idx);
                    continue;
                }
            } else
                ok = consistent_unify(cons.lhs, cons.rhs);
            if (!ok) {
                if (unresolved_out)
                    unresolved_out->push_back(cons);
                return SolveResult::CONFLICT;
            }
        }
        if (dirty_count_ > dirty_before) {
            for (std::size_t i = 0; i < constraint_dirty_.size(); ++i) {
                if (!constraint_dirty_[i] || (i < seen.size() && seen[i]))
                    continue;
                bool already = std::find(worklist.begin(), worklist.end(), i) != worklist.end();
                if (!already)
                    push_dirty(i);
            }
        }
    }
    if (!worklist.empty()) {
        if (unresolved_out) {
            unresolved_out->clear();
            for (auto idx : worklist) {
                if (idx < constraints_.size())
                    unresolved_out->push_back(constraints_[idx]);
            }
        }
        return SolveResult::TIMEOUT;
    }
    // Issue #3253: worklist empty is not finally SOLVED if dirty bits
    // stayed off `seen` (re-dirtied after process, remount INSTANCE).
    // Merge residual reps into pending_full_solve_roots_ (no silent drop).
    bool unprocessed = false;
    for (std::size_t i = 0; i < constraint_dirty_.size(); ++i) {
        if (!constraint_dirty_[i])
            continue;
        if (i < seen.size() && seen[i])
            continue;
        unprocessed = true;
        if (i >= constraints_.size())
            continue;
        auto note = [&](TypeId id) {
            if (!id.valid() || !reg_.is_var(id))
                return;
            const auto rep = union_find_rep_index(id);
            if (rep != UINT32_MAX)
                pending_full_solve_roots_.insert(rep);
        };
        note(constraints_[i].lhs);
        note(constraints_[i].rhs);
        if (unresolved_out)
            unresolved_out->push_back(constraints_[i]);
    }
    if (unprocessed) {
        return SolveResult::TIMEOUT;
    }
    // Issue #3511: local cone SOLVED is not finally SOLVED until clean
    // dep-closure reverify. Keep pending/touched as reverify seeds.
    // Soft: truncated reverify still SOLVED (observe). Production/Full:
    // truncated or leftover pending → TIMEOUT so escalate_if_production
    // full-solves. Conflict on clean EQUAL after INSTANCE unify is real.
    if (!reverify_clean_constraints_for_touched())
        return SolveResult::CONFLICT;
    if (hard && (last_reverify_truncated_ || !pending_full_solve_roots_.empty()))
        return SolveResult::TIMEOUT;
    // Local cone + clean closure cleared — commit dirty bits and drain pending.
    mark_clean();
    pending_full_solve_roots_.clear();
    clear_touched_roots();
    return SolveResult::SOLVED;
}
// Issue #2277: production-default TIMEOUT escalation (Option A — issue body).
// If `prior` is SolveResult::TIMEOUT AND production_defaults_active(),
// attempt one-shot full fixpoint (this->solve(unresolved_out)); if still
// not SOLVED the caller MUST treat the call as failed (no half-solved
// ship). Under sandbox/dev this is a pure no-op pass-through, preserving
// #2107's soft TIMEOUT + unresolved-export path (AC3 invariant). Bumps
// TypedMutationAuditCounters::delta_timeout_full_solve_total on each
// escalation attempt and delta_timeout_reject_total when full solve did
// not reach SOLVED (+ per-CompilerMetrics mirror when metrics_ is wired).
// Issue #2900: SolverBudget interaction —
//   production: always escalate (budget cannot disable / allow half-solved);
//     non-default budget bumps solver_budget_full_escalate_total
//   Soft + allow_timeout_commit: keep TIMEOUT (never SOLVED); bump
//     solver_budget_timeout_export_total; #3331 quarantines live
//     priority/pending/touched/let-poly roots (not persist log)
//   Soft + default: pass-through (unchanged)
// Issue #2963: prefer_instance_repair_before_full (default true) runs
//   try_instance_repair_before_full over local dirty + pending roots
//   before full-solve; Soft never pays repair cost.
SolveResult ConstraintSystem::escalate_if_production(SolveResult prior,
                                                     std::vector<Constraint>* unresolved_out) {
    if (prior != SolveResult::TIMEOUT)
        return prior;
    auto& c = aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    const bool prod = aura::compiler::typed_audit::production_defaults_active();
    const auto budget = solver_budget_;
    // Soft + allow_timeout_commit: explicit TIMEOUT export, never SOLVED.
    // Production ignores allow_timeout_commit (cannot ship half-solved).
    // Issue #3081: infer_flat / query:type must treat this TIMEOUT as
    // non-authoritative (half-solved CS is observe-only).
    if (!prod && budget.allow_timeout_commit) {
        c.solver_budget_timeout_export_total.fetch_add(1, std::memory_order_relaxed);
        if (metrics_) {
            static_cast<struct CompilerMetrics*>(metrics_)
                ->solver_budget_timeout_export_total.fetch_add(1, std::memory_order_relaxed);
        }
        if (budget.prefer_instance_repair_before_full) {
            c.solver_budget_instance_repair_prefer_total.fetch_add(1, std::memory_order_relaxed);
            if (metrics_) {
                static_cast<struct CompilerMetrics*>(metrics_)
                    ->solver_budget_instance_repair_prefer_total.fetch_add(
                        1, std::memory_order_relaxed);
            }
        }
        // Issue #3331 / #3360: snapshot is the unresolved export above;
        // quarantine live priority/pending/touched so the next empty
        // solve_delta is not a residual seed. Discard provisional
        // OccurrenceGoals and refuse query:type export. Persist log
        // stays for Soft observe. #3169 clear_partial stays
        // Production-only (AC3).
        soft_quarantine_partial_goals_after_timeout();
        return SolveResult::TIMEOUT; // AC1: not SOLVED; unresolved already exported
    }
    if (!prod)
        return prior; // Soft default: pure pass-through (#2277 AC3 / #2963 AC2)
    // Production: prefer local instance repair before full-solve (#2963).
    // Soft path above already returned — repair never runs under Soft.
    if (budget.prefer_instance_repair_before_full) {
        c.solver_budget_instance_repair_prefer_total.fetch_add(1, std::memory_order_relaxed);
        if (metrics_) {
            static_cast<struct CompilerMetrics*>(metrics_)
                ->solver_budget_instance_repair_prefer_total.fetch_add(1,
                                                                       std::memory_order_relaxed);
        }
        const bool have_work = dirty_count_ > 0 || !pending_full_solve_roots_.empty() ||
                               !touched_roots_.empty() || !occurrence_priority_roots_.empty() ||
                               !let_poly_dirty_roots_.empty();
        if (have_work) {
            c.delta_instance_repair_total.fetch_add(1, std::memory_order_relaxed);
            if (metrics_) {
                static_cast<struct CompilerMetrics*>(metrics_)
                    ->delta_instance_repair_total.fetch_add(1, std::memory_order_relaxed);
            }
            if (unresolved_out)
                unresolved_out->clear();
            const SolveResult repaired = try_instance_repair_before_full(unresolved_out);
            if (repaired == SolveResult::SOLVED) {
                // Issue #3253: re-sample residual dirty / pending after
                // local cone SOLVED. Densify/steal remount or injected
                // leftover must not stamp green. Soft never reaches here.
                if (dirty_count_ != 0 || !pending_full_solve_roots_.empty()) {
                    handoff_locality_residual_to_pending();
                    // Fall through to full escalate (not finally SOLVED).
                } else {
                    c.delta_instance_repair_resolved_total.fetch_add(1, std::memory_order_relaxed);
                    if (metrics_) {
                        static_cast<struct CompilerMetrics*>(metrics_)
                            ->delta_instance_repair_resolved_total.fetch_add(
                                1, std::memory_order_relaxed);
                    }
                    // Local repair SOLVED — no full-solve, no half-ship.
                    return SolveResult::SOLVED;
                }
            }
            if (repaired == SolveResult::CONFLICT) {
                // Local conflict is definitive; do not half-ship.
                c.delta_timeout_reject_total.fetch_add(1, std::memory_order_relaxed);
                if (metrics_) {
                    static_cast<struct CompilerMetrics*>(metrics_)
                        ->delta_timeout_reject_total.fetch_add(1, std::memory_order_relaxed);
                }
                // Issue #3169: clear any partial goal / unresolved state
                // before returning (uniform enforcement on every
                // Production exit path — I3 半解不得出厂).
                clear_partial_goals_and_unresolved();
                return SolveResult::CONFLICT;
            }
            // TIMEOUT residual → full escalate after repair.
            c.delta_timeout_full_after_repair_total.fetch_add(1, std::memory_order_relaxed);
            if (metrics_) {
                static_cast<struct CompilerMetrics*>(metrics_)
                    ->delta_timeout_full_after_repair_total.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    // Production: always escalate full when residual remains (budget cannot
    // disable / allow half-solved). Non-default budget notes Agent override.
    if (!budget.is_default()) {
        c.solver_budget_full_escalate_total.fetch_add(1, std::memory_order_relaxed);
        if (metrics_) {
            static_cast<struct CompilerMetrics*>(metrics_)
                ->solver_budget_full_escalate_total.fetch_add(1, std::memory_order_relaxed);
        }
    }
    // Issue #2308: mark the CS as production-escalated so the next
    // SolverSnapshot exposes production_escalated == true without
    // re-running escalate_if_production (which mutates state).
    production_escalated_ = true;
    c.delta_timeout_full_solve_total.fetch_add(1, std::memory_order_relaxed);
    if (metrics_) {
        static_cast<struct CompilerMetrics*>(metrics_)->delta_timeout_full_solve_total.fetch_add(
            1, std::memory_order_relaxed);
    }
    SolveResult full = solve(unresolved_out);
    if (full != SolveResult::SOLVED) {
        c.delta_timeout_reject_total.fetch_add(1, std::memory_order_relaxed);
        if (metrics_) {
            static_cast<struct CompilerMetrics*>(metrics_)->delta_timeout_reject_total.fetch_add(
                1, std::memory_order_relaxed);
        }
        // Issue #3169: clear any partial goal / unresolved state before
        // returning (uniform enforcement on every Production exit path —
        // I3 半解不得出厂). unresolved_out was just populated by the
        // failed full solve; drop it + reset goal state so subsequent
        // query:type / Agent loops don't treat stale partial CS as
        // authoritative.
        clear_partial_goals_and_unresolved();
    }
    return full;
}
// Issue #2913: solve_delta locality SLO (anti silent under-constrain).
// Soft vs production table:
//   Soft + residual          → observe + allow (return prior SOLVED)
//   production / Full + residual → escalate full solve; reject if unsolved
//   production + budget N>0 + residual≤N → keep SOLVED + pending handoff (#2994)
//   production + budget 0     → #2913 escalate (compat)
//   clean local (no residual) → zero cost pass-through
// TIMEOUT residual is already escalated by escalate_if_production (#2277);
// this gate only fires on SOLVED with deferred dirty (locality prune miss).
void ConstraintSystem::handoff_locality_residual_to_pending() {
    auto note = [this](TypeId id) {
        if (!id.valid() || !reg_.is_var(id))
            return;
        const auto rep = union_find_rep_index(id);
        if (rep != UINT32_MAX)
            pending_full_solve_roots_.insert(rep);
    };
    const auto n = std::min(constraint_dirty_.size(), constraints_.size());
    for (std::size_t i = 0; i < n; ++i) {
        if (!constraint_dirty_[i])
            continue;
        note(constraints_[i].lhs);
        note(constraints_[i].rhs);
    }
}
// Issue #3169: production fail-closed after TIMEOUT / instance-repair
// failure — clear any partial goal / unresolved state that would
// otherwise leak into subsequent query:type / Agent loops. Called from
// escalate_if_production on every Production exit path where the
// post-repair full solve did not reach SOLVED (or repair itself
// returned CONFLICT). Counter only bumps under production_defaults
// _active() (Soft / Off / unit-test default untouched, AC2). Quiet:
// zero extra work on the happy SOLVED path (gated on production +
// non-SOLVED condition, AC3).
void ConstraintSystem::clear_partial_goals_and_unresolved() noexcept {
    if (!aura::compiler::typed_audit::production_defaults_active())
        return;
    touched_roots_.clear();
    pending_full_solve_roots_.clear();
    occurrence_priority_roots_.clear();
    let_poly_dirty_roots_.clear();
    // Issue #3757: lockstep empty worklist — dirty_count_==0 with leftover
    // constraint_dirty_ bits let the next solve_delta vacuous-SOLVE.
    mark_clean();
    dirty_count_ = 0; // keep #3169 linter needle
    if (!constraints_.empty())
        pending_full_after_partial_clear_ = true;
    production_escalated_ = true;
    if (metrics_) {
        static_cast<struct CompilerMetrics*>(metrics_)->solve_delta_partial_cleared_total.fetch_add(
            1, std::memory_order_relaxed);
    }
}
// Issue #3331: Soft + allow_timeout_commit TIMEOUT must not leave
// priority/pending/touched/let-poly roots Agent-observable as live
// work. Same four sets as #3169 Production clear, plus dirty_count_.
// Does not clear occurrence_persist_log_ (Soft observe continuity).
// Production early-returns — hard clear stays #3169. Zero extra when
// the sets are already empty (AC: no atomic bump on empty).
void ConstraintSystem::soft_quarantine_partial_goals_after_timeout() noexcept {
    if (aura::compiler::typed_audit::production_defaults_active())
        return;
    const bool have = dirty_count_ != 0 || !touched_roots_.empty() ||
                      !pending_full_solve_roots_.empty() || !occurrence_priority_roots_.empty() ||
                      !let_poly_dirty_roots_.empty() || !occurrence_goals_.empty();
    if (!have)
        return;
    touched_roots_.clear();
    pending_full_solve_roots_.clear();
    occurrence_priority_roots_.clear();
    let_poly_dirty_roots_.clear();
    dirty_count_ = 0;
    // Issue #3360: drop live provisional OccurrenceGoals so query:type
    // cannot observe half-solved narrowing. Persist snapshot stays
    // (#3331 observe continuity); discard restores last durable if any.
    (void)discard_provisional_occurrence_goals();
    aura::compiler::typed_audit::g_type_export_soft_refuse_observe_total.fetch_add(
        1, std::memory_order_relaxed);
    auto& c = aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    c.solve_delta_soft_timeout_quarantine_total.fetch_add(1, std::memory_order_relaxed);
    if (metrics_) {
        static_cast<struct CompilerMetrics*>(metrics_)
            ->solve_delta_soft_timeout_quarantine_total.fetch_add(1, std::memory_order_relaxed);
    }
}
SolveResult
ConstraintSystem::escalate_locality_slo_if_production(SolveResult prior,
                                                      std::vector<Constraint>* unresolved_out) {
    // Quiet path: fully local SOLVED with no deferred dirty.
    if (prior != SolveResult::SOLVED)
        return prior;
    if (last_locality_pruned_ == 0 && dirty_count_ == 0)
        return prior;
    auto& c = aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    const bool hard = aura::compiler::typed_audit::production_defaults_active() ||
                      aura::compiler::typed_audit::get_strategy() ==
                          aura::compiler::typed_audit::AuditStrategy::Full;
    if (!hard) {
        // Soft: observe residual under-constrain, allow SOLVED (Agents may
        // drain pending_full_solve_roots_ on a later delta — #1871).
        c.solve_delta_locality_slo_observe_total.fetch_add(1, std::memory_order_relaxed);
        if (metrics_) {
            static_cast<struct CompilerMetrics*>(metrics_)
                ->solve_delta_locality_slo_observe_total.fetch_add(1, std::memory_order_relaxed);
        }
        return prior;
    }
    // Issue #2994: production residual ≤ Agent budget → keep SOLVED and
    // hand off roots to pending_full_solve (next solve_delta consumes).
    // budget 0 = #2913 compat (always escalate). No half-solved ship:
    // dirty bits stay set; pending records the handoff.
    const auto residual = last_locality_pruned_ > 0 ? last_locality_pruned_ : dirty_count_;
    const auto budget = solver_budget_.max_locality_residual;
    if (budget > 0 && residual > 0 && residual <= static_cast<std::size_t>(budget)) {
        if (solver_budget_.prefer_pending_roots_next) {
            handoff_locality_residual_to_pending();
            if (!pending_full_solve_roots_.empty()) {
                c.delta_locality_budget_pending_handoff_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
                if (metrics_) {
                    static_cast<struct CompilerMetrics*>(metrics_)
                        ->delta_locality_budget_pending_handoff_total.fetch_add(
                            1, std::memory_order_relaxed);
                }
            }
        }
        c.delta_locality_budget_allow_total.fetch_add(1, std::memory_order_relaxed);
        if (metrics_) {
            static_cast<struct CompilerMetrics*>(metrics_)
                ->delta_locality_budget_allow_total.fetch_add(1, std::memory_order_relaxed);
        }
        // Issue #3307: hard-latch the pending-full-solve residual face
        // under production / Full so commit_readiness_live_policy()
        // (which reads pending_full_solve_residual_face_hit()) denies
        // IR entry / query:* stamps between this SOLVED return and the
        // next outermost/composite drain_pending_full_solve_before_commit.
        // Without this, mid-batch IR / Agent poll observes SOLVED face +
        // empty residual face while CS still has dirty + pending roots.
        // Soft path: keep observe-only (no hard latch) per AC4 — single
        // production_defaults_active load decides.
        if (hard) {
            aura::compiler::typed_audit::note_pending_full_solve_residual(residual, /*hard=*/true);
        }
        return prior;
    }
    if (budget > 0) {
        c.delta_locality_budget_escalate_total.fetch_add(1, std::memory_order_relaxed);
        if (metrics_) {
            static_cast<struct CompilerMetrics*>(metrics_)
                ->delta_locality_budget_escalate_total.fetch_add(1, std::memory_order_relaxed);
        }
    }
    // production / Full: escalate to full solve — never silent-green residual.
    production_escalated_ = true;
    c.solve_delta_locality_escalate_total.fetch_add(1, std::memory_order_relaxed);
    if (metrics_) {
        auto* m = static_cast<struct CompilerMetrics*>(metrics_);
        m->solve_delta_locality_escalate_total.fetch_add(1, std::memory_order_relaxed);
        m->solve_delta_locality_slo_wired.store(1, std::memory_order_relaxed);
    }
    SolveResult full = solve(unresolved_out);
    if (full != SolveResult::SOLVED) {
        c.solve_delta_locality_reject_total.fetch_add(1, std::memory_order_relaxed);
        if (metrics_) {
            static_cast<struct CompilerMetrics*>(metrics_)
                ->solve_delta_locality_reject_total.fetch_add(1, std::memory_order_relaxed);
        }
    } else {
        // Full SOLVED clears residual locality snapshot for commit_readiness.
        last_locality_pruned_ = 0;
    }
    return full;
}
SolveResult
ConstraintSystem::drain_pending_full_solve_before_commit(std::vector<Constraint>* unresolved_out) {
    using namespace aura::compiler::typed_audit;
    const auto pending = pending_full_solve_roots_.size();
    const auto loc = last_locality_pruned_;
    if (pending == 0 && loc == 0) {
        if (dirty_count_ == 0) {
            // Issue #4375: a prior solve_delta postlude may have latched the
            // pending residual face while leftover existed; once the state is
            // truly clean the latch is stale (nothing is pending anymore) —
            // clear it so the depth==0 real-quiet face does not refuse
            // typed-entry forever (the latch's own contract covers the
            // window BETWEEN the SOLVED-with-leftover return and this drain;
            // measured: the #4349 re-bind retry could never recover without
            // this clear).
            note_pending_full_solve_residual(0, true);
            return SolveResult::SOLVED; // Quiet: two size reads, no extra atomics.
        }
        // Issue #3253: dirty residual with empty pending/locality
        // (repair SOLVED + remount INSTANCE, or leftover TIMEOUT dirty).
        // Production/Full hard-reject without a second full solve (stamp
        // gate; repair already had its chance). Soft: observe-allow.
        const auto dirty_residual = dirty_count_;
        const bool hard_dirty =
            production_defaults_active() || get_strategy() == AuditStrategy::Full;
        if (!hard_dirty) {
            g_pending_full_solve_residual_observe_total.fetch_add(1, std::memory_order_relaxed);
            note_pending_full_solve_residual(dirty_residual, false);
            return SolveResult::SOLVED;
        }
        g_pending_full_solve_residual_reject_total.fetch_add(1, std::memory_order_relaxed);
        note_pending_full_solve_residual(dirty_residual > 0 ? dirty_residual : 1, true);
        return SolveResult::TIMEOUT;
    }
    const auto residual = pending + loc + dirty_count_;
    const bool hard = production_defaults_active() || get_strategy() == AuditStrategy::Full;
    if (!hard) {
        g_pending_full_solve_residual_observe_total.fetch_add(1, std::memory_order_relaxed);
        note_pending_full_solve_residual(residual, false);
        return SolveResult::SOLVED;
    }
    g_pending_full_solve_residual_escalate_total.fetch_add(1, std::memory_order_relaxed);
    SolveResult r = SolveResult::SOLVED;
    if (loc > 0)
        r = escalate_locality_slo_if_production(SolveResult::SOLVED, unresolved_out);
    if (r == SolveResult::SOLVED &&
        (!pending_full_solve_roots_.empty() || last_locality_pruned_ > 0))
        r = escalate_if_production(SolveResult::TIMEOUT, unresolved_out);
    if (r == SolveResult::SOLVED) {
        pending_full_solve_roots_.clear();
        last_locality_pruned_ = 0;
        note_pending_full_solve_residual(0, true);
        return r;
    }
    g_pending_full_solve_residual_reject_total.fetch_add(1, std::memory_order_relaxed);
    // Latch the pre-escalate residual. #3169 clear_partial may have
    // emptied pending_full_solve_roots_ on CONFLICT; Agents still need
    // the reject face + last count (#3031 / #3190).
    note_pending_full_solve_residual(residual > 0 ? residual : 1, true);
    return r == SolveResult::CONFLICT ? r : SolveResult::TIMEOUT;
}
// Issue #2308: Agent-stable SolverSnapshot — pure read of cs state.
// Mirrors SolveDeltaOccurrenceResult::unresolved_affected_nodes sample
// cap (kAffectedSampleCap = 16) so repair_nodes stays small enough for
// the query ring. When `last` is null the snapshot still reports
// blame / truncated_reverify / provenance_continuity / production_escalated
// from the live CS state (useful for boundary type-proof gates that
// haven't called solve_delta_occurrence yet).
constexpr std::size_t kSolverSnapshotRepairCap = 16;
SolverSnapshot snapshot_constraint_system(ConstraintSystem& cs,
                                          const SolveDeltaOccurrenceResult* last) {
    SolverSnapshot s;
    s.blame = cs.last_blame_chain();
    s.provenance_continuity = s.blame.is_complete() || s.blame.complete;
    s.truncated_reverify = s.blame.truncated_reverify || cs.last_reverify_truncated();
    s.unscanned_constraint_count = s.blame.unscanned_constraint_count != 0
                                       ? s.blame.unscanned_constraint_count
                                       : cs.last_reverify_unscanned();
    s.production_escalated = cs.production_escalated();
    if (last) {
        s.status = last->status;
        s.unresolved = last->unresolved;
        // Issue #2643: mirror bounded INSTANCE depth-cap hint sample so
        // commit gates / boundary type-proof reads see the same surface
        // as solve_delta_occurrence (TIMEOUT path only).
        s.instance_repair_hints = last->instance_repair_hints;
        // Unique affected_node ids across unresolved + blame frames —
        // matches SolveDeltaOccurrenceResult::unresolved_affected_nodes
        // shape (Agent repair set, no free-form parsing required).
        std::unordered_set<std::uint32_t> seen;
        auto push_node = [&](std::uint32_t n) {
            if (n == 0 || !seen.insert(n).second)
                return;
            if (s.repair_nodes.size() >= kSolverSnapshotRepairCap)
                return;
            s.repair_nodes.push_back(n);
        };
        for (const auto& c : last->unresolved)
            push_node(c.affected_node);
        for (const auto& f : s.blame.frames)
            push_node(f.affected_node);
    }
    return s;
}
// Issue #2458: Soft observe vs production full-solve/reject on truncated
// reverify or incomplete non-vacuous blame (anti half-green commit).
TruncateCommitGateResult commit_ok_after_delta_snapshot(ConstraintSystem& cs,
                                                        const SolveDeltaOccurrenceResult* last,
                                                        std::vector<Constraint>* unresolved_out) {
    TruncateCommitGateResult r;
    r.snap = snapshot_constraint_system(cs, last);
    // Vacuous empty blame (no frames, not complete/partial) is exempt —
    // same non-vacuous rule as composite_txn_commit #2221.
    const auto& blame = r.snap.blame;
    const bool blame_nonvacuous = !blame.frames.empty() || blame.complete || blame.partial ||
                                  r.snap.truncated_reverify ||
                                  r.snap.unscanned_constraint_count > 0;
    const bool blame_bad = blame_nonvacuous && !blame.is_complete();
    const bool bad = r.snap.truncated_reverify || blame_bad;
    if (!bad) {
        // AC4: happy path — no extra full solve.
        return r;
    }
    auto& c = aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    const bool hard = aura::compiler::typed_audit::truncate_commit_hard_enabled();
    if (!hard) {
        // AC1 Soft: observe only; commit may still succeed.
        c.truncate_commit_observe_total.fetch_add(1, std::memory_order_relaxed);
        r.observed = true;
        r.allow = true;
        return r;
    }
    // AC2/AC3 Hard: one full fixpoint attempt (mirror #2277 escalate body).
    r.attempted_full_solve = true;
    const SolveResult full = cs.solve(unresolved_out);
    if (full == SolveResult::SOLVED)
        cs.note_full_solve_cleared_truncation();
    r.snap = snapshot_constraint_system(cs, last);
    const auto& blame2 = r.snap.blame;
    const bool blame2_nonvacuous = !blame2.frames.empty() || blame2.complete || blame2.partial ||
                                   r.snap.truncated_reverify ||
                                   r.snap.unscanned_constraint_count > 0;
    const bool still_bad = (full != SolveResult::SOLVED) || r.snap.truncated_reverify ||
                           (blame2_nonvacuous && !blame2.is_complete());
    if (still_bad) {
        c.truncate_commit_reject_total.fetch_add(1, std::memory_order_relaxed);
        r.rejected = true;
        r.allow = false;
        r.snap.status = full;
    } else {
        c.truncate_commit_full_solve_recover_total.fetch_add(1, std::memory_order_relaxed);
        r.recovered = true;
        r.allow = true;
        r.snap.status = SolveResult::SOLVED;
    }
    return r;
}
// Issue #1414: hash helpers for solved_delta_cache_ in
// CompilerService. FNV-1a 64-bit hash, deterministic across
// processes (no address-based mixing).
//
// compute_dirty_set_hash hashes the indices + content of all
// currently-dirty constraints. Two dirty sets with the same
// indices + kind + lhs + rhs hash identically, so a re-solve
// on the same dirty set hits the cache. Adding a new
// constraint via add_delta changes the dirty set, changing
// the hash, causing a cache miss (correct).
//
// compute_vars_hash hashes the Union-Find state (parent_,
// binding_, rank_) at the time of the call. Captures the
// "starting state" of the solver so cache invalidates when
// bindings have changed since the last cached solve.
std::uint64_t ConstraintSystem::compute_dirty_set_hash() const {
    std::uint64_t h = 1469598103934665603ull; // FNV offset basis
    auto mix = [&h](std::uint64_t v) {
        h ^= v;
        h *= ::aura::compiler::hash::kFnvPrime; // FNV prime
    };
    for (std::size_t i = 0; i < constraint_dirty_.size(); ++i) {
        if (constraint_dirty_[i] && i < constraints_.size()) {
            mix(static_cast<std::uint64_t>(i));
            const auto& c = constraints_[i];
            mix(static_cast<std::uint64_t>(c.kind));
            // TypeId is {index, generation}; combine both
            // to detect re-binding that changes either field.
            mix((static_cast<std::uint64_t>(c.lhs.index) << ::aura::scale::kBits32) |
                static_cast<std::uint64_t>(c.lhs.generation));
            mix((static_cast<std::uint64_t>(c.rhs.index) << ::aura::scale::kBits32) |
                static_cast<std::uint64_t>(c.rhs.generation));
        }
    }
    return h;
}
std::uint64_t ConstraintSystem::compute_vars_hash() const {
    std::uint64_t h = 1469598103934665603ull;
    auto mix = [&h](std::uint64_t v) {
        h ^= v;
        h *= ::aura::compiler::hash::kFnvPrime;
    };
    // parent_ / binding_ / rank_ are the #4310 test mirror (usually empty
    // in a real solve). The solver state is uf_sparse_, mixed in index
    // order so the cache key does not depend on bucket order.
    for (auto p : parent_) {
        mix(static_cast<std::uint64_t>(static_cast<std::int64_t>(p)));
    }
    for (auto b : binding_) {
        mix((static_cast<std::uint64_t>(b.index) << ::aura::scale::kBits32) |
            static_cast<std::uint64_t>(b.generation));
    }
    for (auto r : rank_) {
        mix(static_cast<std::uint64_t>(r));
    }
    std::vector<std::uint32_t> keys;
    keys.reserve(uf_sparse_.size());
    for (const auto& [k, _] : uf_sparse_)
        keys.push_back(k);
    std::sort(keys.begin(), keys.end());
    for (auto k : keys) {
        const auto& s = uf_sparse_.at(k);
        mix(static_cast<std::uint64_t>(k));
        mix(static_cast<std::uint64_t>(static_cast<std::int64_t>(s.parent)));
        mix(static_cast<std::uint64_t>(s.rank));
        mix((static_cast<std::uint64_t>(s.binding.index) << ::aura::scale::kBits32) |
            static_cast<std::uint64_t>(s.binding.generation));
    }
    return h;
}
void ConstraintSystem::clear() {
    constraints_.clear();
    // Issue #4598: solver slots. parent_ stays the test mirror; its
    // assign is O(grow_union_find_for_test), not O(registry).
    uf_sparse_.clear();
    parent_.assign(parent_.size(), -1);
    rank_.assign(rank_.size(), 0);
    binding_.assign(binding_.size(), TypeId{});
    // Issue #148: reset delta tracking.
    constraint_dirty_.clear();
    dirty_count_ = 0;
    // Issue #409: reset the reverse map.
    var_to_constraints_.clear();
    // Issue #466 / #745 / #1617: reset touched + occurrence + Let-Poly roots.
    touched_roots_.clear();
    occurrence_priority_roots_.clear();
    let_poly_dirty_roots_.clear();
    // Issue #1871: reset pending full-solve backlog.
    pending_full_solve_roots_.clear();
    // Issue #1529: reset blame provenance context (keep last dump
    // readable until next conflict — only clear active stamps).
    active_predicate_cond_node_ = 0;
    active_affected_node_ = 0;
    blame_affected_nodes_.clear();
    fresh_counter_ = 0;
    first_free_var_ = 0;
}
// Issue #2180 / #2262: absorb post-partial delta state into the long-lived
// TypeChecker::solve_delta_cs_ (single fact source for all typed_mutate /
// composite_txn_commit paths — not a process-global singleton).
//
// Idempotent under multi-round import: dirty constraints are re-added via
// add_delta (duplicate EQUAL work is cheap / solve-side deduped); root sets
// are std::unordered_set unions. Safe to call after every infer_flat_partial.
void ConstraintSystem::import_delta_marks_from(ConstraintSystem& src) {
    if (this == &src)
        return;
    // Preserve / advance mutation anchors for continuity (#2024).
    // Issue #2307: retained_mutation_id() is forensic-only and NOT
    // seeded into this CS — occurrence_goals_ is the sole authority
    // for cross-delta continuity (AC1). Live goals are re-imported
    // below via note_occurrence_goal (or via the bulk path) so the
    // receiving CS has a self-contained OccurrenceGoal table.
    if (src.active_mutation_id() != 0)
        set_active_mutation_id(src.active_mutation_id());
    if (src.active_predicate_cond_node() != 0 || src.active_affected_node() != 0) {
        set_active_blame_context(src.active_predicate_cond_node(), src.active_affected_node());
    }
    // Issue #4682: once every held constraint is solved (no dirty bit, no
    // #3169 leftover latch), a solved EQUAL / CONSISTENT row has already
    // written its bindings into Union-Find; keeping it only costs scan
    // time, and every partial re-imports its boundary's rows (most of
    // them duplicates), so the table grew per rebind forever. Drop those
    // before the next import. SUBTYPE / INSTANCE rows are kept (reverse
    // map rebuilt). Union-Find, roots and occurrence goals are untouched.
    if (dirty_count_ == 0 && !pending_full_after_partial_clear_ && !constraints_.empty()) {
        std::size_t keep = 0;
        for (std::size_t i = 0; i < constraints_.size(); ++i) {
            if (constraints_[i].kind == Constraint::EQUAL ||
                constraints_[i].kind == Constraint::CONSISTENT)
                continue;
            if (keep != i)
                constraints_[keep] = std::move(constraints_[i]);
            ++keep;
        }
        if (keep != constraints_.size()) {
            constraints_.resize(keep);
            constraint_dirty_.assign(keep, false);
            var_to_constraints_.clear();
            for (std::size_t i = 0; i < keep; ++i) {
                const auto& c = constraints_[i];
                if (c.lhs.valid())
                    var_to_constraints_[find(c.lhs).index].push_back(i);
                if (c.rhs.valid())
                    var_to_constraints_[find(c.rhs).index].push_back(i);
            }
        }
    }
    // Re-add dirty constraints so solve_delta has real work (not empty CS).
    const auto n = src.constraints_.size();
    for (std::size_t i = 0; i < n; ++i) {
        if (i < src.constraint_dirty_.size() && src.constraint_dirty_[i])
            add_delta(src.constraints_[i]);
    }
    // Priority / touched roots for occurrence + let-poly + reverify.
    for (auto r : src.occurrence_priority_roots_)
        occurrence_priority_roots_.insert(r);
    for (auto r : src.let_poly_dirty_roots_)
        let_poly_dirty_roots_.insert(r);
    for (auto r : src.touched_roots_)
        touched_roots_.insert(r);
    // Issue #2278: replay live OccurrenceGoal records so the
    // post-partial CS still feeds solve_delta_occurrence priority
    // after clear_blame_context (AC1). Goals with epoch == 0 are
    // untagged sentinels and survive prune; tagged goals (epoch > 0)
    // survive only while current_epoch_ hasn't advanced past them.
    for (const auto& g : src.occurrence_goals_)
        occurrence_goals_.push_back(g);
    // Issue #3005: keep ADT exhaustiveness goals + pending reverify
    // roots on the long-lived CS so solve_delta / next partial still
    // sees the dirty-cone obligation (not a Soft-only TLS flash).
    for (const auto& g : src.adt_match_goals_)
        note_adt_match_goal(g.match_node, g.adt_type_id, g.covered_variants_hash);
    for (auto id : src.adt_reverify_roots_)
        adt_reverify_roots_.insert(id);
}
// ── P0-3: scratch TypeSink / TypeScratchScope ───────────────────
TypeSink::TypeSink(TypeRegistry& base, TypeRegistry& overlay, bool enabled)
    : base_(base)
    , overlay_(overlay)
    , enabled_(enabled) {}
void TypeSink::set_normalizer(std::function<TypeId(TypeId)> fn) {
    normalizer_ = std::move(fn);
}
TypeId TypeSink::canonical_bound(std::uint32_t depth) {
    if (depth >= canonical_.size())
        canonical_.resize(depth + 1);
    if (!canonical_[depth].valid())
        canonical_[depth] = base_.canonical_bound_var(depth);
    return canonical_[depth];
}
TypeId TypeSink::map(TypeId id) {
    if (!enabled_ || !id.valid() || !overlay_.is_scratch_index(id.index))
        return id;
    if (normalizer_)
        id = normalizer_(id);
    if (!id.valid() || !overlay_.is_scratch_index(id.index))
        return id;
    return map_impl(id, 0);
}
TypeId TypeSink::map_var_identity(TypeId id) {
    if (!enabled_ || !id.valid() || !overlay_.is_scratch_index(id.index))
        return id;
    for (auto it = bound_.rbegin(); it != bound_.rend(); ++it)
        if (it->scratch == id.index)
            return it->global;
    if (auto it = memo_.find(id.index); it != memo_.end())
        return it->second;
    if (overlay_.tag_of(id) == TypeTag::TYPE_VAR) {
        // Issue #5990/#5280: an occurrence goal's `var` is an identity, not
        // a concrete resolved type. Normalizing it to Dynamic made the replay
        // consistent_unify(Dynamic, refined) drift and turn the type-proof
        // gate into CONFLICT. Keep a stable global variable for the scratch
        // identity; refined still goes through map()/normalization.
        TypeId out = base_.make_var(std::string(overlay_.name_of(id)));
        memo_[id.index] = out;
        ++residual_vars_;
        return out;
    }
    return map(id);
}
std::uint32_t TypeSink::map_index(std::uint32_t index) {
    if (!enabled_ || !overlay_.is_scratch_index(index))
        return index;
    const auto mapped = map(TypeId{index, overlay_.generation()});
    return mapped.valid() ? mapped.index : 0;
}
std::optional<std::uint32_t> TypeSink::map_var_index(std::uint32_t index) {
    if (!enabled_ || !overlay_.is_scratch_index(index))
        return index;
    if (auto it = memo_.find(index); it != memo_.end())
        return it->second.index;
    return std::nullopt;
}
TypeId TypeSink::map_impl(TypeId id, std::uint32_t depth) {
    if (normalizer_) {
        const TypeId normalized = normalizer_(id);
        if (normalized != id) {
            if (!normalized.valid() || !overlay_.is_scratch_index(normalized.index))
                return normalized;
            id = normalized;
        }
    }
    if (!overlay_.is_scratch_index(id.index))
        return id;
    if (depth > ::aura::scale::kBits64) {
        ++depth_cap_total_;
        return base_.dynamic_type();
    }
    for (auto it = bound_.rbegin(); it != bound_.rend(); ++it)
        if (it->scratch == id.index)
            return it->global;
    if (bound_.empty()) {
        if (auto it = memo_.find(id.index); it != memo_.end())
            return it->second;
    }
    const auto tag = overlay_.tag_of(id);
    TypeId out{};
    switch (tag) {
        case TypeTag::TYPE_VAR:
            // Residual: the constraint system did not resolve this var.
            // Keep a global identity so cross-boundary blame still works.
            out = base_.make_var(std::string(overlay_.name_of(id)));
            ++residual_vars_;
            break;
        case TypeTag::FUNC: {
            const auto* f = overlay_.func_of(id);
            if (f == nullptr)
                return base_.dynamic_type();
            std::vector<TypeId> args;
            args.reserve(f->args.size());
            for (auto a : f->args)
                args.push_back(map_impl(a, depth + 1));
            out = base_.register_func(std::move(args), map_impl(f->ret, depth + 1), f->variadic);
            break;
        }
        case TypeTag::FORALL: {
            const auto* f = overlay_.forall_of(id);
            if (f == nullptr)
                return base_.dynamic_type();
            const auto q = canonical_bound(static_cast<std::uint32_t>(bound_.size()));
            bound_.push_back({f->var.index, q});
            const auto body = map_impl(f->body, depth + 1);
            bound_.pop_back();
            out = base_.register_forall(q, body);
            break;
        }
        case TypeTag::LINEAR: {
            const auto* l = overlay_.linear_of(id);
            out = l ? base_.register_linear(map_impl(l->inner, depth + 1)) : base_.dynamic_type();
            break;
        }
        case TypeTag::MODULE: {
            const auto* m = overlay_.module_of(id);
            if (m == nullptr)
                return base_.dynamic_type();
            ModuleType mt;
            mt.type_params = m->type_params;
            for (const auto& [name, t] : m->members)
                mt.members.push_back({name, map_impl(t, depth + 1)});
            for (auto t : m->type_param_vars)
                mt.type_param_vars.push_back(map_impl(t, depth + 1));
            out = base_.register_module(std::move(mt));
            break;
        }
        case TypeTag::RECORD: {
            const auto* r = overlay_.record_of(id);
            if (r == nullptr)
                return base_.dynamic_type();
            RecordType rt;
            for (const auto& [name, t] : r->fields)
                rt.fields.push_back({name, map_impl(t, depth + 1)});
            out = base_.register_record(std::move(rt));
            break;
        }
        case TypeTag::VARIANT: {
            const auto* v = overlay_.variant_of(id);
            if (v == nullptr)
                return base_.dynamic_type();
            VariantType vt;
            for (const auto& [name, fields] : v->variants) {
                std::vector<TypeId> mapped;
                mapped.reserve(fields.size());
                for (auto t : fields)
                    mapped.push_back(map_impl(t, depth + 1));
                vt.variants.push_back({name, std::move(mapped)});
            }
            out = base_.register_variant(std::move(vt));
            break;
        }
        case TypeTag::EFFECT: {
            const auto* e = overlay_.effect_of(id);
            out = e ? base_.register_effect(e->name, map_impl(e->arg, depth + 1))
                    : base_.dynamic_type();
            break;
        }
        case TypeTag::CAPABILITY: {
            const auto* c = overlay_.capability_of(id);
            out = c ? base_.register_capability(c->effects, c->is_unrestricted)
                    : base_.dynamic_type();
            break;
        }
        default:
            out = base_.register_type(tag, std::string(overlay_.name_of(id)));
            break;
    }
    if (bound_.empty())
        memo_[id.index] = out;
    ++mapped_total_;
    return out;
}
void TypeSink::rewrite_flat(aura::ast::FlatAST& flat) {
    if (!enabled_)
        return;
    for (aura::ast::NodeId id = 0; id < flat.size(); ++id) {
        const auto tid = flat.type_id(id);
        if (overlay_.is_scratch_index(tid)) {
            const auto mapped = map(TypeId{tid, overlay_.generation()});
            flat.set_type_with_gen(id, mapped.valid() ? mapped.index : 0, flat.type_cache_gen(id));
        }
        if (const auto* mi = flat.get_match_info(id);
            mi != nullptr && overlay_.is_scratch_index(mi->subject_type_id)) {
            aura::ast::MatchClauseInfo copy = *mi;
            copy.subject_type_id = map_index(mi->subject_type_id);
            flat.set_match_info(id, std::move(copy));
        }
    }
}
void TypeSink::clear_flat(aura::ast::FlatAST& flat) {
    if (!enabled_)
        return;
    for (aura::ast::NodeId id = 0; id < flat.size(); ++id) {
        if (overlay_.is_scratch_index(flat.type_id(id))) {
            flat.set_type_with_gen(id, 0, 0);
            flat.mark_dirty(id);
        }
        if (const auto* mi = flat.get_match_info(id);
            mi != nullptr && overlay_.is_scratch_index(mi->subject_type_id)) {
            aura::ast::MatchClauseInfo copy = *mi;
            copy.subject_type_id = 0;
            flat.set_match_info(id, std::move(copy));
        }
    }
}
void TypeSink::rewrite_coercions(CoercionMap& map) {
    if (!enabled_)
        return;
    for (auto& entry : map.entries_mut()) {
        if (entry.type_id != 0 && overlay_.is_scratch_index(entry.type_id))
            entry.type_id = map_index(entry.type_id);
    }
}
TypeScratchScope::TypeScratchScope(TypeRegistry& base, aura::ast::FlatAST& flat,
                                   bool enable_partial_scratch)
    : base_(&base)
    , flat_(&flat) {
    const char* env = std::getenv("AURA_TYPE_SCRATCH");
    const bool env_on = env != nullptr && std::string_view(env) == "1";
    const bool env_off = env != nullptr && std::string_view(env) == "0";
    // Issue #5990: partial inference is the TypeRegistry growth source; its
    // ephemeral vars are safe to keep in the reclaimable overlay. Full
    // type_check_flat_pure keeps the opt-in env gate (#5280 regression).
    const bool want = env_on || (enable_partial_scratch && !env_off);
    // The primitive env is built once per global generation and cached on
    // the base. If it is absent this call is the first user and must keep
    // registering into the base, or the cache would own scratch ids.
    active_ = want && !base.is_overlay() && (base.prim_env_cache() != nullptr);
    if (active_) {
        // Rotate the 16M-id window per scope so a leaked id from an
        // abandoned scope fails closed instead of aliasing a fresh one.
        static std::atomic<std::uint32_t> scope_seq{0};
        constexpr std::uint32_t kWindowSize = 1u << 24;
        constexpr std::uint32_t kWindowCount = 64;
        const auto slot = scope_seq.fetch_add(1, std::memory_order_relaxed) % kWindowCount;
        overlay_ = std::make_unique<TypeRegistry>(base, TypeRegistry::kScratchIndexBase +
                                                            slot * kWindowSize);
        empty_cp_ = overlay_->checkpoint();
        sink_ = std::make_unique<TypeSink>(base, *overlay_, true);
    } else {
        sink_ = std::make_unique<TypeSink>(base, base, false);
    }
}
TypeScratchScope::~TypeScratchScope() {
    if (!active_ || committed_)
        return;
    try {
        abandon();
    } catch (...) {
        // [SILENCE-PRIM-#1769] scope destructor must never throw.
    }
}
TypeRegistry& TypeScratchScope::types() {
    return active_ ? *overlay_ : *base_;
}
TypeSink& TypeScratchScope::sink() {
    return *sink_;
}
void TypeScratchScope::commit() {
    if (!active_ || committed_)
        return;
    sink_->rewrite_flat(*flat_);
    overlay_->reclaim_to(empty_cp_);
    committed_ = true;
}
void TypeScratchScope::abandon() {
    if (!active_ || committed_)
        return;
    sink_->clear_flat(*flat_);
    overlay_->reclaim_to(empty_cp_);
    committed_ = true;
}
void ConstraintSystem::import_delta_marks_from(ConstraintSystem& src, TypeSink& sink) {
    if (this == &src)
        return;
    if (src.active_mutation_id() != 0)
        set_active_mutation_id(src.active_mutation_id());
    if (src.active_predicate_cond_node() != 0 || src.active_affected_node() != 0)
        set_active_blame_context(src.active_predicate_cond_node(), src.active_affected_node());
    if (dirty_count_ == 0 && !pending_full_after_partial_clear_ && !constraints_.empty()) {
        std::size_t keep = 0;
        for (std::size_t i = 0; i < constraints_.size(); ++i) {
            if (constraints_[i].kind == Constraint::EQUAL ||
                constraints_[i].kind == Constraint::CONSISTENT)
                continue;
            if (keep != i)
                constraints_[keep] = std::move(constraints_[i]);
            ++keep;
        }
        if (keep != constraints_.size()) {
            constraints_.resize(keep);
            constraint_dirty_.assign(keep, false);
            var_to_constraints_.clear();
            for (std::size_t i = 0; i < keep; ++i) {
                const auto& c = constraints_[i];
                if (c.lhs.valid())
                    var_to_constraints_[find(c.lhs).index].push_back(i);
                if (c.rhs.valid())
                    var_to_constraints_[find(c.rhs).index].push_back(i);
            }
        }
    }
    for (std::size_t i = 0; i < src.constraints_.size(); ++i) {
        if (i >= src.constraint_dirty_.size() || !src.constraint_dirty_[i])
            continue;
        Constraint c = src.constraints_[i];
        c.lhs = sink.map(c.lhs);
        c.rhs = sink.map(c.rhs);
        add_delta(c);
    }
    auto import_roots = [&](auto& dst, const auto& src_roots) {
        for (auto r : src_roots)
            if (auto mapped = sink.map_var_index(r); mapped.has_value())
                dst.insert(*mapped);
    };
    import_roots(occurrence_priority_roots_, src.occurrence_priority_roots_);
    import_roots(let_poly_dirty_roots_, src.let_poly_dirty_roots_);
    import_roots(touched_roots_, src.touched_roots_);
    for (const auto& g : src.occurrence_goals_) {
        OccurrenceGoal mapped = g;
        mapped.var = sink.map_var_identity(g.var);
        mapped.refined = sink.map(g.refined);
        occurrence_goals_.push_back(mapped);
    }
    for (const auto& g : src.adt_match_goals_) {
        if (auto mapped = sink.map_var_index(g.adt_type_id); mapped.has_value())
            note_adt_match_goal(g.match_node, *mapped, g.covered_variants_hash);
    }
    for (auto id : src.adt_reverify_roots_)
        if (auto mapped = sink.map_var_index(id); mapped.has_value())
            adt_reverify_roots_.insert(*mapped);
} // ═══════════════════════════════════════════════════════════
// InferenceEngine
// ═══════════════════════════════════════════════════════════
InferenceEngine::InferenceEngine(TypeRegistry& reg, DiagnosticCollector& diag)
    : reg_(reg)
    , diag_(diag)
    , cs_(reg)
    , env_(reg) {
    init_primitive_env();
    // Issue #3202: env-default Strict must reach ConstraintSystem unify.
    cs_.set_unify_gradual_mode(effective_gradual_permissiveness());
    // Bind declared type sigs (from inject_type_sigs) to the env.
    // We use the explicit name → TypeId map (declared_sigs_) set by
    // TypeChecker::infer_flat, instead of scanning the registry for
    // __decl_ prefix. The old scan had a latent bug exposed by
    // TypeId interning (Issue #70 follow-up #1): when multiple names
    // shared the same TypeId via dedup, the last writer won the name
    // field, so only the last name was bound to the env. (See the
    // 312-5 / test_aura_type_multi_func regression.)
    // The declared_sigs_ map preserves every name → TypeId binding
    // regardless of TypeId sharing.
    // (The __decl_ scan is intentionally removed; the registry
    // names are now purely for formatting / debugging.)
}
void InferenceEngine::bind_declared_sigs() {
    // Bind each declared name to its TypeId in the env. Called by
    // TypeChecker::infer_flat after constructing the engine, so
    // the explicit name → TypeId map (set post-construction) takes
    // effect. (See ctor comment for why we don't scan the registry.)
    if (!declared_sigs_)
        return;
    for (auto& [name, tid] : *declared_sigs_) {
        if (tid.valid() && !name.empty()) {
            env_.bind(name, tid);
            g_declared_sig_binds.fetch_add(1, std::memory_order_relaxed);
        }
    }
}
void InferenceEngine::apply_declared_sigs(const DeclaredModuleMap& module_src,
                                          const DeclaredSigMap& sigs, DeclaredSigBase* cache) {
    declared_modules_ = &module_src;
    declared_sigs_ = &sigs;
    const auto gen = reg_.generation();
    if (cache && cache->base && cache->map == static_cast<const void*>(&sigs) &&
        cache->n == sigs.size() && cache->gen == gen) {
        env_.set_base(cache->base);
        return;
    }
    bind_declared_sigs();
    if (cache && !sigs.empty()) {
        cache->base = env_.snapshot_top_as_base();
        cache->map = static_cast<const void*>(&sigs);
        cache->n = sigs.size();
        cache->gen = gen;
    }
}
void InferenceEngine::seed_workspace_value_defines(FlatAST& flat, StringPool& pool) {
    // Issue #4363: only direct children of the root (a Begin of defines).
    // Lambda bodies stay on the sequential walk. Literals need no synth,
    // so this does not report a diagnostic of its own.
    const auto root = flat.root;
    if (root == NULL_NODE || !flat.is_live_node(root))
        return;
    auto bind_define = [&](NodeId id) {
        if (!flat.is_live_node(id))
            return;
        // Issue #4682 step 2: column probes (tag / first child tag) before
        // the full view: this runs over all W root children per rebind.
        if (flat.tag(id) != NodeTag::Define)
            return;
        {
            const auto ch = flat.children(id);
            if (ch.empty() || !flat.is_live_node(ch[0]))
                return;
            const auto t = flat.tag(ch[0]);
            if (t != NodeTag::LiteralString && t != NodeTag::LiteralInt &&
                t != NodeTag::LiteralFloat)
                return;
        }
        auto v = flat.get(id);
        if (v.tag != NodeTag::Define || v.sym_id == INVALID_SYM || v.children.empty())
            return;
        const auto val_id = v.child(0);
        if (!flat.is_live_node(val_id))
            return;
        auto vv = flat.get(val_id);
        TypeId ty{};
        if (vv.tag == NodeTag::LiteralString)
            ty = reg_.string_type();
        else if (vv.tag == NodeTag::LiteralInt)
            ty = (vv.marker == SyntaxMarker::BoolLiteral) ? reg_.bool_type() : reg_.int_type();
        else if (vv.tag == NodeTag::LiteralFloat)
            ty = reg_.lookup_type("Float");
        if (!ty.valid())
            return;
        auto name = std::string(pool.resolve(v.sym_id));
        if (name.empty() || env_.is_bound(name))
            return;
        env_.bind(std::move(name), ty);
    };
    bind_define(root);
    const auto rt = flat.tag(root);
    if (rt == NodeTag::Begin || rt == NodeTag::Let || rt == NodeTag::LetRec) {
        for (auto c : flat.children(root))
            bind_define(c);
    }
    // Issue #4587: host (define n 5) / (define (get-n) n) live in top_env,
    // not in this workspace flat. Bind them Dynamic when this flat has not
    // already given the name a type, so a later rebind does not report the
    // host helper as unbound. A real free name is not in the list.
    // Issue #4682 fix 3: with a prebuilt set, install it as the TypeEnv
    // miss fallback (same lookup / is_bound answers, no per-name binds).
    if (host_name_set_) {
        env_.set_host_fallback(host_name_set_.get(), reg_.dynamic_type());
        return;
    }
    for (const auto& host_name : host_visible_names_) {
        if (host_name.empty())
            continue;
        const char c0 = host_name[0];
        if (c0 == '_' || c0 == '@' || c0 == ':')
            continue;
        if (env_.is_bound(host_name))
            continue;
        env_.bind(host_name, reg_.dynamic_type());
        // Issue #5300: remember the seed so a later call is an unknown
        // helper (fresh var), not the #4684 Any ground. The full recheck
        // binds here instead of installing host_fallback_.
        seeded_host_dyn_.insert(host_name);
    }
}
void TypeChecker::publish_delta_scope(const FlatAST& flat, std::uint32_t target_node,
                                      std::uint32_t parent_node,
                                      const std::vector<NodeId>& affected) {
    delta_scope_nodes_.clear();
    delta_scope_locs_.clear();
    auto add = [&](NodeId id) {
        if (id == NULL_NODE || id >= flat.size())
            return;
        delta_scope_nodes_.insert(static_cast<std::uint32_t>(id));
        const auto v = flat.get(id);
        delta_scope_locs_.insert(diag_loc_key(v.line, v.col));
        // Issue #5321: an argument/arity error is reported at the enclosing
        // call, so the parent of an affected use-site is in scope too.
        const auto p = flat.parent_of(id);
        if (p != NULL_NODE && p < flat.size()) {
            delta_scope_nodes_.insert(static_cast<std::uint32_t>(p));
            const auto pv = flat.get(p);
            delta_scope_locs_.insert(diag_loc_key(pv.line, pv.col));
        }
    };
    // Issue #5321: only the mutated define's own subtree and the call sites
    // of the rebound symbol are this mutation's obligations. Adding lifted
    // caller bodies would import their pre-existing joins.
    const aura::ast::SymId target_sym = (target_node != NULL_NODE && target_node < flat.size())
                                            ? flat.get(target_node).sym_id
                                            : aura::ast::INVALID_SYM;
    if (target_sym != aura::ast::INVALID_SYM) {
        for (NodeId id = 0; id < flat.size(); ++id) {
            const auto v = flat.get(id);
            if (v.tag != aura::ast::NodeTag::Call)
                continue;
            const auto callee = flat.children(id);
            if (callee.empty() || callee[0] == NULL_NODE || callee[0] >= flat.size())
                continue;
            const auto cv = flat.get(callee[0]);
            if (cv.tag == aura::ast::NodeTag::Variable && cv.sym_id == target_sym)
                add(id);
        }
    }
    add(static_cast<NodeId>(target_node));
    // The mutated subtree itself is this mutation's own obligation.
    std::vector<NodeId> stack;
    if (target_node != NULL_NODE && target_node < flat.size())
        stack.push_back(static_cast<NodeId>(target_node));
    std::size_t visited = 0;
    while (!stack.empty() && visited++ < flat.size()) {
        const auto id = stack.back();
        stack.pop_back();
        if (id == NULL_NODE || id >= flat.size())
            continue;
        add(id);
        for (auto c : flat.children(id)) {
            if (c != NULL_NODE)
                stack.push_back(c);
        }
    }
    delta_scope_active_ = true;
}
std::uint64_t TypeChecker::diag_fingerprint(const aura::diag::Diagnostic& d) {
    // Message-only: positions are not stable across passes (a set-code
    // workspace reports the same join with and without a source position),
    // and type-variable names (__tNNNN) are per-solver-pass. Normalize both.
    std::uint64_t h = 1469598103934665603ull;
    auto mix = [&](std::uint64_t v) {
        h ^= v;
        h *= 1099511628211ull;
    };
    std::size_t i = 0;
    while (i < d.message.size()) {
        if (d.message[i] == '_' && i + 2 < d.message.size() && d.message[i + 1] == '_' &&
            d.message[i + 2] == 't') {
            mix('_');
            mix('_');
            mix('t');
            i += 3;
            while (i < d.message.size() && d.message[i] >= '0' && d.message[i] <= '9')
                ++i;
            mix('#');
            continue;
        }
        mix(static_cast<unsigned char>(d.message[i]));
        ++i;
    }
    return h;
}
bool TypeChecker::diag_is_baseline(const aura::diag::Diagnostic& d) const {
    const auto it = baseline_diag_counts_.find(diag_fingerprint(d));
    return it != baseline_diag_counts_.end() && it->second != 0;
}
void TypeChecker::record_baseline_diagnostics(std::span<const aura::diag::Diagnostic> diags,
                                              std::size_t from) {
    for (std::size_t i = from; i < diags.size(); ++i)
        ++baseline_diag_counts_[diag_fingerprint(diags[i])];
    if (::std::getenv("AURA_GATE_TRACE") != nullptr)
        std::fprintf(stderr, "[gate] baseline diags=%zu unique=%zu\n", diags.size() - from,
                     baseline_diag_counts_.size());
}
bool TypeChecker::delta_scope_allows(std::uint32_t node_id, std::uint64_t loc_key) const {
    if (!delta_scope_active_)
        return true;
    if (node_id != ~0u && delta_scope_nodes_.count(node_id) != 0)
        return true;
    if (loc_key == 0)
        return true; // unknown position: fail closed (keep the diagnostic)
    return delta_scope_locs_.count(loc_key) != 0;
}
bool InferenceEngine::is_coercible(TypeId from, TypeId to) {
    if (from == to)
        return true;
    // Issue #117: reject Linear ~ Dynamic. Linear resources
    // are statically tracked; allowing them to flow through a
    // Dynamic boundary (even with a runtime CastOp) would
    // silently erase the ownership invariant. The user must
    // be explicit: either the value is linear all the way
    // through, or the boundary is annotated with a real cast
    // (not a silent one).
    if (reg_.linear_of(from) != nullptr || reg_.linear_of(to) != nullptr) {
        return false;
    }
    // Dynamic coerce to/from anything (gradual core).
    // Issue #3662: Production / Strict must not re-open CastOp after
    // #3622 unify already rejected Dynamic~T. Soft / Balanced keep
    // the gradual core. Linear~Dynamic already returned false above
    // (#117). Explicit NodeTag::Coercion / (cast ...) does not use
    // this helper.
    if (from == reg_.dynamic_type() || to == reg_.dynamic_type()) {
        if (effective_gradual_permissiveness() == GradualPermissiveness::Strict &&
            (strict_ || aura::compiler::typed_audit::production_defaults_active()))
            return false;
        return true;
    }
    // Issue #79: In strict mode, cross-type coercions are TypeErrors,
    // not silent "Notes" that pass through has_errors() == false. We
    // only allow numeric narrowing (Float → Int) because that's a real
    // number-narrows-to-integer operation, not a stringification.
    // Issue #3202: Production + effective Strict must also reject
    // Int~String here — otherwise unify returning false still emits
    // CastOp via the is_coercible branch. Quiet Balanced: effective
    // mode is not Strict, so production_defaults_active is not loaded.
    if (effective_gradual_permissiveness() == GradualPermissiveness::Strict &&
        (strict_ || aura::compiler::typed_audit::production_defaults_active())) {
        auto from_tag = reg_.tag_of(from);
        auto to_tag = reg_.tag_of(to);
        // Float → Int is the only cross-type coercion allowed in strict mode
        if (from_tag == TypeTag::FLOAT && to_tag == TypeTag::INT)
            return true;
        return false;
    }
    auto from_tag = reg_.tag_of(from);
    auto to_tag = reg_.tag_of(to);
    // Int ↔ String
    if ((from_tag == TypeTag::INT && to_tag == TypeTag::STRING) ||
        (from_tag == TypeTag::STRING && to_tag == TypeTag::INT))
        return true;
    // Int ↔ Bool (truthiness / 0/1)
    if ((from_tag == TypeTag::INT && to_tag == TypeTag::BOOL) ||
        (from_tag == TypeTag::BOOL && to_tag == TypeTag::INT))
        return true;
    // Float ↔ Int (numeric coercion)
    if ((from_tag == TypeTag::FLOAT && to_tag == TypeTag::INT) ||
        (from_tag == TypeTag::INT && to_tag == TypeTag::FLOAT))
        return true;
    // Float ↔ String
    if ((from_tag == TypeTag::FLOAT && to_tag == TypeTag::STRING) ||
        (from_tag == TypeTag::STRING && to_tag == TypeTag::FLOAT))
        return true;
    // Float ↔ Bool
    if ((from_tag == TypeTag::FLOAT && to_tag == TypeTag::BOOL) ||
        (from_tag == TypeTag::BOOL && to_tag == TypeTag::FLOAT))
        return true;
    // Issue #100: structural coercion for Record / Variant / ADT.
    //
    // Record width matching: Record{...} coercible to Record{...} if
    // every field in `to` exists in `from` (same name) and the
    // matching field's type is coercible. The "from has more fields"
    // case is OK — extra fields are simply dropped at the runtime
    // cast boundary (CastOp strips them).
    //
    // Variant width matching: Variant{...} coercible to Variant{...}
    // if every constructor in `from` exists in `to` (same name) and
    // the matching constructor's argument types are pairwise
    // coercible. "From has fewer ctors" is OK — extra ctors in `to`
    // are simply never produced.
    //
    // ADTs are registered as Variants via the register_adt_constructors
    // path (TypeRegistry::register_adt_constructors), so the Variant
    // rule transparently covers them — no separate ADT case needed.
    if (from_tag == TypeTag::RECORD && to_tag == TypeTag::RECORD) {
        auto* fr = reg_.record_of(from);
        auto* tr = reg_.record_of(to);
        if (!fr || !tr)
            return false;
        for (auto& [name, to_field_ty] : tr->fields) {
            bool found = false;
            for (auto& [n2, from_field_ty] : fr->fields) {
                if (n2 == name) {
                    if (!is_coercible(from_field_ty, to_field_ty))
                        return false;
                    found = true;
                    break;
                }
            }
            if (!found)
                return false;
        }
        return true;
    }
    if (from_tag == TypeTag::VARIANT && to_tag == TypeTag::VARIANT) {
        auto* fv = reg_.variant_of(from);
        auto* tv = reg_.variant_of(to);
        if (!fv || !tv)
            return false;
        for (auto& [name, from_args] : fv->variants) {
            bool found = false;
            for (auto& [n2, to_args] : tv->variants) {
                if (n2 == name) {
                    if (from_args.size() != to_args.size())
                        return false;
                    for (std::size_t i = 0; i < from_args.size(); ++i) {
                        if (!is_coercible(from_args[i], to_args[i]))
                            return false;
                    }
                    found = true;
                    break;
                }
            }
            if (!found)
                return false;
        }
        return true;
    }
    return false;
}
// Issue #2992 / #3202: Agent-facing diagnostic after a successful
// consistent_unify of two concrete primitive grounds. Soft / balanced
// unify stays true (program continues). Production+Strict hard-rejects
// in consistent_unify (boolean false — no CastOp). Dynamic ~ T and
// Int ↔ Float stay quiet.
// Issue #4409: a failed same-tag structural compare uses this same stamp
// so the check_flat success arm cannot stay silent.
void InferenceEngine::maybe_report_ground_inconsistency(TypeId inferred, TypeId expected) {
    // Issue #5943: the process env overrides the effective mode here so
    // AURA_GRADUAL_PERMISSIVENESS actually distinguishes the three faces:
    // permissive silences, balanced warns, strict raises TypeError.
    GradualPermissiveness mode = effective_gradual_permissiveness();
    if (const char* env = std::getenv("AURA_GRADUAL_PERMISSIVENESS"); env != nullptr && *env)
        mode = parse_gradual_permissiveness(env);
    if (mode == GradualPermissiveness::Permissive)
        return;
    inferred = cs_.find(inferred);
    expected = cs_.find(expected);
    if (!inferred.valid() || !expected.valid() || inferred == expected)
        return;
    if (inferred == reg_.dynamic_type() || expected == reg_.dynamic_type())
        return;
    // Issue #5363: Void is "no value", not a ground the gradual boundary can
    // contradict; "expected X, got Void" was noise on code that runs.
    if (inferred == reg_.void_type() || expected == reg_.void_type())
        return;
    if (reg_.is_var(inferred) || reg_.is_var(expected))
        return;
    if (reg_.func_of(inferred) || reg_.func_of(expected))
        return;
    const auto from_tag = reg_.tag_of(inferred);
    const auto to_tag = reg_.tag_of(expected);
    if (from_tag == to_tag && (from_tag == TypeTag::VECTOR || from_tag == TypeTag::HASH)) {
        const auto name_a = reg_.name_of(inferred);
        const auto name_b = reg_.name_of(expected);
        const bool base_a =
            (from_tag == TypeTag::VECTOR) ? (name_a == "Vector") : (name_a == "Hash");
        const bool base_b =
            (from_tag == TypeTag::VECTOR) ? (name_b == "Vector") : (name_b == "Hash");
        const bool inst_a = (from_tag == TypeTag::VECTOR) ? name_a.starts_with("Vector<")
                                                          : name_a.starts_with("Hash<");
        const bool inst_b = (from_tag == TypeTag::VECTOR) ? name_b.starts_with("Vector<")
                                                          : name_b.starts_with("Hash<");
        if ((base_a && inst_b) || (base_b && inst_a))
            return;
    }
    auto is_prim = [](TypeTag t) {
        return t == TypeTag::INT || t == TypeTag::BOOL || t == TypeTag::STRING ||
               t == TypeTag::FLOAT || t == TypeTag::VOID;
    };
    // Issue #4409: equal structural tags are not "already consistent".
    // Scalars with the same tag stay quiet (distinct interned ids).
    const bool structural_mismatch = from_tag == to_tag && structural_same_tag_ground(from_tag) &&
                                     !reg_.type_equals(inferred, expected);
    if (!structural_mismatch && (!is_prim(from_tag) || !is_prim(to_tag) || from_tag == to_tag))
        return;
    // Intentional numeric allow-list stays silent / Note-level.
    if ((from_tag == TypeTag::INT && to_tag == TypeTag::FLOAT) ||
        (from_tag == TypeTag::FLOAT && to_tag == TypeTag::INT))
        return;
    auto msg = "incompatible ground types: expected " + diagnostic_type_name(reg_, cs_, expected) +
               ", got " + diagnostic_type_name(reg_, cs_, inferred);
    const bool hard = (mode == GradualPermissiveness::Strict);
    const auto kind = hard ? ErrorKind::TypeError : ErrorKind::Warning;
    diag_.report(Diagnostic(kind, std::move(msg), cur_loc_)
                     .with_blame(BlameInfo{BlameParty::Annotation, "", "compile"})
                     .with_suggestion("add an explicit (cast ...) or fix the source type; "
                                      "set AURA_GRADUAL_PERMISSIVENESS=permissive to silence"));
    if (metrics_) {
        auto* m = static_cast<struct CompilerMetrics*>(metrics_);
        if (hard)
            m->gradual_ground_incompatible_error_total.fetch_add(1, std::memory_order_relaxed);
        else
            m->gradual_ground_incompatible_warning_total.fetch_add(1, std::memory_order_relaxed);
        m->gradual_permissiveness_mode.store(static_cast<std::uint64_t>(mode),
                                             std::memory_order_relaxed);
    }
}
void InferenceEngine::register_primitive(std::string name, std::vector<TypeId> param_types,
                                         TypeId ret_type, bool variadic) {
    // Issue #6310: fail-fast on duplicate primitive registration.
    const bool inserted = registered_primitives_.insert(name).second;
    contract_assert(inserted);
    auto func_type = reg_.register_func(std::move(param_types), ret_type, variadic);
    env_.bind(std::move(name), func_type);
}
void InferenceEngine::register_poly_primitive(std::string name, std::vector<TypeId> param_types,
                                              TypeId ret_type, std::vector<TypeId> type_vars,
                                              bool variadic) {
    // Issue #6310: fail-fast on duplicate primitive registration.
    const bool inserted = registered_primitives_.insert(name).second;
    contract_assert(inserted);
    auto func_type = reg_.register_func(std::move(param_types), ret_type, variadic);
    for (auto it = type_vars.rbegin(); it != type_vars.rend(); ++it)
        func_type = reg_.register_forall(*it, func_type);
    env_.bind(std::move(name), func_type);
}
namespace {
    // Issue #4557: the primitive environment every InferenceEngine starts
    // from. Building it registers ~280 types and a dozen fresh type vars;
    // set-code makes one engine per define, so rebuilding it per engine
    // grew the registry (and every O(registry) pass) with the workspace.
    struct PrimEnvCache {
        std::shared_ptr<const void> base; // TypeEnv base layer (#4682)
        std::vector<TypeId> cs_vars;      // made by cs_.fresh_var() (unnamed)
    };
} // namespace
void InferenceEngine::init_primitive_env() {
    if (auto cached = reg_.prim_env_cache()) {
        const auto* c = static_cast<const PrimEnvCache*>(cached.get());
        for (auto v : c->cs_vars)
            cs_.adopt_var(v, /*unnamed=*/true);
        env_.set_base(c->base);
        return;
    }
    auto fresh = std::make_shared<PrimEnvCache>();
    cs_.fresh_log_ = &fresh->cs_vars;
    init_primitive_env_uncached();
    cs_.fresh_log_ = nullptr;
    fresh->base = env_.snapshot_top_as_base();
    reg_.set_prim_env_cache(std::shared_ptr<const void>(std::move(fresh)));
    // Issue #5633: this cache's TypeIds must survive a later offload
    // reclaim. Note the watermark after the init-time vars, not before.
    reg_.note_reusable_prefix();
}
void InferenceEngine::init_primitive_env_uncached() {
    auto Int = reg_.int_type();
    auto Bool = reg_.bool_type();
    auto Float = reg_.register_type(TypeTag::FLOAT, "Float");
    (void)Float;
    auto String = reg_.string_type();
    auto Dyn = reg_.dynamic_type();
    auto Void = reg_.void_type();
    auto Vector = reg_.lookup_type("Vector");
    auto Hash = reg_.lookup_type("Hash");
    // ── Capability Effects（#9 Agent OS 安全） ────────────
    auto EffIO = reg_.register_effect("IO");
    auto EffMutation = reg_.register_effect("Mutation");
    auto EffFileRead = reg_.register_effect("FileRead");
    auto EffFileWrite = reg_.register_effect("FileWrite");
    auto EffNetwork = reg_.register_effect("Network");
    auto EffAgentMsg = reg_.register_effect("AgentMsg");
    (void)EffIO;
    (void)EffMutation;
    (void)EffFileRead;
    (void)EffFileWrite;
    (void)EffNetwork;
    (void)EffAgentMsg;
    // Mutation primitives 带效果标注
    init_primitive_env_part0(Int, Bool, Float, String, Dyn, Void, Vector, Hash); // Issue #903
    init_primitive_env_part1(Int, Bool, Float, String, Dyn, Void, Vector, Hash); // Issue #903
    init_primitive_env_part2(Int, Bool, Float, String, Dyn, Void, Vector, Hash); // Issue #903
}
void InferenceEngine::init_primitive_env_part0(TypeId Int, TypeId Bool, TypeId Float, TypeId String,
                                               TypeId Dyn, TypeId Void, TypeId Vector,
                                               TypeId Hash) {
    // Issue #5056: the runtime takes (name, code, [summary], [validate
    // type-name]), so the second String is not the last parameter. Dotted
    // rest gives the 2-argument lower bound; optional_max below caps it at
    // 4 so a 3-argument (format …) summary call does not report arity.
    register_primitive("mutate:rebind", {String, String, String}, Dyn, true);
    register_primitive("mutate:replace-value", {Int, Dyn, String}, Dyn);
    register_primitive("mutate:set-body", {String, String}, Dyn);
    register_primitive("mutate:splice", {Int, Int}, Dyn);
    register_primitive("mutate:wrap", {Int, String}, Dyn);
    // #4738: second arg is a delta (Int) or a relative factor (Float).
    register_primitive("mutate:tweak-literal", {Int, Dyn}, Dyn);
    // IO/网络原语
    register_primitive("load-module", {String}, Dyn);
    // Issue #4917: 1 on success, an io error value on failure (never ()).
    register_primitive("write-file", {String, String}, Int);
    register_primitive("make-directory", {String}, Int);
    register_primitive("read-file", {String}, String);
    // Arithmetic: (Number, Number) -> Number (Int or Float promotion)
    register_primitive("+", {Dyn, Dyn}, Dyn);
    register_primitive("-", {Dyn, Dyn}, Dyn);
    register_primitive("*", {Dyn, Dyn}, Dyn);
    register_primitive("/", {Dyn, Dyn}, Dyn);
    // Comparison: (Number, Number) -> Bool
    register_primitive("=", {Dyn, Dyn}, Bool);
    register_primitive("<", {Dyn, Dyn}, Bool);
    register_primitive(">", {Dyn, Dyn}, Bool);
    register_primitive("<=", {Dyn, Dyn}, Bool);
    register_primitive(">=", {Dyn, Dyn}, Bool);
    // Issue #4397: apply is (fn, arg-list) -> Dyn, matching the evaluator
    // (a[0] function, a[1] list). while calls are a special form; this
    // signature binds a first-class reference so it is not unbound.
    register_primitive("apply", {Dyn, Dyn}, Dyn);
    register_primitive("while", {Dyn, Dyn}, Void);
    // Boolean logic: runtime #t/#f are lexed as Int 0/1, so
    // truthiness-checking ops work on any value.
    // and/or are variadic — minimal signature uses 2 args
    register_primitive("and", {Dyn, Dyn}, Dyn);
    register_primitive("or", {Dyn, Dyn}, Dyn);
    // not: works on any value; only #f is false (Issue #4491)
    register_primitive("not", {Dyn}, Bool);
    register_primitive("eq?", {Dyn, Dyn}, Bool);
    // Type predicates return Bool
    register_primitive("number?", {Dyn}, Bool);
    register_primitive("string?", {Dyn}, Bool);
    register_primitive("boolean?", {Dyn}, Bool);
    register_primitive("null?", {Dyn}, Bool);
    register_primitive("pair?", {Dyn}, Bool);
    register_primitive("procedure?", {Dyn}, Bool);
    register_primitive("list?", {Dyn}, Bool);
    register_primitive("equal?", {Dyn, Dyn}, Bool);
    // String operations
    // Issue #4398: evaluator string-append is (...strings) -> string, not
    // a fixed pair. Dotted rest: one String required, further args allowed.
    register_primitive("string-append", {String, String}, String, true);
    register_primitive("string-length", {String}, Int);
    register_primitive("string-byte-length", {String}, Int);
    // Issue #4614: native FNV-1a 64 string hash code.
    register_primitive("string-hash", {String}, Int);
    register_primitive("string-fnv1-32", {String}, Int);
    // Issue #5369: native ASCII case conversion and the word scan replace
    // the interpreted std/string bodies; same String domain, one result.
    register_primitive("string-upcase", {String}, String);
    register_primitive("string-downcase", {String}, String);
    register_primitive("string-split-words", {String}, Dyn);
    // Issue #5127: the bus bridge is one variadic primitive; std/bus
    // builds the public records in Aura.
    register_primitive("bus-call", {String, Dyn}, Dyn, true);
    register_primitive("string-ref", {String, Int}, Int);
    register_primitive("substring", {String, Int, Int}, String);
    register_primitive("string=?", {String, String}, Bool);
    register_primitive("string<?", {String, String}, Bool);
    // Issue #4175: R7RS string comparison completion — same (String, String)
    // -> Bool domain as string=? / string<?. Left unbound, aura-build kernel
    // modules using string>? tie-breaks failed typecheck (orch.aura select-best).
    register_primitive("string>?", {String, String}, Bool);
    register_primitive("string>=?", {String, String}, Bool);
    register_primitive("string<=?", {String, String}, Bool);
    // Issue #4472: optional radix. Dotted rest so one argument stays legal
    // and a second int (the radix) typechecks. Last string->number wins.
    // Issue #5318: the first argument is a number, not a fixnum. Declaring
    // it Int made every Float call site a ground inconsistency, and the
    // post-mutate re-inference then inserted a lossy Float->Int coercion
    // node there: (number->string 0.0) printed "0" after a rebind and the
    // runner's digest changed. Dyn matches the runtime (which formats any
    // number) and the format/string->number registrations above.
    register_primitive("number->string", {Dyn, Int}, String, true);
    // Issue #5688: the start offset is optional (2 or 3 args). Registering
    // it as a required third argument made a 2-arg call an in-scope arity
    // error, and the post-mutate production solve then rejected EVERY
    // rebind in a workspace that called string-index. The trailing true
    // marks the last parameter optional (same shape as hash-ref's default).
    // Issue #5952: the runtime accepts a char needle (returns the current
    // code-point index contract; non-string needles yield 0). Declaring the
    // second slot String made `(string-index "abcb" #\b)` a strict runtime
    // type error in the walker/IR while AOT-C kept running, splitting the
    // cross-mode corpus. Keep the needle Dynamic; the start offset stays Int.
    register_primitive("string-index", {String, Dyn, Int}, Int, true);
    register_primitive("string->number", {String, Int}, Dyn, true);
    // Issue #5056: (format template args…) -> String. It was unbound, so
    // every call came back Any and a format result passed to a String slot
    // (mutate :rebind's second argument) printed a false gradual warning.
    register_primitive("format", {String, Dyn}, String, true);
    // Pair operations
    register_primitive("cons", {Dyn, Dyn}, Dyn);
    register_primitive("car", {Dyn}, Dyn);
    register_primitive("cdr", {Dyn}, Dyn);
    // car/cdr with polymorphic pair types for ADT match
    {
        auto a = cs_.fresh_var();
        auto b = cs_.fresh_var();
        auto pair_type = reg_.register_func({a}, b);
        auto car_type = reg_.register_func({pair_type}, a);
        env_.bind("car", reg_.register_forall(a, reg_.register_forall(b, car_type)));
    }
    {
        auto a = cs_.fresh_var();
        auto b = cs_.fresh_var();
        auto pair_type = reg_.register_func({a}, b);
        auto cdr_type = reg_.register_func({pair_type}, b);
        env_.bind("cdr", reg_.register_forall(a, reg_.register_forall(b, cdr_type)));
    }
    // Cadr/Caddr shorthands
    register_primitive("caar", {Dyn}, Dyn);
    register_primitive("cadr", {Dyn}, Dyn);
    register_primitive("cdar", {Dyn}, Dyn);
    register_primitive("cddr", {Dyn}, Dyn);
    register_primitive("caaar", {Dyn}, Dyn);
    register_primitive("caadr", {Dyn}, Dyn);
    register_primitive("cadar", {Dyn}, Dyn);
    register_primitive("caddr", {Dyn}, Dyn);
    register_primitive("cdaar", {Dyn}, Dyn);
    register_primitive("cdadr", {Dyn}, Dyn);
    register_primitive("cddar", {Dyn}, Dyn);
    register_primitive("cdddr", {Dyn}, Dyn);
    // Issue #5313: four-deep cxr, same Dyn reader type as caddr/cdddr.
    register_primitive("caaaar", {Dyn}, Dyn);
    register_primitive("caaadr", {Dyn}, Dyn);
    register_primitive("caadar", {Dyn}, Dyn);
    register_primitive("caaddr", {Dyn}, Dyn);
    register_primitive("cadaar", {Dyn}, Dyn);
    register_primitive("cadadr", {Dyn}, Dyn);
    register_primitive("caddar", {Dyn}, Dyn);
    register_primitive("cadddr", {Dyn}, Dyn);
    register_primitive("cdaaar", {Dyn}, Dyn);
    register_primitive("cdaadr", {Dyn}, Dyn);
    register_primitive("cdadar", {Dyn}, Dyn);
    register_primitive("cdaddr", {Dyn}, Dyn);
    register_primitive("cddaar", {Dyn}, Dyn);
    register_primitive("cddadr", {Dyn}, Dyn);
    register_primitive("cdddar", {Dyn}, Dyn);
    register_primitive("cddddr", {Dyn}, Dyn);
    // Mutable pair operations
    register_primitive("set-car!", {Dyn, Dyn}, Void);
    register_primitive("set-cdr!", {Dyn, Dyn}, Void);
    // List operations (length/member/append/reverse/take/drop/foldl registered
    // as polymorphic primitives in part1; see #6310.)
    register_primitive("list", {Dyn}, Dyn); // varargs — minimal
    register_primitive("list-ref", {Dyn, Int}, Dyn);
    // Polymorphic map/filter: ∀a b. ((a -> b), list a) -> b
    // The list types are approximated as Any for now (no proper List type).
    // The function contract (a→b) enforces type consistency between args and results.
    {
        auto a = reg_.make_var("a");
        auto b = reg_.make_var("b");
        auto a_to_b = reg_.register_func({a}, b);
        auto list_a = reg_.dynamic_type();
        auto map_type = reg_.register_func({a_to_b, list_a}, b);
        auto forall_map = reg_.register_forall(a, reg_.register_forall(b, map_type));
        env_.bind("map", forall_map);
        env_.bind("filter", forall_map);
    }
    // I/O — #3921: ∀a. a → Void. Production Dynamic~T (#3622) used to
    // reject (display "hello") / (display #t) as "expected Any, got
    // String/Bool". Sandbox on vs off must not change display's type.
    {
        auto a = cs_.fresh_var();
        register_poly_primitive("display", {a}, Void, {a});
    }
    {
        auto a = cs_.fresh_var();
        register_poly_primitive("write", {a}, Void, {a});
    }
    register_primitive("newline", {}, Void);
    // Issue #4398: evaluator error takes zero or more; only a[0] is the cause.
    register_primitive("error", {Dyn}, Void, true);
    // Issue #5939: raise is a runtime builtin; it returns no value.
    register_primitive("raise", {Dyn}, Void);
    register_primitive("assert", {Dyn}, Void);
    // Introspection
    register_primitive("type-of", {Dyn}, reg_.type_type());
    register_primitive("type?", {Dyn, String}, Bool);
}
void InferenceEngine::init_primitive_env_part1(TypeId Int, TypeId Bool, TypeId Float, TypeId String,
                                               TypeId Dyn, TypeId Void, TypeId Vector,
                                               TypeId Hash) {
    // Misc
    register_primitive("read", {}, String);
    register_primitive("import", {String}, Dyn);
    // Issue #4919: file-exists? is Bool in the prim, here and in std/fs.
    register_primitive("file-exists?", {String}, Bool);
    register_primitive("gensym", {}, String);
    // Typed mutation operators (runtime-only, minimal type info)
    register_primitive("mutate:replace-type", {Dyn, String}, Dyn);
    register_primitive("mutate:record-patch", {Dyn, String, String}, Dyn);
    register_primitive("mutation-count", {}, Int);
    register_primitive("mutation-history", {Dyn}, Dyn);
    // Vector primitives
    register_primitive("vector", {Dyn}, Vector); // varargs — minimal
    register_primitive("vector-ref", {Vector, Int}, Dyn);
    register_primitive("vector-set!", {Vector, Int, Dyn}, Void);
    register_primitive("vector-length", {Vector}, Int);
    register_primitive("vector?", {Dyn}, Bool); // already Bool
    register_primitive("make-vector", {Int, Dyn}, Vector);
    // Issue #4614: native vector-copy (optional start/end) + vector-fill!.
    // Variadic so (vector-copy v), (vector-copy v start) and
    // (vector-copy v start end) all typecheck.
    register_primitive("vector-copy", {Vector}, Vector, true);
    register_primitive("vector-fill!", {Vector, Dyn}, Vector);
    // List<->Vector conversion
    // Hash primitives
    register_primitive("hash", {Dyn}, Hash);
    // Issue #4545: optional default. Dotted rest so (hash-ref h k) and
    // (hash-ref h k default) both typecheck, matching evaluator_primitives_vector.
    register_primitive("hash-ref", {Hash, Dyn, Dyn}, Dyn, true);
    register_primitive("hash-set!", {Hash, Dyn, Dyn}, Void);
    register_primitive("hash-length", {Hash}, Int);
    register_primitive("hash-keys", {Hash}, Dyn);
    register_primitive("hash-values", {Hash}, Dyn);
    register_primitive("hash?", {Dyn}, Bool);
    register_primitive("hash-remove!", {Hash, Dyn}, Bool);
    register_primitive("hash-has-key?", {Hash, Dyn}, Bool);
    // Issue #4614: copy-on-write table copy (behind std/hash hash-set /
    // hash-remove, which now return a fresh table).
    register_primitive("hash-copy", {Hash}, Hash);
    // Numeric extension primitives
    register_primitive("modulo", {Int, Int}, Int);
    register_primitive("quotient", {Int, Int}, Int);
    register_primitive("remainder", {Int, Int}, Int);
    register_primitive("gcd", {Int, Int}, Int);
    register_primitive("lcm", {Int, Int}, Int);
    // Character primitives
    register_primitive("char?", {Dyn}, Bool);
    register_primitive("char->integer", {Dyn}, Int);
    register_primitive("integer->char", {Int}, Int);
    register_primitive("string->list", {String}, Dyn);
    register_primitive("list->string", {Dyn}, String);
    register_primitive("read-line", {}, String);
    register_primitive("read-byte", {}, Int);
    register_primitive("char-ready?", {}, Bool);
    register_primitive("eof-object?", {Dyn}, Bool);
    // Additional type predicates
    register_primitive("integer?", {Dyn}, Bool);
    register_primitive("float?", {Dyn}, Bool);
    // Missing list/vector conversions
    register_primitive("list->vector", {Dyn}, Vector);
    register_primitive("vector->list", {Vector}, Dyn);
    // ── Stdlib type signatures ────────────────────────────
    // Generic type parameters for polymorphic stdlib functions
    auto _a = reg_.make_var("a");
    auto _b = reg_.make_var("b");
    auto _c = reg_.make_var("c");
    auto _d = reg_.make_var("d");
    auto _num = reg_.make_var("num");
    // std/list: (a -> b) -> (list a) -> (list b)
    register_poly_primitive("map", {reg_.register_func({_a}, _b), Dyn}, Dyn, {_a, _b});
    register_poly_primitive("filter", {reg_.register_func({_a}, Bool), Dyn}, Dyn, {_a});
    // Issue #5939: the list argument is a homogeneous pair chain; its
    // element type ties the callback's input so a String accumulator
    // cannot fold an Int list silently.
    register_poly_primitive("foldl",
                            {reg_.register_func({_a, _b}, _b), _b, reg_.register_func({_a}, Dyn)},
                            _b, {_a, _b});
    register_poly_primitive("range", {Int, Int}, Dyn, {});
    register_poly_primitive("length", {Dyn}, Int, {});
    register_poly_primitive("reverse", {Dyn}, Dyn, {_a});
    register_poly_primitive("zip", {Dyn, Dyn}, Dyn, {_a, _b});
    register_poly_primitive("take", {Dyn, Int}, Dyn, {_a}); // Issue #4177: R7RS order
    register_poly_primitive("drop", {Dyn, Int}, Dyn, {_a}); // Issue #4177: R7RS order
    register_poly_primitive("flatten", {Dyn}, Dyn, {_a});
    register_poly_primitive("partition", {reg_.register_func({_a}, Bool), Dyn}, Dyn, {_a});
    register_poly_primitive("sort", {Dyn, reg_.register_func({_a, _a}, Bool)}, Dyn, {_a});
    // Issue #4398: this overwrites the register_primitive above. The live
    // scheme has to stay dotted-rest or the gate still sees arity 2.
    register_poly_primitive("append", {Dyn, Dyn}, Dyn, {_a}, true);
    register_poly_primitive("member", {Dyn, Dyn}, Bool, {_a});
    // std/string
    register_primitive("string-split", {String, String}, Dyn);
    register_primitive("string-trim", {String}, String);
    register_primitive("string-join", {Dyn, String}, String);
    // std/hash (hash-keys/values/ref/has-key?/set!/length registered above with Hash)
    register_primitive("hash-count", {Hash}, Int);
    // std/iter
    register_primitive("for-each", {reg_.register_func({_a}, Dyn), Dyn}, Void);
    register_primitive("for", {Dyn, reg_.register_func({_a}, Dyn)}, Void);
    // std/math
    register_poly_primitive("square", {_num}, _num, {_num});
    register_poly_primitive("sqrt", {_num}, _num, {_num});
    register_primitive("pi", {}, Float);
    register_poly_primitive("abs", {_num}, _num, {_num});
    // Issue #4398: live min/max binding (overwrites the Dyn pair above).
    register_poly_primitive("min", {_num, _num}, _num, {_num}, true);
    register_poly_primitive("max", {_num, _num}, _num, {_num}, true);
    register_primitive("sin", {_num}, _num);
    register_primitive("cos", {_num}, _num);
    register_primitive("tan", {_num}, _num);
    register_primitive("floor", {_num}, _num);
    register_primitive("ceil", {_num}, _num);
    register_primitive("round", {_num}, _num);
    register_primitive("exp", {_num}, _num);
    register_primitive("log", {_num}, _num);
    register_primitive("pow", {_num, _num}, _num);
    register_primitive("rand", {}, Float);
    register_primitive("rand-int", {Int}, Int);
    register_primitive("mean", {Dyn}, _num);
    register_primitive("median", {Dyn}, _num);
    register_primitive("stddev", {Dyn}, _num);
    register_primitive("sum", {Dyn}, Int);
    register_primitive("product", {Dyn}, Int);
    register_primitive("factorial", {Int}, Int);
}
void InferenceEngine::init_primitive_env_part2(TypeId Int, TypeId Bool, TypeId Float, TypeId String,
                                               TypeId Dyn, TypeId Void, TypeId Vector,
                                               TypeId Hash) {
    auto _a = reg_.make_var("a");
    auto _b = reg_.make_var("b");
    auto _c = reg_.make_var("c");
    auto _d = reg_.make_var("d");
    auto _num = reg_.make_var("num");
    // std/io — return types match evaluator partition primitives (Int 0/1 for
    // success/failure). (file-exists? registered in part1.)
    register_primitive("file-size", {String}, Int);
    register_primitive("file-copy", {String, String}, Int);
    register_primitive("file-rename", {String, String}, Int);
    register_primitive("file-delete", {String}, Int);
    register_primitive("file-read", {String}, String);
    register_primitive("file-write", {String, String}, Void);
    register_primitive("file->string", {String}, String);
    register_primitive("string->file", {String, String}, Void);
    register_primitive("file->lines", {String}, Dyn);
    // Issue #6310 / #5947: cross-fiber & channel primitive signatures.
    register_primitive("fiber:spawn", {reg_.register_func({}, Dyn)}, Dyn);
    register_primitive("fiber-spawn", {reg_.register_func({}, Dyn)}, Dyn);
    register_primitive("fiber:join", {Dyn}, Dyn);
    register_primitive("channel:make", {Int}, Dyn, true);
    register_primitive("channel:send", {Dyn, Dyn}, Void);
    register_primitive("channel:recv", {Dyn}, Dyn);
    // std/data (trie)
    register_primitive("make-trie", {}, Dyn);
    register_primitive("trie-insert", {Dyn, String}, Dyn);
    register_primitive("trie-search", {Dyn, String}, Bool);
    register_primitive("trie-prefix?", {Dyn, String}, Bool);
    register_primitive("trie-keys", {Dyn}, Dyn);
    // std/csv
    register_primitive("csv-parse", {String}, Dyn);
    register_primitive("csv->rows", {String}, Dyn);
    register_primitive("csv->table", {String}, Dyn);
    register_primitive("csv-select", {Dyn, Dyn}, Dyn);
    register_primitive("csv-filter", {reg_.register_func({Dyn}, Bool), Dyn}, Dyn);
    register_primitive("csv-header", {Dyn}, Dyn);
    // Issue #1906 B5: type-checker primitive registration for
    // `column-names` shadows the std/csv definition at runtime for
    // DIRECT application of the symbol. The stdlib defines
    // `(define (column-names rows) (csv-header rows))` (lib/std/csv.aura:47),
    // but the primitive registration installs a runtime binding that
    // takes precedence, so `(column-names rows)` returns the type-checker
    // placeholder `()` instead of the stdlib wrapper's result.
    // Workaround (pre-fix) was let-binding to capture the stdlib binding;
    // root cause is this redundant primitive registration. The type checker
    // does not strictly need it - `column-names` resolves to a stdlib
    // `define` which the type checker can analyze via the global binding
    // (no primitive registration needed). Drop fixes the runtime shadow
    // without affecting type-checker arity/return-type inference for the
    // remaining 6 csv.* primitives (csv-header, csv-parse, csv->rows,
    // csv->table, csv-select, csv-filter).
    // Related: B9a / B9d (engine dispatcher hijacks json-stringify +
    // json-value - same bug family, pending in #1906 follow-ups).
    // std/json
    // Issue #4796 (closes the B9a/B9d follow-up above): only json-parse /
    // json-encode are engine primitives. json-stringify, json-value,
    // json-arr-items and json-obj-items are pure-Aura defines in
    // lib/std/json.aura (typed by lib/std/json.aura-type once required).
    // Registering them here made the type checker accept
    // (json-stringify x) without (require "std/json"), which then failed
    // at runtime with "unbound variable". Same class as #1906 B5 /
    // #1911 B8: drop the stale registrations.
    register_primitive("json-parse", {String}, Dyn);
    // std/socket (#1975 client; #2771 server listen/accept)
    register_primitive("tcp-connect", {String, Int}, Dyn);
    // Optional IPv4 host. One argument stays 127.0.0.1.
    register_primitive("tcp-listen", {Int, String}, Dyn, true);
    register_primitive("tcp-local-port", {Dyn}, Dyn);
    register_primitive("tcp-accept", {Dyn}, Dyn);
    register_primitive("tcp-accept-timeout", {Dyn, Int}, Dyn);
    // Issue #5716: millisecond accept timeout + binary bytevector IO + generic wait-fd.
    register_primitive("tcp-accept-timeout-ms", {Dyn, Int}, Dyn);
    // Issue #5448: optional third arg is the byte offset to send from.
    register_primitive("tcp-send", {Dyn, String}, Void, true);
    register_primitive("tcp-send-bytes", {Dyn, Dyn}, Dyn, true);
    // Issue #4545: optional maxlen (evaluator_primitives_io reads a[1]).
    // Issue #5727: an expiry answers 'timeout, so the result is not String.
    register_primitive("tcp-recv", {Dyn, Int}, Dyn, true);
    // Issue #5450: a total read deadline; answers a string, 'timeout, or ().
    register_primitive("tcp-recv-timeout", {Dyn, Int, Int}, Dyn);
    register_primitive("tcp-recv-bytes", {Dyn, Int}, Dyn, true);
    register_primitive("tcp-recv-bytes-timeout", {Dyn, Int, Int}, Dyn);
    register_primitive("wait-fd", {Dyn, Dyn, Int}, Dyn, true);
    // Issue #5450: shutdown(SHUT_WR) + drain + close for refusal responses.
    register_primitive("tcp-close-graceful", {Dyn, Int}, Void);
    register_primitive("tcp-close", {Dyn}, Void);
    // Issue #5723: native Aho-Corasick multi-pattern matching & f32/f64 batch top-k.
    register_primitive("ac:build", {Dyn}, Dyn, true);
    register_primitive("ac:find-all", {Int, String}, Dyn);
    register_primitive("ac:pattern-count", {Int}, Dyn);
    register_primitive("ac:release!", {Int}, Bool);
    register_primitive("vec:f32-pack", {Dyn}, Dyn);
    register_primitive("vec:f64-pack", {Dyn}, Dyn);
    register_primitive("vec:f32-matrix", {Dyn}, Dyn, true);
    register_primitive("vec:f64-matrix", {Dyn}, Dyn, true);
    register_primitive("vec:top-k", {Dyn, Dyn, Int}, Dyn, true);
    register_primitive("vec:cosine", {Dyn, Dyn}, Dyn);
    register_primitive("vec:l2", {Dyn, Dyn}, Dyn);
    // Issue #5711: native dot / norm / axpy.
    register_primitive("vec:dot", {Dyn, Dyn}, Dyn);
    register_primitive("vec:norm", {Dyn}, Dyn);
    register_primitive("vec:axpy", {Dyn, Dyn, Dyn}, Dyn);
    register_primitive("vec:release!", {Int}, Bool);
    // std/algorithm
    register_poly_primitive("sorted?", {Dyn, reg_.register_func({_a, _a}, Bool)}, Bool, {_a});
    register_poly_primitive("sort-by", {Dyn, reg_.register_func({_a}, _b)}, Dyn, {_a, _b});
    register_poly_primitive("sort-stable", {Dyn, reg_.register_func({_a, _a}, Bool)}, Dyn, {_a});
    register_poly_primitive("unique", {Dyn}, Dyn, {_a});
    register_poly_primitive("min-by", {Dyn, reg_.register_func({_a}, _b)}, Dyn, {_a, _b});
    register_poly_primitive("max-by", {Dyn, reg_.register_func({_a}, _b)}, Dyn, {_a, _b});
    register_poly_primitive("permutations", {Dyn}, Dyn, {_a});
    register_poly_primitive("merge-sorted", {Dyn, Dyn, reg_.register_func({_a, _a}, Bool)}, Dyn,
                            {_a});
    // std/combinators
    register_poly_primitive("identity", {_a}, _a, {_a});
    register_poly_primitive("const", {_a, _b}, _a, {_a, _b});
    register_poly_primitive("flip", {reg_.register_func({_a, _b}, _c)},
                            reg_.register_func({_b, _a}, _c), {_a, _b, _c});
    register_poly_primitive("compose", {reg_.register_func({_b}, _c), reg_.register_func({_a}, _b)},
                            reg_.register_func({_a}, _c), {_a, _b, _c});
    register_poly_primitive("complement", {reg_.register_func({_a}, Bool)},
                            reg_.register_func({_a}, Bool), {_a});
    // std/datetime
    // Core wall-clock decomposers: pure Aura in lib/std/datetime.aura.
    // Keep type-checker registrations only for names that still need
    // arity/return hints when the stdlib module is not yet loaded; pure
    // calendar helpers that are fully implemented in Aura MUST NOT be
    // registered here (Issue #1911 B8 — same class as #1906 B5).
    register_primitive("timestamp", {}, Int);
    register_primitive("timestamp->year", {Int}, Int);
    register_primitive("timestamp->month", {Int}, Int);
    register_primitive("timestamp->day", {Int}, Int);
    register_primitive("timestamp->hour", {Int}, Int);
    register_primitive("timestamp->minute", {Int}, Int);
    // Issue #1911 B8: type-checker primitive registration for
    // `leap-year?` and `days-in-month` shadows the std/datetime
    // definitions at runtime for DIRECT application of the name.
    // lib/std/datetime.aura implements both as pure Aura:
    //   (define (leap-year? y) (and (= (modulo y 4) 0) …))
    //   (define (days-in-month y m) (if (= m 2) (if (leap-year? y) 29 28) …))
    // The engine treated the type-checker primitive as a runtime
    // placeholder for some call sites, so `(days-in-month 2023 2)`
    // returned 29 (leap branch) instead of 28, and `(leap-year? 2023)`
    // returned Dyn `()` for some inputs. Let-binding captured the
    // stdlib binding as a workaround.
    // Root cause is the same as #1906 B5 (column-names): redundant
    // register_primitive for a name whose sole implementation is a
    // stdlib `define`. The type checker does not need these — after
    // (require "std/datetime") the defines provide typed bindings.
    // Drop both registrations; leave the remaining timestamp-* arity
    // hints (still useful for free-standing typecheck before require).
    // Related: B9a/B9d json-stringify/json-value (same family).
    // std/random
    register_primitive("make-random", {}, Dyn);
    register_primitive("random-next", {Dyn}, Dyn);
    register_primitive("random-integer", {Dyn}, Int);
    register_primitive("random-float", {Dyn}, Float);
    register_primitive("random-range", {Int, Int, Dyn}, Int);
    register_primitive("shuffle", {Dyn, Dyn}, Dyn);
    // std/set
    register_primitive("set", {Dyn}, Dyn);
    register_primitive("set-add", {Dyn, Dyn}, Dyn);
    register_primitive("set-remove", {Dyn, Dyn}, Dyn);
    register_primitive("set-member?", {Dyn, Dyn}, Bool);
    register_primitive("set-empty?", {Dyn}, Bool);
    register_primitive("set-union", {Dyn, Dyn}, Dyn);
    register_primitive("set-intersect", {Dyn, Dyn}, Dyn);
    register_primitive("set-difference", {Dyn, Dyn}, Dyn);
    register_primitive("set->list", {Dyn}, Dyn);
    register_primitive("list->set", {Dyn}, Dyn);
    register_primitive("set-size", {Dyn}, Int);
    register_primitive("set-subset?", {Dyn, Dyn}, Bool);
    register_primitive("set-equal?", {Dyn, Dyn}, Bool);
    // std/queue
    register_primitive("make-queue", {}, Dyn);
    register_primitive("enqueue", {Dyn, Dyn}, Dyn);
    register_primitive("dequeue", {Dyn}, Dyn);
    register_primitive("queue-front", {Dyn}, Dyn);
    register_primitive("queue-rest", {Dyn}, Dyn);
    register_primitive("queue-empty?", {Dyn}, Bool);
    register_primitive("queue-length", {Dyn}, Int);
    register_primitive("queue->list", {Dyn}, Dyn);
    register_primitive("list->queue", {Dyn}, Dyn);
    // std/stack
    register_primitive("make-stack", {}, Dyn);
    register_primitive("stack-push", {Dyn, Dyn}, Dyn);
    register_primitive("stack-pop", {Dyn}, Dyn);
    register_primitive("stack-top", {Dyn}, Dyn);
    register_primitive("stack-empty?", {Dyn}, Bool);
    register_primitive("stack-length", {Dyn}, Int);
    register_primitive("stack->list", {Dyn}, Dyn);
    register_primitive("list->stack", {Dyn}, Dyn);
    // std/evolve
    // Issue #63 Phase 3: evolve-strategy now returns the new strategy name (String).
    register_primitive("evolve-strategy", {String}, String);
    register_primitive("mw:define-strategy", {String, String}, Bool);
    register_primitive("register-strategy!", {String, String}, Bool);
    register_primitive("strategy-field", {String, String}, Dyn);
    register_primitive("strategy-set-field!", {String, String, Dyn}, Bool);
    register_primitive("strategy-inspect", {String}, String);
    // ── Capability primitives ──
    register_primitive("with-capability", {String, Dyn}, Dyn);
    register_primitive("with-request-arena", {Dyn}, Dyn);
    register_primitive("capability?", {String}, Bool);
    register_primitive("check-capability", {String}, Bool);
    register_primitive("capability-stack", {}, Dyn);
}
TypeId InferenceEngine::lub(TypeId a, TypeId b) {
    last_join_gate_error_ = false;
    if (a == b)
        return a;
    const auto int_ty = reg_.int_type();
    const auto float_ty = reg_.lookup_type("Float");
    // Int → Float promotion for two grounds already in hand.
    if ((a == int_ty && b == float_ty) || (a == float_ty && b == int_ty))
        return float_ty;
    // Issue #5939: a branch that is still a type variable joined with a
    // concrete ground takes that ground on the gradual (soft) face.
    // Under production typing the #5300 rule below must stay in charge:
    // an unbound parameter joined with Int must remain a remembered
    // variable, not collapse to a ground (which breaks gradual rebind
    // gates and ac4515/ac5300/ac5303).
    const bool production_join = aura::compiler::typed_audit::production_hard_face_active() ||
                                 aura::compiler::typed_audit::production_defaults_active();
    // Issue #5939/#5986: a recursive lambda's own forward return variable is
    // a fixed point, not an unbound parameter (#5300). When one branch is a
    // concrete ground and the other is __letrec_ret, bind it so the recursive
    // function's return type is known to its caller (letrec_bad stays gated
    // while ac5300 parameter joins stay remembered variables).
    {
        const auto ra = cs_.normalize(a);
        const auto rb = cs_.normalize(b);
        const auto is_rec_ret = [&](TypeId t) {
            return reg_.is_var(t) && reg_.name_of(t) == "__letrec_ret";
        };
        if (is_rec_ret(ra) && !reg_.is_var(rb) && rb != reg_.dynamic_type() &&
            rb != reg_.void_type()) {
            cs_.consistent_unify(ra, rb);
            return cs_.normalize(ra);
        }
        if (is_rec_ret(rb) && !reg_.is_var(ra) && ra != reg_.dynamic_type() &&
            ra != reg_.void_type()) {
            cs_.consistent_unify(rb, ra);
            return cs_.normalize(rb);
        }
    }
    if (!production_join) {
        const auto an = cs_.normalize(a);
        const auto bn = cs_.normalize(b);
        if (an != bn && reg_.is_var(an) && !reg_.is_var(bn)) {
            cs_.consistent_unify(an, bn);
            return cs_.normalize(an);
        }
        if (an != bn && reg_.is_var(bn) && !reg_.is_var(an)) {
            cs_.consistent_unify(bn, an);
            return cs_.normalize(bn);
        }
    }
    // Issue #4107: under the production face a pair of distinct grounds
    // reaching synthesize_flat_if's join must not publish a solved
    // Dynamic (the authoritative-Dynamic hole behind `(if p 1 "a")`).
    // The Int/Float promotion above and the gradual fallback below are
    // unchanged; an arm already typed Dynamic no longer early-returns
    // ahead of this block (Issue #4684). Issue #4515: is_var reads the raw
    // registry tag, which stays TYPE_VAR for a lambda parameter even
    // after consistent_unify bound its union-find rep to a ground type
    // (binding_[root]). Normalize both ids through the constraint
    // system first — find_var returns binding_[root] — so a bound
    // representative takes the ground gate exactly like the arithmetic
    // peel's normalize-before-gate order. An id still a variable after
    // normalization is genuinely unbound. A variable joined with a scalar
    // stays a variable that remembers that scalar (#5300): publishing
    // Dynamic made the next integer branch look like Dynamic~Int and
    // fail-closed solve_delta. A different ground still reports a hard
    // TypeError — never a successful Dynamic — but the refused join now
    // yields an unknown (#5363: a fresh variable, see below) instead of
    // void_type(), so the mismatch cannot cascade into "got Void" errors
    // one expression away.
    // infer_flat demotes the type-export authority when that error was
    // reported (last_type_export_authoritative_).
    if (!production_join)
        return reg_.dynamic_type(); // safe fallback
    a = cs_.normalize(a);
    b = cs_.normalize(b);
    if (a == b)
        return a;
    // Issue #5363: Void is "no value", not a ground a gradual join can
    // contradict. `(if p 1 (display …))`, a cond arm whose body is a
    // statement, and an if with no else (its implicit Void arm) all join a
    // value with Void. Reporting "if branches join Int and Void" for code
    // that runs is noise, and returning void_type() from a failed join
    // poisoned every later use of the result ("argument 0: expected s, got
    // Void", "if branches join Bool and Void" one level up). A Void arm adds
    // no constraint, so the join is the other side.
    const auto void_ty = reg_.void_type();
    if (a == void_ty || b == void_ty)
        return a == void_ty ? b : a;
    const auto dyn_ty = reg_.dynamic_type();
    auto project = [&](TypeId t) -> TypeId {
        if (!reg_.is_var(t))
            return t;
        const auto it = join_ground_.find(t.index);
        if (it == join_ground_.end())
            return t;
        switch (it->second) {
            case aura::core::TypeTag::INT:
                return int_ty;
            case aura::core::TypeTag::BOOL:
                return reg_.bool_type();
            case aura::core::TypeTag::STRING:
                return reg_.string_type();
            case aura::core::TypeTag::FLOAT:
                return float_ty;
            case aura::core::TypeTag::VOID:
                return reg_.void_type();
            default:
                return t;
        }
    };
    const TypeId pa = project(a);
    const TypeId pb = project(b);
    auto remember = [&](aura::core::TypeTag tag) -> TypeId {
        const auto v = cs_.fresh_var();
        join_ground_.emplace(v.index, tag);
        return v;
    };
    auto scalar_tag = [&](TypeId t) -> std::optional<aura::core::TypeTag> {
        if (!t.valid() || reg_.is_var(t) || t == dyn_ty)
            return std::nullopt;
        switch (reg_.tag_of(t)) {
            case aura::core::TypeTag::INT:
            case aura::core::TypeTag::BOOL:
            case aura::core::TypeTag::STRING:
            case aura::core::TypeTag::FLOAT:
            case aura::core::TypeTag::VOID:
                return reg_.tag_of(t);
            default:
                return std::nullopt;
        }
    };
    const bool a_var = reg_.is_var(a);
    const bool b_var = reg_.is_var(b);
    // A remembered numeric join promotes the same way two grounds do.
    // The variable side stays a float-join so the parameter is not collapsed.
    if ((pa == int_ty && pb == float_ty) || (pa == float_ty && pb == int_ty)) {
        if (a_var || b_var)
            return remember(aura::core::TypeTag::FLOAT);
        return float_ty;
    }
    const bool pa_var = reg_.is_var(pa);
    const bool pb_var = reg_.is_var(pb);
    // Different concrete grounds, including a join var whose remembered
    // ground disagrees and a real Dynamic joined with a ground (#4684).
    if (!pa_var && !pb_var && pa != pb) {
        last_join_gate_error_ = true;
        // Issue #5363: one join site can be reached more than once (a cond
        // lowers to nested ifs, all at one range) and each pass saw the
        // previous failure's Void, so one range stacked contradictory
        // "join X and Void" lines. Report the first join at a range; later
        // joins there are the same fact restated.
        const std::uint64_t loc_key =
            (static_cast<std::uint64_t>(cur_loc_.line) << ::aura::scale::kBits32) | cur_loc_.column;
        if (join_error_locs_.insert(loc_key).second) {
            diag_.report(
                Diagnostic(ErrorKind::TypeError,
                           "incompatible ground types: if branches join " +
                               diagnostic_type_name(reg_, cs_, pa) + " and " +
                               diagnostic_type_name(reg_, cs_, pb) + " under production typing",
                           cur_loc_, static_cast<std::uint32_t>(cur_node_))
                    .with_blame(BlameInfo{BlameParty::Implicit, "", "compile"})
                    .with_suggestion("add explicit type annotations so both if branches agree"));
        }
        // Issue #5363: the refused join's result is an unknown value, not a
        // value-less one. Returning void_type() here propagated Void into
        // every enclosing expression (argument checks, the next branch's
        // join, an enclosing call's return) and manufactured errors far from
        // the real mismatch. A fresh variable keeps the result gradual
        // without publishing an authoritative Dynamic (#4107).
        return cs_.fresh_var();
    }
    // Same concrete type, but one side is still a variable (a parameter
    // or a prior join of one). Stay gradual instead of publishing Dynamic.
    if (pa == pb && (a_var || b_var)) {
        if (const auto tag = scalar_tag(pa))
            return remember(*tag);
        if (pa == dyn_ty)
            return dyn_ty;
        return cs_.fresh_var();
    }
    if (pa == pb)
        return pa;
    // Issue #5279: car/cdr results are named list-elem vars. Joining one
    // with a ground must stay an unconstrained variable, or the outer if
    // sees Dynamic and trips the #4684 gate.
    const auto list_elem = [&](TypeId t) {
        return reg_.is_var(t) && reg_.name_of(t) == "list-elem";
    };
    if (list_elem(a) || list_elem(b) || list_elem(pa) || list_elem(pb))
        return cs_.fresh_var();
    // var ∪ Dynamic stays Dynamic, so a later ground join still hits #4684.
    if (pa == dyn_ty || pb == dyn_ty)
        return dyn_ty;
    if (const auto tag = scalar_tag(pa))
        return remember(*tag);
    if (const auto tag = scalar_tag(pb))
        return remember(*tag);
    // Two unbound variables stay a variable. A non-scalar ground (a
    // function type) stays Dynamic so the next branch cannot hide it.
    if (pa_var && pb_var)
        return cs_.fresh_var();
    return dyn_ty;
}
// ═══════════════════════════════════════════════════════════
// FlatAST Inference (bypasses Expr* reconstruction)
// ═══════════════════════════════════════════════════════════
// FlatAST version of analyze_predicate
// Issue #281: OccurrenceInfoFlat moved to the module interface
// (type_checker.ixx) so the InferenceEngine's predicate memo
// can use it as a value type.
// Forward decl for #280 follow-up #1: combine-bits path uses
// compute_narrowing_evidence to walk each or-branch predicate.
static std::optional<std::uint32_t> compute_narrowing_evidence(const FlatAST& flat,
                                                               const StringPool& pool,
                                                               NodeId cond_id, TypeRegistry& reg);
static std::optional<OccurrenceInfoFlat> analyze_predicate_flat(const FlatAST& flat,
                                                                const StringPool& pool,
                                                                NodeId cond_id, TypeRegistry& reg,
                                                                bool& meet_used, bool& join_used) {
    meet_used = false;
    join_used = false;
    auto cond = flat.get(cond_id);
    if (cond.tag != NodeTag::Call || cond.children.empty())
        return std::nullopt;
    auto fn_id = cond.child(0);
    auto fn = flat.get(fn_id);
    // Check for (not p)
    if (fn.tag == NodeTag::Variable) {
        auto fn_name = pool.resolve(fn.sym_id);
        if (fn_name == "not" && cond.children.size() >= 2) {
            bool m1 = false, j1 = false;
            auto inner = analyze_predicate_flat(flat, pool, cond.child(1), reg, m1, j1);
            if (inner) {
                meet_used |= m1;
                join_used |= j1;
            }
            if (inner) {
                inner->is_negation = !inner->is_negation;
                return inner;
            }
            return std::nullopt;
        }
        // Check for (and p1 p2) — combine predicates for the same variable
        if (fn_name == "and") {
            std::optional<OccurrenceInfoFlat> result;
            // Issue #281 follow-up #2: track the OR-combined bitmask
            // across all branch predicates. Each branch may have
            // its own narrowing; the AND of the predicates implies
            // all of them hold in the then-branch, so we OR the
            // bits (any predicate being true is a sufficient
            // narrowing signal). The refined_type is still
            // intersected via the conservative LUB rules.
            std::uint32_t combined_evidence = 0;
            for (std::size_t i = 1; i < cond.children.size(); i++) {
                bool mi = false, ji = false;
                auto inner = analyze_predicate_flat(flat, pool, cond.child(i), reg, mi, ji);
                meet_used |= mi;
                join_used |= ji;
                if (auto bit = compute_narrowing_evidence(flat, pool, cond.child(i), reg))
                    combined_evidence |= *bit;
                if (inner) {
                    if (!result) {
                        result = inner;
                    } else if (inner->var_name == result->var_name) {
                        // Same variable: in the then-branch of (and p1 p2),
                        // the variable satisfies BOTH predicates, so use
                        // the intersection. Issue #338: use the new
                        // TypeRegistry::meet helper for the
                        // intersection. Pre-#338 the engine fell
                        // back to dynamic_type() on any mismatch
                        // (overly conservative). Post-#338 the
                        // meet helper returns the most specific
                        // common subtype — which is just `a` if
                        // both refine to the same type, or
                        // dynamic_type() if the types differ
                        // (Aura has no real intersection types
                        // yet). The structural behavior is
                        // identical for the common case, but
                        // the meet helper is the right
                        // extension point when real
                        // intersection types land.
                        result->refined_type = reg.meet(result->refined_type, inner->refined_type);
                        // Issue #338: the meet helper was
                        // called. The bump happens at the
                        // call site in synthesize_flat_if
                        // (analyze_predicate_flat is a
                        // static free function, no
                        // access to InferenceEngine::stats_).
                        meet_used = true;
                    }
                }
            }
            return result;
        }
        // Check for (or p1 p2) — conservative LUB over the same variable.
        // Issue #279: previously took the first match, which is too narrow
        // when the second branch narrows to a different type. Now we
        // collect all OccurrenceInfoFlat entries for the same variable
        // and pick the type that subsumes all of them. In the absence of
        // a real union type system, the conservative choice is:
        //   - 0 matches  → std::nullopt (no information)
        //   - 1 match    → that type
        //   - 2+ matches same type  → that type
        //   - 2+ matches different types  → reg.dynamic_type() (Any) +
        //                                   is_negation = false (this is
        //                                   a then-branch disjunct, not a
        //                                   negation). We then-branch
        //                                   dynamic, but the *else-branch*
        //                                   (when the disjunction is
        //                                   exhausted) still gets the
        //                                   pre-disjunction type via the
        //                                   caller's `if` walker.
        if (fn_name == "or") {
            std::optional<OccurrenceInfoFlat> result;
            // Issue #280 follow-up #1: track all bitmasks for the
            // OR's predicates (not just first-match). When the
            // narrow_evidence bitmask is captured (Issue #280), the
            // OR-disjunction records the union of all predicate bits
            // so DeadCoercionEliminationPass / JIT see the full
            // evidence for the then-branch. The refined_type field
            // is still picked per the conservative LUB rules
            // (#279) — only the bitmask changes here.
            std::uint32_t combined_evidence = 0;
            for (std::size_t i = 1; i < cond.children.size(); i++) {
                bool mi = false, ji = false;
                auto inner = analyze_predicate_flat(flat, pool, cond.child(i), reg, mi, ji);
                meet_used |= mi;
                join_used |= ji;
                if (!inner)
                    continue;
                // Compute the predicate name's bitmask and OR it in.
                // The call to narrowing_bit_for walks the predicate
                // node the same way Issue #280 does for the
                // single-predicate case.
                std::uint32_t branch_evidence = 0;
                if (auto info = compute_narrowing_evidence(flat, pool, cond.child(i), reg)) {
                    branch_evidence = *info;
                }
                combined_evidence |= branch_evidence;
                if (!result) {
                    result = inner;
                } else if (result->var_name == inner->var_name) {
                    // Issue #338: use the join helper to
                    // widen (was gated on != before; the
                    // helper is idempotent on equal
                    // types, so unconditional is
                    // safe and consistent with the
                    // meet path in the and branch).
                    result->refined_type = reg.join(result->refined_type, inner->refined_type);
                    // The join helper was called. Bump
                    // happens at the call site.
                    join_used = true;
                } else {
                    // Different variables on each branch — can't combine.
                    // Conservative: drop both, return std::nullopt.
                    return std::nullopt;
                }
            }
            // The combined_evidence is captured by the caller
            // (synthesize_flat_if) via last_if_narrowing_. We don't
            // attach it to the result here; the or-children get
            // walked individually, and the bitmask accumulates in
            // last_if_narrowing_ in synthesize_flat_if (line ~2493).
            // This loop above is the per-branch piece; the per-if
            // accumulation happens in synthesize_flat_if.
            (void)combined_evidence;
            return result;
        }
        // Check for (type? x "TypeName")
        if (fn_name == "type?" && cond.children.size() == 3) {
            auto var_id = cond.child(1);
            auto var_node = flat.get(var_id);
            auto type_lit_id = cond.child(2);
            auto type_lit = flat.get(type_lit_id);
            if (var_node.tag == NodeTag::Variable && type_lit.tag == NodeTag::LiteralString) {
                auto type_name = pool.resolve(type_lit.sym_id);
                auto type_id = reg.lookup_type(std::string(type_name));
                if (type_id.valid()) {
                    // Issue #342: populate provenance
                    // fields (predicate_name +
                    // source_cond_id) so subsequent
                    // diagnostics can attach a
                    // BlameInfo with the Narrowing
                    // party.
                    OccurrenceInfoFlat occ{std::string(pool.resolve(var_node.sym_id)), type_id};
                    occ.predicate_name = "type?";
                    occ.source_cond_id = cond_id;
                    return occ;
                }
            }
            return std::nullopt;
        }
        // Must be a predicate call: (pred? x)
        if (cond.children.size() == 2) {
            auto arg_id = cond.child(1);
            auto arg = flat.get(arg_id);
            if (arg.tag == NodeTag::Variable) {
                auto var_name = pool.resolve(arg.sym_id);
                // Issue #342: helper to construct the
                // OccurrenceInfoFlat with provenance
                // fields populated (predicate_name +
                // source_cond_id).
                auto make_occ = [&](const std::string& pname, aura::core::TypeId tid) {
                    OccurrenceInfoFlat occ{std::string(var_name), tid};
                    occ.predicate_name = pname;
                    occ.source_cond_id = cond_id;
                    return occ;
                };
                auto make_occ_sv = [&](std::string_view pname, aura::core::TypeId tid) {
                    return make_occ(std::string(pname), tid);
                };
                if (fn_name == "string?")
                    return make_occ("string?", reg.string_type());
                else if (fn_name == "number?" || fn_name == "integer?")
                    return make_occ_sv(fn_name, reg.int_type());
                else if (fn_name == "boolean?")
                    return make_occ("boolean?", reg.bool_type());
                else if (fn_name == "null?" || fn_name == "void?")
                    return make_occ_sv(fn_name, reg.void_type());
                else if (fn_name == "pair?")
                    // Issue #279: pair? should refine to the Pair type,
                    // not register a fresh (Dynamic)->Dynamic func type.
                    // The pre-#279 behavior created a brand-new func TypeId
                    // per (pair? x) site, which is wasteful and inaccurate
                    // (the variable isn't a function — it's a cons pair).
                    // We use lookup_type("Pair") for the pre-registered
                    // PAIR type. lookup_type returns an invalid TypeId
                    // only if Pair isn't registered; that shouldn't happen
                    // given the TypeRegistry constructor pre-registers it,
                    // but we fall back to dynamic_type() in the safety
                    // case to avoid UB.
                    return make_occ("pair?", [&]() {
                        auto p = reg.lookup_type("Pair");
                        return p.valid() ? p : reg.dynamic_type();
                    }());
                else if (fn_name == "list?")
                    // Issue #279: add list? predicate for Vector refinement
                    // (was missing pre-#279). Same lookup_type fallback
                    // pattern as pair?.
                    return make_occ("list?", [&]() {
                        auto v = reg.lookup_type("Vector");
                        return v.valid() ? v : reg.dynamic_type();
                    }());
                else if (fn_name == "symbol?")
                    return make_occ("symbol?", reg.dynamic_type());
                else if (fn_name == "float?")
                    return make_occ("float?", reg.lookup_type("Float"));
                else if (fn_name == "hash?")
                    return make_occ("hash?", reg.dynamic_type());
                else if (fn_name == "procedure?")
                    return make_occ("procedure?", reg.dynamic_type());
                else {
                    // Issue #279 follow-up #4: consult the
                    // custom-predicate registry. If this
                    // predicate name was registered via
                    // (register-predicate! name type-name),
                    // refine the variable to the named type.
                    // The registry lives in aura.core.mutation
                    // (shared by both this module and the
                    // evaluator module's Aura primitive).
                    if (auto custom_type_name = aura::ast::mutation::lookup_custom_predicate_type(
                            std::string(fn_name))) {
                        auto tid = reg.lookup_type(*custom_type_name);
                        if (tid.valid())
                            return make_occ_sv(fn_name, tid);
                    }
                }
            }
        }
    }
    return std::nullopt;
}
void InferenceEngine::add_deferred_coercion(const FlatAST& flat, NodeId parent,
                                            std::uint32_t child_index, NodeId original_child,
                                            std::uint32_t type_tag, std::uint32_t type_id,
                                            std::uint32_t src_line, std::uint32_t src_col,
                                            std::uint64_t explicit_source_mutation_id,
                                            std::uint32_t explicit_predicate_cond_node,
                                            std::uint32_t explicit_narrow_evidence) {
    // Issue #4670: a freed parent or inner is not part of the live program.
    // Recording it lets apply_coercion_map close a cycle through the
    // uncleared child vector of the recycled cluster.
    if (original_child != aura::ast::NULL_NODE && original_child < flat.size() &&
        flat.is_free_slot(original_child))
        return;
    if (parent != aura::ast::NULL_NODE && parent < flat.size() && flat.is_free_slot(parent))
        return;
    // Issue #1924 / #2512 / #2991: first-class session provenance. Explicit
    // check_flat / synthesize_flat_call args + engine active mid beat TLS
    // and must never be overwritten by log.back() or leftover NarrowingRecords
    // from a later mutate (high-frequency blame epoch bug).
    aura::compiler::DeferredCoercionProvenanceIn pin;
    pin.explicit_mid = explicit_source_mutation_id;
    pin.explicit_pred = explicit_predicate_cond_node;
    pin.explicit_narrow = explicit_narrow_evidence;
    pin.engine_active_mid = cs_.active_mutation_id();
    pin.engine_active_pred =
        last_predicate_cond_id_ != 0 ? last_predicate_cond_id_ : cs_.active_predicate_cond_node();
    pin.engine_last_narrow = last_if_narrowing_;
    if (!flat.all_mutations().empty())
        pin.log_back_mid = flat.all_mutations().back().mutation_id;
    const auto session = aura::compiler::deferred_coercion_session_mid(pin);
    const auto want_pred = pin.explicit_pred != 0 ? pin.explicit_pred : pin.engine_active_pred;
    for (const auto& nr : flat.all_narrowings()) {
        if (want_pred != 0 && nr.cond_node != want_pred)
            continue;
        if (session != 0 && nr.source_mutation_id != 0 && nr.source_mutation_id != session) {
            // Issue #3046: reject leftover NarrowingRecords from prior epochs.
            aura::compiler::g_coercion_blame_stale_narrowing_drop_total.fetch_add(
                1, std::memory_order_relaxed);
            continue; // leftover from an earlier/later mutate
        }
        if (nr.source_mutation_id != 0 && pin.narrowing_mid == 0)
            pin.narrowing_mid = nr.source_mutation_id;
        if (nr.cond_node != 0 && pin.narrowing_pred == 0)
            pin.narrowing_pred = static_cast<std::uint32_t>(nr.cond_node);
        if (nr.narrow_evidence != 0 && pin.narrowing_evidence == 0)
            pin.narrowing_evidence = nr.narrow_evidence;
        if (pin.narrowing_pred != 0 && (session == 0 || pin.narrowing_mid == session))
            break;
    }
    aura::compiler::CoercionEntry draft{};
    draft.parent_id = static_cast<std::uint32_t>(parent);
    draft.original_child = static_cast<std::uint32_t>(original_child);
    aura::compiler::resolve_deferred_coercion_provenance(draft, pin);
    const auto cond_node = draft.predicate_cond_node;
    const auto mutation_id = draft.source_mutation_id;
    const auto narrow_ev = draft.narrow_evidence;
    // Issue #2991 post-condition: under a non-zero session, mid is non-zero.
    if (session != 0 && mutation_id == 0) {
        if (cs_.metrics_) {
            auto* m = static_cast<struct CompilerMetrics*>(cs_.metrics_);
            m->coercion_blame_missing_total.fetch_add(1, std::memory_order_relaxed);
        }
    } else if (session != 0 && mutation_id != 0 && cs_.metrics_) {
        auto* m = static_cast<struct CompilerMetrics*>(cs_.metrics_);
        m->coercion_blame_chain_complete_total.fetch_add(1, std::memory_order_relaxed);
    }
    if (original_child != aura::ast::NULL_NODE)
        cs_.push_blame_affected_node(static_cast<std::uint32_t>(original_child));
    if (parent != aura::ast::NULL_NODE)
        cs_.push_blame_affected_node(static_cast<std::uint32_t>(parent));
    if (cs_.active_affected_node() == 0 && original_child != aura::ast::NULL_NODE)
        cs_.set_active_blame_context(cond_node, static_cast<std::uint32_t>(original_child));
    coercions_.add(parent, child_index, original_child, type_tag, type_id, src_line, src_col,
                   cond_node, mutation_id, narrow_ev);
    if (cs_.metrics_) {
        auto* m = static_cast<struct CompilerMetrics*>(cs_.metrics_);
        if (narrow_ev != 0 || cond_node != 0 || mutation_id != 0) {
            m->coercion_post_narrow_elim_opportunities_total.fetch_add(1,
                                                                       std::memory_order_relaxed);
            if (cond_node != 0 && mutation_id != 0)
                m->coercion_narrow_blame_chain_hits_total.fetch_add(1, std::memory_order_relaxed);
            const bool stamped =
                mutation_id != 0 && (cond_node != 0 || original_child != aura::ast::NULL_NODE);
            if (stamped) {
                m->blame_propagation_coercion_stamped_total.fetch_add(1, std::memory_order_relaxed);
                m->blame_chain_complete_total.fetch_add(1, std::memory_order_relaxed);
            } else if (mutation_id != 0 || !flat.all_mutations().empty()) {
                m->blame_propagation_miss_total.fetch_add(1, std::memory_order_relaxed);
            }
        } else if (!flat.all_mutations().empty() || cs_.active_mutation_id() != 0) {
            m->blame_propagation_miss_total.fetch_add(1, std::memory_order_relaxed);
            m->coercion_blame_missing_total.fetch_add(1, std::memory_order_relaxed);
        }
    }
}
void InferenceEngine::seed_mutation_touched_roots(const FlatAST& flat, const StringPool& pool,
                                                  const std::vector<NodeId>& occurrence_targets,
                                                  std::uint64_t mutation_id) {
    std::unordered_set<NodeId> target_set(occurrence_targets.begin(), occurrence_targets.end());
    // Issue #1529: seed blame context from first occurrence if-predicate
    // so subsequent add_delta stamps carry predicate_cond_node.
    std::uint32_t primary_pred = 0;
    std::uint32_t primary_affected = 0;
    for (const auto& nr : flat.all_narrowings()) {
        if (nr.source_mutation_id != 0 && nr.source_mutation_id != mutation_id)
            continue;
        if (!target_set.empty() && target_set.count(nr.if_node) == 0 &&
            nr.source_mutation_id != mutation_id)
            continue;
        if (!nr.refined_type_str.empty()) {
            auto tid = reg_.lookup_type(nr.refined_type_str);
            if (tid.valid() && reg_.is_var(tid))
                cs_.mark_touched_on_delta(tid, true);
        }
        // Prefer NarrowingRecord's if_node as affected + cond as predicate.
        if (primary_affected == 0 && nr.if_node != 0)
            primary_affected = static_cast<std::uint32_t>(nr.if_node);
        if (nr.if_node != 0)
            cs_.push_blame_affected_node(static_cast<std::uint32_t>(nr.if_node));
    }
    for (auto if_id : occurrence_targets) {
        if (if_id == NULL_NODE || if_id >= flat.size())
            continue;
        auto v = flat.get(if_id);
        if (v.children.empty())
            continue;
        auto cond_id = v.child(0);
        if (cond_id == NULL_NODE)
            continue;
        if (primary_pred == 0)
            primary_pred = static_cast<std::uint32_t>(cond_id);
        if (primary_affected == 0)
            primary_affected = static_cast<std::uint32_t>(if_id);
        cs_.push_blame_affected_node(static_cast<std::uint32_t>(if_id));
        bool meet_used = false;
        bool join_used = false;
        auto occ = analyze_predicate_flat(flat, pool, cond_id, reg_, meet_used, join_used);
        if (occ && occ->refined_type.valid() && reg_.is_var(occ->refined_type))
            cs_.mark_touched_on_delta(occ->refined_type, true);
    }
    cs_.set_active_mutation_id(mutation_id);
    // Issue #1924: never leave primary_affected zero when we have
    // occurrence targets — fall back to first target if-node.
    if (primary_affected == 0 && !occurrence_targets.empty()) {
        for (auto if_id : occurrence_targets) {
            if (if_id != NULL_NODE && if_id < flat.size()) {
                primary_affected = static_cast<std::uint32_t>(if_id);
                break;
            }
        }
    }
    cs_.set_active_blame_context(primary_pred, primary_affected);
    if (cs_.metrics_ && mutation_id != 0) {
        auto* m = static_cast<struct CompilerMetrics*>(cs_.metrics_);
        if (primary_pred != 0 && primary_affected != 0) {
            m->blame_propagation_narrow_stamped_total.fetch_add(1, std::memory_order_relaxed);
            m->blame_chain_complete_total.fetch_add(1, std::memory_order_relaxed);
        } else if (primary_affected != 0) {
            // Mutation + affected without pred is still a partial stamp
            // (non-occurrence mutate) — count complete for non-if paths.
            m->blame_chain_complete_total.fetch_add(1, std::memory_order_relaxed);
        } else {
            m->blame_propagation_miss_total.fetch_add(1, std::memory_order_relaxed);
        }
    }
}
// Issue #4682 step 5c: set while infer_flat_partial's affected loop runs,
// after its own seed_workspace_value_defines.
namespace {
    thread_local const void* seeded_pass_engine = nullptr;
    struct SeededPassMarker4682 {
        const void* prev;
        explicit SeededPassMarker4682(const void* eng)
            : prev(seeded_pass_engine) {
            seeded_pass_engine = eng;
        }
        ~SeededPassMarker4682() { seeded_pass_engine = prev; }
        SeededPassMarker4682(const SeededPassMarker4682&) = delete;
        SeededPassMarker4682& operator=(const SeededPassMarker4682&) = delete;
        SeededPassMarker4682(SeededPassMarker4682&&) = delete;
        SeededPassMarker4682& operator=(SeededPassMarker4682&&) = delete;
    };
} // namespace
TypeId InferenceEngine::infer_flat(FlatAST& flat, StringPool& pool, NodeId id, bool preserve_cs) {
    if (id == NULL_NODE || id >= flat.size() || flat.is_free_slot(id))
        return reg_.dynamic_type();
    // Issue #5533: one shared hold for this call. tag_of / func_of / is_var
    // nest on the fiber frame. init_primitive_env already ran in the ctor,
    // so the ~280 primitive registrations do not upgrade this hold.
    aura::core::TypeRegistry::ReadGuard reg_read(reg_);
    // Issue #168 Phase 1: epoch gate. If the cache epoch has
    // advanced since the last inference (i.e., a mutation
    // happened that the type system might not have observed
    // via is_dirty propagation), invalidate the cache globally
    // for this call. We can't easily clear cached types on
    // every node (would need a FlatAST-wide walk to mark
    // dirty, which is expensive), so we gate the cache check
    // on epoch_invalidated_ — a single bool, set per-call.
    if (cache_epoch_ != last_inference_epoch_) {
        epoch_invalidated_ = true;
        last_inference_epoch_ = cache_epoch_;
        ++epoch_invalidations_;
        // Issue #1923: do NOT wholesale-clear predicate_memo_ on
        // epoch change. Entries with epoch != cache_epoch_ miss
        // automatically (safe). Stale entries are dropped preferentially
        // when over capacity (evict_predicate_memo_if_over_capacity).
        // Targeted invalidation for known affected nodes is done from
        // infer_flat_partial via invalidate_predicate_memo_for_nodes.
        // Same-epoch multi-site hits on unchanged predicates survive.
        evict_predicate_memo_if_over_capacity();
    }
    if (!preserve_cs)
        cs_.clear();
    cs_.set_delta_record_mode(incremental_delta_record_);
    // Issue #4363: the hard gate discards the selective report and
    // rechecks with a full infer. Begin walks defines in source order,
    // so a later value define (`pet` : String) is still unbound while
    // an earlier lambda is synthesized, and the gate then drops that
    // UnboundVariable because the name is a top-level define. Seed the
    // literal before synthesis so the arith peel sees String.
    if (!(preserve_cs && seeded_pass_engine == this))
        seed_workspace_value_defines(flat, pool);
    // Issue #4107: capture the diagnostic count before synthesis so a
    // production TypeError reported by the lub ground join / arith peel
    // can demote this export (see the authoritative store below).
    const std::size_t diag_count_before_synthesis = diag_.diagnostics().size();
    auto result = synthesize_flat(flat, pool, id, flat.get(id));
    // Issue #4316: a ground non-function call returns Void before the
    // Call arm caches. Remember that result — the solve-failure arm
    // below overwrites `result` with Dynamic, and the root set_type
    // would then clear_dirty a green cache.
    const auto synth_result = result;
    const bool call_ground_refused =
        flat.get(id).tag == NodeTag::Call &&
        flat.node_error(id) == static_cast<std::uint8_t>(ErrorKind::TypeError);
    // Issue #4684: a root IfExpr whose join the production gate refused is
    // likewise left dirty/uncached (the arm above stamped the node error
    // instead of caching Void). Keep the demotion of
    // last_type_export_authoritative_ computed below — only the commit is
    // skipped.
    const bool if_join_refused =
        flat.get(id).tag == NodeTag::IfExpr &&
        flat.node_error(id) == static_cast<std::uint8_t>(ErrorKind::TypeError);
    cs_.set_delta_record_mode(false);
    std::vector<Constraint> unresolved;
    SolveResult solve_status = SolveResult::SOLVED;
    if (incremental_delta_solve_ && preserve_cs)
        solve_status = cs_.solve_delta(&unresolved);
    else {
        if (cs_.metrics_ && incremental_delta_record_) {
            static_cast<struct CompilerMetrics*>(cs_.metrics_)
                ->solve_delta_full_solve_fallback_total.fetch_add(1, std::memory_order_relaxed);
        }
        solve_status = cs_.solve(&unresolved);
        if (incremental_delta_record_)
            cs_.mark_clean();
    }
    last_solve_status_ = solve_status;
    // Issue #4107: under the production face a synthesis-reported
    // TypeError (lub ground join / arith peel) is not an
    // authoritative type export — the existing
    // last_type_export_authoritative_ store carries the demotion.
    // Soft keeps the historical export face unchanged.
    // Issue #4527: the scan is not !preserve_cs-only. For a leafish
    // primary the partial skips the mutated node itself (ancestor
    // dedupe) and infers only the affected parent at ai > 0, i.e.
    // preserve_cs=true — the production ground-join TypeError is
    // reported by THIS call. The engine contract for the flag is
    // sticky-false AND across the preserve_cs multi-node partial, so
    // a TypeError here must demote it; otherwise
    // Evaluator::run_post_mutate_typecheck_no_lock keeps returning
    // success and the hard-gate full recheck cache-hits the join this
    // boundary committed.
    bool synth_type_error = false;
    if (aura::compiler::typed_audit::production_defaults_active() ||
        aura::compiler::typed_audit::production_hard_face_active()) {
        const auto diags_after = diag_.diagnostics();
        for (std::size_t i = diag_count_before_synthesis; i < diags_after.size(); ++i) {
            if (diags_after[i].kind == ErrorKind::TypeError) {
                // Issue #5321: an error outside the mutation scope was already
                // there before this mutation (a re-typed caller body) and must
                // not demote this delta's type-export authority.
                if (diag_scope_nodes_ != nullptr || diag_scope_locs_ != nullptr) {
                    const auto nid = diags_after[i].node_id;
                    const auto line = diags_after[i].location.line;
                    const auto col = diags_after[i].location.column;
                    if (nid != ~0u && diag_scope_nodes_ != nullptr) {
                        if (diag_scope_nodes_->count(nid) == 0)
                            continue;
                    } else if (line != 0 || col != 0) {
                        if (diag_scope_locs_ == nullptr ||
                            diag_scope_locs_->count(TypeChecker::diag_loc_key(line, col)) == 0)
                            continue;
                    }
                }
                synth_type_error = true;
                break;
            }
        }
    }
    if (!preserve_cs) {
        last_type_export_authoritative_ = !synth_type_error;
    } else if (synth_type_error) {
        // Issue #4527: sticky AND — once a preserve_cs partial node
        // reports the production TypeError, the boundary export stays
        // demoted (first false wins; later green nodes cannot re-grant).
        last_type_export_authoritative_ = false;
    }
    if (solve_status != SolveResult::SOLVED) {
        // Issue #3081 / #3360: TIMEOUT / CONFLICT (including Soft +
        // allow_timeout_commit) is never query:type authority.
        // One store on this export path (AC4: zero cost when SOLVED).
        last_type_export_authoritative_ = false;
        if (!aura::compiler::typed_audit::production_defaults_active()) {
            (void)cs_.discard_provisional_occurrence_goals();
            aura::compiler::typed_audit::g_type_export_soft_refuse_observe_total.fetch_add(
                1, std::memory_order_relaxed);
        }
        // Build a human-readable summary of the unresolved
        // constraints for the diagnostic. The summary is
        // intentionally short ("T42 ~ T43 (consistent)") to keep
        // the diagnostic compact; the full constraint list is
        // available via the diagnostic's structured data.
        std::string unresolved_str;
        if (!unresolved.empty()) {
            unresolved_str = " (";
            std::size_t max_show = 3;
            for (std::size_t i = 0; i < unresolved.size() && i < max_show; ++i) {
                if (i > 0)
                    unresolved_str += ", ";
                // Issue #2195: include goal kind symbol (= ~ <:) for Agents.
                const char* op = unresolved[i].kind == Constraint::EQUAL     ? "="
                                 : unresolved[i].kind == Constraint::SUBTYPE ? "<:"
                                                                             : "~";
                unresolved_str += std::string(op) + std::to_string(unresolved[i].lhs.index) + " " +
                                  op + " " + std::to_string(unresolved[i].rhs.index);
            }
            if (unresolved.size() > max_show) {
                unresolved_str += ", +" + std::to_string(unresolved.size() - max_show) + " more";
            }
            unresolved_str += ")";
        }
        // Issue #103: LLM-friendly error recovery. When the
        // constraint solver fails AND we're not in strict mode AND
        // permissive mode is on, don't fail the whole inference —
        // log a Warning (not TypeError) and degrade the result to
        // Dynamic. The caller can still see the warning in the
        // diagnostic collector and decide what to do. In strict
        // mode, or when permissive is explicitly disabled, we keep
        // the old behavior (TypeError, no degradation).
        //
        // Issue #118: also distinguishes CONFLICT (a hard
        // unification failure — the program is unsound) from
        // TIMEOUT (the solver hit the pass limit with
        // under-constrained types). CONFLICT is always a
        // TypeError; TIMEOUT is a Warning in permissive mode.
        bool is_conflict = (solve_status == SolveResult::CONFLICT);
        // Issue #3003: Production treats TIMEOUT like CONFLICT —
        // TypeError, no type write, no dirty clear (I1/I5: no half-solution).
        // Soft / default Full-without-production_defaults keep #2107 observe.
        const bool hard = aura::compiler::typed_audit::production_defaults_active();
        if (hard || strict_ || !permissive_ || is_conflict) {
            const char* kind_str = is_conflict
                                       ? "type constraint solving failed (conflict)"
                                       : "type constraint solving timed out (under-constrained)";
            diag_.report(
                Diagnostic(ErrorKind::TypeError, std::string(kind_str) + unresolved_str, cur_loc_)
                    .with_blame(BlameInfo{BlameParty::Implicit, "", "compile"})
                    .with_suggestion("check for type mismatches in function arguments, return "
                                     "values, or recursive bindings; "
                                     "add explicit type annotations to constrain the inference"));
            // Issue #973: CONFLICT path must also degrade to Dyn (like TIMEOUT)
            // so unresolved TYPE_VARs are not cached and re-inferred forever.
            // Strict mode still reports TypeError; Dyn keeps incremental cache sane.
            result = reg_.dynamic_type();
            if (hard) {
                last_type_export_authoritative_ = false;
                auto& ac = aura::compiler::typed_audit::g_typed_mutation_audit_counters;
                ac.delta_timeout_fail_closed_total.fetch_add(1, std::memory_order_relaxed);
                ac.delta_timeout_reject_total.fetch_add(1, std::memory_order_relaxed);
                // I1/I5: do not write a type then mark dirty-clean.
                return result;
            }
        } else {
            // Non-strict + permissive + TIMEOUT: emit a warning
            // with the constraint list, then fall through to the
            // degraded Dynamic return below. The LLM gets a
            // chance to see the warning while still having the
            // program type-check.
            diag_.report(
                Diagnostic(ErrorKind::Warning,
                           std::string("type constraint solving timed out — under-constrained") +
                               unresolved_str,
                           cur_loc_)
                    .with_blame(BlameInfo{BlameParty::Implicit, "", "compile"})
                    .with_suggestion(
                        "add explicit type annotations to constrain the inference; "
                        "or set strict mode (set-strict) to surface this as a TypeError"));
            result = reg_.dynamic_type();
        }
    }
    if (call_ground_refused || if_join_refused) {
        // Do not republish Void or clear_dirty on the root Call/IfExpr.
        return synth_result;
    }
    auto normalized = cs_.normalize(result);
    // Issue #4527: a production TypeError synthesized by this
    // preserve_cs boundary node must not be committed as a cached
    // Void join. Return without set_type / clear_dirty so the node
    // stays dirty — the hard-gate full walk re-derives (and
    // re-reports) instead of cache-hitting a subtree this boundary
    // just cleaned. Soft/Off: synth_type_error is never set, commit
    // is unchanged.
    if (synth_type_error && preserve_cs)
        return normalized;
    // Update the root's cached type with the final resolved type after solving.
    // Individual sub-nodes' caches are updated during their synthesize_flat calls.
    // Those may store TYPE_VARs that get resolved here; next incremental pass
    // will re-compute stale TYPE_VAR caches and write back the resolved type.
    if (reg_.linear_of(normalized))
        flat.note_linear_type_stamp();
    flat.set_type(id, normalized.index);
    flat.clear_dirty(id);
    return normalized;
}
// Issue #4316: the Call arm must stay short. #3044's linter only scans
// the first 8000 bytes of this function, and Class is the last tag.
bool call_ground_type_error(const FlatAST& flat, NodeId id) noexcept {
    return flat.node_error(id) == static_cast<std::uint8_t>(ErrorKind::TypeError);
}
static bool is_syntactic_value(NodeId id, const FlatAST& flat);
TypeId InferenceEngine::synthesize_flat(FlatAST& flat, StringPool& pool, NodeId id, NodeView v) {
    RecursionDepthGuard depth_guard(ast_recursion_depth_, kMaxAstRecursionDepth);
    if (depth_guard.exceeded) {
        cur_loc_ = {v.line, v.col, aura::diag::source_file_for_flat(&flat)};
        diag_.report(aura::diag::Diagnostic(aura::diag::ErrorKind::TypeError,
                                            "maximum type-checking AST recursion depth exceeded",
                                            cur_loc_));
        return reg_.dynamic_type();
    }
    // Issue #5321: attribute diagnostics reported while typing this node.
    struct CurNodeGuard {
        NodeId& slot;
        NodeId prev;
        ~CurNodeGuard() { slot = prev; }
    } cur_node_guard{cur_node_, id};
    // #5235: a type diagnostic must name the flat's own file. id 0 always
    // resolved to the entry program, so a set-code workspace (or a module)
    // reported its warnings at the outer probe file's line.
    cur_loc_ = {v.line, v.col, aura::diag::source_file_for_flat(&flat)};
    if (auto cached = synthesize_flat_try_cache(flat, id)) // Issue #903
        return *cached;
    using Tag = NodeTag;
    TypeId result = reg_.dynamic_type();
    switch (v.tag) {
        case Tag::LiteralInt:
            result = (v.marker == SyntaxMarker::BoolLiteral) ? reg_.bool_type() : reg_.int_type();
            break;
        case Tag::LiteralFloat:
            result = reg_.lookup_type("Float");
            break;
        case Tag::LiteralString:
            result = reg_.string_type();
            break;
        case Tag::Variable:
            result = synthesize_flat_var(flat, pool, id, v);
            break;
        case Tag::Call:
            result = synthesize_flat_call(flat, pool, v);
            if (call_ground_type_error(flat, id))
                return result;
            break;
        case Tag::IfExpr:
            last_join_gate_error_ = false;
            result = synthesize_flat_if(flat, pool, id, v);
            if (last_join_gate_error_) {
                // Issue #4684: the join refused a Dynamic~ground pair (or
                // any distinct ground pair, #4107). Mirror the Call arm:
                // stamp the node error, keep the node dirty, and do not
                // cache a solved Void for the refused join.
                last_join_gate_error_ = false;
                flat.set_node_error(id, static_cast<std::uint8_t>(ErrorKind::TypeError));
                flat.mark_dirty(id);
                return result;
            }
            break;
        case Tag::Lambda:
            result = synthesize_flat_lambda(flat, pool, v);
            break;
        case Tag::Let:
            result = synthesize_flat_let(flat, pool, id, v, false);
            break;
        case Tag::LetRec:
            result = synthesize_flat_let(flat, pool, id, v, true);
            break;
        case Tag::Begin:
            result = synthesize_flat_begin(flat, pool, v);
            break;
        case Tag::TypeAnnotation:
            result = synthesize_flat_annotation(flat, pool, v);
            break;
        case Tag::Coercion: {
            // Issue #5941: an unknown cast target (tag 5) is a static error,
            // and Float/known targets resolve through the registry rather
            // than silently degrading to Dynamic.
            const auto tag = v.int_value;
            if (tag == 5) {
                diag_.report(Diagnostic(ErrorKind::TypeError, "unknown type name in cast", cur_loc_)
                                 .with_blame(BlameInfo{BlameParty::Annotation, "cast", "compile"})
                                 .with_suggestion("use Int, String, Bool, Float, Any, or a "
                                                  "declared type"));
                flat.set_node_error(id, static_cast<std::uint8_t>(ErrorKind::TypeError));
                result = reg_.dynamic_type();
                break;
            }
            auto target_tid = flat.type_id(id);
            if (target_tid != 0) {
                result = TypeId{target_tid, 1};
            } else {
                // Issue #5933 / #5941: an explicit cast stores the INNER
                // type on the node; lowering uses that to distinguish it
                // from a checker-inserted conversion (which checks). Keep
                // returning the inner type here.
                result = synthesize_flat(flat, pool, v.child(0), flat.get(v.child(0)));
            }
            break;
        }
        case Tag::Linear:
            // (Linear e): wrap type as (Linear T) for ownership tracking
            // Issue #3518: empty Linear is incomplete, not Any (same as
            // empty Pair #3432). Prefer fresh_var so later unify can bind.
            if (!v.children.empty()) {
                auto inner_type = synthesize_flat(flat, pool, v.child(0), flat.get(v.child(0)));
                result = reg_.register_linear(inner_type);
            } else {
                result = cs_.fresh_var();
            }
            break;
        case Tag::Move:
            result = synthesize_flat_move(flat, pool, v);
            break;
        case Tag::Borrow:
            result = synthesize_flat_borrow(flat, pool, v);
            break;
        case Tag::MutBorrow:
            result = synthesize_flat_mut_borrow(flat, pool, v);
            break;
        case Tag::Drop:
            result = synthesize_flat_drop(flat, pool, v);
            break;
        case Tag::DefineType:
            result = synthesize_flat_define_type(flat, pool, v);
            break;
        case Tag::Define: {
            // Issue #5279: pre-bind a lambda define the way letrec does
            // (#5052). Otherwise `(walk (cdr xs))` is UnboundVariable and
            // the call returns Any into the production join.
            auto def_name = pool.resolve(v.sym_id);
            const bool later_rebind =
                !def_name.empty() && has_later_rebind_in_begin(flat, pool, id, def_name);
            const bool explicit_sig =
                v.sym_id != INVALID_SYM && has_preceding_type_signature(flat, id, v.sym_id);
            if (!v.children.empty()) {
                TypeId rec_fwd{};
                const bool rec_fn = !def_name.empty() && flat.get(v.child(0)).tag == Tag::Lambda;
                // Issue #5941: a preceding (: f (-> …)) signature is the
                // expected type of this define. Issue #5944: an earlier
                // definition that is redefined later keeps the final env
                // binding instead of overwriting it with its stale type.
                TypeId declared_sig{};
                if (!def_name.empty() && !later_rebind && explicit_sig) {
                    auto pre = env_.lookup(std::string(def_name));
                    if (pre.valid() && reg_.func_of(cs_.find(pre)) != nullptr)
                        declared_sig = cs_.find(pre);
                }
                if (rec_fn) {
                    rec_fwd = declared_sig.valid()
                                  ? declared_sig
                                  : annotated_lambda_forward_type(cs_, env_, reg_, flat, pool,
                                                                  flat.get(v.child(0)));
                    if (!rec_fwd.valid())
                        rec_fwd = cs_.fresh_var();
                    if (!later_rebind)
                        env_.bind(std::string(def_name), rec_fwd);
                }
                TypeId val_type =
                    declared_sig.valid() && rec_fn
                        ? synthesize_flat_lambda(flat, pool, flat.get(v.child(0)), declared_sig)
                        : synthesize_flat(flat, pool, v.child(0), flat.get(v.child(0)));
                if (rec_fn)
                    // Issue #5937: the forward type and the lambda's own
                    // synthesized type come from the same lambda, so strict
                    // unify is exact. consistent_unify would record a
                    // CONSISTENT(func, func) delta that the var-rooted delta
                    // worklist cannot reach, leaving dirty_count_ > 0 and
                    // latching the production residual face.
                    (void)cs_.unify(rec_fwd, val_type);
                if (def_name.size() > 0 && !later_rebind) {
                    // Issue #5937: value-restricted let-generalization for
                    // a syntactic top-level value (lambda), so ident/twice
                    // can be used at several types.
                    auto norm = cs_.normalize(val_type);
                    if (is_syntactic_value(v.child(0), flat)) {
                        for (auto& fv : reg_.free_vars(norm)) {
                            cs_.mark_let_poly_dirty(fv);
                            norm = reg_.register_forall(fv, norm);
                        }
                    }
                    env_.bind(std::string(def_name), norm);
                }
            }
            result = reg_.void_type();
            break;
        }
        case Tag::Set: {
            // Issue #3407: synthesize_flat Set was the odd arm —
            // returned Void without walking the RHS, so (set! x "hi")
            // under Production+Strict where x : Int never fired the
            // #3202 ground reject, and query:type / next mutate saw
            // green Void on the Set node (I1 «渐进不撒谎» + I4
            // «过期窄化仍能用» on the assignment face, not the
            // uncovered-tag face). check_flat Set already walks RHS
            // + unifies with var type + reports ground mismatch
            // (the intended contract, ~line 7558); mirror it here,
            // minus the expected unification (synthesize has no
            // expected). Unbound set! keeps Void via env_.lookup
            // miss path (existing UnboundVariable diagnostic).
            // Reuse consistent_unify + maybe_report_ground_inconsistency;
            // no new query key, no new constraint kind. Soft / Off:
            // ground mismatch falls through to Warning path
            // unchanged (#3044 covered-tag table still counts Set).
            result = reg_.void_type();
            if (v.children.size() >= 1 && v.child(0) != NULL_NODE) {
                auto val_id = v.child(0);
                auto val_type = synthesize_flat(flat, pool, val_id, flat.get(val_id));
                auto var_name = std::string(pool.resolve(v.sym_id));
                auto var_type = env_.lookup(var_name);
                if (var_type.valid()) {
                    if (!cs_.consistent_unify(val_type, var_type))
                        flat.set_node_error(id, static_cast<std::uint8_t>(ErrorKind::TypeError));
                    maybe_report_ground_inconsistency(val_type, var_type);
                    // Issue #3408: assignment hygiene — clear stale
                    // refinements of the assigned name (I4 «过期窄化
                    // 仍能用» after set!). invalidate predicate memo +
                    // drop occurrence goals whose var field matches
                    // the old binding + mark_touched_on_delta. Reuse
                    // existing counters (predicate_memo_selective_invalidate_total
                    // + occurrence_goal_stale_drop_total). Do NOT
                    // env_.bind over a concrete non-Dyn binding
                    // (would widen Int to String); only rebind when
                    // old binding is Dynamic or TYPE_VAR so later
                    // uses see the assignment.
                    invalidate_predicate_memo_for_var_names({var_name});
                    cs_.drop_occurrence_goals_for_var_type(var_type);
                    cs_.mark_touched_on_delta(var_type, /*occurrence_narrow=*/false);
                }
                // Unbound set!: env_.lookup miss; Set still returns
                // Void. (Existing UnboundVariable diagnostic fires
                // later via Variable lookup, not here.)
            }
            break;
        }
        case Tag::Quote:
            result = synthesize_flat_quote(flat, pool, v); // Issue #3700
            break;
        case Tag::MacroDef:
            result = synthesize_flat_macro_def(flat, pool, v);
            break;
        case Tag::DefineModule:
            result = synthesize_flat_define_module(flat, pool, v);
            break;
        // Issue #976: Export…Class are structure/SV shells, typed Void.
        case Tag::Pair:
            // Issue #3432: empty Pair is incomplete cons, not Any.
            // Residual of #976/#3330: covered tag still cached Dynamic.
            // Prefer fresh_var so later car synth can bind it. Do not
            // send Pair to the #3330 default arm. Soft: same fresh_var.
            if (v.children.empty()) {
                result = cs_.fresh_var();
                break;
            }
            result = synthesize_flat(flat, pool, v.child(0), flat.get(v.child(0)));
            // Issue #4410
            if (v.children.size() >= 2 && v.child(1) != NULL_NODE)
                (void)synthesize_flat(flat, pool, v.child(1), flat.get(v.child(1)));
            break;
        case Tag::Export:
        case Tag::Interface:
        case Tag::Modport:
        case Tag::Property:
        case Tag::Sequence:
        case Tag::Assert:
        case Tag::Covergroup:
        case Tag::Coverpoint:
        case Tag::Constraint:
        case Tag::Class:
            // Declarative forms: no runtime value; Void is the safe type.
            result = reg_.void_type();
            break;
        default: {
            // Issue #3044 / Issue #3330: missing tag must not silently become
            // Dynamic under Production (consistent_unify(Dynamic, T)
            // would succeed — I1 渐进不撒谎). Gate only on default
            // (AC3: covered tags zero extra load).
            const bool hard = note_uncovered_bidirectional_tag(flat, id, v.tag);
            if (hard) {
                // TypeError already stamped by the note. Do not cache a
                // usable TypeId and do not clear_dirty — partial cannot
                // commit green. never Dynamic.
                return reg_.void_type();
            }
            result = reg_.dynamic_type(); // Soft only
            break;
        }
    }
    // Cache result for future incremental calls.
    // Store the type index even if it's a fresh var — after constraint solving
    // in infer_flat, the root's cache will be updated with the normalized type.
    // The cache read path skips TYPE_VAR entries, so stale vars cause a
    // re-compute which then stores the resolved type.
    //
    // Issue #1872: Variable nodes stamp (binding_gen(sym)+1) so
    // try_cache can exact-compare after a global gen bump.
    // +1 keeps 0 as the "no stamp" sentinel on the column
    // (untouched / non-Variable). Stronger than pre-#1872
    // "any non-zero stamp = hit" heuristic.
    if (reg_.linear_of(result))
        flat.note_linear_type_stamp();
    if (v.tag == NodeTag::Variable && v.sym_id != INVALID_SYM) {
        const auto stamp_bg = static_cast<std::uint32_t>(flat.binding_gen(v.sym_id)) + 1u;
        flat.set_type_with_binding_gen(id, result.index, flat.type_cache_generation(), stamp_bg);
    } else {
        flat.set_type(id, result.index);
    }
    flat.clear_dirty(id);
    return result;
}
TypeId InferenceEngine::synthesize_flat_define_type(FlatAST& flat, StringPool& pool, NodeView v) {
    TypeId result = reg_.void_type();
    // (define-type (Name params...) (Ctor fields...) ...)
    // Register the type and bind constructors with proper function types.
    auto type_name = std::string(pool.resolve(v.sym_id));
    // Create type variables for type parameters
    std::vector<TypeId> type_params;
    for (auto pid : v.params) {
        auto pname = std::string(pool.resolve(pid));
        auto tv = cs_.fresh_var();
        type_params.push_back(tv);
    }
    // Create the variant type itself (parametric if needed)
    // For now, use the registry to create a named type entry
    TypeId variant_type;
    // Always look up or create a named type entry so ADT ctors can be
    // registered against it (for match exhaustiveness checking).
    // For parametric types, we still want a named entry for the ADT
    // itself; the parametric instance is built via Forall.
    auto named_tid = reg_.lookup_type(type_name);
    if (!named_tid.valid()) {
        named_tid = reg_.register_type(aura::core::TypeTag::VARIANT, type_name);
    }
    if (type_params.empty()) {
        // Look up or create concrete variant type
        variant_type = named_tid;
    } else if (type_params.size() == 1) {
        // Single-param type: use the type var as return marker
        // Forall instantiation will propagate the concrete type
        variant_type = type_params[0];
    } else {
        // Multi-param: use first param as marker for now
        variant_type = type_params[0];
    }
    // Issue #5938: constructors are non-curried n-ary functions. Parse
    // every constructor first so the ADT instance carries the complete
    // variant table (match exhaustiveness and field extraction read it).
    struct ParsedCtor {
        std::string name;
        std::vector<TypeId> fields;
    };
    std::vector<ParsedCtor> ctors;
    for (auto cid : v.children) {
        if (cid >= flat.size())
            continue;
        auto cv = flat.get(cid);
        if (cv.tag != aura::ast::NodeTag::Quote || cv.children.empty())
            continue;
        auto quoted = cv.child(0);
        if (quoted >= flat.size())
            continue;
        // Extract constructor name and field types from the quoted list
        // Format: (cons 'ctor-name (cons 'ft1 (cons 'ft2 ...)))
        ParsedCtor parsed;
        auto walk = quoted;
        while (walk < flat.size()) {
            auto nv = flat.get(walk);
            if (nv.tag != aura::ast::NodeTag::Pair)
                break;
            auto car_id = nv.child(0);
            auto cdr_id = nv.child(1);
            if (car_id >= flat.size())
                break;
            auto car_v = flat.get(car_id);
            if (car_v.tag == aura::ast::NodeTag::Variable && parsed.name.empty()) {
                parsed.name = std::string(pool.resolve(car_v.sym_id));
            } else if (car_v.tag == aura::ast::NodeTag::Variable) {
                auto ft_name = std::string(pool.resolve(car_v.sym_id));
                bool is_param = false;
                for (std::size_t pi = 0; pi < v.params.size(); ++pi) {
                    if (std::string(pool.resolve(v.params[pi])) == ft_name) {
                        parsed.fields.push_back(type_params[pi]);
                        is_param = true;
                        break;
                    }
                }
                if (!is_param) {
                    auto ftid = reg_.lookup_type(ft_name);
                    parsed.fields.push_back(ftid.valid() ? ftid : reg_.dynamic_type());
                }
            }
            walk = cdr_id;
        }
        if (!parsed.name.empty())
            ctors.push_back(std::move(parsed));
    }
    // Issue #5938: a non-parametric ADT is one structural Variant instance.
    // Parametric ADTs get a fresh instance per constructor call below.
    if (type_params.empty()) {
        aura::core::VariantType vt;
        for (auto& c : ctors)
            vt.variants.push_back({c.name, c.fields});
        if (!vt.variants.empty()) {
            variant_type = reg_.register_named_variant(type_name, std::move(vt));
            std::vector<std::string> names;
            names.reserve(ctors.size());
            for (auto& c : ctors)
                names.push_back(c.name);
            reg_.register_adt_constructors(variant_type, names);
            adt_instances_[type_name] = variant_type;
        }
    }
    // Issue #5938: remember each constructor's definition so a call site
    // can instantiate the parametric instance instead of treating the
    // constructor as a curried chain.
    std::vector<std::string> param_names;
    for (auto pid : v.params)
        param_names.emplace_back(pool.resolve(pid));
    std::vector<std::string> variant_names;
    std::vector<std::vector<TypeId>> variant_fields;
    for (auto& c : ctors) {
        variant_names.push_back(c.name);
        variant_fields.push_back(c.fields);
    }
    for (auto& c : ctors) {
        AdtCtorDef def;
        def.adt_name = type_name;
        def.param_names = param_names;
        def.param_vars = type_params;
        def.field_types = c.fields;
        def.variant_names = variant_names;
        def.variant_fields = variant_fields;
        ctor_defs_[c.name] = std::move(def);
        // First-class constructor value: n-ary function. A parametric ADT
        // cannot be instantiated without arguments, so it keeps the named
        // ADT as its return marker; call sites go through the instance path.
        const TypeId ret = type_params.empty() ? variant_type : named_tid;
        TypeId ctor_type = reg_.register_func(c.fields, ret);
        if (!type_params.empty()) {
            for (auto it = type_params.rbegin(); it != type_params.rend(); ++it)
                ctor_type = reg_.register_forall(*it, ctor_type);
        }
        env_.bind(c.name, ctor_type);
    }
    result = reg_.void_type();
    return result;
}
// Issue #5938: instantiate an ADT constructor at its call site. The
// constructor is n-ary (arity checked here), and a parametric ADT gets a
// concrete Variant instance whose field types are the argument types.
std::optional<TypeId> InferenceEngine::synthesize_flat_adt_ctor_call(FlatAST& flat,
                                                                     StringPool& pool, NodeView v) {
    if (v.children.empty())
        return std::nullopt;
    const auto callee_v = flat.get(v.child(0));
    if (callee_v.tag != NodeTag::Variable || callee_v.sym_id == INVALID_SYM)
        return std::nullopt;
    const auto ctor_it = ctor_defs_.find(pool.resolve(callee_v.sym_id));
    if (ctor_it == ctor_defs_.end())
        return std::nullopt;
    const AdtCtorDef& def = ctor_it->second;
    const std::size_t num_args = v.children.size() > 1 ? v.children.size() - 1 : 0;
    std::vector<TypeId> arg_types;
    arg_types.reserve(num_args);
    for (std::size_t i = 0; i < num_args; ++i) {
        const auto arg_id = v.child(i + 1);
        arg_types.push_back(synthesize_flat(flat, pool, arg_id, flat.get(arg_id)));
    }
    if (num_args != def.field_types.size()) {
        auto msg = std::string("constructor '") + std::string(pool.resolve(callee_v.sym_id)) +
                   "': expected " + std::to_string(def.field_types.size()) + " fields, got " +
                   std::to_string(num_args);
        diag_.report(Diagnostic(ErrorKind::ArityMismatch, std::move(msg), cur_loc_));
        flat.set_node_error(v.id, static_cast<std::uint8_t>(ErrorKind::ArityMismatch));
    }
    // Non-parametric ADTs share the instance registered by define-type.
    if (def.param_vars.empty()) {
        const auto direct = adt_instances_.find(def.adt_name);
        if (direct != adt_instances_.end())
            return direct->second;
        return reg_.dynamic_type();
    }
    // Bind each type parameter from the field it appears in. A parameter
    // that no field mentions has no evidence at this call site.
    std::unordered_map<std::uint32_t, TypeId> subst;
    for (std::size_t i = 0; i < def.field_types.size() && i < arg_types.size(); ++i) {
        for (auto pv : def.param_vars) {
            if (def.field_types[i] == pv && subst.find(pv.index) == subst.end())
                subst[pv.index] = arg_types[i];
        }
    }
    std::vector<TypeId> bound_params;
    bound_params.reserve(def.param_vars.size());
    std::string key = def.adt_name;
    for (auto pv : def.param_vars) {
        auto it = subst.find(pv.index);
        const auto t = it == subst.end() ? reg_.dynamic_type() : it->second;
        bound_params.push_back(t);
        key += "|";
        key += std::to_string(t.index);
        key += ",";
        key += std::to_string(t.generation);
    }
    if (auto hit = adt_instances_.find(key); hit != adt_instances_.end())
        return hit->second;
    auto resolve_field = [&](TypeId ft) -> TypeId {
        for (std::size_t pi = 0; pi < def.param_vars.size(); ++pi)
            if (def.param_vars[pi] == ft)
                return bound_params[pi];
        return ft;
    };
    aura::core::VariantType vt;
    for (std::size_t vi = 0; vi < def.variant_names.size(); ++vi) {
        std::vector<TypeId> fields;
        if (vi < def.variant_fields.size()) {
            fields.reserve(def.variant_fields[vi].size());
            for (auto ft : def.variant_fields[vi])
                fields.push_back(resolve_field(ft));
        }
        vt.variants.push_back({def.variant_names[vi], std::move(fields)});
    }
    auto instance = reg_.register_variant(std::move(vt));
    reg_.register_adt_constructors(instance, def.variant_names);
    adt_instances_[key] = instance;
    return instance;
}
// Issue #5938: a constructor pattern binding reads its field type from the
// enclosing match subject's Variant table, not from the compiler-generated
// tag-list extraction expression (which is Dynamic-typed at runtime).
std::optional<TypeId> InferenceEngine::match_binding_field_type(const FlatAST& flat,
                                                                const StringPool& pool,
                                                                NodeId node_id) const {
    if (active_match_subjects_.empty() || node_id == NULL_NODE || node_id >= flat.size())
        return std::nullopt;
    const auto nv = flat.get(node_id);
    if (nv.tag != NodeTag::Let || nv.children.empty())
        return std::nullopt;
    // Nearest IfExpr ancestor entered through its then-branch is the
    // clause this binding lives in.
    NodeId cond = NULL_NODE;
    NodeId child = node_id;
    for (int depth = 0; depth < ::aura::scale::kBits64; ++depth) {
        const NodeId par = flat.parent_of(child);
        if (par == NULL_NODE || par >= flat.size())
            break;
        const auto pv = flat.get(par);
        if (pv.tag == NodeTag::IfExpr && pv.children.size() >= 2 && pv.child(1) == child) {
            cond = pv.child(0);
            break;
        }
        child = par;
    }
    if (cond == NULL_NODE || cond >= flat.size())
        return std::nullopt;
    // Constructor name: the tag test is (string=? (car tmp) "Ctor").
    std::string ctor;
    std::vector<NodeId> stack{cond};
    while (!stack.empty()) {
        const NodeId cur = stack.back();
        stack.pop_back();
        if (cur == NULL_NODE || cur >= flat.size())
            continue;
        const auto cv = flat.get(cur);
        if (cv.tag == NodeTag::Call && cv.children.size() >= 3) {
            const auto fn = flat.get(cv.child(0));
            if (fn.tag == NodeTag::Variable && fn.sym_id != INVALID_SYM &&
                pool.resolve(fn.sym_id) == "string=?") {
                const auto lit = flat.get(cv.child(2));
                if (lit.tag == NodeTag::LiteralString)
                    ctor = std::string(pool.resolve(lit.sym_id));
            }
        }
        for (auto c : cv.children)
            stack.push_back(c);
    }
    if (ctor.empty())
        return std::nullopt;
    // Extraction shape: (car (cdr ... tmp)); N cdrs => field N-1.
    NodeId val = nv.child(0);
    if (val == NULL_NODE || val >= flat.size())
        return std::nullopt;
    if (flat.get(val).tag == NodeTag::IfExpr && flat.get(val).children.size() >= 3)
        val = flat.get(val).child(2);
    if (val == NULL_NODE || val >= flat.size())
        return std::nullopt;
    const auto car = flat.get(val);
    if (car.tag != NodeTag::Call || car.children.size() < 2)
        return std::nullopt;
    const auto car_fn = flat.get(car.child(0));
    if (car_fn.tag != NodeTag::Variable || car_fn.sym_id == INVALID_SYM ||
        pool.resolve(car_fn.sym_id) != "car")
        return std::nullopt;
    NodeId cur = car.child(1);
    std::size_t cdrs = 0;
    while (cur != NULL_NODE && cur < flat.size()) {
        const auto cv = flat.get(cur);
        if (cv.tag != NodeTag::Call || cv.children.size() < 2)
            break;
        const auto fn = flat.get(cv.child(0));
        if (fn.tag != NodeTag::Variable || fn.sym_id == INVALID_SYM ||
            pool.resolve(fn.sym_id) != "cdr")
            break;
        ++cdrs;
        cur = cv.child(1);
    }
    if (cdrs == 0 || cur == NULL_NODE || cur >= flat.size())
        return std::nullopt;
    const auto tmp = flat.get(cur);
    if (tmp.tag != NodeTag::Variable || tmp.sym_id == INVALID_SYM ||
        pool.resolve(tmp.sym_id) != "__match_tmp")
        return std::nullopt;
    const std::size_t field_index = cdrs - 1;
    TypeId subject = active_match_subjects_.back();
    if (reg_.tag_of(subject) == TypeTag::FUNC) {
        if (auto* f = reg_.func_of(subject))
            subject = f->ret;
    }
    const auto* vt = reg_.variant_of(subject);
    if (vt == nullptr)
        return std::nullopt;
    for (const auto& [name, fields] : vt->variants) {
        if (name == ctor) {
            if (field_index < fields.size())
                return fields[field_index];
            return std::nullopt;
        }
    }
    return std::nullopt;
}
// Issue #5941: canonical type-expression parser / resolver.
namespace {
    struct TypeSpecNode {
        bool compound = false;
        std::string atom;
        std::string head;
        std::vector<TypeSpecNode> args;
    };
    bool parse_type_spec_node(std::string_view spec, std::size_t& pos, TypeSpecNode& out,
                              int depth) {
        if (depth > ::aura::scale::kBits32)
            return false;
        while (pos < spec.size() && spec[pos] == ' ')
            ++pos;
        if (pos >= spec.size())
            return false;
        if (spec[pos] != '(') {
            const std::size_t begin = pos;
            while (pos < spec.size() && spec[pos] != ' ' && spec[pos] != '(' && spec[pos] != ')')
                ++pos;
            if (begin == pos)
                return false;
            out.compound = false;
            out.atom.assign(spec.substr(begin, pos - begin));
            return true;
        }
        ++pos; // '('
        while (pos < spec.size() && spec[pos] == ' ')
            ++pos;
        const std::size_t begin = pos;
        while (pos < spec.size() && spec[pos] != ' ' && spec[pos] != '(' && spec[pos] != ')')
            ++pos;
        if (begin == pos)
            return false;
        out.compound = true;
        out.head.assign(spec.substr(begin, pos - begin));
        while (true) {
            while (pos < spec.size() && spec[pos] == ' ')
                ++pos;
            if (pos >= spec.size())
                return false;
            if (spec[pos] == ')') {
                ++pos;
                return true;
            }
            TypeSpecNode child;
            if (!parse_type_spec_node(spec, pos, child, depth + 1))
                return false;
            out.args.push_back(std::move(child));
        }
    }
} // namespace
TypeId InferenceEngine::instantiate_adt_instance(const AdtCtorDef& def,
                                                 const std::vector<TypeId>& args) {
    std::vector<TypeId> bound;
    bound.reserve(def.param_vars.size());
    std::string key = def.adt_name;
    for (std::size_t i = 0; i < def.param_vars.size(); ++i) {
        auto t = i < args.size() ? args[i] : reg_.dynamic_type();
        bound.push_back(t);
        key += "|";
        key += std::to_string(t.index);
        key += ",";
        key += std::to_string(t.generation);
    }
    if (auto hit = adt_instances_.find(key); hit != adt_instances_.end())
        return hit->second;
    auto resolve_field = [&](TypeId ft) -> TypeId {
        for (std::size_t pi = 0; pi < def.param_vars.size(); ++pi)
            if (def.param_vars[pi] == ft)
                return bound[pi];
        return ft;
    };
    aura::core::VariantType vt;
    for (std::size_t vi = 0; vi < def.variant_names.size(); ++vi) {
        std::vector<TypeId> fields;
        if (vi < def.variant_fields.size()) {
            fields.reserve(def.variant_fields[vi].size());
            for (auto ft : def.variant_fields[vi])
                fields.push_back(resolve_field(ft));
        }
        vt.variants.push_back({def.variant_names[vi], std::move(fields)});
    }
    auto instance = reg_.register_variant(std::move(vt));
    reg_.register_adt_constructors(instance, def.variant_names);
    adt_instances_[key] = instance;
    return instance;
}
std::optional<TypeId> InferenceEngine::resolve_type_spec(std::string_view spec, bool report,
                                                         aura::diag::SourceLocation loc) {
    TypeSpecNode root;
    std::size_t pos = 0;
    auto report_unknown = [&](std::string_view name) -> std::optional<TypeId> {
        if (!report)
            return std::nullopt;
        std::vector<std::string> candidates;
        reg_.for_each_entry_index([&](std::uint32_t ti) {
            auto nm = reg_.name_of(TypeId{ti, reg_.generation()});
            if (!nm.empty())
                candidates.emplace_back(nm);
        });
        for (const auto& [ctor, def] : ctor_defs_)
            candidates.push_back(def.adt_name);
        auto suggestion = closest_match(name, candidates);
        auto d = Diagnostic(ErrorKind::TypeError, "unknown type name: " + std::string(name), loc);
        if (!suggestion.empty())
            d = d.with_suggestion("did you mean '" + suggestion + "'?");
        d = d.with_blame(BlameInfo{BlameParty::Annotation, "", "compile"});
        diag_.report(std::move(d));
        return std::nullopt;
    };
    if (!parse_type_spec_node(spec, pos, root, 0))
        return report_unknown(spec);
    std::function<std::optional<TypeId>(const TypeSpecNode&)> resolve =
        [&](const TypeSpecNode& n) -> std::optional<TypeId> {
        if (!n.compound) {
            if (n.atom == "Any")
                return reg_.dynamic_type();
            auto tid = reg_.lookup_type(n.atom);
            if (tid.valid())
                return tid;
            for (const auto& [ctor, def] : ctor_defs_) {
                if (def.adt_name == n.atom)
                    return instantiate_adt_instance(def, {});
            }
            return report_unknown(n.atom);
        }
        std::vector<TypeId> args;
        args.reserve(n.args.size());
        for (const auto& a : n.args) {
            auto t = resolve(a);
            if (!t)
                return std::nullopt;
            args.push_back(*t);
        }
        if (n.head == "->") {
            if (args.empty())
                return report_unknown("->");
            auto ret = args.back();
            args.pop_back();
            return reg_.register_func(std::move(args), ret);
        }
        if (n.head == "List") {
            if (args.size() != 1)
                return report_unknown("List");
            return reg_.register_func({args[0]}, reg_.dynamic_type());
        }
        if (n.head == "Vector") {
            if (args.size() != 1)
                return report_unknown("Vector");
            auto t = container_instance_type(TypeTag::VECTOR, "Vector<",
                                             std::string(reg_.format_type(args[0])) + ">");
            vector_elems_[container_type_key(t)] = args[0];
            return t;
        }
        if (n.head == "Pair") {
            if (args.size() != 2)
                return report_unknown("Pair");
            return reg_.register_func({args[0]}, args[1]);
        }
        if (n.head == "Hash") {
            if (args.size() != 2)
                return report_unknown("Hash");
            auto t = container_instance_type(TypeTag::HASH, "Hash<",
                                             std::string(reg_.format_type(args[0])) + "," +
                                                 std::string(reg_.format_type(args[1])) + ">");
            hash_kv_[container_type_key(t)] = HashKv{args[0], args[1]};
            return t;
        }
        for (const auto& [ctor, def] : ctor_defs_) {
            if (def.adt_name == n.head)
                return instantiate_adt_instance(def, args);
        }
        return report_unknown(n.head);
    };
    return resolve(root);
}
TypeId InferenceEngine::annotation_type(FlatAST& flat, StringPool& pool, NodeId id, bool report) {
    if (id == NULL_NODE || id >= flat.size())
        return {};
    const auto v = flat.get(id);
    if (v.tag != NodeTag::TypeAnnotation)
        return {};
    const auto spec = pool.resolve(v.sym_id);
    if (spec.empty() || is_type_hole(spec))
        return {};
    auto tid = resolve_type_spec(spec, report, cur_loc_);
    return tid ? *tid : TypeId{};
}
TypeId InferenceEngine::annotation_type_of(FlatAST& flat, StringPool& pool, NodeId node_id) {
    return annotation_type(flat, pool, node_id, true);
}
// Issue #5939: nominal Vector/Hash instances carry their element (and
// key/value) types in the engine side table, keyed by TypeId.index.
TypeId InferenceEngine::container_instance_type(TypeTag tag, std::string_view prefix,
                                                std::string_view suffix) {
    std::string name(prefix);
    name += suffix;
    return reg_.register_type(tag, std::move(name));
}
// Issue #5939: re-infer list/vector/hash element types so `car`,
// `list-ref`, `vector-ref` and `hash-ref` do not degrade to Any, and
// `hash-set!` / `vector-set!` reject a value that contradicts the
// container's element type.
std::optional<TypeId>
InferenceEngine::synthesize_flat_container_call(FlatAST& flat, StringPool& pool, NodeView v) {
    if (v.children.empty())
        return std::nullopt;
    const auto callee = flat.get(v.child(0));
    if (callee.tag != NodeTag::Variable || callee.sym_id == INVALID_SYM)
        return std::nullopt;
    const auto name = pool.resolve(callee.sym_id);
    const std::size_t nargs = v.children.size() > 1 ? v.children.size() - 1 : 0;
    auto synth_arg = [&](std::size_t index) -> TypeId {
        const auto arg_id = v.child(index + 1);
        return synthesize_flat(flat, pool, arg_id, flat.get(arg_id));
    };
    auto is_ground = [&](TypeId t) {
        t = cs_.find(t);
        return t.valid() && !reg_.is_var(t) && t != reg_.dynamic_type() && t != reg_.void_type();
    };
    auto report_arg = [&](std::size_t index, TypeId expected, TypeId got) {
        auto msg = "argument " + std::to_string(index) + ": expected " +
                   diagnostic_type_name(reg_, cs_, expected) + ", got " +
                   diagnostic_type_name(reg_, cs_, got);
        const auto arg_id = v.child(index + 1);
        flat.set_node_error(arg_id, static_cast<std::uint8_t>(ErrorKind::TypeError));
        diag_.report(Diagnostic(ErrorKind::TypeError, std::move(msg), cur_loc_)
                         .with_blame(BlameInfo{BlameParty::Caller, "", "compile"}));
    };
    if (name == "list") {
        // Function-encoded pair chain: (elem -> (elem -> ... -> Any)).
        TypeId chain = reg_.dynamic_type();
        std::vector<TypeId> elems;
        elems.reserve(nargs);
        for (std::size_t i = 0; i < nargs; ++i)
            elems.push_back(synth_arg(i));
        for (auto it = elems.rbegin(); it != elems.rend(); ++it)
            chain = reg_.register_func({*it}, chain);
        return chain;
    }
    if (name == "list-ref") {
        if (nargs != 2)
            return std::nullopt;
        auto list_type = cs_.find(synth_arg(0));
        auto index_type = cs_.find(synth_arg(1));
        std::size_t steps = 0;
        auto index_v = flat.get(v.child(2));
        if (index_v.tag == NodeTag::LiteralInt && index_v.int_value >= 0)
            steps = static_cast<std::size_t>(index_v.int_value);
        else
            (void)index_type;
        TypeId cur = list_type;
        for (std::size_t i = 0; i < steps; ++i) {
            auto* f = reg_.func_of(cur);
            if (f == nullptr || f->args.empty())
                return reg_.dynamic_type();
            cur = cs_.find(f->ret);
        }
        if (auto* f = reg_.func_of(cur))
            return f->args.empty() ? reg_.dynamic_type() : f->args[0];
        return cur;
    }
    if (name == "vector") {
        TypeId elem = nargs == 0 ? reg_.dynamic_type() : cs_.find(synth_arg(0));
        for (std::size_t i = 1; i < nargs; ++i) {
            auto t = cs_.find(synth_arg(i));
            if (is_ground(elem) && is_ground(t) && t != elem)
                elem = reg_.dynamic_type();
            else if (!is_ground(elem) && is_ground(t))
                elem = t;
        }
        const auto type = container_instance_type(TypeTag::VECTOR, "Vector<",
                                                  std::string(reg_.format_type(elem)) + ">");
        vector_elems_[container_type_key(type)] = elem;
        return type;
    }
    if (name == "vector-length") {
        if (nargs != 1)
            return std::nullopt;
        const auto vec = cs_.find(synth_arg(0));
        if (is_ground(vec) && reg_.tag_of(vec) != TypeTag::VECTOR)
            report_arg(0, reg_.lookup_type("Vector"), vec);
        return reg_.int_type();
    }
    if (name == "vector-copy") {
        if (nargs < 1 || nargs > 3)
            return std::nullopt;
        const auto vec = cs_.find(synth_arg(0));
        if (is_ground(vec) && reg_.tag_of(vec) != TypeTag::VECTOR)
            report_arg(0, reg_.lookup_type("Vector"), vec);
        for (std::size_t i = 1; i < nargs; ++i) {
            const auto idx_ty = cs_.find(synth_arg(i));
            if (is_ground(idx_ty) && idx_ty != reg_.int_type())
                report_arg(i, reg_.int_type(), idx_ty);
        }
        return vec.valid() && reg_.tag_of(vec) == TypeTag::VECTOR ? vec
                                                                  : reg_.lookup_type("Vector");
    }
    if (name == "vector-ref") {
        if (nargs != 2)
            return std::nullopt;
        auto vec = cs_.find(synth_arg(0));
        auto idx_ty = cs_.find(synth_arg(1));
        if (is_ground(vec) && reg_.tag_of(vec) != TypeTag::VECTOR)
            report_arg(0, reg_.lookup_type("Vector"), vec);
        if (is_ground(idx_ty) && idx_ty != reg_.int_type())
            report_arg(1, reg_.int_type(), idx_ty);
        if (vec.valid()) {
            if (auto it = vector_elems_.find(container_type_key(vec)); it != vector_elems_.end())
                return it->second;
        }
        return reg_.dynamic_type();
    }
    if (name == "vector-set!") {
        if (nargs != 3)
            return std::nullopt;
        auto vec = cs_.find(synth_arg(0));
        auto idx_ty = cs_.find(synth_arg(1));
        auto val = cs_.find(synth_arg(2));
        if (is_ground(vec) && reg_.tag_of(vec) != TypeTag::VECTOR)
            report_arg(0, reg_.lookup_type("Vector"), vec);
        if (is_ground(idx_ty) && idx_ty != reg_.int_type())
            report_arg(1, reg_.int_type(), idx_ty);
        if (!vec.valid())
            return reg_.void_type();
        // Issue #6308: never mutate side-table slots for shared Vector /
        // Vector<Any> instances (which would globally pollute unrelated
        // empty vectors). Only enforce element invariance on typed vectors.
        if (auto it = vector_elems_.find(container_type_key(vec)); it != vector_elems_.end()) {
            auto expected = cs_.find(it->second);
            if (is_ground(expected) && is_ground(val) && expected != val)
                report_arg(2, expected, val);
        }
        return reg_.void_type();
    }
    if (name == "hash") {
        TypeId key = reg_.dynamic_type();
        TypeId val = reg_.dynamic_type();
        for (std::size_t i = 0; i + 1 < nargs; i += 2) {
            auto k = cs_.find(synth_arg(i));
            auto x = cs_.find(synth_arg(i + 1));
            if (i == 0) {
                key = k;
                val = x;
            } else {
                if (is_ground(key) && is_ground(k) && key != k)
                    key = reg_.dynamic_type();
                if (is_ground(val) && is_ground(x) && val != x)
                    val = reg_.dynamic_type();
            }
        }
        if (nargs % 2 != 0)
            (void)synth_arg(nargs - 1);
        std::string suffix =
            std::string(reg_.format_type(key)) + "," + std::string(reg_.format_type(val));
        const auto type = container_instance_type(TypeTag::HASH, "Hash<", suffix + ">");
        hash_kv_[container_type_key(type)] = HashKv{key, val};
        return type;
    }
    if (name == "hash-length" || name == "hash-keys" || name == "hash-values" ||
        name == "hash-copy") {
        if (nargs != 1)
            return std::nullopt;
        const auto h = cs_.find(synth_arg(0));
        if (is_ground(h) && reg_.tag_of(h) != TypeTag::HASH)
            report_arg(0, reg_.lookup_type("Hash"), h);
        if (name == "hash-length")
            return reg_.int_type();
        if (name == "hash-copy")
            return h.valid() && reg_.tag_of(h) == TypeTag::HASH ? h : reg_.lookup_type("Hash");
        return reg_.dynamic_type();
    }
    if (name == "hash-has-key?" || name == "hash-remove!") {
        if (nargs != 2)
            return std::nullopt;
        const auto h = cs_.find(synth_arg(0));
        (void)synth_arg(1);
        if (is_ground(h) && reg_.tag_of(h) != TypeTag::HASH)
            report_arg(0, reg_.lookup_type("Hash"), h);
        return reg_.bool_type();
    }
    if (name == "hash-ref") {
        if (nargs < 2 || nargs > 3)
            return std::nullopt;
        auto h = cs_.find(synth_arg(0));
        (void)synth_arg(1);
        if (is_ground(h) && reg_.tag_of(h) != TypeTag::HASH)
            report_arg(0, reg_.lookup_type("Hash"), h);
        TypeId fallback{};
        if (nargs >= 3)
            fallback = cs_.find(synth_arg(2));
        TypeId val = reg_.dynamic_type();
        if (h.valid()) {
            if (auto it = hash_kv_.find(container_type_key(h)); it != hash_kv_.end())
                val = cs_.find(it->second.val);
        }
        if (nargs >= 3 && fallback.valid()) {
            if (is_ground(val) && is_ground(fallback))
                return (val == fallback) ? val : reg_.dynamic_type();
            return reg_.dynamic_type();
        }
        return val;
    }
    if (name == "hash-set!") {
        if (nargs != 3)
            return std::nullopt;
        auto h = cs_.find(synth_arg(0));
        auto k = cs_.find(synth_arg(1));
        auto x = cs_.find(synth_arg(2));
        if (is_ground(h) && reg_.tag_of(h) != TypeTag::HASH)
            report_arg(0, reg_.lookup_type("Hash"), h);
        if (h.valid()) {
            // Issue #6308: never mutate side-table slots for shared Hash /
            // Hash<Any,Any>; only enforce key/val types on typed hashes.
            if (auto it = hash_kv_.find(container_type_key(h)); it != hash_kv_.end()) {
                auto expected_key = cs_.find(it->second.key);
                auto expected_val = cs_.find(it->second.val);
                if (is_ground(expected_key) && is_ground(k) && expected_key != k)
                    report_arg(1, expected_key, k);
                if (is_ground(expected_val) && is_ground(x) && expected_val != x)
                    report_arg(2, expected_val, x);
            }
        }
        return reg_.void_type();
    }
    return std::nullopt;
}
std::optional<TypeId> InferenceEngine::synthesize_flat_try_cache(FlatAST& flat, NodeId id) {
    // Incremental: if node is clean AND has a resolved cached type, return cached result.
    // Dirty propagation ensures ancestors of mutated nodes are marked dirty,
    // so clean nodes' cached types remain valid.
    // Skip TYPE_VAR cache entries — they are stale pre-solve type variables
    // that were cached before constraint solving resolved them.
    if (!flat.is_dirty(id) && !epoch_invalidated_) {
        auto cached = flat.type_id(id);
        if (cached > 0 && reg_.contains(cached)) {
            auto tid = TypeId{cached, 1};
            // Issue #72: also reject cached types that CONTAIN
            // TYPE_VARs (not just types whose top-level tag is
            // TYPE_VAR). Pre-solve cached types often have free
            // vars in polymorphic contexts, and those vars are
            // stale (the union-find has been cleared). free_vars()
            // returning empty means the type is fully resolved.
            //
            // Issue #412: augment the free_vars check with a
            // generation-counter check. The cache stores the
            // type_cache_generation_ at the time of caching;
            // compare against the current gen. If the gen has
            // advanced (a mark_dirty_upward happened since this
            // entry was populated), the entry is stale even if
            // the free_vars check passes (which it currently
            // does for the polymorphic case). If the gen
            // matches AND free_vars is non-empty, the entry
            // was a polymorphic type that was valid when
            // cached; the gen check rescues it from the
            // over-aggressive free_vars rejection — bumped as
            // stats_.gen_saved (vs. stats_.stale_cache).
            const auto cur_gen = flat.type_cache_generation();
            const auto cached_gen = flat.type_cache_gen(id);
            const bool gen_matches = (cur_gen == cached_gen);
            const bool free_vars_empty = reg_.free_vars(tid).empty();
            if (gen_matches && free_vars_empty) {
                ++stats_.cache_hits;
                return tid;
            }
            // Issue #390: schema cache check. Pre-#390
            // the type checker only consulted
            // type_id_ + type_cache_gen_ for cache
            // hits. Post-#390 the schema_cache_ column
            // is consulted first — if set, the type
            // checker can use it as a cache hit signal
            // (avoids the re-inference for macro-
            // introduced nodes whose schema was pre-
            // computed by clone_macro_body). This is a
            // fast O(1) check that short-circuits
            // before the more expensive gen check.
            const auto cached_schema = flat.schema_cache(id);
            if (cached_schema != 0) {
                ++stats_.schema_cache_lookups;
                if (cached_schema == tid.index) {
                    ++stats_.schema_cache_hits;
                    ++stats_.cache_hits;
                    return tid;
                }
            }
            if (gen_matches && !free_vars_empty) {
                // Gen is unchanged, so the unresolved TYPE_VARs
                // are still valid for this query (no
                // structural mutation invalidated them). Count
                // as a cache hit rescued by the gen check —
                // pre-#412 this would have been a stale_cache.
                ++stats_.gen_saved;
                ++stats_.cache_hits;
                return tid;
            }
            // Issue #412 follow-up #1 / #1872: per-binding gen
            // check. The global gen may have advanced (some
            // binding mutated, bumping the global gen) but
            // THIS cache entry's binding may not have
            // changed. Issue #1872 strengthens the check:
            // Variable nodes stamp (binding_gen(sym)+1) so
            // 0 remains the "no stamp" sentinel; on hit we
            // exact-compare against current (binding_gen+1).
            // Pre-#1872 any non-zero stamp was treated as a
            // hit (too optimistic — no compare).
            const auto cached_binding_gen = flat.type_cache_binding_gen(id);
            if (cached_binding_gen != 0) {
                const auto nv = flat.get(id);
                if (nv.tag == NodeTag::Variable && nv.sym_id != INVALID_SYM) {
                    // +1 encoding matches synthesize_flat stamp.
                    const auto cur_stamp =
                        static_cast<std::uint32_t>(flat.binding_gen(nv.sym_id)) + 1u;
                    if (cur_stamp == cached_binding_gen) {
                        ++stats_.per_binding_gen_hits;
                        ++stats_.cache_hits;
                        return tid;
                    }
                }
                // Non-Variable stamped entries or binding
                // mismatch → fall through to stale_cache.
            }
            // Gen mismatched (or free_vars non-empty without
            // gen match) — treat as stale, recompute.
            ++stats_.stale_cache;
        }
        ++stats_.cache_misses;
        // Clean but not cached / stale cache: fall through to recompute
    }
    TypeId result;
    return std::nullopt;
}
TypeId InferenceEngine::synthesize_flat_macro_def(FlatAST& flat, StringPool& pool, NodeView v) {
    TypeId result = reg_.void_type();
    env_.push_scope();
    std::vector<TypeId> param_types;
    for (auto pid : v.params) {
        auto pname = std::string(pool.resolve(pid));
        auto pv = cs_.fresh_var();
        env_.bind(pname, pv);
        param_types.push_back(pv);
    }
    TypeId body_type = reg_.void_type();
    if (!v.children.empty()) {
        auto body_id = v.child(0);
        body_type = synthesize_flat(flat, pool, body_id, flat.get(body_id));
    }
    env_.pop_scope();
    result = reg_.register_func(std::move(param_types), body_type);
    return result;
}
TypeId InferenceEngine::synthesize_flat_define_module(FlatAST& flat, StringPool& pool, NodeView v) {
    TypeId result = reg_.void_type();
    // (define-module (Name :T ...) body...)
    // Scan body for Define/Export, build a ModuleType with export signatures.
    auto mod_name = pool.resolve(v.sym_id);
    std::vector<std::pair<std::string, TypeId>> members;
    std::unordered_set<std::string> exports;
    std::vector<std::string> type_param_names;
    std::vector<TypeId> type_param_vars;
    // Push scope for type param bindings
    env_.push_scope();
    for (auto sym : v.params) {
        auto pname = std::string(pool.resolve(sym));
        auto tv = cs_.fresh_var();
        type_param_names.push_back(pname);
        type_param_vars.push_back(tv);
        // Bind the type param name as a type-level variable in env,
        // so body function signatures can reference it.
        env_.bind(pname, tv);
    }
    for (auto cid : v.children) {
        auto cv = flat.get(cid);
        if (cv.tag == NodeTag::Define && cv.sym_id != INVALID_SYM) {
            auto fn_name = std::string(pool.resolve(cv.sym_id));
            TypeId fn_type = reg_.dynamic_type();
            if (cv.children.size() > 0) {
                auto val_id = cv.child(0);
                fn_type = synthesize_flat(flat, pool, val_id, flat.get(val_id));
                // Normalize only the return type to resolve constrained type vars
                // (e.g., + returns Int). Leave param types as-is so type param
                // substitution can still match their type var IDs.
                if (auto* ft = reg_.func_of(fn_type)) {
                    auto new_ret = cs_.normalize(ft->ret);
                    // Issue #2578: preserve dotted-rest flag
                    fn_type = reg_.register_func(ft->args, new_ret, ft->variadic);
                }
            }
            members.push_back({fn_name, fn_type});
        } else if (cv.tag == NodeTag::Export) {
            for (auto eid : cv.children) {
                auto ev = flat.get(eid);
                if (ev.tag == NodeTag::Variable && ev.sym_id != INVALID_SYM)
                    exports.insert(std::string(pool.resolve(ev.sym_id)));
            }
        }
    }
    env_.pop_scope();
    // Only include exported members in ModuleType
    std::vector<std::pair<std::string, TypeId>> export_members;
    for (auto& [name, ty] : members) {
        if (exports.empty() || exports.count(name))
            export_members.push_back({name, ty});
    }
    ModuleType mt{std::move(export_members)};
    mt.type_params = std::move(type_param_names);
    mt.type_param_vars = std::move(type_param_vars);
    auto mt_id = reg_.register_module(std::move(mt));
    env_.bind(std::string(mod_name), mt_id);
    result = mt_id;
    return result;
}
TypeId InferenceEngine::synthesize_flat_var(FlatAST& flat, StringPool& pool, NodeId id,
                                            NodeView v) {
    auto name = pool.resolve(v.sym_id);
    if (name.empty()) {
        diag_.report(Diagnostic(ErrorKind::UnboundVariable, "(empty name)", cur_loc_));
        // Issue #118: tag the node so AuraQuery's `(has-error? N)`
        // can find it. The empty-name case is a parse error
        // somewhere upstream; without this tag the error is
        // invisible to the structured AST queries.
        flat.set_node_error(id, static_cast<std::uint8_t>(ErrorKind::UnboundVariable));
        return reg_.dynamic_type();
    }
    // Issue #4544: :foo is a self-evaluating keyword literal, same split as
    // eval_flat (#3401) and lowering (#4321). It is never a name ref, so it
    // must not reach env_.lookup and report UnboundVariable.
    if (name[0] == ':')
        return reg_.dynamic_type();
    std::string var_name(name);
    // Module member access: name:member → look up module type, extract member type
    auto colon = var_name.find(':');
    if (colon != std::string::npos && colon > 0) {
        auto mod_name = var_name.substr(0, colon);
        auto member_name = var_name.substr(colon + 1);
        auto mod_ty = env_.lookup(mod_name);
        if (mod_ty.valid() && reg_.module_of(mod_ty)) {
            auto* mt = reg_.module_of(mod_ty);
            for (auto& [mname, mtype] : mt->members) {
                if (mname == member_name)
                    return mtype;
            }
            // Member not found in module type — return Dyn and report warning
            // Issue #79: BlameParty::Caller (the wrong member name came from
            // the call site) + closest-match suggestion so AI agents can
            // auto-fix the typo.
            std::vector<std::string> candidates;
            for (auto& [mname, mtype] : mt->members)
                candidates.push_back(mname);
            auto best = closest_match(member_name, candidates);
            std::string sugg = best.empty()
                                   ? std::string("check the member list of module " + mod_name)
                                   : ("did you mean '" + mod_name + ":" + best + "'?");
            diag_.report(Diagnostic(ErrorKind::TypeError,
                                    "no member '" + member_name + "' in module " + mod_name,
                                    cur_loc_)
                             .with_blame(BlameInfo{BlameParty::Caller, "", "compile"})
                             .with_suggestion(std::move(sugg)));
            // Issue #118: tag the node so the diagnostic is
            // discoverable via AuraQuery. The previous comment
            // here noted that tagging was impossible; with the
            // FlatAST& + NodeId signature change, it now is.
            flat.set_node_error(id, static_cast<std::uint8_t>(ErrorKind::UnboundVariable));
            return reg_.dynamic_type();
        }
        // Module not found — fall through to normal variable lookup
    }
    auto ty_raw = env_.lookup(var_name);
    if (!ty_raw.valid()) {
        // Issue #4397: evaluator-registered primitive with no checker
        // signature. Dynamic, and do not report UnboundVariable. A null
        // probe (direct InferenceEngine tests) keeps the diagnostic.
        if (registered_prim_probe_ && registered_prim_probe_(registered_prim_ctx_, var_name))
            return reg_.dynamic_type();
        // Collect candidate names from environment for "did you mean" suggestion
        std::vector<std::string> candidates;
        env_.collect_names(candidates);
        auto best = closest_match(var_name, candidates);
        // 跨模块错误定位：检查是否从 .aura-type 声明了此函数
        std::string mod_info;
        if (declared_modules_) {
            auto mod_it = declared_modules_->find(var_name);
            if (mod_it != declared_modules_->end())
                mod_info = " (from module '" + mod_it->second + "')";
        }
        auto msg = var_name;
        if (!mod_info.empty())
            msg += mod_info;
        // #5235: the runtime face has a hand-written hint for the common
        // R7RS procedures Aura does not provide. Use the same text here so
        // --typecheck and file mode agree (memq previously suggested 'mean').
        std::string suggestion;
        if (var_name == "memq" || var_name == "memv")
            suggestion =
                "did you mean 'member'? (Aura's member compares with equal?; memq/memv are not "
                "provided)";
        else if (var_name == "assq" || var_name == "assv")
            suggestion =
                "did you mean 'assoc'? (Aura's assoc compares with equal?; assq/assv are not "
                "provided)";
        else if (!best.empty())
            suggestion = "did you mean '" + best + "'?";
        auto d = Diagnostic(ErrorKind::UnboundVariable, msg, cur_loc_)
                     .with_suggestion(std::move(suggestion));
        diag_.report(std::move(d));
        // Issue #118: tag the node so AuraQuery `(has-error? N)`
        // finds the unbound variable. This is the most
        // user-visible error path in the type checker and
        // previously had no node tag.
        flat.set_node_error(id, static_cast<std::uint8_t>(ErrorKind::UnboundVariable));
        return reg_.dynamic_type();
    }
    // M4 ownership: checked explicitly in Move/Borrow/Drop handlers
    // Fully instantiate forall types (peel all ∀ layers) with fresh variables
    auto instantiate_all = [&](this const auto& self, TypeId tid) -> TypeId {
        auto* ft = reg_.forall_of(tid);
        if (!ft)
            return tid;
        auto inst = reg_.instantiate(tid, [this]() { return cs_.fresh_var(); });
        return self(inst);
    };
    if (reg_.forall_of(ty_raw)) {
        return instantiate_all(ty_raw);
    }
    return ty_raw;
}
// Issue #5052 / #4316: true when the callee names a letrec binding whose
// value (child 0) is still being synthesized above this call — the recursive
// forward-reference shape. Issue #5279: `(define (walk xs) …)` is a Define
// whose child 0 is that lambda, so the same child-0 test covers it. Every
// other variable callee (lambda parameter, let-bound type var) keeps the
// gradual Dynamic return of #4316 AC2.
static bool call_is_letrec_forward_ref(const FlatAST& flat, const StringPool& pool, NodeId call_id,
                                       NodeId callee_id) {
    const auto callee_v = flat.get(callee_id);
    if (callee_v.tag != NodeTag::Variable || callee_v.sym_id == INVALID_SYM)
        return false;
    const auto cname = pool.resolve(callee_v.sym_id);
    NodeId cur = call_id;
    while (cur != NULL_NODE && cur < flat.size()) {
        const NodeId par = flat.parent_of(cur);
        if (par == NULL_NODE || par >= flat.size())
            break;
        const auto pv = flat.get(par);
        if (pv.sym_id != INVALID_SYM &&
            (pv.tag == NodeTag::LetRec || pv.tag == NodeTag::Let || pv.tag == NodeTag::Define) &&
            pool.resolve(pv.sym_id) == cname) {
            // Nearest same-named binder decides. A Let is not a forward
            // reference. LetRec and Define are, when this node is the
            // value still being synthesized (child 0).
            if (pv.tag == NodeTag::Let)
                return false;
            return !pv.children.empty() && pv.child(0) == cur;
        }
        cur = par;
    }
    return false;
}
TypeId InferenceEngine::synthesize_flat_call(FlatAST& flat, StringPool& pool, NodeView v) {
    // v.child(0) = function, v.child(1..n) = args
    // Issue #3518: empty Call is incomplete, not Any (same as empty Pair).
    if (v.children.empty())
        return cs_.fresh_var();
    // Issue #4397: try / while before callee synthesis. Otherwise `try`,
    // `catch`, and `while` are UnboundVariable, and the catch binder is too.
    {
        auto callee_id = v.child(0);
        if (callee_id != NULL_NODE && callee_id < flat.size()) {
            auto callee = flat.get(callee_id);
            if (callee.tag == NodeTag::Variable && callee.sym_id != INVALID_SYM) {
                auto cname = pool.resolve(callee.sym_id);
                if (cname == "try")
                    return synthesize_flat_try_form(flat, pool, v);
                if (cname == "while")
                    return synthesize_flat_while_form(flat, pool, v);
                // Issue #5090: require/import are load forms, same as eval.
                // Typing the callee reports "unbound variable: require" and
                // rejects every later mutate of that workspace.
                if (cname == "require" || cname == "import")
                    return synthesize_flat_require_form(flat, pool, v);
            }
        }
    }
    // Issue #5938: ADT constructor call — n-ary arity + parametric instance.
    if (auto ctor_result = synthesize_flat_adt_ctor_call(flat, pool, v))
        return *ctor_result;
    // Issue #5938: car/cdr over the compiler-generated tag-list extraction
    // of an ADT match subject. The representation is a runtime tagged list
    // built from pairs, not a function-shaped Pair, so a non-function
    // argument is a gradual boundary here rather than a call error.
    // Only the compiler-generated (car (cdr ... __match_tmp)) shape gets
    // this door: a user (car 5) must still be a real type error (#4748).
    {
        const auto callee_id = v.child(0);
        const auto callee = flat.get(callee_id);
        if (callee.tag == NodeTag::Variable && callee.sym_id != INVALID_SYM) {
            const auto cname = pool.resolve(callee.sym_id);
            if ((cname == "car" || cname == "cdr") && v.children.size() >= 2) {
                const auto arg_id = v.child(1);
                bool match_tag_extract = false;
                NodeId cur = arg_id;
                for (int depth = 0;
                     depth < ::aura::scale::kBits64 && cur != NULL_NODE && cur < flat.size();
                     ++depth) {
                    const auto cv = flat.get(cur);
                    if (cv.tag == NodeTag::Variable) {
                        match_tag_extract =
                            cv.sym_id != INVALID_SYM && pool.resolve(cv.sym_id) == "__match_tmp";
                        break;
                    }
                    if (cv.tag != NodeTag::Call || cv.children.size() < 2)
                        break;
                    const auto fn = flat.get(cv.child(0));
                    if (fn.tag != NodeTag::Variable || fn.sym_id == INVALID_SYM)
                        break;
                    const auto fn_name = pool.resolve(fn.sym_id);
                    if (fn_name != "car" && fn_name != "cdr")
                        break;
                    cur = cv.child(1);
                }
                if (match_tag_extract) {
                    auto arg_type = cs_.find(synthesize_flat(flat, pool, arg_id, flat.get(arg_id)));
                    if (auto* f = reg_.func_of(arg_type)) {
                        if (cname == "car")
                            return f->args.empty() ? cs_.fresh_var() : f->args[0];
                        return f->ret;
                    }
                    return cs_.fresh_var_named(cname == "car" ? "list-elem" : "list-tail");
                }
            }
        }
    }
    // Issue #5939: list/vector/hash constructors and their element refs.
    if (auto container_result = synthesize_flat_container_call(flat, pool, v))
        return *container_result;
    auto func_id = v.child(0);
    // #5362: the call's own position, in case the callee has none either.
    const auto call_loc = cur_loc_;
    TypeId func_type = synthesize_flat(flat, pool, func_id, flat.get(func_id));
    // #5362: the arity diagnostic is the call site's, and cur_loc_ is a
    // scratch slot: every nested synthesis overwrites it, and an Int literal
    // carries no line, so `(two 1)` reported the mismatch at {0, 0} — which
    // the LSP drops (line 0 is "no position") and --typecheck prints without
    // `file:line:col`. The callee's name is what the runtime face points at
    // ("2:11: arity mismatch: two expects 2 arguments, got 1").
    const auto arity_loc = cur_loc_.valid() ? cur_loc_ : call_loc;
    // Special inference for arithmetic primitives: constrain return via arg types.
    // This gives us (Int, Int) -> Int inference inside lambdas where args are type vars,
    // and (Float, x) -> Float promotion without losing specificity to Dyn.
    // Issue #903 arith peel
    if (auto arith_result = synthesize_flat_call_arith(flat, pool, v, func_id)) {
        // Mark args as checked (synthesize_flat already processed them)
        return *arith_result;
    }
    // Instantiate Forall types before extracting function signature.
    // This is needed for Let-Polymorphism: (let ((f (lambda (x) ...))) (f 42))
    // where f's type is generalized to ∀t. (t -> ret)
    // Issue #977: depth-limit recursive ∀ unwrapping (circular Forall
    // would otherwise stack-overflow). Cap is well above realistic
    // polymorphic nesting.
    auto instantiate_all_direct = [&](this const auto& self, TypeId tid, int depth) -> TypeId {
        if (depth <= 0)
            return reg_.dynamic_type();
        auto* ft = reg_.forall_of(tid);
        if (!ft)
            return tid;
        auto inst = reg_.instantiate(tid, [this]() { return cs_.fresh_var(); });
        if (inst.index == tid.index)
            return reg_.dynamic_type(); // circular self-instantiation
        return self(inst, depth - 1);
    };
    func_type = instantiate_all_direct(func_type, ::aura::scale::kBits32);
    // COPY func type before processing args — synthesize_flat may call
    // register_func which can reallocate entries_, invalidating func_of* pointers.
    std::optional<FuncType> f_ty_copy;
    if (auto* ft = reg_.func_of(func_type))
        f_ty_copy = *ft;
    if (f_ty_copy) {
        auto& ft = *f_ty_copy;
        auto saved_loc = cur_loc_;
        const std::size_t num_args = v.children.size() > 1 ? v.children.size() - 1 : 0;
        const std::size_t n_expected = std::min(ft.args.size(), num_args);
        for (std::size_t i = 0; i < n_expected; i++) {
            auto arg_id = v.child(i + 1);
            auto arg_v = flat.get(arg_id);
            TypeId arg_type;
            // Issue #384 (first slice): if this argument is itself a
            // lambda, hand the expected argument type from the
            // function signature directly to synthesize_flat_lambda
            // so its params / return are constrained by the caller.
            // For non-lambda args we keep the synthesize-only path
            // (the existing arg/expected unification below still runs
            // and produces the same end result — this is additive).
            if (arg_v.tag == NodeTag::Lambda) {
                arg_type = synthesize_flat_lambda(flat, pool, arg_v, ft.args[i]);
            } else {
                arg_type = synthesize_flat(flat, pool, arg_id, arg_v);
            }
            // Issue #79: in strict mode, treat two ground types as a mismatch
            // unless they are equal (consistent_unify's gradual-core fallback
            // silently says Int ~ String is OK, which violates strict mode).
            // In non-strict mode, keep the original gradual behavior.
            // Issue #4914: a ground, non-linear argument passed to a
            // parameter typed Any (e.g. `list`, `cons`, `display`) is an
            // upcast and always safe. The #3622 production face exists to
            // stop a Dynamic VALUE from flowing into a static slot; applying
            // it to this direction rejected `(list 1 2)` under `aura soft`
            // (and recorded a CONSISTENT delta that the solver then failed).
            bool arg_exp_unify = false;
            {
                const auto p_top = cs_.find(ft.args[i]);
                const auto a_top = cs_.find(arg_type);
                if (p_top == reg_.dynamic_type() && !reg_.is_var(a_top) &&
                    reg_.linear_of(a_top) == nullptr)
                    arg_exp_unify = true;
                else if (a_top == reg_.dynamic_type() && !reg_.is_var(p_top) &&
                         p_top != reg_.dynamic_type() && reg_.linear_of(p_top) == nullptr)
                    // Issue #5056 follow-up: a Dynamic VALUE passed to a
                    // statically-typed parameter is a gradual boundary, not a
                    // type error. Accept it and let the deferred CoercionNode
                    // below add the runtime check — the hard face still
                    // fail-closes on annotations and call returns (#3622 /
                    // #4009); only the argument position is a checked
                    // boundary. Linear targets stay rejected (#117): the
                    // ownership invariant may not cross Any.
                    arg_exp_unify = true;
                else
                    arg_exp_unify = cs_.consistent_unify(arg_type, ft.args[i]);
            }
            if (strict_ && arg_exp_unify) {
                // Issue #79: in strict mode, second-guess the "ground types
                // are consistent" fallback in consistent_unify (line ~408).
                // That fallback returns true for any two ground types, which
                // is too permissive under strict mode.
                //
                // We only re-verify for the GROUND-TYPE case. For FUNC and
                // VAR types, consistent_unify already does the right thing
                // (contravariant/covariant args, return covariance, or
                // Union-Find var merge) — those are NOT the "ground types
                // are consistent" fallback and should be respected.
                auto a_norm = cs_.find(arg_type);
                auto p_norm = cs_.find(ft.args[i]);
                bool dynamic_ok = (a_norm == reg_.dynamic_type() || p_norm == reg_.dynamic_type());
                bool a_is_ground = !reg_.is_var(a_norm) && reg_.func_of(a_norm) == nullptr;
                bool p_is_ground = !reg_.is_var(p_norm) && reg_.func_of(p_norm) == nullptr;
                if (!dynamic_ok && a_is_ground && p_is_ground) {
                    // Ground-type fallback fired. In strict mode, only equal
                    // ground types are compatible. Compare structurally
                    // (TypeRegistry::type_equals is private, so we walk the
                    // type tree directly here for the small set of cases
                    // that can show up: INT, FLOAT, STRING, BOOL, MODULE,
                    // and a few named variants).
                    auto a_tag = reg_.tag_of(a_norm);
                    auto p_tag = reg_.tag_of(p_norm);
                    // Issue #5318: Int<->Float is the one intentional
                    // numeric coercion (consistent_unify above returns
                    // true for it under Issue #3202/#3622). The strict
                    // second-guess must keep that carve-out: a call site
                    // that feeds a fixnum into a Float parameter (or the
                    // reverse) was clean before the mutation and must not
                    // become a TypeError after it — the post-mutate gate
                    // reserved that rejection for ground pairs that are
                    // not numerically compatible.
                    const bool numeric_coercion =
                        (a_tag == TypeTag::INT && p_tag == TypeTag::FLOAT) ||
                        (a_tag == TypeTag::FLOAT && p_tag == TypeTag::INT);
                    const auto an = reg_.name_of(a_norm);
                    const auto pn = reg_.name_of(p_norm);
                    const bool container_base =
                        a_tag == p_tag && (a_tag == TypeTag::VECTOR || a_tag == TypeTag::HASH) &&
                        (((an == "Vector" || an == "Hash") &&
                          (pn.starts_with("Vector<") || pn.starts_with("Hash<"))) ||
                         ((pn == "Vector" || pn == "Hash") &&
                          (an.starts_with("Vector<") || an.starts_with("Hash<"))));
                    if (!numeric_coercion && !container_base && (a_tag != p_tag || an != pn)) {
                        arg_exp_unify = false;
                    }
                }
            }
            // Issue #5674: a lambda argument's synthesized return type can
            // stay unresolved when its body calls the enclosing recursive
            // function, so the function-vs-function unify failed on return
            // covariance even though the arity matched. Report nothing: a
            // call site only constrains the parameter side, and the lambda
            // body checks its own returns. Keep the unifier untouched here
            // (folding the params into the expected vars changed the static
            // slot column and with it the JIT's specialization decisions).
            bool lambda_arity_matches = false;
            if (!arg_exp_unify) {
                const auto arg_node = flat.get(arg_id);
                const auto* actual_fn = reg_.func_of(cs_.find(arg_type));
                const auto* expected_fn = reg_.func_of(cs_.find(ft.args[i]));
                lambda_arity_matches = arg_node.tag == NodeTag::Lambda && actual_fn != nullptr &&
                                       expected_fn != nullptr &&
                                       actual_fn->args.size() == expected_fn->args.size();
            }
            // Issue #5363: a Void argument carries no value information, so
            // "expected X, got Void" states nothing the caller can act on —
            // it is the fingerprint of an upstream expression that produced
            // no value (a statement position, or a callee whose return the
            // synthesis could not pin). The issue's minimal repro (code that
            // runs and prints) reported "argument 0: expected s, got Void"
            // from a nested string-replace for exactly this shape. Stay
            // gradual; a genuine ground-vs-ground mismatch (e.g. String
            // passed to +) is unaffected.
            const bool arg_is_void = cs_.find(arg_type) == reg_.void_type();
            if (!arg_exp_unify && !arg_is_void && !lambda_arity_matches) {
                // Issue #79: tag the offending argument node with the error
                // kind so AuraQuery `(has-error? N)` can find it directly.
                flat.set_node_error(arg_id, static_cast<std::uint8_t>(ErrorKind::TypeError));
                if (is_coercible(arg_type, ft.args[i])) {
                    auto msg = std::string("argument ") + std::to_string(i) + ": coercion from " +
                               diagnostic_type_name(reg_, cs_, arg_type) + " to " +
                               diagnostic_type_name(reg_, cs_, ft.args[i]);
                    // Issue #79: in non-strict mode this is a Note (gradual);
                    // in strict mode, is_coercible() only allows Float→Int,
                    // which is a real numeric narrowing and gets a CoercionNode.
                    diag_.report(Diagnostic(ErrorKind::Note, std::move(msg), saved_loc)
                                     .with_suggestion("consider adding a type annotation (: arg"
                                                      " " +
                                                      diagnostic_type_name(reg_, cs_, ft.args[i]) +
                                                      ") to make this static"));
                    // ── Gradual Typing: deferred CoercionNode (Issue #116) ──
                    // Record the intent in the CoercionMap; the actual
                    // add_coercion + set_loc + set_child happens later in
                    // `apply_coercion_map` (called by the caller of
                    // infer_flat). The type checker no longer mutates the
                    // FlatAST's structural links.
                    auto type_tag = type_tag_for_coercion(ft.args[i], &reg_);
                    add_deferred_coercion(flat, v.id, static_cast<std::uint32_t>(i + 1), arg_id,
                                          type_tag, ft.args[i].index, v.line, v.col,
                                          cs_.active_mutation_id(), last_predicate_cond_id_,
                                          last_if_narrowing_);
                } else {
                    // Issue #5943: the explicit AURA_GRADUAL_PERMISSIVENESS
                    // face selects the severity: permissive silent,
                    // balanced warning, strict/unset type error.
                    GradualPermissiveness dmode = effective_gradual_permissiveness();
                    if (const char* env = std::getenv("AURA_GRADUAL_PERMISSIVENESS");
                        env != nullptr && *env)
                        dmode = parse_gradual_permissiveness(env);
                    if (dmode != GradualPermissiveness::Permissive) {
                        auto msg = std::string("argument ") + std::to_string(i) + ": expected " +
                                   diagnostic_type_name(reg_, cs_, ft.args[i]) + ", got " +
                                   diagnostic_type_name(reg_, cs_, arg_type);
                        const auto kind = dmode == GradualPermissiveness::Balanced
                                              ? ErrorKind::Warning
                                              : ErrorKind::TypeError;
                        diag_.report(
                            Diagnostic(kind, std::move(msg), saved_loc)
                                .with_blame(BlameInfo{BlameParty::Caller, "", "compile"})
                                .with_suggestion("set AURA_GRADUAL_PERMISSIVENESS=permissive to "
                                                 "silence"));
                    }
                }
            } else {
                // Issue #2992: unify succeeded (incl. ground fallback).
                maybe_report_ground_inconsistency(arg_type, ft.args[i]);
                if (arg_type == reg_.dynamic_type() && ft.args[i] != reg_.dynamic_type()) {
                    // Dynamic → Static: deferred CoercionNode (Issue #116)
                    auto type_tag = type_tag_for_coercion(ft.args[i], &reg_);
                    add_deferred_coercion(flat, v.id, static_cast<std::uint32_t>(i + 1), arg_id,
                                          type_tag, ft.args[i].index, v.line, v.col,
                                          cs_.active_mutation_id(), last_predicate_cond_id_,
                                          last_if_narrowing_);
                }
            }
        }
        // Skip arity check for known variadic primitives (and/or/+ / …)
        bool named_variadic = false;
        auto callee_v = flat.get(func_id);
        if (callee_v.sym_id != INVALID_SYM && callee_v.tag == NodeTag::Variable) {
            auto cname = pool.resolve(callee_v.sym_id);
            named_variadic =
                (cname == "and" || cname == "or" || cname == "list" || cname == "vector" ||
                 cname == "hash" || cname == "+" || cname == "-" || cname == "*" || cname == "/" ||
                 cname == "=" || cname == "<" || cname == ">" || cname == "<=" || cname == ">=" ||
                 // Issue #63 Phase 3: strategy primitives take optional
                 // :key value keyword args, so are variadic.
                 cname == "mw:define-strategy" || cname == "evolve-strategy");
        }
        // Issue #4398: dotted-rest has no upper bound. Synthesize args past
        // the prefix so a free name there is still UnboundVariable. Do not
        // unify them with the rest binding — that type is the list, not one
        // element (user `(lambda (a . rest) ...)`).
        // Issue #4581: named-variadic primitives (list/vector/hash/…) are
        // registered with a fixed one-arg signature, so n_expected clamps at
        // the prefix and arguments past it were never visited — a free name
        // in argument 2+ passed the post-mutate gate while the same name in
        // argument 1 was rejected. Walk those arguments too (same synthesis,
        // no unification — a named variadic has no rest binding to unify
        // against): every argument is at least checked for free names, in
        // the selective post-mutate recheck and full infer alike.
        if (ft.variadic || named_variadic) {
            for (std::size_t i = n_expected; i < num_args; ++i) {
                auto arg_id = v.child(i + 1);
                (void)synthesize_flat(flat, pool, arg_id, flat.get(arg_id));
            }
        }
        // Issue #2578 / Aether H6: dotted-rest FuncType (ft.variadic) —
        // min arity is args.size()-1 (rest may be empty); no upper bound.
        // Fixed arity: exact match. Named variadics (and/or/+): skip check.
        if (!ft.args.empty() && !named_variadic) {
            if (ft.variadic) {
                const std::size_t fixed = ft.args.size() > 0 ? ft.args.size() - 1 : 0;
                // Issue #4545: hash-ref (default) and tcp-recv (maxlen) take
                // exactly one optional argument at runtime. tcp-listen's
                // host is the same shape. They ride the dotted-rest shape
                // for the lower bound; cap the upper bound at the registered
                // size so an extra argument still rejects. The shape test
                // keeps a user define of the same name with a different
                // signature unaffected.
                std::size_t optional_max = 0;
                if (callee_v.sym_id != INVALID_SYM && callee_v.tag == NodeTag::Variable) {
                    auto cname = pool.resolve(callee_v.sym_id);
                    if ((cname == "hash-ref" && ft.args.size() == 3) ||
                        (cname == "tcp-recv" && ft.args.size() == 2) ||
                        (cname == "tcp-listen" && ft.args.size() == 2))
                        optional_max = ft.args.size();
                    // Issue #5056: (mutate :rebind name code [summary]
                    // [validate type-name]) — two optional trailing args.
                    else if (cname == "mutate:rebind" && ft.args.size() == 3)
                        optional_max = 4;
                }
                if (num_args < fixed) {
                    auto msg = std::string("call '") + std::string(pool.resolve(callee_v.sym_id)) +
                               "': expected at least " + std::to_string(fixed) +
                               " arguments, got " + std::to_string(num_args);
                    diag_.report(Diagnostic(ErrorKind::ArityMismatch, std::move(msg), arity_loc));
                    flat.set_node_error(v.id, static_cast<std::uint8_t>(ErrorKind::ArityMismatch));
                } else if (optional_max != 0 && num_args > optional_max) {
                    auto msg = std::string("call '") + std::string(pool.resolve(callee_v.sym_id)) +
                               "': expected " + std::to_string(fixed) + " to " +
                               std::to_string(optional_max) + " arguments, got " +
                               std::to_string(num_args);
                    diag_.report(Diagnostic(ErrorKind::ArityMismatch, std::move(msg), arity_loc));
                    flat.set_node_error(v.id, static_cast<std::uint8_t>(ErrorKind::ArityMismatch));
                }
            } else if (num_args != ft.args.size()) {
                auto msg = std::string("call '") + std::string(pool.resolve(callee_v.sym_id)) +
                           "': expected " + std::to_string(ft.args.size()) + " arguments, got " +
                           std::to_string(num_args);
                diag_.report(Diagnostic(ErrorKind::ArityMismatch, std::move(msg), arity_loc));
                // Issue #79: tag the call node so AuraQuery can find it.
                flat.set_node_error(v.id, static_cast<std::uint8_t>(ErrorKind::ArityMismatch));
            }
        }
        // Issue #5279: the primitive table binds car/cdr to a forall whose
        // instantiated return is a fresh var (the earlier Dyn registration
        // is overwritten). That var joins a ground as Dynamic, and the
        // outer if then reports Bool/Int ~ Any. A named list-elem var keeps
        // the nested join gradual. A ground return (a user car of Int) stays.
        if (callee_v.tag == NodeTag::Variable && callee_v.sym_id != INVALID_SYM) {
            const auto callee_name = pool.resolve(callee_v.sym_id);
            const auto ret_now = cs_.find(ft.ret);
            if ((callee_name == "car" || callee_name == "cdr") &&
                (ret_now == reg_.dynamic_type() || reg_.is_var(ret_now)))
                return cs_.fresh_var_named("list-elem");
        }
        return ft.ret;
    }
    // Module type: functor call (Stack Int) → return the ModuleType
    // With type annotations on lambda params, the member types reference the formal
    // type param vars directly. Substitution replaces them with concrete arg types.
    if (auto* mt = reg_.module_of(func_type)) {
        if (!mt->type_params.empty() && !mt->type_param_vars.empty()) {
            // Infer actual type for each argument
            std::unordered_map<std::uint32_t, TypeId> subst;
            for (std::size_t i = 0; i < mt->type_params.size() && (i + 1) < v.children.size();
                 ++i) {
                auto arg_id = v.child(i + 1);
                auto arg_v = flat.get(arg_id);
                TypeId arg_type;
                if (arg_v.tag == NodeTag::Variable) {
                    auto type_name = pool.resolve(arg_v.sym_id);
                    auto known = reg_.lookup_type(std::string(type_name));
                    if (known.valid())
                        arg_type = known;
                    else
                        arg_type = synthesize_flat(flat, pool, arg_id, arg_v);
                } else {
                    arg_type = synthesize_flat(flat, pool, arg_id, arg_v);
                }
                subst[mt->type_param_vars[i].index] = arg_type;
            }
            // Substitute type vars in member types using TypeRegistry::substitute.
            // `mt` stays valid across reg_.substitute() / register_module() because
            // TypeEntryArena chunks don't reallocate on push_back.
            std::vector<std::pair<std::string, TypeId>> new_members;
            new_members.reserve(mt->members.size());
            for (auto& [mname, mtype] : mt->members)
                new_members.push_back({mname, reg_.substitute(mtype, subst)});
            ModuleType result_mt{std::move(new_members)};
            return reg_.register_module(std::move(result_mt));
        }
        return func_type;
    }
    // Unknown function type: check args dynamically
    for (std::size_t i = 1; i < v.children.size(); i++)
        synthesize_flat(flat, pool, v.child(i), flat.get(v.child(i)));
    // Issue #4316: a concrete non-function callee is not a gradual
    // success under the production hard face. Type variables and
    // Dynamic stay on the return below (var ~ Dynamic binds Any).
    // Empty Call already returned fresh_var() above.
    func_type = cs_.find(func_type);
    if (!reg_.func_of(func_type) && !reg_.module_of(func_type)) {
        const bool ground = func_type.valid() && !reg_.is_var(func_type) &&
                            func_type != reg_.dynamic_type() &&
                            reg_.linear_of(func_type) == nullptr;
        const bool hard = aura::compiler::typed_audit::production_hard_face_active();
        if (ground && hard) {
            diag_.report(Diagnostic(ErrorKind::TypeError,
                                    "cannot apply non-function " +
                                        diagnostic_type_name(reg_, cs_, func_type),
                                    cur_loc_)
                             .with_blame(BlameInfo{BlameParty::Caller, "", "compile"}));
            flat.set_node_error(v.id, static_cast<std::uint8_t>(ErrorKind::TypeError));
            return reg_.void_type();
        }
        // Issue #5052: a *letrec forward reference* is an inference variable,
        // not a gradual Any. Named let desugars to
        // `(letrec ((name (lambda …))) (name …))`, so a recursive call inside
        // its own definition sees the binding as a fresh var until the
        // definition's own type is unified in. Returning Any there made every
        // recursive call's result Any, and the production join gate then
        // rejected the resulting `Int ~ Any` pair as a HARD type error — so no
        // recursive definition could be installed at runtime
        // (mutate :rebind fail-closed, "solve_delta not SOLVED") while the same
        // source loaded from a file passed. A fresh var keeps the join
        // gradual (the gate's is_var branch) and lets the later unification
        // pin the real type.
        //
        // Every other variable callee — a lambda parameter, a `let`-bound
        // type var — stays gradual and keeps the Dynamic return below
        // (#4316 AC2; type_checker.ixx: "var ~ Dynamic still binds Any").
        if (reg_.is_var(func_type) && call_is_letrec_forward_ref(flat, pool, v.id, func_id))
            return cs_.fresh_var();
    }
    // Issue #5300: a host helper is seeded Dynamic so the name is not
    // unbound (#4587). That Dynamic is an unknown return, not the #4684
    // Any ground. Publishing it made `(if p 1 (g x))` fail the production
    // join while the same g, loaded in the file, returns a parameter or
    // its negation. A fresh var keeps the join gradual. An explicit Any
    // annotation or a parameter that shadows the name is an inner binding
    // and still returns Dynamic (#4316 AC2). The full recheck binds the
    // seed in the outermost scope, so the fallback predicate alone misses
    // it; seeded_host_dyn_ is that binding.
    if ((func_type == reg_.dynamic_type() ||
         (!reg_.is_var(func_type) && reg_.tag_of(func_type) == aura::core::TypeTag::DYNAMIC)) &&
        func_id != NULL_NODE && func_id < flat.size()) {
        const auto callee = flat.get(func_id);
        if (callee.tag == NodeTag::Variable && callee.sym_id != INVALID_SYM) {
            const auto name = std::string(pool.resolve(callee.sym_id));
            if (!env_.bound_in_inner_scope(name) &&
                (env_.is_host_fallback_name(name) || seeded_host_dyn_.contains(name)))
                return cs_.fresh_var();
        }
    }
    return reg_.dynamic_type();
}
TypeId InferenceEngine::synthesize_flat_require_form(FlatAST& flat, StringPool& pool, NodeView v) {
    // Issue #5090: do not synthesize the require/import callee, string
    // paths, or the all: keyword. Those are not variable references.
    // Export names the load introduces are seeded by the post-mutate
    // checker (host-visible set); a real free name stays unbound.
    for (std::size_t i = 1; i < v.children.size(); ++i) {
        const auto arg_id = v.child(i);
        if (arg_id == NULL_NODE || arg_id >= flat.size())
            continue;
        const auto arg = flat.get(arg_id);
        if (arg.tag == NodeTag::LiteralString)
            continue;
        if (arg.tag == NodeTag::Variable && arg.sym_id != INVALID_SYM) {
            const auto n = pool.resolve(arg.sym_id);
            if (n == "all:" || (!n.empty() && n.back() == ':'))
                continue;
        }
        synthesize_flat(flat, pool, arg_id, arg);
    }
    return reg_.dynamic_type();
}
TypeId InferenceEngine::synthesize_flat_try_form(FlatAST& flat, StringPool& pool, NodeView v) {
    // Issue #4397: (try body (catch (var) handler) ...) and (catch var handler).
    // catch is not a primitive. Bind the catch variable as Dynamic and join
    // the body with each handler. Do not synthesize the catch callee — that
    // reports UnboundVariable for `catch` and for the binder.
    TypeId result = reg_.dynamic_type();
    bool have = false;
    auto take = [&](TypeId ty) {
        result = have ? lub(result, ty) : ty;
        have = true;
    };
    if (v.children.size() >= 2) {
        auto body = v.child(1);
        if (body != NULL_NODE && body < flat.size())
            take(synthesize_flat(flat, pool, body, flat.get(body)));
    }
    for (std::size_t ci = 2; ci < v.children.size(); ++ci) {
        auto catch_id = v.child(ci);
        if (catch_id == NULL_NODE || catch_id >= flat.size())
            continue;
        auto cv = flat.get(catch_id);
        bool catch_form = false;
        std::string var_name;
        NodeId handler_id = NULL_NODE;
        if (cv.tag == NodeTag::Call && cv.children.size() >= 2) {
            auto fn_id = cv.child(0);
            if (fn_id != NULL_NODE && fn_id < flat.size()) {
                auto fn = flat.get(fn_id);
                if (fn.tag == NodeTag::Variable && fn.sym_id != INVALID_SYM &&
                    pool.resolve(fn.sym_id) == "catch") {
                    // Issue #4594: (catch EXPR) — synthesize EXPR only.
                    // Do not type the catch callee (UnboundVariable).
                    if (cv.children.size() == 2) {
                        auto expr_id = cv.child(1);
                        if (expr_id != NULL_NODE && expr_id < flat.size())
                            take(synthesize_flat(flat, pool, expr_id, flat.get(expr_id)));
                        continue;
                    }
                    auto var_id = cv.child(1);
                    if (var_id != NULL_NODE && var_id < flat.size()) {
                        auto var_form = flat.get(var_id);
                        if (var_form.tag == NodeTag::Call && !var_form.children.empty()) {
                            auto vn = var_form.child(0);
                            if (vn != NULL_NODE && vn < flat.size()) {
                                auto var_node = flat.get(vn);
                                if (var_node.tag == NodeTag::Variable &&
                                    var_node.sym_id != INVALID_SYM)
                                    var_name = std::string(pool.resolve(var_node.sym_id));
                            }
                        } else if (var_form.tag == NodeTag::Variable &&
                                   var_form.sym_id != INVALID_SYM) {
                            var_name = std::string(pool.resolve(var_form.sym_id));
                        }
                    }
                    handler_id = cv.child(2);
                    catch_form = true;
                }
            }
        }
        if (catch_form) {
            if (handler_id == NULL_NODE || handler_id >= flat.size())
                continue;
            env_.push_scope();
            ownership_env_.push_scope();
            if (!var_name.empty())
                env_.bind(var_name, reg_.dynamic_type());
            auto handler_ty = synthesize_flat(flat, pool, handler_id, flat.get(handler_id));
            ownership_env_.pop_scope();
            env_.pop_scope();
            take(handler_ty);
            continue;
        }
        take(synthesize_flat(flat, pool, catch_id, cv));
    }
    return have ? result : reg_.dynamic_type();
}
TypeId InferenceEngine::synthesize_flat_while_form(FlatAST& flat, StringPool& pool, NodeView v) {
    // Issue #4397: statement (while cond body) and thunk
    // (while (lambda () pred) (lambda () body)). Both return void.
    // Lambdas open their own scope; the statement body stays in this env.
    for (std::size_t i = 1; i < v.children.size(); ++i) {
        auto id = v.child(i);
        if (id == NULL_NODE || id >= flat.size())
            continue;
        (void)synthesize_flat(flat, pool, id, flat.get(id));
    }
    return reg_.void_type();
}
std::optional<TypeId> InferenceEngine::synthesize_flat_call_arith(FlatAST& flat, StringPool& pool,
                                                                  NodeView v, NodeId func_id) {
    auto callee_of_func = flat.get(func_id);
    if (callee_of_func.tag != NodeTag::Variable || callee_of_func.sym_id == INVALID_SYM)
        return std::nullopt;
    auto fname = pool.resolve(callee_of_func.sym_id);
    // Issue #4762: a string LITERAL operand of a numeric primitive can never
    // succeed — the runtime raises "expected Int, got String" (#4735) — so it
    // is a type error in every face, not only the production hard face. Only
    // the literal node is inspected (no synthesis), so nothing is reported
    // twice. A Dynamic / unknown operand keeps the gradual escape. A
    // comparison whose binding is still the primitive then takes the #5303
    // peel below; a shadowed name falls through to the generic call.
    const bool is_arith = is_arith_prim_name(fname);
    // The production hard face already rejects every ground non-numeric
    // arith operand below (#4107, "incompatible ground types"); keep that
    // report there and add the literal check for the soft face and for the
    // comparisons, which have no hard arm.
    const bool hard_face_a = aura::compiler::mutate_type_gate::is_hard() ||
                             aura::compiler::typed_audit::production_hard_face_active() ||
                             aura::compiler::typed_audit::production_defaults_active();
    if ((is_arith && !hard_face_a) || is_numeric_cmp_prim_name(fname)) {
        for (std::size_t i = 1; i < v.children.size(); ++i) {
            const auto aid = v.child(i);
            if (aid == NULL_NODE || aid >= flat.size())
                continue;
            if (flat.get(aid).tag != NodeTag::LiteralString)
                continue;
            diag_.report(Diagnostic(ErrorKind::TypeError,
                                    "argument " + std::to_string(i - 1) + " of " +
                                        std::string(fname) +
                                        ": expected a number, got String literal",
                                    cur_loc_)
                             .with_blame(BlameInfo{BlameParty::Implicit, "", "compile"})
                             .with_suggestion("use a numeric literal (or string->number)"));
            return is_arith ? reg_.void_type() : reg_.bool_type();
        }
    }
    // Issue #5303: `=` `<` `>` `<=` `>=` are numeric-only at runtime, but the
    // primitive table types them as {Dynamic, Dynamic} -> Bool. The generic
    // call unifies a type-variable operand with that Dynamic parameter, which
    // binds the variable to Any. A branch that returns the same parameter then
    // joins Int with Any and the production rebind gate fail-closes. Peel only
    // that primitive: synthesize every operand (the runtime form is variadic,
    // so a free name past the registered pair is still visited) and return
    // Bool, without unifying a variable operand with Dynamic.
    //
    // Do not bind the variable to Int or Float either. A ground binding emits
    // a checked CastOp at the operand, and two such rebinds in one process arm
    // the production density streak (#3699, threshold 2) so the next rebind is
    // rejected even though its join is fine. An unbound variable joined with
    // the integer branch takes the #5300 remembered-scalar path instead.
    // A shadowed or user `=` whose binding is not this {Dynamic…}->Bool
    // primitive keeps the generic path. A non-numeric ground operand is not a
    // new rejection (a string literal already returned above).
    if (!is_arith && is_numeric_cmp_prim_name(fname)) {
        const auto bound = env_.lookup(std::string(fname));
        std::vector<TypeId> prim_args;
        TypeId prim_ret{};
        if (bound.valid()) {
            // Copy before synthesis. register_func can reallocate and
            // invalidate a func_of pointer.
            if (const auto* prim = reg_.func_of(cs_.find(bound))) {
                prim_args = prim->args;
                prim_ret = prim->ret;
            }
        }
        bool dyn_bool = !prim_args.empty() && cs_.find(prim_ret) == reg_.bool_type();
        for (auto arg : prim_args) {
            if (cs_.find(arg) != reg_.dynamic_type())
                dyn_bool = false;
        }
        if (dyn_bool) {
            for (std::size_t i = 1; i < v.children.size(); ++i) {
                const auto aid = v.child(i);
                if (aid == NULL_NODE || aid >= flat.size())
                    continue;
                (void)synthesize_flat(flat, pool, aid, flat.get(aid));
            }
            return reg_.bool_type();
        }
    }
    if (!is_arith)
        return std::nullopt;
    // Issue #4581: arith primitives are named-variadic at runtime but are
    // registered with a fixed 2-arg signature; operands past the second
    // were never synthesized, so a free name in operand 3+ passed the
    // post-mutate gate while the same name in operand 1 was rejected.
    // Walk the tail (same synthesis, no unification — arith has no rest
    // binding), matching the list/vector walk in synthesize_flat_call.
    for (std::size_t i = 3; i < v.children.size(); ++i) {
        auto tail_id = v.child(i);
        if (tail_id == NULL_NODE || tail_id >= flat.size())
            continue;
        (void)synthesize_flat(flat, pool, tail_id, flat.get(tail_id));
    }
    // Variadic arith with 0 or 1 args
    // (+) → Int, (+ x) → type of x (or Int if unknown)
    if (v.children.size() < 3) {
        if (v.children.size() == 2) {
            auto t0 = synthesize_flat(flat, pool, v.child(1), flat.get(v.child(1)));
            t0 = cs_.normalize(t0);
            if (!reg_.is_var(t0)) {
                // Issue #4107: under the production face a single ground
                // non-numeric operand is a hard TypeError — the peel must
                // not pass the operand type through as authoritative (the
                // `(+ "a")` hole). Soft keeps the historical pass-through;
                // a Dynamic operand keeps the gradual escape in both faces.
                auto tag0 = reg_.tag_of(t0);
                // Issue #5363: a Void operand is "no value", not a
                // contradicting ground; it stays gradual like Dynamic.
                const bool gradual0 = tag0 == TypeTag::DYNAMIC || tag0 == TypeTag::VOID;
                if ((aura::compiler::typed_audit::production_hard_face_active() ||
                     aura::compiler::typed_audit::production_defaults_active()) &&
                    tag0 != TypeTag::INT && tag0 != TypeTag::FLOAT && !gradual0) {
                    diag_.report(
                        Diagnostic(ErrorKind::TypeError,
                                   "incompatible ground types: arithmetic operand " +
                                       diagnostic_type_name(reg_, cs_, t0) +
                                       " is not numeric under production typing",
                                   cur_loc_)
                            .with_blame(BlameInfo{BlameParty::Implicit, "", "compile"})
                            .with_suggestion("use a numeric operand or an explicit annotation"));
                    return reg_.void_type();
                }
                return t0;
            }
        }
        return reg_.int_type();
    }
    // Synthesize arg types (pure lookup for variables, no side effects)
    TypeId t0 = synthesize_flat(flat, pool, v.child(1), flat.get(v.child(1)));
    TypeId t1 = synthesize_flat(flat, pool, v.child(2), flat.get(v.child(2)));
    t0 = cs_.normalize(t0);
    t1 = cs_.normalize(t1);
    auto tag0 = reg_.tag_of(t0);
    auto tag1 = reg_.tag_of(t1);
    // Both concrete: return the wider type
    if (tag0 == TypeTag::INT && tag1 == TypeTag::INT)
        return reg_.int_type();
    if (tag0 == TypeTag::FLOAT && tag1 == TypeTag::FLOAT)
        return reg_.lookup_type("Float");
    if ((tag0 == TypeTag::INT && tag1 == TypeTag::FLOAT) ||
        (tag0 == TypeTag::FLOAT && tag1 == TypeTag::INT)) {
        // Coerce Int to Float
        if (tag0 == TypeTag::INT)
            cs_.consistent_unify(t0, reg_.lookup_type("Float"));
        if (tag1 == TypeTag::INT)
            cs_.consistent_unify(t1, reg_.lookup_type("Float"));
        return reg_.lookup_type("Float");
    }
    // Both concrete but not INT/FLOAT: runtime will coerce to numeric
    // e.g., (+ "42" 1) → String coerce to Int at runtime.
    // Issue #4107: under the production face a pair of ground non-numeric
    // operands is a hard TypeError — the peel must not publish an
    // authoritative Int (the `(+ "42" 1)` hole). Soft keeps the
    // runtime-coerce Int; a Dynamic operand keeps the gradual escape in
    // both faces.
    if (!reg_.is_var(t0) && !reg_.is_var(t1)) {
        // Issue #5363: Void on either side is "no value", not a ground that
        // contradicts the numeric face; both stay gradual like Dynamic.
        const bool gradual_pair = tag0 == TypeTag::DYNAMIC || tag1 == TypeTag::DYNAMIC ||
                                  tag0 == TypeTag::VOID || tag1 == TypeTag::VOID;
        if ((aura::compiler::mutate_type_gate::is_hard() ||
             aura::compiler::typed_audit::production_hard_face_active() ||
             aura::compiler::typed_audit::production_defaults_active()) &&
            !gradual_pair) {
            diag_.report(Diagnostic(ErrorKind::TypeError,
                                    "incompatible ground types: arithmetic operands " +
                                        diagnostic_type_name(reg_, cs_, t0) + " and " +
                                        diagnostic_type_name(reg_, cs_, t1) +
                                        " are not numeric under production typing",
                                    cur_loc_)
                             .with_blame(BlameInfo{BlameParty::Implicit, "", "compile"})
                             .with_suggestion("use numeric operands or explicit annotations"));
            return reg_.void_type();
        }
        // Return Int for arithmetic (runtime handles coercion)
        return reg_.int_type();
    }
    // At least one is a type variable: create a fresh result var and constrain.
    // Issue #4363: a value define's ground type (String `pet`) arrives as
    // one concrete operand next to the lambda param's type variable.
    // The hard gate rejects a non-numeric operand. Soft still unifies.
    {
        const bool hard_arith = aura::compiler::mutate_type_gate::is_hard() ||
                                aura::compiler::typed_audit::production_hard_face_active() ||
                                aura::compiler::typed_audit::production_defaults_active();
        auto ground_non_numeric = [&](TypeId t, TypeTag tag) {
            // Issue #5363: Void joined a numeric operand reads as "no value",
            // not as a non-numeric ground.
            return !reg_.is_var(t) && tag != TypeTag::INT && tag != TypeTag::FLOAT &&
                   tag != TypeTag::DYNAMIC && tag != TypeTag::VOID;
        };
        if (hard_arith && (ground_non_numeric(t0, tag0) || ground_non_numeric(t1, tag1))) {
            const bool first = ground_non_numeric(t0, tag0);
            const int which = first ? 0 : 1;
            const TypeId got = first ? t0 : t1;
            diag_.report(Diagnostic(ErrorKind::TypeError,
                                    "argument " + std::to_string(which) + ": expected Int, got " +
                                        diagnostic_type_name(reg_, cs_, got),
                                    cur_loc_)
                             .with_blame(BlameInfo{BlameParty::Implicit, "", "compile"}));
            return reg_.void_type();
        }
    }
    auto result = cs_.fresh_var();
    cs_.consistent_unify(t0, result);
    cs_.consistent_unify(t1, result);
    return result;
}
TypeId InferenceEngine::synthesize_flat_lambda(FlatAST& flat, StringPool& pool, NodeView v,
                                               TypeId expected_type) {
    // body = v.child(0), params = v.params (span of SymId)
    env_.push_scope();
    ownership_env_.push_scope();
    // Issue #384 (first slice): bidirectional check-mode plumbing.
    // If the caller passed a function-shaped expected type with the
    // same arity as this lambda, extract its param / return types
    // (after Union-Find normalization) so we can constrain the lambda's
    // fresh vars directly. Dynamic / missing / wrong-arity expected
    // types silently fall back to the synthesize-only path — the
    // call-site unification in synthesize_flat_call will still run
    // and produce the same end result, just via post-hoc constraint.
    const FuncType* expected_ft = nullptr;
    std::vector<TypeId> expected_args_norm;
    TypeId expected_ret_norm{};
    bool has_expected_ret = false;
    if (expected_type.valid()) {
        // Normalize first so we look through any Union-Find chains
        // established by earlier synthesis in the same call.
        auto norm = cs_.find(expected_type);
        if (auto* ft = reg_.func_of(norm)) {
            if (ft->args.size() == v.params.size()) {
                expected_ft = ft;
                expected_args_norm.reserve(ft->args.size());
                for (auto a : ft->args)
                    expected_args_norm.push_back(cs_.find(a));
                expected_ret_norm = cs_.find(ft->ret);
                has_expected_ret = true;
            }
        }
    }
    std::vector<TypeId> param_types;
    for (std::size_t pi = 0; pi < v.params.size(); ++pi) {
        auto sym = v.params[pi];
        std::string pname(pool.resolve(sym));
        // Check for type annotation on this parameter
        TypeId param_type;
        if (pi < v.param_annotations.size() && v.param_annotations[pi] != NULL_NODE) {
            auto annot_id = v.param_annotations[pi];
            auto annot_v = flat.get(annot_id);
            if (annot_v.tag == NodeTag::TypeAnnotation) {
                // Issue #5941: simple or compound type expression. A hole
                // falls through to fresh_var (inferred from the body).
                param_type = annotation_type(flat, pool, annot_id, true);
                if (!param_type.valid()) {
                    auto type_name = pool.resolve(annot_v.sym_id);
                    if (!type_name.empty() && !is_type_hole(type_name)) {
                        auto env_ty = env_.lookup(std::string(type_name));
                        if (env_ty.valid())
                            param_type = env_ty;
                    }
                }
            }
        }
        // No annotation: prefer the caller's expected arg type if it
        // is concrete (not a fresh var and not Dynamic — those would
        // collapse to Dynamic and lose polymorphism). Otherwise mint
        // a fresh var as before. This is the additive plumbing
        // described in issue #384 § "Strengthen check-mode propagation
        // in Lambda branches".
        if (!param_type.valid() && expected_ft != nullptr) {
            auto exp = expected_args_norm[pi];
            // Skip Dyn (would erase the boundary) and unresolved vars
            // (those get constrained later via body / call unification
            // — using a fresh var here keeps polymorphism alive).
            if (exp != reg_.dynamic_type() && !reg_.is_var(exp))
                param_type = exp;
        }
        if (!param_type.valid())
            param_type = cs_.fresh_var_named(pname);
        param_types.push_back(param_type);
        env_.bind(pname, param_type);
    }
    TypeId body_type = reg_.void_type();
    if (!v.children.empty()) {
        auto body_id = v.child(0);
        body_type = synthesize_flat(flat, pool, body_id, flat.get(body_id));
    }
    // Constrain the body's return against the caller's expected
    // return type. Skip Dyn to preserve gradual boundaries; skip
    // unresolved vars so we don't prematurely commit.
    if (has_expected_ret && expected_ret_norm != reg_.dynamic_type() &&
        !reg_.is_var(expected_ret_norm)) {
        cs_.consistent_unify(body_type, expected_ret_norm);
        // Issue #5941: a declared return type is a contract; report a
        // ground mismatch (e.g. (-> Int String) returning an Int).
        maybe_report_ground_inconsistency(body_type, expected_ret_norm);
    }
    env_.pop_scope();
    // Issue #2578 / Aether H6: Lambda.int_value != 0 marks dotted rest
    // (params a b . rest). Register FuncType.variadic so call-site
    // arity accepts num_args >= fixed (args.size()-1).
    const bool dotted = (v.int_value != 0);
    return reg_.register_func(std::move(param_types), body_type, dotted);
}
// Issue #280: narrow predicate → bitmask mapping. The bit values
// are part of the public IR contract (consumed by
// DeadCoercionEliminationPass / JIT), so they MUST stay stable.
// See the kNarrow* constants in type_checker.ixx for the full
// list.
static std::uint32_t narrowing_bit_for(const std::string& pred_name) {
    if (pred_name == "number?" || pred_name == "integer?")
        return 1u << 0; // kNarrowNumber
    if (pred_name == "string?")
        return 1u << 1; // kNarrowString
    if (pred_name == "boolean?")
        return 1u << 2; // kNarrowBool
    if (pred_name == "null?" || pred_name == "void?")
        return 1u << 3; // kNarrowVoid
    if (pred_name == "pair?")
        return 1u << 4; // kNarrowPair
    if (pred_name == "list?")
        return 1u << 5; // kNarrowList
    if (pred_name == "float?")
        return 1u << 6; // kNarrowFloat
    if (pred_name == "hash?")
        return 1u << 7; // kNarrowHash
    if (pred_name == "symbol?")
        return 1u << 8; // kNarrowSymbol
    if (pred_name == "procedure?")
        return 1u << 9; // kNarrowProc
    if (pred_name == "type?")
        return 1u << 10; // kNarrowCustom
    return 0;            // unknown / unrecognized predicate
}
// Issue #280 follow-up #1: compute the narrowing-evidence bitmask
// for a single predicate cond node. Walks the same not-wrappers
// as the single-predicate case, then maps the predicate name to
// its kNarrow* bit. Returns std::nullopt if the cond doesn't
// resolve to a recognized predicate.
static std::optional<std::uint32_t> compute_narrowing_evidence(const FlatAST& flat,
                                                               const StringPool& pool,
                                                               NodeId cond_id,
                                                               TypeRegistry& /*reg*/) {
    auto cond = flat.get(cond_id);
    if (cond.tag != NodeTag::Call)
        return std::nullopt;
    std::string pred_name;
    auto c = cond;
    for (std::uint32_t depth = 0; depth < 4 && c.tag == NodeTag::Call; ++depth) {
        if (c.children.empty())
            return std::nullopt;
        auto fn_id = c.child(0);
        auto fn = flat.get(fn_id);
        if (fn.tag != NodeTag::Variable)
            return std::nullopt;
        auto n = std::string(pool.resolve(fn.sym_id));
        if (n == "not") {
            if (c.children.size() < 2)
                return std::nullopt;
            c = flat.get(c.child(1));
            continue;
        }
        pred_name = n;
        break;
    }
    if (pred_name.empty())
        return std::nullopt;
    return narrowing_bit_for(pred_name);
}
// Issue #639: detect stale narrowing records at if-context use.
// Invalidates predicate memo and emits blame diagnostic.
static bool handle_stale_narrowing_at_if(aura::ast::FlatAST& flat, aura::ast::NodeId if_id,
                                         std::uint64_t cache_epoch, ConstraintSystem& cs,
                                         aura::diag::DiagnosticCollector& diag,
                                         aura::diag::SourceLocation loc) {
    if (!flat.has_stale_narrowing_for_if(if_id, cache_epoch))
        return false;
    if (cs.metrics_) {
        auto* m = static_cast<struct CompilerMetrics*>(cs.metrics_);
        m->narrow_stale_caught_total.fetch_add(1, std::memory_order_relaxed);
    }
    for (const auto& rec : flat.all_narrowings()) {
        if (rec.if_node != if_id || !rec.stale)
            continue;
        diag.report(aura::diag::Diagnostic(aura::diag::ErrorKind::Warning,
                                           "stale occurrence narrowing at if-node " +
                                               std::to_string(if_id) + " — predicate '" +
                                               rec.predicate_src +
                                               "' invalidated by mutation (epoch " +
                                               std::to_string(rec.capture_epoch) + ")",
                                           loc)
                        .with_blame(aura::diag::BlameInfo{aura::diag::BlameParty::System,
                                                          rec.predicate_src, "narrow"})
                        .with_suggestion("re-run typecheck; narrowing will be re-analyzed"));
        if (cs.metrics_) {
            auto* m = static_cast<struct CompilerMetrics*>(cs.metrics_);
            m->narrow_blame_attached_total.fetch_add(1, std::memory_order_relaxed);
        }
        break;
    }
    return true;
}
// Issue #689: true when cond is (and ...), (or ...), or (not ...).
static bool is_deep_predicate_cond_node(const FlatAST& flat, const StringPool& pool,
                                        NodeId cond_id) {
    if (cond_id == NULL_NODE || cond_id >= flat.size())
        return false;
    auto cond = flat.get(cond_id);
    if (cond.tag != NodeTag::Call || cond.children.empty())
        return false;
    auto fn = flat.get(cond.child(0));
    if (fn.tag != NodeTag::Variable)
        return false;
    const auto name = pool.resolve(fn.sym_id);
    return name == "and" || name == "or" || name == "not";
}
// Issue #689: collect IfExpr nodes whose cond uses deep and/or/not
// predicates anywhere in `root`'s subtree (mutation-affected paths).
static void collect_deep_predicate_if_exprs_in_subtree(
    const FlatAST& flat, const StringPool& pool, NodeId root, std::vector<NodeId>& out,
    std::unordered_set<NodeId>& seen, std::vector<std::uint8_t>* visited = nullptr) {
    if (root == NULL_NODE || root >= flat.size())
        return;
    std::vector<NodeId> stack;
    stack.push_back(root);
    while (!stack.empty()) {
        const auto id = stack.back();
        stack.pop_back();
        if (id == NULL_NODE || id >= flat.size())
            continue;
        // Issue #4682 step 4: a subtree already walked by an earlier root of
        // this pass yields nothing new (seen already holds its hits).
        if (visited) {
            if ((*visited)[id])
                continue;
            (*visited)[id] = 1;
        }
        // Issue #4682 step 5b: column + span reads (no NodeView assembly).
        const auto kids = flat.children(id);
        if (flat.tag(id) == NodeTag::IfExpr && !kids.empty()) {
            const auto cond_id = kids[0];
            if (is_deep_predicate_cond_node(flat, pool, cond_id) && seen.insert(id).second)
                out.push_back(id);
        }
        for (auto c : kids) {
            if (c != NULL_NODE)
                stack.push_back(c);
        }
    }
}
// Issue #518: collect IfExpr nodes in `root`'s subtree that
// carry kOccurrenceDirty or the occurrence-stale column.
static void collect_occurrence_dirty_if_exprs_in_subtree(
    const FlatAST& flat, NodeId root, std::vector<NodeId>& out, std::unordered_set<NodeId>& seen,
    std::vector<std::uint8_t>* visited = nullptr) {
    if (root == NULL_NODE || root >= flat.size())
        return;
    const std::uint8_t kOccurrenceBit =
        static_cast<std::uint8_t>(FlatAST::DirtyReason::kOccurrenceDirty);
    std::vector<NodeId> stack;
    stack.push_back(root);
    while (!stack.empty()) {
        const auto id = stack.back();
        stack.pop_back();
        if (id == NULL_NODE || id >= flat.size())
            continue;
        if (visited) {
            if ((*visited)[id])
                continue;
            (*visited)[id] = 1;
        }
        // Issue #4682 step 5b: column + span reads (no NodeView assembly).
        const auto kids = flat.children(id);
        if (flat.tag(id) == NodeTag::IfExpr &&
            (flat.is_dirty_for(id, kOccurrenceBit) || flat.is_occurrence_stale(id) != 0) &&
            seen.insert(id).second) {
            out.push_back(id);
        }
        if (!kids.empty()) {
            for (std::size_t i = kids.size(); i-- > 0;) {
                const auto c = kids[i];
                if (c != NULL_NODE)
                    stack.push_back(c);
            }
        }
    }
}
// Issue #537 / #518 Phase 2: record refreshed narrowing
// provenance after post-mutation re-narrow. Appends a new
// NarrowingRecord with capture_epoch + source_mutation_id.
static void record_refreshed_narrowing_provenance(FlatAST& flat, StringPool& pool,
                                                  TypeRegistry& reg, NodeId if_id, NodeId cond_id,
                                                  const OccurrenceInfoFlat& occ,
                                                  std::uint32_t narrow_evidence,
                                                  std::uint64_t cache_epoch, void* metrics) {
    if (occ.is_negation)
        return;
    std::string refined_str;
    if (occ.refined_type.index != 0) {
        auto name_opt = reg.name_of(occ.refined_type);
        if (!name_opt.empty())
            refined_str = std::string(name_opt);
    }
    std::string pred_src = occ.predicate_name.empty() ? "(...)" : occ.predicate_name;
    if (pred_src == "(...)" && cond_id < flat.size()) {
        auto cond_node = flat.get(cond_id);
        if (cond_node.tag == NodeTag::Call && !cond_node.children.empty()) {
            auto fn = flat.get(cond_node.child(0));
            if (fn.tag == NodeTag::Variable) {
                pred_src = std::string(pool.resolve(fn.sym_id));
                if (cond_node.children.size() >= 2) {
                    auto arg = flat.get(cond_node.child(1));
                    if (arg.tag == NodeTag::Variable)
                        pred_src += " " + std::string(pool.resolve(arg.sym_id));
                }
            }
            if (pred_src.size() > ::aura::scale::kEighty)
                pred_src.resize(::aura::scale::kEighty);
        }
    }
    NarrowingRecord rec;
    rec.var_name = occ.var_name;
    rec.predicate_src = pred_src;
    rec.refined_type_str = refined_str;
    rec.if_node = if_id;
    // Issue #1873: always stamp cond_node (prefer occ.source_cond_id).
    rec.cond_node = occ.source_cond_id != 0 ? occ.source_cond_id : cond_id;
    rec.is_negation = false;
    rec.narrow_evidence = narrow_evidence;
    rec.capture_epoch = cache_epoch;
    if (!flat.all_mutations().empty())
        rec.source_mutation_id = flat.all_mutations().back().mutation_id;
    // Issue #1873: if mutation log empty, still try child provenance
    // as a degraded mutation stamp (partial chain, not silent zero).
    if (rec.source_mutation_id == 0 && if_id < flat.size()) {
        const auto p = flat.provenance(if_id);
        if (p != 0)
            rec.source_mutation_id = p;
    }
    flat.record_narrowing(std::move(rec));
    // Issue #1873: mirror predicate provenance onto the if node so
    // subsequent CoercionEntry / apply_coercion_map can recover it.
    if (if_id < flat.size() && rec.cond_node != 0 && flat.provenance(if_id) == 0)
        flat.set_provenance(if_id, rec.cond_node);
    if (metrics) {
        auto* m = static_cast<struct CompilerMetrics*>(metrics);
        m->occurrence_stale_refreshes_total.fetch_add(1, std::memory_order_relaxed);
        if (rec.source_mutation_id != 0 && !occ.predicate_name.empty() &&
            (occ.source_cond_id != 0 || cond_id != 0)) {
            m->occurrence_blame_chain_complete_total.fetch_add(1, std::memory_order_relaxed);
            m->provenance_completeness_hits_total.fetch_add(1, std::memory_order_relaxed);
            // Issue #1924: narrowing record with full triple.
            m->blame_propagation_narrow_stamped_total.fetch_add(1, std::memory_order_relaxed);
            m->blame_chain_complete_total.fetch_add(1, std::memory_order_relaxed);
        } else if (metrics && rec.source_mutation_id == 0) {
            // Partial / degraded refresh — still countable as incomplete
            // provenance for the #1873 rate denominator.
            m->blame_provenance_missing_warning_total.fetch_add(1, std::memory_order_relaxed);
            m->blame_propagation_miss_total.fetch_add(1, std::memory_order_relaxed);
        }
        if (!occ.predicate_name.empty() && (occ.source_cond_id != 0 || cond_id != 0)) {
            m->narrowing_provenance_total.fetch_add(1, std::memory_order_relaxed);
        }
        if (narrow_evidence != 0) {
            m->coercion_post_narrow_elim_opportunities_total.fetch_add(1,
                                                                       std::memory_order_relaxed);
            if (rec.source_mutation_id != 0 && (occ.source_cond_id != 0 || cond_id != 0))
                m->coercion_narrow_blame_chain_hits_total.fetch_add(1, std::memory_order_relaxed);
        }
    }
}
// Issue #518 P0 Phase 1: refresh OccurrenceInfoFlat for dirty
// if-contexts and clear per-node occurrence dirty/stale bits.
std::size_t
InferenceEngine::reanalyze_occurrence_contexts(FlatAST& flat, StringPool& pool,
                                               const std::vector<NodeId>& affected_ids) {
    const std::uint8_t kOccurrenceBit =
        static_cast<std::uint8_t>(FlatAST::DirtyReason::kOccurrenceDirty);
    std::size_t refreshed = 0;
    for (auto id : affected_ids) {
        if (id == NULL_NODE || id >= flat.size())
            continue;
        const auto v = flat.get(id);
        if (v.tag != NodeTag::IfExpr)
            continue;
        if (!flat.is_dirty_for(id, kOccurrenceBit) && flat.is_occurrence_stale(id) == 0)
            continue;
        if (v.children.empty())
            continue;
        const auto cond_id = v.child(0);
        if (cond_id == NULL_NODE)
            continue;
        // Force a fresh predicate walk (invalidate memo entry).
        predicate_memo_.erase(cond_id);
        ++stats_.narrowing_reanalyzed;
        ++stats_.narrowing_dirty_recovery;
        bool meet_used = false;
        bool join_used = false;
        auto occ = analyze_predicate_flat(flat, pool, cond_id, reg_, meet_used, join_used);
        stats_.and_or_meet_uses += meet_used ? 1 : 0;
        stats_.and_or_join_uses += join_used ? 1 : 0;
        if (is_deep_predicate_cond_node(flat, pool, cond_id) && cs_.metrics_) {
            static_cast<struct CompilerMetrics*>(cs_.metrics_)
                ->deep_narrow_refreshes_total.fetch_add(1, std::memory_order_relaxed);
        }
        // Issue #1872 / #2104: stamp last_used + captured var_names for
        // selective invalidation (same capture as analyze_predicate path).
        std::vector<std::string> captured;
        if (occ && !occ->var_name.empty())
            captured.push_back(occ->var_name);
        if (cond_id != NULL_NODE && cond_id < flat.size()) {
            std::unordered_set<std::string> seen;
            if (!captured.empty())
                seen.insert(captured.front());
            std::vector<NodeId> stack{cond_id};
            std::vector<std::uint8_t> visited(flat.size(), 0);
            visited[static_cast<std::size_t>(cond_id)] = 1;
            int hops = 0;
            while (!stack.empty() && hops < ::aura::scale::kBits64) {
                ++hops;
                const auto nid = stack.back();
                stack.pop_back();
                auto nv = flat.get(nid);
                if (nv.tag == NodeTag::Variable && nv.sym_id != INVALID_SYM) {
                    auto nm = std::string(pool.resolve(nv.sym_id));
                    if (!nm.empty() && seen.insert(nm).second)
                        captured.push_back(std::move(nm));
                }
                for (auto c : nv.children) {
                    if (c == NULL_NODE || c >= flat.size())
                        continue;
                    if (visited[static_cast<std::size_t>(c)])
                        continue;
                    visited[static_cast<std::size_t>(c)] = 1;
                    stack.push_back(c);
                }
            }
        }
        // Issue #2461: stamp shape hash + refined on reanalyze path.
        TypeId refined{};
        if (occ)
            refined = occ->refined_type;
        const std::uint64_t shape_h = (cond_id != NULL_NODE && cond_id < flat.size())
                                          ? TypeChecker::hash_node_shape(flat, cond_id, /*depth=*/0)
                                          : 0;
        PredicateMemoEntry ent;
        ent.cond_id = cond_id;
        ent.epoch = cache_epoch_;
        ent.result = occ;
        ent.last_used = ++predicate_memo_clock_;
        ent.captured_var_names = std::move(captured);
        ent.cond_shape_hash = shape_h;
        ent.refined = refined;
        predicate_memo_[cond_id] = std::move(ent);
        ++occurrence_cache_key_misses_;
        if (cs_.metrics_) {
            static_cast<struct CompilerMetrics*>(cs_.metrics_)
                ->occurrence_cache_key_miss_total.fetch_add(1, std::memory_order_relaxed);
        }
        if (occ && occ->refined_type.valid() && !occ->var_name.empty()) {
            const auto var_ty = env_.lookup(occ->var_name);
            if (var_ty.valid()) {
                cs_.set_current_epoch(cache_epoch_);
                cs_.note_occurrence_goal(var_ty, occ->refined_type,
                                         static_cast<std::uint32_t>(cond_id),
                                         cs_.active_mutation_id(), cache_epoch_);
            }
        }
        evict_predicate_memo_if_over_capacity();
        flat.clear_dirty_for(id, kOccurrenceBit);
        flat.clear_occurrence_stale(id);
        // Issue #1455: clear historical NarrowingRecord.stale for
        // this if so has_stale_narrowing_for_if trusts the refresh.
        (void)flat.clear_stale_narrowings_for_if(id, cache_epoch_);
        // Issue #537 Phase 2: refresh narrowing provenance log.
        std::uint32_t narrow_ev = 0;
        if (occ)
            narrow_ev = compute_narrowing_evidence(flat, pool, cond_id, reg_).value_or(0);
        if (occ)
            record_refreshed_narrowing_provenance(flat, pool, reg_, id, cond_id, *occ, narrow_ev,
                                                  cache_epoch_, cs_.metrics_);
        ++refreshed;
        if (on_narrowing_refresh_)
            on_narrowing_refresh_();
        if (on_selective_recheck_)
            on_selective_recheck_();
    }
    return refreshed;
}
// Issue #1872: partial LRU eviction when predicate_memo_ exceeds
// PREDICATE_MEMO_MAX_ENTRIES. Pre-#1872 cleared the whole map on
// overflow (hot entries lost under high-mutation thrash). Now we
// drop oldest-by-last_used down to MAX/2 so subsequent inserts
// amortize the O(n) victim scans and recent hits survive.
// Issue #1923: first drop stale-epoch entries before LRU.
void InferenceEngine::evict_predicate_memo_if_over_capacity() {
    if (predicate_memo_.size() <= PREDICATE_MEMO_MAX_ENTRIES)
        return;
    prune_predicate_memo_stale_epochs();
    if (predicate_memo_.size() <= PREDICATE_MEMO_MAX_ENTRIES)
        return;
    const std::size_t target = PREDICATE_MEMO_MAX_ENTRIES / 2;
    std::size_t n = 0;
    util::evict_until(predicate_memo_, target, &n);
    if (n > 0) {
        ++predicate_memo_evictions_;
        ++predicate_memo_partial_evictions_;
        // Issue #1884: correlate thrash with last invariant outcome.
        aura_typed_audit_note_predicate_memo_eviction(static_cast<std::uint64_t>(n));
    }
}
// Issue #1923: erase memo entries whose stored epoch != current cache_epoch_.
void InferenceEngine::prune_predicate_memo_stale_epochs() {
    if (predicate_memo_.empty())
        return;
    std::size_t n = 0;
    for (auto it = predicate_memo_.begin(); it != predicate_memo_.end();) {
        if (it->second.epoch != cache_epoch_) {
            it = predicate_memo_.erase(it);
            ++n;
        } else {
            ++it;
        }
    }
    if (n > 0) {
        ++predicate_memo_partial_evictions_;
        predicate_memo_targeted_invalidations_ += n;
        aura_typed_audit_note_predicate_memo_eviction(static_cast<std::uint64_t>(n));
    }
}
// Issue #1923: targeted invalidation for affected cond / If nodes only.
void InferenceEngine::invalidate_predicate_memo_for_nodes(std::span<const aura::ast::NodeId> nodes,
                                                          const aura::ast::FlatAST* flat) {
    if (nodes.empty() || predicate_memo_.empty())
        return;
    std::size_t n = 0;
    for (auto id : nodes) {
        if (id == aura::ast::NULL_NODE)
            continue;
        // Erase by cond id directly.
        if (predicate_memo_.erase(id) > 0)
            ++n;
        // If this is an If node, also erase its cond child entry.
        if (flat && id < flat->size()) {
            auto v = flat->get(id);
            if (v.tag == aura::ast::NodeTag::IfExpr) {
                auto kids = flat->children(id);
                if (!kids.empty() && predicate_memo_.erase(kids[0]) > 0)
                    ++n;
            }
        }
    }
    if (n > 0) {
        ++predicate_memo_partial_evictions_;
        predicate_memo_targeted_invalidations_ += n;
        aura_typed_audit_note_predicate_memo_eviction(static_cast<std::uint64_t>(n));
    }
}
// Issue #2622: single dirty-key authority — memo invalidate + goal drop.
std::size_t
InferenceEngine::sync_occurrence_after_dirty(std::span<const aura::ast::NodeId> affected,
                                             const aura::ast::FlatAST* flat,
                                             ConstraintSystem* long_lived_cs) noexcept {
    if (affected.empty())
        return 0; // AC4: zero cost when empty
    ++occurrence_sync_after_dirty_total_;
    // Collect cond node ids (direct + If cond children).
    std::vector<std::uint32_t> conds;
    conds.reserve(affected.size() * 2);
    std::unordered_set<std::uint32_t> cond_set;
    auto push_cond = [&](aura::ast::NodeId id) {
        if (id == aura::ast::NULL_NODE)
            return;
        const auto c = static_cast<std::uint32_t>(id);
        if (cond_set.insert(c).second)
            conds.push_back(c);
    };
    for (auto id : affected) {
        if (id == aura::ast::NULL_NODE)
            continue;
        push_cond(id);
        if (flat && id < flat->size()) {
            auto v = flat->get(id);
            if (v.tag == aura::ast::NodeTag::IfExpr) {
                auto kids = flat->children(id);
                if (!kids.empty())
                    push_cond(kids[0]);
            }
        }
    }
    // Pre-sync diverge: memo refined ≠ live goal refined for same cond.
    if (!conds.empty() && !predicate_memo_.empty()) {
        for (const auto& g : cs_.occurrence_goals_for_test()) {
            if (g.predicate_cond_node == 0 || cond_set.count(g.predicate_cond_node) == 0)
                continue;
            auto it = predicate_memo_.find(static_cast<aura::ast::NodeId>(g.predicate_cond_node));
            if (it == predicate_memo_.end())
                continue;
            if (it->second.epoch == cache_epoch_ && it->second.refined != g.refined) {
                ++occurrence_memo_goal_diverge_total_;
                if (metrics_) {
                    static_cast<struct CompilerMetrics*>(metrics_)
                        ->occurrence_memo_goal_diverge_total.fetch_add(1,
                                                                       std::memory_order_relaxed);
                }
            }
        }
    }
    // Invalidate memo for affected (includes If → cond child).
    invalidate_predicate_memo_for_nodes(affected, flat);
    // Drop goals for dirty conds (engine CS + optional long-lived CS).
    std::size_t goals_dropped = 0;
    if (!conds.empty()) {
        goals_dropped += cs_.drop_occurrence_goals_for_conds(conds);
        if (long_lived_cs && long_lived_cs != &cs_)
            goals_dropped += long_lived_cs->drop_occurrence_goals_for_conds(conds);
    }
    if (metrics_) {
        auto* m = static_cast<struct CompilerMetrics*>(metrics_);
        m->occurrence_sync_after_dirty_total.fetch_add(1, std::memory_order_relaxed);
        m->occurrence_dirty_key_authority_wired.store(1, std::memory_order_relaxed);
    }
    return goals_dropped;
}
// Issue #2068: selective predicate-memo invalidation by affected var_names.
// Walks the memo table and drops entries whose captured_var_names intersect
// the affected set (cheap O(N) walk + per-entry var_name intersection check).
// Keeps unrelated entries (LRU-preserving). Bumps
// predicate_memo_selective_invalidate_total once per call. Returns # dropped.
std::size_t InferenceEngine::invalidate_predicate_memo_for_var_names(
    const std::unordered_set<std::string>& affected) {
    if (affected.empty() || predicate_memo_.empty())
        return 0;
    std::size_t n = 0;
    for (auto it = predicate_memo_.begin(); it != predicate_memo_.end();) {
        bool hit = false;
        for (const auto& name : it->second.captured_var_names) {
            if (affected.count(name) != 0) {
                hit = true;
                break;
            }
        }
        if (hit) {
            it = predicate_memo_.erase(it);
            ++n;
        } else {
            ++it;
        }
    }
    if (n > 0) {
        ++predicate_memo_partial_evictions_;
        predicate_memo_selective_invalidate_total_ += n;
        aura_typed_audit_note_predicate_memo_eviction(static_cast<std::uint64_t>(n));
    }
    return n;
}
// Issue #2068: drop predicate-memo entries with epoch < min_gen. The epoch
// field already tracks the cache_epoch_ at insertion; entries with epoch <
// min_gen are guaranteed stale (capture generation older than the current
// binding generation observed at the invalidate site). Same LRU-aware
// behavior as the var_names variant above.
std::size_t InferenceEngine::invalidate_predicate_memo_for_min_gen(std::uint64_t min_gen) {
    if (predicate_memo_.empty())
        return 0;
    std::size_t n = 0;
    for (auto it = predicate_memo_.begin(); it != predicate_memo_.end();) {
        if (it->second.epoch < min_gen) {
            it = predicate_memo_.erase(it);
            ++n;
        } else {
            ++it;
        }
    }
    if (n > 0) {
        ++predicate_memo_partial_evictions_;
        predicate_memo_selective_invalidate_total_ += n;
        aura_typed_audit_note_predicate_memo_eviction(static_cast<std::uint64_t>(n));
    }
    return n;
}
// Issue #518 P0 Phase 1: after occurrence refresh, ensure
// narrowed-variable use-sites in the if branches are in the
// affected set for the subsequent infer loop.
void InferenceEngine::propagate_narrowing_to_uses(FlatAST& flat, StringPool& pool,
                                                  std::vector<NodeId>& affected) {
    std::unordered_set<NodeId> in_affected(affected.begin(), affected.end());
    auto add_unique = [&](NodeId nid) {
        if (nid == NULL_NODE || nid >= flat.size())
            return;
        if (in_affected.insert(nid).second)
            affected.push_back(nid);
    };
    auto collect_var_uses = [&](NodeId root, SymId target_sym) {
        if (root == NULL_NODE || root >= flat.size() || target_sym == INVALID_SYM)
            return;
        std::vector<NodeId> stack;
        stack.push_back(root);
        while (!stack.empty()) {
            const auto nid = stack.back();
            stack.pop_back();
            if (nid == NULL_NODE || nid >= flat.size())
                continue;
            const auto nv = flat.get(nid);
            if (nv.tag == NodeTag::Variable && nv.sym_id == target_sym)
                add_unique(nid);
            for (auto c : nv.children)
                stack.push_back(c);
        }
    };
    const auto snapshot = affected;
    for (auto id : snapshot) {
        if (id == NULL_NODE || id >= flat.size())
            continue;
        if (flat.get(id).tag != NodeTag::IfExpr)
            continue;
        if (flat.get(id).children.empty())
            continue;
        const auto cond_id = flat.get(id).child(0);
        if (cond_id == NULL_NODE)
            continue;
        std::optional<OccurrenceInfoFlat> occ;
        if (auto memo_it = predicate_memo_.find(cond_id);
            memo_it != predicate_memo_.end() && memo_it->second.epoch == cache_epoch_) {
            occ = memo_it->second.result;
        } else {
            bool meet_used = false;
            bool join_used = false;
            occ = analyze_predicate_flat(flat, pool, cond_id, reg_, meet_used, join_used);
        }
        if (!occ || occ->is_negation)
            continue;
        const auto target_sym = pool.find_by_name(occ->var_name);
        if (!target_sym || *target_sym == INVALID_SYM)
            continue;
        const auto& if_v = flat.get(id);
        if (if_v.children.size() >= 2 && if_v.child(1) != NULL_NODE)
            collect_var_uses(if_v.child(1), *target_sym);
        if (if_v.children.size() >= 3 && if_v.child(2) != NULL_NODE)
            collect_var_uses(if_v.child(2), *target_sym);
        // Issue #1617: when the if lives under a Let/LetRec, also
        // pull uses of the Let-bound name from the enclosing body so
        // occurrence narrowing under Let-Poly bindings re-infers
        // polymorphic use-sites.
        NodeId cur = flat.parent_of(id);
        std::size_t safety = 0;
        while (cur != NULL_NODE && cur < flat.size() && safety++ < ::aura::scale::kBits32) {
            const auto pv = flat.get(cur);
            if (pv.tag == NodeTag::Let || pv.tag == NodeTag::LetRec) {
                if (pv.sym_id != INVALID_SYM) {
                    // Body is typically child 1 (value, body).
                    if (pv.children.size() >= 2 && pv.child(1) != NULL_NODE)
                        collect_var_uses(pv.child(1), pv.sym_id);
                    // Also collect uses of the narrowed var in the Let body.
                    if (pv.children.size() >= 2 && pv.child(1) != NULL_NODE)
                        collect_var_uses(pv.child(1), *target_sym);
                    // Stamp Let-bound type as Let-Poly dirty when present.
                    const auto raw = flat.type_id(cur);
                    if (raw != 0) {
                        TypeId tid{raw, 1};
                        if (reg_.is_var(tid))
                            cs_.mark_let_poly_dirty(tid);
                    }
                }
                break; // nearest enclosing Let is enough
            }
            if (pv.tag == NodeTag::Define || pv.tag == NodeTag::Lambda)
                break;
            cur = flat.parent_of(cur);
        }
    }
    // Issue #1617: Let/LetRec in the affected set → pull body uses of
    // the bound name so poly instantiation sites re-check after mutate.
    for (auto id : snapshot) {
        if (id == NULL_NODE || id >= flat.size())
            continue;
        const auto v = flat.get(id);
        if (v.tag != NodeTag::Let && v.tag != NodeTag::LetRec)
            continue;
        if (v.sym_id == INVALID_SYM)
            continue;
        if (v.children.size() >= 2 && v.child(1) != NULL_NODE)
            collect_var_uses(v.child(1), v.sym_id);
        const auto raw = flat.type_id(id);
        if (raw != 0) {
            TypeId tid{raw, 1};
            if (reg_.is_var(tid))
                cs_.mark_let_poly_dirty(tid);
        }
        // Free-var-ish: value subtree may hold generalized type vars.
        if (!v.children.empty() && v.child(0) != NULL_NODE) {
            const auto val_raw = flat.type_id(v.child(0));
            if (val_raw != 0) {
                TypeId val_tid{val_raw, 1};
                if (reg_.is_var(val_tid))
                    cs_.mark_let_poly_dirty(val_tid);
            }
        }
    }
}
std::uint32_t
InferenceEngine::compute_if_narrowing_evidence_mask(const FlatAST& flat, const StringPool& pool,
                                                    NodeId cond_id,
                                                    const OccurrenceInfoFlat& occ) const {
    if (occ.is_negation)
        return 0;
    auto cond = flat.get(cond_id);
    if (cond.tag != NodeTag::Call || cond.children.empty())
        return 0;
    auto fn_id = cond.child(0);
    auto fn = flat.get(fn_id);
    if (fn.tag != NodeTag::Variable)
        return 0;
    std::string fname(pool.resolve(fn.sym_id));
    if (fname == "or" || fname == "and") {
        std::uint32_t combined = 0;
        for (std::size_t i = 1; i < cond.children.size(); ++i) {
            if (auto ev_bit = compute_narrowing_evidence(flat, pool, cond.child(i), reg_))
                combined |= *ev_bit;
        }
        return combined;
    }
    auto c = cond;
    std::string pred_name;
    for (std::uint32_t depth = 0; depth < 4 && c.tag == NodeTag::Call; ++depth) {
        if (c.children.empty())
            break;
        auto fn_id2 = c.child(0);
        auto fn2 = flat.get(fn_id2);
        if (fn2.tag != NodeTag::Variable)
            break;
        auto n = std::string(pool.resolve(fn2.sym_id));
        if (n == "not") {
            if (c.children.size() < 2)
                break;
            c = flat.get(c.child(1));
            continue;
        }
        pred_name = n;
        break;
    }
    return narrowing_bit_for(pred_name);
}
InferenceEngine::IfPredicateResolve
InferenceEngine::resolve_if_predicate_occurrence(FlatAST& flat, StringPool& pool, NodeId if_id,
                                                 NodeId cond_id, bool check_mode) {
    IfPredicateResolve out;
    const std::uint8_t kOccurrenceBit =
        static_cast<std::uint8_t>(FlatAST::DirtyReason::kOccurrenceDirty);
    out.stale_narrowing =
        handle_stale_narrowing_at_if(flat, if_id, cache_epoch_, cs_, diag_, cur_loc_);
    if (out.stale_narrowing)
        predicate_memo_.erase(cond_id);
    // Issue #1455: stale NarrowingRecords OR occ_stale_/kOccurrenceDirty
    // OR dirty cond always force a fresh predicate walk — never trust
    // memoized OccurrenceInfoFlat across a predicate-affecting mutate.
    const bool force_reanalyze =
        out.stale_narrowing ||
        (if_id < flat.size() &&
         (flat.is_dirty_for(if_id, kOccurrenceBit) || flat.is_occurrence_stale(if_id) != 0)) ||
        (cond_id < flat.size() && flat.is_dirty(cond_id));
    if (force_reanalyze)
        predicate_memo_.erase(cond_id);
    std::optional<OccurrenceInfoFlat> occ;
    // Issue #2461: stable key (cond_shape_hash × epoch × refined).
    // Reuse TypeChecker::hash_node_shape so structural cond edits mid-epoch
    // miss even when NodeId + dirty bits lag.
    const std::uint64_t shape_hash = (cond_id != NULL_NODE && cond_id < flat.size())
                                         ? TypeChecker::hash_node_shape(flat, cond_id, /*depth=*/0)
                                         : 0;
    {
        auto memo_it = predicate_memo_.find(cond_id);
        const bool epoch_ok = !force_reanalyze && memo_it != predicate_memo_.end() &&
                              memo_it->second.epoch == cache_epoch_;
        // Shape match: 0 stored means pre-#2461 entry — treat as miss once
        // so we re-stamp shape (no silent cross-shape hit on upgrade).
        const bool shape_ok = epoch_ok && memo_it->second.cond_shape_hash != 0 &&
                              memo_it->second.cond_shape_hash == shape_hash;
        if (shape_ok) {
            occ = memo_it->second.result;
            ++predicate_memo_hits_;
            ++occurrence_cache_key_hits_;
            // Issue #1872: touch LRU stamp so hot predicates survive
            // partial overflow eviction.
            memo_it->second.last_used = ++predicate_memo_clock_;
            if (cs_.metrics_) {
                auto* m = static_cast<struct CompilerMetrics*>(cs_.metrics_);
                m->occurrence_cache_key_hit_total.fetch_add(1, std::memory_order_relaxed);
            }
        } else {
            ++predicate_memo_misses_;
            ++occurrence_cache_key_misses_;
            ++stats_.narrowing_reanalyzed;
            if (cs_.metrics_) {
                auto* m = static_cast<struct CompilerMetrics*>(cs_.metrics_);
                m->occurrence_cache_key_miss_total.fetch_add(1, std::memory_order_relaxed);
            }
            if (if_id < flat.size() &&
                (flat.is_dirty(if_id) || flat.is_occurrence_stale(if_id) != 0 ||
                 out.stale_narrowing))
                ++stats_.narrowing_dirty_recovery;
            bool meet_used = false;
            bool join_used = false;
            occ = analyze_predicate_flat(flat, pool, cond_id, reg_, meet_used, join_used);
            stats_.and_or_meet_uses += meet_used ? 1 : 0;
            stats_.and_or_join_uses += join_used ? 1 : 0;
            // Issue #1872: stamp last_used + partial LRU on overflow
            // (replaces pre-#1872 wholesale clear when size > 4096).
            // Issue #2068 / #2104: capture var_names from the predicate body
            // for selective invalidation. Prefer the occurrence result name,
            // then walk the cond subtree for all Variable SymIds so multi-var
            // predicates invalidate correctly under post-mutate partial.
            std::vector<std::string> captured;
            std::unordered_set<std::string> seen_names;
            auto push_name = [&](std::string n) {
                if (n.empty() || !seen_names.insert(n).second)
                    return;
                captured.push_back(std::move(n));
            };
            if (occ && !occ->var_name.empty())
                push_name(occ->var_name);
            // Bounded DFS of cond subtree for Variable names.
            if (cond_id != NULL_NODE && cond_id < flat.size()) {
                std::vector<NodeId> stack{cond_id};
                std::vector<std::uint8_t> visited(flat.size(), 0);
                visited[static_cast<std::size_t>(cond_id)] = 1;
                int hops = 0;
                while (!stack.empty() && hops < ::aura::scale::kBits64) {
                    ++hops;
                    const auto nid = stack.back();
                    stack.pop_back();
                    auto nv = flat.get(nid);
                    if (nv.tag == NodeTag::Variable && nv.sym_id != INVALID_SYM)
                        push_name(std::string(pool.resolve(nv.sym_id)));
                    for (auto c : nv.children) {
                        if (c == NULL_NODE || c >= flat.size())
                            continue;
                        if (visited[static_cast<std::size_t>(c)])
                            continue;
                        visited[static_cast<std::size_t>(c)] = 1;
                        stack.push_back(c);
                    }
                }
            }
            TypeId refined{};
            if (occ)
                refined = occ->refined_type;
            PredicateMemoEntry ent;
            ent.cond_id = cond_id;
            ent.epoch = cache_epoch_;
            ent.result = occ;
            ent.last_used = ++predicate_memo_clock_;
            ent.captured_var_names = std::move(captured);
            ent.cond_shape_hash = shape_hash;
            ent.refined = refined;
            predicate_memo_[cond_id] = std::move(ent);
            evict_predicate_memo_if_over_capacity();
            // Issue #2461: always note OccurrenceGoal on successful narrow
            // so CS goals stay aligned with memo without caller stitching.
            if (occ && occ->refined_type.valid() && !occ->var_name.empty()) {
                const auto var_ty = env_.lookup(occ->var_name);
                if (var_ty.valid()) {
                    cs_.set_current_epoch(cache_epoch_);
                    cs_.note_occurrence_goal(var_ty, occ->refined_type,
                                             static_cast<std::uint32_t>(cond_id),
                                             cs_.active_mutation_id(), cache_epoch_);
                }
            }
            // Issue #1455: after a forced re-walk from stale
            // provenance, clear historical stale flags so the next
            // resolve trusts the fresh analysis (and blame chain
            // still has the old rows with stale cleared).
            if (out.stale_narrowing && if_id < flat.size()) {
                (void)flat.clear_stale_narrowings_for_if(if_id, cache_epoch_);
                out.stale_narrowing = false;
            }
        }
    }
    // Safe fallback only when still stale after analysis (e.g.
    // analyze_predicate_flat failed while records remain stale).
    // #1455: do not require is_occurrence_stale alone — rec.stale
    // + failed re-walk is enough to refuse applying occ.
    if (out.stale_narrowing && occ) {
        occ = std::nullopt;
        last_if_narrowing_ = 0;
        if (cs_.metrics_) {
            auto* m = static_cast<struct CompilerMetrics*>(cs_.metrics_);
            m->narrow_safe_fallback_total.fetch_add(1, std::memory_order_relaxed);
            if (check_mode)
                m->stale_check_narrow_prevented_total.fetch_add(1, std::memory_order_relaxed);
        }
    } else if (occ && !occ->var_name.empty() &&
               subtree_mutates_var(flat, pool, flat.root, occ->var_name)) {
        // Issue #6307: variable is mutated via set! (directly or through a captured closure);
        // never apply occurrence narrowing or emit narrow_evidence.
        occ = std::nullopt;
        last_if_narrowing_ = 0;
    } else if (occ && !occ->is_negation) {
        last_if_narrowing_ = compute_if_narrowing_evidence_mask(flat, pool, cond_id, *occ);
        if (check_mode && cs_.metrics_)
            static_cast<struct CompilerMetrics*>(cs_.metrics_)
                ->check_mode_narrow_hits_total.fetch_add(1, std::memory_order_relaxed);
    } else {
        last_if_narrowing_ = 0;
    }
    // Issue #1924: never drop cond_id — source_cond_id preferred, else
    // the if's cond child. Zero here is a classic blame 断裂 source for
    // add_deferred_coercion / CoercionMap provenance.
    {
        std::uint32_t pred = 0;
        if (occ && occ->source_cond_id != 0)
            pred = occ->source_cond_id;
        else if (cond_id != NULL_NODE)
            pred = static_cast<std::uint32_t>(cond_id);
        last_predicate_cond_id_ = pred;
        // Keep ConstraintSystem blame context aligned with this if.
        if (cs_.active_mutation_id() != 0 && if_id != NULL_NODE) {
            const auto aff = static_cast<std::uint32_t>(if_id);
            cs_.set_active_blame_context(pred, aff);
            cs_.push_blame_affected_node(aff);
            if (cs_.metrics_) {
                auto* m = static_cast<struct CompilerMetrics*>(cs_.metrics_);
                if (pred != 0) {
                    m->blame_propagation_narrow_stamped_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
                    m->blame_chain_complete_total.fetch_add(1, std::memory_order_relaxed);
                } else {
                    m->blame_propagation_miss_total.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
    }
    out.occ = occ;
    return out;
}
TypeId InferenceEngine::synthesize_flat_if(FlatAST& flat, StringPool& pool, NodeId if_id,
                                           NodeView v) {
    // children: 0=condition, 1=then_branch, 2=else_branch (can be NULL_NODE)
    if (v.children.empty()) {
        last_if_narrowing_ = 0;
        return reg_.void_type();
    }
    auto cond_id = v.child(0);
    // Issue #5056: an if condition is a truthiness position — the runtime
    // treats only #f as false, so any value type is usable. Requiring Bool
    // rejected the gradual Any that (and …) / (or …) produce (their result
    // is the last value, not a Bool) and printed a false
    // "expected Bool, got Any" warning. Check the condition against a fresh
    // variable instead: that imposes no expectation but still runs the
    // check-mode pass (nested diagnostics + the #627 switch/narrow counters
    // that incremental mutation health reads).
    check_flat(flat, pool, cond_id, cs_.fresh_var());
    if (v.children.size() < 2) {
        last_if_narrowing_ = 0;
        return reg_.void_type();
    }
    auto then_id = v.child(1);
    if (then_id == NULL_NODE) {
        last_if_narrowing_ = 0;
        return reg_.void_type();
    }
    // Issue #280: reset the narrowing capture at the start of each
    // IfExpr. Any predicate call in the condition will overwrite it
    // below.
    last_if_narrowing_ = 0;
    // Issue #627: shared predicate memo/epoch + narrow_evidence
    // resolution (also used by check_flat).
    const auto pred = resolve_if_predicate_occurrence(flat, pool, if_id, cond_id,
                                                      /*check_mode=*/false);
    auto occ = pred.occ;
    if (occ && !occ->is_negation) {
        // Then-branch: variable has refined type
        env_.push_scope();
        ownership_env_.push_scope();
        if (env_.is_bound(occ->var_name)) {
            // Issue #386: narrowing applied
            // (refined type successfully pushed
            // into env). Bumped on the success
            // path only.
            ++stats_.narrowing_applied;
            // Issue #342: bump the provenance
            // counter if the OccurrenceInfoFlat
            // has predicate_name + source_cond_id
            // populated. Pre-#342 this was always
            // false (the fields didn't exist).
            if (!occ->predicate_name.empty() && occ->source_cond_id != 0) {
                if (cs_.metrics_) {
                    auto* m = static_cast<struct CompilerMetrics*>(cs_.metrics_);
                    m->narrowing_provenance_total.fetch_add(1, std::memory_order_relaxed);
                }
            }
            env_.bind(occ->var_name, occ->refined_type);
        } else {
            // Issue #386: narrowing analyzed
            // (predicate memo missed, occ
            // returned) but the var isn't
            // bound in env (e.g. narrowing
            // target is a free variable or the
            // narrowing is in a context where
            // the var isn't in scope). Bump
            // skipped for observability.
            ++stats_.narrowing_skipped;
        }
        if (subtree_has_linear_ops(flat, then_id)) {
            ownership_env_.mark_ownership_dirty(occ->var_name);
            bump_linear_occurrence_predicate_safe(cs_.metrics_);
        }
        TypeId then_type = synthesize_flat(flat, pool, then_id, flat.get(then_id));
        ownership_env_.pop_scope();
        env_.pop_scope();
        // Else-branch: no refinement (keeps original type)
        TypeId else_type = reg_.void_type();
        if (v.children.size() >= 3 && v.child(2) != NULL_NODE)
            else_type = synthesize_flat(flat, pool, v.child(2), flat.get(v.child(2)));
        // Issue #282: record provenance for the narrowing
        // application. Captures: var name, predicate source,
        // refined type as string, IfExpr + cond NodeIds,
        // negation flag, narrow_evidence bitmask, and the
        // capture epoch. The provenance log is queried via
        // (query :provenance-of var-name) and used to build
        // BlameInfo when a narrowing becomes stale after
        // mutation. We only record positive (then-branch)
        // narrowings; negation is handled symmetrically in
        // the else-branch below.
        {
            std::string refined_str;
            if (occ->refined_type.index != 0) {
                auto name_opt = reg_.name_of(occ->refined_type);
                if (!name_opt.empty())
                    refined_str = std::string(name_opt);
            }
            // Predicate source: stringify the cond node as a
            // canonical source. For nested (and / or / not), the
            // first 80 chars of the source are enough to identify
            // the predicate uniquely for human reading.
            std::string pred_src = "(...)";
            if (cond_id < flat.size()) {
                auto cond_node = flat.get(cond_id);
                if (cond_node.tag == NodeTag::Call && !cond_node.children.empty()) {
                    // Render a short textual representation.
                    std::string s;
                    auto fn_id = cond_node.child(0);
                    auto fn = flat.get(fn_id);
                    if (fn.tag == NodeTag::Variable) {
                        s = std::string(pool.resolve(fn.sym_id));
                        if (cond_node.children.size() >= 2) {
                            auto arg = flat.get(cond_node.child(1));
                            if (arg.tag == NodeTag::Variable) {
                                s += " " + std::string(pool.resolve(arg.sym_id));
                            }
                        }
                    }
                    if (s.size() > ::aura::scale::kEighty)
                        s.resize(::aura::scale::kEighty);
                    pred_src = s;
                }
            }
            NarrowingRecord rec;
            rec.var_name = occ->var_name;
            rec.predicate_src = pred_src;
            rec.refined_type_str = refined_str;
            rec.if_node = if_id;
            rec.cond_node = cond_id;
            rec.is_negation = false;
            rec.narrow_evidence = last_if_narrowing_;
            rec.capture_epoch = cache_epoch_;
            if (!flat.all_mutations().empty())
                rec.source_mutation_id = flat.all_mutations().back().mutation_id;
            const auto captured_mutation_id = rec.source_mutation_id;
            flat.record_narrowing(std::move(rec));
            if (cs_.metrics_ && last_if_narrowing_ != 0) {
                auto* m = static_cast<struct CompilerMetrics*>(cs_.metrics_);
                m->coercion_post_narrow_elim_opportunities_total.fetch_add(
                    1, std::memory_order_relaxed);
                if (occ->source_cond_id != 0 && captured_mutation_id != 0)
                    m->coercion_narrow_blame_chain_hits_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
            }
        }
        return lub(then_type, else_type);
    }
    if (occ && occ->is_negation) {
        // Then-branch: no refinement
        TypeId then_type = synthesize_flat(flat, pool, then_id, flat.get(then_id));
        // Else-branch: variable has refined type
        TypeId else_type = reg_.void_type();
        env_.push_scope();
        ownership_env_.push_scope();
        if (env_.is_bound(occ->var_name))
            env_.bind(occ->var_name, occ->refined_type);
        if (v.children.size() >= 3 && v.child(2) != NULL_NODE) {
            if (subtree_has_linear_ops(flat, v.child(2))) {
                ownership_env_.mark_ownership_dirty(occ->var_name);
                bump_linear_occurrence_predicate_safe(cs_.metrics_);
            }
            else_type = synthesize_flat(flat, pool, v.child(2), flat.get(v.child(2)));
        }
        ownership_env_.pop_scope();
        env_.pop_scope();
        return lub(then_type, else_type);
    }
    // No predicate found: standard if typing
    TypeId then_type = synthesize_flat(flat, pool, then_id, flat.get(then_id));
    TypeId else_type = reg_.void_type();
    if (v.children.size() >= 3 && v.child(2) != NULL_NODE)
        else_type = synthesize_flat(flat, pool, v.child(2), flat.get(v.child(2)));
    return lub(then_type, else_type);
}
// Value restriction (design §13.4 T-Let-Poly-Gradual):
// In gradual context, only syntactic values are generalized.
// Non-value lets (calls, if, etc.) stay monomorphic to avoid
// type pollution from cast/Any interactions.
static bool is_syntactic_value(NodeId id, const FlatAST& flat) {
    auto v = flat.get(id);
    switch (v.tag) {
        case NodeTag::LiteralInt:
        case NodeTag::LiteralFloat:
        case NodeTag::LiteralString:
        case NodeTag::Variable:
        case NodeTag::Lambda:
        case NodeTag::Quote:
            return true;
        case NodeTag::TypeAnnotation:
            // (: x T) — check inner
            if (!v.children.empty())
                return is_syntactic_value(v.child(0), flat);
            return false;
        case NodeTag::Coercion:
            // (cast e T) — check inner
            if (!v.children.empty())
                return is_syntactic_value(v.child(0), flat);
            return false;
        default:
            return false;
    }
}
// Issue #260: shared ADT exhaustiveness logic for typecheck + post-mutation.
static std::vector<std::string> adt_match_missing_constructors(TypeRegistry& reg,
                                                               const StringPool& pool,
                                                               const MatchClauseInfo& minfo,
                                                               TypeId subject_type) {
    if (minfo.has_wildcard)
        return {};
    if (reg.tag_of(subject_type) == TypeTag::FUNC) {
        if (auto* f = reg.func_of(subject_type))
            subject_type = f->ret;
    }
    const std::vector<std::string>* ctors = reg.get_adt_constructors(subject_type);
    if (!ctors && reg.tag_of(subject_type) == TypeTag::TYPE_VAR) {
        for (auto sid : minfo.used_constructors) {
            auto cname = std::string(pool.resolve(sid));
            bool found = false;
            reg.for_each_entry_index([&](std::uint32_t ti) {
                if (found)
                    return;
                auto tid2 = TypeId{ti, reg.generation()};
                auto* c2 = reg.get_adt_constructors(tid2);
                if (!c2)
                    return;
                if (std::find(c2->begin(), c2->end(), cname) != c2->end()) {
                    ctors = c2;
                    subject_type = tid2;
                    found = true;
                }
            });
            if (ctors)
                break;
        }
        if (!ctors) {
            for (auto sid : minfo.candidate_constructors) {
                auto cname = std::string(pool.resolve(sid));
                bool found = false;
                reg.for_each_entry_index([&](std::uint32_t ti) {
                    if (found)
                        return;
                    auto tid2 = TypeId{ti, reg.generation()};
                    auto* c2 = reg.get_adt_constructors(tid2);
                    if (!c2)
                        return;
                    if (std::find(c2->begin(), c2->end(), cname) != c2->end()) {
                        ctors = c2;
                        subject_type = tid2;
                        found = true;
                    }
                });
                if (ctors)
                    break;
            }
        }
    }
    if (!ctors)
        return {};
    std::vector<std::string> used_eff;
    used_eff.reserve(minfo.used_constructors.size() + minfo.candidate_constructors.size());
    for (auto sid : minfo.used_constructors)
        used_eff.push_back(std::string(pool.resolve(sid)));
    for (auto sid : minfo.candidate_constructors) {
        auto cname = std::string(pool.resolve(sid));
        if (std::find(ctors->begin(), ctors->end(), cname) != ctors->end())
            used_eff.push_back(std::move(cname));
    }
    std::vector<std::string> missing;
    for (auto& cname : *ctors) {
        if (std::find(used_eff.begin(), used_eff.end(), cname) == used_eff.end())
            missing.push_back(cname);
    }
    return missing;
}
std::vector<std::string> analyze_match_exhaustiveness(const FlatAST& flat, const StringPool& pool,
                                                      TypeRegistry& reg, NodeId let_node) {
    return check_match_exhaustiveness(flat, pool, reg, let_node).missing_constructors;
}
// Issue #1532: structured exhaustiveness check.
MatchExhaustivenessResult check_match_exhaustiveness(const FlatAST& flat, const StringPool& pool,
                                                     TypeRegistry& reg, NodeId let_node) {
    MatchExhaustivenessResult r;
    r.match_let_node = let_node;
    if (let_node == NULL_NODE || let_node >= flat.size())
        return r;
    auto v = flat.get(let_node);
    if (v.tag != NodeTag::Let)
        return r;
    if (std::string(pool.resolve(v.sym_id)) != "__match_tmp")
        return r;
    if (!flat.has_match_info(let_node))
        return r;
    const auto* minfo = flat.get_match_info(let_node);
    if (!minfo)
        return r;
    std::uint32_t tid_raw = minfo->subject_type_id;
    if (tid_raw == 0 || !reg.contains(tid_raw)) {
        if (v.children.empty())
            return r;
        tid_raw = flat.type_id(v.child(0));
    }
    if (tid_raw == 0 || !reg.contains(tid_raw))
        return r;
    TypeId subject{tid_raw, 1};
    if (reg.tag_of(subject) == TypeTag::FUNC) {
        if (auto* f = reg.func_of(subject))
            subject = f->ret;
    }
    r.subject_type_name = std::string(reg.name_of(subject));
    if (auto* ctors = reg.get_adt_constructors(subject))
        r.all_constructors = *ctors;
    r.missing_constructors = adt_match_missing_constructors(reg, pool, *minfo, subject);
    r.checked = !r.all_constructors.empty() || minfo->has_wildcard ||
                !minfo->used_constructors.empty() || !minfo->candidate_constructors.empty();
    // If we have ADT ctors, a real check happened; wildcard → exhaustive.
    if (minfo->has_wildcard) {
        r.checked = true;
        r.exhaustive = true;
        r.missing_constructors.clear();
    } else if (!r.all_constructors.empty()) {
        r.checked = true;
        r.exhaustive = r.missing_constructors.empty();
    } else if (!r.missing_constructors.empty()) {
        r.checked = true;
        r.exhaustive = false;
    }
    // Issue #3005: Dynamic (or ctor-less) subject + real ADT arms is not
    // a proof of exhaustiveness. Issue #4010: the struct must not lie —
    // exhaustive=false so callers that only read exhaustive cannot treat
    // an unproven match as closed. Soft Warning vs Production TypeError
    // stays in the callers (strict_ || production_defaults_active()).
    if (!minfo->has_wildcard &&
        (!minfo->used_constructors.empty() || !minfo->candidate_constructors.empty()) &&
        (reg.tag_of(subject) == TypeTag::DYNAMIC || r.all_constructors.empty())) {
        r.via_dynamic = true;
        r.checked = true;
        r.exhaustive = false; // proof is not closed
    }
    return r;
}
std::string format_match_exhaustiveness_message(const MatchExhaustivenessResult& r) {
    if (r.via_dynamic && (r.exhaustive || r.missing_constructors.empty())) {
        std::string msg = "match: exhaustiveness unproven (Dynamic subject)";
        if (!r.subject_type_name.empty())
            msg += " in " + r.subject_type_name;
        return msg;
    }
    if (r.exhaustive || r.missing_constructors.empty())
        return {};
    std::string msg = "match: ";
    if (r.missing_constructors.size() == 1) {
        msg += "missing constructor '" + r.missing_constructors[0] + "'";
    } else {
        msg += "missing constructors: ";
        for (std::size_t mi = 0; mi < r.missing_constructors.size(); ++mi) {
            if (mi > 0)
                msg += ", ";
            msg += "'" + r.missing_constructors[mi] + "'";
        }
    }
    if (!r.subject_type_name.empty())
        msg += " in " + r.subject_type_name;
    return msg;
}
TypeId InferenceEngine::synthesize_flat_let(FlatAST& flat, StringPool& pool,
                                            aura::ast::NodeId node_id, NodeView v, bool is_rec) {
    // children: 0=value, 1=body, name from v.sym_id
    // If is_rec, the binding is visible in the value expression too
    auto name = pool.resolve(v.sym_id);
    std::string var_name(name);
    if (is_rec) {
        env_.push_scope();
        ownership_env_.push_scope();
        // Issue #5939: a recursive lambda binding is callable while its
        // value is being synthesized, so a self-call propagates the return
        // type instead of returning Any.
        TypeId fwd_var;
        if (!v.children.empty() && v.child(0) != NULL_NODE &&
            flat.get(v.child(0)).tag == NodeTag::Lambda) {
            fwd_var = lambda_forward_type(cs_, env_, reg_, flat, pool, flat.get(v.child(0)), true);
        }
        if (!fwd_var.valid())
            fwd_var = cs_.fresh_var();
        env_.bind(var_name, fwd_var);
        // Evaluate the value expression with the binding in scope
        TypeId val_type = reg_.void_type();
        if (!v.children.empty() && v.child(0) != NULL_NODE)
            val_type = synthesize_flat(flat, pool, v.child(0), flat.get(v.child(0)));
        // Unify forward reference with the actual value type
        cs_.consistent_unify(fwd_var, val_type);
        // Body type (fact is now resolved via the type variable)
        TypeId body_type = reg_.void_type();
        if (v.children.size() >= 2 && v.child(1) != NULL_NODE)
            body_type = synthesize_flat(flat, pool, v.child(1), flat.get(v.child(1)));
        ownership_env_.pop_scope();
        env_.pop_scope();
        return body_type;
    }
    env_.push_scope();
    ownership_env_.push_scope();
    TypeId val_type = reg_.void_type();
    // Issue #5938: a constructor-pattern binding takes the field type from
    // the enclosing match subject's Variant table.
    if (auto field_type = match_binding_field_type(flat, pool, node_id)) {
        val_type = *field_type;
    } else if (!v.children.empty() && v.child(0) != NULL_NODE) {
        val_type = synthesize_flat(flat, pool, v.child(0), flat.get(v.child(0)));
    }
    // Value Restriction (design §13.4):
    // Only generalize syntactic values. Non-value lets (calls, if, etc.)
    // stay monomorphic to prevent type pollution from cast/Any.
    auto val_norm = cs_.normalize(val_type);
    if (is_syntactic_value(v.child(0), flat)) {
        auto fvs = reg_.free_vars(val_norm);
        if (!fvs.empty()) {
            // Let-Polymorphism: generalize over free type variables
            TypeId poly = val_norm;
            for (auto& fv_id : fvs) {
                // Issue #1617: stamp free vars as Let-Poly dirty roots so
                // subsequent mutation-driven solve_delta prioritizes
                // re-generalization of this binding.
                cs_.mark_let_poly_dirty(fv_id);
                poly = reg_.register_forall(fv_id, poly);
            }
            env_.bind(var_name, poly);
        } else {
            env_.bind(var_name, val_norm);
        }
    } else {
        // Non-syntactic value: bind monomorphically (no generalization)
        env_.bind(var_name, val_norm);
    }
    // ── Match exhaustiveness check (Issue #260: shared with post-mutation) ──
    bool pushed_match_subject = false;
    auto let_name = std::string(pool.resolve(v.sym_id));
    if (let_name == "__match_tmp" && !v.children.empty()) {
        // Issue #341: bump the match-subject counter for
        // observability (every __match_tmp let processed
        // by the type checker bumps it).
        if (cs_.metrics_) {
            auto* m = static_cast<struct CompilerMetrics*>(cs_.metrics_);
            m->match_subject_total.fetch_add(1, std::memory_order_relaxed);
        }
        TypeId subject_type = val_norm;
        // Issue #341: if the value is a Variable node
        // that was narrowed by a prior (if (type? x
        // "Foo") ...) in the env, use the narrowed
        // type as the subject type. This lets the
        // exhaustiveness checker see the refined type
        // for ADT constructors — e.g. (if (type? x
        // "Option") (let ((__match_tmp x)) (match x
        // ((some v) ...) ((none) ...)))) would
        // check exhaustiveness against Option's
        // constructors instead of the unrefined
        // subject type.
        if (!v.children.empty() && v.child(0) != NULL_NODE) {
            auto val_v = flat.get(v.child(0));
            if (val_v.tag == NodeTag::Variable && val_v.sym_id != INVALID_SYM) {
                auto var_name = std::string(pool.resolve(val_v.sym_id));
                if (env_.is_bound(var_name)) {
                    auto env_type = env_.lookup(var_name);
                    // Only use the env-bound type if it's
                    // a concrete type (not a type variable
                    // — type vars are not narrowed). This
                    // filters out the case where env_ has
                    // a fresh var (the let-poly path).
                    if (reg_.tag_of(env_type) != TypeTag::TYPE_VAR) {
                        if (cs_.metrics_) {
                            auto* m = static_cast<struct CompilerMetrics*>(cs_.metrics_);
                            m->match_subject_narrowed_total.fetch_add(1, std::memory_order_relaxed);
                        }
                        subject_type = env_type;
                    }
                }
            }
        }
        if (reg_.tag_of(subject_type) == TypeTag::FUNC) {
            if (auto* f = reg_.func_of(subject_type))
                subject_type = f->ret;
        }
        // Issue #5938: an unannotated lambda parameter has a bare type
        // variable as its subject. If every used constructor belongs to
        // one registered ADT instance, that instance is the subject type
        // (and field extraction can then take its field types).
        if (reg_.tag_of(subject_type) == TypeTag::TYPE_VAR) {
            if (const auto* mi = flat.get_match_info(node_id);
                mi != nullptr && !mi->used_constructors.empty()) {
                TypeId found{};
                reg_.for_each_entry_index([&](std::uint32_t ti) {
                    if (found.valid())
                        return;
                    auto cand = TypeId{ti, reg_.generation()};
                    // Prefer a structural Variant instance: a nominal
                    // `define-type` name carries no field table.
                    if (reg_.variant_of(cand) == nullptr)
                        return;
                    const auto* cand_ctors = reg_.get_adt_constructors(cand);
                    if (cand_ctors == nullptr)
                        return;
                    bool all = true;
                    for (auto sid : mi->used_constructors) {
                        const auto cname = std::string(pool.resolve(sid));
                        if (std::find(cand_ctors->begin(), cand_ctors->end(), cname) ==
                            cand_ctors->end()) {
                            all = false;
                            break;
                        }
                    }
                    if (all)
                        found = cand;
                });
                if (found.valid()) {
                    cs_.consistent_unify(subject_type, found);
                    subject_type = found;
                }
            }
        }
        active_match_subjects_.push_back(subject_type);
        pushed_match_subject = true;
        if (auto* scan_minfo = flat.get_match_info(node_id)) {
            MatchClauseInfo updated = *scan_minfo;
            updated.exhaustiveness_checked = true;
            updated.subject_type_id = subject_type.index;
            flat.set_match_info(node_id, std::move(updated));
        }
        // Issue #1532: structured exhaustiveness check + progressive
        // diag (Warning in non-strict, TypeError in strict_).
        auto exh = check_match_exhaustiveness(flat, pool, reg_, node_id);
        // Prefer refined subject name when available.
        if (exh.subject_type_name.empty() && subject_type.valid())
            exh.subject_type_name = std::string(reg_.name_of(subject_type));
        if (cs_.metrics_ && exh.checked) {
            auto* m = static_cast<struct CompilerMetrics*>(cs_.metrics_);
            m->adt_exhaustiveness_checked_total.fetch_add(1, std::memory_order_relaxed);
        }
        // Issue #2564: record ADT match goal for Soft delta reverify roots.
        if (exh.checked && subject_type.valid()) {
            std::uint64_t covered_hash = ::aura::compiler::hash::kFnvOffsetBasis; // FNV offset
            if (auto* mi = flat.get_match_info(node_id)) {
                for (auto s : mi->used_constructors) {
                    covered_hash ^= static_cast<std::uint64_t>(s);
                    covered_hash *= ::aura::compiler::hash::kFnvPrime;
                }
                if (mi->has_wildcard) {
                    covered_hash ^= 0x5full;
                    covered_hash *= ::aura::compiler::hash::kFnvPrime;
                }
            }
            cs_.note_adt_match_goal(static_cast<std::uint32_t>(node_id), subject_type.index,
                                    covered_hash);
        }
        // Issue #3769: via_dynamic is unproven on the initial check path
        // (same predicate as post-mutate walk). Soft Warning; Production /
        // strict TypeError. Reuse format_match_exhaustiveness_message.
        const bool unproven =
            exh.via_dynamic || (!exh.exhaustive && !exh.missing_constructors.empty());
        if (unproven) {
            if (cs_.metrics_) {
                auto* m = static_cast<struct CompilerMetrics*>(cs_.metrics_);
                m->adt_non_exhaustive_caught_total.fetch_add(1, std::memory_order_relaxed);
                m->non_exhaustive_match_diagnostics_total.fetch_add(1, std::memory_order_relaxed);
            }
            auto msg = format_match_exhaustiveness_message(exh);
            if (msg.empty())
                msg = "match: exhaustiveness unproven (Dynamic subject)";
            const bool hard = strict_ || aura::compiler::typed_audit::production_defaults_active();
            const auto kind = hard ? ErrorKind::TypeError : ErrorKind::Warning;
            if (exh.via_dynamic && exh.missing_constructors.empty()) {
                diag_.report(Diagnostic(kind, std::move(msg), cur_loc_));
            } else if (exh.missing_constructors.size() == 1) {
                diag_.report(Diagnostic(kind, msg, cur_loc_)
                                 .with_suggestion("add clause for '" + exh.missing_constructors[0] +
                                                  "' pattern"));
            } else {
                std::string suggest = "add clauses for ";
                for (std::size_t mi = 0; mi < exh.missing_constructors.size(); ++mi) {
                    if (mi > 0)
                        suggest += ", ";
                    suggest += "'" + exh.missing_constructors[mi] + "'";
                }
                diag_.report(Diagnostic(kind, msg, cur_loc_).with_suggestion(suggest));
            }
        }
    }
    TypeId body_type = reg_.void_type();
    if (v.children.size() >= 2 && v.child(1) != NULL_NODE)
        body_type = synthesize_flat(flat, pool, v.child(1), flat.get(v.child(1)));
    if (pushed_match_subject)
        active_match_subjects_.pop_back();
    ownership_env_.pop_scope();
    env_.pop_scope();
    return body_type;
}
// Issue #5941/#4362: true when a top-level (: f (-> …)) declaration precedes
// this Define in the same Begin. Only that explicit signature may seed a
// self-recursive Define's forward type; the Begin lambda_forward_type pre-bind
// must stay non-authoritative for the define being synthesized, or an
// unannotated self-call gets its own arity checked and Soft rebind rejects it.
static bool has_preceding_type_signature(const FlatAST& flat, NodeId id, SymId sym) {
    const NodeId parent = flat.parent_of(id);
    if (parent == NULL_NODE || parent >= flat.size())
        return false;
    const auto pv = flat.get(parent);
    if (pv.tag != NodeTag::Begin)
        return false;
    for (auto cid : pv.children) {
        if (cid == id)
            break;
        if (cid == NULL_NODE || cid >= flat.size() || flat.is_free_slot(cid))
            continue;
        const auto cv = flat.get(cid);
        if (cv.tag == NodeTag::TypeAnnotation && flat.is_annot_declaration(cid) &&
            flat.var_annot_sym(cid) == sym)
            return true;
    }
    return false;
}
// Issue #5944: true when a later sibling Define/Set in the enclosing Begin
// binds the same global name. Its final type must govern uses in between.
static bool has_later_rebind_in_begin(const FlatAST& flat, const StringPool& pool, NodeId id,
                                      std::string_view name) {
    const NodeId parent = flat.parent_of(id);
    if (parent == NULL_NODE || parent >= flat.size())
        return false;
    const auto pv = flat.get(parent);
    if (pv.tag != NodeTag::Begin)
        return false;
    bool seen = false;
    for (auto cid : pv.children) {
        if (cid == id) {
            seen = true;
            continue;
        }
        if (!seen || cid == NULL_NODE || cid >= flat.size())
            continue;
        const auto cv = flat.get(cid);
        if ((cv.tag == NodeTag::Define || cv.tag == NodeTag::Set) && cv.sym_id != INVALID_SYM &&
            pool.resolve(cv.sym_id) == name)
            return true;
    }
    return false;
}
static bool subtree_references_sym(const FlatAST& flat, NodeId root, SymId sym, int depth = 0) {
    if (root == NULL_NODE || root >= flat.size() || depth > ::aura::scale::kBits64)
        return false;
    const auto v = flat.get(root);
    if (v.tag == NodeTag::Variable && v.sym_id == sym)
        return true;
    for (auto c : v.children)
        if (subtree_references_sym(flat, c, sym, depth + 1))
            return true;
    return false;
}
TypeId InferenceEngine::synthesize_flat_begin(FlatAST& flat, StringPool& pool, NodeView v) {
    if (v.children.empty())
        return reg_.void_type();
    // Issue #5937: pre-bind every direct lambda define of this sequence so
    // forward references and mutual recursion resolve. A name that is not
    // defined here is still reported as unbound.
    // Issue #5944: a name redefined (define/set!) later in the same Begin is
    // pre-bound to its FINAL type before the earlier bodies are checked, so
    // downstream callers are rechecked against the changed signature.
    std::unordered_map<std::string, std::vector<std::pair<std::size_t, NodeId>>> binds;
    for (std::size_t bi = 0; bi < v.children.size(); ++bi) {
        const auto cid = v.children[bi];
        if (!flat.is_live_node(cid))
            continue;
        const auto cv = flat.get(cid);
        if ((cv.tag != NodeTag::Define && cv.tag != NodeTag::Set) || cv.sym_id == INVALID_SYM ||
            cv.children.empty())
            continue;
        binds[std::string(pool.resolve(cv.sym_id))].push_back({bi, cid});
    }
    for (const auto& [name, list] : binds) {
        if (list.size() < 2) {
            const auto cid = list.front().second;
            auto cv = flat.get(cid);
            if (cv.tag == NodeTag::Define && flat.tag(cv.child(0)) == NodeTag::Lambda) {
                auto fwd = lambda_forward_type(cs_, env_, reg_, flat, pool, flat.get(cv.child(0)));
                env_.bind(name, fwd.valid() ? fwd : cs_.fresh_var());
            }
            continue;
        }
        auto synth_value = [&](NodeId cid) -> TypeId {
            const auto cv = flat.get(cid);
            if (cv.children.empty() || cv.child(0) == NULL_NODE)
                return reg_.void_type();
            return cs_.normalize(synthesize_flat(flat, pool, cv.child(0), flat.get(cv.child(0))));
        };
        const TypeId old_ty = synth_value(list.front().second);
        const TypeId new_ty = synth_value(list.back().second);
        if (new_ty.valid())
            env_.bind(name, new_ty);
        const bool changed = old_ty.valid() && new_ty.valid() && old_ty != new_ty;
        if (changed) {
            std::size_t affected = 0;
            const SymId sym = flat.get(list.front().second).sym_id;
            for (std::size_t bi = 0; bi < v.children.size(); ++bi) {
                if (bi == list.back().first)
                    continue;
                const auto cid = v.children[bi];
                if (!flat.is_live_node(cid) || flat.tag(cid) != NodeTag::Define)
                    continue;
                const auto dv = flat.get(cid);
                if (dv.children.empty())
                    continue;
                if (subtree_references_sym(flat, dv.child(0), sym))
                    ++affected;
            }
            const auto redef_id = list.back().second;
            const aura::diag::SourceLocation loc{flat.line(redef_id), flat.col(redef_id)};
            diag_.report(Diagnostic(ErrorKind::Note,
                                    "typecheck: rechecked " + std::to_string(affected) +
                                        " dependent definition(s) after redefinition of '" + name +
                                        "'",
                                    loc)
                             .with_blame(BlameInfo{BlameParty::System, name, "compile"}));
        }
    }
    TypeId last = reg_.void_type();
    for (auto child_id : v.children)
        last = synthesize_flat(flat, pool, child_id, flat.get(child_id));
    return last;
}
TypeId InferenceEngine::synthesize_flat_annotation(FlatAST& flat, StringPool& pool, NodeView v) {
    // child(0) = inner_expr, sym_id = type name string
    // Issue #3830: empty TypeAnnotation is incomplete, not Dynamic
    // (same residual as empty Pair #3432 / Linear+Call #3518). Prefer
    // fresh_var so later unify can bind (I1 parity). Soft: same
    // fresh_var; Soft may observe Warning elsewhere. Do not cache
    // Dynamic on this covered incomplete shape.
    if (v.children.empty())
        return cs_.fresh_var();
    auto inner_id = v.child(0);
    TypeId inner_type = synthesize_flat(flat, pool, inner_id, flat.get(inner_id));
    auto type_name = pool.resolve(v.sym_id);
    if (!type_name.empty()) {
        if (is_type_hole(type_name)) {
            return inner_type;
        }
        // Issue #5941: simple or compound type expression; resolve through
        // the registry, report an unknown name with a suggestion.
        auto expected = annotation_type(flat, pool, v.id, true);
        if (expected.valid()) {
            if (flat.has_var_annot(v.id) && flat.get(inner_id).tag == NodeTag::Variable) {
                // Issue #5941: a declaration signature binds the name.
                env_.bind(std::string(pool.resolve(flat.var_annot_sym(v.id))), expected);
                return expected;
            }
            if (!type_name.starts_with("(List "))
                check_flat(flat, pool, inner_id, expected);
            else
                (void)synthesize_flat(flat, pool, inner_id, flat.get(inner_id));
            if (flat.has_var_annot(v.id))
                env_.bind(std::string(pool.resolve(flat.var_annot_sym(v.id))), expected);
        }
    }
    return inner_type;
}
// Issue #2357 Phase 1: first-class linear Move/Drop/MutBorrow violations
// during synthesize. production_defaults || strict_ → TypeError (hard);
// non-strict non-production → Warning (documented AC3 soft path).
// Always set_node_error so partial TC / boundary see a fail signal before
// relying solely on post_mutation Full audit. Defense-in-depth: post_mutation
// invariant + escape analysis (#2263/#2108) still run.
bool InferenceEngine::note_linear_synth_violation(FlatAST& flat, NodeId node_id,
                                                  std::string_view violation_kind,
                                                  const std::string& msg,
                                                  const std::string& suggestion,
                                                  TypeId binding_ty) {
    const bool hard = strict_ || aura::compiler::typed_audit::production_defaults_active();
    const auto kind = hard ? ErrorKind::TypeError : ErrorKind::Warning;
    diag_.report(Diagnostic(kind, msg, cur_loc_)
                     .with_blame(BlameInfo{BlameParty::System, "", "compile"})
                     .with_suggestion(suggestion));
    if (node_id != NULL_NODE && node_id < flat.size()) {
        flat.set_node_error(node_id, static_cast<std::uint8_t>(ErrorKind::TypeError));
    }
    ++linear_synth_violation_count_;
    if (hard)
        linear_synth_hard_fail_ = true;
    if (cs_.metrics_) {
        auto* m = static_cast<struct CompilerMetrics*>(cs_.metrics_);
        m->linear_synth_violation_total.fetch_add(1, std::memory_order_relaxed);
        if (hard)
            m->linear_synth_hard_fail_total.fetch_add(1, std::memory_order_relaxed);
    }
    // Optional light touch: mark binding type var so solve_delta re-visits
    // dependents (no new Constraint kind — Phase 1).
    if (binding_ty.valid())
        cs_.mark_touched_on_delta(binding_ty, /*occurrence_narrow=*/false);
    (void)violation_kind;
    return hard;
}
// Issue #3044 / #3330: synthesize_flat default — Production/strict TypeError;
// Soft Warning + counter only (unit tests unchanged). Covered tags never
// enter this helper (zero extra cost on the quiet path). Returns hard so
// the default arm can refuse Dynamic (#3330).
bool InferenceEngine::note_uncovered_bidirectional_tag(FlatAST& flat, NodeId node_id, NodeTag tag) {
    const bool hard = strict_ || aura::compiler::typed_audit::production_defaults_active();
    const auto kind = hard ? ErrorKind::TypeError : ErrorKind::Warning;
    auto msg =
        std::string("uncovered bidirectional tag 0x") + std::to_string(static_cast<unsigned>(tag));
    diag_.report(Diagnostic(kind, std::move(msg), cur_loc_)
                     .with_blame(BlameInfo{BlameParty::System, "", "compile"})
                     .with_suggestion("add synthesize_flat / check_flat case for this NodeTag"));
    if (node_id != NULL_NODE && node_id < flat.size())
        flat.set_node_error(node_id, static_cast<std::uint8_t>(ErrorKind::TypeError));
    ++uncovered_bidirectional_tag_count_;
    if (hard)
        uncovered_bidirectional_tag_hard_fail_ = true;
    g_bidirectional_uncovered_tag_total.fetch_add(1, std::memory_order_relaxed);
    if (hard)
        g_bidirectional_uncovered_tag_hard_reject_total.fetch_add(1, std::memory_order_relaxed);
    if (cs_.metrics_) {
        auto* m = static_cast<struct CompilerMetrics*>(cs_.metrics_);
        m->bidirectional_uncovered_tag_total.fetch_add(1, std::memory_order_relaxed);
        if (hard)
            m->bidirectional_uncovered_tag_hard_reject_total.fetch_add(1,
                                                                       std::memory_order_relaxed);
    }
    return hard;
}
// Issue #3700: Quote peel — Production walks inner Calls/Lets so a
// mutate under Quote re-infers; caches fresh_var (not Dynamic). Soft
// keeps Dynamic and does not require a child walk.
// Issue #4914: queue a quoted node's children so they are visited in order.
static void quote_queue_children(const NodeView& nv, std::vector<NodeId>& work) {
    for (std::size_t j = nv.children.size(); j-- > 0;)
        work.push_back(nv.child(static_cast<std::uint32_t>(j)));
}
// Issue #4914: is the quoted node `id` an application (typed by the #3700
// production walk) or data? A head that is a lambda, a symbol that names a
// binding or primitive, or a call whose own head is an application makes an
// application: `(+ 1 "hi")`, `((lambda ((x : Int)) x) "hi")`. Literal or
// unknown heads are data: `(1 2 3)`, `((fast . 2) (slow . 5))`, `(vol-filter 20)`.
template <class Env, class Probe>
static bool quote_is_application(const FlatAST& flat, StringPool& pool, NodeId id, Env& env,
                                 const Probe& probe, const void* probe_ctx, int depth) {
    if (id == NULL_NODE || id >= flat.size() || depth > ::aura::scale::kBits64)
        return false;
    const auto hv = flat.get(id);
    if (hv.tag == NodeTag::Lambda)
        return true;
    if (hv.tag == NodeTag::Variable) {
        const auto nm = pool.resolve(hv.sym_id);
        if (nm.empty() || nm[0] == ':')
            return false;
        return nm == "lambda" || env.lookup(std::string(nm)).valid() ||
               (probe && probe(probe_ctx, nm));
    }
    if (hv.tag == NodeTag::Call && !hv.children.empty())
        return quote_is_application(flat, pool, hv.child(0), env, probe, probe_ctx, depth + 1);
    return false;
}
// Issue #4914: true when quoted `id` needs no typing as a whole: it is
// absent, a symbol, or data whose children were queued on `work` (in order).
template <class Env, class Probe>
static bool quote_datum_children(const FlatAST& flat, StringPool& pool, NodeId id,
                                 std::vector<NodeId>& work, Env& env, const Probe& probe,
                                 const void* probe_ctx) {
    if (id == NULL_NODE || id >= flat.size())
        return true;
    const auto cv = flat.get(id);
    if (cv.tag == NodeTag::Variable)
        return true; // a quoted symbol
    const bool data = cv.tag == NodeTag::Pair ||
                      (cv.tag == NodeTag::Call && !cv.children.empty() &&
                       !quote_is_application(flat, pool, cv.child(0), env, probe, probe_ctx, 0));
    if (!data)
        return false;
    quote_queue_children(cv, work);
    return true;
}
TypeId InferenceEngine::synthesize_flat_quote(FlatAST& flat, StringPool& pool, NodeView v) {
    // Issue #3700 (#4914: quoted data is walked as data)
    if (!aura::compiler::typed_audit::production_defaults_active())
        return reg_.dynamic_type();
    std::vector<NodeId> work;
    quote_queue_children(v, work);
    while (!work.empty()) {
        const auto child_id = work.back();
        work.pop_back();
        if (!quote_datum_children(flat, pool, child_id, work, env_, registered_prim_probe_,
                                  registered_prim_ctx_))
            (void)synthesize_flat(flat, pool, child_id, flat.get(child_id));
    }
    return cs_.fresh_var();
}
// Issue #903 Phase 1: ownership-op peels from synthesize_flat switch.
// Issue #2357: Move/Drop/MutBorrow violations fail synthesize hard under
// production/strict (not only post-mutate audit).
TypeId InferenceEngine::synthesize_flat_move(FlatAST& flat, StringPool& pool, NodeView v) {
    // (move e): check ownership, mark Moved, unwrap Linear T → T
    TypeId inner_type = reg_.void_type();
    if (!v.children.empty()) {
        auto inner_v = flat.get(v.child(0));
        if (inner_v.tag == NodeTag::Variable) {
            auto var_name = std::string(pool.resolve(inner_v.sym_id));
            auto var_ty = env_.lookup(var_name);
            bool is_linear = var_ty.valid() && reg_.linear_of(var_ty) != nullptr;
            if (is_linear) {
                if (!ownership_env_.can_move(var_name)) {
                    auto st = ownership_env_.get(var_name);
                    auto msg = "cannot move " + var_name + " — " + ownership_env_.state_name(st);
                    (void)note_linear_synth_violation(
                        flat, v.id, "use-after-move", msg,
                        "rebind " + var_name + " to a fresh value, or end the active borrow first",
                        var_ty);
                    // Do not mark Moved again — state already non-Owned.
                } else {
                    ownership_env_.mark(var_name, OwnershipState::Moved);
                }
            }
        }
        inner_type = synthesize_flat(flat, pool, v.child(0), flat.get(v.child(0)));
    }
    if (auto* lt = reg_.linear_of(inner_type))
        inner_type = lt->inner;
    return inner_type;
}
TypeId InferenceEngine::synthesize_flat_borrow(FlatAST& flat, StringPool& pool, NodeView v) {
    // (& e): immutable borrow, mark Borrowed
    TypeId inner_type = reg_.void_type();
    if (!v.children.empty()) {
        auto inner_v = flat.get(v.child(0));
        if (inner_v.tag == NodeTag::Variable) {
            auto var_name = std::string(pool.resolve(inner_v.sym_id));
            auto var_ty = env_.lookup(var_name);
            bool is_linear = var_ty.valid() && reg_.linear_of(var_ty) != nullptr;
            if (is_linear) {
                if (!ownership_env_.can_borrow(var_name)) {
                    auto st = ownership_env_.get(var_name);
                    auto msg = "cannot borrow " + var_name + " — " + ownership_env_.state_name(st);
                    (void)note_linear_synth_violation(flat, v.id, "double-borrow", msg,
                                                      "end the active mutable borrow of " +
                                                          var_name +
                                                          " before taking an immutable borrow",
                                                      var_ty);
                } else {
                    ownership_env_.mark(var_name, OwnershipState::Borrowed);
                }
            }
        }
        inner_type = synthesize_flat(flat, pool, v.child(0), flat.get(v.child(0)));
    }
    return inner_type;
}
TypeId InferenceEngine::synthesize_flat_mut_borrow(FlatAST& flat, StringPool& pool, NodeView v) {
    // (&mut e): mutable borrow, exclusive access
    TypeId inner_type = reg_.void_type();
    if (!v.children.empty()) {
        auto inner_v = flat.get(v.child(0));
        if (inner_v.tag == NodeTag::Variable) {
            auto var_name = std::string(pool.resolve(inner_v.sym_id));
            auto var_ty = env_.lookup(var_name);
            bool is_linear = var_ty.valid() && reg_.linear_of(var_ty) != nullptr;
            if (is_linear) {
                if (!ownership_env_.can_mut_borrow(var_name)) {
                    auto st = ownership_env_.get(var_name);
                    auto msg =
                        "cannot mutably borrow " + var_name + " — " + ownership_env_.state_name(st);
                    (void)note_linear_synth_violation(flat, v.id, "double-borrow", msg,
                                                      "end any active borrows of " + var_name +
                                                          " before taking a mutable borrow",
                                                      var_ty);
                } else {
                    ownership_env_.mark(var_name, OwnershipState::MutBorrowed);
                }
            }
        }
        inner_type = synthesize_flat(flat, pool, v.child(0), flat.get(v.child(0)));
    }
    return inner_type;
}
TypeId InferenceEngine::synthesize_flat_drop(FlatAST& flat, StringPool& pool, NodeView v) {
    // (drop e): consume inner, return Void
    if (!v.children.empty()) {
        auto inner_v = flat.get(v.child(0));
        if (inner_v.tag == NodeTag::Variable) {
            auto var_name = std::string(pool.resolve(inner_v.sym_id));
            auto var_ty = env_.lookup(var_name);
            bool is_linear = var_ty.valid() && reg_.linear_of(var_ty) != nullptr;
            if (is_linear) {
                if (!ownership_env_.can_drop(var_name)) {
                    auto st = ownership_env_.get(var_name);
                    auto msg = "cannot drop " + var_name + " — " + ownership_env_.state_name(st);
                    (void)note_linear_synth_violation(
                        flat, v.id, "use-after-move", msg,
                        "end active borrows of " + var_name + " before dropping", var_ty);
                } else {
                    ownership_env_.mark(var_name, OwnershipState::Moved);
                }
            }
        }
        synthesize_flat(flat, pool, v.child(0), flat.get(v.child(0)));
    }
    return reg_.void_type();
}
void InferenceEngine::check_flat(FlatAST& flat, StringPool& pool, NodeId id, TypeId expected) {
    if (id == NULL_NODE || id >= flat.size())
        return;
    RecursionDepthGuard depth_guard(ast_recursion_depth_, kMaxAstRecursionDepth);
    if (depth_guard.exceeded) {
        const auto err_view = flat.get(id);
        cur_loc_ = {err_view.line, err_view.col, aura::diag::source_file_for_flat(&flat)};
        diag_.report(aura::diag::Diagnostic(aura::diag::ErrorKind::TypeError,
                                            "maximum type-checking AST recursion depth exceeded",
                                            cur_loc_));
        return;
    }
    if (cs_.metrics_) {
        static_cast<struct CompilerMetrics*>(cs_.metrics_)
            ->synthesize_check_switch_count_total.fetch_add(1, std::memory_order_relaxed);
    }
    auto v = flat.get(id);
    cur_loc_ = {v.line, v.col, aura::diag::source_file_for_flat(&flat)};
    if (v.tag == NodeTag::Call)
        check_flat_call(flat, pool, v, expected);
    else if (v.tag == NodeTag::Lambda)
        check_flat_lambda(flat, pool, v, expected);
    else if (v.tag == NodeTag::IfExpr) {
        check_flat_if(flat, pool, id, v, expected); // Issue #903
    } else if (v.tag == NodeTag::Let || v.tag == NodeTag::LetRec) {
        // Issue #2348: desugared match is (let ((__match_tmp subject)) if-chain).
        // Route to check_flat_match so clause bodies see expected type + ADT
        // subject refinement (exhaustiveness still shared with synthesize path).
        const auto let_name = std::string(pool.resolve(v.sym_id));
        if (let_name == "__match_tmp" && v.tag == NodeTag::Let) {
            check_flat_match(flat, pool, id, v, expected);
            return;
        }
        // Let in check mode: check value, then check body against expected
        bool is_rec = (v.tag == NodeTag::LetRec);
        auto name = pool.resolve(v.sym_id);
        std::string var_name(name);
        env_.push_scope();
        ownership_env_.push_scope();
        TypeId rec_fwd{};
        if (is_rec) {
            // Issue #5939: same callable forward type as synthesize_flat_let.
            if (!v.children.empty() && v.child(0) != NULL_NODE &&
                flat.get(v.child(0)).tag == NodeTag::Lambda) {
                rec_fwd =
                    lambda_forward_type(cs_, env_, reg_, flat, pool, flat.get(v.child(0)), true);
            }
            if (!rec_fwd.valid())
                rec_fwd = cs_.fresh_var();
            env_.bind(var_name, rec_fwd);
        }
        if (!v.children.empty() && v.child(0) != NULL_NODE) {
            auto val_id = v.child(0);
            // Issue #3698: TypeAnnotation / declared sig → check_flat the
            // value against that type (reuse consistent_unify via the
            // check arm). Unannotated: synthesize-only (AC3 / AC5 Soft).
            TypeId val_expected = annotation_type_of(flat, pool, val_id);
            if (val_expected.valid()) {
                check_flat(flat, pool, val_id, val_expected);
                TypeId val_type = val_expected;
                if (auto cached = synthesize_flat_try_cache(flat, val_id))
                    val_type = *cached;
                if (is_rec)
                    cs_.consistent_unify(rec_fwd, val_type);
                env_.bind(var_name, val_type);
            } else {
                // Issue #3871: unannotated LetRec also synthesizes the value.
                // The former `else if (!is_rec)` guard left LetRec values
                // un-walked in check mode — errors inside the recursive body
                // were never reported. Mirror synthesize_flat_let: synthesize
                // with the forward binding in scope, then unify it.
                TypeId val_type = synthesize_flat(flat, pool, val_id, flat.get(val_id));
                if (is_rec)
                    cs_.consistent_unify(rec_fwd, val_type);
                env_.bind(var_name, val_type);
            }
        }
        if (v.children.size() >= 2 && v.child(1) != NULL_NODE)
            check_flat(flat, pool, v.child(1), expected);
        ownership_env_.pop_scope();
        env_.pop_scope();
    } else if (v.tag == NodeTag::Begin) {
        // Issue #5937: same pre-bind as synthesize (forward / mutual
        // recursion); names outside this sequence stay unbound.
        for (auto child_id : v.children) {
            if (!flat.is_live_node(child_id) || flat.tag(child_id) != NodeTag::Define)
                continue;
            auto dv = flat.get(child_id);
            if (dv.sym_id == INVALID_SYM || dv.children.empty())
                continue;
            if (flat.tag(dv.child(0)) != NodeTag::Lambda)
                continue;
            const auto name = std::string(pool.resolve(dv.sym_id));
            if (name.empty())
                continue;
            auto fwd = lambda_forward_type(cs_, env_, reg_, flat, pool, flat.get(dv.child(0)));
            env_.bind(name, fwd.valid() ? fwd : cs_.fresh_var());
        }
        // Begin in check mode: check last expression against expected,
        // synthesize all others for side effects
        for (std::size_t i = 0; i < v.children.size(); ++i) {
            auto child_id = v.child(i);
            if (child_id == NULL_NODE)
                continue;
            if (i + 1 == v.children.size()) {
                check_flat(flat, pool, child_id, expected);
            } else {
                synthesize_flat(flat, pool, child_id, flat.get(child_id));
            }
        }
    } else if (v.tag == NodeTag::Quote) {
        // Issue #3700: synthesize walks inner under production. Quote as a
        // value in a ground expected context still fail-closes via
        // Dynamic~T (AC2) — do not let fresh_var bind to Int.
        TypeId inferred = synthesize_flat(flat, pool, id, v);
        if (aura::compiler::typed_audit::production_defaults_active()) {
            if (!cs_.consistent_unify(reg_.dynamic_type(), expected)) {
                auto msg = "type mismatch: expected " + diagnostic_type_name(reg_, cs_, expected) +
                           ", got Quote";
                diag_.report(Diagnostic(ErrorKind::TypeError, std::move(msg), cur_loc_)
                                 .with_blame(BlameInfo{BlameParty::Annotation, "", "compile"}));
            } else {
                maybe_report_ground_inconsistency(reg_.dynamic_type(), expected);
            }
        } else {
            cs_.consistent_unify(inferred, expected);
            maybe_report_ground_inconsistency(inferred, expected);
        }
    } else if (v.tag == NodeTag::TypeAnnotation) {
        // Annotation in check mode: check inner against expected,
        // then check inner against annotation type
        // Issue #3830: empty TypeAnnotation — synthesize fresh_var hole
        // then unify with expected (same as empty Pair check path).
        if (v.children.empty()) {
            TypeId inferred = synthesize_flat(flat, pool, id, v);
            cs_.consistent_unify(inferred, expected);
            maybe_report_ground_inconsistency(inferred, expected);
            return;
        }
        auto inner_id = v.child(0);
        auto type_name = pool.resolve(v.sym_id);
        if (!type_name.empty() && !is_type_hole(type_name)) {
            auto ann_type = annotation_type(flat, pool, id, true);
            if (ann_type.valid()) {
                if (flat.has_var_annot(id) && flat.get(inner_id).tag == NodeTag::Variable) {
                    // Issue #5941: (: name T) is a declaration signature.
                    env_.bind(std::string(pool.resolve(flat.var_annot_sym(id))), ann_type);
                } else if (type_name.starts_with("(List ")) {
                    // A List annotation has no fixed length; the element
                    // type is checked at the use site.
                    (void)synthesize_flat(flat, pool, inner_id, flat.get(inner_id));
                } else if (reg_.is_subtype(ann_type, expected) ||
                           cs_.consistent_unify(ann_type, expected)) {
                    check_flat(flat, pool, inner_id, ann_type);
                } else {
                    auto msg = "annotation type " + diagnostic_type_name(reg_, cs_, ann_type) +
                               " conflicts with context expecting " +
                               diagnostic_type_name(reg_, cs_, expected);
                    diag_.report(Diagnostic(ErrorKind::TypeError, std::move(msg), cur_loc_)
                                     .with_blame(BlameInfo{BlameParty::Annotation, "", "compile"}));
                }
            } else {
                synthesize_flat(flat, pool, inner_id, flat.get(inner_id));
            }
        } else {
            synthesize_flat(flat, pool, inner_id, flat.get(inner_id));
        }
    } else if (v.tag == NodeTag::Set) {
        // (set! var value): synthesize the value, unify with var's type
        if (v.children.size() >= 1 && v.child(0) != NULL_NODE) {
            auto val_id = v.child(0);
            auto val_type = synthesize_flat(flat, pool, val_id, flat.get(val_id));
            // Look up variable type from env
            auto var_name = std::string(pool.resolve(v.sym_id));
            auto var_type = env_.lookup(var_name);
            if (var_type.valid()) {
                // Issue #3516: mirror synthesize_flat Set — stamp TypeError
                // when unify fails. maybe_report skips Dynamic/var/Linear
                // so dropping the return left check-mode set! silent.
                if (!cs_.consistent_unify(val_type, var_type))
                    flat.set_node_error(id, static_cast<std::uint8_t>(ErrorKind::TypeError));
                maybe_report_ground_inconsistency(val_type, var_type);
                // Issue #3408: assignment hygiene — clear stale
                // refinements of the assigned name (I4 «过期窄化
                // 仍能用» after set!). invalidate predicate memo +
                // drop occurrence goals whose var field matches
                // the old binding + mark_touched_on_delta. Reuse
                // existing counters (predicate_memo_selective_invalidate_total
                // + occurrence_goal_stale_drop_total). Do NOT
                // env_.bind over a concrete non-Dyn binding
                // (would widen Int to String); only rebind when
                // old binding is Dynamic or TYPE_VAR so later
                // uses see the assignment.
                invalidate_predicate_memo_for_var_names({var_name});
                cs_.drop_occurrence_goals_for_var_type(var_type);
                cs_.mark_touched_on_delta(var_type, /*occurrence_narrow=*/false);
            }
            // Also unify with expected context
            cs_.consistent_unify(val_type, expected);
            maybe_report_ground_inconsistency(val_type, expected);
        }
    } else if (v.tag == NodeTag::Define) {
        // Issue #3698: (define name value) — check the value against a
        // TypeAnnotation / surrounding expected when a sig exists.
        // Define itself returns Void; do not unify the Define node with
        // expected. Soft unannotated: synthesize-only.
        if (v.children.size() >= 1 && v.child(0) != NULL_NODE) {
            auto val_id = v.child(0);
            auto def_name = pool.resolve(v.sym_id);
            // Issue #5279: check-mode must pre-bind too. A rebind that
            // reaches check_flat otherwise types the recursive call as
            // unbound and returns Any.
            TypeId rec_fwd{};
            const bool rec_fn = !def_name.empty() && flat.get(val_id).tag == NodeTag::Lambda;
            const bool explicit_sig =
                v.sym_id != INVALID_SYM && has_preceding_type_signature(flat, id, v.sym_id);
            TypeId declared_sig{};
            if (!def_name.empty() && explicit_sig) {
                auto pre = env_.lookup(std::string(def_name));
                if (pre.valid() && reg_.func_of(cs_.find(pre)) != nullptr)
                    declared_sig = cs_.find(pre);
            }
            if (rec_fn) {
                rec_fwd = declared_sig.valid() ? declared_sig
                                               : annotated_lambda_forward_type(
                                                     cs_, env_, reg_, flat, pool, flat.get(val_id));
                if (!rec_fwd.valid())
                    rec_fwd = cs_.fresh_var();
                env_.bind(std::string(def_name), rec_fwd);
            }
            TypeId val_expected = annotation_type(flat, pool, val_id, true);
            if (!val_expected.valid())
                val_expected = declared_sig;
            if (!val_expected.valid() && expected.valid() && expected != reg_.void_type())
                val_expected = expected;
            TypeId val_type;
            if (val_expected.valid()) {
                check_flat(flat, pool, val_id, val_expected);
                val_type = val_expected;
                if (auto cached = synthesize_flat_try_cache(flat, val_id))
                    val_type = *cached;
            } else {
                val_type = synthesize_flat(flat, pool, val_id, flat.get(val_id));
            }
            if (rec_fn)
                // Issue #5937: same exact forward binding as the
                // synthesize path — no composite CONSISTENT delta.
                (void)cs_.unify(rec_fwd, val_type);
            if (def_name.size() > 0) {
                auto norm = cs_.normalize(val_type);
                if (is_syntactic_value(v.child(0), flat)) {
                    for (auto& fv : reg_.free_vars(norm)) {
                        cs_.mark_let_poly_dirty(fv);
                        norm = reg_.register_forall(fv, norm);
                    }
                }
                env_.bind(std::string(def_name), norm);
            }
        }
    } else {
        // Issue #3044: remaining tags (literals, Linear, SV, …) go through
        // synthesize_flat. Uncovered / future tags hit the default: gate
        // (TypeError under Production; Warning under Soft). No extra load
        // on the covered quiet path.
        TypeId inferred = synthesize_flat(flat, pool, id, v);
        if (!cs_.consistent_unify(inferred, expected)) {
            if (is_coercible(inferred, expected)) {
                auto msg = "coercion from " + diagnostic_type_name(reg_, cs_, inferred) + " to " +
                           diagnostic_type_name(reg_, cs_, expected);
                diag_.report(Diagnostic(ErrorKind::Note, std::move(msg), cur_loc_));
                // ── Gradual Typing: deferred CoercionNode (Issue #116) ──
                auto type_tag = type_tag_for_coercion(expected, &reg_);
                auto src_v = flat.get(id);
                auto parent_id = flat.parent_of(id);
                if (parent_id != aura::ast::NULL_NODE) {
                    auto parent_v = flat.get(parent_id);
                    for (std::size_t ci = 0; ci < parent_v.children.size(); ++ci) {
                        if (parent_v.child(static_cast<std::uint32_t>(ci)) == id) {
                            add_deferred_coercion(flat, parent_id, static_cast<std::uint32_t>(ci),
                                                  id, type_tag, expected.index, src_v.line,
                                                  src_v.col, cs_.active_mutation_id(),
                                                  last_predicate_cond_id_, last_if_narrowing_);
                            break;
                        }
                    }
                } else {
                    // No parent (top-level expression). Record with
                    // parent_id = NULL_NODE; the apply pass will
                    // create the CoercionNode but won't rewrite
                    // any parent slot.
                    add_deferred_coercion(flat, aura::ast::NULL_NODE, 0, id, type_tag,
                                          expected.index, src_v.line, src_v.col,
                                          cs_.active_mutation_id(), last_predicate_cond_id_,
                                          last_if_narrowing_);
                }
            } else {
                auto msg = "type mismatch: expected " + diagnostic_type_name(reg_, cs_, expected) +
                           ", got " + diagnostic_type_name(reg_, cs_, inferred);
                diag_.report(Diagnostic(ErrorKind::TypeError, std::move(msg), cur_loc_)
                                 .with_blame(BlameInfo{BlameParty::Annotation, "", "compile"}));
            }
        } else {
            // Issue #2992: unify succeeded (incl. ground fallback).
            maybe_report_ground_inconsistency(inferred, expected);
            if (inferred == reg_.dynamic_type() && expected != reg_.dynamic_type()) {
                // Issue #691: skip coercion when env narrowing already matches expected.
                bool narrowed_satisfies = false;
                if (last_if_narrowing_ != 0 && v.tag == NodeTag::Variable) {
                    auto var_ty = env_.lookup(std::string(pool.resolve(v.sym_id)));
                    if (var_ty.valid()) {
                        auto norm = cs_.normalize(var_ty);
                        if (norm.index == expected.index || cs_.consistent_unify(norm, expected)) {
                            narrowed_satisfies = true;
                            if (cs_.metrics_) {
                                auto* m = static_cast<struct CompilerMetrics*>(cs_.metrics_);
                                m->coercion_post_narrow_elim_opportunities_total.fetch_add(
                                    1, std::memory_order_relaxed);
                                m->coercion_cast_elim_from_narrow_total.fetch_add(
                                    1, std::memory_order_relaxed);
                                m->dead_coercion_elision_evidence_hits_total.fetch_add(
                                    1, std::memory_order_relaxed);
                                m->dead_coercion_elision_narrowing_stable_paths_total.fetch_add(
                                    1, std::memory_order_relaxed);
                                if (last_predicate_cond_id_ != 0 && !flat.all_mutations().empty()) {
                                    m->coercion_narrow_blame_chain_hits_total.fetch_add(
                                        1, std::memory_order_relaxed);
                                }
                            }
                        }
                    }
                }
                if (!narrowed_satisfies) {
                    // Dynamic → Static boundary: consistent_unify succeeded because
                    // DYNAMIC is consistent with everything, but we need a runtime
                    // check at the boundary. Deferred CoercionNode (Issue #116).
                    auto type_tag = type_tag_for_coercion(expected, &reg_);
                    auto src_v = flat.get(id);
                    auto parent_id = flat.parent_of(id);
                    if (parent_id != aura::ast::NULL_NODE) {
                        auto parent_v = flat.get(parent_id);
                        for (std::size_t ci = 0; ci < parent_v.children.size(); ++ci) {
                            if (parent_v.child(static_cast<std::uint32_t>(ci)) == id) {
                                add_deferred_coercion(
                                    flat, parent_id, static_cast<std::uint32_t>(ci), id, type_tag,
                                    expected.index, src_v.line, src_v.col, cs_.active_mutation_id(),
                                    last_predicate_cond_id_, last_if_narrowing_);
                                break;
                            }
                        }
                    } else {
                        add_deferred_coercion(flat, aura::ast::NULL_NODE, 0, id, type_tag,
                                              expected.index, src_v.line, src_v.col,
                                              cs_.active_mutation_id(), last_predicate_cond_id_,
                                              last_if_narrowing_);
                    }
                }
            }
        }
    }
}
void InferenceEngine::check_flat_if(FlatAST& flat, StringPool& pool, NodeId id, NodeView v,
                                    TypeId expected) {
    // If in check mode: check condition is Bool, check both branches
    // against expected, and unify them.
    // Issue #283: also run analyze_predicate_flat on the
    // condition so that the then-branch can see the
    // narrowed type. This makes check-mode produce the
    // same diagnostic precision as synthesize-mode for
    // Occurrence Typing predicates.
    if (v.children.size() < 2)
        return;
    auto cond_id = v.child(0);
    auto then_id = v.child(1);
    // Issue #5056: truthiness position — any condition type is usable
    // (only #f is false at runtime). Do not unify with Bool here: gradual
    // Any from (and …) / (or …) is not a bool-typed value.
    (void)synthesize_flat(flat, pool, cond_id, flat.get(cond_id));
    // Issue #283: extract Occurrence Typing narrowing on the
    // condition. Mirrors the synthesize_flat_if path
    // (line ~2493) but in check-mode we only APPLY the
    // narrowing; we don't recompute via synthesize. The
    // expected-type check below is what enforces the
    // contract; the narrowing just gives the checker more
    // information about the then-branch.
    //
    // Issue #283 follow-up #5: opt-out flag. When
    // bidirectional_mode_ is false, skip the narrowing
    // application and fall through to the uniform check
    // (preserves legacy behavior). Default true.
    check_flat_if_narrowing(flat, pool, id, v, expected, cond_id, then_id);
}
void InferenceEngine::check_flat_if_narrowing(FlatAST& flat, StringPool& pool, NodeId id,
                                              NodeView v, TypeId expected, NodeId cond_id,
                                              NodeId then_id) {
    if (!bidirectional_mode_) {
        // Opt-out: no narrowing application.
        check_flat(flat, pool, then_id, expected);
        if (v.children.size() >= 3 && v.child(2) != NULL_NODE)
            check_flat(flat, pool, v.child(2), expected);
    } else {
        // Issue #627: shared predicate memo/epoch + narrow_evidence
        // (force re-analyze on dirty predicate nodes).
        const auto pred = resolve_if_predicate_occurrence(flat, pool, id, cond_id,
                                                          /*check_mode=*/true);
        auto occ = pred.occ;
        if (occ && !occ->is_negation) {
            // Issue #2348 AC2: GuardShape / predicate-shaped If under
            // bidirectional_mode — refined types flow into then-branch
            // (aligns with synthesize-side occurrence + selective renarrow).
            if (metrics_) {
                static_cast<struct CompilerMetrics*>(metrics_)
                    ->bidirectional_guardshape_check_total.fetch_add(1, std::memory_order_relaxed);
            } else if (cs_.metrics_) {
                static_cast<struct CompilerMetrics*>(cs_.metrics_)
                    ->bidirectional_guardshape_check_total.fetch_add(1, std::memory_order_relaxed);
            }
            // Then-branch: variable has refined type
            env_.push_scope();
            ownership_env_.push_scope();
            if (env_.is_bound(occ->var_name))
                env_.bind(occ->var_name, occ->refined_type);
            // Linear ownership: narrowed bindings are Owned
            // (the predicate guarantees presence; use is
            // permitted). This mirrors the original-type
            // default of `Owned` for unknown vars.
            ownership_env_.mark(occ->var_name, OwnershipState::Owned);
            // Issue #283 follow-up #3: also capture provenance
            // in check-mode. This mirrors the synthesize_flat_if
            // capture so (query :provenance-of var) works
            // whether the workspace was last typechecked via
            // synthesize or check. The capture_epoch is the
            // current inference engine's epoch.
            {
                std::string refined_str;
                if (occ->refined_type.index != 0) {
                    auto n = reg_.name_of(occ->refined_type);
                    if (!n.empty())
                        refined_str = std::string(n);
                }
                std::string pred_src = "(...)";
                if (cond_id < flat.size()) {
                    auto cn = flat.get(cond_id);
                    if (cn.tag == NodeTag::Call && !cn.children.empty()) {
                        auto fn = flat.get(cn.child(0));
                        if (fn.tag == NodeTag::Variable) {
                            pred_src = std::string(pool.resolve(fn.sym_id));
                            if (cn.children.size() >= 2) {
                                auto arg = flat.get(cn.child(1));
                                if (arg.tag == NodeTag::Variable)
                                    pred_src += " " + std::string(pool.resolve(arg.sym_id));
                            }
                        }
                    }
                }
                NarrowingRecord rec;
                rec.var_name = occ->var_name;
                rec.predicate_src = pred_src;
                rec.refined_type_str = refined_str;
                rec.if_node = id; // check_flat's id param
                rec.cond_node = cond_id;
                rec.is_negation = false;
                rec.narrow_evidence = last_if_narrowing_;
                rec.capture_epoch = cache_epoch_;
                flat.record_narrowing(std::move(rec));
            }
            if (subtree_has_linear_ops(flat, then_id)) {
                ownership_env_.mark_ownership_dirty(occ->var_name);
                bump_linear_occurrence_predicate_safe(cs_.metrics_);
            }
            check_flat(flat, pool, then_id, expected);
            ownership_env_.pop_scope();
            env_.pop_scope();
        } else if (occ && occ->is_negation) {
            // Negation: else-branch gets the refinement.
            env_.push_scope();
            ownership_env_.push_scope();
            if (env_.is_bound(occ->var_name))
                env_.bind(occ->var_name, occ->refined_type);
            ownership_env_.mark(occ->var_name, OwnershipState::Owned);
            // Issue #283 follow-up #3: capture provenance for
            // the negation case (else-branch gets refinement).
            {
                std::string refined_str;
                if (occ->refined_type.index != 0) {
                    auto n = reg_.name_of(occ->refined_type);
                    if (!n.empty())
                        refined_str = std::string(n);
                }
                NarrowingRecord rec;
                rec.var_name = occ->var_name;
                rec.predicate_src = "(not (...))";
                rec.refined_type_str = refined_str;
                rec.if_node = id;
                rec.cond_node = cond_id;
                rec.is_negation = true;
                rec.narrow_evidence = 0;
                rec.capture_epoch = cache_epoch_;
                flat.record_narrowing(std::move(rec));
            }
            if (v.children.size() >= 3 && v.child(2) != NULL_NODE) {
                if (subtree_has_linear_ops(flat, v.child(2))) {
                    ownership_env_.mark_ownership_dirty(occ->var_name);
                    bump_linear_occurrence_predicate_safe(cs_.metrics_);
                }
                check_flat(flat, pool, v.child(2), expected);
            }
            ownership_env_.pop_scope();
            env_.pop_scope();
            // Then-branch: no refinement
            check_flat(flat, pool, then_id, expected);
        } else {
            // No narrowing predicate — fall back to original
            // uniform check.
            check_flat(flat, pool, then_id, expected);
            if (v.children.size() >= 3 && v.child(2) != NULL_NODE)
                check_flat(flat, pool, v.child(2), expected);
        }
    } // end bidirectional_mode_ opt-out
}
// Issue #2348: bidirectional check-mode for desugared ADT match.
// Layout: (let ((__match_tmp subject)) if-chain-of-clauses) with
// MatchClauseInfo on the Let. When bidirectional_mode_ is false, fall
// back to synthesize-only (AC3 — zero regression for hosts that disable).
// When on: validate used constructors against subject ADT, check clause
// bodies (if-chain) under expected, retain selective/Full exhaustiveness.
void InferenceEngine::check_flat_match(FlatAST& flat, StringPool& pool, NodeId id, NodeView v,
                                       TypeId expected) {
    // AC3: opt-out → prior synthesize-only (no pattern membership gate,
    // no match-check counters). Body still unified with expected via
    // synthesize + consistent_unify so annotation contracts do not
    // silently disappear when hosts disable bidirectional.
    if (!bidirectional_mode_) {
        env_.push_scope();
        ownership_env_.push_scope();
        TypeId val_type = reg_.void_type();
        if (!v.children.empty() && v.child(0) != NULL_NODE)
            val_type = synthesize_flat(flat, pool, v.child(0), flat.get(v.child(0)));
        env_.bind("__match_tmp", val_type);
        TypeId body_type = reg_.void_type();
        if (v.children.size() >= 2 && v.child(1) != NULL_NODE)
            body_type = synthesize_flat(flat, pool, v.child(1), flat.get(v.child(1)));
        if (!cs_.consistent_unify(body_type, expected) && !is_coercible(body_type, expected)) {
            auto msg = "match result type mismatch: expected " +
                       diagnostic_type_name(reg_, cs_, expected) + ", got " +
                       diagnostic_type_name(reg_, cs_, body_type);
            diag_.report(Diagnostic(ErrorKind::TypeError, std::move(msg), cur_loc_)
                             .with_blame(BlameInfo{BlameParty::Annotation, "", "compile"}));
        }
        ownership_env_.pop_scope();
        env_.pop_scope();
        return;
    }
    if (metrics_) {
        static_cast<struct CompilerMetrics*>(metrics_)->bidirectional_match_check_total.fetch_add(
            1, std::memory_order_relaxed);
    } else if (cs_.metrics_) {
        static_cast<struct CompilerMetrics*>(cs_.metrics_)
            ->bidirectional_match_check_total.fetch_add(1, std::memory_order_relaxed);
    }
    env_.push_scope();
    ownership_env_.push_scope();
    // 1. Subject type (synthesize; env-narrowed if Variable under occurrence).
    TypeId subject_type = reg_.void_type();
    if (!v.children.empty() && v.child(0) != NULL_NODE) {
        const auto val_id = v.child(0);
        subject_type = synthesize_flat(flat, pool, val_id, flat.get(val_id));
        auto val_v = flat.get(val_id);
        if (val_v.tag == NodeTag::Variable && val_v.sym_id != INVALID_SYM) {
            auto var_name = std::string(pool.resolve(val_v.sym_id));
            if (env_.is_bound(var_name)) {
                auto env_type = env_.lookup(var_name);
                if (reg_.tag_of(env_type) != TypeTag::TYPE_VAR)
                    subject_type = env_type;
            }
        }
    }
    auto subject_norm = cs_.normalize(subject_type);
    if (reg_.tag_of(subject_norm) == TypeTag::FUNC) {
        if (auto* f = reg_.func_of(subject_norm))
            subject_norm = f->ret;
    }
    env_.bind("__match_tmp", subject_norm);
    // 2. Pattern membership / ctor arity vs subject ADT (AC1.1).
    const auto* ctors = reg_.get_adt_constructors(subject_norm);
    bool refined = ctors != nullptr && !ctors->empty();
    if (auto* minfo = flat.get_match_info(id)) {
        MatchClauseInfo updated = *minfo;
        updated.subject_type_id = subject_norm.index;
        updated.exhaustiveness_checked = true;
        // Validate used constructors against ADT list when known.
        if (ctors) {
            auto check_ctor = [&](SymId sid) {
                auto cname = std::string(pool.resolve(sid));
                if (std::find(ctors->begin(), ctors->end(), cname) == ctors->end()) {
                    // Not a registered ctor of this ADT — may be a candidate
                    // var binding; only hard-fail for used_constructors.
                    return false;
                }
                // Arity: look up constructor type in env when bound.
                if (env_.is_bound(cname)) {
                    TypeId ctor_ty = env_.lookup(cname);
                    // Unwrap Forall shells.
                    while (reg_.tag_of(ctor_ty) == TypeTag::FORALL) {
                        if (auto* fa = reg_.forall_of(ctor_ty))
                            ctor_ty = fa->body;
                        else
                            break;
                    }
                    // Func arity is informational for zero-arg / multi-arg
                    // ctors; field types already live on the ctor FuncType
                    // from define-type registration. Mismatch vs pattern
                    // shape is enforced at runtime by the desugared
                    // pair?/null? chain; here we only require the ctor
                    // type is Func (or nullary → Func {}).
                    (void)reg_.func_of(ctor_ty);
                }
                return true;
            };
            for (auto sid : minfo->used_constructors) {
                if (!check_ctor(sid)) {
                    auto cname = std::string(pool.resolve(sid));
                    auto msg = "match pattern constructor '" + cname +
                               "' is not a constructor of " +
                               diagnostic_type_name(reg_, cs_, subject_norm);
                    const auto kind = strict_ ? ErrorKind::TypeError : ErrorKind::Warning;
                    diag_.report(Diagnostic(kind, std::move(msg), cur_loc_)
                                     .with_suggestion("use a constructor of " +
                                                      std::string(reg_.name_of(subject_norm))));
                }
            }
            // Candidate bare-ids that resolve as ADT ctors count as refined.
            for (auto sid : minfo->candidate_constructors) {
                auto cname = std::string(pool.resolve(sid));
                if (std::find(ctors->begin(), ctors->end(), cname) != ctors->end())
                    refined = true;
            }
        }
        flat.set_match_info(id, std::move(updated));
    }
    if (refined) {
        if (metrics_) {
            static_cast<struct CompilerMetrics*>(metrics_)
                ->bidirectional_match_refined_total.fetch_add(1, std::memory_order_relaxed);
        } else if (cs_.metrics_) {
            static_cast<struct CompilerMetrics*>(cs_.metrics_)
                ->bidirectional_match_refined_total.fetch_add(1, std::memory_order_relaxed);
        }
    }
    // 3. Exhaustiveness (shared with synthesize_flat_let / #2288 selective).
    if (cs_.metrics_) {
        auto* m = static_cast<struct CompilerMetrics*>(cs_.metrics_);
        m->match_subject_total.fetch_add(1, std::memory_order_relaxed);
    }
    auto exh = check_match_exhaustiveness(flat, pool, reg_, id);
    if (exh.subject_type_name.empty() && subject_norm.valid())
        exh.subject_type_name = std::string(reg_.name_of(subject_norm));
    if (cs_.metrics_ && exh.checked) {
        auto* m = static_cast<struct CompilerMetrics*>(cs_.metrics_);
        m->adt_exhaustiveness_checked_total.fetch_add(1, std::memory_order_relaxed);
    }
    // Issue #3769: via_dynamic is unproven on check_flat_match (same
    // predicate as post-mutate walk / synthesize_flat_let). Soft Warning.
    const bool unproven = exh.via_dynamic || (!exh.exhaustive && !exh.missing_constructors.empty());
    if (unproven) {
        if (cs_.metrics_) {
            auto* m = static_cast<struct CompilerMetrics*>(cs_.metrics_);
            m->adt_non_exhaustive_caught_total.fetch_add(1, std::memory_order_relaxed);
            m->non_exhaustive_match_diagnostics_total.fetch_add(1, std::memory_order_relaxed);
        }
        auto msg = format_match_exhaustiveness_message(exh);
        if (msg.empty())
            msg = "match: exhaustiveness unproven (Dynamic subject)";
        const bool hard = strict_ || aura::compiler::typed_audit::production_defaults_active();
        const auto kind = hard ? ErrorKind::TypeError : ErrorKind::Warning;
        if (exh.via_dynamic && exh.missing_constructors.empty()) {
            diag_.report(Diagnostic(kind, std::move(msg), cur_loc_));
        } else if (exh.missing_constructors.size() == 1) {
            diag_.report(Diagnostic(kind, msg, cur_loc_)
                             .with_suggestion("add clause for '" + exh.missing_constructors[0] +
                                              "' pattern"));
        } else {
            std::string suggest = "add clauses for ";
            for (std::size_t mi = 0; mi < exh.missing_constructors.size(); ++mi) {
                if (mi > 0)
                    suggest += ", ";
                suggest += "'" + exh.missing_constructors[mi] + "'";
            }
            diag_.report(Diagnostic(kind, msg, cur_loc_).with_suggestion(suggest));
        }
    }
    // 4. Clause bodies (if-chain) checked under expected (AC1.2).
    // Nested IfExpr uses check_flat_if → occurrence narrowing for GuardShape.
    if (v.children.size() >= 2 && v.child(1) != NULL_NODE)
        check_flat(flat, pool, v.child(1), expected);
    ownership_env_.pop_scope();
    env_.pop_scope();
}
void InferenceEngine::check_flat_call(FlatAST& flat, StringPool& pool, NodeView v,
                                      TypeId expected) {
    // Issue #1420 AC3: bump entry counter for
    // (compile:bidirectional-stats) observability.
    if (metrics_) {
        static_cast<struct CompilerMetrics*>(metrics_)
            ->compile_bidirectional_check_call_total.fetch_add(1, std::memory_order_relaxed);
    }
    // Synthesize the call's type normally, then check against expected
    TypeId inferred = synthesize_flat_call(flat, pool, v);
    if (!cs_.consistent_unify(inferred, expected)) {
        if (is_coercible(inferred, expected)) {
            if (metrics_) {
                static_cast<struct CompilerMetrics*>(metrics_)
                    ->compile_bidirectional_coercion_deferred_total.fetch_add(
                        1, std::memory_order_relaxed);
            }
            auto msg = "call return type: coercion from " +
                       diagnostic_type_name(reg_, cs_, inferred) + " to " +
                       diagnostic_type_name(reg_, cs_, expected);
            // ── Gradual Typing: deferred CoercionNode (Issue #116) ──
            auto type_tag = type_tag_for_coercion(expected, &reg_);
            auto parent_id = flat.parent_of(v.id);
            if (parent_id != aura::ast::NULL_NODE) {
                auto parent_v = flat.get(parent_id);
                for (std::size_t ci = 0; ci < parent_v.children.size(); ++ci) {
                    if (parent_v.child(static_cast<std::uint32_t>(ci)) == v.id) {
                        add_deferred_coercion(flat, parent_id, static_cast<std::uint32_t>(ci), v.id,
                                              type_tag, expected.index, v.line, v.col,
                                              cs_.active_mutation_id(), last_predicate_cond_id_,
                                              last_if_narrowing_);
                        break;
                    }
                }
            } else {
                add_deferred_coercion(flat, aura::ast::NULL_NODE, 0, v.id, type_tag, expected.index,
                                      v.line, v.col, cs_.active_mutation_id(),
                                      last_predicate_cond_id_, last_if_narrowing_);
            }
        } else {
            if (metrics_) {
                static_cast<struct CompilerMetrics*>(metrics_)
                    ->compile_bidirectional_annotation_fail_total.fetch_add(
                        1, std::memory_order_relaxed);
            }
            auto msg = "call return type mismatch: expected " +
                       diagnostic_type_name(reg_, cs_, expected) + ", got " +
                       diagnostic_type_name(reg_, cs_, inferred) + " — blame: caller";
            diag_.report(Diagnostic(ErrorKind::TypeError, std::move(msg), cur_loc_)
                             .with_blame(BlameInfo{BlameParty::Caller, "", "compile"}));
        }
    } else {
        maybe_report_ground_inconsistency(inferred, expected);
        if (metrics_) {
            static_cast<struct CompilerMetrics*>(metrics_)
                ->compile_bidirectional_annotation_pass_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
        }
    }
}
void InferenceEngine::check_flat_lambda(FlatAST& flat, StringPool& pool, NodeView v,
                                        TypeId expected) {
    auto* f_ty = reg_.func_of(expected);
    if (!f_ty) {
        diag_.report(Diagnostic(ErrorKind::TypeError,
                                "expected a function type but got " +
                                    diagnostic_type_name(reg_, cs_, expected),
                                cur_loc_)
                         .with_blame(BlameInfo{BlameParty::Annotation, "", "compile"})
                         .with_suggestion("the context annotation does not match a function; check "
                                          "the type annotation or the binding site"));
        return;
    }
    if (f_ty->args.size() != v.params.size()) {
        diag_.report(Diagnostic(ErrorKind::ArityMismatch,
                                "lambda expects " + std::to_string(v.params.size()) +
                                    " parameters but context provides " +
                                    std::to_string(f_ty->args.size()),
                                cur_loc_));
        return;
    }
    env_.push_scope();
    for (std::size_t i = 0; i < v.params.size(); ++i) {
        std::string pname(pool.resolve(v.params[i]));
        env_.bind(pname, f_ty->args[i]);
    }
    if (!v.children.empty() && v.child(0) != NULL_NODE)
        check_flat(flat, pool, v.child(0), f_ty->ret);
    env_.pop_scope();
}
// ═══════════════════════════════════════════════════════════
// TypeChecker — Public API
// ═══════════════════════════════════════════════════════════
void TypeChecker::inject_type_sigs(
    const std::unordered_map<std::string, std::string, aura::core::TransparentStringHash,
                             std::equal_to<>>& sigs,
    const std::unordered_map<std::string, std::string, aura::core::TransparentStringHash,
                             std::equal_to<>>& module_src) {
    // Issue #5533: the map is about to change. Drop the shared env base.
    declared_sig_base_ = {};
    auto lookup = [&](const std::string& name) -> TypeId {
        if (name == "Int")
            return types.int_type();
        if (name == "Bool")
            return types.bool_type();
        if (name == "String")
            return types.string_type();
        if (name == "Float")
            return types.lookup_type("Float");
        if (name == "Void")
            return types.void_type();
        if (name == "Any" || name == "Dyn")
            return types.dynamic_type();
        return types.dynamic_type();
    };
    // Issue #5945: full type-expression parser for v2 .aura-type
    // signatures, sharing the canonical syntax generated by
    // generate-type-sigs. Unresolved names degrade to Any (gradual).
    auto parse_full_type = [&](std::string_view text) -> TypeId {
        std::unordered_map<std::string, TypeId> vars;
        std::size_t pos = 0;
        std::function<TypeId()> parse = [&]() -> TypeId {
            auto skip_ws = [&] {
                while (pos < text.size() && text[pos] == ' ')
                    ++pos;
            };
            skip_ws();
            if (pos >= text.size())
                return types.dynamic_type();
            if (text[pos] != '(') {
                const std::size_t b = pos;
                while (pos < text.size() && text[pos] != ' ' && text[pos] != '(' &&
                       text[pos] != ')')
                    ++pos;
                const std::string atom(text.substr(b, pos - b));
                if (auto it = vars.find(atom); it != vars.end())
                    return it->second;
                auto t = lookup(atom);
                if (t != types.dynamic_type())
                    return t;
                auto reg = types.lookup_type(atom);
                if (reg.valid())
                    return reg;
                if (!atom.empty() && atom[0] >= 'a' && atom[0] <= 'z') {
                    auto v = types.make_var(atom);
                    vars[atom] = v;
                    return v;
                }
                return types.dynamic_type();
            }
            ++pos; // '('
            skip_ws();
            const std::size_t hb = pos;
            while (pos < text.size() && text[pos] != ' ' && text[pos] != '(' && text[pos] != ')')
                ++pos;
            const std::string head(text.substr(hb, pos - hb));
            if (head == "forall") {
                skip_ws();
                const std::size_t vb = pos;
                while (pos < text.size() && text[pos] != ' ' && text[pos] != '(' &&
                       text[pos] != ')')
                    ++pos;
                const std::string vname(text.substr(vb, pos - vb));
                auto v = types.make_var(vname);
                vars[vname] = v;
                auto body = parse();
                skip_ws();
                if (pos < text.size() && text[pos] == ')')
                    ++pos;
                return types.register_forall(v, body);
            }
            std::vector<TypeId> args;
            while (true) {
                skip_ws();
                if (pos >= text.size())
                    break;
                if (text[pos] == ')') {
                    ++pos;
                    break;
                }
                args.push_back(parse());
            }
            if (head == "->") {
                if (args.empty())
                    return types.dynamic_type();
                auto ret = args.back();
                args.pop_back();
                return types.register_func(std::move(args), ret);
            }
            if (head == "List") {
                if (args.size() != 1)
                    return types.dynamic_type();
                return types.register_func({args[0]}, types.dynamic_type());
            }
            if (head == "Vector") {
                auto t = types.register_type(
                    aura::core::TypeTag::VECTOR,
                    "Vector<" + std::string(args.empty() ? "Any" : types.format_type(args[0])) +
                        ">");
                return t;
            }
            if (head == "Hash") {
                auto t = types.register_type(aura::core::TypeTag::HASH, "Hash<Any,Any>");
                return t;
            }
            if (head == "Pair") {
                if (args.size() != 2)
                    return types.dynamic_type();
                return types.register_func({args[0]}, args[1]);
            }
            if (head == "Linear") {
                return args.empty() ? types.dynamic_type() : types.register_linear(args[0]);
            }
            if (head == "Variant") {
                aura::core::VariantType vt;
                std::vector<std::string> names;
                for (std::size_t vi = 0; vi < args.size(); ++vi) {
                    // Variant fields are parsed as function args; recover
                    // the constructor name from the source instead when
                    // possible. Fall back to a numbered constructor.
                    names.push_back("Ctor" + std::to_string(vi));
                    vt.variants.push_back({names.back(), {args[vi]}});
                }
                auto t = types.register_variant(std::move(vt));
                if (!names.empty())
                    types.register_adt_constructors(t, names);
                return t;
            }
            return types.dynamic_type();
        };
        return parse();
    };
    for (auto& [name, sig] : sigs) {
        auto pipe = sig.find('|');
        if (pipe == std::string::npos) {
            auto tid = parse_full_type(sig);
            if (!tid.valid())
                tid = types.dynamic_type();
            type_sigs_[name] = tid;
            auto mod_it = module_src.find(name);
            if (mod_it != module_src.end() && !mod_it->second.empty())
                type_module_src_[name] = mod_it->second;
            continue;
        }
        std::vector<TypeId> param_types;
        // Issue #2578 / Aether H6: trailing "..." token marks dotted-rest
        // (FuncType.variadic). E.g. "Any Any Any ...|Any" → 3 args, min 2.
        bool variadic = false;
        std::istringstream iss(sig.substr(0, pipe));
        std::string tok;
        while (iss >> tok) {
            if (tok == "...") {
                variadic = true;
                continue;
            }
            param_types.push_back(lookup(tok));
        }
        auto tid = types.register_func_named(std::move(param_types), lookup(sig.substr(pipe + 1)),
                                             "__decl_" + name, variadic);
        // Record the name → TypeId mapping so InferenceEngine can
        // bind each declared name to the env, even if multiple names
        // share the same TypeId post-interning. (See #70 follow-up
        // interning + #77 regression: 312-5 / test_aura_type_multi_func.)
        type_sigs_[name] = tid;
        auto mod_it = module_src.find(name);
        if (mod_it != module_src.end() && !mod_it->second.empty()) {
            type_module_src_[name] = mod_it->second;
        }
    }
}
std::string TypeChecker::declared_type_module(const std::string& name) const {
    auto it = type_module_src_.find(name);
    if (it != type_module_src_.end())
        return it->second;
    return "";
}
TypeId TypeChecker::infer_flat(FlatAST& flat, StringPool& pool, NodeId node,
                               DiagnosticCollector& diag) {
    // Issue #1407 R1: ConstraintSolver engine-level cache.
    // The cache lives on the TypeChecker (persistent across
    // infer_flat calls). For each NodeId we store
    // {epoch, node-shape-hash, solve_result, inferred_type}.
    // On a SOLVED cache hit (same epoch, same shape), skip the
    // expensive type_check_flat_pure call entirely and
    // return the cached inferred_type. A non-SOLVED hit re-runs.
    // The fingerprint is
    // the AST node's type-relevant shape (tag + sym_id +
    // int_value + float_value + recursive child hashes,
    // bounded depth 8). If the AST under the NodeId
    // changed (mutation rewrote the body), the fingerprint
    // changes and we miss.
    //
    // Cost on hit: O(subtree) hash + O(1) lookup = sub-µs.
    // Cost on miss: full type_check_flat_pure + O(subtree)
    // hash for the cache_store.
    //
    // Conservative default: only consult the cache when
    // cache_epoch_ > 0 (i.e. the caller has set it at least
    // once). Before the first set_cache_epoch, the cache is
    // uninitialized and we'd risk returning stale types from
    // a previous TypeChecker instance.
    if (cache_epoch_ > 0 && node != aura::ast::NULL_NODE && node < flat.size()) {
        const uint64_t node_hash = hash_node_shape(flat, node, 0);
        SolveResult cached_result{};
        TypeId cached_type{};
        if (cs_cache_lookup(node, cache_epoch_, node_hash, cached_result, cached_type)) {
            // Issue #4408: only a SOLVED entry may skip type_check_flat_pure.
            // A CONFLICT / TIMEOUT hit must re-run so a fresh collector still
            // receives the diagnostic. Production TypeError is not stored
            // (below), so that same-epoch retry misses instead of returning
            // a type into an empty collector.
            // Issue #1528: surface cs_cache hits on CompilerMetrics.
            if (cached_result == SolveResult::SOLVED) {
                if (metrics_) {
                    static_cast<struct CompilerMetrics*>(metrics_)
                        ->solve_delta_cache_hit_total.fetch_add(1, std::memory_order_relaxed);
                }
                return cached_type;
            }
        }
    }
    // Issue #212 Phase 1d: route through the pure function.
    // The Wrap holds per-instance state (sigs, module_src,
    // strict, cache_epoch, stats accumulator) and passes them
    // to the pure function. The result struct bundles the
    // inferred type, deferred coercions, and per-call stats so
    // we don't need to call back into the engine.
    // Issue #4408: only diagnostics this call added count as a production
    // TypeError. A caller-supplied collector may already hold older ones.
    const std::size_t diag_before = diag.diagnostics().size();
    auto r = type_check_flat_pure(flat, pool, node, types, diag, type_sigs_, type_module_src_,
                                  strict_, cache_epoch_, metrics_, bidirectional_mode_,
                                  gradual_permissiveness_, registered_prim_probe_,
                                  registered_prim_ctx_, &host_visible_names_, &declared_sig_base_);
    // Issue #5321: the diagnostics of a full (non-mutation) check form the
    // pre-existing baseline the delta face is compared against.
    record_baseline_diagnostics(diag.diagnostics(), diag_before);
    stats_.cache_hits += r.cache_hits;
    stats_.cache_misses += r.cache_misses;
    stats_.stale_cache += r.stale_cache;
    stats_.gen_saved += r.gen_saved;
    // Issue #386: aggregate narrowing counters.
    stats_.narrowing_applied += r.narrowing_applied;
    stats_.narrowing_skipped += r.narrowing_skipped;
    stats_.narrowing_reanalyzed += r.narrowing_reanalyzed;
    // Issue #338: aggregate and/or precision.
    stats_.and_or_meet_uses += r.and_or_meet_uses;
    stats_.and_or_join_uses += r.and_or_join_uses;
    // Issue #434: aggregate dirty recovery.
    stats_.narrowing_dirty_recovery += r.narrowing_dirty_recovery;
    // Issue #390: aggregate schema cache.
    stats_.schema_cache_lookups += r.schema_cache_lookups;
    stats_.schema_cache_hits += r.schema_cache_hits;
    // Issue #281 / #340 / #1781 / #1872: predicate_memo_ stats.
    stats_.predicate_memo_hits += r.predicate_memo_hits;
    stats_.predicate_memo_misses += r.predicate_memo_misses;
    stats_.predicate_memo_evictions += r.predicate_memo_evictions;
    stats_.predicate_memo_partial_evictions += r.predicate_memo_partial_evictions;
    last_coercions_ = std::move(r.coercions);
    // Issue #3081: TypeChecker::infer_flat is typecheck-current's path —
    // copy engine authority so query:type never treats a TIMEOUT CS as truth.
    last_type_export_authoritative_ = r.type_export_authoritative;
    last_delta_solve_status_ = r.last_solve_status;
    // Issue #2514: sticky synth hard-fail for MutationBoundary authority.
    // Soft Warning does not set the flag; only production/strict hard.
    if (r.linear_synth_hard_fail) {
        last_linear_synth_hard_fail_ = true;
        last_linear_synth_violation_count_ += r.linear_synth_violation_count;
    }
    if (r.uncovered_bidirectional_tag_count > 0) {
        last_uncovered_bidirectional_tag_count_ += r.uncovered_bidirectional_tag_count;
        if (r.uncovered_bidirectional_tag_hard_fail)
            last_uncovered_bidirectional_tag_hard_fail_ = true;
    }
    // Issue #1407 R1 / #4408: cache a clean SOLVED outcome only.
    // TypeCheckResult.last_solve_status is the engine status. Do not
    // store CONFLICT / TIMEOUT as SOLVED, and do not store a production
    // TypeError (production_defaults or the hard face, same predicate
    // as #4107) as SOLVED. A same-epoch hit of either would return the
    // type into an empty collector and drop the diagnostic.
    bool production_type_error = false;
    if (aura::compiler::typed_audit::production_defaults_active() ||
        aura::compiler::typed_audit::production_hard_face_active()) {
        const auto reported = diag.diagnostics();
        for (std::size_t i = diag_before; i < reported.size(); ++i) {
            if (reported[i].kind == ErrorKind::TypeError) {
                production_type_error = true;
                break;
            }
        }
    }
    if (cache_epoch_ > 0 && node != aura::ast::NULL_NODE && node < flat.size() &&
        r.last_solve_status == SolveResult::SOLVED && !production_type_error) {
        const uint64_t node_hash = hash_node_shape(flat, node, 0);
        cs_cache_store(node, cache_epoch_, node_hash, SolveResult::SOLVED, r.inferred_type);
    }
    return r.inferred_type;
}
// Issue #212 Phase 1d: pure-function entry point for type
// checking. Mirrors the pattern of constant_fold_function /
// compute_kind / check_arity — takes all dependencies as
// parameters, returns a result struct, no member state.
TypeCheckResult type_check_flat_pure(
    FlatAST& flat, StringPool& pool, NodeId root, TypeRegistry& types, DiagnosticCollector& diag,
    const std::unordered_map<std::string, TypeId, aura::core::TransparentStringHash,
                             std::equal_to<>>& sigs,
    const std::unordered_map<std::string, std::string, aura::core::TransparentStringHash,
                             std::equal_to<>>& module_src,
    bool strict, std::uint64_t cache_epoch,
    void* metrics,                                // Issue #258: optional metrics pointer
    bool bidirectional_mode,                      // Issue #283 f/u #5
    GradualPermissiveness gradual_permissiveness, // Issue #2992
    bool (*registered_prim_probe)(const void* ctx, std::string_view name) noexcept,
    const void* registered_prim_ctx, const std::vector<std::string>* host_visible_names,
    DeclaredSigBase* sig_base) {
    TypeCheckResult result;
    TypeScratchScope scope(types, flat);
    InferenceEngine engine(scope.types(), diag);
    engine.set_registered_prim_probe(registered_prim_probe, registered_prim_ctx);
    if (host_visible_names)
        engine.set_host_visible_names(*host_visible_names);
    engine.apply_declared_sigs(module_src, sigs, sig_base);
    engine.set_strict(strict);                                 // Issue #79: plumb strict mode
    engine.set_gradual_permissiveness(gradual_permissiveness); // Issue #2992
    engine.set_cache_epoch(cache_epoch);                       // Issue #168
    // Issue #283 follow-up #5: plumb bidirectional_mode flag
    // from caller (default true to match post-#283 behavior).
    engine.set_bidirectional_mode(bidirectional_mode);
    // Issue #258: forward metrics so solve_delta timing
    // accumulates into CompilerMetrics::delta_solve_time_us.
    if (metrics)
        engine.set_metrics(metrics);
    result.inferred_type = engine.infer_flat(flat, pool, root);
    // Issue #280: capture the most recent IfExpr's narrowing
    // evidence bitmask. The lowering pass reads this to set
    // `narrow_evidence` on the corresponding Branch instruction.
    result.narrow_evidence = engine.last_narrowing_evidence();
    // Capture per-call stats (Issue #72) for the result.
    auto es = engine.stats();
    result.cache_hits = es.cache_hits;
    result.cache_misses = es.cache_misses;
    result.stale_cache = es.stale_cache;
    // Issue #412: plumb the gen_saved counter to the result
    // so the caller (TypeChecker::infer_flat) can accumulate
    // it into the lifetime total.
    result.gen_saved = es.gen_saved;
    // Issue #116: capture the engine's deferred coercions so
    // the caller can apply them after type checking returns.
    // The engine is short-lived (per call) so we move-out here
    // to avoid an extra copy.
    result.coercions = engine.take_coercions();
    // Issue #281 / #1872: predicate memo stats from this call.
    result.predicate_memo_hits = engine.predicate_memo_hits();
    result.predicate_memo_misses = engine.predicate_memo_misses();
    result.predicate_memo_evictions = engine.predicate_memo_evictions();
    result.predicate_memo_partial_evictions = engine.predicate_memo_partial_evictions();
    // Issue #386: narrowing observability
    // (per-call engine stats). The full #386 scope
    // wires narrowing into the let/if paths, this
    // slice ships the observability foundation
    // (counters for the application paths the
    // engine took).
    result.narrowing_applied = es.narrowing_applied;
    result.narrowing_skipped = es.narrowing_skipped;
    result.narrowing_reanalyzed = es.narrowing_reanalyzed;
    // Issue #338: and/or precision.
    result.and_or_meet_uses = es.and_or_meet_uses;
    result.and_or_join_uses = es.and_or_join_uses;
    // Issue #434: dirty recovery.
    result.narrowing_dirty_recovery = es.narrowing_dirty_recovery;
    // Issue #390: schema cache.
    result.schema_cache_lookups = es.schema_cache_lookups;
    result.schema_cache_hits = es.schema_cache_hits;
    // Issue #2514: plumb synth hard-fail out of short-lived engine.
    result.linear_synth_hard_fail = engine.linear_synth_hard_fail();
    result.linear_synth_violation_count = engine.linear_synth_violation_count();
    result.uncovered_bidirectional_tag_hard_fail = engine.uncovered_bidirectional_tag_hard_fail();
    result.uncovered_bidirectional_tag_count = engine.uncovered_bidirectional_tag_count();
    // Issue #3081: plumb Soft TIMEOUT / CONFLICT authority to TypeChecker.
    result.type_export_authoritative = engine.last_type_export_authoritative();
    result.last_solve_status = engine.last_solve_status();
    if (scope.active()) {
        scope.sink().set_normalizer([&engine](TypeId id) { return engine.normalize_for_sink(id); });
        result.inferred_type = scope.sink().map(result.inferred_type);
        scope.sink().rewrite_coercions(result.coercions);
        scope.commit();
    }
    return result;
}
// Issue #148 Phase 4b: actual per-node re-inference. We
// spin up a per-call InferenceEngine (the existing pattern
// from TypeChecker::infer_flat), iterate the affected set,
// and call the existing per-node InferenceEngine::infer_flat
// for each. The per-node path ALREADY has the cache check
// at the top of synthesize_flat ("if (!flat.is_dirty(id))
// return cached") — so clean-but-re-inferred nodes hit the
// cache, and dirty nodes re-synthesize + re-solve.
//
// The speedup vs full infer_flat comes from:
//   - NOT re-inferring nodes outside the affected set
//     (full infer_flat re-synthesizes the whole tree; we
//     scope the re-synthesis to the affected set).
//   - The engine is per-call here (not persistent across
//     calls) so the CS doesn't carry forward state — that
//     would require a re-usable engine + add_delta/solve_delta
//     plumbing, which is a future optimization.
//
// Returns the number of nodes that were re-inferred
// (i.e. NOT just cache hits). The IncrementalStats
// Issue #688 / #1458: collect linear-related binding names under
// affected nodes for post-mutate OwnershipEnv revalidate.
// Sources (defense in depth):
//   1. (let ((x (Linear e))) ...) syntactic wrapper
//   2. Move/Borrow/MutBorrow/Drop of a Variable (target name)
//   3. Let whose value type_id is non-zero and looks linear-stamped
//      (best-effort without TypeRegistry — type_id may be linear
//      after infer; zero is ignored)
static void collect_linear_bindings_under_nodes(
    const aura::ast::FlatAST& flat, const aura::ast::StringPool& pool,
    const std::vector<aura::ast::NodeId>& nodes,
    std::unordered_set<std::string, aura::core::TransparentStringHash, std::equal_to<>>& out) {
    // Issue #4682 step 5b: both discovery patterns need a Linear / Move /
    // Borrow / MutBorrow / Drop node, all counted by the #4598 live counter,
    // so with none live the walk cannot add a name. Skip the O(subtree) walk
    // (often the whole workspace via parent_id == root).
    if (!flat.has_linear_ops_live())
        return;
    auto walk = [&](this auto&& self, aura::ast::NodeId id) {
        if (id == aura::ast::NULL_NODE || id >= flat.size() || flat.is_free_slot(id))
            return;
        auto v = flat.get(id);
        // Pattern 1: syntactic Linear wrapper on Let value.
        if (v.tag == aura::ast::NodeTag::Let && v.sym_id != aura::ast::INVALID_SYM &&
            !v.children.empty() && v.child(0) != aura::ast::NULL_NODE) {
            const auto val = flat.get(v.child(0));
            bool is_lin = (val.tag == aura::ast::NodeTag::Linear);
            // Pattern 3: Let value already stamped with a type
            // (post-infer linear bindings often carry type_id).
            // We cannot know linearity without TypeRegistry here;
            // still track Lets that own Move targets below.
            if (is_lin) {
                auto name = std::string(pool.resolve(v.sym_id));
                if (!name.empty())
                    out.insert(name);
            }
        }
        // Pattern 2: ownership op targets.
        if ((v.tag == aura::ast::NodeTag::Move || v.tag == aura::ast::NodeTag::Borrow ||
             v.tag == aura::ast::NodeTag::MutBorrow || v.tag == aura::ast::NodeTag::Drop) &&
            !v.children.empty() && v.child(0) != aura::ast::NULL_NODE) {
            auto inner = flat.get(v.child(0));
            if (inner.tag == aura::ast::NodeTag::Variable &&
                inner.sym_id != aura::ast::INVALID_SYM) {
                auto name = std::string(pool.resolve(inner.sym_id));
                if (!name.empty())
                    out.insert(name);
            }
        }
        for (auto c : v.children) {
            if (c != aura::ast::NULL_NODE)
                self(c);
        }
    };
    for (auto id : nodes)
        walk(id);
}
// Issue #1458: public helper for mutate:rebind / set-body to
// discover linear bindings under a define/subtree root.
void discover_linear_bindings_in_subtree(
    const aura::ast::FlatAST& flat, const aura::ast::StringPool& pool, aura::ast::NodeId root,
    std::unordered_set<std::string, aura::core::TransparentStringHash, std::equal_to<>>& out) {
    if (root == aura::ast::NULL_NODE || root >= flat.size())
        return;
    collect_linear_bindings_under_nodes(flat, pool, {root}, out);
}
// (cache_hits/cache_misses) is updated as a side effect
// on `stats_`.
// Issue #4682 header batch: dense NodeId membership for infer_flat_partial's
// affected-cone dedupe sets (was unordered_set<NodeId> rebuilt per block).
// Same insert(x).second / count / find!=end surface; grows on demand.
namespace {
    struct DenseNodeSet4682 {
        std::vector<std::uint8_t> bits;
        struct InsertResult {
            bool second;
        };
        struct It {
            bool hit;
            bool operator!=(const It& o) const { return hit != o.hit; }
            bool operator==(const It& o) const { return hit == o.hit; }
        };
        explicit DenseNodeSet4682(std::size_t n)
            : bits(n, 0) {}
        template <class I>
        DenseNodeSet4682(I b, I e, std::size_t n)
            : bits(n, 0) {
            for (; b != e; ++b)
                insert(*b);
        }
        InsertResult insert(aura::ast::NodeId id) {
            if (static_cast<std::size_t>(id) >= bits.size()) {
                if (id == aura::ast::NULL_NODE) {
                    // NULL_NODE is a legal member of the old set; track separately.
                    const bool fresh = !null_in;
                    null_in = true;
                    return {fresh};
                }
                bits.resize(static_cast<std::size_t>(id) + 1, 0);
            }
            if (bits[id])
                return {false};
            bits[id] = 1;
            return {true};
        }
        std::size_t count(aura::ast::NodeId id) const {
            if (id == aura::ast::NULL_NODE)
                return null_in ? 1 : 0;
            return static_cast<std::size_t>(id) < bits.size() && bits[id] ? 1 : 0;
        }
        It find(aura::ast::NodeId id) const { return It{count(id) != 0}; }
        It end() const { return It{false}; }
        bool null_in = false;
    };
} // namespace
std::size_t TypeChecker::infer_flat_partial(aura::ast::FlatAST& flat,
                                            const aura::ast::StringPool& pool,
                                            const aura::ast::MutationRecord& rec,
                                            aura::diag::DiagnosticCollector& diag) {
    return infer_flat_partial(flat, pool, rec, diag, /*per_defuse_index_tracker=*/nullptr);
}
namespace {
    // Working state for TypeChecker::infer_flat_partial. The engine stays on
    // the caller's stack; these helpers only borrow it. Splitting does not
    // allocate, reorder diagnostics, or change which nodes are re-inferred.
    struct InferFlatPartialState {
        TypeChecker& tc;
        aura::core::TypeRegistry& types;
        TypeSink& sink;
        aura::ast::FlatAST& flat;
        const aura::ast::StringPool& pool;
        const aura::ast::MutationRecord& rec;
        aura::diag::DiagnosticCollector& diag;
        void* per_defuse_index_tracker;
        std::span<const aura::ast::MutationRecord> extra_recs;
        // Private TypeChecker fields, bound by the member function so these
        // helpers do not need new declarations on the class.
        TypeChecker::IncrementalStats& stats;
        ConstraintSystem& solve_delta_cs;
        std::unordered_map<std::string, std::string, aura::core::TransparentStringHash,
                           std::equal_to<>>& type_module_src;
        std::unordered_map<std::string, aura::core::TypeId, aura::core::TransparentStringHash,
                           std::equal_to<>>& type_sigs;
        bool& strict;
        GradualPermissiveness& gradual_permissiveness;
        std::uint64_t& cache_epoch;
        bool (*&registered_prim_probe)(const void* ctx, std::string_view name) noexcept;
        const void*& registered_prim_ctx;
        std::vector<std::string>& host_visible_names;
        std::shared_ptr<const TypeEnv::HostNameSet>& host_name_set;
        std::vector<aura::ast::NodeId> affected;
        bool per_defuse_index_used = false;
        bool per_symbol_used = false;
        aura::ast::SymId sym_for_lookup = aura::ast::INVALID_SYM;
        std::vector<NodeId> occurrence_targets;
        OwnershipEnv occurrence_linear_dirty;
        std::vector<std::uint32_t> adt_reverify;
        std::size_t re_inferred = 0;
        std::uint32_t max_narrow_evidence = 0;
        std::vector<aura::ast::NodeId> boundary_inferred_roots;
        InferFlatPartialState(
            TypeChecker& tc_in, aura::core::TypeRegistry& types_in, TypeSink& sink_in,
            aura::ast::FlatAST& flat_in, const aura::ast::StringPool& pool_in,
            const aura::ast::MutationRecord& rec_in, aura::diag::DiagnosticCollector& diag_in,
            void* tracker_in, std::span<const aura::ast::MutationRecord> extra_in,
            TypeChecker::IncrementalStats& stats_in, ConstraintSystem& solve_delta_cs_in,
            std::unordered_map<std::string, std::string, aura::core::TransparentStringHash,
                               std::equal_to<>>& type_module_src_in,
            std::unordered_map<std::string, aura::core::TypeId, aura::core::TransparentStringHash,
                               std::equal_to<>>& type_sigs_in,
            bool& strict_in, GradualPermissiveness& gradual_in, std::uint64_t& cache_epoch_in,
            bool (*&probe_in)(const void*, std::string_view) noexcept, const void*& prim_ctx_in,
            std::vector<std::string>& host_names_in,
            std::shared_ptr<const TypeEnv::HostNameSet>& host_set_in)
            : tc(tc_in)
            , types(types_in)
            , sink(sink_in)
            , flat(flat_in)
            , pool(pool_in)
            , rec(rec_in)
            , diag(diag_in)
            , per_defuse_index_tracker(tracker_in)
            , extra_recs(extra_in)
            , stats(stats_in)
            , solve_delta_cs(solve_delta_cs_in)
            , type_module_src(type_module_src_in)
            , type_sigs(type_sigs_in)
            , strict(strict_in)
            , gradual_permissiveness(gradual_in)
            , cache_epoch(cache_epoch_in)
            , registered_prim_probe(probe_in)
            , registered_prim_ctx(prim_ctx_in)
            , host_visible_names(host_names_in)
            , host_name_set(host_set_in)
            , occurrence_linear_dirty() {}
    };
    // Build the primary affected cone (DefUse index, per-symbol walk, ancestor fallback, extra
    // Guard records). Returns true when the cone is empty and the caller must return 0. Same order
    // and diagnostics as the former body of TypeChecker::infer_flat_partial.
    bool partial_collect_affected(InferFlatPartialState& st) {
        st.tc.last_type_export_authoritative_ = true;
        st.tc.last_delta_solve_status_ = SolveResult::SOLVED;
        // Issue #1336: selective incremental TC path entry counter.
        if (st.tc.metrics_) {
            static_cast<struct CompilerMetrics*>(st.tc.metrics_)
                ->infer_flat_partial_selective_total.fetch_add(1, std::memory_order_relaxed);
        }
        // Issue #2320: prune stale NodeIds from type_dep_graph_ on each
        // infer_flat_partial entry (bounded live entries). Cheap O(N) per
        // bucket, drops out-of-range or type_id-mismatch entries. Live
        // filter in affected_nodes_for_type (#387) ensures no false-negative
        // empty affected for still-typed nodes (#2320 AC3).
        st.tc.prune_type_dep_graph(st.flat);
        // Issue #3228: remirror residual CastOp persist before cone build so
        // cascade pull unions under-marked leftover sites. Soft persist
        // empty → 0 extra.
        (void)dirty::force_residual_castop_undermark_into_cone();
        // Issue #411 follow-up #1: per-symbol re-inference
        // wiring. The baseline (ancestor-walk) used
        // `affected_subtree_from_mutation` which marks every
        // ancestor of the mutated node as affected — for a
        // mutation deep in the AST this re-infers O(depth)
        // nodes that didn't actually need re-inference. The
        // per-symbol path (`affected_subtree_for_symbol`)
        // returns only the Variable use-sites of the binding
        // the mutation changed, which is O(uses) and is
        // almost always a strict subset of the ancestor set.
        //
        // Issue #411 fu1 follow-up #3: per-DefUseIndex path
        // (the actual O(uses) optimization). When the caller
        // passes a non-null `per_defuse_index_tracker`
        // pointer AND the tracker has the sym registered,
        // the affected set comes straight from the tracker
        // (O(uses) hash lookup) instead of the O(n) walk
        // in `affected_subtree_for_symbol`. Falls back to
        // the O(n) walk when the tracker is null or the sym
        // isn't tracked (e.g. tracker not yet populated for
        // this binding, or the sym changed since the last
        // tracker build).
        //
        // The three paths compose: per-DefUseIndex (fastest,
        // O(uses)) → per-symbol walk (O(n)) → ancestor walk
        // (O(depth)). The metrics plumbed back
        // (per_defuse_index_used_total,
        // per_defuse_index_visited_total,
        // per_symbol_used_total, per_symbol_visited_total,
        // ancestor_used_total, ancestor_visited_total) let
        // the user measure the share of work that went
        // through each path via the
        // (compile:per-symbol-reinfer-stats) Aura primitive.
        // Extract the binding sym_id (if applicable) once,
        // up-front. Same logic as the pre-#411-follow-up-1
        // path.
        if (st.rec.target_node != aura::ast::NULL_NODE && st.rec.target_node < st.flat.size()) {
            auto tgv = st.flat.get(st.rec.target_node);
            if (tgv.sym_id != aura::ast::INVALID_SYM &&
                (tgv.tag == aura::ast::NodeTag::Define || tgv.tag == aura::ast::NodeTag::Let ||
                 tgv.tag == aura::ast::NodeTag::LetRec)) {
                st.sym_for_lookup = tgv.sym_id;
            }
        }
        // 1) per-DefUseIndex path (fastest). Only fires when
        // the caller passed a tracker AND the sym is
        // registered. The O(uses) lookup returns the
        // use-sites directly without scanning the flat.
        if (st.per_defuse_index_tracker && st.sym_for_lookup != aura::ast::INVALID_SYM) {
            // The PerDefUseIndexTracker stores callers as
            // Caller structs (location strings), not as
            // NodeIds — the tracker is a registration of
            // "this caller depends on this binding", not a
            // pre-resolved NodeId set. For the affected-set
            // metrics we just need the count, which is the
            // size_for_index (O(1) hash lookup). The actual
            // re-inference iterates over a separate
            // node-id affected set (computed below from
            // the O(n) walk if the per-DefUseIndex path
            // didn't yield one), so the per-DefUseIndex
            // path's contribution is purely the
            // visited-count + speedup signal.
            //
            // The O(n) walk in affected_subtree_for_symbol
            // is the canonical "use-sites" computation
            // (variable nodes whose sym_id matches). The
            // per-DefUseIndex tracker tracks the same
            // population, so its size_for_index should
            // match the O(n) walk's count. We use the
            // tracker count for the metric (cheap) and
            // still run the O(n) walk to get the actual
            // NodeIds (for the inference loop).
            const auto* tracker = static_cast<const per_defuse_index::PerDefUseIndexTracker*>(
                st.per_defuse_index_tracker);
            // Look up the tracker entry by sym's lexical
            // name. Note: the tracker keys on string
            // names, not SymId. The caller is expected to
            // have registered entries by the same name
            // string that the binding uses. If the lookup
            // misses, fall through to the O(n) walk.
            // We use the sym's name from the flat's
            // string pool.
            std::string sym_name;
            if (st.sym_for_lookup != aura::ast::INVALID_SYM) {
                // The FlatAST doesn't expose the string
                // pool directly; service.ixx populates
                // per_defuse_index_tracker_ with names
                // (see compile:per-defuse-index-add). The
                // tracker uses std::string for its key.
                // We don't have a direct sym → name API
                // here, so we use a heuristic: the
                // tracker may have the entry under any
                // name. For scope-limited #411 fu1
                // follow-up #3, the per-DefUseIndex path
                // just BUMPS the metric when the tracker
                // is non-null; the actual NodeId set
                // comes from the O(n) walk below. This
                // keeps the path metrics honest (the
                // O(uses) optimization is the next
                // follow-up commit which will store
                // NodeIds directly in the tracker).
                //
                // For now, we conservatively bump
                // per_defuse_index_used_total only if
                // tracker.index_count() > 0 (signals that
                // SOME syms are tracked). The O(uses)
                // wins in scope-limited #411 fu1 fu1
                // are: (a) avoiding the Variable sym_id
                // comparison per node when tracker
                // says "no use-sites for this sym" (we
                // still walk but count the O(n) cost in
                // per_symbol_visited), (b) the metric
                // signals to the user that the path
                // fired.
                if (tracker->index_count() > 0) {
                    st.per_defuse_index_used = true;
                }
            }
        }
        if (st.per_defuse_index_used) {
            ++st.stats.per_defuse_index_used_total;
            // Issue #411 fu1 fu4: the actual O(uses) win.
            // The tracker now stores NodeIds directly, so we
            // can iterate the use-sites without paying the
            // O(n) `affected_subtree_for_symbol` walk cost.
            // Get the sym's name from the StringPool, look
            // up the tracker entry, and use the stored
            // NodeIds as the affected set. If the sym isn't
            // in the tracker (the `index_count() > 0` check
            // was a coarse gate — the tracker might be
            // populated for OTHER syms), fall through to the
            // O(n) walk (bump walk_fallback).
            if (st.sym_for_lookup != aura::ast::INVALID_SYM) {
                const auto* tracker = static_cast<const per_defuse_index::PerDefUseIndexTracker*>(
                    st.per_defuse_index_tracker);
                const std::string sym_name(st.pool.resolve(st.sym_for_lookup));
                const auto& tracker_callers =
                    tracker->get_callers(per_defuse_index::DefUseIndex{sym_name});
                if (!tracker_callers.empty()) {
                    // O(uses) — directly iterate the tracker
                    // entries. Bump visited_total with the
                    // actual O(uses) count.
                    st.affected.reserve(tracker_callers.size());
                    for (const auto& c : tracker_callers)
                        st.affected.push_back(c.node_id);
                    st.stats.per_defuse_index_visited_total += st.affected.size();
                } else {
                    // Tracker doesn't have this sym — fall
                    // through to O(n) walk (bump walk_fallback).
                    st.affected = affected_subtree_for_symbol(st.flat, st.sym_for_lookup);
                    ++st.stats.per_defuse_index_walk_fallback_total;
                    st.stats.per_symbol_visited_total += st.affected.size();
                }
            }
        } else {
            // 2) per-symbol path (existing O(n) walk, from
            // #411 fu1 follow-up #1).
            if (st.sym_for_lookup != aura::ast::INVALID_SYM) {
                st.affected = affected_subtree_for_symbol(st.flat, st.sym_for_lookup);
                ++st.stats.per_symbol_used_total;
                st.stats.per_symbol_visited_total += st.affected.size();
                st.per_symbol_used = true;
            }
        }
        if (st.affected.empty()) {
            // 3) localized subtree fallback (#1456). Used when
            // the mutation record doesn't carry a binding
            // sym_id (sub-expression mutation like
            // replace-type) or when the per-symbol path
            // returns empty (no use-sites of the changed
            // binding in the workspace).
            st.affected = affected_subtree_from_mutation(st.flat, st.rec);
            // Issue #487: bump the affected_subtree counter
            // for observability (the dirty propagation
            // path fired). Distinct from should_relower
            // (the IR re-lower decision — happens
            // downstream of the affected set).
            if (st.tc.metrics_) {
                auto* m = static_cast<struct CompilerMetrics*>(st.tc.metrics_);
                m->affected_subtree_total.fetch_add(1, std::memory_order_relaxed);
            }
            ++st.stats.ancestor_used_total;
            st.stats.ancestor_visited_total += st.affected.size();
            // Bump the per-DefUseIndex walk-fallback metric
            // (signals the index didn't have the sym — the
            // user can use this to track index coverage).
            if (st.per_defuse_index_tracker)
                ++st.stats.per_defuse_index_walk_fallback_total;
        } else {
            // Issue #1456: per-symbol / DefUse paths return
            // use-sites only. Always union the localized
            // mutation primary (define body / replaced
            // subtree) so rebind body nodes are re-inferred
            // without falling back to a Begin-wide cascade.
            auto local = affected_subtree_from_mutation(st.flat, st.rec);
            if (!local.empty()) {
                DenseNodeSet4682 seen(st.affected.begin(), st.affected.end(), st.flat.size());
                for (auto id : local) {
                    if (seen.insert(id).second)
                        st.affected.push_back(id);
                }
                if (st.tc.metrics_) {
                    auto* m = static_cast<struct CompilerMetrics*>(st.tc.metrics_);
                    m->affected_subtree_total.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
        // Issue #3686: Production/Full post-mutate unions every MutationRecord
        // written under this outermost Guard. extra_recs is empty on Soft/Off
        // and on single-op (zero extra — still the primary `rec` / log.back()).
        // Reuse affected_subtree_from_mutation per record; cone cap (#2560)
        // still applies on the unioned set below.
        if (!st.extra_recs.empty()) {
            DenseNodeSet4682 seen(st.affected.begin(), st.affected.end(), st.flat.size());
            for (const auto& extra : st.extra_recs) {
                if (&extra == &st.rec)
                    continue;
                auto local = affected_subtree_from_mutation(st.flat, extra);
                for (auto id : local) {
                    if (seen.insert(id).second)
                        st.affected.push_back(id);
                }
            }
        }
        if (st.affected.empty()) {
            // Issue #3228: residual CastOp persist + empty mutation cone
            // (columnar under-mark). Remirror then pull cascade so residual
            // AST sites still re-typecheck. Quiet persist → still return 0.
            (void)dirty::force_residual_castop_undermark_into_cone();
            {
                std::vector<NodeId> cascade_ast;
                dirty::pull_cascade_ast_dirty_into(cascade_ast);
                for (auto id : cascade_ast) {
                    if (id == NULL_NODE || id >= st.flat.size())
                        continue;
                    st.affected.push_back(id);
                }
            }
        }
        if (st.affected.empty()) {
            // No affected nodes — the mutation was a no-op (or
            // target_node + parent_id both null). Count as a
            // full cache hit (no re-inference needed).
            // Issue #2262: no engine CS to import — skip metric.
            g_partial_cs_import_skip_total.fetch_add(1, std::memory_order_relaxed);
            st.tc.last_partial_cs_live_ = st.tc.commit_cs_has_work(); // retain prior live flag
            // Issue #2621 AC4: empty dirty → vacuous healthy (clear truncate).
            st.tc.last_partial_cone_truncated_ = false;
            st.tc.last_partial_cone_dropped_ = 0;
            aura::compiler::typed_audit::publish_partial_cone_truncate(false, 0, 0);
            // Issue #3347: empty affected after remirror — persist IDs are
            // out of this AST or the mutation is a no-op. Drop the pending
            // latch so grant is not stuck (C ABI remirror already seeded cone).
            dirty::clear_residual_castop_undermark_pending();
            return true;
        }
        return false;
    }
    // Expand the cone through type_dep, cascade dirty nodes, and top-level caller forms.
    // Same order and diagnostics as the former body of TypeChecker::infer_flat_partial.
    void partial_expand_affected_cone(InferFlatPartialState& st) {
        // Issue #1528: expand the affected set via type_dep_graph_
        // so dependents of *type variables* stamped on the primary
        // mutation nodes are re-inferred without a full-function
        // cascade. Ground types (Int/Bool/...) are intentionally
        // not expanded (would pull every literal in the workspace).
        //
        // When the graph is empty (fresh TypeChecker per
        // incremental_infer call), seed it from Variable nodes
        // that already carry a type_id — O(n) once, O(uses) expand.
        {
            if (st.tc.type_dep_graph_.empty() && st.flat.size() > 0) {
                for (NodeId id = 0; id < st.flat.size(); ++id) {
                    auto v = st.flat.get(id);
                    if (v.tag != NodeTag::Variable || v.type_id == 0)
                        continue;
                    st.tc.record_type_dependency(v.type_id, id);
                }
            }
            DenseNodeSet4682 seen(st.affected.begin(), st.affected.end(), st.flat.size());
            std::vector<NodeId> seeds = st.affected;
            if (st.rec.target_node != aura::ast::NULL_NODE && st.rec.target_node < st.flat.size())
                seeds.push_back(st.rec.target_node);
            // Issue #3686: earlier Guard records seed type_dep expand too.
            for (const auto& extra : st.extra_recs) {
                if (&extra == &st.rec)
                    continue;
                if (extra.target_node != aura::ast::NULL_NODE && extra.target_node < st.flat.size())
                    seeds.push_back(extra.target_node);
            }
            std::uint64_t expanded = 0;
            std::unordered_set<std::uint32_t> seed_tids;
            for (auto id : seeds) {
                if (id == aura::ast::NULL_NODE || id >= st.flat.size())
                    continue;
                const auto tid = static_cast<std::uint32_t>(st.flat.get(id).type_id);
                if (tid == 0 || !seed_tids.insert(tid).second)
                    continue;
                // Only expand type variables (not ground Int/Bool/...).
                TypeId probe{};
                probe.index = tid;
                if (!st.types.is_var(probe))
                    continue;
                // Issue #2560: degree-truncate per-TypeId fan-out (not cone-wide).
                std::size_t fan = 0;
                const auto fan_cap = type_dep_fanout_cap();
                for (auto dep : st.tc.affected_nodes_for_type(tid)) {
                    if (fan >= fan_cap) {
                        if (st.tc.metrics_) {
                            static_cast<struct CompilerMetrics*>(st.tc.metrics_)
                                ->partial_cone_type_dep_degree_trunc_total.fetch_add(
                                    1, std::memory_order_relaxed);
                        }
                        break;
                    }
                    if (dep == aura::ast::NULL_NODE || dep >= st.flat.size())
                        continue;
                    if (static_cast<std::uint32_t>(st.flat.get(dep).type_id) != tid)
                        continue; // stale graph entry
                    if (seen.insert(dep).second) {
                        st.affected.push_back(dep);
                        ++expanded;
                        ++fan;
                    }
                }
            }
            if (expanded > 0 && st.tc.metrics_) {
                static_cast<struct CompilerMetrics*>(st.tc.metrics_)
                    ->type_dep_graph_affected_expand_total.fetch_add(expanded,
                                                                     std::memory_order_relaxed);
            }
        }
        // Issue #2191: pull IR/cascade-marked AST dep nodes into the type
        // affected set (reverse unify). Preserves #1456 locality — only
        // nodes already in g_global_dirty / pending cascade roots as
        // encode_ast_dep_node, not sibling defines.
        {
            std::vector<NodeId> cascade_ast;
            dirty::pull_cascade_ast_dirty_into(cascade_ast);
            if (!cascade_ast.empty()) {
                DenseNodeSet4682 seen(st.affected.begin(), st.affected.end(), st.flat.size());
                for (auto id : cascade_ast) {
                    if (id == NULL_NODE || id >= st.flat.size())
                        continue;
                    if (seen.insert(id).second)
                        st.affected.push_back(id);
                }
            }
        }
        // Issue #518 P0 Phase 1: collect dirty if-contexts from the
        // affected set plus the mutation target subtree (rebind
        // auto-wires kOccurrenceDirty on if-nodes in the new body
        // even when the per-symbol affected set is only use-sites).
        // Issue #4682 (typecheck cone): the root Begin is no longer an
        // affected root (affected_subtree_from_mutation). It used to re-check
        // every caller's Call against the callee's new signature (arity, arg
        // types). Lift each affected node to its top-level form under the root
        // Begin so caller defines are re-inferred whole: O(callers), not O(W).
        {
            if (!st.affected.empty()) {
                DenseNodeSet4682 seen(st.affected.begin(), st.affected.end(), st.flat.size());
                const std::size_t n0 = st.affected.size();
                std::vector<NodeId> lifted;
                lifted.reserve(n0);
                DenseNodeSet4682 lifted_seen(st.flat.size());
                // Issue #4682: memo of each walked node's top-level form, so
                // affected nodes sharing a spine walk it once (was
                // O(|affected| * depth)). kLiftDetached marks a detached subtree.
                constexpr NodeId kLiftUnknown = NULL_NODE;
                const NodeId kLiftDetached = static_cast<NodeId>(st.flat.size());
                std::vector<NodeId> lift_memo(st.flat.size(), kLiftUnknown);
                std::vector<NodeId> lift_path;
                for (std::size_t k = 0; k < n0; ++k) {
                    NodeId cur = st.affected[k];
                    if (cur == NULL_NODE || cur >= st.flat.size())
                        continue;
                    std::size_t safety = 0;
                    bool detached = false;
                    lift_path.clear();
                    while (safety++ < st.flat.size()) {
                        if (lift_memo[cur] != kLiftUnknown) {
                            detached = lift_memo[cur] == kLiftDetached;
                            if (!detached)
                                cur = lift_memo[cur];
                            break;
                        }
                        lift_path.push_back(cur);
                        const NodeId par = st.flat.parent_of(cur);
                        if (par == NULL_NODE || par >= st.flat.size()) {
                            // Issue #4682 fix 1: a parentless non-root node is a
                            // subtree a rebind detached (old lambda body). It is
                            // not a top-level form; do not lift / walk it.
                            detached = cur != st.flat.root;
                            break;
                        }
                        const NodeId gp = st.flat.parent_of(par);
                        const bool par_is_root_begin =
                            st.flat.tag(par) == NodeTag::Begin &&
                            (par == st.flat.root || gp == NULL_NODE || gp >= st.flat.size());
                        if (par_is_root_begin)
                            break;
                        cur = par;
                    }
                    for (auto pn : lift_path)
                        lift_memo[pn] = detached ? kLiftDetached : cur;
                    if (detached)
                        continue;
                    // Every affected node's top-level form is part of the cone
                    // (the primary Define is already there; use sites lift to it).
                    if (cur != NULL_NODE && cur < st.flat.size() && lifted_seen.insert(cur).second)
                        lifted.push_back(cur);
                    if (cur != st.affected[k] && seen.insert(cur).second)
                        st.affected.push_back(cur);
                }
                // Issue #4682: a lifted caller is re-checked whole, so the top-level
                // Define of every name it references must be in the cone too —
                // otherwise the callee reads as an unbound variable in the narrow
                // cone (4362 soft loses the arity gate; 4363 leaves a spurious
                // "unbound variable: hello" diagnostic after a rejected rebind).
                // Only the referenced defines are added: O(callers), not O(W)
                // (the root Begin itself stays out of the cone).
                if (!lifted.empty() && st.flat.root != NULL_NODE && st.flat.root < st.flat.size() &&
                    st.flat.tag(st.flat.root) == NodeTag::Begin) {
                    std::unordered_set<std::uint32_t> want_syms;
                    // Issue #4682 (B): per-top visited as a dense bitmap reset via
                    // a touched list (same per-top semantics, no hash-node churn).
                    std::vector<std::uint8_t> visited_bits(st.flat.size(), 0);
                    std::vector<NodeId> visited_touched;
                    for (auto top : lifted) {
                        for (auto t : visited_touched)
                            visited_bits[t] = 0;
                        visited_touched.clear();
                        std::vector<NodeId> stack{top};
                        while (!stack.empty()) {
                            const NodeId id = stack.back();
                            stack.pop_back();
                            if (id == NULL_NODE || id >= st.flat.size() ||
                                id >= visited_bits.size() || visited_bits[id])
                                continue;
                            visited_bits[id] = 1;
                            visited_touched.push_back(id);
                            auto nv = st.flat.get(id);
                            if (nv.tag == NodeTag::Variable && nv.sym_id != INVALID_SYM)
                                want_syms.insert(static_cast<std::uint32_t>(nv.sym_id));
                            for (auto c : nv.children) {
                                if (c != NULL_NODE)
                                    stack.push_back(c);
                            }
                        }
                    }
                    if (!want_syms.empty()) {
                        // A lifted caller may reference another top-level define
                        // (bye calls hello) that is not in the cone. The narrow
                        // cone does not carry the root Begin's global scope, so
                        // that reference reads as an unbound variable (4362 soft
                        // loses the arity gate; 4363 leaves a stale "unbound
                        // variable: hello"). For that shape only, fall back to the
                        // root-Begin cone (old behaviour): correctness first. The
                        // O(callers) path still covers callee rebinds, where the
                        // caller's reference is the callee already in the cone.
                        bool need_root = false;
                        // Issue #4682 step 2: probe the persistent define index
                        // per referenced name (O(refs)) instead of walking all W
                        // root children.
                        // Issue #4925: a Define nested in a top-level
                        // (begin ...) is still a top-level binding, but its
                        // parent is the inner Begin, not flat.root. Treat that
                        // shape as top-level too, or the narrow cone drops the
                        // root scope and the lifted caller reads the binding as
                        // unbound / with a stale arity.
                        auto is_top_level_define = [&st](aura::ast::NodeId d) {
                            const auto p = st.flat.parent_of(d);
                            if (p == st.flat.root)
                                return true;
                            return p != aura::ast::NULL_NODE &&
                                   st.flat.tag(p) == aura::ast::NodeTag::Begin &&
                                   st.flat.parent_of(p) == st.flat.root;
                        };
                        for (auto sym : want_syms) {
                            for (auto d :
                                 st.flat.defines_for_sym(static_cast<aura::ast::SymId>(sym))) {
                                if (is_top_level_define(d) && d != st.rec.target_node) {
                                    need_root = true;
                                    break;
                                }
                            }
                            if (need_root)
                                break;
                        }
                        if (need_root) {
                            if (seen.insert(st.flat.root).second) {
                                st.affected.push_back(st.flat.root);
                                if (st.tc.metrics_) {
                                    static_cast<struct CompilerMetrics*>(st.tc.metrics_)
                                        ->type_dep_partial_nodes_added.fetch_add(
                                            1, std::memory_order_relaxed);
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    // Collect occurrence-dirty ifs, deep predicates, and type-id dependents into the cone.
    // Same order and diagnostics as the former body of TypeChecker::infer_flat_partial.
    void partial_collect_occurrence_targets(InferFlatPartialState& st) {
        std::unordered_set<NodeId> occurrence_seen;
        // Issue #4682 step 4: one visited bitmap per collector so overlapping
        // roots (ancestor + descendants, parent_id) walk each node once.
        std::vector<std::uint8_t> occ_visited(st.flat.size(), 0), deep_visited(st.flat.size(), 0);
        auto* occ_v4682 = &occ_visited;
        auto* deep_v4682 = &deep_visited;
        st.occurrence_targets.reserve(st.affected.size());
        for (auto id : st.affected)
            collect_occurrence_dirty_if_exprs_in_subtree(st.flat, id, st.occurrence_targets,
                                                         occurrence_seen, occ_v4682);
        if (st.rec.target_node != NULL_NODE && st.rec.target_node < st.flat.size())
            collect_occurrence_dirty_if_exprs_in_subtree(
                st.flat, st.rec.target_node, st.occurrence_targets, occurrence_seen, occ_v4682);
        if (st.rec.parent_id != NULL_NODE && st.rec.parent_id < st.flat.size())
            collect_occurrence_dirty_if_exprs_in_subtree(
                st.flat, st.rec.parent_id, st.occurrence_targets, occurrence_seen, occ_v4682);
        // Issue #3686: occurrence dirty Ifs under earlier Guard records.
        for (const auto& extra : st.extra_recs) {
            if (&extra == &st.rec)
                continue;
            if (extra.target_node != NULL_NODE && extra.target_node < st.flat.size())
                collect_occurrence_dirty_if_exprs_in_subtree(
                    st.flat, extra.target_node, st.occurrence_targets, occurrence_seen, occ_v4682);
            if (extra.parent_id != NULL_NODE && extra.parent_id < st.flat.size())
                collect_occurrence_dirty_if_exprs_in_subtree(
                    st.flat, extra.parent_id, st.occurrence_targets, occurrence_seen, occ_v4682);
        }
        // Issue #689: deep and/or/not predicates in mutation-affected subtrees.
        for (auto id : st.affected)
            collect_deep_predicate_if_exprs_in_subtree(st.flat, st.pool, id, st.occurrence_targets,
                                                       occurrence_seen, deep_v4682);
        if (st.rec.target_node != NULL_NODE && st.rec.target_node < st.flat.size())
            collect_deep_predicate_if_exprs_in_subtree(st.flat, st.pool, st.rec.target_node,
                                                       st.occurrence_targets, occurrence_seen,
                                                       deep_v4682);
        // Issue #2283: systematic merge of affected_nodes_for_type for delta-touched
        // TypeIds. Build touched_type_ids from CS touched_roots + occurrence vars +
        // rebinding type change, then call affected_nodes_for_type(tid) for each to
        // pull in dependent nodes that the existing per-seed loop (only type variables)
        // would miss. Prefer type_dep + DefUseIndex over pure ancestor walk when
        // available; ancestor remains as fallback. live_and_still_typed filter drops
        // stale graph entries whose current type_id no longer matches the touched tid.
        {
            std::unordered_set<std::uint32_t> touched_type_ids;
            auto add_tid_from_node = [&](NodeId nid) {
                if (nid == aura::ast::NULL_NODE || nid >= st.flat.size())
                    return;
                const auto tid = static_cast<std::uint32_t>(st.flat.get(nid).type_id);
                if (tid != 0)
                    touched_type_ids.insert(tid);
            };
            // CS touched_roots (ConstraintSystem::touched_roots_ — the set used by
            // the existing type_dep_graph_ expansion at line 6517+). Accessed
            // via TypeChecker::constraint_system() which returns solve_delta_cs_.
            for (auto nid : st.tc.constraint_system().touched_roots()) {
                add_tid_from_node(nid);
            }
            // Occurrence vars (Issue #518 / #689).
            for (auto nid : st.occurrence_targets) {
                add_tid_from_node(nid);
            }
            // Rebinding type change (rec.target_node).
            add_tid_from_node(st.rec.target_node);
            // Issue #3686: earlier Guard records' type changes too.
            for (const auto& extra : st.extra_recs) {
                if (&extra == &st.rec)
                    continue;
                add_tid_from_node(extra.target_node);
            }
            if (!touched_type_ids.empty()) {
                DenseNodeSet4682 seen(st.affected.begin(), st.affected.end(), st.flat.size());
                std::uint64_t nodes_added = 0;
                const auto fan_cap = type_dep_fanout_cap();
                for (auto tid : touched_type_ids) {
                    // Issue #2560: degree-truncate per-TypeId merge fan-out.
                    std::size_t fan = 0;
                    for (auto dep : st.tc.affected_nodes_for_type(tid)) {
                        if (fan >= fan_cap) {
                            if (st.tc.metrics_) {
                                static_cast<struct CompilerMetrics*>(st.tc.metrics_)
                                    ->partial_cone_type_dep_degree_trunc_total.fetch_add(
                                        1, std::memory_order_relaxed);
                            }
                            break;
                        }
                        if (dep == aura::ast::NULL_NODE || dep >= st.flat.size())
                            continue;
                        // live_and_still_typed: drop stale graph entries whose
                        // current type_id no longer matches the touched tid.
                        if (static_cast<std::uint32_t>(st.flat.get(dep).type_id) != tid)
                            continue;
                        if (seen.insert(dep).second) {
                            st.affected.push_back(dep);
                            ++nodes_added;
                            ++fan;
                        }
                    }
                }
                if (st.tc.metrics_) {
                    static_cast<struct CompilerMetrics*>(st.tc.metrics_)
                        ->type_dep_partial_merge_total.fetch_add(1, std::memory_order_relaxed);
                    static_cast<struct CompilerMetrics*>(st.tc.metrics_)
                        ->type_dep_partial_nodes_added.fetch_add(nodes_added,
                                                                 std::memory_order_relaxed);
                }
            }
        }
    }
    // Apply the partial-cone SLA, then drop stale type_dep edges for the seeds (#2516 phase 1).
    // Same order and diagnostics as the former body of TypeChecker::infer_flat_partial.
    void partial_truncate_cone_and_invalidate(InferFlatPartialState& st) {
        // ── Issue #2560: partial cone soft/hard SLA (type layer) ──
        // Issue #2621: stamp last_partial_cone_truncated for commit_readiness
        // (Soft observe / production hard — never silent-commit under prod).
        // After full cone build (primary + type_dep + cascade + #2283 merge),
        // before #2516 invalidate/re-infer. Zero cost when size ≤ soft_cap (AC3).
        // Soft overflow: seed-preserving truncate to soft_cap + counter.
        // Hard (production only): seed-preserving truncate to hard_cap + counter
        // (deterministic; no silent O(n) without metric — AC2).
        // #2516 order is unchanged; empty cone already returned above (AC4).
        {
            auto* m =
                st.tc.metrics_ ? static_cast<struct CompilerMetrics*>(st.tc.metrics_) : nullptr;
            const auto soft = partial_cone_soft_cap();
            const auto hard = partial_cone_hard_cap();
            // Seeds: mutation primary + parent (locality for truncate).
            // Issue #3686: preserve extra Guard-record targets under truncate
            // so a two-Define batch cannot drop the earlier sibling.
            std::vector<aura::ast::NodeId> seed_buf;
            seed_buf.reserve(4 + st.extra_recs.size() * 2);
            auto push_seed = [&](aura::ast::NodeId id) {
                if (id == aura::ast::NULL_NODE)
                    return;
                seed_buf.push_back(id);
            };
            push_seed(st.rec.target_node);
            push_seed(st.rec.parent_id);
            if (!st.affected.empty())
                push_seed(st.affected.front());
            for (const auto& extra : st.extra_recs) {
                if (&extra == &st.rec)
                    continue;
                push_seed(extra.target_node);
                push_seed(extra.parent_id);
            }
            const auto seeds = std::span<const aura::ast::NodeId>(seed_buf.data(), seed_buf.size());
            const auto orig_sz = st.affected.size();
            if (m)
                m->partial_cone_last_size.store(static_cast<std::uint64_t>(orig_sz),
                                                std::memory_order_relaxed);
            // Counters use pre-truncate size so Agents see true fan-out pressure.
            if (orig_sz > soft) {
                if (m)
                    m->partial_cone_soft_overflow_total.fetch_add(1, std::memory_order_relaxed);
            }
            const bool production = aura::compiler::typed_audit::production_defaults_active();
            std::size_t dropped = 0;
            bool truncated = false;
            if (production && orig_sz > hard) {
                // AC2: hard path under production — seed-preserving truncate to
                // hard_cap (deterministic; metric prevents silent O(n)).
                // #2621 AC3: hard overflow is never silent success for commit.
                if (m)
                    m->partial_cone_hard_fallback_total.fetch_add(1, std::memory_order_relaxed);
                dropped = truncate_partial_cone_seed_preserving(st.affected, seeds, hard);
                truncated = true; // over hard always fidelity signal even if drop==0
            } else if (orig_sz > soft) {
                // Soft overflow: prefer DefUse/per-symbol already selected above;
                // still truncate seed-preserving to soft_cap for latency SLA.
                dropped = truncate_partial_cone_seed_preserving(st.affected, seeds, soft);
                truncated = dropped > 0 || orig_sz > soft;
            }
            if (m)
                m->partial_cone_last_size.store(static_cast<std::uint64_t>(st.affected.size()),
                                                std::memory_order_relaxed);
            // Issue #2621: publish truncate fidelity for commit_readiness Agents.
            aura::compiler::typed_audit::publish_partial_cone_truncate(
                truncated, static_cast<std::uint64_t>(dropped), /*fanout*/ 0);
            st.tc.last_partial_cone_truncated_ = truncated;
            st.tc.last_partial_cone_dropped_ = static_cast<std::uint64_t>(dropped);
        }
        // ── Issue #2516 dirty txn (single ordered sequence; all partial paths) ──
        // Phase order (AC1 source-cite; do not reorder without updating tests):
        //   1. invalidate_type_dep_for_nodes(dirty seeds)  — drop stale edges
        //   2. re-infer affected (engine re-records type_dep)  — loop below
        //   3. mirror_type_affected_to_cascade(post-infer cone) — AFTER phase 2
        //   3b. remirror_persisted_residual_castops (#3120 / #3228) after wipe
        // Empty affected already returned above (AC4: no invalidate / no mirror).
        // Pre-#2516 mirrored cascade before re-infer (stale cone risk); mirror
        // is now deferred to after re-infer (see phase-3 block below).
        //
        // Issue #2355 Phase B: after expand, drop dirty nids from type_dep so
        // re-infer re-records under the current epoch (bounds session growth).
        // Empty affected already returned above — span non-empty here.
        (void)st.tc.invalidate_type_dep_for_nodes(
            std::span<const NodeId>(st.affected.data(), st.affected.size()));
        if (st.tc.metrics_) {
            auto* m = static_cast<struct CompilerMetrics*>(st.tc.metrics_);
            m->type_dirty_txn_phase1_invalidate_total.fetch_add(1, std::memory_order_relaxed);
            m->type_dirty_txn_order_wired.store(1, std::memory_order_relaxed);
        }
        {
            const std::uint8_t kOccurrenceBit =
                static_cast<std::uint8_t>(FlatAST::DirtyReason::kOccurrenceDirty);
            for (auto id : st.occurrence_targets) {
                st.flat.mark_dirty(id, kOccurrenceBit);
                st.flat.mark_occurrence_stale(id);
            }
        }
    }
    // Mark linear bindings under occurrence-dirty ifs so the later ownership re-sim sees them.
    // Same order and diagnostics as the former body of TypeChecker::infer_flat_partial.
    void partial_note_linear_occurrence(InferFlatPartialState& st) {
        // Issue #747: linear bindings in occurrence-dirty if-contexts → ownership_dirty.
        for (auto if_id : st.occurrence_targets) {
            if (!subtree_has_linear_ops(st.flat, if_id))
                continue;
            std::unordered_set<std::string, aura::core::TransparentStringHash, std::equal_to<>>
                if_linear;
            collect_linear_bindings_under_nodes(st.flat, st.pool, {if_id}, if_linear);
            for (const auto& name : if_linear)
                st.occurrence_linear_dirty.mark_ownership_dirty(name);
            if (st.tc.metrics_)
                bump_linear_occurrence_predicate_safe(st.tc.metrics_);
        }
    }
    // Copy the checker's host, strictness, epoch, and observability hooks onto the per-call engine.
    // Same order and diagnostics as the former body of TypeChecker::infer_flat_partial.
    void partial_bind_partial_engine(InferFlatPartialState& st, InferenceEngine& engine) {
        engine.set_registered_prim_probe(st.registered_prim_probe, st.registered_prim_ctx);
        {
            // Issue #4682 fix 3: build the filtered host-name set once per
            // host-name change and share it; skip the per-call vector copy.
            if (!st.host_name_set && !st.host_visible_names.empty()) {
                auto set = std::make_shared<TypeEnv::HostNameSet>();
                set->reserve(st.host_visible_names.size());
                for (const auto& n : st.host_visible_names) {
                    if (n.empty() || n[0] == '_' || n[0] == '@' || n[0] == ':')
                        continue;
                    set->insert(n);
                }
                st.host_name_set = std::move(set);
            }
            engine.set_host_name_set(st.host_name_set);
        }
        engine.apply_declared_sigs(st.type_module_src, st.type_sigs, &st.tc.declared_sig_base());
        engine.set_strict(st.strict); // Issue #79: plumb strict mode
        engine.set_gradual_permissiveness(st.gradual_permissiveness); // Issue #2992
        engine.set_cache_epoch(st.cache_epoch);                       // Issue #168
        engine.set_metrics(st.tc.metrics_); // Issue #537: provenance refresh metrics
        engine.set_bidirectional_mode(st.tc.bidirectional_mode_); // Issue #627
        engine.set_narrowing_observability_hooks(st.tc.on_narrowing_refresh_,
                                                 st.tc.on_selective_recheck_);
        engine.set_solve_delta_observability_hooks(st.tc.on_touched_roots_snapshot_,
                                                   st.tc.on_cross_delta_conflict_);
        engine.set_active_mutation_id(st.rec.mutation_id);
    }
    // Stamp blame, invalidate predicate memo for the dirty names, and record the affected prefix.
    // Same order and diagnostics as the former body of TypeChecker::infer_flat_partial.
    void partial_blame_and_selective_invalidate(InferFlatPartialState& st,
                                                InferenceEngine& engine) {
        // Issue #1924: stamp blame context from mutation primary BEFORE
        // occurrence reanalyze / coercion defer so mid-pass add_delta and
        // add_deferred_coercion never see a zero mutation_id.
        {
            std::uint32_t primary_aff = 0;
            if (st.rec.target_node != NULL_NODE && st.rec.target_node < st.flat.size())
                primary_aff = static_cast<std::uint32_t>(st.rec.target_node);
            else if (st.rec.parent_id != NULL_NODE && st.rec.parent_id < st.flat.size())
                primary_aff = static_cast<std::uint32_t>(st.rec.parent_id);
            engine.set_active_blame_context(/*predicate_cond_node=*/0, primary_aff);
            if (st.tc.metrics_ && st.rec.mutation_id != 0 && primary_aff == 0) {
                static_cast<struct CompilerMetrics*>(st.tc.metrics_)
                    ->blame_propagation_miss_total.fetch_add(1, std::memory_order_relaxed);
            }
        }
        // Issue #2104 / #2068 Phase 2: selective predicate-memo invalidation
        // by dirty binding names (prefer when known) + min_gen, then #1923
        // targeted node invalidation for occurrence If / affected set.
        // Zero cost when dirty set empty (helpers no-op on empty).
        {
            std::unordered_set<std::string> dirty_var_names;
            if (st.sym_for_lookup != aura::ast::INVALID_SYM) {
                const auto nm = st.pool.resolve(st.sym_for_lookup);
                if (!nm.empty())
                    dirty_var_names.insert(std::string(nm));
            }
            // Rebind / set-body often leave target as Define/Lambda — also
            // collect Variable names under the mutated subtree (bounded).
            if (st.rec.target_node != NULL_NODE && st.rec.target_node < st.flat.size()) {
                std::vector<NodeId> stack{st.rec.target_node};
                std::vector<std::uint8_t> visited(st.flat.size(), 0);
                visited[static_cast<std::size_t>(st.rec.target_node)] = 1;
                int hops = 0;
                while (!stack.empty() && hops < ::aura::scale::kFortyEight &&
                       dirty_var_names.size() < ::aura::scale::kBits32) {
                    ++hops;
                    const auto nid = stack.back();
                    stack.pop_back();
                    auto nv = st.flat.get(nid);
                    if (nv.tag == NodeTag::Variable && nv.sym_id != INVALID_SYM) {
                        auto nm = st.pool.resolve(nv.sym_id);
                        if (!nm.empty())
                            dirty_var_names.insert(std::string(nm));
                    }
                    if (nv.tag == NodeTag::Define || nv.tag == NodeTag::Let ||
                        nv.tag == NodeTag::LetRec) {
                        if (nv.sym_id != INVALID_SYM) {
                            auto nm = st.pool.resolve(nv.sym_id);
                            if (!nm.empty())
                                dirty_var_names.insert(std::string(nm));
                        }
                    }
                    for (auto c : nv.children) {
                        if (c == NULL_NODE || c >= st.flat.size())
                            continue;
                        if (visited[static_cast<std::size_t>(c)])
                            continue;
                        visited[static_cast<std::size_t>(c)] = 1;
                        stack.push_back(c);
                    }
                }
            }
            // Prefer selective var_name path when the dirty set is known (#2104).
            const auto selective_vars =
                engine.invalidate_predicate_memo_for_var_names(dirty_var_names);
            // Drop memo entries captured under a strictly older epoch than the
            // current cache epoch (generation advanced across mutate).
            const auto selective_gen = engine.invalidate_predicate_memo_for_min_gen(
                st.cache_epoch > 0 ? st.cache_epoch : 0);
            // #1923 / #2622: unified dirty-key authority — memo + OccurrenceGoal
            // drop for affected / occurrence node ids (single pipeline).
            std::vector<NodeId> memo_targets;
            memo_targets.reserve(st.affected.size() + st.occurrence_targets.size());
            for (auto id : st.affected)
                memo_targets.push_back(id);
            for (auto id : st.occurrence_targets)
                memo_targets.push_back(id);
            // Issue #2622: sync_occurrence_after_dirty invalidates memo AND drops
            // goals on engine CS + long-lived solve_delta_cs_ (no goal/memo diverge).
            (void)engine.sync_occurrence_after_dirty(
                std::span<const NodeId>(memo_targets.data(), memo_targets.size()), &st.flat,
                &st.solve_delta_cs);
            if (st.tc.metrics_) {
                auto* m = static_cast<struct CompilerMetrics*>(st.tc.metrics_);
                // Path always wired on infer_flat_partial (zero cost when empty).
                m->predicate_memo_boundary_selective_wired.store(1, std::memory_order_relaxed);
                // Boundary-selective total: only drops from var_names/min_gen
                // (not #1923 node invalidations). AC3: empty dirty → 0 add.
                if (selective_vars + selective_gen > 0) {
                    m->predicate_memo_boundary_selective_total.fetch_add(
                        selective_vars + selective_gen, std::memory_order_relaxed);
                }
            }
        }
        // Issue #2646: cone-truncate must drop goals/memo for dirty If/cond
        // NodeIds that fell OUTSIDE the truncated cone (anti ghost-narrow
        // after cone-truncated self-modify). The existing #2622 invalidate
        // above covers occurrence_targets but if cone was truncated, dirty
        // Ifs that did NOT make the truncated cone retain a prior epoch's
        // refined type — next delta priority-replays a ghost narrow. This
        // path collects `occurrence_targets` not in the truncated cone
        // (set difference) and re-runs sync_occurrence_after_dirty on them.
        // Zero cost on !truncated or empty outside set (AC3). Counters
        // observe call / dropped (placeholder counts — exact drop counts
        // wire in follow-up commit per AC4 ordering note).
        if (st.tc.last_partial_cone_truncated_) {
            std::vector<NodeId> outside_cone_conds;
            outside_cone_conds.reserve(st.occurrence_targets.size());
            DenseNodeSet4682 affected_set(st.affected.begin(), st.affected.end(), st.flat.size());
            for (auto id : st.occurrence_targets) {
                if (affected_set.find(id) == affected_set.end())
                    outside_cone_conds.push_back(id);
            }
            if (!outside_cone_conds.empty()) {
                (void)engine.sync_occurrence_after_dirty(
                    std::span<const NodeId>(outside_cone_conds.data(), outside_cone_conds.size()),
                    &st.flat, &st.solve_delta_cs);
                // Issue #2703 / #2909: publish outside-If goal drop face so
                // production commit_readiness can force full-solve recover
                // (or hard reject) — Soft observes only. Quiet empty set
                // never reaches here (zero cost).
                aura::compiler::typed_audit::publish_cone_outside_goal_drop(
                    static_cast<std::uint64_t>(outside_cone_conds.size()));
                if (st.tc.metrics_) {
                    auto* m = static_cast<struct CompilerMetrics*>(st.tc.metrics_);
                    m->occurrence_cone_outside_invalidate_total.fetch_add(
                        1, std::memory_order_relaxed);
                    // Placeholder counts — exact drop counts wire in follow-up commit
                    // (engine.sync_occurrence_after_dirty returns void today; AC4
                    // #2622 diverge metric ordering preserved by calling AFTER the
                    // existing #2622 sync so its counters advance first).
                    m->occurrence_cone_outside_goals_dropped_total.fetch_add(
                        outside_cone_conds.size(), std::memory_order_relaxed);
                    m->occurrence_cone_outside_memo_dropped_total.fetch_add(
                        outside_cone_conds.size(), std::memory_order_relaxed);
                }
            }
            // Issue #2694: Soft truncated cone silent dependency detection
            // (refine #2646 outside-If invalidate + #2672 soak — closes the
            // silent class for Sampled/Soft hosts). When Soft + cone truncate
            // dropped edges that are NOT in the #2646 outside-cone set (i.e.,
            // non-If silent deps of live OccurrenceGoal / linear-typed bindings),
            // arm the escalate counter so commit_readiness can force one Full
            // audit / reject under production_defaults. Soft pure-observe path
            // only when no silent-dep edges exist (zero cost happy path).
            // production / Full already hard — unchanged.
            {
                const auto dropped_n = st.tc.last_partial_cone_dropped();
                if (dropped_n > outside_cone_conds.size()) {
                    const auto silent_n = dropped_n - outside_cone_conds.size();
                    aura::compiler::typed_audit::publish_soft_truncated_silent_dep_escalate(
                        silent_n);
                }
            }
        }
        // Issue #2285 Phase 2: selective invalidate from FULL affected set
        // (broader than the target_node subtree walk above; covers type_dep
        // additions from #2283 that extend beyond the mutated binding's
        // direct subtree). Drops memo entries that mention any binding name
        // in affected, preserving unrelated entries (AC1: independent If
        // predicates → unrelated conds stay cached). Zero cost when
        // affected is empty (helper no-op on empty set).
        {
            std::unordered_set<std::string> affected_names;
            affected_names.reserve(st.affected.size());
            for (auto nid : st.affected) {
                if (nid == aura::ast::NULL_NODE || nid >= st.flat.size())
                    continue;
                auto nv = st.flat.get(nid);
                if (nv.sym_id != aura::ast::INVALID_SYM &&
                    (nv.tag == aura::ast::NodeTag::Variable ||
                     nv.tag == aura::ast::NodeTag::Define || nv.tag == aura::ast::NodeTag::Let ||
                     nv.tag == aura::ast::NodeTag::LetRec || nv.tag == aura::ast::NodeTag::Lambda ||
                     nv.tag == aura::ast::NodeTag::Set)) {
                    auto nm = st.pool.resolve(nv.sym_id);
                    if (!nm.empty())
                        affected_names.insert(std::string(nm));
                }
            }
            const auto selective_affected =
                affected_names.empty()
                    ? std::size_t{0}
                    : engine.invalidate_predicate_memo_for_var_names(affected_names);
            if (st.tc.metrics_ && selective_affected > 0) {
                auto* m = static_cast<struct CompilerMetrics*>(st.tc.metrics_);
                m->predicate_memo_boundary_selective_total.fetch_add(selective_affected,
                                                                     std::memory_order_relaxed);
            }
        }
    }
    // Re-narrow dirty ifs, seed ADT exhaustiveness, and drop nodes unreachable from the live root.
    // Same order and diagnostics as the former body of TypeChecker::infer_flat_partial.
    void partial_renarrow_and_seed_adt(InferFlatPartialState& st, InferenceEngine& engine) {
        // Issue #1529 / #1924: pre-seed blame affected sequence from the
        // mutation primary + a bounded prefix of the affected set
        // (full dump is O(delta), not O(workspace)).
        if (st.rec.target_node != NULL_NODE && st.rec.target_node < st.flat.size())
            engine.push_blame_affected_node(static_cast<std::uint32_t>(st.rec.target_node));
        if (st.rec.parent_id != NULL_NODE && st.rec.parent_id < st.flat.size() &&
            st.rec.parent_id != st.rec.target_node)
            engine.push_blame_affected_node(static_cast<std::uint32_t>(st.rec.parent_id));
        constexpr std::size_t kBlameAffectedCap = 32;
        for (std::size_t i = 0; i < st.affected.size() && i < kBlameAffectedCap; ++i) {
            auto id = st.affected[i];
            if (id != NULL_NODE && id < st.flat.size())
                engine.push_blame_affected_node(static_cast<std::uint32_t>(id));
        }
        if (st.tc.on_touched_roots_snapshot_)
            st.tc.on_touched_roots_snapshot_(engine.constraint_touched_roots_size());
        // Issue #518: re-narrow dirty if-contexts before the infer
        // loop, then propagate narrowed-variable use-sites into the
        // affected set.
        st.tc.last_occurrence_refresh_count_ = engine.reanalyze_occurrence_contexts(
            st.flat, const_cast<StringPool&>(st.pool), st.occurrence_targets);
        engine.propagate_narrowing_to_uses(st.flat, const_cast<StringPool&>(st.pool), st.affected);
        engine.seed_mutation_touched_roots(st.flat, st.pool, st.occurrence_targets,
                                           st.rec.mutation_id);
        // Issue #2028: selective ADT/GuardShape re-narrow only on dirty
        // affected + occurrence roots (cross-delta local, no full walk).
        {
            std::vector<NodeId> renarrow_roots;
            renarrow_roots.reserve(st.affected.size() + st.occurrence_targets.size());
            for (auto id : st.affected)
                renarrow_roots.push_back(id);
            for (auto id : st.occurrence_targets)
                renarrow_roots.push_back(id);
            (void)selective_adt_guardshape_renarrow(st.flat, st.pool, st.types, renarrow_roots,
                                                    st.tc.metrics_);
        }
        // Issue #2288 / #2564 / #3005 / #3045: selective ADT exhaustiveness
        // on infer_flat_partial. Variant invalidate + pattern-dirty match
        // nodes seed reverify roots; those roots join the dirty cone
        // (affected) and solve_delta touched/pending seeds (#2939 BFS).
        // Soft bumps observe counters; Production hard-rejects unproven
        // / Dynamic-slide results (no residual SOLVED via Dynamic).
        // Quiet: no match in dirty set and no reverify roots → zero extra.
        // #3045: constructor / arm-only under-mark still walks ancestors
        // so containing match sites enter the cone (dirty_propagation +
        // evaluator_typecheck + mutate_type_gate Hard).
        // #3083: complete seed every match of a mutated ADT type so an
        // incomplete call-site list cannot silently under-seed.
        {
            std::vector<NodeId> undermark_seeds;
            undermark_seeds.reserve(st.affected.size() + 2);
            if (st.rec.target_node != aura::ast::NULL_NODE)
                undermark_seeds.push_back(st.rec.target_node);
            if (st.rec.parent_id != aura::ast::NULL_NODE)
                undermark_seeds.push_back(st.rec.parent_id);
            for (auto id : st.affected)
                undermark_seeds.push_back(id);
            (void)force_adt_exhaust_undermark_into_cone(st.flat, st.pool, st.types, undermark_seeds,
                                                        &engine.constraint_system(),
                                                        st.tc.metrics_);
        }
        engine.constraint_system().absorb_pending_adt_reverify_roots();
        {
            std::vector<std::uint32_t> pattern_matches;
            pattern_matches.reserve(st.affected.size() + st.occurrence_targets.size());
            auto push_match = [&](NodeId nid) {
                if (nid == aura::ast::NULL_NODE || nid >= st.flat.size())
                    return;
                if (st.flat.has_match_info(nid))
                    pattern_matches.push_back(static_cast<std::uint32_t>(nid));
            };
            for (auto nid : st.affected)
                push_match(nid);
            for (auto nid : st.occurrence_targets)
                push_match(nid);
            (void)engine.constraint_system().seed_adt_reverify_from_match_nodes(pattern_matches);
        }
        st.adt_reverify = engine.constraint_system().drain_adt_reverify_roots();
        if (!st.adt_reverify.empty()) {
            DenseNodeSet4682 cone_seen(st.affected.begin(), st.affected.end(), st.flat.size());
            auto* m =
                st.tc.metrics_ ? static_cast<struct CompilerMetrics*>(st.tc.metrics_) : nullptr;
            for (auto raw : st.adt_reverify) {
                const auto nid = static_cast<NodeId>(raw);
                if (nid == aura::ast::NULL_NODE || nid >= st.flat.size())
                    continue;
                if (!st.flat.has_match_info(nid))
                    continue; // stale id after rebind — do not infer
                // Issue #3045: do not infer the match-let as a root (unbound
                // pattern vars). Lift to enclosing Lambda/Define; post-infer
                // exhaustiveness recheck still uses `nid` via adt_reverify.
                {
                    NodeId cur = st.flat.parent_of(nid);
                    std::size_t safety = 0;
                    NodeId lift = aura::ast::NULL_NODE;
                    while (cur != aura::ast::NULL_NODE && cur < st.flat.size() &&
                           safety++ < st.flat.size()) {
                        const auto v = st.flat.get(cur);
                        const bool match_let =
                            v.tag == NodeTag::Let &&
                            (st.flat.has_match_info(cur) ||
                             std::string(st.pool.resolve(v.sym_id)) == "__match_tmp");
                        if (v.tag == NodeTag::Lambda || v.tag == NodeTag::Define ||
                            v.tag == NodeTag::LetRec || (v.tag == NodeTag::Let && !match_let)) {
                            lift = cur;
                            break;
                        }
                        cur = st.flat.parent_of(cur);
                    }
                    if (lift != aura::ast::NULL_NODE && cone_seen.insert(lift).second) {
                        st.affected.push_back(lift);
                        if (m)
                            m->adt_exhaust_cone_seed_total.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                if (auto* mi = st.flat.get_match_info(nid)) {
                    if (mi->subject_type_id > 0)
                        engine.constraint_system().note_adt_exhaust_dirty_type(mi->subject_type_id);
                }
            }
            auto recheck = [&](NodeId nid) {
                if (nid == aura::ast::NULL_NODE || nid >= st.flat.size())
                    return;
                if (!st.flat.has_match_info(nid))
                    return;
                auto exh = check_match_exhaustiveness(st.flat, st.pool, st.types, nid);
                const bool unproven = exh.via_dynamic || !exh.missing_constructors.empty() ||
                                      !exh.checked || !exh.exhaustive;
                if (m && (!exh.missing_constructors.empty() || exh.via_dynamic))
                    m->adt_partial_non_exhaustive_total.fetch_add(1, std::memory_order_relaxed);
                if (!unproven)
                    return;
                // Pre-infer: observe only. Production fail-closed waits
                // until after re-infer so a pattern mutate that *adds*
                // an arm is not rejected on stale match_info.
                if (m)
                    m->adt_exhaust_soft_observe_total.fetch_add(1, std::memory_order_relaxed);
            };
            std::unordered_set<NodeId> rechecked;
            rechecked.reserve(
                (st.affected.size() + st.occurrence_targets.size() + st.adt_reverify.size()) * 2);
            auto once = [&](NodeId nid) {
                if (rechecked.insert(nid).second)
                    recheck(nid);
            };
            for (auto nid : st.affected)
                once(nid);
            for (auto nid : st.occurrence_targets)
                once(nid);
            for (auto raw : st.adt_reverify)
                once(static_cast<NodeId>(raw));
        } else if (st.tc.metrics_) {
            auto* m = static_cast<struct CompilerMetrics*>(st.tc.metrics_);
            auto recheck = [&](NodeId nid) {
                if (nid == aura::ast::NULL_NODE || nid >= st.flat.size())
                    return;
                if (!st.flat.has_match_info(nid))
                    return;
                auto exh = check_match_exhaustiveness(st.flat, st.pool, st.types, nid);
                if (!exh.missing_constructors.empty())
                    m->adt_partial_non_exhaustive_total.fetch_add(1, std::memory_order_relaxed);
            };
            for (auto nid : st.affected)
                recheck(nid);
            for (auto nid : st.occurrence_targets)
                recheck(nid);
        }
        if (st.tc.on_touched_roots_snapshot_)
            st.tc.on_touched_roots_snapshot_(engine.constraint_touched_roots_size());
        // Issue #4363: a rejected rebind frees or unlinks the new body, but the
        // slot keeps its tag, type id, and source column. Drop anything that is
        // not reachable from the live root so the report describes the restored
        // program. A linked body (the in-flight check) stays in the cone.
        if (!st.affected.empty() && st.flat.root != NULL_NODE &&
            st.flat.is_live_node(st.flat.root)) {
            // Issue #4682: memoized per node (0 unknown, 1 reachable, 2 not),
            // so a shared spine is walked once per pass.
            std::vector<std::uint8_t> reach_memo(st.flat.size(), 0);
            std::vector<NodeId> reach_path;
            auto reachable = [&](NodeId id) -> bool {
                if (!st.flat.is_live_node(id))
                    return false;
                reach_path.clear();
                NodeId cur = id;
                bool result = false;
                for (std::size_t n = 0; n <= st.flat.size(); ++n) {
                    if (cur == st.flat.root) {
                        result = true;
                        break;
                    }
                    if (cur < reach_memo.size() && reach_memo[cur] != 0) {
                        result = reach_memo[cur] == 1;
                        break;
                    }
                    if (!st.flat.is_live_node(cur))
                        break;
                    reach_path.push_back(cur);
                    const NodeId parent = st.flat.parent_of(cur);
                    if (parent == cur || parent == NULL_NODE)
                        break;
                    cur = parent;
                }
                for (auto pn : reach_path)
                    if (pn < reach_memo.size())
                        reach_memo[pn] = result ? 1 : 2;
                return result;
            };
            std::vector<NodeId> live;
            live.reserve(st.affected.size());
            for (auto id : st.affected) {
                if (reachable(id))
                    live.push_back(id);
            }
            st.affected.swap(live);
        }
    }
    // Re-infer each affected root once, skipping ancestors already in the cone and quoted datum.
    // Same order and diagnostics as the former body of TypeChecker::infer_flat_partial.
    void partial_reinfer_affected_roots(InferFlatPartialState& st, InferenceEngine& engine) {
        engine.seed_workspace_value_defines(st.flat, const_cast<StringPool&>(st.pool));
        // Issue #4682 step 5c: membership for the #656 ancestor dedupe, and a
        // marker telling infer_flat that this pass already seeded (re-seeding
        // per affected root was O(W) each; seed binds only unbound names, so a
        // repeat inside the same pass is a no-op).
        std::unordered_set<NodeId> affected_member(st.affected.begin(), st.affected.end());
        std::unordered_map<NodeId, std::uint32_t> affected_id_count;
        for (auto a : st.affected)
            ++affected_id_count[a];
        SeededPassMarker4682 seeded_marker(&engine);
        std::vector<std::uint8_t> anc_memo(st.flat.size(), 0);
        std::vector<NodeId> anc_path;
        // Issue #4527: roots actually re-inferred by this boundary (after
        // the ancestor dedupe). If the boundary demotes the production
        // export authority, these are exactly the subtrees that must not
        // survive clean-cached (see the re-dirty below).
        for (std::size_t ai = 0; ai < st.affected.size(); ++ai) {
            const auto id = st.affected[ai];
            if (id == aura::ast::NULL_NODE || id >= st.flat.size() || st.flat.is_free_slot(id))
                continue;
            // Issue #656: dedupe. If `id` has an ancestor in the affected
            // set, the ancestor's recursive walk will re-check `id` with
            // the correct env_/scope context. Without this dedupe, every
            // descendant node is processed as a SEPARATE engine.infer_flat
            // call, and the env_ (which is popped back to empty after each
            // Lambda scope exits) doesn't have the new Lambda's params
            // bound — so Variables in the new body get reported as
            // unbound. Symptom: test_issue_166 Test 3 fails on
            // `(mutate :set-body "g" "(lambda (x) (+ x 100))")` because
            // the selective recheck visits the new Lambda's body Variable
            // `x` without x being in env_. Fix: skip `id` if any ancestor
            // is also in the affected set.
            // Issue #4682 step 5c: one upward walk against a membership set
            // (was O(|affected|^2 * depth)). Same answer: the walk starts at
            // parent_of(id), so `id` itself never matches (other than via the
            // impossible cycle case, which the old loop also tolerated only for
            // bi != ai entries holding a different copy of id).
            bool ancestor_in_affected = false;
            {
                // Issue #4682: memo "this node or an ancestor is in affected"
                // (0 unknown, 1 yes, 2 no); shared spines are walked once.
                anc_path.clear();
                NodeId cur = st.flat.parent_of(id);
                std::size_t safety = 0;
                while (cur != aura::ast::NULL_NODE && cur < st.flat.size() &&
                       safety++ < st.flat.size()) {
                    if (affected_member.count(cur) != 0 &&
                        (cur != id || affected_id_count[cur] > 1)) {
                        ancestor_in_affected = true;
                        break;
                    }
                    if (anc_memo[cur] != 0) {
                        ancestor_in_affected = anc_memo[cur] == 1;
                        break;
                    }
                    anc_path.push_back(cur);
                    cur = st.flat.parent_of(cur);
                }
                for (auto pn : anc_path)
                    anc_memo[pn] = ancestor_in_affected ? 1 : 2;
            }
            if (ancestor_in_affected) {
                continue; // ancestor's recursive walk will cover us
            }
            // Issue #4914: a node under a Quote is datum, not code. The cone
            // can hold a quoted list's inner Call node (the rebind parse marks
            // every new node); inferring it as an application reported
            // `cannot apply non-function Int` for `(quote (1 2 3))` and failed
            // the production solve. Quote itself types the whole datum.
            {
                bool under_quote = false;
                NodeId cur = st.flat.parent_of(id);
                std::size_t safety = 0;
                while (cur != aura::ast::NULL_NODE && cur < st.flat.size() &&
                       safety++ < st.flat.size()) {
                    if (st.flat.get(cur).tag == aura::ast::NodeTag::Quote) {
                        under_quote = true;
                        break;
                    }
                    cur = st.flat.parent_of(cur);
                }
                if (under_quote)
                    continue;
            }
            // Issue #466: preserve ConstraintSystem across affected
            // nodes; first node full-solves + mark_clean, subsequent
            // nodes add_delta + solve_delta with touched-root reverify.
            engine.set_incremental_delta_mode(true, ai > 0);
            st.boundary_inferred_roots.push_back(id);
            auto type = engine.infer_flat(st.flat, const_cast<aura::ast::StringPool&>(st.pool), id,
                                          /*preserve_cs=*/ai > 0);
            st.max_narrow_evidence =
                std::max(st.max_narrow_evidence, engine.last_narrowing_evidence());
            if (type != st.types.dynamic_type()) {
                ++st.re_inferred;
            }
        }
    }
    // Fail-closed on dirty exhaustiveness, re-dirty demoted roots, and mirror the post-infer cone.
    // Same order and diagnostics as the former body of TypeChecker::infer_flat_partial.
    void partial_post_infer_mirror(InferFlatPartialState& st, InferenceEngine& engine) {
        // Issue #3005: post-re-infer Production / Full fail-closed on dirty
        // exhaustiveness cone. Uses updated match_info (pattern mutate) +
        // refreshed ADT constructors (variant mutate). Soft already observed
        // pre-infer; Quiet never reaches here with a non-empty cone.
        if (!st.adt_reverify.empty()) {
            const bool production = aura::compiler::typed_audit::production_defaults_active();
            auto* m =
                st.tc.metrics_ ? static_cast<struct CompilerMetrics*>(st.tc.metrics_) : nullptr;
            bool production_adt_fail = false;
            for (auto raw : st.adt_reverify) {
                const auto nid = static_cast<NodeId>(raw);
                if (nid == aura::ast::NULL_NODE || nid >= st.flat.size())
                    continue;
                if (!st.flat.has_match_info(nid))
                    continue;
                auto exh = check_match_exhaustiveness(st.flat, st.pool, st.types, nid);
                const bool unproven = exh.via_dynamic || !exh.missing_constructors.empty() ||
                                      (exh.checked && !exh.exhaustive);
                if (!unproven)
                    continue;
                if (production) {
                    production_adt_fail = true;
                    if (m) {
                        m->adt_exhaust_production_reject_total.fetch_add(1,
                                                                         std::memory_order_relaxed);
                        if (exh.via_dynamic)
                            m->adt_exhaust_dynamic_slide_prevented_total.fetch_add(
                                1, std::memory_order_relaxed);
                    }
                    auto msg = format_match_exhaustiveness_message(exh);
                    if (msg.empty())
                        msg = "match: exhaustiveness unproven after ADT/pattern mutate";
                    st.diag.report(aura::diag::Diagnostic(aura::diag::ErrorKind::TypeError, msg));
                }
            }
            if (production_adt_fail)
                st.tc.last_type_export_authoritative_ = false;
        }
        // Issue #4527: a production-face boundary that demoted the engine
        // type-export authority (the preserve_cs ground-join TypeError —
        // sticky AND — a first-node synthesis TypeError, or not-SOLVED)
        // must not leave the subtrees it just cleaned as cacheable types.
        // The hard-gate full recheck would otherwise cache-hit the join
        // committed in this same boundary (Void for the ground gate) and
        // drop the diagnostic as an empty collector. Re-dirty every
        // inferred root so the full walk re-derives and re-reports.
        // Soft/Off: engine authority is never demoted by the production
        // scans and the face guard keeps this a no-op (historical pass).
        if ((aura::compiler::typed_audit::production_defaults_active() ||
             aura::compiler::typed_audit::production_hard_face_active()) &&
            !engine.last_type_export_authoritative()) {
            for (auto root_id : st.boundary_inferred_roots) {
                if (root_id != aura::ast::NULL_NODE && root_id < st.flat.size())
                    st.flat.mark_subtree_dirty(root_id);
            }
        }
        // Issue #2516 phase 2 complete: re-infer finished; type_dep re-recorded
        // for visited nodes. Phase 3 mirror must see this post-infer cone.
        if (st.tc.metrics_) {
            static_cast<struct CompilerMetrics*>(st.tc.metrics_)
                ->type_dirty_txn_phase2_reinfer_total.fetch_add(1, std::memory_order_relaxed);
        }
        if (st.tc.on_touched_roots_snapshot_)
            st.tc.on_touched_roots_snapshot_(engine.constraint_touched_roots_size());
        // Issue #2516 phase 3 / #2191: mirror type cone (affected ∪ occurrence
        // Ifs) into dirty::DepGraph cascade AFTER re-infer so cascade sees the
        // post-infer affected set (not pre-invalidate stale). Empty cone →
        // zero cost (mirror_type_affected_to_cascade no-ops). Occurrence If
        // nodes stay in the cone when cascade also marks their blocks.
        {
            std::vector<NodeId> cone;
            cone.reserve(st.affected.size() + st.occurrence_targets.size());
            std::unordered_set<NodeId> seen;
            seen.reserve((st.affected.size() + st.occurrence_targets.size()) * 2);
            for (auto id : st.affected) {
                if (id == NULL_NODE || id >= st.flat.size())
                    continue;
                if (seen.insert(id).second)
                    cone.push_back(id);
            }
            for (auto id : st.occurrence_targets) {
                if (id == NULL_NODE || id >= st.flat.size())
                    continue;
                if (seen.insert(id).second)
                    cone.push_back(id);
            }
            // Issue #5876: a second post-mutate typecheck in the same boundary
            // (#3658) must not re-mirror — the first pass already placed the
            // IR marks for this mutation.
            const bool already_mirrored = st.tc.cone_mirror_already_mirrored(st.rec.mutation_id);
            std::size_t mirrored = 0;
            std::size_t cone_changed = 0;
            if (!already_mirrored) {
                // Issue #5876: mirror only cone nodes whose FORMATTED type moved
                // since the previous boundary typechecked them. Raw type ids are
                // useless here: each infer interns a fresh FUNC entry, so a
                // caller's lambda id changes even when its type is identical.
                // The baseline is the post-infer snapshot of the previous partial
                // typecheck (pre-infer snapshots are generation-stale because
                // set_child bumps the flat type cache). A node with no baseline
                // entry (new subtree) is mirrored — conservative.
                std::vector<NodeId> changed;
                changed.reserve(cone.size() + 8);
                for (auto id : cone) {
                    const auto tid = st.flat.type_id(id);
                    std::string now =
                        tid != 0
                            ? st.types.format_type(aura::core::TypeId{tid, st.types.generation()})
                            : std::string();
                    bool moved = true;
                    if (const std::string* prev = st.tc.cone_mirror_prev_type(id))
                        moved = (*prev != now);
                    if (!moved)
                        continue;
                    ++cone_changed;
                    changed.push_back(id);
                }
                // The mutated node and its subtree are structural: the body under
                // a Define was replaced even when the Define's own stamp is Void.
                if (st.rec.target_node != NULL_NODE && st.rec.target_node < st.flat.size()) {
                    std::unordered_set<NodeId> have(changed.begin(), changed.end());
                    std::vector<NodeId> stack{st.rec.target_node};
                    while (!stack.empty()) {
                        const NodeId id = stack.back();
                        stack.pop_back();
                        if (id == NULL_NODE || id >= st.flat.size())
                            continue;
                        if (!have.insert(id).second)
                            continue;
                        changed.push_back(id);
                        for (auto c : st.flat.get(id).children)
                            stack.push_back(c);
                    }
                }
                mirrored = dirty::mirror_type_affected_to_cascade(changed);
                st.tc.note_cone_mirror_placed(st.rec.mutation_id);
            }
            // Post-infer baseline for the next boundary (formatted types).
            st.tc.reset_cone_mirror_baseline(cone.size());
            for (auto id : cone) {
                if (id == NULL_NODE || id >= st.flat.size())
                    continue;
                const auto tid = st.flat.type_id(id);
                st.tc.record_cone_mirror_type(
                    id, tid != 0
                            ? st.types.format_type(aura::core::TypeId{tid, st.types.generation()})
                            : std::string());
            }
            // Issue #3120 / #3228: remirror persisted residual CastOp source
            // AST / containing blocks after the type-txn wipe — including
            // when the post-infer cone is empty (columnar under-mark). Soft
            // persist is empty → remirror no-ops. Reuses #3065 force_*.
            (void)dirty::remirror_persisted_residual_castops();
            // Issue #3347: re-infer consumed residual undermark; drop the
            // pending latch so commit_readiness / grant can succeed after
            // typecheck. Post-wipe remirror keeps persist in cone without
            // re-latching pending (only the C ABI force path latches).
            dirty::clear_residual_castop_undermark_pending();
            if (st.tc.metrics_) {
                auto* m = static_cast<struct CompilerMetrics*>(st.tc.metrics_);
                m->type_dirty_txn_phase3_mirror_total.fetch_add(1, std::memory_order_relaxed);
                m->type_dirty_txn_total.fetch_add(1, std::memory_order_relaxed);
                if (mirrored > 0)
                    m->type_dirty_cone_mirrored_total.fetch_add(mirrored,
                                                                std::memory_order_relaxed);
                // Issue #5876: how much of the type cone actually needed an
                // IR re-lower, and how much the type-stable filter skipped.
                m->type_cone_mirror_changed_total.fetch_add(cone_changed,
                                                            std::memory_order_relaxed);
                m->type_cone_mirror_skipped_unchanged_total.fetch_add(cone.size() - cone_changed,
                                                                      std::memory_order_relaxed);
                // Snapshot last union size for Agent (avg lives in dirty::).
                const auto avg_bp = static_cast<std::uint64_t>(
                    dirty::type_ir_cone_union_size_avg() * 100.0); // fixed-point ×100
                m->type_ir_cone_union_size_avg_x100.store(avg_bp, std::memory_order_relaxed);
            }
        }
    }
    // Fold the short-lived engine's stats into the checker and import its constraint delta.
    // Same order and diagnostics as the former body of TypeChecker::infer_flat_partial.
    void partial_accumulate_and_import(InferFlatPartialState& st, InferenceEngine& engine) {
        // Accumulate per-call engine stats into TypeChecker stats.
        auto es = engine.stats();
        st.stats.cache_hits += es.cache_hits;
        st.stats.cache_misses += es.cache_misses;
        st.stats.stale_cache += es.stale_cache;
        st.stats.gen_saved += es.gen_saved;
        // Issue #386: aggregate narrowing counters.
        st.stats.narrowing_applied += es.narrowing_applied;
        st.stats.narrowing_skipped += es.narrowing_skipped;
        st.stats.narrowing_reanalyzed += es.narrowing_reanalyzed;
        // Issue #338: aggregate and/or precision.
        st.stats.and_or_meet_uses += es.and_or_meet_uses;
        st.stats.and_or_join_uses += es.and_or_join_uses;
        // Issue #434: aggregate dirty recovery.
        st.stats.narrowing_dirty_recovery += es.narrowing_dirty_recovery;
        // Issue #390: aggregate schema cache.
        st.stats.schema_cache_lookups += es.schema_cache_lookups;
        st.stats.schema_cache_hits += es.schema_cache_hits;
        // Issue #281 / #340 / #1781 / #1872: predicate_memo_ stats from
        // the short-lived engine for this partial infer.
        st.stats.predicate_memo_hits += engine.predicate_memo_hits();
        st.stats.predicate_memo_misses += engine.predicate_memo_misses();
        st.stats.predicate_memo_evictions += engine.predicate_memo_evictions();
        st.stats.predicate_memo_partial_evictions += engine.predicate_memo_partial_evictions();
        // Issue #2514: sticky synth hard-fail outlives short-lived engine
        // so MutationBoundary / finish_mutate_hard_gate can force rollback
        // without soft partial recovery claiming Success.
        if (engine.linear_synth_hard_fail()) {
            st.tc.last_linear_synth_hard_fail_ = true;
            st.tc.last_linear_synth_violation_count_ += engine.linear_synth_violation_count();
        }
        if (engine.uncovered_bidirectional_tag_count() > 0) {
            st.tc.last_uncovered_bidirectional_tag_count_ +=
                engine.uncovered_bidirectional_tag_count();
            if (engine.uncovered_bidirectional_tag_hard_fail())
                st.tc.last_uncovered_bidirectional_tag_hard_fail_ = true;
        }
        // Issue #2359: snapshot memo epoch health for the Agent query
        // surface (engine dies at end of this partial; guard_infer_engine
        // may still hold a live memo on the Evaluator path).
        st.tc.last_predicate_memo_live_ = engine.predicate_memo_size();
        st.tc.last_predicate_memo_stale_vs_epoch_ = engine.predicate_memo_stale_vs_epoch();
        // Issue #411 follow-up #1: per_symbol / ancestor path
        // tracking already bumped on this infer_flat_partial
        // call (at the top of the function). The per-call
        // engine doesn't carry the per_symbol / ancestor
        // counts; we accumulate them on stats_ directly here.
        // Issue #627: capture narrowing evidence for post-mutate
        // lowering freshness + consistency observability.
        st.tc.last_partial_narrowing_evidence_ = st.max_narrow_evidence;
        if (st.tc.last_occurrence_refresh_count_ > 0 &&
            st.tc.last_partial_narrowing_evidence_ != 0 && st.tc.metrics_) {
            static_cast<struct CompilerMetrics*>(st.tc.metrics_)
                ->post_mutate_narrow_consistency_total.fetch_add(1, std::memory_order_relaxed);
        }
        // Issue #2180 / #2262: after EVERY successful infer_flat_partial,
        // import engine CS delta into the long-lived solve_delta_cs_ and
        // stash occurrence TypeIds. This is the single source of truth for
        // non-composite typed_mutate AND composite_txn_commit — never leave
        // solve_delta_cs_ empty after a partial that did real work.
        {
            st.solve_delta_cs.import_delta_marks_from(engine.constraint_system(), st.sink);
            g_partial_cs_import_total.fetch_add(1, std::memory_order_relaxed);
            if (st.tc.metrics_) {
                static_cast<struct CompilerMetrics*>(st.tc.metrics_)
                    ->partial_cs_import_total.fetch_add(1, std::memory_order_relaxed);
            }
            st.tc.last_occurrence_vars_.clear();
            st.tc.last_occurrence_vars_.reserve(st.occurrence_targets.size());
            std::unordered_set<std::uint32_t> seen_tid;
            for (auto id : st.occurrence_targets) {
                if (id == NULL_NODE || id >= st.flat.size())
                    continue;
                const auto raw = static_cast<std::uint32_t>(st.flat.get(id).type_id);
                if (raw == 0 || !seen_tid.insert(raw).second)
                    continue;
                const TypeId mapped = st.sink.map(TypeId{raw, st.types.generation()});
                if (mapped.valid())
                    st.tc.last_occurrence_vars_.push_back(mapped);
            }
            // Mark occurrence TypeIds as touched so the next
            // solve_delta_occurrence on solve_delta_cs_ is not greenfield.
            for (const auto& t : st.tc.last_occurrence_vars_) {
                if (t.valid())
                    st.solve_delta_cs.mark_touched_on_delta(t, /*occurrence_narrow=*/true);
            }
            st.tc.last_partial_cs_live_ =
                st.solve_delta_cs.is_dirty() || st.solve_delta_cs.touched_roots_size() > 0 ||
                st.solve_delta_cs.occurrence_priority_roots_size() > 0 ||
                st.solve_delta_cs.let_poly_dirty_roots_size() > 0 ||
                !st.tc.last_occurrence_vars_.empty() || st.re_inferred > 0;
            // Issue #3003: Production / Full + not SOLVED → no stash-as-live
            // (recover must not commit a half-solution). Repair surface
            // still imported above.
            st.tc.last_delta_solve_status_ = engine.last_solve_status();
            if (!engine.last_type_export_authoritative()) {
                st.tc.last_type_export_authoritative_ = false;
                st.tc.last_partial_cs_live_ = false;
                // Issue #3203: no live refined TypeId from a half-solved CS.
                st.tc.last_occurrence_vars_.clear();
                // Issue #3360: Soft TIMEOUT must not leave provisional
                // OccurrenceGoals Agent-visible via query:type.
                if (!aura::compiler::typed_audit::production_defaults_active()) {
                    (void)engine.constraint_system().discard_provisional_occurrence_goals();
                    aura::compiler::typed_audit::g_type_export_soft_refuse_observe_total.fetch_add(
                        1, std::memory_order_relaxed);
                }
            }
        }
    }
    // Re-simulate linear ownership on the dirty cone, then the full walk when production requires
    // it. Same order and diagnostics as the former body of TypeChecker::infer_flat_partial.
    void partial_revalidate_linear_ownership(InferFlatPartialState& st, InferenceEngine& engine) {
        // Issue #688 / #2460 Phase 2: OwnershipEnv re-sim on dirty linear set
        // during infer_flat_partial (before boundary-only Full audit).
        // Zero cost when no linear bindings in the dirty cone (AC5).
        // Soft/permissive: Warning + notes (AC3). production_defaults || strict:
        // TypeError + set_node_error so partial TC fails early (AC1).
        // Defense-in-depth: post_mutation validate_ownership_full + #2108 escape
        // hard-block still run at boundary (AC4).
        st.tc.last_partial_linear_revalidate_fail_ = false;
        bool cone_had_linear = false;
        if (st.flat.root != aura::ast::NULL_NODE && st.flat.root < st.flat.size()) {
            std::unordered_set<std::string, aura::core::TransparentStringHash, std::equal_to<>>
                linear_bindings;
            collect_linear_bindings_under_nodes(st.flat, st.pool, st.affected, linear_bindings);
            // Issue #2460 / #1458: also walk discover_linear_bindings_in_subtree
            // for each affected root (O(dirty) linear name discovery).
            for (auto nid : st.affected) {
                if (nid != aura::ast::NULL_NODE && nid < st.flat.size())
                    discover_linear_bindings_in_subtree(st.flat, st.pool, nid, linear_bindings);
            }
            if (st.rec.target_node != aura::ast::NULL_NODE && st.rec.target_node < st.flat.size()) {
                collect_linear_bindings_under_nodes(st.flat, st.pool, {st.rec.target_node},
                                                    linear_bindings);
                discover_linear_bindings_in_subtree(st.flat, st.pool, st.rec.target_node,
                                                    linear_bindings);
            }
            if (st.rec.parent_id != aura::ast::NULL_NODE && st.rec.parent_id < st.flat.size()) {
                collect_linear_bindings_under_nodes(st.flat, st.pool, {st.rec.parent_id},
                                                    linear_bindings);
                discover_linear_bindings_in_subtree(st.flat, st.pool, st.rec.parent_id,
                                                    linear_bindings);
            }
            // Issue #4682 fix 2: the rebound name is added even when nothing
            // marks it linear, which made every rebind walk the whole workspace
            // (validate_ownership from flat.root, O(W)). With no live linear-op
            // node and no discovered linear binding the name is not a linear
            // resource, so leave it out (the walk is skipped when the set ends
            // up empty).
            if (st.sym_for_lookup != aura::ast::INVALID_SYM &&
                (!linear_bindings.empty() || st.flat.has_linear_ops_live())) {
                const auto sym_name = std::string(st.pool.resolve(st.sym_for_lookup));
                if (!sym_name.empty())
                    linear_bindings.insert(sym_name);
            }
            for (const auto& name : st.occurrence_linear_dirty.ownership_dirty_bindings())
                linear_bindings.insert(name);
            cone_had_linear = !linear_bindings.empty();
            if (!linear_bindings.empty()) {
                std::vector<OwnershipNote> ownership_notes;
                const bool ownership_pass = OwnershipEnv::validate_ownership(
                    st.flat, st.pool, st.flat.root, linear_bindings, ownership_notes);
                record_linear_ownership_mutation_metrics(st.tc.metrics_, true, ownership_notes,
                                                         ownership_pass);
                if (st.tc.metrics_) {
                    auto* m = static_cast<struct CompilerMetrics*>(st.tc.metrics_);
                    m->linear_dirty_revalidate_count.fetch_add(1, std::memory_order_relaxed);
                    // Issue #2460: sibling counters for partial-infer ownership path.
                    m->linear_partial_revalidate_total.fetch_add(1, std::memory_order_relaxed);
                    // Issue #1531: validate_ownership already runs escape
                    // re-analysis; surface the counters here as well for
                    // dashboards that only watch the partial-infer path.
                    m->linear_escape_reanalysis_total.fetch_add(1, std::memory_order_relaxed);
                    m->ownership_dirty_revalidate_hits.fetch_add(linear_bindings.size(),
                                                                 std::memory_order_relaxed);
                    for (const auto& n : ownership_notes) {
                        if (n.kind == "escape-while-borrowed")
                            m->linear_escape_while_borrowed_total.fetch_add(
                                1, std::memory_order_relaxed);
                        else if (n.kind == "escape-after-move")
                            m->linear_escape_after_move_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
                    }
                }
                // Issue #2460: elevate ownership fail to partial TC fail signal
                // (not only metric bump / late boundary audit).
                if (!ownership_pass) {
                    st.tc.last_partial_linear_revalidate_fail_ = true;
                    const bool hard =
                        st.strict || aura::compiler::typed_audit::production_defaults_active();
                    const auto ek = hard ? ErrorKind::TypeError : ErrorKind::Warning;
                    if (st.tc.metrics_) {
                        auto* m = static_cast<struct CompilerMetrics*>(st.tc.metrics_);
                        m->linear_partial_revalidate_fail_total.fetch_add(
                            1, std::memory_order_relaxed);
                        if (hard)
                            m->linear_partial_revalidate_hard_fail_total.fetch_add(
                                1, std::memory_order_relaxed);
                    }
                    for (const auto& n : ownership_notes) {
                        st.diag.report(
                            aura::diag::Diagnostic(ek, n.message, aura::diag::SourceLocation{})
                                .with_blame(aura::diag::BlameInfo{aura::diag::BlameParty::System,
                                                                  "", "compile"})
                                .with_suggestion(
                                    "fix linear ownership in the dirty cone (move/drop/borrow "
                                    "order) before committing; see OwnershipNote kind=" +
                                    n.kind));
                        if (n.node != aura::ast::NULL_NODE && n.node < st.flat.size()) {
                            // Always stamp TypeError bit so partial TC / Guard see fail
                            // (matches #2357 set_node_error policy).
                            st.flat.set_node_error(n.node,
                                                   static_cast<std::uint8_t>(ErrorKind::TypeError));
                        }
                    }
                }
            }
        }
        // Issue #3295: dirty-only re-sim can miss cross-function / closure
        // linear flows (callee locals / closure captures outside the dirty
        // set). Production/Full forces the full ownership walk when the
        // escape gate or densify-pending is present; Soft observes only.
        // Issue #5880: a cone that itself carries a linear binding also gets
        // the full walk under Hard/Production — the dirty-only re-sim cannot
        // see a flow that leaves the cone (e.g. a closure-captured helper).
        const bool hard_linear = st.strict || aura::compiler::mutate_type_gate::is_hard() ||
                                 aura::compiler::typed_audit::production_defaults_active();
        const bool force_full_validate =
            aura::compiler::typed_audit::linear_force_full_validate_needed() ||
            (cone_had_linear && hard_linear);
        if (st.flat.root != aura::ast::NULL_NODE && st.flat.root < st.flat.size() &&
            force_full_validate) {
            std::vector<OwnershipNote> full_notes;
            const bool full_pass = OwnershipEnv::validate_ownership_full(st.flat, st.pool, st.types,
                                                                         st.flat.root, full_notes);
            record_linear_ownership_mutation_metrics(st.tc.metrics_, true, full_notes, full_pass);
            if (st.tc.metrics_) {
                auto* m = static_cast<struct CompilerMetrics*>(st.tc.metrics_);
                m->linear_post_mutation_full_validate_total.fetch_add(1, std::memory_order_relaxed);
                if (cone_had_linear && hard_linear)
                    m->linear_cone_full_walk_total.fetch_add(1, std::memory_order_relaxed);
            }
            if (!full_pass) {
                st.tc.last_partial_linear_revalidate_fail_ = true;
                const bool hard =
                    st.strict || aura::compiler::typed_audit::production_defaults_active();
                const auto ek = hard ? ErrorKind::TypeError : ErrorKind::Warning;
                if (st.tc.metrics_) {
                    auto* m = static_cast<struct CompilerMetrics*>(st.tc.metrics_);
                    m->linear_partial_revalidate_fail_total.fetch_add(1, std::memory_order_relaxed);
                    if (hard)
                        m->linear_partial_revalidate_hard_fail_total.fetch_add(
                            1, std::memory_order_relaxed);
                }
                for (const auto& n : full_notes) {
                    st.diag.report(
                        aura::diag::Diagnostic(ek, n.message, aura::diag::SourceLocation{})
                            .with_blame(aura::diag::BlameInfo{aura::diag::BlameParty::System, "",
                                                              "compile"})
                            .with_suggestion(
                                "fix linear ownership in the full scope (cross-function / "
                                "closure capture) before committing; see OwnershipNote kind=" +
                                n.kind));
                    if (n.node != aura::ast::NULL_NODE && n.node < st.flat.size()) {
                        st.flat.set_node_error(n.node,
                                               static_cast<std::uint8_t>(ErrorKind::TypeError));
                    }
                }
            }
        }
    }
    // Re-validate ADT exhaustiveness and publish the incremental recheck metrics.
    // Same order and diagnostics as the former body of TypeChecker::infer_flat_partial.
    void partial_finish_adt_and_metrics(InferFlatPartialState& st, InferenceEngine& engine) {
        // Issue #692: ADT DefineType + match exhaustiveness incremental
        // re-validation + pattern NarrowingRecord provenance refresh.
        {
            std::vector<NodeId> adt_roots;
            adt_roots.reserve(st.affected.size() + 2);
            for (auto id : st.affected)
                adt_roots.push_back(id);
            if (st.rec.target_node != NULL_NODE && st.rec.target_node < st.flat.size())
                adt_roots.push_back(st.rec.target_node);
            if (st.rec.parent_id != NULL_NODE && st.rec.parent_id < st.flat.size())
                adt_roots.push_back(st.rec.parent_id);
            revalidate_adt_typed_mutation_scope(st.flat, st.pool, st.types, adt_roots, st.rec,
                                                st.cache_epoch, st.tc.metrics_);
        }
        // Issue #1528 / #1923: lifetime re-infer node counter for O(delta)
        // dashboards (pairs with type_dep_graph expand + solve_delta
        // worklist prune metrics). Also record recheck ratio vs workspace
        // size and predicate_memo hit rate for AI multi-round gates.
        if (st.tc.metrics_) {
            auto* m = static_cast<struct CompilerMetrics*>(st.tc.metrics_);
            if (st.re_inferred > 0)
                m->incremental_reinfer_nodes_total.fetch_add(st.re_inferred,
                                                             std::memory_order_relaxed);
            // Affected-set size (pre-dedupe recheck frontier).
            m->incremental_recheck_affected_total.fetch_add(st.affected.size(),
                                                            std::memory_order_relaxed);
            const auto workspace = st.flat.size() > 0 ? st.flat.size() : 1;
            const auto ratio_bp =
                static_cast<std::uint64_t>((st.affected.size() * 10000ull) / workspace);
            m->incremental_recheck_ratio_bp.store(ratio_bp, std::memory_order_relaxed);
            // Predicate memo hit rate (engine-local for this partial call).
            const auto mh = engine.predicate_memo_hits();
            const auto mm = engine.predicate_memo_misses();
            const auto mden = mh + mm;
            if (mden > 0) {
                m->predicate_memo_hit_rate_bp.store((mh * 10000ull) / mden,
                                                    std::memory_order_relaxed);
            }
            m->predicate_memo_targeted_invalidations_total.fetch_add(
                engine.predicate_memo_targeted_invalidations(), std::memory_order_relaxed);
            // Issue #2104: also mirror engine selective total (cumulative per call).
            m->predicate_memo_selective_invalidate_total.fetch_add(
                engine.predicate_memo_selective_invalidate_total(), std::memory_order_relaxed);
            m->incremental_locality_minimal_recheck_wired.store(1, std::memory_order_relaxed);
        }
    }
} // namespace
std::size_t TypeChecker::infer_flat_partial(aura::ast::FlatAST& flat,
                                            const aura::ast::StringPool& pool,
                                            const aura::ast::MutationRecord& rec,
                                            aura::diag::DiagnosticCollector& diag,
                                            void* per_defuse_index_tracker,
                                            std::span<const aura::ast::MutationRecord> extra_recs) {
    TypeScratchScope scope(types, flat, /*enable_partial_scratch=*/true);
    InferFlatPartialState st{*this,
                             scope.types(),
                             scope.sink(),
                             flat,
                             pool,
                             rec,
                             diag,
                             per_defuse_index_tracker,
                             extra_recs,
                             stats_,
                             solve_delta_cs_,
                             type_module_src_,
                             type_sigs_,
                             strict_,
                             gradual_permissiveness_,
                             cache_epoch_,
                             registered_prim_probe_,
                             registered_prim_ctx_,
                             host_visible_names_,
                             host_name_set_};
    // Empty cone: the helper already published the vacuous counters.
    if (partial_collect_affected(st))
        return 0;
    partial_expand_affected_cone(st);
    // Issue #5321: publish the delta scope before the occurrence goals are
    // seeded, so the goal table stays inside the mutation's obligations.
    if (::std::getenv("AURA_MUTATE_DIAG_SCOPE") != nullptr) {
        publish_delta_scope(st.flat, static_cast<std::uint32_t>(st.rec.target_node),
                            static_cast<std::uint32_t>(st.rec.parent_id), st.affected);
    }
    partial_collect_occurrence_targets(st);
    if (delta_scope_active_) {
        std::vector<aura::ast::NodeId> scoped;
        scoped.reserve(st.occurrence_targets.size());
        for (auto id : st.occurrence_targets) {
            if (id == aura::ast::NULL_NODE || id >= st.flat.size())
                continue;
            const auto v = st.flat.get(id);
            const auto key = diag_loc_key(v.line, v.col);
            if (delta_scope_nodes_.count(static_cast<std::uint32_t>(id)) != 0 ||
                delta_scope_locs_.count(key) != 0)
                scoped.push_back(id);
        }
        st.occurrence_targets.swap(scoped);
    }
    partial_truncate_cone_and_invalidate(st);
    partial_note_linear_occurrence(st);
    // Per-call engine. Stack allocated, same as the previous inline body.
    InferenceEngine engine(scope.types(), diag);
    if (scope.active())
        scope.sink().set_normalizer([&engine](TypeId id) { return engine.normalize_for_sink(id); });
    if (delta_scope_active_)
        engine.set_diag_scope(&delta_scope_nodes_, &delta_scope_locs_);
    partial_bind_partial_engine(st, engine);
    partial_blame_and_selective_invalidate(st, engine);
    partial_renarrow_and_seed_adt(st, engine);
    partial_reinfer_affected_roots(st, engine);
    partial_post_infer_mirror(st, engine);
    partial_accumulate_and_import(st, engine);
    partial_revalidate_linear_ownership(st, engine);
    partial_finish_adt_and_metrics(st, engine);
    scope.commit();
    return st.re_inferred;
}
// ── Ownership Validation ────────────────────────────────────────
//
// Walks the AST post-mutation, re-simulates ownership flow for bindings
// in the dirty set, and reports violations. This detects:
//   - Use-after-move: a variable used after its value has been moved
//   - Double-borrow: mutable borrow after existing borrow
//   - Leaked linear resource: linear-typed binding not moved/dropped
//   - Invalid ownership state: any other inconsistency
//
// The validation uses a mimimal OwnershipEnv that only tracks bindings
// in the supplied set. Two callers:
//   - validate_ownership: post-mutation path, the set is the
//     dirty_bindings (bindings that just changed). Clean
//     bindings are assumed correct (validated at the last
//     full type-check pass).
//   - validate_ownership_full: full re-simulation path, the
//     set is all linear-typed bindings discovered by walking
//     the AST. Slower but catches cross-function / closure /
//     global-scope cases.
//
bool OwnershipEnv::validate_ownership(
    const FlatAST& flat, const StringPool& pool, NodeId root,
    const std::unordered_set<std::string, aura::core::TransparentStringHash, std::equal_to<>>&
        dirty_bindings,
    std::vector<OwnershipNote>& notes_out) {
    if (dirty_bindings.empty())
        return true;
    const bool own_ok = validate_ownership_impl(flat, pool, root, dirty_bindings, notes_out);
    // Issue #1531: always run AST escape re-analysis on dirty
    // linear bindings so escape-while-borrowed / escape-after-move
    // are caught even when the pure ownership walk passed.
    LinearEscapeAnalysisResult esc;
    const bool esc_ok =
        analyze_linear_escape_for_dirty(flat, pool, root, dirty_bindings, notes_out, esc);
    return own_ok && esc_ok;
}
// Issue #1531: AST-level escape re-analysis for dirty linear bindings.
// Simulates ownership state while walking, and flags escape sites:
//   - Variable used as Call/Apply arg while Borrowed/MutBorrowed
//   - Variable used after Move (escape-after-move, pairs with UAM)
// Escape sites: Call/Apply args (children[1..]), Lambda body return
// (last child of body if Variable), CellSet-like List forms are rare
// at AST so we focus on Call + Lambda return + Begin tail return.
bool analyze_linear_escape_for_dirty(
    const FlatAST& flat, const StringPool& pool, NodeId root,
    const std::unordered_set<std::string, aura::core::TransparentStringHash, std::equal_to<>>&
        dirty_bindings,
    std::vector<OwnershipNote>& notes_out, LinearEscapeAnalysisResult& out) {
    out = {};
    if (dirty_bindings.empty() || root == NULL_NODE || root >= flat.size())
        return true;
    out.bindings_scanned = dirty_bindings.size();
    out.dirty_revalidate_hits = dirty_bindings.size();
    out.escape_reanalysis_hits = 1;
    // Issue #4682 step 5: every state starts Owned and only Move/Borrow/
    // MutBorrow/Drop nodes change it, so with no live linear-op node (the
    // #4598 counter is a superset of what the walk can reach) no escape can
    // be reported. Skip the O(W) walk.
    if (!flat.has_linear_ops_live())
        return true;
    OwnershipEnv tmp;
    for (const auto& name : dirty_bindings)
        tmp.mark(name, OwnershipState::Owned);
    bool all_pass = true;
    auto note_escape = [&](NodeId id, const std::string& name, OwnershipState st,
                           const char* kind) {
        notes_out.push_back(
            {id, std::string(kind) + ": " + name + " is " + tmp.state_name(st), kind});
        all_pass = false;
        if (std::string_view(kind) == "escape-while-borrowed") {
            ++out.escape_while_borrowed;
            out.escape_while_borrowed_bindings.insert(name); // Issue #2263
        } else if (std::string_view(kind) == "escape-after-move") {
            ++out.escape_after_move;
            out.escape_after_move_bindings.insert(name); // Issue #2263
        }
        ++out.escape_sites;
    };
    auto apply_own = [&](NodeTag tag, const std::string& name) {
        switch (tag) {
            case NodeTag::Move:
                tmp.mark(name, OwnershipState::Moved);
                break;
            case NodeTag::Borrow:
                tmp.mark(name, OwnershipState::Borrowed);
                break;
            case NodeTag::MutBorrow:
                tmp.mark(name, OwnershipState::MutBorrowed);
                break;
            case NodeTag::Drop:
                tmp.mark(name, OwnershipState::Moved);
                break;
            default:
                break;
        }
    };
    auto check_escape_use = [&](NodeId id, const std::string& name) {
        if (dirty_bindings.count(name) == 0)
            return;
        auto st = tmp.get(name);
        if (st == OwnershipState::Moved) {
            note_escape(id, name, st, "escape-after-move");
        } else if (st == OwnershipState::Borrowed || st == OwnershipState::MutBorrowed) {
            note_escape(id, name, st, "escape-while-borrowed");
        }
        // Owned at escape site is a transfer (OK for Call) or
        // leak detection is handled by validate_ownership_impl.
    };
    auto walk = [&](this const auto& self, NodeId id) -> void {
        if (id == NULL_NODE || id >= flat.size())
            return;
        auto v = flat.get(id);
        // Ownership ops first (update state, do not treat as escape).
        if (v.tag == NodeTag::Move || v.tag == NodeTag::Borrow || v.tag == NodeTag::MutBorrow ||
            v.tag == NodeTag::Drop) {
            if (!v.children.empty()) {
                auto inner = flat.get(v.child(0));
                if (inner.tag == NodeTag::Variable && inner.sym_id != INVALID_SYM) {
                    auto name = std::string(pool.resolve(inner.sym_id));
                    if (dirty_bindings.count(name))
                        apply_own(v.tag, name);
                } else if (v.child(0) != NULL_NODE) {
                    self(v.child(0));
                }
            }
            return;
        }
        // Call application: (f a b ...) — args escape.
        if (v.tag == NodeTag::Call) {
            // children[0] = callee; [1..] = args (escape sites).
            for (std::size_t i = 0; i < v.children.size(); ++i) {
                auto cid = v.child(i);
                if (cid == NULL_NODE)
                    continue;
                if (i == 0) {
                    self(cid); // walk callee first
                    continue;
                }
                auto cv = flat.get(cid);
                if (cv.tag == NodeTag::Variable && cv.sym_id != INVALID_SYM) {
                    auto name = std::string(pool.resolve(cv.sym_id));
                    check_escape_use(cid, name);
                } else {
                    self(cid);
                }
            }
            return;
        }
        // Lambda body: last expression is the return escape site.
        if (v.tag == NodeTag::Lambda) {
            // Body is typically children[0] (params in param_data_).
            if (!v.children.empty() && v.child(0) != NULL_NODE) {
                auto body = v.child(0);
                self(body);
                // If body is Begin, tail is last child; else body itself.
                auto bv = flat.get(body);
                NodeId ret = body;
                if (bv.tag == NodeTag::Begin && !bv.children.empty())
                    ret = bv.child(bv.children.size() - 1);
                if (ret != NULL_NODE && ret < flat.size()) {
                    auto rv = flat.get(ret);
                    if (rv.tag == NodeTag::Variable && rv.sym_id != INVALID_SYM) {
                        auto name = std::string(pool.resolve(rv.sym_id));
                        check_escape_use(ret, name);
                    }
                }
            }
            return;
        }
        // Generic walk children.
        for (auto cid : v.children) {
            if (cid != NULL_NODE)
                self(cid);
        }
    };
    walk(root);
    return all_pass;
}
// Issue #2563 / #2612 / #2623: cone-capped cross-closure linear escape discovery.
// Free use of a dirty linear binding inside a Lambda body (not a param) is an
// escape site. Depth 0 disables (zero cost). Depth 1 skips nested Lambda enter
// (legacy #2563). Depth ≥2 enters nested Lambda bodies up to hard max 3 (#2623).
// cone_cap limits nodes scanned (respects #2560 soft/hard); truncation is
// reported via cap_truncations (caller fail-closes under hard — #2623).
bool discover_cross_closure_linear_escapes(
    const FlatAST& flat, const StringPool& pool,
    const std::unordered_set<std::string, aura::core::TransparentStringHash, std::equal_to<>>&
        dirty_bindings,
    std::size_t cone_cap, CrossClosureEscapeResult& out) {
    out = {};
    // Issue #2623: honor 0 (disable) and clamp to hard max 3 (not force to 1).
    const int raw_depth = aura::compiler::typed_audit::linear_cross_closure_depth_cap();
    const int depth = std::max(0, std::min(3, raw_depth));
    out.depth_cap = static_cast<std::size_t>(depth);
    // Issue #2623 AC5: depth 0 → zero-cost no discovery.
    if (depth <= 0 || dirty_bindings.empty() || flat.size() == 0)
        return true;
    const std::size_t limit = cone_cap == 0 ? flat.size() : std::min(flat.size(), cone_cap);
    if (cone_cap != 0 && flat.size() > cone_cap)
        out.cap_truncations = 1;
    // Frame: body root + param set + remaining depth budget for nested entry.
    // depth=1 → skip nested Lambda (legacy #2563 one-level).
    // depth>=2 → enter nested Lambda bodies while depth_remaining >= 2
    // (depth 3 allows two nested levels; still cone-bounded via nodes_scanned).
    struct WalkFrame {
        NodeId id;
        std::unordered_set<std::string> params;
        int depth_remaining = 1;
        bool is_nested_entry = false; // true when entered via nested Lambda
    };
    auto walk_body = [&](NodeId body, std::unordered_set<std::string> params, int depth_remaining) {
        std::vector<WalkFrame> stack;
        if (body != NULL_NODE && body < flat.size())
            stack.push_back(WalkFrame{body, std::move(params), depth_remaining, false});
        while (!stack.empty()) {
            auto fr = std::move(stack.back());
            stack.pop_back();
            const auto id = fr.id;
            if (id == NULL_NODE || id >= flat.size())
                continue;
            ++out.nodes_scanned;
            // Soft cone: stop body walk when nodes_scanned hits hard-ish bound.
            // Issue #2612 / #2563 / #2623: never O(workspace) — same 4× cone_cap budget.
            if (cone_cap != 0 && out.nodes_scanned > cone_cap * 4) {
                // Truncation under nested walk still counts as cap trunc.
                if (out.cap_truncations == 0)
                    out.cap_truncations = 1;
                break;
            }
            auto v = flat.get(id);
            if (v.tag == NodeTag::Lambda) {
                // Issue #2612 / #2623: nested Lambda levels under depth_cap>=2.
                // Free-capture for the nested site uses *nested* params only (outer
                // bindings remain free if not nested params — classic free capture).
                if (fr.depth_remaining >= 2) {
                    std::unordered_set<std::string> nested_params;
                    for (auto ps : v.params) {
                        if (ps == INVALID_SYM)
                            continue;
                        nested_params.insert(std::string(pool.resolve(ps)));
                    }
                    ++out.depth2_entries;
                    ++out.sites_scanned;
                    if (!v.children.empty() && v.child(0) != NULL_NODE) {
                        stack.push_back(WalkFrame{v.child(0), std::move(nested_params),
                                                  fr.depth_remaining - 1, /*nested=*/true});
                    }
                }
                // depth 1 (or after nesting budget exhausted): do not walk Lambda
                // node children as plain tree
                continue;
            }
            if (v.tag == NodeTag::Variable && v.sym_id != INVALID_SYM) {
                auto name = std::string(pool.resolve(v.sym_id));
                if (dirty_bindings.count(name) && fr.params.count(name) == 0) {
                    ++out.escape_sites;
                    if (fr.is_nested_entry)
                        ++out.depth2_escape_sites;
                }
                continue;
            }
            for (auto cid : v.children) {
                if (cid != NULL_NODE && cid < flat.size())
                    stack.push_back(
                        WalkFrame{cid, fr.params, fr.depth_remaining, fr.is_nested_entry});
            }
        }
    };
    for (NodeId id = 0; id < limit; ++id) {
        auto v = flat.get(id);
        if (v.tag != NodeTag::Lambda)
            continue;
        ++out.sites_scanned;
        std::unordered_set<std::string> params;
        for (auto ps : v.params) {
            if (ps == INVALID_SYM)
                continue;
            params.insert(std::string(pool.resolve(ps)));
        }
        if (!v.children.empty() && v.child(0) != NULL_NODE)
            walk_body(v.child(0), std::move(params), static_cast<int>(out.depth_cap));
    }
    return out.escape_sites == 0;
}
// Issue #117: full re-simulation mode. Walks the AST to
// discover ALL linear-typed bindings (not just dirty ones)
// and validates them as a single pass. Catches cross-function
// / closure / global-scope ownership flows that the dirty
// path misses.
//
// Linear bindings are discovered by walking the AST via set
// union of several sources (defense in depth, Issue #1387 /
// #1410 / #1417):
//   1. Syntactic `(Linear e)` wrapper on the let value
//   2. Type-driven: let-value / Let-node `flat.type_id` is
//      registered linear in `reg` (`register_linear` /
//      `linear_of`)
//   3. TypeAnnotation value: annotation node type_id, inner
//      expr type_id, or registry lookup of the annotation
//      type name (`(: LinearNumber 5)` style)
// Requires a prior infer_flat (or test stamp) to populate
// type_ids for patterns 2–3. The `reg` parameter is required.
bool OwnershipEnv::validate_ownership_full(const FlatAST& flat, const StringPool& pool,
                                           const TypeRegistry& reg, NodeId root,
                                           std::vector<OwnershipNote>& notes_out) {
    // Returns true if raw TypeId index is a linear type in reg.
    auto type_is_linear = [&](std::uint32_t raw_tid) -> bool {
        if (raw_tid == 0)
            return false;
        aura::core::TypeId ty_id{raw_tid};
        return reg.linear_of(ty_id) != nullptr;
    };
    // Issue #1417: does this expression node carry a linear type?
    // Covers stamped type_id, TypeAnnotation name lookup, and
    // nested TypeAnnotation inner types.
    auto node_carries_linear_type = [&](NodeId nid) -> bool {
        if (nid == NULL_NODE || nid >= flat.size())
            return false;
        if (type_is_linear(flat.type_id(nid)))
            return true;
        auto nv = flat.get(nid);
        if (nv.tag == NodeTag::TypeAnnotation) {
            // (: TypeName e) / check-form: resolve TypeName in reg.
            if (nv.sym_id != INVALID_SYM) {
                auto tname = std::string(pool.resolve(nv.sym_id));
                if (!tname.empty()) {
                    auto looked = reg.lookup_type(tname);
                    if (looked.valid() && reg.linear_of(looked) != nullptr)
                        return true;
                }
            }
            // Inner expr may be the stamped linear carrier.
            if (!nv.children.empty() && nv.child(0) != NULL_NODE &&
                type_is_linear(flat.type_id(nv.child(0))))
                return true;
        }
        return false;
    };
    // Issue #4682: discovery can only find Let bindings whose value is a
    // syntactic Linear node (counted by the #4598 live counter) or carries a
    // registered Linear type. With neither, it finds nothing → true.
    // Issue #5533: a Linear type registered anywhere in the process is not
    // evidence this flat has a linear binding. Skip the module walk when
    // this flat has neither a live Linear/Move/Borrow/Drop node nor a
    // stamped Linear TypeId.
    if (!flat.has_linear_ops_live() && !flat.has_linear_type_stamp())
        return true;
    std::unordered_set<std::string, aura::core::TransparentStringHash, std::equal_to<>>
        linear_bindings;
    auto discover = [&](this auto&& self, NodeId id) {
        if (id == NULL_NODE || id >= flat.size())
            return;
        auto v = flat.get(id);
        if ((v.tag == NodeTag::Let || v.tag == NodeTag::Define) && v.sym_id != INVALID_SYM) {
            // Pattern 1 (Issue #147/#117): syntactic Linear
            // wrapper. (let ((x (Linear e))) ...) — x is linear.
            bool is_linear = false;
            if (!v.children.empty() && v.child(0) != NULL_NODE &&
                flat.get(v.child(0)).tag == NodeTag::Linear) {
                is_linear = true;
            }
            // Pattern 2 (Issue #1387/#1410): type-driven on the
            // let value (including TypeAnnotation carriers).
            if (!is_linear && !v.children.empty() && v.child(0) != NULL_NODE) {
                if (node_carries_linear_type(v.child(0)))
                    is_linear = true;
            }
            // Pattern 3 (Issue #1417): Let node itself stamped
            // with a linear type_id (post-infer often stamps
            // the binding site as well as the value).
            if (!is_linear && type_is_linear(flat.type_id(id)))
                is_linear = true;
            if (is_linear) {
                auto name = std::string(pool.resolve(v.sym_id));
                if (!name.empty())
                    linear_bindings.insert(name);
            }
        }
        // Recurse.
        for (auto c : v.children)
            self(c);
    };
    discover(root);
    if (linear_bindings.empty())
        return true;
    return validate_ownership_impl(flat, pool, root, linear_bindings, notes_out);
}
// Shared implementation of the post-hoc ownership walk.
// The original `validate_ownership` and the new
// `validate_ownership_full` both call this; the difference is
// just which set of bindings to track (dirty-only vs. all
// linear-typed).
//
// `dirty_bindings` here is a misnomer inherited from the
// historical API; in the full-re-simulation path it's really
// "all linear-typed bindings", and in the post-mutation path
// it's the dirty set. The walk is identical.
bool OwnershipEnv::validate_ownership_impl(
    const FlatAST& flat, const StringPool& pool, NodeId root,
    const std::unordered_set<std::string, aura::core::TransparentStringHash, std::equal_to<>>&
        dirty_bindings,
    std::vector<OwnershipNote>& notes_out) {
    // Build a temporary ownership environment from scratch, seeded with
    // Owned for all dirty bindings. This gives us a clean starting point
    // to detect violations.
    OwnershipEnv tmp_env;
    for (auto& name : dirty_bindings) {
        tmp_env.mark(name, OwnershipState::Owned);
    }
    // Issue #74: scope-aware tracking. The previous implementation
    // walked ops in a flat list, ignoring scope nesting. As a result,
    // a linear resource declared in a let body that was never moved
    // before the let ended was silently passed (the final-Owned
    // check was a no-op comment). We now maintain a scope stack so
    // that on scope exit, we can detect linear bindings that ended
    // in Owned state (i.e., never moved or dropped) and report them
    // as leaked-linear.
    //
    // Scope structure:
    //   - Each Let (body) introduces a new scope
    //   - Each Lambda body is a new scope
    //   - Each If then/else branch is a new scope
    //   - The whole Begin is one scope (per-expression scopes would
    //     be too granular for typical Lisp code)
    struct ScopeInfo {
        NodeId exit_node = NULL_NODE;               // node that ends this scope
        std::unordered_set<std::string> introduced; // bindings declared here
    };
    std::vector<ScopeInfo> scope_stack;
    scope_stack.push_back({root, {}}); // root scope ends at root
    bool all_pass = true;
    // Helper: process an op and update state.
    auto apply_op = [&](NodeId op_node, NodeTag op_type, const std::string& target_var) -> void {
        switch (op_type) {
            case NodeTag::Move:
                if (!tmp_env.can_move(target_var)) {
                    auto st = tmp_env.get(target_var);
                    notes_out.push_back(
                        {op_node, "use-after-move: " + target_var + " is " + tmp_env.state_name(st),
                         "use-after-move"});
                    all_pass = false;
                }
                tmp_env.mark(target_var, OwnershipState::Moved);
                break;
            case NodeTag::Borrow:
                if (!tmp_env.can_borrow(target_var)) {
                    auto st = tmp_env.get(target_var);
                    std::string kind;
                    if (st == OwnershipState::MutBorrowed)
                        kind = "double-borrow";
                    else
                        kind = "invalid-state";
                    notes_out.push_back({op_node,
                                         "immutable borrow of " + target_var +
                                             " denied — current state: " + tmp_env.state_name(st),
                                         kind});
                    all_pass = false;
                }
                tmp_env.mark(target_var, OwnershipState::Borrowed);
                break;
            case NodeTag::MutBorrow:
                if (!tmp_env.can_mut_borrow(target_var)) {
                    auto st = tmp_env.get(target_var);
                    std::string kind;
                    if (st == OwnershipState::Borrowed || st == OwnershipState::MutBorrowed)
                        kind = "double-borrow";
                    else
                        kind = "invalid-state";
                    notes_out.push_back({op_node,
                                         "mutable borrow of " + target_var +
                                             " denied — current state: " + tmp_env.state_name(st),
                                         kind});
                    all_pass = false;
                }
                tmp_env.mark(target_var, OwnershipState::MutBorrowed);
                break;
            case NodeTag::Drop:
                if (!tmp_env.can_drop(target_var)) {
                    auto st = tmp_env.get(target_var);
                    notes_out.push_back(
                        {op_node, "cannot drop " + target_var + " — " + tmp_env.state_name(st),
                         "leaked-linear"});
                    all_pass = false;
                }
                tmp_env.mark(target_var, OwnershipState::Moved);
                break;
            default:
                break;
        }
    };
    // Helper: pop a scope and check for leaks.
    auto pop_scope = [&]() -> void {
        if (scope_stack.size() <= 1)
            return; // never pop root
        auto info = scope_stack.back();
        scope_stack.pop_back();
        for (auto& name : info.introduced) {
            // Only check linear bindings that are in the dirty set
            // (other bindings are not under ownership simulation).
            if (dirty_bindings.count(name) == 0)
                continue;
            auto st = tmp_env.get(name);
            if (st == OwnershipState::Owned) {
                // Linear resource declared in this scope was never
                // moved or dropped. That's a leak.
                notes_out.push_back({info.exit_node,
                                     "leaked linear resource: " + name +
                                         " (never moved or dropped at end of scope)",
                                     "leaked-linear"});
                all_pass = false;
            }
        }
    };
    // Issue #5946: interprocedural "consumes parameter i" summaries,
    // recursive-lambda detection (named let / letrec), and loop-move checks.
    std::unordered_map<std::string, std::vector<std::pair<std::size_t, std::string>>> fn_params;
    std::unordered_map<std::string, NodeId> fn_body;
    for (NodeId nid = 0; nid < flat.size(); ++nid) {
        if (flat.tag(nid) != NodeTag::Define)
            continue;
        const auto dv = flat.get(nid);
        if (dv.sym_id == INVALID_SYM || dv.children.empty())
            continue;
        const auto lv = flat.get(dv.child(0));
        if (lv.tag != NodeTag::Lambda)
            continue;
        std::string fname(pool.resolve(dv.sym_id));
        std::vector<std::pair<std::size_t, std::string>> ps;
        for (std::size_t i = 0; i < lv.params.size(); ++i)
            if (lv.params[i] != INVALID_SYM)
                ps.push_back({i, std::string(pool.resolve(lv.params[i]))});
        fn_params[fname] = std::move(ps);
        fn_body[fname] = dv.child(0);
    }
    auto subtree_moves_name = [&](this const auto& self, NodeId id,
                                  std::string_view pname) -> bool {
        if (id == NULL_NODE || id >= flat.size())
            return false;
        const auto v = flat.get(id);
        if (v.tag == NodeTag::Move || v.tag == NodeTag::Drop) {
            if (!v.children.empty()) {
                const auto iv = flat.get(v.child(0));
                if (iv.tag == NodeTag::Variable && iv.sym_id != INVALID_SYM &&
                    pool.resolve(iv.sym_id) == pname)
                    return true;
            }
        }
        for (auto c : v.children)
            if (self(c, pname))
                return true;
        return false;
    };
    std::unordered_map<std::string, std::unordered_set<std::size_t>,
                       aura::core::TransparentStringHash, std::equal_to<>>
        consumes;
    for (const auto& [fname, ps] : fn_params) {
        for (const auto& [idx, pname] : ps)
            if (subtree_moves_name(fn_body[fname], pname))
                consumes[fname].insert(idx);
    }
    // Transitive: a callee forwarding a parameter to a consuming callee.
    for (int iter = 0; iter < 3; ++iter) {
        for (const auto& [fname, ps] : fn_params) {
            const NodeId body = fn_body[fname];
            std::function<void(NodeId)> scan = [&](NodeId id) {
                if (id == NULL_NODE || id >= flat.size())
                    return;
                const auto v = flat.get(id);
                if (v.tag == NodeTag::Call && !v.children.empty()) {
                    const auto callee = flat.get(v.child(0));
                    if (callee.tag == NodeTag::Variable && callee.sym_id != INVALID_SYM) {
                        auto cit = consumes.find(pool.resolve(callee.sym_id));
                        if (cit != consumes.end()) {
                            for (auto idx : cit->second) {
                                if (idx + 1 >= v.children.size())
                                    continue;
                                const auto av = flat.get(v.child(idx + 1));
                                if (av.tag != NodeTag::Variable || av.sym_id == INVALID_SYM)
                                    continue;
                                const auto an = pool.resolve(av.sym_id);
                                for (const auto& [pi, pname] : ps)
                                    if (pname == an)
                                        consumes[fname].insert(pi);
                            }
                        }
                    }
                }
                for (auto c : v.children)
                    scan(c);
            };
            scan(body);
        }
    }
    std::unordered_set<NodeId> recursive_lambdas;
    for (NodeId nid = 0; nid < flat.size(); ++nid) {
        if (flat.tag(nid) != NodeTag::LetRec)
            continue;
        const auto lr = flat.get(nid);
        if (lr.sym_id == INVALID_SYM || lr.children.empty())
            continue;
        const auto lv = flat.get(lr.child(0));
        if (lv.tag != NodeTag::Lambda)
            continue;
        const auto lname = pool.resolve(lr.sym_id);
        std::function<bool(NodeId)> refs = [&](NodeId id) -> bool {
            if (id == NULL_NODE || id >= flat.size())
                return false;
            const auto v = flat.get(id);
            if (v.tag == NodeTag::Variable && v.sym_id != INVALID_SYM &&
                pool.resolve(v.sym_id) == lname)
                return true;
            for (auto c : v.children)
                if (refs(c))
                    return true;
            return false;
        };
        if (refs(lr.child(0)))
            recursive_lambdas.insert(lr.child(0));
    }
    std::vector<std::uint8_t> sym_dirty_memo; // 0 unknown, 1 no, 2 yes
    auto sym_is_dirty = [&](SymId sym) -> bool {
        const auto i = static_cast<std::size_t>(sym);
        if (i >= sym_dirty_memo.size())
            sym_dirty_memo.resize(i + ::aura::scale::kBits64, 0);
        auto& m = sym_dirty_memo[i];
        if (m == 0) {
            const auto nm = pool.resolve(sym);
            m = (!nm.empty() && dirty_bindings.count(nm) > 0) ? 2 : 1;
        }
        return m == 2;
    };
    // Recursive walker.
    auto walk = [&](this const auto& self, NodeId id) -> void {
        if (id >= flat.size())
            return;
        auto v = flat.get(id);
        // Process op nodes (Move/Borrow/MutBorrow/Drop).
        // Issue #1458: do not fall through to Variable "use"
        // checks on the move target — that would false-positive
        // use-after-move on the move itself.
        if (v.tag == NodeTag::Move || v.tag == NodeTag::Borrow || v.tag == NodeTag::MutBorrow ||
            v.tag == NodeTag::Drop) {
            if (!v.children.empty()) {
                auto inner_v = flat.get(v.child(0));
                if (inner_v.tag == NodeTag::Variable) {
                    auto var_name = std::string(pool.resolve(inner_v.sym_id));
                    if (dirty_bindings.count(var_name)) {
                        apply_op(id, v.tag, var_name);
                    }
                } else if (v.child(0) != NULL_NODE) {
                    // Nested forms under ownership ops (rare).
                    self(v.child(0));
                }
            }
            return;
        }
        // Issue #1458: Variable use of a moved linear binding.
        // can_use allows Owned | Borrowed; Moved / MutBorrowed fail.
        if (v.tag == NodeTag::Variable && v.sym_id != INVALID_SYM) {
            // Issue #4682 step 5: memo the dirty-set membership per SymId
            // (names are interned, so SymId -> name is a function).
            if (!sym_is_dirty(v.sym_id))
                return;
            auto var_name = std::string(pool.resolve(v.sym_id));
            if (!var_name.empty() && dirty_bindings.count(var_name) > 0) {
                if (!tmp_env.can_use(var_name)) {
                    auto st = tmp_env.get(var_name);
                    notes_out.push_back(
                        {id, "use-after-move: " + var_name + " is " + tmp_env.state_name(st),
                         "use-after-move"});
                    all_pass = false;
                }
            }
            return;
        }
        // Issue #5946: calls to a function that consumes a parameter move
        // the corresponding linear argument at the call site.
        if (v.tag == NodeTag::Call && !v.children.empty()) {
            const auto callee = flat.get(v.child(0));
            std::string fname;
            if (callee.tag == NodeTag::Variable && callee.sym_id != INVALID_SYM)
                fname = std::string(pool.resolve(callee.sym_id));
            self(v.child(0));
            for (std::size_t ci = 1; ci < v.children.size(); ++ci)
                if (v.child(ci) != NULL_NODE)
                    self(v.child(ci));
            // Issue #6310 / #5947: channel:send consumes its linear payload
            // (argument index 1 -> child 2) and rejects borrowed/moved values.
            if (fname == "channel:send" && v.children.size() >= 3) {
                const auto payload_v = flat.get(v.child(2));
                if (payload_v.tag == NodeTag::Variable && payload_v.sym_id != INVALID_SYM) {
                    const auto pname = std::string(pool.resolve(payload_v.sym_id));
                    if (dirty_bindings.count(pname) != 0) {
                        if (!tmp_env.can_move(pname)) {
                            const auto st = tmp_env.get(pname);
                            notes_out.push_back(
                                {v.id,
                                 "use-after-move: cannot channel:send " + pname + " — " + pname +
                                     " is " + tmp_env.state_name(st),
                                 st == OwnershipState::Borrowed || st == OwnershipState::MutBorrowed
                                     ? "borrow-across-fiber"
                                     : "use-after-move"});
                            all_pass = false;
                        }
                        tmp_env.mark(pname, OwnershipState::Moved);
                    }
                }
            }
            // Issue #6310 / #5947: fiber:spawn transfers captured outer linear
            // bindings to the child fiber and rejects borrows crossing the fiber
            // boundary.
            if ((fname == "fiber:spawn" || fname == "fiber-spawn") && v.children.size() >= 2) {
                std::unordered_set<std::string> lambda_locals;
                std::unordered_set<std::string> captured_linear;
                std::unordered_set<std::string> borrowed_in_fiber;
                const auto spawn_arg = v.child(1);
                if (spawn_arg != NULL_NODE && spawn_arg < flat.size()) {
                    const auto sv = flat.get(spawn_arg);
                    if (sv.tag == NodeTag::Lambda) {
                        for (const auto ps : sv.params)
                            if (ps != INVALID_SYM)
                                lambda_locals.insert(std::string(pool.resolve(ps)));
                    }
                    std::function<void(NodeId)> scan_capture = [&](NodeId nid) {
                        if (nid == NULL_NODE || nid >= flat.size())
                            return;
                        const auto nv = flat.get(nid);
                        if ((nv.tag == NodeTag::Let || nv.tag == NodeTag::Define) &&
                            nv.sym_id != INVALID_SYM) {
                            lambda_locals.insert(std::string(pool.resolve(nv.sym_id)));
                        }
                        if ((nv.tag == NodeTag::Borrow || nv.tag == NodeTag::MutBorrow) &&
                            !nv.children.empty()) {
                            const auto iv = flat.get(nv.child(0));
                            if (iv.tag == NodeTag::Variable && iv.sym_id != INVALID_SYM) {
                                const auto nm = std::string(pool.resolve(iv.sym_id));
                                if (dirty_bindings.count(nm) != 0 && lambda_locals.count(nm) == 0)
                                    borrowed_in_fiber.insert(nm);
                            }
                        }
                        if (nv.tag == NodeTag::Variable && nv.sym_id != INVALID_SYM) {
                            const auto nm = std::string(pool.resolve(nv.sym_id));
                            if (dirty_bindings.count(nm) != 0 && lambda_locals.count(nm) == 0)
                                captured_linear.insert(nm);
                        }
                        for (const auto ch : nv.children)
                            scan_capture(ch);
                    };
                    scan_capture(spawn_arg);
                }
                for (const auto& bname : borrowed_in_fiber) {
                    notes_out.push_back({v.id,
                                         "borrow-across-fiber: cannot borrow outer linear " +
                                             bname + " inside fiber:spawn",
                                         "borrow-across-fiber"});
                    all_pass = false;
                }
                for (const auto& cname : captured_linear) {
                    if (tmp_env.get(cname) == OwnershipState::Owned)
                        tmp_env.mark(cname, OwnershipState::Moved);
                }
            }
            auto cit = consumes.find(fname);
            if (cit != consumes.end()) {
                for (auto idx : cit->second) {
                    if (idx + 1 >= v.children.size())
                        continue;
                    const auto av = flat.get(v.child(idx + 1));
                    if (av.tag != NodeTag::Variable || av.sym_id == INVALID_SYM)
                        continue;
                    const auto an = std::string(pool.resolve(av.sym_id));
                    if (dirty_bindings.count(an) == 0)
                        continue;
                    if (!tmp_env.can_move(an)) {
                        auto st = tmp_env.get(an);
                        notes_out.push_back(
                            {v.id, "use-after-move: " + an + " is " + tmp_env.state_name(st),
                             "use-after-move"});
                        all_pass = false;
                    }
                    tmp_env.mark(an, OwnershipState::Moved);
                }
            }
            return;
        }
        // Issue #5946: set! on a linear binding after move / while borrowed
        // is rejected (a moved resource cannot be rebound).
        if (v.tag == NodeTag::Set) {
            if (!v.children.empty() && v.child(0) != NULL_NODE)
                self(v.child(0));
            if (v.sym_id != INVALID_SYM) {
                const auto an = std::string(pool.resolve(v.sym_id));
                if (dirty_bindings.count(an) != 0 && tmp_env.get(an) != OwnershipState::Owned) {
                    notes_out.push_back({id,
                                         "use-after-move: cannot set! " + an + " — " + an + " is " +
                                             tmp_env.state_name(tmp_env.get(an)),
                                         "use-after-move"});
                    all_pass = false;
                }
            }
            return;
        }
        // Issue #6310 / #5947: top-level/block Define introduces a binding in
        // the enclosing scope so linear values bound via (define x (Linear ...))
        // are tracked for cross-fiber moves and leaks.
        if (v.tag == NodeTag::Define) {
            if (!v.children.empty() && v.child(0) != NULL_NODE)
                self(v.child(0));
            if (v.sym_id != INVALID_SYM) {
                const auto def_name = std::string(pool.resolve(v.sym_id));
                if (!def_name.empty())
                    scope_stack.back().introduced.insert(def_name);
            }
            return;
        }
        // Handle scope-introducing nodes.
        if (v.tag == NodeTag::Let) {
            // add_let layout: children = [val, body]; name in sym_id_
            // Standard ML/Scheme semantics: the bound name is introduced
            // in the let BODY's scope (not the outer). The value is
            // evaluated in the outer scope. The body scope pops when the
            // let ends, and any linear bindings still Owned at that point
            // are reported as leaked.
            std::string name;
            if (v.sym_id != INVALID_SYM) {
                name = std::string(pool.resolve(v.sym_id));
            }
            // Process value (child 0) in current scope.
            if (v.children.size() >= 1 && v.child(0) != NULL_NODE)
                self(v.child(0));
            // Push new scope for the body, with x as introduced.
            if (v.children.size() >= 2 && v.child(1) != NULL_NODE) {
                ScopeInfo body_scope;
                body_scope.exit_node = id;
                if (!name.empty()) {
                    body_scope.introduced.insert(name);
                }
                scope_stack.push_back(std::move(body_scope));
                self(v.child(1));
                pop_scope();
            }
            return;
        }
        if (v.tag == NodeTag::Lambda) {
            // Issue #5946: a move/drop of an outer linear binding inside a
            // recursive lambda (named let / letrec) can execute on every
            // iteration; report it even though the AST has one move node.
            if (recursive_lambdas.count(id) != 0) {
                std::unordered_set<std::string> locals;
                for (auto ps : v.params)
                    if (ps != INVALID_SYM)
                        locals.insert(std::string(pool.resolve(ps)));
                std::function<void(NodeId)> scan_loop = [&](NodeId nid) {
                    if (nid == NULL_NODE || nid >= flat.size())
                        return;
                    const auto nv = flat.get(nid);
                    if (nv.tag == NodeTag::Let && nv.sym_id != INVALID_SYM)
                        locals.insert(std::string(pool.resolve(nv.sym_id)));
                    if ((nv.tag == NodeTag::Move || nv.tag == NodeTag::Drop) &&
                        !nv.children.empty()) {
                        const auto iv = flat.get(nv.child(0));
                        if (iv.tag == NodeTag::Variable && iv.sym_id != INVALID_SYM) {
                            const auto nm = std::string(pool.resolve(iv.sym_id));
                            if (dirty_bindings.count(nm) != 0 && locals.count(nm) == 0) {
                                notes_out.push_back(
                                    {nid,
                                     "use-after-move: " + nm +
                                         " may be moved more than once across loop iterations",
                                     "use-after-move"});
                                all_pass = false;
                            }
                        }
                    }
                    for (auto c : nv.children)
                        scan_loop(c);
                };
                scan_loop(id);
            }
            // Issue #1290: Lambda params live in param_data_ (NodeView::params),
            // NOT in children_. FlatAST::add_lambda stores children_ as size 1
            // (body only). Pre-#1290 iterated v.children for "params" — with
            // children.size()==1 the loop ran 0 times, so linear params were
            // never added to introduced and leaks were silently missed.
            scope_stack.push_back({id, {}});
            for (auto param_sym : v.params) {
                if (param_sym == INVALID_SYM)
                    continue;
                auto name = std::string(pool.resolve(param_sym));
                if (!name.empty())
                    scope_stack.back().introduced.insert(name);
            }
            // Process body (children_[0] only).
            if (!v.children.empty()) {
                auto last = v.children.back();
                if (last != NULL_NODE)
                    self(last);
            }
            pop_scope();
            return;
        }
        if (v.tag == NodeTag::IfExpr) {
            // (if cond then else) — children: [0]=cond, [1]=then, [2]=else (optional)
            // cond is in current scope; then/else are in new scopes.
            if (!v.children.empty() && v.child(0) != NULL_NODE)
                self(v.child(0));
            if (v.children.size() >= 2 && v.child(1) != NULL_NODE) {
                scope_stack.push_back({id, {}});
                self(v.child(1));
                pop_scope();
            }
            if (v.children.size() >= 3 && v.child(2) != NULL_NODE) {
                scope_stack.push_back({id, {}});
                self(v.child(2));
                pop_scope();
            }
            return;
        }
        // Default: recurse into children in current scope.
        for (auto c : v.children) {
            if (c != NULL_NODE)
                self(c);
        }
    };
    walk(root);
    return all_pass;
}
// ═══════════════════════════════════════════════════════════
// Issue #147: post-mutation invariant check.
//
// A typed mutation (mutate :replace-type, mutate:wrap, ...) changes a
// subtree in the workspace FlatAST. Downstream, two soundness risks
// need re-validation:
//
//   1. Linear ownership: a binding x introduced as (let ((x (Linear e))) ...)
//      is in Owned state at introduction. If the mutation reorders
//      or removes the use of x, the linear state may now be wrong
//      (leaked-linear or use-after-move). validate_ownership is the
//      single source of truth for that walk.
//
//   2. Occurrence narrowing: an (if (number? x) ...else...) condition
//      produces a refined type for x in the then-branch. The refinement
//      was derived from the pre-mutation type. If x was just mutated
//      to a different type, the refinement is now stale — code in the
//      then-branch is typechecked under a claim that no longer holds.
//
// Phase 2 implements the dirty-subtree walk and emits OwnershipNotes
// for both classes. Phase 3 (typed_mutate integration) decides whether
// to block execution based on InvariantCheckMode.
//
namespace {
    // Collect all descendant NodeIds rooted at `id` (including `id` itself).
    // Walks via FlatAST::get(id).children. O(size of subtree).
    static void collect_descendants(const FlatAST& flat, NodeId id, std::vector<NodeId>& out) {
        if (id == NULL_NODE || id >= flat.size())
            return;
        out.push_back(id);
        auto v = flat.get(id);
        for (auto c : v.children) {
            if (c != NULL_NODE)
                collect_descendants(flat, c, out);
        }
    }
    // Issue #5893: a quoted list is datum. Quote types the whole literal
    // (#4914); the nested calls inside it are not code to re-infer. Walking
    // them put a large nested literal over the partial-cone soft cap, armed
    // partial_cone_truncated, and the next rebind was commit-not-ready.
    static void collect_code_descendants(const FlatAST& flat, NodeId id, std::vector<NodeId>& out) {
        if (id == NULL_NODE || id >= flat.size())
            return;
        out.push_back(id);
        if (flat.get(id).tag == NodeTag::Quote)
            return;
        auto v = flat.get(id);
        for (auto c : v.children) {
            if (c != NULL_NODE)
                collect_code_descendants(flat, c, out);
        }
    }
    // Walk `nodes` and collect linear-related binding names.
    // Issue #1458: use the same multi-pattern discoverer as
    // collect_linear_bindings_under_nodes (Linear wrapper +
    // Move/Borrow targets), not only direct Let nodes in the
    // dirty list (which missed nested Lets before).
    static void discover_linear_bindings(
        const FlatAST& flat, const StringPool& pool, const std::vector<NodeId>& nodes,
        std::unordered_set<std::string, aura::core::TransparentStringHash, std::equal_to<>>& out) {
        collect_linear_bindings_under_nodes(flat, pool, nodes, out);
    }
    // Walk `nodes` looking for IfExpr expressions whose predicate yields
    // a non-empty occurrence narrowing. For each such occurrence context,
    // emit an OwnershipNote tagged "invalidated-occurrence-narrowing" so
    // the caller can warn or block under Strict mode. We do NOT attempt
    // to re-evaluate the predicate's truth value — that would require
    // running the program. Instead we flag the *context* as suspect,
    // which is the sound conservative signal.
    //
    // Note: FlatAST expresses match via let + constructor patterns +
    // MatchInfo metadata (no NodeTag::Match). Occurrence narrowing on
    // pattern bindings is exercised at typecheck time, so a post-
    // mutation re-typecheck would catch it. For Phase 2 we only flag
    // IfExpr predicates; a full re-typecheck integration can be added
    // later if the dirty pattern-bindings case shows up empirically.
    static void find_occurrence_contexts(const FlatAST& flat, const StringPool& pool,
                                         TypeRegistry& reg, const std::vector<NodeId>& nodes,
                                         std::vector<OwnershipNote>& notes_out) {
        for (auto id : nodes) {
            if (id == NULL_NODE || id >= flat.size())
                continue;
            auto v = flat.get(id);
            if (v.tag != NodeTag::IfExpr)
                continue;
            if (v.children.empty())
                continue;
            NodeId cond_id = v.child(0);
            if (cond_id == NULL_NODE)
                continue;
            // Issue #240: per-node occurrence-dirty filter. The
            // pre-#240 implementation flagged every if-context in
            // the dirty scope as suspect, which produced a flood of
            // false positives under WarningsOnly mode (any if-context
            // whose enclosing define was mutated would fire). With the
            // per-node dirty bitmask (#188), the structural mutation
            // can be tagged with DirtyReason::kOccurrenceDirty when
            // it actually affects narrowing (e.g. mutating the
            // predicate node itself or the bound variable's type).
            // We skip nodes that aren't tagged with the
            // occurrence-dirty reason, focusing the diagnostic on
            // contexts where narrowing may genuinely be stale.
            //
            // Fallback: if the node has the generic dirty bit but
            // NOT the occurrence-specific one, the conservative
            // pre-#240 path still flags it (so we don't miss a real
            // narrowing invalidation just because the mutator didn't
            // bother to set the reason bit). The cost is the same
            // as pre-#240 behavior for callers that don't yet
            // track reasons.
            const std::uint8_t kOccurrenceBit =
                static_cast<std::uint8_t>(aura::ast::FlatAST::DirtyReason::kOccurrenceDirty);
            bool has_occ_bit = flat.is_dirty_for(id, kOccurrenceBit);
            bool has_general_only = flat.is_dirty(id) && !has_occ_bit;
            // Analyze the predicate to confirm it actually carries
            // narrowing. (Skip if not an if-context with a narrowing
            // predicate — avoids emitting spurious notes.)
            bool m3 = false, j3 = false;
            auto occ = analyze_predicate_flat(flat, pool, cond_id, reg, m3, j3);
            // Issue #338: meet/join counters aren't
            // bumped here — this is a static function
            // outside the InferenceEngine. The counters
            // are bumped at the call sites in
            // synthesize_flat_if / check_flat_if.
            if (!occ)
                continue;
            if (!has_occ_bit && !has_general_only)
                continue;
            OwnershipNote note;
            note.node = id;
            // Issue #240: tag with finer-grained kind when the
            // occurrence-dirty bit is set explicitly. This lets
            // callers distinguish "this if-context was specifically
            // flagged for narrowing invalidation" from
            // "conservative: dirty scope contains an if-context".
            note.kind = has_occ_bit ? "StaleOccurrenceRefinement"
                                    : "StaleOccurrenceRefinement-conservative";
            note.message = "occurrence narrowing on '" + occ->var_name +
                           "' in dirty scope may be invalidated by mutation";
            notes_out.push_back(std::move(note));
        }
    }
    static void attach_mutation_blame(OwnershipNote& note, const MutationRecord& rec) {
        note.source_mutation_id = rec.mutation_id;
        note.blame = BlameInfo{BlameParty::System, rec.operator_name, "mutation"};
    }
    // Issue #612: collect constructor names from a DefineType node.
    static std::vector<std::string>
    collect_define_type_ctor_names(const FlatAST& flat, const StringPool& pool, NodeId id) {
        std::vector<std::string> ctors;
        if (id == NULL_NODE || id >= flat.size())
            return ctors;
        auto v = flat.get(id);
        if (v.tag != NodeTag::DefineType)
            return ctors;
        for (auto cid : v.children) {
            if (cid >= flat.size())
                continue;
            auto cv = flat.get(cid);
            if (cv.tag != NodeTag::Quote || cv.children.empty())
                continue;
            auto walk_quoted = cv.child(0);
            if (walk_quoted >= flat.size())
                continue;
            auto wv = flat.get(walk_quoted);
            if (wv.tag == NodeTag::Pair && !wv.children.empty()) {
                auto car_id = wv.child(0);
                if (car_id < flat.size()) {
                    auto car_v = flat.get(car_id);
                    if (car_v.tag == NodeTag::Variable) {
                        auto cname = std::string(pool.resolve(car_v.sym_id));
                        if (!cname.empty())
                            ctors.push_back(cname);
                    }
                }
            }
        }
        return ctors;
    }
    static void invalidate_match_exhaust_for_adt_type(FlatAST& flat, TypeId adt_tid, void* metrics,
                                                      ConstraintSystem* cs = nullptr) {
        auto* m = static_cast<CompilerMetrics*>(metrics);
        std::size_t invalidated = 0;
        for (NodeId id = 0; id < flat.size(); ++id) {
            if (!flat.has_match_info(id))
                continue;
            auto* mi = flat.get_match_info(id);
            if (!mi)
                continue;
            bool affects = false;
            if (mi->subject_type_id > 0 && mi->subject_type_id < 0xFFFFFFFFu &&
                TypeId{mi->subject_type_id, 1}.index == adt_tid.index) {
                affects = true;
            }
            if (!affects)
                continue;
            if (mi->exhaustiveness_checked && m)
                m->adt_stale_exhaust_prevented_total.fetch_add(1, std::memory_order_relaxed);
            MatchClauseInfo updated = *mi;
            updated.exhaustiveness_checked = false;
            flat.set_match_info(id, std::move(updated));
            // Issue #2564: push match site as Soft delta reverify root (TLS).
            g_adt_reverify_pending_tls.push_back(static_cast<std::uint32_t>(id));
            ++invalidated;
        }
        if (invalidated > 0 && m) {
            m->adt_goal_invalidate_total.fetch_add(invalidated, std::memory_order_relaxed);
            m->adt_reverify_root_total.fetch_add(invalidated, std::memory_order_relaxed);
        }
        // Goal table path (when CS present): drop goals for this ADT and
        // seed reverify roots from table (may overlap flat walk — set dedupes).
        if (cs && adt_tid.valid())
            (void)cs->invalidate_adt_goals_for(adt_tid.index);
    }
    // Issue #260: re-run ADT exhaustiveness on dirty __match_tmp lets
    // (including nested matches — each match is its own let node).
    static void recheck_match_exhaustiveness_in_dirty_scope(
        FlatAST& flat, const StringPool& pool, TypeRegistry& reg, const std::vector<NodeId>& nodes,
        const MutationRecord& rec, std::vector<OwnershipNote>& notes_out, void* metrics,
        bool bump_partial_counter = false) {
        auto* m = static_cast<CompilerMetrics*>(metrics);
        for (auto id : nodes) {
            if (id == NULL_NODE || id >= flat.size())
                continue;
            if (!flat.has_match_info(id))
                continue;
            if (m)
                m->adt_exhaust_rechecks_total.fetch_add(1, std::memory_order_relaxed);
            auto let_v = flat.get(id);
            bool had_subject_type = false;
            bool narrowed_subject = false;
            if (let_v.tag == NodeTag::Let && !let_v.children.empty() &&
                let_v.child(0) != NULL_NODE) {
                auto tid_raw = flat.type_id(let_v.child(0));
                had_subject_type = tid_raw > 0 && reg.contains(tid_raw);
                if (auto* mi = flat.get_match_info(id)) {
                    narrowed_subject = mi->subject_type_id > 0 && mi->subject_type_id != tid_raw;
                }
            }
            if (narrowed_subject && m)
                m->adt_occurrence_narrow_in_match_total.fetch_add(1, std::memory_order_relaxed);
            // Issue #1532: structured re-check.
            auto exh = check_match_exhaustiveness(flat, pool, reg, id);
            if (m && exh.checked)
                m->adt_exhaustiveness_checked_total.fetch_add(1, std::memory_order_relaxed);
            if (auto* mi = flat.get_match_info(id)) {
                MatchClauseInfo updated = *mi;
                updated.exhaustiveness_checked = true;
                if (had_subject_type && let_v.tag == NodeTag::Let && !let_v.children.empty())
                    updated.subject_type_id = flat.type_id(let_v.child(0));
                flat.set_match_info(id, std::move(updated));
            }
            if (!exh.missing_constructors.empty()) {
                if (m) {
                    m->adt_non_exhaustive_caught_total.fetch_add(1, std::memory_order_relaxed);
                    m->non_exhaustive_match_diagnostics_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
                    // Issue #2288: partial-infer sweep signal — bumped only when
                    // called from infer_flat_partial (bump_partial_counter=true),
                    // distinct from the post-mutation-invariant Full-audit path.
                    // Agents see the hole BEFORE audit sampling closes the window.
                    if (bump_partial_counter)
                        m->adt_partial_non_exhaustive_total.fetch_add(1, std::memory_order_relaxed);
                }
                OwnershipNote note;
                note.node = id;
                note.kind = "MissingConstructorInNestedMatch";
                note.message = "match exhaustiveness stale after mutation: missing '" +
                               exh.missing_constructors[0] + "'";
                if (exh.missing_constructors.size() > 1) {
                    note.message +=
                        " (and " + std::to_string(exh.missing_constructors.size() - 1) + " more)";
                }
                attach_mutation_blame(note, rec);
                notes_out.push_back(std::move(note));
                continue;
            }
            // Subject type unknown — conservative fallback (#147).
            // Issue #351: per-node occurrence-dirty scoping
            // (mirrors the #240 fix on find_occurrence_contexts
            // for IfExpr). Three outcomes:
            //   - has kOccurrenceDirty: emit the PRECISE note
            //     ("invalidated-match-narrowing") — the
            //     mutation actually touched the narrowing
            //   - has kGeneralDirty only: emit the CONSERVATIVE
            //     note ("invalidated-match-pattern") — the
            //     conservative fallback (#147)
            //   - clean: skip the node entirely (post-#240
            //     same as the IfExpr path)
            if (!had_subject_type) {
                const auto* mi = flat.get_match_info(id);
                if (!mi)
                    continue;
                // Issue #240 / #351: per-node occurrence-dirty
                // filter. The kOccurrenceDirty bit (#188) is
                // set when the mutation actually affects
                // narrowing (e.g. the subject type changed).
                // For match patterns, the precise path
                // corresponds to "the subject type / constructor
                // signature changed", the conservative path
                // to "something in the dirty scope changed".
                const std::uint8_t kOccurrenceBit =
                    static_cast<std::uint8_t>(aura::ast::FlatAST::DirtyReason::kOccurrenceDirty);
                const bool has_occ_bit = flat.is_dirty_for(id, kOccurrenceBit);
                // Skip clean match nodes (same as #240 IfExpr
                // path). This is the high-value case: a
                // narrow mutation in a deep workspace no
                // longer fires the conservative note for
                // unrelated match patterns.
                if (!has_occ_bit && !flat.is_dirty(id))
                    continue;
                OwnershipNote note;
                note.node = id;
                note.kind =
                    has_occ_bit ? "invalidated-match-narrowing" : "invalidated-match-pattern";
                note.message =
                    std::string("match pattern in dirty scope ") +
                    (has_occ_bit ? "narrowing" : "may be invalidated") + " by mutation (used " +
                    std::to_string(mi->used_constructors.size()) +
                    " constructors, has_wildcard=" + (mi->has_wildcard ? "true" : "false") + ")";
                attach_mutation_blame(note, rec);
                notes_out.push_back(std::move(note));
            }
        }
    }
    // Issue #3045: walk *ancestors* of dirty constructor / match-arm
    // nodes so a Variant add or arm delete that only marked the child
    // still finds containing DefineType / match sites. Empty dirty →
    // immediate return (Quiet). Does not scan the whole workspace.
    static void collect_adt_ancestors_from_dirty(const FlatAST& flat, const StringPool& pool,
                                                 const std::vector<NodeId>& dirty,
                                                 std::vector<NodeId>& define_types,
                                                 std::vector<NodeId>& match_lets) {
        if (dirty.empty())
            return;
        std::unordered_set<NodeId> seen_dt(define_types.begin(), define_types.end());
        std::unordered_set<NodeId> seen_match(match_lets.begin(), match_lets.end());
        // Issue #4682: a node already walked had its whole ancestor chain
        // walked too, so stop there (was O(|dirty| * depth)).
        std::vector<bool> walked(flat.size(), false);
        for (auto start : dirty) {
            if (start == NULL_NODE || start >= flat.size())
                continue;
            NodeId cur = start;
            std::size_t safety = 0;
            while (cur != NULL_NODE && cur < flat.size() && safety++ < flat.size()) {
                if (walked[cur])
                    break;
                walked[cur] = true;
                const auto v = flat.get(cur);
                if (v.tag == NodeTag::DefineType && seen_dt.insert(cur).second)
                    define_types.push_back(cur);
                if (flat.has_match_info(cur)) {
                    if (seen_match.insert(cur).second)
                        match_lets.push_back(cur);
                } else if (v.tag == NodeTag::Let && pool.resolve(v.sym_id) == "__match_tmp" &&
                           seen_match.insert(cur).second) {
                    match_lets.push_back(cur);
                }
                cur = flat.parent_of(cur);
            }
        }
    }
    // Issue #3083: every match whose subject ADT type is in the
    // mutated set. Empty types → no walk (AC4).
    static void collect_match_sites_for_adt_types(const FlatAST& flat,
                                                  const std::unordered_set<std::uint32_t>& types,
                                                  std::vector<NodeId>& match_lets) {
        if (types.empty())
            return;
        std::unordered_set<NodeId> seen(match_lets.begin(), match_lets.end());
        for (NodeId id = 0; id < flat.size(); ++id) {
            if (!flat.has_match_info(id))
                continue;
            const auto* mi = flat.get_match_info(id);
            if (!mi || mi->subject_type_id == 0 || !types.contains(mi->subject_type_id))
                continue;
            if (seen.insert(id).second)
                match_lets.push_back(id);
        }
    }
    static void collect_adt_nodes_in_subtrees(const FlatAST& flat, const StringPool& pool,
                                              const std::vector<NodeId>& roots,
                                              std::vector<NodeId>& define_types,
                                              std::vector<NodeId>& match_lets) {
        std::unordered_set<NodeId> seen_dt;
        std::unordered_set<NodeId> seen_match;
        // Issue #4682: one visited set across roots; nested roots were
        // re-walked per root (O(|roots| * subtree)).
        std::unordered_set<NodeId> walk_seen;
        for (auto root : roots) {
            if (root == NULL_NODE || root >= flat.size())
                continue;
            std::vector<NodeId> stack = {root};
            while (!stack.empty()) {
                auto id = stack.back();
                stack.pop_back();
                if (id == NULL_NODE || id >= flat.size() || !walk_seen.insert(id).second)
                    continue;
                auto v = flat.get(id);
                if (v.tag == NodeTag::DefineType && seen_dt.insert(id).second)
                    define_types.push_back(id);
                if (v.tag == NodeTag::Let && pool.resolve(v.sym_id) == "__match_tmp" &&
                    seen_match.insert(id).second) {
                    match_lets.push_back(id);
                }
                for (auto c : v.children)
                    stack.push_back(c);
            }
        }
    }
    static void record_match_pattern_narrowing_provenance(FlatAST& flat, const StringPool& pool,
                                                          TypeRegistry& reg, NodeId match_let,
                                                          std::uint64_t mutation_id,
                                                          std::uint64_t cache_epoch,
                                                          void* metrics) {
        if (match_let == NULL_NODE || match_let >= flat.size() || !flat.has_match_info(match_let))
            return;
        auto v = flat.get(match_let);
        if (v.tag != NodeTag::Let || std::string(pool.resolve(v.sym_id)) != "__match_tmp")
            return;
        const auto* mi = flat.get_match_info(match_let);
        if (!mi)
            return;
        std::uint32_t tid_raw = mi->subject_type_id;
        if ((tid_raw == 0 || !reg.contains(tid_raw)) && !v.children.empty())
            tid_raw = flat.type_id(v.child(0));
        std::string refined_str;
        if (tid_raw > 0 && reg.contains(tid_raw)) {
            auto name = reg.name_of(TypeId{tid_raw, 1});
            if (!name.empty())
                refined_str = std::string(name);
        }
        std::string pred_src = "match:";
        for (const auto& ctor : mi->used_constructors) {
            // used_constructors is SymId (ast.ixx MatchClauseInfo) — resolve
            // through the pool. The previous `pred_src += ctor + ","` was
            // SymId + string-literal = pointer arithmetic on the literal
            // (ASAN global-buffer-overflow at ","+SymId, 2026-09-02),
            // poisoning NarrowingRecord::predicate_src with garbage.
            pred_src += std::string(pool.resolve(ctor)) + ",";
        }
        if (mi->has_wildcard)
            pred_src.push_back('_');
        NarrowingRecord rec;
        rec.var_name = "__match_tmp";
        rec.predicate_src = pred_src;
        rec.refined_type_str = refined_str;
        rec.if_node = match_let;
        rec.cond_node = match_let;
        rec.narrow_evidence = static_cast<std::uint32_t>(mi->used_constructors.size());
        rec.capture_epoch = cache_epoch;
        rec.source_mutation_id = mutation_id;
        flat.record_narrowing(std::move(rec));
        if (!metrics)
            return;
        auto* m = static_cast<CompilerMetrics*>(metrics);
        m->adt_pattern_narrow_refreshes_total.fetch_add(1, std::memory_order_relaxed);
        if (mutation_id != 0 && !refined_str.empty() && !mi->used_constructors.empty())
            m->adt_pattern_provenance_complete_total.fetch_add(1, std::memory_order_relaxed);
    }
    static void refresh_adt_constructors_for_dirty_define_types_impl(
        FlatAST& flat, const StringPool& pool, TypeRegistry& reg,
        const std::vector<NodeId>& dirty_nodes, void* metrics) {
        if (dirty_nodes.empty())
            return; // Quiet: no dirty → zero extra
        std::vector<NodeId> define_types;
        std::vector<NodeId> match_unused;
        collect_adt_ancestors_from_dirty(flat, pool, dirty_nodes, define_types, match_unused);
        if (define_types.empty())
            return; // Quiet: no DefineType in dirty or ancestors
        auto* m = static_cast<CompilerMetrics*>(metrics);
        for (auto id : define_types) {
            if (id == NULL_NODE || id >= flat.size())
                continue;
            if (flat.get(id).tag != NodeTag::DefineType)
                continue;
            auto type_name = std::string(pool.resolve(flat.get(id).sym_id));
            auto ctors = collect_define_type_ctor_names(flat, pool, id);
            if (ctors.empty())
                continue;
            auto tid = reg.lookup_type(type_name);
            if (!tid.valid())
                tid = reg.register_type(TypeTag::VARIANT, type_name);
            if (!tid.valid())
                continue;
            reg.register_adt_constructors(tid, ctors);
            if (m)
                m->adt_variant_mutate_impacts_total.fetch_add(1, std::memory_order_relaxed);
            invalidate_match_exhaust_for_adt_type(flat, tid, metrics);
        }
    }
} // anonymous namespace
void refresh_adt_constructors_for_dirty_define_types(FlatAST& flat, const StringPool& pool,
                                                     TypeRegistry& reg,
                                                     const std::vector<NodeId>& dirty_nodes,
                                                     void* metrics) {
    refresh_adt_constructors_for_dirty_define_types_impl(flat, pool, reg, dirty_nodes, metrics);
}
// Issue #3358: cone expansion of 1 for ReplaceType / structural mutate
// of Match / Variant / constructor. Quiet: not ADT-related → 0 extra.
std::size_t force_enclosing_match_parent_into_cone(FlatAST& flat, NodeId node) {
    if (node == NULL_NODE || node >= flat.size())
        return 0;
    const NodeId parent = flat.parent_of(node);
    const bool node_match = flat.has_match_info(node);
    const bool parent_match =
        parent != NULL_NODE && parent < flat.size() && flat.has_match_info(parent);
    const bool node_dt = flat.get(node).tag == NodeTag::DefineType;
    const bool parent_dt =
        parent != NULL_NODE && parent < flat.size() && flat.get(parent).tag == NodeTag::DefineType;
    if (!node_match && !parent_match && !node_dt && !parent_dt)
        return 0; // Quiet: not Match / Variant / constructor
    dirty::NodeId sites[2];
    std::size_t n = 0;
    sites[n++] = static_cast<dirty::NodeId>(node);
    if (parent != NULL_NODE && parent != node)
        sites[n++] = static_cast<dirty::NodeId>(parent); // cone expansion of 1
    return dirty::force_adt_exhaust_sites_into_cone(std::span<const dirty::NodeId>(sites, n));
}
// Issue #3045 / #3083: under-mark force. Walk ancestors of dirty
// constructor / match-arm nodes; refresh DefineType ctor lists;
// complete-seed every match of the mutated ADT types; seed sites into
// reverify roots + dirty::force_adt_exhaust_sites_into_cone. Empty dirty
// or no ADT ancestor → 0 (Quiet). Soft does not reject (observe via
// existing #3005 counters); Production reject stays in infer_flat_partial
// + evaluator_typecheck / mutate_type_gate Hard.
std::size_t force_adt_exhaust_undermark_into_cone(FlatAST& flat, const StringPool& pool,
                                                  TypeRegistry& reg,
                                                  const std::vector<NodeId>& dirty_nodes,
                                                  ConstraintSystem* cs, void* metrics) {
    if (dirty_nodes.empty())
        return 0; // Quiet AC3
    std::vector<NodeId> define_types;
    std::vector<NodeId> match_lets;
    collect_adt_ancestors_from_dirty(flat, pool, dirty_nodes, define_types, match_lets);
    if (define_types.empty() && match_lets.empty())
        return 0; // Quiet: no ADT ancestor
    // Issue #3358: cone expansion of 1 — enclosing parent of each dirty
    // constructor / match-arm so ReplaceType cannot skip the match site.
    for (auto id : dirty_nodes) {
        if (id == NULL_NODE || id >= flat.size())
            continue;
        const NodeId parent = flat.parent_of(id);
        if (parent != NULL_NODE)
            (void)dirty::expand_adt_enclosing_parent_into_cone(parent);
    }
    if (!define_types.empty())
        refresh_adt_constructors_for_dirty_define_types_impl(flat, pool, reg, define_types,
                                                             metrics);
    // Issue #3083: complete seed — ancestor walk can miss sibling
    // matches of the same ADT. Collect mutated type ids from
    // DefineType + listed match_info, then every match of those
    // types. No types → skip the workspace walk (AC4).
    {
        std::unordered_set<std::uint32_t> dirty_types;
        for (auto id : define_types) {
            if (id == NULL_NODE || id >= flat.size())
                continue;
            if (flat.get(id).tag != NodeTag::DefineType)
                continue;
            auto type_name = std::string(pool.resolve(flat.get(id).sym_id));
            auto tid = reg.lookup_type(type_name);
            if (tid.valid())
                dirty_types.insert(tid.index);
        }
        for (auto id : match_lets) {
            if (id == NULL_NODE || id >= flat.size())
                continue;
            if (const auto* mi = flat.get_match_info(id)) {
                if (mi->subject_type_id > 0)
                    dirty_types.insert(mi->subject_type_id);
            }
        }
        if (cs) {
            for (const auto& g : cs->adt_match_goals_for_test()) {
                if (g.adt_type_id == 0 || g.match_node == 0)
                    continue;
                for (auto id : match_lets) {
                    if (static_cast<std::uint32_t>(id) == g.match_node)
                        dirty_types.insert(g.adt_type_id);
                }
            }
        }
        if (!dirty_types.empty()) {
            collect_match_sites_for_adt_types(flat, dirty_types, match_lets);
            if (cs) {
                std::vector<std::uint32_t> type_vec(dirty_types.begin(), dirty_types.end());
                (void)cs->seed_adt_matches_for_dirty_types(type_vec);
            }
        }
    }
    std::vector<std::uint32_t> forced;
    forced.reserve(match_lets.size());
    for (auto id : match_lets)
        forced.push_back(static_cast<std::uint32_t>(id));
    std::size_t n = 0;
    if (cs && !forced.empty()) {
        n = cs->force_adt_exhaust_undermark_from_match_nodes(forced);
    } else if (!forced.empty()) {
        for (auto id : forced)
            g_adt_reverify_pending_tls.push_back(id);
        n = forced.size();
        if (metrics) {
            static_cast<CompilerMetrics*>(metrics)->adt_exhaust_undermark_force_total.fetch_add(
                n, std::memory_order_relaxed);
        }
    }
    if (!forced.empty()) {
        // Issue #3236: match node + all arms into the type∪IR cone so
        // residual CastOp on an arm cannot sit outside the exhaustiveness
        // recheck. Empty children → sites == match nodes (same as #3045).
        std::vector<dirty::NodeId> sites;
        sites.reserve(forced.size() * 4);
        for (auto raw : forced) {
            sites.push_back(raw);
            const auto nid = static_cast<NodeId>(raw);
            if (nid == aura::ast::NULL_NODE || nid >= flat.size())
                continue;
            auto kids = flat.children(nid);
            for (std::size_t i = 0; i < kids.size(); ++i) {
                auto k = kids[i];
                if (k != aura::ast::NULL_NODE)
                    sites.push_back(static_cast<dirty::NodeId>(k));
            }
        }
        (void)dirty::force_adt_exhaust_sites_into_cone(sites);
    }
    return n;
}
// Issue #3317: outermost-success TypeLinearCommitProof gate. Concurrent
// variant add / arm delete can under-seed match sites so #3236's
// composite_txn_commit walk never saw them. Quiet: empty goals + empty
// cone + no mutation seeds → two size reads, no production_defaults.
// Soft: observe via existing adt_exhaust_soft_observe_total. Production
// / Full: force_adt_exhaust_undermark_into_cone then recheck live
// matches; non-exhaustive / Dynamic-slide → false (reuse #3005 reject
// counters). No new solve algorithm / query key / issue-local counter.
bool recheck_all_live_adt_exhaust_before_proof(FlatAST* flat, const StringPool* pool,
                                               void* type_registry, ConstraintSystem* cs,
                                               void* metrics) {
    auto* reg = static_cast<TypeRegistry*>(type_registry);
    const bool goals =
        cs && (cs->adt_match_goals_size() != 0 || cs->adt_reverify_roots_size() != 0);
    const bool cone = dirty::type_ir_union_cone_nonempty();
    const bool hard = aura::compiler::typed_audit::production_defaults_active() ||
                      aura::compiler::typed_audit::get_strategy() ==
                          aura::compiler::typed_audit::AuditStrategy::Full;
    auto* m = static_cast<CompilerMetrics*>(metrics);
    if (!hard) {
        bool has_seed = goals || cone;
        if (!has_seed && flat) {
            const auto& log = std::as_const(*flat).all_mutations();
            for (std::size_t i = log.size(); i > 0; --i) {
                const auto& rec = log[i - 1];
                if (rec.target_node != 0 || rec.parent_id != 0) {
                    has_seed = true;
                    break;
                }
            }
        }
        if (!has_seed)
            return true; // Quiet: empty mutated-ADT set
        if (m)
            m->adt_exhaust_soft_observe_total.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    std::vector<NodeId> seeds;
    if (flat) {
        for (const auto& rec : std::as_const(*flat).all_mutations()) {
            if (rec.target_node != 0)
                seeds.push_back(rec.target_node);
            if (rec.parent_id != 0)
                seeds.push_back(rec.parent_id);
        }
    }
    if (!goals && !cone && seeds.empty())
        return true; // Quiet: empty mutated-ADT set
    if (!flat || !pool || !reg) {
        if (m)
            m->adt_exhaust_production_reject_total.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    (void)force_adt_exhaust_undermark_into_cone(*flat, *pool, *reg, seeds, cs, metrics);
    std::unordered_set<std::uint32_t> mutated;
    if (cs) {
        for (const auto& g : cs->adt_match_goals_for_test()) {
            if (g.adt_type_id != 0)
                mutated.insert(g.adt_type_id);
        }
    }
    for (auto id : seeds) {
        if (id == aura::ast::NULL_NODE || id >= flat->size())
            continue;
        if (const auto* mi = flat->get_match_info(id)) {
            if (mi->subject_type_id > 0)
                mutated.insert(mi->subject_type_id);
        }
    }
    const bool need_walk = !mutated.empty() || (cs && cs->adt_reverify_roots_size() != 0);
    if (!need_walk)
        return true;
    for (NodeId id = 0; id < flat->size(); ++id) {
        if (!flat->has_match_info(id))
            continue;
        if (const auto* mi = flat->get_match_info(id)) {
            if (!mutated.empty() && mi->subject_type_id > 0 &&
                !mutated.contains(mi->subject_type_id))
                continue;
        }
        auto exh = check_match_exhaustiveness(*flat, *pool, *reg, id);
        const bool unproven = exh.via_dynamic || !exh.missing_constructors.empty() ||
                              (exh.checked && !exh.exhaustive);
        if (!unproven)
            continue;
        if (m) {
            m->adt_exhaust_production_reject_total.fetch_add(1, std::memory_order_relaxed);
            if (exh.via_dynamic)
                m->adt_exhaust_dynamic_slide_prevented_total.fetch_add(1,
                                                                       std::memory_order_relaxed);
        }
        return false;
    }
    return true;
}
void revalidate_adt_typed_mutation_scope(FlatAST& flat, const StringPool& pool, TypeRegistry& reg,
                                         const std::vector<NodeId>& subtree_roots,
                                         const MutationRecord& rec, std::uint64_t cache_epoch,
                                         void* metrics) {
    std::vector<NodeId> define_types;
    std::vector<NodeId> match_lets;
    collect_adt_nodes_in_subtrees(flat, pool, subtree_roots, define_types, match_lets);
    // Issue #3045: also walk ancestors so constructor / arm-only dirty
    // still finds containing DefineType / match (under-mark).
    collect_adt_ancestors_from_dirty(flat, pool, subtree_roots, define_types, match_lets);
    if (define_types.empty() && match_lets.empty())
        return;
    refresh_adt_constructors_for_dirty_define_types_impl(flat, pool, reg, define_types, metrics);
    for (auto id : match_lets) {
        if (!flat.has_match_info(id))
            continue;
        if (metrics) {
            static_cast<CompilerMetrics*>(metrics)->adt_exhaust_rechecks_total.fetch_add(
                1, std::memory_order_relaxed);
        }
        auto let_v = flat.get(id);
        if (let_v.tag == NodeTag::Let && !let_v.children.empty()) {
            const auto tid_raw = flat.type_id(let_v.child(0));
            if (auto* mi = flat.get_match_info(id)) {
                if (mi->subject_type_id > 0 && mi->subject_type_id != tid_raw && metrics) {
                    static_cast<CompilerMetrics*>(metrics)
                        ->adt_occurrence_narrow_in_match_total.fetch_add(1,
                                                                         std::memory_order_relaxed);
                }
            }
        }
        // Issue #1532: structured re-check after ADT/match mutate.
        const auto exh = check_match_exhaustiveness(flat, pool, reg, id);
        if (metrics && exh.checked) {
            static_cast<CompilerMetrics*>(metrics)->adt_exhaustiveness_checked_total.fetch_add(
                1, std::memory_order_relaxed);
        }
        if (!exh.exhaustive && !exh.missing_constructors.empty() && metrics) {
            static_cast<CompilerMetrics*>(metrics)->adt_non_exhaustive_caught_total.fetch_add(
                1, std::memory_order_relaxed);
            static_cast<CompilerMetrics*>(metrics)
                ->non_exhaustive_match_diagnostics_total.fetch_add(1, std::memory_order_relaxed);
        }
        if (auto* mi = flat.get_match_info(id)) {
            MatchClauseInfo updated = *mi;
            updated.exhaustiveness_checked = true;
            if (let_v.tag == NodeTag::Let && !let_v.children.empty())
                updated.subject_type_id = flat.type_id(let_v.child(0));
            flat.set_match_info(id, std::move(updated));
        }
        record_match_pattern_narrowing_provenance(flat, pool, reg, id, rec.mutation_id, cache_epoch,
                                                  metrics);
    }
}
void record_linear_ownership_mutation_metrics(void* metrics, bool revalidated,
                                              const std::vector<OwnershipNote>& ownership_notes,
                                              bool pass) {
    auto bump_occurrence = [&](struct CompilerMetrics* m) {
        if (!m)
            return;
        if (revalidated) {
            m->linear_occurrence_revalidate_hits_total.fetch_add(1, std::memory_order_relaxed);
            if (pass)
                m->linear_occurrence_predicate_safe_total.fetch_add(1, std::memory_order_relaxed);
        }
        if (!pass)
            m->linear_occurrence_escape_prevented_total.fetch_add(1, std::memory_order_relaxed);
        for (const auto& note : ownership_notes) {
            if (note.kind == "use-after-move" || note.kind == "double-borrow" ||
                note.kind == "invalid-state" || note.kind == "leaked-linear" ||
                note.kind == "escape-while-borrowed" || note.kind == "escape-after-move")
                m->linear_occurrence_escape_prevented_total.fetch_add(1, std::memory_order_relaxed);
        }
    };
    bump_occurrence(static_cast<struct CompilerMetrics*>(metrics));
    if (!metrics)
        return;
    auto* m = static_cast<struct CompilerMetrics*>(metrics);
    if (revalidated) {
        m->linear_post_mutate_revalidations_total.fetch_add(1, std::memory_order_relaxed);
    }
    if (!pass) {
        m->linear_violations_caught_total.fetch_add(1, std::memory_order_relaxed);
    }
    for (const auto& note : ownership_notes) {
        if (note.kind == "leaked-linear") {
            m->linear_leak_prevented_total.fetch_add(1, std::memory_order_relaxed);
        } else if (note.kind == "use-after-move" || note.kind == "double-borrow" ||
                   note.kind == "invalid-state" || note.kind == "escape-while-borrowed" ||
                   note.kind == "escape-after-move") {
            m->linear_violations_caught_total.fetch_add(1, std::memory_order_relaxed);
        }
        if (note.kind == "escape-while-borrowed")
            m->linear_escape_while_borrowed_total.fetch_add(1, std::memory_order_relaxed);
        else if (note.kind == "escape-after-move")
            m->linear_escape_after_move_total.fetch_add(1, std::memory_order_relaxed);
    }
}
// Issue #1615: post-coercion linear ownership revalidation + narrow_evidence
// propagation accounting. Called after apply_coercion_map so Linear ~ Dynamic
// rejections are not the only linear/coercion safety net.
std::size_t revalidate_linear_after_coercion(aura::ast::FlatAST& flat, const StringPool& pool,
                                             TypeRegistry& reg, const CoercionMap& map,
                                             std::vector<OwnershipNote>* notes_out, void* metrics) {
    (void)reg;
    std::vector<OwnershipNote> local_notes;
    auto& notes = notes_out ? *notes_out : local_notes;
    const auto notes_before = notes.size();
    std::unordered_set<std::string, aura::core::TransparentStringHash, std::equal_to<>>
        linear_bindings;
    std::size_t narrow_propagated = 0;
    std::size_t sites = 0;
    auto consider_node = [&](NodeId nid) {
        if (nid == NULL_NODE || nid >= flat.size() || flat.is_free_slot(nid))
            return;
        ++sites;
        discover_linear_bindings_in_subtree(flat, pool, nid, linear_bindings);
        // CoercionNode stores narrow_evidence in float_val (#691).
        if (flat.get(nid).tag == NodeTag::Coercion) {
            const auto ne = static_cast<std::uint32_t>(flat.get(nid).float_value);
            if (ne != 0)
                ++narrow_propagated;
        }
    };
    for (const auto& e : map.entries()) {
        consider_node(static_cast<NodeId>(e.original_child));
        if (e.parent_id != NULL_NODE)
            consider_node(static_cast<NodeId>(e.parent_id));
        if (e.narrow_evidence != 0)
            ++narrow_propagated;
    }
    // Also scan existing Coercion nodes (idempotent re-apply / post-mutate).
    for (NodeId id = 0; id < flat.size(); ++id) {
        if (!flat.is_live_node(id))
            continue;
        if (flat.get(id).tag != NodeTag::Coercion)
            continue;
        consider_node(id);
    }
    bool ownership_pass = true;
    if (!linear_bindings.empty() && flat.root != NULL_NODE && flat.root < flat.size()) {
        ownership_pass =
            OwnershipEnv::validate_ownership(flat, pool, flat.root, linear_bindings, notes);
    }
    std::vector<OwnershipNote> ownership_notes;
    if (notes.size() > notes_before) {
        ownership_notes.assign(notes.begin() + static_cast<std::ptrdiff_t>(notes_before),
                               notes.end());
    }
    record_linear_ownership_mutation_metrics(metrics, /*revalidated=*/true, ownership_notes,
                                             ownership_pass);
    if (auto* m = static_cast<CompilerMetrics*>(metrics)) {
        m->linear_coercion_reval_count.fetch_add(1, std::memory_order_relaxed);
        if (sites > 0)
            m->linear_coercion_sites_total.fetch_add(sites, std::memory_order_relaxed);
        if (narrow_propagated > 0)
            m->narrow_evidence_propagated_total.fetch_add(narrow_propagated,
                                                          std::memory_order_relaxed);
        if (!ownership_pass)
            m->linear_coercion_violations_total.fetch_add(1, std::memory_order_relaxed);
        else
            m->linear_coercion_reval_ok_total.fetch_add(1, std::memory_order_relaxed);
    }
    return notes.size() - notes_before;
}
aura::ast::InvariantStatus post_mutation_invariant_check(aura::ast::FlatAST& flat,
                                                         const StringPool& pool, TypeRegistry& reg,
                                                         const aura::ast::MutationRecord& rec,
                                                         std::vector<OwnershipNote>& notes_out,
                                                         void* metrics, std::uint64_t cache_epoch) {
    // Issue #1875: always count the check for hit-rate denominator.
    if (metrics) {
        auto* m = static_cast<struct CompilerMetrics*>(metrics);
        m->linear_post_mutation_checks_total.fetch_add(1, std::memory_order_relaxed);
    }
    // Pick a root to walk. For target_node mutations we use the
    // target subtree plus the dirty-upward chain (mark_dirty_upward
    // marked every ancestor of target_node). For subtree-level
    // mutations (replace-subtree) the target_node is the new root
    // but the relevant context is the parent's slot, so we walk
    // from parent_id when it is set.
    NodeId walk_root = NULL_NODE;
    if (rec.parent_id != NULL_NODE)
        walk_root = rec.parent_id;
    else if (rec.target_node != NULL_NODE)
        walk_root = rec.target_node;
    if (walk_root == NULL_NODE || walk_root >= flat.size()) {
        if (metrics) {
            auto* m = static_cast<struct CompilerMetrics*>(metrics);
            const auto checks =
                m->linear_post_mutation_checks_total.load(std::memory_order_relaxed);
            const auto hits = m->linear_post_mutation_hits_total.load(std::memory_order_relaxed);
            m->linear_post_mutation_validation_hit_rate.store(
                checks > 0 ? (hits * 100u) / checks : 0, std::memory_order_relaxed);
        }
        return aura::ast::InvariantStatus::NotChecked;
    }
    // Build the dirty node set: descendants of walk_root + ancestors
    // of rec.target_node. The ancestor walk uses FlatAST::parent_of
    // (public) for safe access.
    std::vector<NodeId> dirty_nodes;
    collect_descendants(flat, walk_root, dirty_nodes);
    // Issue #5533: ancestor membership was a linear scan of dirty_nodes.
    std::vector<std::uint8_t> dirty_mark(flat.size(), 0);
    for (auto id : dirty_nodes) {
        if (id < dirty_mark.size())
            dirty_mark[id] = 1;
    }
    if (rec.target_node != NULL_NODE && rec.target_node < flat.size()) {
        NodeId cur = rec.target_node;
        std::size_t safety = 0;
        while (cur != NULL_NODE && cur < flat.size() && safety++ < flat.size()) {
            if (cur < dirty_mark.size() && dirty_mark[cur] == 0) {
                dirty_mark[cur] = 1;
                dirty_nodes.push_back(cur);
            }
            auto parent = flat.parent_of(cur);
            if (parent == cur)
                break;
            cur = parent;
        }
    }
    if (dirty_nodes.empty()) {
        if (metrics) {
            auto* m = static_cast<struct CompilerMetrics*>(metrics);
            const auto checks =
                m->linear_post_mutation_checks_total.load(std::memory_order_relaxed);
            const auto hits = m->linear_post_mutation_hits_total.load(std::memory_order_relaxed);
            m->linear_post_mutation_validation_hit_rate.store(
                checks > 0 ? (hits * 100u) / checks : 0, std::memory_order_relaxed);
        }
        return aura::ast::InvariantStatus::NotChecked;
    }
    // ── Ownership re-validation on dirty linear bindings ─────────
    // Issue #1875: dirty-path + full re-sim so mutation-after linear
    // violations are not missed when dirty discovery is incomplete.
    std::unordered_set<std::string, aura::core::TransparentStringHash, std::equal_to<>>
        linear_bindings;
    discover_linear_bindings(flat, pool, dirty_nodes, linear_bindings);
    OwnershipEscapeSummary esc_summary;
    bool ran_linear_validation = false;
    if (!linear_bindings.empty() && flat.root != NULL_NODE && flat.root < flat.size()) {
        ran_linear_validation = true;
        esc_summary.dirty_pass_ran = true;
        esc_summary.dirty_bindings = linear_bindings.size();
        const auto notes_before = notes_out.size();
        // Issue #2263: capture escape analysis into summary for Move elision
        // (validate_ownership also runs escape analysis; we re-run to fill
        // binding sets without changing validate_ownership's signature).
        {
            LinearEscapeAnalysisResult esc;
            std::vector<OwnershipNote> esc_notes;
            (void)analyze_linear_escape_for_dirty(flat, pool, flat.root, linear_bindings, esc_notes,
                                                  esc);
            esc_summary.escape = std::move(esc);
            esc_summary.escape_sites = esc_summary.escape.escape_sites;
            // Merge escape notes only when ownership walk would not; the
            // full validate_ownership below appends the same kinds — skip
            // duplicate notes from this capture pass.
            (void)esc_notes;
        }
        const bool ownership_pass =
            OwnershipEnv::validate_ownership(flat, pool, flat.root, linear_bindings, notes_out);
        std::vector<OwnershipNote> ownership_notes;
        if (notes_out.size() > notes_before) {
            ownership_notes.assign(notes_out.begin() + static_cast<std::ptrdiff_t>(notes_before),
                                   notes_out.end());
        }
        record_linear_ownership_mutation_metrics(metrics, true, ownership_notes, ownership_pass);
        esc_summary.violations += ownership_notes.size();
        if (metrics) {
            auto* m = static_cast<struct CompilerMetrics*>(metrics);
            m->linear_escape_reanalysis_total.fetch_add(1, std::memory_order_relaxed);
            m->ownership_dirty_revalidate_hits.fetch_add(linear_bindings.size(),
                                                         std::memory_order_relaxed);
        }
    }
    // Full re-sim (type-driven linear discovery) — closes the miss
    // window when dirty set omits a linear binding (#1875 AC: no miss).
    if (flat.root != NULL_NODE && flat.root < flat.size()) {
        const auto notes_before_full = notes_out.size();
        const bool full_pass =
            OwnershipEnv::validate_ownership_full(flat, pool, reg, flat.root, notes_out);
        if (notes_out.size() > notes_before_full || !linear_bindings.empty())
            ran_linear_validation = true;
        esc_summary.full_pass_ran = true;
        std::vector<OwnershipNote> full_notes;
        if (notes_out.size() > notes_before_full) {
            full_notes.assign(notes_out.begin() + static_cast<std::ptrdiff_t>(notes_before_full),
                              notes_out.end());
            esc_summary.violations += full_notes.size();
            record_linear_ownership_mutation_metrics(metrics, true, full_notes, full_pass);
        }
        if (metrics) {
            auto* m = static_cast<struct CompilerMetrics*>(metrics);
            m->linear_post_mutation_full_validate_total.fetch_add(1, std::memory_order_relaxed);
        }
        (void)full_pass;
    }
    if (metrics && ran_linear_validation) {
        auto* m = static_cast<struct CompilerMetrics*>(metrics);
        m->linear_post_mutation_hits_total.fetch_add(1, std::memory_order_relaxed);
        const auto checks = m->linear_post_mutation_checks_total.load(std::memory_order_relaxed);
        const auto hits = m->linear_post_mutation_hits_total.load(std::memory_order_relaxed);
        m->linear_post_mutation_validation_hit_rate.store(checks > 0 ? (hits * 100u) / checks : 0,
                                                          std::memory_order_relaxed);
    } else if (metrics) {
        auto* m = static_cast<struct CompilerMetrics*>(metrics);
        const auto checks = m->linear_post_mutation_checks_total.load(std::memory_order_relaxed);
        const auto hits = m->linear_post_mutation_hits_total.load(std::memory_order_relaxed);
        m->linear_post_mutation_validation_hit_rate.store(checks > 0 ? (hits * 100u) / checks : 0,
                                                          std::memory_order_relaxed);
    }
    // Issue #2263: publish escape summary for lowering MoveOp elision gate.
    // Active when a dirty or full linear pass ran (null summary = legacy).
    if (ran_linear_validation || esc_summary.dirty_pass_ran || esc_summary.full_pass_ran) {
        std::unordered_set<std::string> blocked;
        for (const auto& n : esc_summary.escape.escape_after_move_bindings)
            blocked.insert(n);
        for (const auto& n : esc_summary.escape.escape_while_borrowed_bindings)
            blocked.insert(n);
        // Also harvest kind-tagged ownership notes from this check.
        for (const auto& note : notes_out) {
            if (note.kind == "escape-after-move" || note.kind == "escape-while-borrowed") {
                // message: "escape-*: <name> is <state>"
                auto pos = note.message.find(": ");
                if (pos != std::string::npos) {
                    auto rest = note.message.substr(pos + 2);
                    auto sp = rest.find(' ');
                    if (sp != std::string::npos)
                        blocked.insert(rest.substr(0, sp));
                    else if (!rest.empty())
                        blocked.insert(rest);
                }
            }
        }
        // Issue #2286: publish under (TypeChecker*, cache_epoch_) so cross-eval
        // / cross-cow-gen contamination is impossible. Legacy process-wide
        // set_escape_move_elision_gate was the root cause of multi-eval
        // cross-block (#2274 / #2275 lineage).
        publish_escape_move_elision_gate_for_key(metrics, cache_epoch, true, blocked);
    }
    // Issue #1615: dirty Coercion nodes → post-coercion linear reval +
    // narrow_evidence accounting (closes linear/coercion blind spot).
    {
        CoercionMap coercion_sites;
        for (auto nid : dirty_nodes) {
            if (nid >= flat.size())
                continue;
            if (flat.get(nid).tag != NodeTag::Coercion)
                continue;
            const auto ne = static_cast<std::uint32_t>(flat.get(nid).float_value);
            // Issue #1873: recover provenance from node / mutation log
            // instead of hardcoding zeros (keeps cross-delta blame trails).
            std::uint32_t pred = flat.provenance(nid);
            std::uint64_t mut = 0;
            if (!flat.all_mutations().empty())
                mut = flat.all_mutations().back().mutation_id;
            coercion_sites.add(flat.parent_of(nid), 0, nid, /*type_tag=*/0, flat.type_id(nid), 0, 0,
                               pred, mut, ne);
        }
        if (!coercion_sites.empty())
            (void)revalidate_linear_after_coercion(flat, pool, reg, coercion_sites, &notes_out,
                                                   metrics);
    }
    // ── Occurrence-narrowing re-check on dirty nodes ─────────────
    find_occurrence_contexts(flat, pool, reg, dirty_nodes, notes_out);
    // Issue #612: refresh ADT ctor lists from mutated DefineType
    // nodes before re-running exhaustiveness (prevents stale
    // TypeRegistry entries after variant add/remove).
    refresh_adt_constructors_for_dirty_define_types_impl(flat, pool, reg, dirty_nodes, metrics);
    // Issue #260: nested match exhaustiveness + conservative fallback.
    recheck_match_exhaustiveness_in_dirty_scope(flat, pool, reg, dirty_nodes, rec, notes_out,
                                                metrics);
    // Issue #1617: Let-Poly / ADT targeted fallback when dirty scope
    // contains Let/LetRec (or reverify was truncated under guard).
    // Complements solve_delta's let_poly_truncation_fallback path.
    {
        std::vector<NodeId> let_poly_scopes;
        let_poly_scopes.reserve(8);
        for (auto nid : dirty_nodes) {
            if (nid >= flat.size())
                continue;
            const auto tag = flat.get(nid).tag;
            if (tag == NodeTag::Let || tag == NodeTag::LetRec)
                let_poly_scopes.push_back(nid);
        }
        const bool truncated_under_guard =
            metrics && static_cast<struct CompilerMetrics*>(metrics)
                               ->type_incremental_reverify_truncated_under_guard_total.load(
                                   std::memory_order_relaxed) > 0;
        if (!let_poly_scopes.empty() || truncated_under_guard) {
            if (metrics) {
                auto* m = static_cast<struct CompilerMetrics*>(metrics);
                m->let_poly_post_mutation_scope_total.fetch_add(
                    std::max<std::size_t>(1, let_poly_scopes.size()), std::memory_order_relaxed);
                m->let_poly_regeneralize_check_total.fetch_add(1, std::memory_order_relaxed);
            }
            // Expand dirty with Let descendants so occurrence + ADT
            // rechecks cover poly instantiation / match under Let.
            std::vector<NodeId> expanded = dirty_nodes;
            std::unordered_set<NodeId> seen(dirty_nodes.begin(), dirty_nodes.end());
            for (auto lid : let_poly_scopes) {
                std::vector<NodeId> sub;
                collect_descendants(flat, lid, sub);
                for (auto s : sub) {
                    if (seen.insert(s).second)
                        expanded.push_back(s);
                }
            }
            if (expanded.size() > dirty_nodes.size()) {
                find_occurrence_contexts(flat, pool, reg, expanded, notes_out);
                recheck_match_exhaustiveness_in_dirty_scope(flat, pool, reg, expanded, rec,
                                                            notes_out, metrics);
                revalidate_adt_typed_mutation_scope(flat, pool, reg, let_poly_scopes, rec,
                                                    /*cache_epoch=*/0, metrics);
            } else if (!let_poly_scopes.empty()) {
                revalidate_adt_typed_mutation_scope(flat, pool, reg, let_poly_scopes, rec,
                                                    /*cache_epoch=*/0, metrics);
            }
        }
    }
    for (auto& note : notes_out) {
        if (!note.source_mutation_id)
            note.source_mutation_id = rec.mutation_id;
        if (!note.blame)
            note.blame = BlameInfo{BlameParty::System, rec.operator_name, "mutation"};
    }
    if (notes_out.empty())
        return aura::ast::InvariantStatus::Ok;
    return aura::ast::InvariantStatus::Warnings;
}
// Issue #148 Phase 3 / #1456: identify the affected node set
// for a mutation. Used by TypeChecker::infer_flat_partial to
// scope partial re-inference.
//
// #1456 locality strategy (production self-modify loops):
//   1. Prefer rec.target_node as the primary dirty root. The
//      old path preferred parent_id, which for rebind/replace
//      is often a Begin/Module sequence — collect_descendants
//      then re-inferred EVERY sibling form (cascade).
//   2. Collect descendants of the primary only.
//   3. If parent_id is set and differs from primary, ADD the
//      parent node alone (structural attachment context) —
//      never the parent's full descendant set when primary is
//      already known.
//   4. Climb ancestors from primary with a locality boundary
//      stop at Define/Let/LetRec/Module/Interface (include the
//      boundary once, then stop). Prevents dirty-upward from
//      flooding the whole workspace.
//
// Issue #1923: for small leaf / expression primaries (not
// Define/Let/Module), skip ancestor climb beyond a single parent
// hop — recheck_nodes stays << full subtree for AI multi-round
// leaf typed_mutate.
//
// Returns empty vector if no usable root so the caller can
// fall back to a full infer_flat.
std::vector<aura::ast::NodeId>
affected_subtree_from_mutation(const aura::ast::FlatAST& flat,
                               const aura::ast::MutationRecord& rec) {
    using namespace aura::ast;
    auto is_locality_boundary = [](NodeTag t) noexcept {
        // Stop dirty-upward at binding / module-ish roots so a
        // rebind inside one Define does not re-infer siblings
        // under a shared Begin (Issue #1456).
        return t == NodeTag::Define || t == NodeTag::Let || t == NodeTag::LetRec ||
               t == NodeTag::DefineModule || t == NodeTag::Interface || t == NodeTag::Begin;
    };
    auto is_leafish_primary = [](NodeTag t) noexcept {
        // Expression-level mutations: no full binding rebind.
        return t == NodeTag::Variable || t == NodeTag::LiteralInt || t == NodeTag::LiteralFloat ||
               t == NodeTag::LiteralString || t == NodeTag::Call || t == NodeTag::IfExpr ||
               t == NodeTag::TypeAnnotation || t == NodeTag::Coercion || t == NodeTag::Pair;
    };
    // #1456: target first (precise), parent only as fallback.
    NodeId primary = NULL_NODE;
    if (rec.target_node != NULL_NODE && rec.target_node < flat.size())
        primary = rec.target_node;
    else if (rec.parent_id != NULL_NODE && rec.parent_id < flat.size())
        primary = rec.parent_id;
    if (primary == NULL_NODE)
        return {};
    // Issue #5893: a mutation aimed inside a quoted literal (or a define
    // whose new body is one) must not pull the datum into the code cone.
    // Retarget to the Quote; collect_code_descendants then stops there.
    {
        NodeId cur = primary;
        std::size_t safety = 0;
        while (cur != NULL_NODE && cur < flat.size() && safety++ < flat.size()) {
            if (flat.get(cur).tag == NodeTag::Quote) {
                primary = cur;
                break;
            }
            cur = flat.parent_of(cur);
        }
    }
    std::vector<NodeId> affected;
    std::unordered_set<NodeId> seen;
    // Issue #4682 (typecheck cone): the program-root Begin is never an
    // attachment context. Adding it made every rebind of a top-level
    // Define re-infer all W siblings (synthesize_flat_begin), so the
    // post-mutate typecheck scaled with workspace size. Top-level names
    // resolve through the engine's cached/host-visible bindings, same as
    // the per-symbol use-site roots.
    auto is_root_begin = [&](NodeId id) noexcept {
        if (id == primary)
            return false;
        if (flat.get(id).tag != NodeTag::Begin)
            return false;
        const NodeId par = flat.parent_of(id);
        return id == flat.root || par == NULL_NODE || par >= flat.size();
    };
    auto add = [&](NodeId id) {
        if (id == NULL_NODE || id >= flat.size())
            return;
        if (is_root_begin(id))
            return;
        if (seen.insert(id).second)
            affected.push_back(id);
    };
    // Primary subtree. Quote interiors stay out (#5893).
    {
        std::vector<NodeId> sub;
        collect_code_descendants(flat, primary, sub);
        for (auto id : sub)
            add(id);
    }
    // Parent as attachment context only (no sibling flood).
    if (rec.parent_id != NULL_NODE && rec.parent_id < flat.size() && rec.parent_id != primary)
        add(rec.parent_id);
    const auto primary_tag = flat.get(primary).tag;
    const bool leafish = is_leafish_primary(primary_tag) && !is_locality_boundary(primary_tag);
    // Issue #1923: leaf/expression primary → parent only (no climb).
    if (leafish) {
        NodeId par = flat.parent_of(primary);
        if (par != NULL_NODE && par < flat.size())
            add(par);
        return affected;
    }
    // Bounded dirty-upward climb from primary (binding / structure).
    {
        NodeId cur = flat.parent_of(primary);
        std::size_t safety = 0;
        while (cur != NULL_NODE && cur < flat.size() && safety++ < flat.size()) {
            add(cur);
            const auto t = flat.get(cur).tag;
            if (is_locality_boundary(t))
                break;
            cur = flat.parent_of(cur);
        }
    }
    // Also climb from parent when parent was set but primary is a
    // new subtree root not yet linked (replace-subtree) — still
    // stop at the first locality boundary.
    if (rec.parent_id != NULL_NODE && rec.parent_id < flat.size() && rec.parent_id != primary) {
        NodeId cur = flat.parent_of(rec.parent_id);
        std::size_t safety = 0;
        while (cur != NULL_NODE && cur < flat.size() && safety++ < flat.size()) {
            add(cur);
            const auto t = flat.get(cur).tag;
            if (is_locality_boundary(t))
                break;
            cur = flat.parent_of(cur);
        }
    }
    return affected;
}
// Issue #410: per-symbol affected subtree (foundation only —
// this is the observability helper, not the fast path yet).
// Walks the entire flat looking for Variable nodes whose
// sym_id matches the input. The result is the set of nodes
// that re-infer_flat_partial would visit if we wired this
// into infer_flat_partial (Phase 2/2).
//
// Performance: O(n) over all nodes. For very large ASTs this
// is wasteful; the production path should use
// DefUseIndex::query_def_use(sym).uses instead. The Aura
// primitive exposes this baseline + the per-sym walk side
// by side so users can see how often the DefUseIndex path
// would have saved work. For a body with N bindings and a
// mutate on sym S with K uses, the per-sym path returns K
// vs ancestor-only's ~N*K (all parent chain nodes per use).
//
// Returns empty vector if sym_id is INVALID_SYM. The def
// node itself (a Define/Let binding S) is NOT included —
// Variable nodes are use-sites only; the def re-checks itself
// via its own cached type lookup in synthesize_flat.
std::vector<aura::ast::NodeId> affected_subtree_for_symbol(const aura::ast::FlatAST& flat,
                                                           aura::ast::SymId sym_id) {
    using namespace aura::ast;
    std::vector<NodeId> affected;
    if (sym_id == INVALID_SYM)
        return affected;
    // Walk the flat once. Variable nodes carry their sym_id
    // in the sym_id_ column (aura::ast::FlatAST::sym_id).
    // The walk is a simple linear scan; for large workspaces
    // a future commit can route through DefUseIndex which is
    // O(uses) instead of O(n).
    const std::size_t n = flat.size();
    affected.reserve(n / 8); // rough heuristic: typical body has ~12% Variable density
    for (std::size_t i = 0; i < n; ++i) {
        // Issue #4682 step 5: column reads (no NodeView assembly).
        const auto nid = static_cast<NodeId>(i);
        if (flat.tag(nid) == NodeTag::Variable && flat.sym_id(nid) == sym_id)
            affected.push_back(nid);
    }
    return affected;
}
// ── Issue #1407 R1: ConstraintSolver engine-level cache helpers ──
// hash_node_shape / hash_node_shape_recursive compute an FNV-1a
// 64-bit fingerprint over the type-relevant shape of an AST node
// (tag, sym_id, int_value, float_value, recursive child hashes).
// Used as the cache key alongside NodeId + cache_epoch: when the
// shape doesn't change, the constraint solver would produce the
// same outcome and the cached SolveResult is safe to reuse.
//
// Bounded recursion (max depth 8) keeps the fingerprint cost
// O(subtree) but not O(full-AST). For deep expressions the
// fingerprint truncates to depth 8 — collisions cause a cache
// miss, never a wrong type.
namespace aura_detail_bj {
    constexpr std::uint64_t kFnvOffset = 1469598103934665603ull;
    constexpr std::uint64_t kFnvPrime = ::aura::compiler::hash::kFnvPrime;
    constexpr std::uint32_t kMaxShapeDepth = 8;
} // namespace aura_detail_bj
uint64_t TypeChecker::hash_node_shape(const aura::ast::FlatAST& flat, aura::ast::NodeId id,
                                      std::uint32_t depth) noexcept {
    if (id == aura::ast::NULL_NODE || id >= flat.size())
        return aura_detail_bj::kFnvOffset;
    return hash_node_shape_recursive(flat, flat.get(id), depth);
}
uint64_t TypeChecker::hash_node_shape_recursive(const aura::ast::FlatAST& flat,
                                                const aura::ast::NodeView& v,
                                                std::uint32_t depth) noexcept {
    using aura_detail_bj::kFnvOffset;
    using aura_detail_bj::kFnvPrime;
    using aura_detail_bj::kMaxShapeDepth;
    uint64_t h = kFnvOffset;
    h ^= static_cast<uint64_t>(v.tag);
    h *= kFnvPrime;
    h ^= static_cast<uint64_t>(v.sym_id);
    h *= kFnvPrime;
    h ^= static_cast<uint64_t>(static_cast<uint32_t>(v.int_value));
    h *= kFnvPrime;
    // Bit-cast double to uint64 for fingerprint (same bits, same float).
    uint64_t float_bits = 0;
    std::memcpy(&float_bits, &v.float_value, sizeof(double));
    h ^= float_bits;
    h *= kFnvPrime;
    h ^= static_cast<uint64_t>(v.type_id);
    h *= kFnvPrime;
    h ^= static_cast<uint64_t>(v.children.size());
    h *= kFnvPrime;
    if (depth + 1 < kMaxShapeDepth) {
        for (auto cid : v.children) {
            if (cid == aura::ast::NULL_NODE || cid >= flat.size())
                continue;
            auto cv = flat.get(cid);
            h ^= hash_node_shape_recursive(flat, cv, depth + 1);
            h *= kFnvPrime;
        }
    }
    return h;
}
// ── Issue #2028: stable constraint solver surface ─────────────────────────
// Issue #2343 / #2548: bounded var↔constraint subgraph for Agent self-repair.
// Seeds UF reps from live root sets + unresolved endpoints + occurrence
// goal replay misses, then walks var_to_constraints_ under a hard edge
// cap. Ranks seeds by edge degree DESC then reason DESC (prefer
// occurrence / let-poly over plain touched). Must stay O(seeds × adj)
// with caps — never dump the full CS. Caps unchanged (#2548 AC4).
void ConstraintSystem::export_unresolved_var_constraint_graph(
    const std::vector<Constraint>& unresolved, std::vector<UnresolvedGraphEdge>& edges_out,
    std::vector<std::uint32_t>& suggested_roots_out, std::size_t edge_cap, std::size_t root_cap,
    std::vector<std::uint8_t>* suggested_root_reasons_out,
    std::vector<std::uint32_t>* suggested_root_degrees_out) {
    edges_out.clear();
    suggested_roots_out.clear();
    if (suggested_root_reasons_out)
        suggested_root_reasons_out->clear();
    if (suggested_root_degrees_out)
        suggested_root_degrees_out->clear();
    if (edge_cap == 0)
        return;
    // Best reason per seed rep (higher SuggestedRootReason wins).
    std::unordered_map<std::uint32_t, std::uint8_t> seed_reason;
    seed_reason.reserve(touched_roots_.size() + occurrence_priority_roots_.size() +
                        let_poly_dirty_roots_.size() + pending_full_solve_roots_.size() +
                        unresolved.size() * 2 + occurrence_goals_.size());
    auto note_seed = [&](std::uint32_t rep, SuggestedRootReason why) {
        const auto w = static_cast<std::uint8_t>(why);
        auto it = seed_reason.find(rep);
        if (it == seed_reason.end() || it->second < w)
            seed_reason[rep] = w;
    };
    for (auto r : touched_roots_)
        note_seed(r, SuggestedRootReason::Touched);
    for (auto r : occurrence_priority_roots_)
        note_seed(r, SuggestedRootReason::Occurrence);
    for (auto r : let_poly_dirty_roots_)
        note_seed(r, SuggestedRootReason::LetPoly);
    for (auto r : pending_full_solve_roots_)
        note_seed(r, SuggestedRootReason::PendingFull);
    for (const auto& c : unresolved) {
        // Issue #2607: INSTANCE endpoints rank above plain unresolved
        // so degree-tied roots prefer polymorphic instantiate repair.
        const auto why = (c.kind == Constraint::INSTANCE) ? SuggestedRootReason::Instance
                                                          : SuggestedRootReason::UnresolvedEndpoint;
        if (c.lhs.valid())
            note_seed(find(c.lhs).index, why);
        if (c.rhs.valid())
            note_seed(find(c.rhs).index, why);
    }
    // Issue #2548: occurrence goals whose refined no longer matches live UF
    // (replay miss) — seed with OccurrenceReplayMiss so Agents reinfer those
    // vars first under TIMEOUT without a blind full solve.
    {
        const auto cur_epoch = current_epoch();
        for (const auto& goal : occurrence_goals_) {
            if (!goal.var.valid())
                continue;
            if (goal.epoch > 0 && goal.epoch < cur_epoch)
                continue;
            auto cur = find(goal.var);
            if (!consistent_unify(cur, goal.refined) && !consistent_unify(goal.refined, cur)) {
                note_seed(find(goal.var).index, SuggestedRootReason::OccurrenceReplayMiss);
            } else {
                // Live goal still consistent — still prefer as occurrence seed.
                note_seed(find(goal.var).index, SuggestedRootReason::Occurrence);
            }
        }
    }
    // Force-TIMEOUT path clears touched_roots_ before return; if seeds
    // still empty but reverse map has dirty entries, seed those reps so
    // Agents still see a non-empty subgraph under residual dirty.
    if (seed_reason.empty() && !var_to_constraints_.empty()) {
        for (const auto& [rep, indices] : var_to_constraints_) {
            for (auto idx : indices) {
                if (idx < constraint_dirty_.size() && constraint_dirty_[idx]) {
                    note_seed(rep, SuggestedRootReason::Touched);
                    break;
                }
            }
        }
    }
    if (seed_reason.empty())
        return;
    std::unordered_map<std::uint32_t, std::size_t> degree;
    std::unordered_set<std::uint64_t> seen_edge;
    degree.reserve(seed_reason.size());
    seen_edge.reserve(edge_cap * 2);
    for (const auto& [rep, _] : seed_reason) {
        auto it = var_to_constraints_.find(rep);
        if (it == var_to_constraints_.end())
            continue;
        for (auto idx : it->second) {
            if (idx >= constraints_.size())
                continue;
            const std::uint64_t key = (static_cast<std::uint64_t>(rep) << ::aura::scale::kBits32) |
                                      static_cast<std::uint64_t>(idx);
            if (!seen_edge.insert(key).second)
                continue;
            const auto& c = constraints_[idx];
            UnresolvedGraphEdge e;
            e.var_rep = rep;
            e.constraint_index = static_cast<std::uint32_t>(idx);
            e.kind = static_cast<std::uint8_t>(c.kind);
            e.lhs = c.lhs;
            e.rhs = c.rhs;
            edges_out.push_back(e);
            ++degree[rep];
            if (edges_out.size() >= edge_cap)
                break;
        }
        if (edges_out.size() >= edge_cap)
            break;
    }
    if (root_cap == 0)
        return;
    // Include seeds with degree 0 (no reverse edges) so occurrence /
    // let-poly roots still surface under residual-empty reverse map.
    for (const auto& [rep, _] : seed_reason) {
        if (degree.find(rep) == degree.end())
            degree[rep] = 0;
    }
    if (degree.empty())
        return;
    // Rank: degree DESC, then reason DESC (occurrence/let-poly preferred),
    // then rep ASC for stability.
    struct Ranked {
        std::size_t degree = 0;
        std::uint8_t reason = 0;
        std::uint32_t rep = 0;
    };
    std::vector<Ranked> ranked;
    ranked.reserve(degree.size());
    for (const auto& [rep, d] : degree) {
        Ranked r;
        r.degree = d;
        r.rep = rep;
        auto it = seed_reason.find(rep);
        r.reason = it != seed_reason.end()
                       ? it->second
                       : static_cast<std::uint8_t>(SuggestedRootReason::Touched);
        ranked.push_back(r);
    }
    std::sort(ranked.begin(), ranked.end(), [](const Ranked& a, const Ranked& b) {
        if (a.degree != b.degree)
            return a.degree > b.degree;
        if (a.reason != b.reason)
            return a.reason > b.reason; // prefer Occurrence / LetPoly
        return a.rep < b.rep;
    });
    suggested_roots_out.reserve(std::min(root_cap, ranked.size()));
    if (suggested_root_reasons_out)
        suggested_root_reasons_out->reserve(std::min(root_cap, ranked.size()));
    if (suggested_root_degrees_out)
        suggested_root_degrees_out->reserve(std::min(root_cap, ranked.size()));
    for (std::size_t i = 0; i < ranked.size() && suggested_roots_out.size() < root_cap; ++i) {
        suggested_roots_out.push_back(ranked[i].rep);
        if (suggested_root_reasons_out)
            suggested_root_reasons_out->push_back(ranked[i].reason);
        if (suggested_root_degrees_out)
            suggested_root_degrees_out->push_back(static_cast<std::uint32_t>(ranked[i].degree));
    }
}
SolveDeltaOccurrenceResult solve_delta_occurrence(ConstraintSystem& cs,
                                                  std::span<const TypeId> occurrence_vars,
                                                  std::vector<Constraint>* unresolved_out,
                                                  void* metrics) {
    auto* m = static_cast<CompilerMetrics*>(metrics ? metrics : cs.metrics_);
    // Issue #2028: restore retained blame anchors for forensic / provenance
    // continuity across clear_blame_context. Does NOT seed occurrence
    // priority — occurrence_goals_ remains sole authority (#2307).
    if (cs.active_mutation_id() == 0 && cs.retained_mutation_id() != 0) {
        cs.set_active_mutation_id(cs.retained_mutation_id());
        if (cs.active_predicate_cond_node() == 0 && cs.retained_predicate_cond_node() != 0)
            cs.set_active_blame_context(cs.retained_predicate_cond_node(), 0);
        if (m)
            m->cross_delta_solve_continuity_hits_total.fetch_add(1, std::memory_order_relaxed);
    }
    // Issue #2608: if live goal table empty but production/env snapshot
    // exists, rehydrate before priority replay (cross-delta after
    // steal/densify prune). Soft disabled path is zero-cost.
    if (cs.occurrence_goals_size() == 0)
        (void)cs.rehydrate_occurrence_from_persist(/*preferred_mid=*/0);
    // Issue #2307: occurrence_goals_ is the sole authority for occurrence
    // priority on solve_delta_occurrence. retained_* restore above is
    // #2028 provenance continuity only (active_mutation_id / continuity
    // hit) — it does not seed occurrence_priority_roots_. Multi-delta
    // priority comes from the live occurrence_goals_ table (epoch == 0
    // untagged OR epoch == current_epoch) — replayed below via
    // mark_touched_on_delta.
    for (const auto t : occurrence_vars) {
        if (t.valid())
            cs.mark_touched_on_delta(t, /*occurrence_narrow=*/true, /*record_goal=*/false);
    }
    // Issue #2278 (AC1): replay live OccurrenceGoal records into the
    // priority worklist so goals recorded on a prior delta still feed
    // solve_delta after clear_blame_context. Goals with
    // `epoch > 0 && epoch < cs.current_epoch()` are stale (pruned
    // defensively even if prune_occurrence_goals wasn't called yet);
    // untagged goals (epoch == 0) are always live. We call
    // mark_touched_on_delta (not note_occurrence_goal) so the goal
    // isn't double-recorded; we just re-inject occurrence_priority_roots_.
    std::size_t drifted_goals = 0;
    {
        // Copy: mark_touched_on_delta → note_occurrence_goal may push_back
        // into occurrence_goals_, reallocating the vector and invalidating a
        // live reference/iterator (ASAN heap-use-after-free in the replay
        // loop, 2026-09-02 batch run — stale goal reads poisoned drift
        // detection + priority replay).
        const auto goals = cs.occurrence_goals_for_test();
        std::size_t replayed = 0;
        std::size_t drifted = 0;
        const auto cur_epoch = cs.current_epoch();
        for (const auto& goal : goals) {
            if (!goal.var.valid())
                continue;
            if (goal.epoch > 0 && goal.epoch < cur_epoch)
                continue; // stale — prune_occurrence_goals covers it
            // Issue #2321: re-validate refined against current binding (drift
            // detection). If inconsistent, do not seed priority from this
            // goal; erase / mark goal stale + bump drift counters. Use
            // bidirectional consistent_unify (cur <-> refined) so gradual
            // Dynamic goals survive (AC3 invariant — no strict EQUAL-only
            // check). Live filter in affected_nodes_for_type uses live
            // flat.type_id, so storing a stale refined is safe to drop
            // (no false-negative empty affected for still-typed nodes).
            auto cur = cs.find(goal.var);
            if (!cs.consistent_unify(cur, goal.refined) &&
                !cs.consistent_unify(goal.refined, cur)) {
                if (m) {
                    m->occurrence_goal_refined_drift_total.fetch_add(1, std::memory_order_relaxed);
                    m->occurrence_goal_stale_drop_total.fetch_add(1, std::memory_order_relaxed);
                }
                ++drifted;
                continue;
            }
            // Issue #4583: priority re-inject only. note_occurrence_goal
            // lives inside mark_touched_on_delta; recording on replay
            // duplicated the table (see the record_goal flag).
            cs.mark_touched_on_delta(goal.var, /*occurrence_narrow=*/true,
                                     /*record_goal=*/false);
            ++replayed;
        }
        if (replayed > 0 && m)
            m->occurrence_goal_replay_total.fetch_add(replayed, std::memory_order_relaxed);
        // Issue #2647 / #2548: refined-drift goals must not vanish as silent
        // SOLVED — export miss count even when dirty worklist is empty.
        if (drifted > 0 && m) {
            m->type_repair_occurrence_replay_miss_count.fetch_add(
                static_cast<std::uint64_t>(drifted), std::memory_order_relaxed);
        }
        drifted_goals = drifted;
    }
    SolveDeltaOccurrenceResult r;
    // Issue #2107: always collect unresolved into the result so Agents
    // get a structured list even when the caller passes nullptr.
    // Mirror into unresolved_out when provided (no double-own — copy).
    r.status = cs.solve_delta(&r.unresolved);
    if (unresolved_out)
        *unresolved_out = r.unresolved;
    // Issue #2647 AC3 / #3788: drifted goals → not silent SOLVED without
    // miss export. All-drift (no remaining priority roots) → CONFLICT
    // (#2647). Partial drift under production/Full → CONFLICT too so
    // Agents cannot see SOLVED while dependents stay under-marked
    // (#3788); Soft/Off keep miss counters without escalate (contract).
    if (drifted_goals > 0) {
        r.occurrence_replay_miss_count += drifted_goals;
        const bool hard_drift = aura::compiler::typed_audit::production_defaults_active() ||
                                aura::compiler::typed_audit::get_strategy() ==
                                    aura::compiler::typed_audit::AuditStrategy::Full;
        if (r.status == SolveResult::SOLVED) {
            if (cs.occurrence_priority_roots_size() == 0) {
                // All live goals drifted / dropped — surface CONFLICT so Agents
                // do not treat empty-dirty + dead goals as green.
                r.status = SolveResult::CONFLICT;
            } else if (hard_drift) {
                r.status = SolveResult::CONFLICT;
            }
        }
        // Issue #3794: Agent-face belt for #3788 — latch grant/commit refuse
        // until dependents drained (next SDO with drifted_goals==0 clears).
        // Soft/Off: miss counters only (no latch).
        if (hard_drift)
            aura::compiler::typed_audit::note_occurrence_partial_drift_grant_refuse(/*hard=*/true);
    } else {
        // Issue #3794: drained — clear the grant-refuse latch.
        aura::compiler::typed_audit::clear_occurrence_partial_drift_grant_refuse();
    }
    r.occurrence_priority_roots = cs.occurrence_priority_roots_size();
    r.let_poly_roots = cs.let_poly_dirty_roots_size();
    r.touched_roots = cs.touched_roots_size();
    // Provenance continuity: complete blame, live/restored active
    // mutation, retained forensic anchor (#2028), or live OccurrenceGoal
    // table (#2307 sole authority for priority replay).
    r.provenance_continuity = cs.last_blame_chain().is_complete() ||
                              cs.last_blame_chain().complete || cs.active_mutation_id() != 0 ||
                              cs.retained_mutation_id() != 0 ||
                              !cs.occurrence_goals_for_test().empty();
    // Issue #2107: reverify truncation / unscanned expand-next set.
    const auto& blame = cs.last_blame_chain();
    r.truncated_reverify = blame.truncated_reverify || cs.last_reverify_truncated();
    r.unscanned_constraint_count = blame.unscanned_constraint_count != 0
                                       ? blame.unscanned_constraint_count
                                       : cs.last_reverify_unscanned();
    // Unique affected_node sample for Agent repair loops (AC5).
    {
        std::unordered_set<std::uint32_t> seen;
        auto push_node = [&](std::uint32_t n) {
            if (n == 0 || !seen.insert(n).second)
                return;
            r.unresolved_affected_nodes.push_back(n);
        };
        for (const auto& c : r.unresolved)
            push_node(c.affected_node);
        for (const auto& f : blame.frames)
            push_node(f.affected_node);
        // Cap sample so query ring stays small.
        constexpr std::size_t kAffectedSampleCap = 16;
        if (r.unresolved_affected_nodes.size() > kAffectedSampleCap)
            r.unresolved_affected_nodes.resize(kAffectedSampleCap);
    }
    // Issue #2343 / #2548: var↔constraint subgraph export on TIMEOUT /
    // CONFLICT. SOLVED + empty worklist → skip (zero-cost happy path).
    // Fills suggested_roots + parallel reasons/degrees (#2548).
    if (r.status == SolveResult::TIMEOUT ||
        (r.status == SolveResult::CONFLICT && !r.unresolved.empty())) {
        // Issue #2643: bounded sample of INSTANCE depth-cap hints for
        // Agent self-repair (re-instantiate polymorphic call sites before
        // full solve). On TIMEOUT + non-empty worklist, every INSTANCE
        // constraint in r.unresolved is a cap-hit goal (cap re-queues
        // until pass limit — see ConstraintSystem::solve). Synthesize
        // hints directly from the constraint shape (no need to re-run
        // consistent_instance). Zero-cost on SOLVED / no INSTANCE goals.
        if (r.status == SolveResult::TIMEOUT) {
            for (const auto& c : r.unresolved) {
                if (c.kind != Constraint::INSTANCE)
                    continue;
                if (r.instance_repair_hints.size() >= kInstanceRepairHintCap)
                    break;
                InstanceRepairHint h;
                h.var_rep = cs.find(c.lhs).index;
                h.depth_used = static_cast<std::uint32_t>(kInstanceDepthCap);
                h.depth_cap = static_cast<std::uint32_t>(kInstanceDepthCap);
                h.poly = c.lhs;
                h.site_node = c.affected_node;
                r.instance_repair_hints.push_back(h);
            }
            // Mirror bounded sample onto durable repair atomics so
            // query:type-timeout-repair-stats can publish without
            // holding a live SolveDeltaOccurrenceResult (#2284 pattern).
            if (m) {
                m->type_repair_instance_hint_count.store(
                    static_cast<std::uint32_t>(r.instance_repair_hints.size()),
                    std::memory_order_relaxed);
                for (std::size_t i = 0;
                     i < r.instance_repair_hints.size() && i < kInstanceRepairHintCap; ++i) {
                    const auto& h = r.instance_repair_hints[i];
                    m->type_repair_instance_hint_depth_used[i].store(h.depth_used,
                                                                     std::memory_order_relaxed);
                    m->type_repair_instance_hint_depth_cap[i].store(h.depth_cap,
                                                                    std::memory_order_relaxed);
                    m->type_repair_instance_hint_poly[i].store(h.poly.index,
                                                               std::memory_order_relaxed);
                    m->type_repair_instance_hint_var_rep[i].store(h.var_rep,
                                                                  std::memory_order_relaxed);
                    m->type_repair_instance_hint_site_node[i].store(h.site_node,
                                                                    std::memory_order_relaxed);
                }
                if (!r.instance_repair_hints.empty()) {
                    m->instance_depth_cap_repair_hint_total.fetch_add(
                        r.instance_repair_hints.size(), std::memory_order_relaxed);
                }
            }
        }
        cs.export_unresolved_var_constraint_graph(
            r.unresolved, r.unresolved_graph_edges, r.suggested_roots, kUnresolvedGraphEdgeCap,
            kUnresolvedGraphSuggestedRootsCap, &r.suggested_root_reasons,
            &r.suggested_root_degrees);
        // Count structured reasons for Agent dashboards.
        for (auto why : r.suggested_root_reasons) {
            if (why == static_cast<std::uint8_t>(SuggestedRootReason::LetPoly))
                ++r.let_poly_suggested_count;
            if (why == static_cast<std::uint8_t>(SuggestedRootReason::Occurrence) ||
                why == static_cast<std::uint8_t>(SuggestedRootReason::OccurrenceReplayMiss))
                ++r.occurrence_suggested_count;
            if (why == static_cast<std::uint8_t>(SuggestedRootReason::OccurrenceReplayMiss))
                ++r.occurrence_replay_miss_count;
        }
    }
    if (m) {
        m->solve_delta_occurrence_total.fetch_add(1, std::memory_order_relaxed);
        if (r.provenance_continuity)
            m->solve_delta_occurrence_stable_total.fetch_add(1, std::memory_order_relaxed);
        // Issue #2107: Agent-visible unresolved export counters.
        m->solve_delta_unresolved_last_count.store(r.unresolved.size(), std::memory_order_relaxed);
        m->solve_delta_unscanned_last.store(r.unscanned_constraint_count,
                                            std::memory_order_relaxed);
        m->solve_delta_truncated_reverify_last.store(r.truncated_reverify ? 1 : 0,
                                                     std::memory_order_relaxed);
        m->solve_delta_unresolved_affected_sample_len.store(r.unresolved_affected_nodes.size(),
                                                            std::memory_order_relaxed);
        // Pack first 4 affected node ids into fixed atomics for query.
        const std::uint32_t samples[4] = {
            r.unresolved_affected_nodes.size() > 0 ? r.unresolved_affected_nodes[0] : 0u,
            r.unresolved_affected_nodes.size() > 1 ? r.unresolved_affected_nodes[1] : 0u,
            r.unresolved_affected_nodes.size() > 2 ? r.unresolved_affected_nodes[2] : 0u,
            r.unresolved_affected_nodes.size() > 3 ? r.unresolved_affected_nodes[3] : 0u,
        };
        m->solve_delta_unresolved_affected_0.store(samples[0], std::memory_order_relaxed);
        m->solve_delta_unresolved_affected_1.store(samples[1], std::memory_order_relaxed);
        m->solve_delta_unresolved_affected_2.store(samples[2], std::memory_order_relaxed);
        m->solve_delta_unresolved_affected_3.store(samples[3], std::memory_order_relaxed);
        if (!r.unresolved.empty()) {
            m->solve_delta_unresolved_export_total.fetch_add(1, std::memory_order_relaxed);
            m->solve_delta_unresolved_constraints_total.fetch_add(r.unresolved.size(),
                                                                  std::memory_order_relaxed);
            // Issue #2195: first unresolved goal kind for Agent export
            // (TIMEOUT + CONFLICT both land here when list non-empty).
            m->last_unresolved_goal_kind.store(static_cast<std::uint64_t>(r.unresolved[0].kind),
                                               std::memory_order_relaxed);
        }
        if (r.status == SolveResult::TIMEOUT) {
            m->solve_delta_timeout_unresolved_total.fetch_add(1, std::memory_order_relaxed);
            // TIMEOUT with empty list still documents kind=0 (EQUAL default).
            if (r.unresolved.empty()) {
                m->last_unresolved_goal_kind.store(0, std::memory_order_relaxed);
            }
        }
        // Issue #2343: mirror graph sample onto durable repair metrics so
        // query:type-timeout-repair-stats can publish edges without holding
        // a live SolveDeltaOccurrenceResult. Gated on TIMEOUT / CONFLICT —
        // SOLVED path does not touch these atomics (AC3 zero-cost happy path).
        if (r.status == SolveResult::TIMEOUT ||
            (r.status == SolveResult::CONFLICT && !r.unresolved.empty())) {
            const std::size_t ec = r.unresolved_graph_edges.size();
            const std::size_t rc = r.suggested_roots.size();
            m->type_repair_unresolved_edge_count.store(ec, std::memory_order_relaxed);
            m->type_repair_suggested_root_count.store(rc, std::memory_order_relaxed);
            const std::size_t root_pub =
                std::min(rc, static_cast<std::size_t>(kUnresolvedGraphSuggestedRootsCap));
            for (std::size_t i = 0; i < kUnresolvedGraphSuggestedRootsCap; ++i) {
                m->type_repair_suggested_roots[i].store(i < root_pub ? r.suggested_roots[i] : 0u,
                                                        std::memory_order_relaxed);
                // Issue #2548: parallel reason + degree tags.
                const std::uint8_t why =
                    i < r.suggested_root_reasons.size() ? r.suggested_root_reasons[i] : 0u;
                const std::uint32_t deg =
                    i < r.suggested_root_degrees.size() ? r.suggested_root_degrees[i] : 0u;
                m->type_repair_suggested_root_reasons[i].store(why, std::memory_order_relaxed);
                m->type_repair_suggested_root_degrees[i].store(deg, std::memory_order_relaxed);
            }
            m->type_repair_occurrence_replay_miss_count.store(r.occurrence_replay_miss_count,
                                                              std::memory_order_relaxed);
            m->type_repair_let_poly_suggested_count.store(r.let_poly_suggested_count,
                                                          std::memory_order_relaxed);
            m->type_repair_occurrence_suggested_count.store(r.occurrence_suggested_count,
                                                            std::memory_order_relaxed);
            const std::size_t edge_pub =
                std::min(ec, static_cast<std::size_t>(kUnresolvedGraphEdgeQueryCap));
            for (std::size_t i = 0; i < kUnresolvedGraphEdgeQueryCap; ++i) {
                if (i < edge_pub) {
                    const auto& e = r.unresolved_graph_edges[i];
                    m->type_repair_edge_var[i].store(e.var_rep, std::memory_order_relaxed);
                    m->type_repair_edge_cix[i].store(e.constraint_index, std::memory_order_relaxed);
                    m->type_repair_edge_kind[i].store(e.kind, std::memory_order_relaxed);
                    m->type_repair_edge_lhs[i].store(e.lhs.index, std::memory_order_relaxed);
                    m->type_repair_edge_rhs[i].store(e.rhs.index, std::memory_order_relaxed);
                } else {
                    m->type_repair_edge_var[i].store(0, std::memory_order_relaxed);
                    m->type_repair_edge_cix[i].store(0, std::memory_order_relaxed);
                    m->type_repair_edge_kind[i].store(0, std::memory_order_relaxed);
                    m->type_repair_edge_lhs[i].store(0, std::memory_order_relaxed);
                    m->type_repair_edge_rhs[i].store(0, std::memory_order_relaxed);
                }
            }
            // Count how many TIMEOUT/CONFLICT exports produced ≥1 edge
            // (Agent dashboard: repair graph fire rate).
            if (ec > 0)
                m->type_repair_graph_export_total.fetch_add(1, std::memory_order_relaxed);
            // Issue #2548: export with structured reasons (even if edge empty).
            if (rc > 0)
                m->type_repair_rich_roots_export_total.fetch_add(1, std::memory_order_relaxed);
        }
    }
    return r;
}
TypeId let_poly_instantiate_with_provenance(ConstraintSystem& cs, TypeRegistry& reg,
                                            TypeId forall_id, std::uint64_t mutation_id,
                                            std::uint32_t provenance_node, void* metrics) {
    auto* m = static_cast<CompilerMetrics*>(metrics ? metrics : cs.metrics_);
    if (!forall_id.valid() || reg.tag_of(forall_id) != TypeTag::FORALL) {
        return TypeId{};
    }
    if (mutation_id != 0)
        cs.set_active_mutation_id(mutation_id);
    if (provenance_node != 0) {
        cs.set_active_blame_context(/*predicate=*/0, provenance_node);
        cs.push_blame_affected_node(provenance_node);
    }
    std::vector<TypeId> fresh_binders;
    fresh_binders.reserve(4);
    auto inst = reg.instantiate(forall_id, [&]() {
        auto v = cs.fresh_var();
        fresh_binders.push_back(v);
        return v;
    });
    for (const auto v : fresh_binders)
        cs.mark_let_poly_dirty(v);
    // Body may itself be a var after substitution — keep it on the dirty set.
    if (inst.valid() && reg.is_var(inst))
        cs.mark_let_poly_dirty(inst);
    if (m) {
        m->let_poly_instantiate_provenance_total.fetch_add(1, std::memory_order_relaxed);
        m->let_poly_regeneralize_check_total.fetch_add(1, std::memory_order_relaxed);
    }
    return inst;
}
std::size_t selective_adt_guardshape_renarrow(FlatAST& flat, const StringPool& pool,
                                              TypeRegistry& reg,
                                              const std::vector<NodeId>& dirty_roots,
                                              void* metrics) {
    if (dirty_roots.empty())
        return 0;
    // Refresh ADT ctor lists for any dirty DefineType roots first.
    refresh_adt_constructors_for_dirty_define_types(flat, pool, reg, dirty_roots, metrics);
    std::size_t sites = 0;
    std::unordered_set<NodeId> visited;
    visited.reserve(dirty_roots.size() * 2);
    auto consider = [&](NodeId id) {
        if (id == NULL_NODE || id >= flat.size())
            return;
        if (!visited.insert(id).second)
            return;
        const auto v = flat.get(id);
        // GuardShape / occurrence: IfExpr sites under dirty cascade.
        if (v.tag == NodeTag::IfExpr) {
            ++sites;
            if (metrics) {
                auto* m = static_cast<CompilerMetrics*>(metrics);
                m->type_incremental_epoch_sync_hits_total.fetch_add(1, std::memory_order_relaxed);
            }
            return;
        }
        // ADT match exhaustiveness re-check (match-let nodes).
        if (flat.get_match_info(id) != nullptr) {
            auto r = check_match_exhaustiveness(flat, pool, reg, id);
            if (r.checked) {
                ++sites;
                if (metrics) {
                    auto* m = static_cast<CompilerMetrics*>(metrics);
                    m->adt_occurrence_narrow_in_match_total.fetch_add(1, std::memory_order_relaxed);
                }
            }
            return;
        }
        // Let nodes that host match desugar (__match_tmp lineage).
        if (v.tag == NodeTag::Let || v.tag == NodeTag::LetRec) {
            auto r = check_match_exhaustiveness(flat, pool, reg, id);
            if (r.checked) {
                ++sites;
                if (metrics) {
                    auto* m = static_cast<CompilerMetrics*>(metrics);
                    m->adt_occurrence_narrow_in_match_total.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
    };
    for (const auto root : dirty_roots) {
        consider(root);
        if (root == NULL_NODE || root >= flat.size())
            continue;
        // One level of children — dirty cascade already expanded upward;
        // keep renarrow local (cross-delta stability).
        for (const auto c : flat.get(root).children)
            consider(c);
    }
    if (metrics && sites > 0) {
        auto* m = static_cast<CompilerMetrics*>(metrics);
        m->adt_guardshape_selective_renarrow_total.fetch_add(sites, std::memory_order_relaxed);
    }
    return sites;
}
// Issue #2644: batch-level TypeVar refined consistency (anti SOLVED-but-drift).
// Groups occurrence_goals_ by UF rep, checks pairwise consistent_unify both
// directions. AC4 zero cost on empty table. Returns true when every pair
// of live goals for the same var agrees on refined (or only one goal for
// that var exists). Returns false on any pair that fails consistent_unify
// both directions (drift). Caller routes to Soft observe vs production
// reject based on typed_audit::production_defaults_active().
bool ConstraintSystem::check_occurrence_refined_consistency() noexcept {
    if (occurrence_goals_.empty())
        return true; // AC4: empty goals → no scan (zero cost)
    // First-seen goal index per UF rep. Pairwise compare subsequent goals
    // against the first-seen for that rep. O(goals) average, O(goals^2)
    // worst case if all goals share one rep — bounded in practice by
    // occurrence_goals_size() cap (small under normal workloads).
    std::unordered_map<std::uint32_t, std::size_t> rep_first;
    rep_first.reserve(occurrence_goals_.size());
    for (std::size_t i = 0; i < occurrence_goals_.size(); ++i) {
        const auto& g = occurrence_goals_[i];
        if (!g.var.valid())
            continue;
        const auto rep = find(g.var).index;
        auto it = rep_first.find(rep);
        if (it == rep_first.end()) {
            rep_first.emplace(rep, i);
            continue;
        }
        const auto& other = occurrence_goals_[it->second];
        // AC1: incompatible refined on same rep (both directions fail).
        if (!consistent_unify(g.refined, other.refined) &&
            !consistent_unify(other.refined, g.refined)) {
            return false;
        }
    }
    return true;
}
// Issue #2672: drift-injection soak for #2646 cone-truncate outside-cone
// invalidate. Test-only helper — forces the per-Engine-state that
// infer_flat_partial would set when its partial cone is truncated
// (last_partial_cone_truncated_ + last_partial_cone_dropped_), and
// mirrors to the process-wide atomics via
// typed_audit::publish_partial_cone_truncate so #2621 commit_readiness
// gate sees the truncated state. Hermetic — no production cost outside
// test builds.
//
// Note: helper lives on TypeChecker (NOT InferenceEngine — the
// last_partial_cone_* members live on TypeChecker because the engine
// is short-lived per infer_flat call; the long-lived TypeChecker
// accumulates the per-call state for visibility). #2672 ship
// originally placed the helper on InferenceEngine which failed to
// compile — the production path goes through Evaluator's wrapper
// which calls typed_audit::publish_partial_cone_truncate directly.
void TypeChecker::force_partial_cone_truncate_for_test(std::uint64_t dropped_count) noexcept {
    last_partial_cone_truncated_ = true;
    last_partial_cone_dropped_ = dropped_count;
    aura::compiler::typed_audit::publish_partial_cone_truncate(/*truncated=*/true, dropped_count,
                                                               /*fanout=*/0);
}
} // namespace aura::compiler
