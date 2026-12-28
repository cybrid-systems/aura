// type_checker_ownership.cpp — OwnershipEnv & linear escape analysis (#6312)
// Split out of type_checker_impl.cpp into its own aura.compiler.type_checker
// module implementation unit to shorten incremental compiles.
module;
#include "core/scale_constants.hh"
#include "core/transparent_string_hash.hh"
#include "compiler/typed_mutation_audit.h"
#include <cstddef>
#include <cstdint>
module aura.compiler.type_checker;
import std;
#define AURA_HAVE_STD_MODULE 1
import aura.core.mutation;

namespace aura::compiler {
using namespace aura::ast;
using namespace aura::core;
using namespace aura::diag;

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
    contract_assert(root == aura::ast::NULL_NODE || root < flat.size());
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

} // namespace aura::compiler
