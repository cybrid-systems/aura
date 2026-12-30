// evaluator_primitives_workspace.cpp — P0 step 12: workspace:* primitives
// aura.compiler.evaluator module partition; registered via evaluator_primitives_registry.cpp.

module;

#include "runtime_shared.h"
#include "security_capabilities.h"
#include "typed_mutation_audit.h" // Issue #4435: production_defaults_active
#include "core/ownership.hh"      // #4936 immortal<T>
#include "core/address_bits.hh"   // #5662: densify slot addresses

module aura.compiler.evaluator;

import std;
import aura.core.ast;
import aura.compiler.value;
import aura.compiler.lowering; // Issue #2784: unparse_node for sync-from body
import aura.parser.parser;

namespace aura::compiler::primitives_detail {

using EvalValue = types::EvalValue;
using PrimRegistrar = std::function_ref<void(std::string, PrimFn)>;
using WorkspaceTree = aura::compiler::WorkspaceTree;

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
using types::is_vector;
using types::is_void;
using types::make_bool;
using types::make_cell;
using types::make_closure;
using types::make_error;
using types::make_float;
using types::make_hash;
using types::make_int;
using types::make_keyword;
using types::make_pair;
using types::make_primitive;
using types::make_string;
using types::make_vector;
using types::make_void;

// Issue #4778: the active workspace (WorkspaceTree::active_idx_,
// ev.workspace_flat_/pool_) is Evaluator-global, not per fiber. Since #4717
// fiber bodies run in parallel, so N bodies doing `workspace :switch w` raced
// each other: one fiber's mutate:rebind landed in another fiber's worldline
// or in root. Decision (option 2 of the issue): a worldline is driven by ONE
// fiber at a time. The first fiber body that switches onto a non-root
// workspace becomes the driver; until it switches back to 0 (or is joined)
// another fiber body's switch / merge / delete / discard is an error. Use
// per-fiber COW overlays (#4715) for parallel trials. The host thread (fiber
// id 0) is not a parallel body: it may always switch and its switch clears
// the claim.
std::int64_t fiber_body_id() noexcept; // evaluator_primitives_messaging.cpp
struct WorldlineDriver {
    const void* tree = nullptr;
    std::uint64_t fiber = 0; // 0 = no fiber body holds the worldline
};
std::mutex& worldline_driver_mtx() {
    static std::mutex m;
    return m;
}
std::unordered_map<const void*, WorldlineDriver>& worldline_drivers() {
    static ::aura::core::immortal<std::unordered_map<const void*, WorldlineDriver>> m;
    return *m;
}
// Fiber id holding the worldline of evaluator `key` (tree `tree`) other than
// the caller, or 0.
std::uint64_t worldline_foreign_driver(const void* key, const void* tree, std::uint64_t caller) {
    if (caller == 0)
        return 0;
    std::scoped_lock lk(worldline_driver_mtx());
    auto& m = worldline_drivers();
    auto it = m.find(key);
    if (it == m.end() || it->second.tree != tree || it->second.fiber == 0 ||
        it->second.fiber == caller)
        return 0;
    return it->second.fiber;
}
// Called from the fiber:join body-release hook (evaluator_primitives_messaging.cpp): a joined
// fiber no longer drives any worldline.
void workspace_driver_release_fiber(std::uint64_t fiber_id) noexcept {
    if (fiber_id == 0)
        return;
    try {
        std::scoped_lock lk(worldline_driver_mtx());
        for (auto& [k, d] : worldline_drivers())
            if (d.fiber == fiber_id)
                d.fiber = 0;
    } catch (...) {
        // [SILENCE-PRIM-#4778] deliberate: this release hook is noexcept and runs
        // from the fiber:join teardown, so a mutex/system_error must not escape
        // into a join. Clearing the driver row is best-effort; a missed reset is
        // corrected by the next acquire.
    }
}

// Issue #4776: top-level define texts of a source (name -> unparsed define,
// first define of a name wins - the same normalization workspace :merge
// applies to the root side). Nested begin is the multi-form root.
std::unordered_map<std::string, std::string> top_define_texts(const std::string& source) {
    std::unordered_map<std::string, std::string> out;
    if (source.empty())
        return out;
    aura::ast::StringPool pool;
    aura::ast::FlatAST flat;
    auto pr = aura::parser::parse_to_flat(source, flat, pool);
    if (!pr.success || pr.root == aura::ast::NULL_NODE)
        return out;
    flat.root = pr.root;
    std::vector<aura::ast::NodeId> stack{pr.root};
    std::vector<aura::ast::NodeId> order;
    while (!stack.empty()) {
        const auto id = stack.back();
        stack.pop_back();
        if (id == aura::ast::NULL_NODE || id >= flat.size())
            continue;
        const auto v = flat.get(id);
        if (v.tag == aura::ast::NodeTag::Begin) {
            for (auto it = v.children.rbegin(); it != v.children.rend(); ++it)
                stack.push_back(*it);
            continue;
        }
        if (v.tag == aura::ast::NodeTag::Define && v.sym_id != aura::ast::INVALID_SYM)
            order.push_back(id);
    }
    for (const auto id : order) {
        auto nm = std::string(pool.resolve(flat.get(id).sym_id));
        if (!nm.empty() && !out.contains(nm))
            out.emplace(std::move(nm), unparse_node(flat, pool, id, 0));
    }
    return out;
}

// Issue #4435: parser output is User. Copy MacroIntroduced from the
// still-live displaced subtree onto the reparsed nodes. False means the
// old id is gone or the shape differs — caller must not set_child.
[[nodiscard]] bool copy_displaced_macro_markers(aura::ast::FlatAST& flat,
                                                aura::ast::NodeId old_root,
                                                aura::ast::NodeId new_root) {
    if (old_root == aura::ast::NULL_NODE || new_root == aura::ast::NULL_NODE)
        return false;
    struct Item {
        aura::ast::NodeId old_id;
        aura::ast::NodeId new_id;
    };
    std::vector<Item> stack;
    stack.push_back(Item{old_root, new_root});
    constexpr std::size_t kMaxNodes = 1024;
    std::size_t seen = 0;
    while (!stack.empty()) {
        if (seen >= kMaxNodes)
            return false;
        const auto item = stack.back();
        stack.pop_back();
        ++seen;
        if (!flat.is_live_node(item.old_id) || !flat.is_live_node(item.new_id))
            return false;
        const auto old_n = flat.get(item.old_id);
        const auto new_n = flat.get(item.new_id);
        if (old_n.tag != new_n.tag || old_n.children.size() != new_n.children.size())
            return false;
        std::vector<aura::ast::NodeId> old_kids(old_n.children.begin(), old_n.children.end());
        std::vector<aura::ast::NodeId> new_kids(new_n.children.begin(), new_n.children.end());
        if (flat.is_macro_introduced(item.old_id))
            flat.set_marker(item.new_id, aura::ast::SyntaxMarker::MacroIntroduced);
        for (std::size_t i = 0; i < old_kids.size(); ++i)
            stack.push_back(Item{old_kids[i], new_kids[i]});
    }
    return true;
}

// Issue #4778: see WorldlineDriver.
EvalValue RegSplitParts::workspace_worldline_driver_error(Evaluator& ev, std::string_view op,
                                                          std::uint64_t holder) {
    return make_primitive_error(
        ev.string_heap_, ev.error_values_,
        std::format("{}: the active worldline is driven by fiber {}; a parallel fiber body "
                    "must not switch workspaces - use per-fiber overlays (#4715) instead "
                    "(#4778)",
                    op, holder),
        ev.primitive_error_counter_ptr());
}

// Helper: get a workspace's source code by ID (Issue #5033: shared by the
// sync / merge / conflict parts).
std::string RegSplitParts::workspace_ws_source(Evaluator& ev, std::uint32_t ws_id) {
    auto* tree = static_cast<WorkspaceTree*>(ev.workspace_tree_);
    if (!tree || ws_id >= tree->size())
        return "";
    auto& ws = tree->nodes_[ws_id];
    if (!ws.flat || !ws.pool)
        return "";
    // Switch to this workspace temporarily to get source
    auto saved_flat = ev.workspace_flat_;
    auto saved_pool = ev.workspace_pool_;
    ev.workspace_flat_ = ws.flat;
    ev.workspace_pool_ = ws.pool;

    auto src_fn = ev.primitives_.lookup("current-source");
    std::string source;
    if (src_fn) {
        // Issue #135: pass :workspace keyword so current-source
        // reads the workspace flat (ev.workspace_flat_) rather than
        // the per-eval current flat (current_flat_). The latter
        // would return the script being evaluated, not the
        // workspace's saved source — causing merge/discard/
        // conflicts-with to operate on the wrong data.
        std::uint64_t ws_kw = ev.intern_keyword_slot(":workspace");
        auto src = (*src_fn)({types::make_keyword(ws_kw)});
        if (is_string(src)) {
            auto sidx = as_string_idx(src);
            if (sidx < ev.string_heap_.size())
                source = ev.string_at(sidx);
        }
    }
    ev.workspace_flat_ = saved_flat;
    ev.workspace_pool_ = saved_pool;
    return source;
}

// Issue #4369 / #4352: EnvFrame::pool_ is the pool its SymIds were
// interned in. A COW child pool is freed by delete/discard; the
// mutation-boundary dual-path walk then resolve()s through that
// pointer. Drop the pointer first. String bindings stay authoritative.
void RegSplitParts::workspace_detach_frames_from_pool(Evaluator& ev,
                                                      const aura::ast::StringPool* dying) {
    if (!dying)
        return;
    if (ev.top_env().pool() == dying) {
        if (ev.workspace_pool_ && ev.workspace_pool_ != dying)
            ev.top_env().set_pool(ev.workspace_pool_);
        else
            ev.top_env().set_pool(nullptr);
    }
    std::array<std::unique_lock<std::shared_mutex>, Evaluator::kEnvFramesShardCount> wlock;
    for (std::size_t i = 0; i < Evaluator::kEnvFramesShardCount; ++i)
        wlock[i] = std::unique_lock<std::shared_mutex>(ev.env_frame_shard_mu(i));
    for (auto& fr : ev.env_frames_) {
        if (fr.pool_ == dying)
            fr.pool_ = nullptr;
    }
}

void register_workspace_primitives(PrimRegistrar add, Evaluator& ev,
                                   std::function<void()> destroy_defuse_index) {
    // Issue #2628: private PrimFn table for op-dispatch (not public names).
    auto w_impls = std::make_shared<std::unordered_map<std::string, PrimFn>>();

    // Issue #5033: registration order is the original single-function order.
    // One part per workspace responsibility group; bodies are unchanged.
    RegSplitParts::register_workspace_snapshot_primitives(add, ev);
    RegSplitParts::register_workspace_layering_primitives(add, ev, w_impls);
    RegSplitParts::register_workspace_inspection_primitives(add, ev);
    RegSplitParts::register_workspace_lifecycle_primitives(add, ev, w_impls, destroy_defuse_index);
    RegSplitParts::register_workspace_memory_primitives(add, ev);
    RegSplitParts::register_workspace_delete_primitives(add, ev, destroy_defuse_index);
    RegSplitParts::register_workspace_lock_primitives(add, ev, w_impls);
    RegSplitParts::register_workspace_sync_primitives(add, ev);
    RegSplitParts::register_workspace_discard_primitives(add, ev, destroy_defuse_index);
    RegSplitParts::register_workspace_merge_primitives(add, ev, w_impls, destroy_defuse_index);
    RegSplitParts::register_workspace_conflict_primitives(add, ev);
    RegSplitParts::register_workspace_dispatch_primitive(add, ev, w_impls);

    // Issue #2628: core workspace:* public aliases removed (use (workspace :op)).
}

// Issue #5033: one report row of the (workspace :merge) splice.
struct WorkspaceMergeReport {
    std::string name;
    bool want_merged = false;
    bool conflict = false; // Issue #4776
};

// Issue #5033: top-level form scan shared by the (workspace :merge) phases.
struct WorkspaceTopForm {
    std::string name;
    aura::ast::NodeId id = aura::ast::NULL_NODE;
    bool is_define = false;
};

std::vector<WorkspaceTopForm>
RegSplitParts::workspace_collect_top(const aura::ast::FlatAST& flat,
                                     const aura::ast::StringPool& pool, aura::ast::NodeId root) {
    std::vector<WorkspaceTopForm> forms;
    auto add = [&](auto& self, aura::ast::NodeId id) -> void {
        if (id == aura::ast::NULL_NODE || id >= flat.size())
            return;
        auto v = flat.get(id);
        if (v.tag == aura::ast::NodeTag::Begin) {
            for (auto c : v.children)
                self(self, c);
            return;
        }
        WorkspaceTopForm form;
        form.id = id;
        if (v.tag == aura::ast::NodeTag::Define && v.sym_id != aura::ast::INVALID_SYM) {
            form.name = std::string(pool.resolve(v.sym_id));
            form.is_define = !form.name.empty();
        }
        forms.push_back(std::move(form));
    };
    add(add, root);
    return forms;
}

// Issue #5033: splice phase of (workspace :merge) — the parent/child
// top-level form walk split out of the registration lambda.
void RegSplitParts::workspace_merge_splice(
    bool parent_parsed, const std::string& parent_source, const aura::ast::FlatAST& parent_flat,
    const aura::ast::StringPool& parent_pool, const std::vector<std::string>& child_order,
    std::unordered_map<std::string, std::string>& child_text,
    const std::shared_ptr<const std::unordered_map<std::string, std::string>>& merge_base_a,
    std::vector<WorkspaceMergeReport>& reports, std::string& merged) {
    auto append_form = [&merged](const std::string& text) {
        if (text.empty())
            return;
        if (!merged.empty())
            merged.push_back('\n');
        merged += text;
    };
    if (!parent_parsed) {
        // Cannot splice. Do not append the child after the parent.
        for (const auto& name : child_order)
            reports.push_back(WorkspaceMergeReport{name, false});
    } else {
        std::unordered_set<std::string> emitted;
        if (!parent_source.empty()) {
            auto parent_forms =
                RegSplitParts::workspace_collect_top(parent_flat, parent_pool, parent_flat.root);
            for (const auto& form : parent_forms) {
                if (!form.is_define) {
                    append_form(unparse_node(parent_flat, parent_pool, form.id, 0));
                    continue;
                }
                if (!emitted.insert(form.name).second)
                    continue;
                auto parent_text = unparse_node(parent_flat, parent_pool, form.id, 0);
                auto it = child_text.find(form.name);
                if (it == child_text.end()) {
                    append_form(parent_text);
                    continue;
                }
                if (it->second.empty() || it->second == parent_text) {
                    append_form(parent_text);
                    if (it->second.empty())
                        reports.push_back(WorkspaceMergeReport{form.name, false});
                    continue;
                }
                // Issue #4776: three-way (base / root / child). A child
                // text equal to the fork base is not a child edit: keep
                // root's (possibly newer) define. Both sides edited
                // since the fork -> conflict.
                if (merge_base_a) {
                    auto bit = merge_base_a->find(form.name);
                    const bool child_edited =
                        bit == merge_base_a->end() || bit->second != it->second;
                    const bool root_edited =
                        bit == merge_base_a->end() || bit->second != parent_text;
                    if (!child_edited) {
                        append_form(parent_text);
                        continue;
                    }
                    if (root_edited) {
                        append_form(parent_text);
                        reports.push_back(WorkspaceMergeReport{form.name, false, true});
                        continue;
                    }
                }
                append_form(it->second);
                reports.push_back(WorkspaceMergeReport{form.name, true});
            }
        }
        for (const auto& name : child_order) {
            if (emitted.count(name))
                continue;
            const auto& text = child_text[name];
            if (text.empty()) {
                reports.push_back(WorkspaceMergeReport{name, false});
                continue;
            }
            // Issue #4776: a name in the base but gone from root was
            // deleted on root after the fork. An unchanged child copy
            // stays deleted; an edited one conflicts.
            if (merge_base_a) {
                auto bit = merge_base_a->find(name);
                if (bit != merge_base_a->end()) {
                    if (bit->second != text)
                        reports.push_back(WorkspaceMergeReport{name, false, true});
                    continue;
                }
            }
            append_form(text);
            reports.push_back(WorkspaceMergeReport{name, true});
        }
    }
}

// Issue #5033: workspace snapshots + rollback surfaces.
void RegSplitParts::register_workspace_snapshot_primitives(PrimRegistrar add, Evaluator& ev) {
    // Issue #5141: the dead `if (false) add("workspace:snapshot")` convenience
    // wrapper (#737 / #2788) is gone. (mutate :snapshot name) is the surface.

    // Issue #737 / #2788: (mutate :rollback-to name-or-id) → #t on
    // success; typed make_merr on failure:
    //   "not-found"         — name/id does not resolve
    //   "concurrent-delete" — name hit but sources_ shorter / pair drift
    //   "bad-arg" / "no-restore"
    // Name→id resolve + sources_ size check share one exclusive
    // workspace lock (Issue #2788); restore runs after the lock is
    // released so ast:restore's MutationBoundaryGuard cannot deadlock.
    ev.primitives().add_hidden("mw:rollback-to", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty())
            return ev.make_merr("bad-arg", "workspace:rollback-to: missing name-or-id");
        auto restore_fn = ev.primitives_.lookup("mw:restore");
        if (!restore_fn)
            return ev.make_merr("no-restore", "workspace:rollback-to: ast:restore unavailable");

        // Issue #2788: resolve under exclusive lock so snapshot_names_ and
        // snapshot_sources_ are observed as one consistent pair, then
        // release before calling restore (Guard takes exclusive itself).
        std::optional<std::size_t> resolved;
        std::string err_kind;
        std::string err_msg;
        {
            Evaluator::WorkspaceUniqueIfNeeded wlock(ev);
            if (is_int(a[0])) {
                const auto id = static_cast<std::size_t>(as_int(a[0]));
                if (!ev.snapshot_exists(id)) {
                    err_kind = "not-found";
                    err_msg = "workspace:rollback-to: snapshot id out of range";
                } else {
                    resolved = id;
                }
            } else if (!is_string(a[0])) {
                err_kind = "bad-arg";
                err_msg = "workspace:rollback-to: expected string name or int id";
            } else {
                const auto name_idx = as_string_idx(a[0]);
                if (name_idx >= ev.string_heap_.size()) {
                    err_kind = "bad-arg";
                    err_msg = "workspace:rollback-to: name string index out of range";
                } else {
                    // Copy name under lock (stable identity for match).
                    const std::string target = ev.string_at(name_idx);
                    const auto names_n = ev.snapshot_names_.size();
                    const auto sources_n = ev.snapshot_sources_.size();
                    const bool diverged = names_n != sources_n;

                    bool found = false;
                    for (std::size_t i = 0; i < names_n; ++i) {
                        if (ev.snapshot_names_[i] != target)
                            continue;
                        found = true;
                        // Name match must also be valid in sources_ —
                        // otherwise vectors drifted (concurrent delete
                        // or incomplete pair update).
                        if (i >= sources_n) {
                            err_kind = "concurrent-delete";
                            err_msg = "workspace:rollback-to: name matched but "
                                      "snapshot_sources_ shorter (vector pair drift)";
                        } else {
                            resolved = ev.snapshot_id_at(i);
                        }
                        break;
                    }
                    if (!found && err_kind.empty()) {
                        // Fallback: auto-generated "snapshot-N" names.
                        constexpr std::string_view prefix = "snapshot-";
                        if (target.size() > prefix.size() &&
                            target.substr(0, prefix.size()) == prefix) {
                            try {
                                const auto id = static_cast<std::size_t>(
                                    std::stoull(target.substr(prefix.size())));
                                if (ev.snapshot_exists(id)) {
                                    resolved = id;
                                } else if (diverged && id >= ev.snapshot_base_id_ &&
                                           id - ev.snapshot_base_id_ < names_n) {
                                    err_kind = "concurrent-delete";
                                    err_msg = "workspace:rollback-to: snapshot-N "
                                              "beyond sources_ size (vector pair drift)";
                                } else {
                                    err_kind = "not-found";
                                    err_msg = "workspace:rollback-to: snapshot-N id "
                                              "out of range";
                                }
                            } catch (...) {
                                // [SILENCE-PRIM-#615] snapshot-N name parse
                                // failure → typed bad-arg (not silent #f;
                                // Issue #2788). Documented error→value
                                // pattern (#1669 class A).
                                err_kind = "bad-arg";
                                err_msg = "workspace:rollback-to: invalid snapshot-N form";
                            }
                        } else {
                            err_kind = "not-found";
                            err_msg = "workspace:rollback-to: snapshot name not found";
                        }
                    }
                }
            }
        } // release workspace exclusive before restore

        if (!err_kind.empty())
            return ev.make_merr(err_kind, err_msg);
        if (!resolved)
            return ev.make_merr("not-found", "workspace:rollback-to: snapshot not resolved");
        return (*restore_fn)({make_int(static_cast<std::int64_t>(*resolved))});
    });

    // (mutate :rollback-latest) → mutation-id of the most recent
    //   committed mutation, after rolling it back. Returns 0 if no
    //   committed mutation exists. Issue #142: convenience wrapper
    //   for LLM callers that don't track mutation IDs.
    //
    //   For subtree mutations (mutate :replace-subtree), the actual
    //   re-parse and re-attach happens here, since the AST layer's
    //   rollback only marks the record as rolled back and bumps
    //   generation (it doesn't have access to the parser).
    //
    // Issue #2787: single reverse walk; mutate the found record in
    // place (no second O(N) search by mutation_id). Field-level path
    // uses try_rollback_record(rec) instead of rollback(mid). Exclusive
    // WorkspaceUniqueIfNeeded already serializes concurrent log appends.
    ev.primitives().add_hidden("mw:rollback-latest", [&ev](const auto&) -> EvalValue {
        // Issue #1994 (F-004) / Wave1 B-09: unique workspace lock, but
        // adopt outer MutationBoundaryGuard exclusive hold (no re-lock).
        Evaluator::WorkspaceUniqueIfNeeded wlock(ev);
        if (!ev.workspace_flat_ || !ev.workspace_pool_)
            return make_int(0);
        // Non-const: COW-detaches via all_mutations() write conversion (#2457).
        auto& log = ev.workspace_flat_->all_mutations();
        for (std::size_t ri = log.size(); ri > 0; --ri) {
            const std::size_t idx = ri - 1;
            auto& rec = log[idx];
            if (rec.status != aura::ast::MutationStatus::Committed)
                continue;
            // For subtree records, re-parse + re-attach, then mark via index
            // (stable under parse: parse_to_flat does not push mutation_log).
            if (rec.has_subtree_rollback && rec.parent_id != aura::ast::NULL_NODE &&
                !rec.old_subtree_source.empty()) {
                // Snapshot fields before parse (defensive; exclusive lock
                // already prevents concurrent log mutation).
                const auto parent_id = rec.parent_id;
                const auto child_idx = rec.child_idx;
                const auto mid = rec.mutation_id;
                const std::string old_src = rec.old_subtree_source;
                // Issue #4435: old_value is the displaced root; new_value is 1
                // when that subtree held MacroIntroduced.
                const auto displaced_root = static_cast<aura::ast::NodeId>(rec.old_value);
                const auto displaced_macro = rec.new_value;
                const auto size_before_parse = ev.workspace_flat_->size();
                auto pr =
                    aura::parser::parse_to_flat(old_src, *ev.workspace_flat_, *ev.workspace_pool_);
                if (pr.success && pr.root != aura::ast::NULL_NODE) {
                    // Production face only. Soft/Off keeps the text reparse.
                    const bool prod_face =
                        aura::compiler::typed_audit::production_defaults_active() &&
                        ev.effect_sandbox_mode() != 0;
                    if (prod_face && displaced_macro != 0 &&
                        !copy_displaced_macro_markers(*ev.workspace_flat_, displaced_root,
                                                      pr.root)) {
                        ev.record_hygiene_violation_attempt();
                        aura::compiler::macro_exp::note_hygiene_last_limit_reason(
                            aura::compiler::macro_exp::kHygieneLimitReasonMacroIntroduced);
                        if (size_before_parse < ev.workspace_flat_->size())
                            (void)ev.workspace_flat_->free_orphan_nodes_from(
                                static_cast<aura::ast::NodeId>(size_before_parse));
                        return make_int(0);
                    }
                    ev.workspace_flat_->set_child(parent_id, child_idx, pr.root);
                    // try_rollback_record: status + generation bump + dirty
                    // (SubtreeMark path). Re-resolve by index after parse
                    // (log vector itself is not reallocated by parse_to_flat).
                    auto& log2 = ev.workspace_flat_->all_mutations();
                    if (idx < log2.size() && log2[idx].mutation_id == mid) {
                        (void)ev.workspace_flat_->try_rollback_record(log2[idx]);
                    } else {
                        // Index identity broken (should not happen under lock).
                        return make_int(0);
                    }
                    return make_int(static_cast<std::int64_t>(mid));
                }
                // Parse failed — leave record committed, report failure
                return make_int(0);
            }
            // Field-level: O(1) via record ref — no second mutation_id walk.
            const auto mid = rec.mutation_id;
            if (ev.workspace_flat_->try_rollback_record(rec).has_value())
                return make_int(static_cast<std::int64_t>(mid));
            return make_int(0);
        }
        return make_int(0);
    });
}

// Issue #5033: COW workspace layering (create + mutation count).
void RegSplitParts::register_workspace_layering_primitives(PrimRegistrar add, Evaluator& ev,
                                                           std::shared_ptr<ImplTable> w_impls) {

    // (workspace:mutation-count) → total mutations recorded
    ObservabilityPrims::register_stats_impl(
        "workspace:mutation-count", [&ev](const auto&) -> EvalValue {
            // Issue #1994 / Wave1 B-09: pin (shared or adopt Guard exclusive).
            auto pin = ev.pin_workspace_flat();
            if (!pin)
                return make_int(0);
            return make_int(static_cast<std::int64_t>(pin->mutation_count()));
        });
    // ═══════════════════════════════════════════════════════════════
    // ═══════════════════════════════════════════════════════════════
    // P13: Workspace Layering (P1 — COW + read-only lock)
    // ═══════════════════════════════════════════════════════════════

    // (workspace :create name) → workspace ID (COW, no clone until mutate)
    (*w_impls)["workspace:create"] = PrimFn{[&ev](std::span<const EvalValue> a) -> EvalValue {
        // Issue #4776: the fork base of the three-way merge - the parent's
        // define texts now. Read before the unique lock (current-source
        // reads the workspace).
        std::string fork_base_source;
        if (ev.workspace_flat_ && ev.workspace_pool_) {
            if (auto src_fn = ev.primitives_.lookup("current-source")) {
                std::uint64_t ws_kw = ev.intern_keyword_slot(":workspace");
                auto src = (*src_fn)({types::make_keyword(ws_kw)});
                if (is_string(src)) {
                    auto sidx = as_string_idx(src);
                    if (sidx < ev.string_heap_.size())
                        fork_base_source = ev.string_at(sidx);
                }
            }
        }
        auto fork_base = std::make_shared<const std::unordered_map<std::string, std::string>>(
            top_define_texts(fork_base_source));
        // Issue #1994 / Wave1 B-09: unique workspace lock, adopt outer Guard.
        Evaluator::WorkspaceUniqueIfNeeded wlock(ev);
        // Issue #1566: tenant isolation on workspace structural ops.
        if (!ev.check_workspace_isolation(0, 0, 0, "workspace:create"))
            return make_int(-1);
        // Ensure tree exists
        if (!ev.workspace_tree_) {
            auto wtt = std::make_unique<WorkspaceTree>();
            WorkspaceNode root;
            root.name = "root";
            root.is_root = true;
            root.has_own_flat = true;
            root.flat = ev.workspace_flat_;
            root.pool = ev.workspace_pool_;
            wtt->nodes_.push_back(std::move(root));
            ev.workspace_tree_ = wtt.release(); // freed by Evaluator::destroy_workspace_tree
        }
        auto* wt = static_cast<WorkspaceTree*>(ev.workspace_tree_);
        // If this is a shared tree (e.g., from serve mode), update the root
        // node's flat/pool to reflect this session's current workspace state.
        // This ensures each session's root is its own code while child
        // workspaces are shared across sessions.
        ev.update_shared_tree_root();
        std::string name;
        // Issue #1081: bounds-check string_heap_ before index.
        if (a.size() >= 1 && is_string(a[0])) {
            const auto sidx = as_string_idx(a[0]);
            if (sidx < ev.string_heap_.size())
                name = ev.string_at(sidx);
        }
        if (name.empty())
            name = "ws-" + std::to_string(wt->size());
        auto parent_idx = wt->active_idx();
        auto id = wt->create_child(name, parent_idx, ev.workspace_flat_, ev.workspace_pool_);
        if (id < wt->size())
            wt->nodes_[id].merge_base = std::move(fork_base); // Issue #4776
        return make_int(static_cast<std::int64_t>(id));
    }};
}

// Issue #5033: cross-layer resolve + define lookup.
void RegSplitParts::register_workspace_inspection_primitives(PrimRegistrar add, Evaluator& ev) {

    // Issue #276: (query :resolve-stable-ref from-layer node-id gen [to-layer])
    // Remaps a StableNodeRef captured in one workspace layer to the
    // current (or explicit) target layer. Cross-layer resolution uses
    // the per-layer NodeIdRemapTable and treats unchanged nodes as live
    // even when generation advanced after a child-layer mutate.
    ev.primitives().add_hidden(
        "qr:resolve-stable-ref", [&ev](std::span<const EvalValue> a) -> EvalValue {
            // Issue #1994 / Wave1 B-09: pin (shared or adopt Guard exclusive).
            auto pin = ev.pin_workspace_flat();
            if (a.size() < 3 || !is_int(a[0]) || !is_int(a[1]) || !is_int(a[2]) ||
                !ev.workspace_tree_ || !pin)
                return make_void();
            // Issue #1566: cross-layer resolve is a tenant boundary; optional
            // 5th arg = ref tenant_id for provenance check.
            const auto ref_tenant =
                a.size() >= 5 && is_int(a[4]) ? static_cast<std::uint64_t>(as_int(a[4])) : 0;
            if (!ev.check_workspace_isolation(0, ref_tenant, 0, "qr:resolve-stable-ref"))
                return make_void();
            auto* wt = static_cast<WorkspaceTree*>(ev.workspace_tree_);
            auto from_layer = static_cast<std::uint32_t>(as_int(a[0]));
            auto node_id = static_cast<aura::ast::NodeId>(as_int(a[1]));
            auto gen = static_cast<std::uint16_t>(as_int(a[2]));
            auto to_layer = wt->active_idx();
            if (a.size() >= 4 && is_int(a[3]))
                to_layer = static_cast<std::uint32_t>(as_int(a[3]));
            aura::ast::FlatAST::StableNodeRef src_ref{node_id, gen, 0, from_layer, 0, 0, 0, 0};
            if (a.size() >= 5 && is_int(a[4])) {
                src_ref.workspace_id = static_cast<std::uint32_t>(as_int(a[4]));
                if (src_ref.workspace_id != from_layer) {
                    ev.bump_provenance_mismatch();
                    // Issue #818: fiber/workspace provenance mismatch prevented.
                    ev.bump_stable_ref_fiber_workspace_mismatch_prevented();
                }
            }
            auto resolved = wt->resolve_stable_ref(from_layer, src_ref, to_layer);
            if (!resolved) {
                ev.bump_stable_ref_workspace_resolve_miss();
                return make_void();
            }
            ev.bump_stable_ref_workspace_resolve();
            // Issue #818: successful cross-layer resolve counts as cross-COW refresh.
            ev.bump_stable_ref_cross_cow_refresh();
            ev.bump_stable_ref_provenance_enforced();
            // Issue #424: return (id . (gen . nil)) — same stable-ref
            // pair shape as (query :stable-ref) so (query :ref-valid?)
            // accepts cross-layer resolved refs.
            auto gen_pid = ev.pairs_.size();
            ev.pairs_.push_back({make_int(static_cast<std::int64_t>(resolved->gen)), make_void()});
            auto pair_pid = ev.pairs_.size();
            ev.pairs_.push_back(
                {make_int(static_cast<std::int64_t>(resolved->id)), make_pair(gen_pid)});
            return make_pair(pair_pid);
        });

    // Issue #372: (query :find-define name)
    //   → NodeId of the first Define node whose name matches
    //     `name` in the current workspace's flat, or void if
    //     not found.
    //
    // Works across COW layers: each layer has its own
    // StringPool (so the same name interned in two layers has
    // different SymIds), but name-based lookup goes through
    // the *current* layer's pool and AST. A caller who
    // captured a StableNodeRef in the parent layer and then
    // (workspace :switch) to a child can re-resolve by name:
    //
    //   (workspace :switch parent-id)
    //   (define ref-id (query :find-define "my-fn"))
    //   (workspace :switch child-id)
    //   (define child-ref (query :find-define "my-fn"))
    //
    // The two NodeIds may differ (parent's pre-mutation vs
    // child's post-COW), but both refer to "my-fn" in their
    // respective layers.
    //
    // Falls back to the implicit root workspace's flat + pool
    // when no WorkspaceTree is initialized (no (workspace :create)
    // has been called yet) — useful for ad-hoc lookups in tests
    // and for callers that haven't adopted the workspace_tree.
    ev.primitives().add_hidden("qr:find-define", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty() || !is_string(a[0]) || !ev.workspace_flat_ || !ev.workspace_pool_)
            return make_void();
        auto name_idx = as_string_idx(a[0]);
        if (name_idx >= ev.string_heap_.size())
            return make_void();
        const auto& name = ev.string_at(name_idx);
        // Prefer the active workspace layer's flat + pool when
        // a WorkspaceTree exists (so (workspace :switch) actually
        // changes where lookups go). If the tree is missing or
        // the active layer is unset, fall back to the implicit
        // root workspace's flat + pool — top-level (define ...)
        // from previous eval() calls still live there.
        if (ev.workspace_tree_) {
            auto* wt = static_cast<WorkspaceTree*>(ev.workspace_tree_);
            auto* ws = wt->active();
            if (ws && ws->flat && ws->pool) {
                auto found = ws->flat->find_define_by_name(*ws->pool, name);
                if (!found)
                    return make_void();
                return make_int(static_cast<std::int64_t>(*found));
            }
        }
        auto found = ev.workspace_flat_->find_define_by_name(*ev.workspace_pool_, name);
        if (!found)
            return make_void();
        return make_int(static_cast<std::int64_t>(*found));
    });
}

// Issue #5033: workspace switch/current/list lifecycle.
void RegSplitParts::register_workspace_lifecycle_primitives(
    PrimRegistrar add, Evaluator& ev, std::shared_ptr<ImplTable> w_impls,
    std::function<void()> destroy_defuse_index) {

    // (workspace :switch id) → #t
    (*w_impls)["workspace:switch"] = PrimFn{[&ev, destroy_defuse_index](
                                                std::span<const EvalValue> a) -> EvalValue {
        if (a.empty() || !is_int(a[0]) || !ev.workspace_tree_)
            return make_bool(false);
        // Issue #1566: tenant isolation before layer switch.
        if (!ev.check_workspace_isolation(0, 0, 0, "workspace:switch"))
            return make_bool(false);
        auto* wt = static_cast<WorkspaceTree*>(ev.workspace_tree_);
        auto idx = static_cast<std::uint32_t>(as_int(a[0]));
        // Issue #4778: claim the worldline before switching (check + claim
        // under one lock so two bodies cannot both pass); undo on failure.
        const auto caller_a = static_cast<std::uint64_t>(fiber_body_id());
        WorldlineDriver prev_claim{};
        {
            std::scoped_lock lk(worldline_driver_mtx());
            auto& d = worldline_drivers()[&ev];
            if (d.tree != ev.workspace_tree_)
                d = WorldlineDriver{ev.workspace_tree_, 0};
            if (caller_a != 0 && d.fiber != 0 && d.fiber != caller_a)
                return RegSplitParts::workspace_worldline_driver_error(ev, "workspace :switch",
                                                                       d.fiber);
            prev_claim = d;
            // Issue #5980: a fiber keeps the worldline claim through its
            // whole body, including the switch back to root and the
            // eval-current that follows it. Releasing on idx==0 let another
            // body claim and replace the global workspace mid-drive, so the
            // finishing body's eval-current ran on the wrong worldline.
            // The join hook (workspace_driver_release_fiber) releases.
            d.fiber = caller_a != 0 ? caller_a : 0;
        }
        // Issue #5980: the switch mutates the shared WorkspaceTree
        // (active_idx / nodes_[].flat / Evaluator workspace pointers) and
        // must serialize with workspace:create, which holds this lock.
        Evaluator::WorkspaceUniqueIfNeeded wlock(ev);
        if (!wt->set_active(idx)) {
            std::scoped_lock lk(worldline_driver_mtx());
            worldline_drivers()[&ev] = prev_claim;
            return make_bool(false);
        }
        // Issue #2785: single bind block (was duplicate assign — incomplete
        // refactor). Issue #141: COW stays lazy (no ensure_local_flat on
        // switch). Issue #738: sync COW epoch into flat for StableNodeRef.
        auto* ws = wt->active();
        if (ws) {
            ev.workspace_flat_ = ws->flat;
            ev.workspace_pool_ = ws->pool;
            if (ws->flat)
                ws->flat->set_workspace_cow_epoch(ws->cow_epoch);
            ev.workspace_read_only_ = ws->read_only;
        } else {
            ev.workspace_flat_ = nullptr;
            ev.workspace_pool_ = nullptr;
            ev.workspace_read_only_ = false;
        }
        // (ASAN fix #107 leak) delete the old index.
        destroy_defuse_index();
        // Issue #4368: function_sources_ is process-global. A child
        // rebind publishes the child's body, and the next root
        // eval-current specialises that text over root's tree.
        // Republish the defines of the flat we just switched to.
        if (ev.workspace_flat_ && ev.workspace_pool_ && ev.update_function_source_fn_) {
            auto& flat = *ev.workspace_flat_;
            auto* pool = ev.workspace_pool_;
            const auto root = flat.root;
            if (root != aura::ast::NULL_NODE && root < flat.size() && !flat.is_free_slot(root)) {
                std::vector<unsigned char> seen(static_cast<std::size_t>(flat.size()), 0);
                std::vector<aura::ast::NodeId> pending;
                pending.push_back(root);
                while (!pending.empty()) {
                    const auto cur = pending.back();
                    pending.pop_back();
                    if (cur == aura::ast::NULL_NODE || cur >= flat.size() ||
                        seen[static_cast<std::size_t>(cur)] || flat.is_free_slot(cur))
                        continue;
                    seen[static_cast<std::size_t>(cur)] = 1;
                    const auto v = flat.get(cur);
                    if (v.tag == aura::ast::NodeTag::Define && v.sym_id != aura::ast::INVALID_SYM) {
                        auto nm = std::string(pool->resolve(v.sym_id));
                        if (!nm.empty()) {
                            auto src = unparse_node(flat, *pool, cur, 0);
                            if (!src.empty())
                                ev.update_function_source_fn_(nm, src);
                        }
                    }
                    for (auto child : v.children)
                        pending.push_back(child);
                }
            }
        }
        // top_env is shared. Re-eval this flat so a call before the
        // next eval-current already sees this workspace's procedures.
        // The same flat object again (switch onto a child that still
        // shares it, after restore) must not re-eval: that walk does
        // not return. A different flat reinstalls the define cells
        // captured last time this flat was evaluated (#4632). The
        // re-eval runs only when that flat's content stamp moved.
        if (ev.workspace_flat_ != ev.defines_bound_flat_) {
            ev.rebind_workspace_defines_on_switch();
            ev.defines_bound_flat_ = ev.workspace_flat_;
        } else {
            // Issue #5314: the child added a module define and eval-current
            // did not move defines_bound_flat_. The parent pointer matches,
            // so the re-eval above is skipped; the shared import cell still
            // has to be put back.
            ev.restore_shadowed_import_cells();
        }
        return make_bool(true);
    }};

    // (workspace :current) → id
    (*w_impls)["workspace:current"] = PrimFn{[&ev](const auto&) -> EvalValue {
        if (!ev.workspace_tree_)
            return make_int(0);
        auto* wt = static_cast<WorkspaceTree*>(ev.workspace_tree_);
        return make_int(static_cast<std::int64_t>(wt->active_idx()));
    }};

    // (workspace :list) → ((id name [flags]) ...)
    // Issue #2789: skip tombstoned layers (deleted via delete_child /
    // recursive subtree delete) so orphans/leaks do not appear in list.
    (*w_impls)["workspace:list"] = PrimFn{[&ev](const auto&) -> EvalValue {
        if (!ev.workspace_tree_)
            return make_void();
        auto* wt = static_cast<WorkspaceTree*>(ev.workspace_tree_);
        EvalValue result = make_void();
        for (int i = static_cast<int>(wt->size()) - 1; i >= 0; --i) {
            const auto u = static_cast<std::uint32_t>(i);
            if (wt->is_tombstone(u))
                continue;
            auto& n = (*wt).nodes_[static_cast<std::size_t>(i)];
            auto active_flag = (u == wt->active_idx());
            auto name_idx = ev.string_heap_.mint(n.name);
            auto name_pair = ev.pairs_.size();
            ev.pairs_.push_back({make_string(name_idx), make_int(active_flag ? 1 : 0)});
            auto entry_pair = ev.pairs_.size();
            ev.pairs_.push_back({make_int(i), make_pair(name_pair)});
            auto cons_pair = ev.pairs_.size();
            ev.pairs_.push_back({make_pair(entry_pair), result});
            result = make_pair(cons_pair);
        }
        return result;
    }};
}

// Issue #5033: workspace memory budget + concurrency policy.
void RegSplitParts::register_workspace_memory_primitives(PrimRegistrar add, Evaluator& ev) {

    // Issue #97 Action 3: per-workspace memory primitives
    // (query :memory-used) → bytes used by current workspace
    ev.primitives().add_hidden("qr:memory-used", [&ev](const auto&) -> EvalValue {
        if (!ev.workspace_tree_)
            return make_int(0);
        auto* wt = static_cast<WorkspaceTree*>(ev.workspace_tree_);
        auto* n = wt->active();
        if (!n)
            return make_int(0);
        return make_int(static_cast<std::int64_t>(n->memory_used));
    });

    // (query :memory-limit) → current limit (or -1 if unlimited)
    ev.primitives().add_hidden("qr:memory-limit", [&ev](const auto&) -> EvalValue {
        if (!ev.workspace_tree_)
            return make_int(-1);
        auto* wt = static_cast<WorkspaceTree*>(ev.workspace_tree_);
        auto* n = wt->active();
        if (!n)
            return make_int(-1);
        if (n->memory_budget == 0)
            return make_int(-1);
        return make_int(static_cast<std::int64_t>(n->memory_budget));
    });

    // (mutate :set-memory-limit bytes) → #t/#f. 0 = unlimited.
    ev.primitives().add_hidden("mw:set-memory-limit",
                               [&ev](std::span<const EvalValue> a) -> EvalValue {
                                   if (a.empty() || !is_int(a[0]) || !ev.workspace_tree_)
                                       return make_bool(false);
                                   auto* wt = static_cast<WorkspaceTree*>(ev.workspace_tree_);
                                   auto* n = wt->active();
                                   if (!n)
                                       return make_bool(false);
                                   auto bytes = as_int(a[0]);
                                   if (bytes < 0)
                                       return make_bool(false);
                                   n->memory_budget = static_cast<std::size_t>(bytes);
                                   return make_bool(true);
                               });

    // Issue #2990: ConcurrentMutationPolicy EDSL surface.
    // (mutate :set-concurrent-mutation-policy 0|1|"single-writer"|"scoped-parallel")
    // Production default is SingleWriter (0). Returns #t on success.
    ev.primitives().add_hidden(
        "mw:set-concurrent-mutation-policy", [&ev](std::span<const EvalValue> a) -> EvalValue {
            if (a.empty())
                return make_bool(false);
            auto apply = [&](Evaluator::ConcurrentMutationPolicy p) {
                ev.set_concurrent_mutation_policy(p);
                return make_bool(true);
            };
            if (is_int(a[0])) {
                const auto v = as_int(a[0]);
                if (v == 0)
                    return apply(Evaluator::ConcurrentMutationPolicy::SingleWriter);
                if (v == 1)
                    return apply(Evaluator::ConcurrentMutationPolicy::ScopedParallel);
                return make_bool(false);
            }
            if (is_string(a[0])) {
                auto idx = as_string_idx(a[0]);
                if (idx >= ev.string_heap_.size())
                    return make_bool(false);
                const auto& s = ev.string_at(idx);
                if (s == "single-writer" || s == "SingleWriter")
                    return apply(Evaluator::ConcurrentMutationPolicy::SingleWriter);
                if (s == "scoped-parallel" || s == "ScopedParallel")
                    return apply(Evaluator::ConcurrentMutationPolicy::ScopedParallel);
                return make_bool(false);
            }
            return make_bool(false);
        });
    ev.primitives().add_hidden("qr:concurrent-mutation-policy", [&ev](const auto&) -> EvalValue {
        return make_int(
            static_cast<std::int64_t>(static_cast<std::uint8_t>(ev.concurrent_mutation_policy())));
    });
}

// Issue #5033: workspace delete (+ COW refusal telemetry).
void RegSplitParts::register_workspace_delete_primitives(
    PrimRegistrar add, Evaluator& ev, std::function<void()> destroy_defuse_index) {

    // (workspace:cow-refused-count) → COW refusals for this workspace
    ObservabilityPrims::register_stats_impl(
        "workspace:cow-refused-count", [&ev](const auto&) -> EvalValue {
            if (!ev.workspace_tree_)
                return make_int(0);
            auto* wt = static_cast<WorkspaceTree*>(ev.workspace_tree_);
            auto* n = wt->active();
            if (!n)
                return make_int(0);
            return make_int(static_cast<std::int64_t>(n->cow_refused_count));
        });
    // (mutate :workspace-delete id) → #t
    // Issue #2789: delete_child recursively tombstones the whole subtree
    // (descendants before parent). Rebind evaluator if active is under idx.
    ev.primitives().add_hidden(
        "mw:workspace-delete",
        [&ev, destroy_defuse_index](std::span<const EvalValue> a) -> EvalValue {
            // Issue #4778: another fiber body drives the worldline.
            if (const auto foreign_driver = worldline_foreign_driver(
                    &ev, ev.workspace_tree_, static_cast<std::uint64_t>(fiber_body_id()));
                foreign_driver != 0)
                return RegSplitParts::workspace_worldline_driver_error(ev, "mw:workspace-delete",
                                                                       foreign_driver);
            if (a.empty() || !is_int(a[0]) || !ev.workspace_tree_)
                return make_bool(false);
            // Issue #1294 Phase 1: capability gate for workspace control.
            if (ev.sandbox_mode() && !ev.has_capability(aura::compiler::security::kCapWorkspace) &&
                !ev.has_capability(aura::compiler::security::kCapWildcard)) {
                ev.bump_capability_denial();
                return ev.make_refusal_error("capability denied: workspace required");
            }
            auto* wt = static_cast<WorkspaceTree*>(ev.workspace_tree_);
            auto idx = static_cast<std::uint32_t>(as_int(a[0]));
            // Issue #1292 (P0) / #2789: if we delete the active workspace OR any
            // ancestor of the active workspace, free of owned flat/pool would
            // leave ev.workspace_flat_ dangling. Capture before recursive delete.
            const bool need_rebind = wt->is_under(wt->active_idx(), idx);
            for (std::uint32_t i = 1; i < wt->size(); ++i) {
                if (!wt->is_under(i, idx))
                    continue;
                auto& n = wt->nodes_[i];
                if (n.has_own_flat && n.flat && n.flat != n.parent_flat_) {
                    ev.drop_name_res_bucket(n.flat); // #5662: memo dies with the flat
                    RegSplitParts::workspace_detach_frames_from_pool(ev, n.pool);
                    // Issue #4378: expire closures holding this flat BEFORE
                    // delete_child frees it (heap-use-after-free in the
                    // expire_stale_live_closures_ walk otherwise).
                    (void)ev.expire_closures_with_flat(n.flat);
                }
            }
            if (!wt->delete_child(idx))
                return make_bool(false);
            // Issue #5662 P1-1: trim only trailing tombstones after every
            // descendant has been tombstoned; live workspace ids stay put.
            (void)ev.trim_workspace_tree_dead_tail();
            if (need_rebind) {
                wt->set_active(0);
                auto* ws = wt->active();
                if (ws) {
                    ev.workspace_flat_ = ws->flat;
                    ev.workspace_pool_ = ws->pool;
                    ev.workspace_read_only_ = ws->read_only;
                    if (ws->flat)
                        ws->flat->set_workspace_cow_epoch(ws->cow_epoch);
                } else {
                    ev.workspace_flat_ = nullptr;
                    ev.workspace_pool_ = nullptr;
                    ev.workspace_read_only_ = false;
                }
                // ASAN fix #107: drop def-use index bound to freed flat.
                destroy_defuse_index();
            }
            return make_bool(true);
        });
}

// Issue #5033: workspace lock/unlock + write permission.
void RegSplitParts::register_workspace_lock_primitives(PrimRegistrar add, Evaluator& ev,
                                                       std::shared_ptr<ImplTable> w_impls) {

    // (workspace :lock id [read-only?])
    //   → #t on success. Sets/clears read-only flag.
    (*w_impls)["workspace:lock"] = PrimFn{[&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty() || !is_int(a[0]) || !ev.workspace_tree_)
            return make_bool(false);
        auto* wt = static_cast<WorkspaceTree*>(ev.workspace_tree_);
        auto idx = static_cast<std::uint32_t>(as_int(a[0]));
        if (idx >= wt->size())
            return make_bool(false);
        bool ro = true;
        if (a.size() >= 2 && is_bool(a[1]))
            ro = as_bool(a[1]);
        else if (a.size() >= 2 && is_int(a[1]))
            ro = (as_int(a[1]) != 0);
        wt->set_read_only(idx, ro);
        // Issue #2786: only update the active quick flag when the
        // locked workspace is active. Mirrors workspace:unlock
        // (idx == active_idx). Locking a non-active workspace must
        // not flip mutate:* P6 permission checks for the active one.
        if (idx == wt->active_idx())
            ev.workspace_read_only_ = ro;
        return make_bool(true);
    }};

    // (workspace :unlock id) — the natural companion to
    // workspace:lock; sets read_only=false on the
    // workspace. The lock primitive already accepts
    // (workspace :lock id #f) to set read_only=false, but
    // having an explicit unlock primitive makes the
    // agent-orchestration code more readable.
    (*w_impls)["workspace:unlock"] = PrimFn{[&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty() || !is_int(a[0]) || !ev.workspace_tree_)
            return make_bool(false);
        auto* wt = static_cast<WorkspaceTree*>(ev.workspace_tree_);
        auto idx = static_cast<std::uint32_t>(as_int(a[0]));
        if (idx >= wt->size())
            return make_bool(false);
        wt->set_read_only(idx, false);
        if (idx == wt->active_idx())
            ev.workspace_read_only_ = false;
        return make_bool(true);
    }};

    // (query :can-write? [id])
    //   → #t if workspace allows mutations
    ev.primitives().add_hidden("qr:can-write?", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (!ev.workspace_tree_)
            return make_bool(true);
        auto* __tw2 = static_cast<WorkspaceTree*>(ev.workspace_tree_);
        std::uint32_t idx = __tw2->active_idx();
        if (a.size() >= 1 && is_int(a[0]))
            idx = static_cast<std::uint32_t>(as_int(a[0]));
        return make_bool(__tw2->can_write(idx));
    });
}

// Issue #5033: workspace:sync-from.
void RegSplitParts::register_workspace_sync_primitives(PrimRegistrar add, Evaluator& ev) {

    // ═══════════════════════════════════════════════════════════════
    //
    // ═══════════════════════════════════════════════════════════════
    // P13 P2: Workspace sync-from, discard, merge
    // ═══════════════════════════════════════════════════════════════


    // (mutate :sync-from source-id symbol-name)
    //   → #t on success, #f if symbol not found or source workspace invalid
    //   Pulls a symbol's definition from another workspace into the current one.
    //   Uses mutate:rebind with the *actual* source body (Issue #2784 —
    //   never hardcode identity lambda).
    // Issue #2784 lineage stamp for query/linter surfaces.
    constexpr int kWorkspaceSyncFromBodyIssue = 2784;
    (void)kWorkspaceSyncFromBodyIssue;
    ev.primitives().add_hidden("mw:sync-from", [&ev](const auto& a) -> EvalValue {
        if (a.size() < 2 || !is_int(a[0]) || !is_string(a[1]) || !ev.workspace_tree_)
            return make_bool(false);
        auto src_id = static_cast<std::uint32_t>(as_int(a[0]));
        auto sym_idx = as_string_idx(a[1]);
        if (sym_idx >= ev.string_heap_.size())
            return make_bool(false);
        auto sym_name = ev.string_at(sym_idx);

        // Get source from the source workspace
        auto source = RegSplitParts::workspace_ws_source(ev, src_id);
        if (source.empty())
            return make_bool(false);

        // Parse source into a temp flat, find the define for sym_name.
        // tmp_pool stays separate from the long-lived workspace pool so
        // one-off intern of conflict-detection names does not pollute it.
        aura::ast::StringPool tmp_pool;
        aura::ast::FlatAST tmp_flat;
        auto pr = aura::parser::parse_to_flat(source, tmp_flat, tmp_pool);
        if (!pr.success || pr.root == aura::ast::NULL_NODE)
            return make_bool(false);
        tmp_flat.root = pr.root;

        auto sym = tmp_pool.intern(sym_name);
        aura::ast::NodeId def_node = aura::ast::NULL_NODE;
        for (aura::ast::NodeId id = 0; id < tmp_flat.size(); ++id) {
            auto v = tmp_flat.get(id);
            if (v.tag == aura::ast::NodeTag::Define && v.sym_id == sym) {
                def_node = id;
                break;
            }
        }
        if (def_node == aura::ast::NULL_NODE)
            return make_bool(false);

        // Issue #2784: unparse the *actual* define form (or its value body)
        // from the source workspace. Never substitute a hardcoded identity
        // lambda — that silently corrupted AI cross-workspace sync.
        auto def_v = tmp_flat.get(def_node);
        std::string code;
        if (!def_v.children.empty()) {
            // Prefer the value child (lambda / expr); rebind also accepts a
            // full (define ...) form via unparse of def_node as fallback.
            code = unparse_node(tmp_flat, tmp_pool, def_v.child(0), 0);
        }
        if (code.empty())
            code = unparse_node(tmp_flat, tmp_pool, def_node, 0);
        if (code.empty())
            return make_bool(false);

        auto* tree = static_cast<WorkspaceTree*>(ev.workspace_tree_);
        auto current_idx = tree->active_idx();

        // Ensure current workspace has its own flat (COW materialize).
        if (current_idx > 0) {
            tree->ensure_local_flat(current_idx);
            auto* ws = tree->active();
            if (ws) {
                ev.workspace_flat_ = ws->flat;
                ev.workspace_pool_ = ws->pool;
            }
        }
        if (!ev.workspace_flat_ || !ev.workspace_pool_)
            return make_bool(false);

        auto rebind_fn = ev.primitives_.lookup("mutate:rebind");
        if (!rebind_fn)
            return make_bool(false);
        // Refuse to clobber a few core primitives by name (legacy guard).
        if (sym_name == "display" || sym_name == "cons" || sym_name == "car")
            return make_bool(false);

        auto ci = ev.string_heap_.mint(code);
        auto ni = ev.string_heap_.mint(sym_name);
        auto summary = std::string("workspace:sync-from #") + std::to_string(src_id) + " " +
                       sym_name + " (#2784)";
        auto si = ev.string_heap_.mint(summary);
        // (mutate :rebind name code-string summary)
        auto result = (*rebind_fn)({make_string(ni), make_string(ci), make_string(si)});
        if (is_bool(result) && as_bool(result)) {
            // mutate:rebind already bumped defuse via Guard dtor (#1904).
            return make_bool(true);
        }
        // Fail closed: do not claim success when rebind rejected / errored.
        return make_bool(false);
    });
}

// Issue #5033: workspace:discard.
void RegSplitParts::register_workspace_discard_primitives(
    PrimRegistrar add, Evaluator& ev, std::function<void()> destroy_defuse_index) {

    // (mutate :discard id)
    //   → #t on success
    //   Discards a child workspace's local changes, resetting to parent state.
    ev.primitives().add_hidden(
        "mw:discard", [&ev, destroy_defuse_index](std::span<const EvalValue> a) -> EvalValue {
            // Issue #4778: another fiber body drives the worldline.
            if (const auto foreign_driver = worldline_foreign_driver(
                    &ev, ev.workspace_tree_, static_cast<std::uint64_t>(fiber_body_id()));
                foreign_driver != 0)
                return RegSplitParts::workspace_worldline_driver_error(ev, "mw:discard",
                                                                       foreign_driver);
            if (a.empty() || !is_int(a[0]) || !ev.workspace_tree_)
                return make_bool(false);
            auto* tree = static_cast<WorkspaceTree*>(ev.workspace_tree_);
            auto idx = static_cast<std::uint32_t>(as_int(a[0]));
            if (idx == 0 || idx >= tree->size())
                return make_bool(false);
            auto& ws = tree->nodes_[idx];
            if (!ws.has_own_flat)
                return make_bool(true); // already in parent state

            // Issue #3957: own-flat without parent is not vacuous success —
            // there is no parent to restore. Fail closed (#f); #3863 Guard
            // still wraps the parent rebind path.
            if (!ws.parent_flat_)
                return make_bool(false);

            if (ws.parent_flat_) {
                // Issue #3863: discard deletes/rebinds the active flat —
                // wrap the scope in MutationBoundaryGuard (fulfills the
                // #1904 TODO) so concurrent shared query:* fibers cannot
                // observe torn workspace_flat_ pointers (MT torn flat,
                // EDSL I1 residual). Guard acquisition failure → the
                // discard is refused (consistent false per Verify 1).
                std::unique_ptr<Evaluator::MutationBoundaryGuard> held_guard;
                if (!ev.mutation_boundary_held() && ev.mutation_boundary_depth() == 0) {
                    auto gr =
                        Evaluator::MutationBoundaryGuard::try_acquire(ev, /*pending=*/1, nullptr);
                    if (!gr)
                        return make_bool(false); // guard-reject (Verify 1)
                    held_guard = std::move(*gr);
                }
                if (ws.pool && ws.pool != ws.parent_pool_) {
                    RegSplitParts::workspace_detach_frames_from_pool(ev, ws.pool);
                }
                // Issue #4378: expire closures holding the doomed flat before
                // the delete (heap-use-after-free in the expire walk).
                (void)ev.expire_closures_with_flat(ws.flat);
                ev.drop_name_res_bucket(ws.flat); // #5662: memo dies with the flat
                std::unique_ptr<aura::ast::FlatAST>{ws.flat}.reset();
                std::unique_ptr<aura::ast::StringPool>{ws.pool}.reset();
                ws.flat = ws.parent_flat_;
                ws.pool = ws.parent_pool_;
                ws.has_own_flat = false;
                ws.generation = 0;
                ws.cow_epoch = 0;
                ws.remap = aura::ast::mutation::NodeIdRemapTable{};
                // Issue #5662: the child's fork base is a full copy of the
                // parent define texts. A discarded child has no local
                // changes left to merge, so keeping the map only grows the
                // workspace tree by one define-text map per discarded trial.
                ws.merge_base.reset();
                // If we just discarded the active workspace, sync pointers
                if (idx == tree->active_idx()) {
                    ev.workspace_flat_ = ws.flat;
                    ev.workspace_pool_ = ws.pool;
                    // (ASAN fix #107 leak) delete the old index.
                    destroy_defuse_index();
                }
            }
            return make_bool(true);
        });
}

// (workspace :merge child-id)
//   Child definitions override parent for conflicting symbols.
//   Issue #4589: the root keeps one define per name. A child text
//   that differs replaces the parent; an unchanged name is omitted.
//   set-code failure reports "rejected", never "merged".
void RegSplitParts::register_workspace_merge_primitives(
    PrimRegistrar add, Evaluator& ev, std::shared_ptr<ImplTable> w_impls,
    std::function<void()> destroy_defuse_index) {
    (*w_impls)["workspace:merge"] = PrimFn{[&ev, destroy_defuse_index](const auto& a) -> EvalValue {
        // Issue #4778: another fiber body drives the worldline.
        if (const auto foreign_driver = worldline_foreign_driver(
                &ev, ev.workspace_tree_, static_cast<std::uint64_t>(fiber_body_id()));
            foreign_driver != 0)
            return RegSplitParts::workspace_worldline_driver_error(ev, "workspace :merge",
                                                                   foreign_driver);
        if (a.empty() || !is_int(a[0]) || !ev.workspace_tree_)
            return make_bool(false);
        auto* tree = static_cast<WorkspaceTree*>(ev.workspace_tree_);
        auto child_idx = static_cast<std::uint32_t>(as_int(a[0]));
        // Issue #4776: merging an unknown or deleted workspace is an error,
        // not a silent #f that reads like "nothing to merge".
        if (as_int(a[0]) < 0 || child_idx >= tree->size() ||
            (child_idx != 0 && tree->is_tombstone(child_idx)))
            return make_primitive_error(
                ev.string_heap_, ev.error_values_,
                std::format("workspace :merge: no such workspace {} (unknown or deleted) (#4776)",
                            as_int(a[0])),
                ev.primitive_error_counter_ptr());
        if (child_idx == 0)
            return make_bool(false);
        const auto merge_base_a = tree->nodes_[child_idx].merge_base;

        // Get child's source
        auto child_source = RegSplitParts::workspace_ws_source(ev, child_idx);
        if (child_source.empty())
            return make_bool(false);

        // Parent is root (0)
        auto& parent = tree->nodes_[0];
        if (parent.read_only || !parent.flat || !parent.pool)
            return make_bool(false);

        // ── Get parent's current source ──
        // Point to parent's workspace flat for source extraction
        ev.workspace_flat_ = parent.flat;
        ev.workspace_pool_ = parent.pool;
        tree->set_active(0);

        // Issue #4589: top-level defines only. A define inside a lambda
        // is not a workspace symbol. Nested begin is the multi-form root.

        aura::ast::StringPool child_pool;
        aura::ast::FlatAST child_flat;
        auto child_pr = aura::parser::parse_to_flat(child_source, child_flat, child_pool);
        if (!child_pr.success || child_pr.root == aura::ast::NULL_NODE)
            return make_bool(false);
        child_flat.root = child_pr.root;

        // ── Get parent's current source ──
        auto src_fn = ev.primitives_.lookup("current-source");
        std::string parent_source;
        if (src_fn) {
            // Issue #135: pass :workspace so we read the parent
            // workspace's saved flat, not the per-eval current flat.
            std::uint64_t ws_kw = ev.intern_keyword_slot(":workspace");
            auto src = (*src_fn)({types::make_keyword(ws_kw)});
            if (is_string(src)) {
                auto sidx = as_string_idx(src);
                if (sidx < ev.string_heap_.size())
                    parent_source = ev.string_at(sidx);
            }
        }

        // Last child define of a name is the one to promote.
        std::unordered_map<std::string, std::string> child_text;
        std::vector<std::string> child_order;
        for (const auto& form :
             RegSplitParts::workspace_collect_top(child_flat, child_pool, child_flat.root)) {
            if (!form.is_define)
                continue;
            auto text = unparse_node(child_flat, child_pool, form.id, 0);
            if (child_text.find(form.name) == child_text.end())
                child_order.push_back(form.name);
            child_text[form.name] = std::move(text);
        }

        std::vector<WorkspaceMergeReport> reports;
        std::string merged;

        bool parent_parsed = parent_source.empty();
        aura::ast::StringPool parent_pool;
        aura::ast::FlatAST parent_flat;
        if (!parent_source.empty()) {
            auto parent_pr = aura::parser::parse_to_flat(parent_source, parent_flat, parent_pool);
            parent_parsed = parent_pr.success && parent_pr.root != aura::ast::NULL_NODE;
            if (parent_parsed)
                parent_flat.root = parent_pr.root;
        }
        RegSplitParts::workspace_merge_splice(parent_parsed, parent_source, parent_flat,
                                              parent_pool, child_order, child_text, merge_base_a,
                                              reports, merged);

        // set-code installs the spliced source on the active root.
        // A non-bool or #f result did not apply the child text.
        bool want_apply = false;
        bool any_conflict = false;
        for (const auto& rep : reports) {
            if (rep.want_merged)
                want_apply = true;
            if (rep.conflict)
                any_conflict = true;
        }
        // Issue #4776: a merge with a conflict writes nothing (atomic).
        if (any_conflict)
            want_apply = false;
        bool applied = false;
        // Issue #4729: set-code installs a FRESH FlatAST on the arena —
        // empty mutation log, next_mutation_id_ back at 1. The merge
        // therefore used to wipe the root's audit history (and the
        // child's mutations were never recorded anywhere in the root).
        // Capture the audit identity of both flats before the swap so
        // the merged flat can carry it.
        // Issue #4779: do NOT copy the log here. The pre-merge flat stays
        // alive on the arena (set-code keeps old flats for macro bodies),
        // so a copy left a full log behind on every merge - O(merges x log)
        // memory (3.7 GB over 3000 merge cycles). The log is MOVED from the
        // pre-merge flat onto the merged one below.
        std::uint64_t carried_next = 1;
        std::uint64_t child_mutations = 0;
        std::size_t carried_count = 0;
        aura::ast::FlatAST* const pre_merge_flat = ev.workspace_flat_;
        if (ev.workspace_flat_)
            carried_next = ev.workspace_flat_->next_mutation_id();
        if (child_idx < tree->size() && tree->nodes_[child_idx].flat)
            child_mutations = tree->nodes_[child_idx].flat->all_mutations().size();
        const std::string child_name = tree->nodes_[child_idx].name;
        if (want_apply && !merged.empty()) {
            auto mi = ev.string_heap_.mint(merged);
            if (auto set_fn2 = ev.primitives_.lookup("set-code")) {
                auto r = (*set_fn2)({make_string(mi)});
                applied = is_bool(r) && as_bool(r);
            }
        }
        if (applied && ev.workspace_flat_) {
            // Issue #4729: keep the root log and make ids monotonic
            // across the flat swap, then append the merge itself so
            // (query :mutation-log N) and
            // (query :last-mutation-provenance) see the merge.
            if (pre_merge_flat && pre_merge_flat != ev.workspace_flat_) {
                const std::size_t carried_checked_prefix =
                    pre_merge_flat->invariant_checked_prefix();
                std::pmr::vector<aura::ast::MutationRecord>& old_log =
                    pre_merge_flat->all_mutations();
                std::pmr::vector<aura::ast::MutationRecord>& new_log =
                    ev.workspace_flat_->all_mutations();
                carried_count = old_log.size();
                if (new_log.empty() && old_log.get_allocator() == new_log.get_allocator()) {
                    new_log.swap(old_log);
                } else {
                    new_log.insert(new_log.begin(), old_log.begin(), old_log.end());
                    old_log.clear();
                    old_log.shrink_to_fit();
                }
                pre_merge_flat->reset_invariant_checked_prefix();
                ev.workspace_flat_->advance_invariant_checked_prefix(carried_checked_prefix);
            }
            ev.workspace_flat_->adopt_mutation_log({}, carried_next);
            std::string symbols;
            for (const auto& rep : reports) {
                if (!rep.want_merged)
                    continue;
                if (!symbols.empty())
                    symbols.push_back(' ');
                symbols += rep.name;
            }
            if (symbols.empty())
                symbols = "-";
            ev.workspace_flat_->add_mutation(
                aura::ast::NULL_NODE, "workspace:merge", "", "",
                "merge child=" + child_name + " symbols=(" + symbols + ") child-mutations=" +
                    std::to_string(child_mutations) + " carried=" + std::to_string(carried_count));
        }

        std::string result = "(";
        bool first = true;
        for (const auto& rep : reports) {
            if (!first)
                result += ' ';
            const char* status =
                rep.conflict ? "conflict" : ((rep.want_merged && applied) ? "merged" : "rejected");
            result += "(\"";
            result += rep.name;
            result += "\" . \"";
            result += status;
            result += "\")";
            first = false;
        }
        result += ')';
        auto ri = ev.string_heap_.mint(result);

        // Keep the new merged flat active (set-code already set ev.workspace_flat_
        // to the new arena-allocated flat, and update_shared_tree_root updated
        // root's WorkspaceNode to point to it).
        tree->set_active(0);
        // Issue #1904: removed redundant bump — workspace:merge
        // doesn't currently use MutationBoundaryGuard, so this scope
        // needs its own Guard. Marked TODO: add Guard wrap.
        // (ASAN fix #107 leak) delete the old index.
        destroy_defuse_index();
        return make_string(ri);
    }};
}

// Issue #5033: conflict detection + 3-way merge.
void RegSplitParts::register_workspace_conflict_primitives(PrimRegistrar add, Evaluator& ev) {

    // Issue #98 Action 1: Workspace conflict detection & 3-way merge
    // Phase 2.5.0: tmp_pool stays separate from canonical_pool.
    // Helper parses a source string and extracts define names as
    // std::string. The intern'd names are discarded after extraction
    // — they serve only as the parser's local symbol table, not as
    // bindings. Routing through canonical_pool would permanently
    // grow the workspace pool with names that have no semantic
    // value to the long-lived workspace.
    // Helper: extract define names from a source string
    auto extract_defines = [&ev](const std::string& src) -> std::unordered_set<std::string> {
        std::unordered_set<std::string> names;
        if (src.empty())
            return names;
        aura::ast::StringPool tmp_pool;
        aura::ast::FlatAST tmp_flat;
        auto pr = aura::parser::parse_to_flat(src, tmp_flat, tmp_pool);
        if (!pr.success || pr.root == aura::ast::NULL_NODE)
            return names;
        tmp_flat.root = pr.root;
        for (aura::ast::NodeId id = 0; id < tmp_flat.size(); ++id) {
            auto v = tmp_flat.get(id);
            if (v.tag == aura::ast::NodeTag::Define && v.sym_id != aura::ast::INVALID_SYM) {
                auto nm = tmp_pool.resolve(v.sym_id);
                if (!nm.empty())
                    names.insert(std::string(nm));
            }
        }
        return names;
    };

    // (query :conflicts-with child-id) -> list of symbol names
    //   that exist in BOTH parent (root, id=0) and child.
    //   Returns an unordered list of strings, or () if no conflicts.
    //   Dry run - does NOT modify either workspace.
    ev.primitives().add_hidden(
        "qr:conflicts-with", [&ev, extract_defines](const auto& a) -> EvalValue {
            if (a.empty() || !is_int(a[0]) || !ev.workspace_tree_)
                return make_void();
            auto* tree = static_cast<WorkspaceTree*>(ev.workspace_tree_);
            auto child_idx = static_cast<std::uint32_t>(as_int(a[0]));
            if (child_idx == 0 || child_idx >= tree->size())
                return make_void();
            auto child_source = RegSplitParts::workspace_ws_source(ev, child_idx);
            if (child_source.empty())
                return make_void();
            auto& parent = tree->nodes_[0];
            if (parent.read_only)
                return make_void();
            ev.workspace_flat_ = parent.flat;
            ev.workspace_pool_ = parent.pool;
            tree->set_active(0);
            auto src_fn = ev.primitives_.lookup("current-source");
            std::string parent_source;
            if (src_fn) {
                // Issue #135: pass :workspace so we read the parent
                // workspace's saved flat, not the per-eval current flat.
                std::uint64_t ws_kw = ev.intern_keyword_slot(":workspace");
                auto src = (*src_fn)({types::make_keyword(ws_kw)});
                if (is_string(src)) {
                    auto sidx = as_string_idx(src);
                    if (sidx < ev.string_heap_.size())
                        parent_source = ev.string_at(sidx);
                }
            }
            auto parent_names = extract_defines(parent_source);
            auto child_names = extract_defines(child_source);
            std::vector<std::string> conflicts;
            for (auto& n : child_names) {
                if (parent_names.count(n))
                    conflicts.push_back(n);
            }
            std::sort(conflicts.begin(), conflicts.end());
            EvalValue result = make_void();
            for (auto it = conflicts.rbegin(); it != conflicts.rend(); ++it) {
                auto sidx = ev.string_heap_.mint(*it);
                auto pidx = ev.pairs_.size();
                ev.pairs_.push_back({make_string(sidx), result});
                result = make_pair(pidx);
            }
            return result;
        });

    // (mutate :merge-3way base-id ours-id theirs-id [strategy: ...]) -> #t
    //   Source-level 3-way merge. The merged source combines all 3.
    //   Conflict resolution: "ours" wins by default; "theirs" makes theirs
    //   win. For 3-way structural merge (with base as ancestor), see
    //   docs/issue-closings/98-closing.md.
    ev.primitives().add_hidden("mw:merge-3way", [&ev](const auto& a) -> EvalValue {
        if (a.size() < 3 || !is_int(a[0]) || !is_int(a[1]) || !is_int(a[2]) || !ev.workspace_tree_)
            return make_bool(false);
        auto* tree = static_cast<WorkspaceTree*>(ev.workspace_tree_);
        auto base_id = static_cast<std::uint32_t>(as_int(a[0]));
        auto ours_id = static_cast<std::uint32_t>(as_int(a[1]));
        auto theirs_id = static_cast<std::uint32_t>(as_int(a[2]));
        if (base_id >= tree->size() || ours_id >= tree->size() || theirs_id >= tree->size())
            return make_bool(false);
        std::string strategy = "ours";
        if (a.size() >= 4 && is_string(a[3])) {
            auto sidx = as_string_idx(a[3]);
            if (sidx < ev.string_heap_.size())
                strategy = ev.string_at(sidx);
        }
        auto base_source = RegSplitParts::workspace_ws_source(ev, base_id);
        auto ours_source = RegSplitParts::workspace_ws_source(ev, ours_id);
        auto theirs_source = RegSplitParts::workspace_ws_source(ev, theirs_id);
        std::string merged;
        if (!base_source.empty())
            merged += base_source;
        auto append_ws = [&merged](const std::string& s) {
            if (s.empty())
                return;
            if (!merged.empty() && merged.back() != '\n')
                merged += '\n';
            merged += s;
        };
        if (strategy == "theirs") {
            append_ws(theirs_source);
            append_ws(ours_source);
        } else {
            append_ws(ours_source);
            append_ws(theirs_source);
        }
        if (tree->nodes_[base_id].read_only)
            return make_bool(false);
        tree->set_active(base_id);
        ev.workspace_flat_ = tree->nodes_[base_id].flat;
        ev.workspace_pool_ = tree->nodes_[base_id].pool;
        auto mi = ev.string_heap_.mint(merged);
        if (auto set_fn = ev.primitives_.lookup("set-code")) {
            auto r = (*set_fn)({make_string(mi)});
            return is_bool(r) ? r : make_bool(false);
        }
        return make_bool(false);
    });
}

// Issue #5033: the (workspace :op) dispatcher and ws:try-mutation.
void RegSplitParts::register_workspace_dispatch_primitive(PrimRegistrar add, Evaluator& ev,
                                                          std::shared_ptr<ImplTable> w_impls) {

    // Issue #295 Phase 0: (mutate :try-mutation expr-string)
    // — run expr-string in a sandboxed workspace. On success,
    // returns (result . snapshot-id). On failure (exception
    // or error-value), the workspace is automatically rolled
    // back and the primitive returns #f.
    //
    // Building block for the Aura-HV self-evolving verification
    // loop. Agents can propose a mutation, run it via
    // ws:try-mutation, and either commit (keep the snapshot)
    // or rollback. See docs/design/hardware/aura_hv.md.
    ev.primitives().add_hidden("mw:try-mutation", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty() || !is_string(a[0]))
            return make_bool(false);
        auto idx = as_string_idx(a[0]);
        if (idx >= ev.string_heap_.size())
            return make_bool(false);
        // Snapshot the current workspace
        if (!ev.primitives_.lookup("mw:snapshot"))
            return make_bool(false);
        auto snap_id_opt = (*ev.primitives_.lookup("mw:snapshot"))({});
        if (!is_int(snap_id_opt))
            return make_bool(false);
        auto snap_id = as_int(snap_id_opt);
        auto eval_fn = ev.primitives_.lookup("eval");
        if (!eval_fn)
            return make_bool(false);
        // Run the expression (parse + eval_flat via the eval primitive)
        EvalValue result = make_void();
        try {
            result = (*eval_fn)({make_string(idx)});
        } catch (...) {
            // [SILENCE-PRIM-#615] eval primitive exception — the
            // downstream `is_error(result) || is_void(result)` branch
            // already restores via ast:restore, so the void fallback
            // here triggers the documented post-eval rollback.
            result = make_void();
        }
        if (types::is_error(result) || types::is_void(result)) {
            if (auto restore_fn = ev.primitives_.lookup("mw:restore")) {
                (*restore_fn)({make_int(snap_id)});
            }
            // Issue #4361: ast:restore put the flat back. Rebind defines
            // so a call does not report a stale node or a dead closure.
            ev.rebind_workspace_defines_after_rollback();
            ev.defines_bound_flat_ = ev.workspace_flat_;
            return make_bool(false);
        }
        // Success: return (result . snap-id)
        auto pid = ev.pairs_.size();
        ev.pairs_.push_back({result, snap_id_opt});
        return make_pair(pid);
    });

    // ── Issue #1437 / #2628: (workspace :op …) unified dispatcher ──
    // Canonical surface; core aliases live in private w_impls only.
    add("workspace", [&ev, w_impls](std::span<const EvalValue> a) -> EvalValue {
        auto kw_name = [&](const EvalValue& v) -> std::string {
            if (!is_keyword(v))
                return {};
            auto kidx = as_keyword_idx(v);
            // Issue #5980: another fiber may intern a keyword concurrently
            // (workspace/create's current-source lookup). The table append is
            // already under keyword_table_mtx_; the read must be too.
            std::string k;
            {
                std::scoped_lock lock(ev.keyword_table_mtx_);
                if (kidx >= ev.keyword_table_.size())
                    return {};
                k = ev.keyword_table_[kidx];
            }
            if (!k.empty() && k[0] == ':')
                k = k.substr(1);
            return k;
        };
        auto call_named = [&](const char* prim, std::span<const EvalValue> args) -> EvalValue {
            // Issue #2628: prefer private impl table (public aliases removed).
            if (w_impls) {
                auto it = w_impls->find(prim);
                if (it != w_impls->end())
                    return it->second(args);
            }
            auto fn = ev.primitives_.lookup(prim);
            if (!fn)
                return make_void();
            return (*fn)(args);
        };

        if (a.empty() || !is_keyword(a[0]))
            return make_void(); // usage: (workspace :create|:switch|:merge|:lock|:unlock …)

        const std::string op = kw_name(a[0]);
        auto rest = a.subspan(1);

        if (op == "create")
            return call_named("workspace:create", rest);
        if (op == "switch")
            return call_named("workspace:switch", rest);
        if (op == "merge")
            return call_named("workspace:merge", rest);
        if (op == "merge-3way" || op == "merge_3way")
            return call_named("mw:merge-3way", rest);
        if (op == "lock")
            return call_named("workspace:lock", rest);
        if (op == "unlock")
            return call_named("workspace:unlock", rest);
        // Common extras (same lookup pattern)
        if (op == "list")
            return call_named("workspace:list", rest);
        if (op == "current")
            return call_named("workspace:current", rest);
        if (op == "delete")
            return call_named("mw:workspace-delete", rest);
        if (op == "discard")
            return call_named("mw:discard", rest);
        if (op == "snapshot")
            return call_named("mw:snapshot", rest);

        return make_void(); // unknown op
    });
}


} // namespace aura::compiler::primitives_detail

namespace aura::compiler {

std::size_t Evaluator::workspace_tree_node_count() const noexcept {
    return workspace_tree_ ? static_cast<WorkspaceTree*>(workspace_tree_)->size() : 0;
}

std::size_t Evaluator::trim_workspace_tree_dead_tail() {
    if (!workspace_tree_)
        return 0;
    auto* const tree = static_cast<WorkspaceTree*>(workspace_tree_);
    std::size_t trimmed = 0;
    const auto forget = [this](void** address) {
        if (arena_group_)
            arena_group_->forget_external_root_slot_all(address);
        if (arena_)
            arena_->forget_external_root_slot_for_densify(address);
        if (temp_arena_ && temp_arena_ != arena_)
            temp_arena_->forget_external_root_slot_for_densify(address);
    };
    while (tree->size() > 1 && tree->is_tombstone(static_cast<std::uint32_t>(tree->size() - 1))) {
        auto& node = tree->nodes_.back();
        forget(aura::core::moving_pointer_slot(node.flat));
        forget(aura::core::moving_pointer_slot(node.pool));
        forget(aura::core::moving_pointer_slot(node.parent_flat_));
        forget(aura::core::moving_pointer_slot(node.parent_pool_));
        tree->nodes_.pop_back();
        ++trimmed;
    }
    if (tree->nodes_.capacity() > tree->nodes_.size() * 2 + 8)
        tree->nodes_.shrink_to_fit();
    return trimmed;
}

} // namespace aura::compiler
