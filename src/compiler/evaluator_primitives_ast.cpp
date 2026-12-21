// evaluator_primitives_ast.cpp — P0 step 13: ast:* primitives
// Issue #2918: ast:snapshot / ast:diff use workspace source (:workspace), not
// bare current-source (dual-workspace Phase 1 default = current_flat_).
// aura.compiler.evaluator module partition; registered via evaluator_primitives_registry.cpp.

module;

#include <unistd.h> // ::isatty — keep pipe/CI stderr clean (#4797 warning)

#include "runtime_shared.h"
#include "security_capabilities.h" // Issue #4400: format_deny_reason on direct restore
#include "core/transparent_string_hash.hh" // C++20 heterogeneous-lookup hash for std::unordered_map<std::string, V>
#include "compiler/mark_all_owner_clear.hh" // Issue #4360: restore clears IR owners
#include "typed_mutation_audit.h"           // Issue #4598: production restore stays on mark-all
#include "compiler/evo_log_4910.hh"         // Issue #4910: ast:restore → evolution log

#include "core/runtime_config.hh"
module aura.compiler.evaluator;

import std;
import aura.core.ast;
import aura.core.ast_unparse; // Issue #2922: snapshot unparse without current-source re-entry
import aura.compiler.value;
import aura.compiler.type_checker;
import aura.parser.parser;

namespace aura::compiler::primitives_detail {

using WorkspaceTree = aura::compiler::WorkspaceTree;
using EvalValue = types::EvalValue;
using PrimRegistrar = std::function_ref<void(std::string, PrimFn)>;
using DefUseSummaryStats = std::optional<std::tuple<std::uint64_t, std::uint64_t, std::uint64_t>>;

// Issue #4598: reachable Define unparses, same walk ast:restore used to
// publish every row. Compared live-vs-snapshot so a one-define restore
// does not republish (or re-lower) the fillers. Not function_sources_:
// #2730 stores the whole workspace text in every row.
[[nodiscard]] std::unordered_map<std::string, std::string>
collect_reachable_define_sources(aura::ast::FlatAST& flat, aura::ast::StringPool& pool) {
    std::unordered_map<std::string, std::string> out;
    const auto root = flat.root;
    if (root == aura::ast::NULL_NODE || root >= flat.size() || flat.is_free_slot(root))
        return out;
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
            auto nm = std::string(pool.resolve(v.sym_id));
            if (!nm.empty()) {
                auto src = aura::ast::unparse_to_string(flat, pool, cur);
                if (!src.empty())
                    out.insert_or_assign(std::move(nm), std::move(src));
            }
        }
        for (auto child : v.children)
            pending.push_back(child);
    }
    return out;
}


// Issue #4598 phase 3: live-side stamp walk for the restore diff — same
// walk, no unparse, no capture. Compared against the snapshot's stamps so
// an unchanged define costs one integer compare instead of a full unparse.
// Issue #4792: the stamp is the define_ver_ content version (mirrored by
// the image restore, never reused), not the u16 subtree_gen_ cell.
[[nodiscard]] std::unordered_map<std::string, std::pair<aura::ast::NodeId, std::uint64_t>>
collect_define_change_stamps(aura::ast::FlatAST& flat, aura::ast::StringPool& pool) {
    std::unordered_map<std::string, std::pair<aura::ast::NodeId, std::uint64_t>> out;
    const auto root = flat.root;
    if (root == aura::ast::NULL_NODE || root >= flat.size() || flat.is_free_slot(root))
        return out;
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
            auto nm = std::string(pool.resolve(v.sym_id));
            if (!nm.empty())
                out.insert_or_assign(std::move(nm), std::make_pair(cur, flat.load_define_ver(cur)));
        }
        for (auto child : v.children)
            pending.push_back(child);
    }
    return out;
}
// Issue #4772: resolve a lazy stamp holder. `flat` is the workspace right
// after the image assign (its content IS the snapshot), so the reachable
// walk sees the snapshot's names and roots; the gens come from the image's
// subtree_gen_ capture, i.e. the cells as they were at ast:snapshot.
void resolve_lazy_define_stamps(aura::ast::FlatAST& flat, aura::ast::StringPool& pool,
                                const aura::ast::FlatAST::Image& img,
                                FlatSnapshotDefineStamps& stamps) {
    stamps.by_name.clear();
    stamps.lazy = false;
    const auto root = flat.root;
    if (root == aura::ast::NULL_NODE || root >= flat.size() || flat.is_free_slot(root))
        return;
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
        const auto v = std::as_const(flat).get(cur);
        if (v.tag == aura::ast::NodeTag::Define && v.sym_id != aura::ast::INVALID_SYM) {
            auto nm = std::string(pool.resolve(v.sym_id));
            if (!nm.empty()) {
                auto& st = stamps.by_name[nm];
                st.root = cur;
                st.gen16 = img.subtree_gen_at(cur);
                st.ver = img.define_ver_at(cur); // Issue #4792
                st.has_source = false;
            }
        }
        for (auto child : v.children)
            pending.push_back(child);
    }
}

} // namespace aura::compiler::primitives_detail

namespace aura::compiler {

// Issue #4772: lazy snapshot source. The image is the workspace content at
// capture, so unparsing a materialized copy yields exactly the string the
// pre-#4772 eager unparse stored.
const std::string& Evaluator::snapshot_source_at(std::size_t id) {
    static const std::string kEmpty;
    if (!snapshot_exists(id))
        return kEmpty;
    const std::size_t index = snapshot_local_index(id);
    if (index < snapshot_flats_.size()) {
        auto& fs = snapshot_flats_[index];
        if (fs.source_lazy && fs.flat && fs.pool) {
            try {
                auto flat = aura::ast::FlatAST::materialize(fs.flat);
                auto pool = aura::ast::StringPool::materialize(fs.pool);
                snapshot_sources_[index] =
                    aura::ast::unparse_to_string(*flat, *pool, flat->root, {});
                ++ast_snapshot_lazy_source_builds_total_;
                // Every entry sharing this image has the same content.
                for (std::size_t j = 0; j < snapshot_flats_.size() && j < snapshot_sources_.size();
                     ++j) {
                    if (j != index && snapshot_flats_[j].source_lazy &&
                        snapshot_flats_[j].flat == fs.flat) {
                        snapshot_sources_[j] = snapshot_sources_[index];
                        snapshot_flats_[j].source_lazy = false;
                    }
                }
                fs.source_lazy = false;
            } catch (...) {
                // [SILENCE-PRIM-#615] OOM while materializing: leave the
                // entry lazy (the direct restore path still works).
            }
        }
    }
    return snapshot_sources_[index];
}

// Issue #5462: a long mutate:snapshot loop used to append one source slot,
// one name and one flat record per call forever. Drop the oldest entries
// in one batch (ids stay external and never renumber); the images they
// reference are released with the records, not materialized into source.
void Evaluator::trim_ast_snapshot_entries() {
    constexpr std::size_t kBatchSlack = 32;
    if (snapshot_sources_.size() <= kMaxAstSnapshotEntries + kBatchSlack)
        return;
    const std::size_t drop = snapshot_sources_.size() - kMaxAstSnapshotEntries;
    snapshot_sources_.erase(snapshot_sources_.begin(),
                            snapshot_sources_.begin() + static_cast<std::ptrdiff_t>(drop));
    snapshot_names_.erase(snapshot_names_.begin(),
                          snapshot_names_.begin() + static_cast<std::ptrdiff_t>(drop));
    snapshot_flats_.erase(snapshot_flats_.begin(),
                          snapshot_flats_.begin() + static_cast<std::ptrdiff_t>(drop));
    snapshot_base_id_ += drop;
}

void Evaluator::trim_ast_snapshot_images() {
    // Issue #4271 / #4598 residual / #4772: count DISTINCT images, weigh
    // each by the share of chunks it owns, and drop the OLDEST distinct
    // image from every entry holding it while over either bound. A dropped
    // entry first materializes its lazy source so the set-code fallback
    // keeps working (ids stay stable).
    auto totals = [this]() {
        std::unordered_map<const aura::ast::FlatAST::Image*, char> seen;
        double w = 0.0;
        for (const auto& s : snapshot_flats_)
            if (s.has_flat && s.flat && seen.emplace(s.flat.get(), 0).second)
                w += s.flat->weight();
        return std::pair<double, std::size_t>{w, seen.size()};
    };
    auto [w, distinct] = totals();
    while (w > static_cast<double>(kMaxAstSnapshotDeepFlats) + 1e-9 ||
           distinct > kMaxAstSnapshotImages) {
        const aura::ast::FlatAST::Image* oldest = nullptr;
        for (const auto& s : snapshot_flats_) {
            if (s.has_flat && s.flat) {
                oldest = s.flat.get();
                break;
            }
        }
        if (!oldest)
            break;
        double dropped_w = 0.0;
        for (std::size_t i = 0; i < snapshot_flats_.size(); ++i) {
            auto& s = snapshot_flats_[i];
            if (s.has_flat && s.flat.get() == oldest) {
                if (s.source_lazy)
                    (void)snapshot_source_at(snapshot_id_at(i));
                dropped_w = s.flat->weight();
                s.flat.reset();
                s.pool.reset();
                s.has_flat = false;
                s.stamps.reset();
                ++ast_snapshot_deep_flat_drops_total_;
            }
        }
        w -= dropped_w;
        --distinct;
    }
}

} // namespace aura::compiler

namespace aura::compiler::primitives_detail {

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
using types::make_keyword;
using types::make_pair;
using types::make_primitive;
using types::make_string;
using types::make_vector;
using types::make_void;

// Issue #4910: ast:restore is a worldline ROLLBACK (evolution log).
template <class F> auto evo_wrap_restore_4910(F body) {
    return [body = std::move(body)](std::span<const EvalValue> a) -> EvalValue {
        // Issue #5251: the in-process ring is the default trace.
        if (!aura::evo::trace_enabled()) [[likely]]
            return body(a);
        const auto t0 = std::chrono::steady_clock::now();
        EvalValue r = body(a);
        const double ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0)
                .count();
        const std::string target =
            (!a.empty() && is_int(a[0])) ? "snapshot:" + std::to_string(as_int(a[0])) : "";
        const bool ok = !is_error(r) && !(is_bool(r) && !as_bool(r));
        aura::evo::log_append({.kind = "mw:restore",
                               .target = target,
                               .decision = "ROLLBACK",
                               .reason = ok ? "restored" : "restore failed",
                               .dur_ms = ms});
        return r;
    };
}


// Issue #5032: ast:restore phase state, carried across the peeled phases so
// the precheck / capture / publish / finalize order of the original single
// lambda is preserved without one 480-line body.
// Issue #5251: one discarded mutation, kept so the restore can write a
// ROLLBACK row per attempt rather than one compressed summary.
struct AstRestoreDiscarded {
    std::uint64_t mutation_id = 0;
    std::string op;
};

struct AstRestoreState {
    std::size_t id = 0;
    bool dep_graph_synced_pre = false;
    bool dep_graph_synced_post = false;
    // Issue #4729: a restore used to only TRUNCATE the log back to the
    // snapshot copy, so a rolled-back mutation left no trace at all.
    std::uint64_t pre_next_mutation_id = 0;
    std::uint64_t rolled_first = 0;
    std::uint64_t rolled_last = 0;
    std::uint64_t rolled_count = 0;
    std::vector<AstRestoreDiscarded> discarded;
    // Issue #5148: the !small_diff IR re-population takes Mutate
    // (invalidate_function). Publish still runs under the restore
    // guard's Workspace lock, so the populate is deferred to
    // ast_restore_finalize, which runs after that guard releases.
    bool defer_ir_precache = false;
    // Issue #5149: defines whose body differed from the snapshot. The
    // live env closure still names the post-snapshot body, and that
    // node id may be a recycled slot the image puts back, so the call
    // returns the old operand instead of raising stale-workspace.
    std::vector<std::string> rebind_names;
};

struct AstRestoreCapture {
    std::shared_ptr<FlatSnapshotDefineStamps> stamps;
    bool have_stamps = false;
    std::unordered_map<std::string, std::pair<aura::ast::NodeId, std::uint64_t>> live_stamp_defs;
    std::unordered_map<std::string, std::string> live_defs;
};

// Issue #2918 / #2922: unparse workspace_flat_ via library (no primitive
// re-entry). Dual-workspace: bare (current-source) is current_flat_;
// checkpoints/diff must unparse workspace_flat_ (set-code / mutate target).
// Call under MutationBoundaryGuard is safe — unparse_to_string is pure.
std::optional<std::string> RegSplitParts::workspace_source_string(Evaluator& ev) {
    if (!ev.workspace_flat_ || !ev.workspace_pool_)
        return std::nullopt;
    // Issue #4598: set-code / restore stamp the full workspace text.
    // A generation match is the snapshot string. Do not call
    // authoritative_workspace_source() — that prefers the unparse hook.
    // unparse_to_string stays on the miss so a stale stamp cannot hide
    // a structural edit (#2920).
    if (ev.workspace_source_text_valid_ && !ev.workspace_source_text_.empty() &&
        ev.workspace_source_text_generation_ == ev.workspace_flat_->generation()) {
        return ev.workspace_source_text_;
    }
    return aura::ast::unparse_to_string(*ev.workspace_flat_, *ev.workspace_pool_,
                                        ev.workspace_flat_->root, {});
}

// Helper: line-based LCS diff (Myers-like, simplified)
// Returns list of (tag . line) entries
EvalValue RegSplitParts::line_diff(Evaluator& ev, const std::string& old_text,
                                   const std::string& new_text) {
    // Split into lines
    auto split_lines = [](const std::string& s) -> std::vector<std::string> {
        std::vector<std::string> lines;
        std::string cur;
        for (auto c : s) {
            if (c == '\n') {
                lines.push_back(std::move(cur));
                cur.clear();
            } else {
                cur += c;
            }
        }
        if (!cur.empty())
            lines.push_back(std::move(cur));
        if (lines.empty())
            lines.push_back("");
        return lines;
    };

    auto a = split_lines(old_text);
    auto b = split_lines(new_text);
    int m = static_cast<int>(a.size()), n = static_cast<int>(b.size());

    // Build LCS table (2 rows for memory efficiency)
    // Use short int to keep table small; m,n rarely exceed 500
    std::vector<int> prev(n + 1, 0), cur(n + 1, 0);
    for (int i = 1; i <= m; ++i) {
        cur[0] = i;
        for (int j = 1; j <= n; ++j) {
            if (a[i - 1] == b[j - 1])
                cur[j] = prev[j - 1];
            else
                cur[j] = 1 + std::min({prev[j], cur[j - 1], prev[j - 1]});
        }
        std::swap(prev, cur);
    }

    // Backtrack to produce diff
    std::vector<std::tuple<char, std::string>> diff_entries; // '=', '-', '+'
    int i = m, j = n;
    auto saved_prev = prev;
    (void)saved_prev;
    // We need the full table for backtracking. Build it.
    std::vector<std::vector<int>> table(m + 1, std::vector<int>(n + 1, 0));
    for (int i2 = 1; i2 <= m; ++i2) {
        for (int j2 = 1; j2 <= n; ++j2) {
            if (a[i2 - 1] == b[j2 - 1])
                table[i2][j2] = table[i2 - 1][j2 - 1] + 1;
            else
                table[i2][j2] = std::max(table[i2 - 1][j2], table[i2][j2 - 1]);
        }
    }

    while (i > 0 || j > 0) {
        if (i > 0 && j > 0 && a[i - 1] == b[j - 1]) {
            diff_entries.push_back({'=', a[i - 1]});
            --i;
            --j;
        } else if (j > 0 && (i == 0 || table[i][j - 1] >= table[i - 1][j])) {
            diff_entries.push_back({'+', b[j - 1]});
            --j;
        } else {
            diff_entries.push_back({'-', a[i - 1]});
            --i;
        }
    }
    std::reverse(diff_entries.begin(), diff_entries.end());

    // Convert to Aura list
    EvalValue result = make_void();
    for (auto it = diff_entries.rbegin(); it != diff_entries.rend(); ++it) {
        auto [tag, line] = *it;
        std::string kw_str = ":same";
        if (tag == '-')
            kw_str = ":removed";
        else if (tag == '+')
            kw_str = ":added";

        // Lookup or create keyword
        auto kw_idx = ev.intern_keyword_slot(kw_str);

        auto line_idx = ev.string_heap_.mint(line);
        auto line_pair = ev.pairs_.size();
        ev.pairs_.push_back({make_keyword(kw_idx), make_string(line_idx)});
        auto cons_pair = ev.pairs_.size();
        ev.pairs_.push_back({make_pair(line_pair), result});
        result = make_pair(cons_pair);
    }
    return result;
}

// Issue #5032: pre-assign capture phase of ast:restore. Reads the live
// workspace and the snapshot entry; writes nothing but the phase state.
void RegSplitParts::ast_restore_capture(Evaluator& ev, AstRestoreState& state,
                                        AstRestoreCapture& cap) {
    auto& pre_next_mutation_id = state.pre_next_mutation_id;
    auto& rolled_first = state.rolled_first;
    auto& rolled_last = state.rolled_last;
    auto& rolled_count = state.rolled_count;
    auto& dep_graph_synced_pre = state.dep_graph_synced_pre;
    // Issue #4598: diff reachable defines before the flat
    // assign (live) and after it (snapshot). A small cone
    // republishes only the rows that changed and drops IR
    // owners of those names plus called_by (#4349 / #4360).
    // Production and a large replace keep mark-all + pre-cache
    // so #4577 bundle-erase and the IR warm still run.
    // Issue #4598 phase 3: stamp-based diff. The live
    // side is captured pre-assign as (name → root, gen16)
    // with NO unparse; the snapshot side comes from the
    // stamps captured at ast:snapshot. A define whose
    // subtree_gen_ cell still equals its stamp is unchanged
    // — one integer compare instead of a full unparse.
    // mark_dirty_upward's note_subtree_content_write keeps
    // the cells sound for every guard-window content change.
    const auto& snap_entry =
        ev.snapshot_flats_[ev.snapshot_local_index(state.id)]; // Issue #5462: external id
    // Issue #4729: audit identity of the discarded records
    // (ids >= the snapshot's own counter — the log is a
    // monotonic append, so everything from there on is the
    // delta this restore rolls back).
    pre_next_mutation_id = ev.workspace_flat_->next_mutation_id();
    const std::uint64_t snap_next_mutation_id = snap_entry.flat->shell->next_mutation_id();
    rolled_first = 0;
    rolled_last = 0;
    rolled_count = 0;
    // Issue #4777: the stamps compare subtree_gen_ cells of
    // the SAME flat lineage. A workspace :merge installs a
    // fresh FlatAST via set-code (gens restart, so a merged
    // define can carry the snapshot's gen16 again) and a
    // plain set-code resets the log below the snapshot's
    // counter. Either way the stamp diff reports "unchanged"
    // and f kept the merged binding; use the source diff.
    // Any flat swap since the capture (stamps->live_flat
    // differs) is the general form of the same break.
    bool stamp_lineage_broken_4777 = pre_next_mutation_id < snap_next_mutation_id;
    for (const auto& rec : ev.workspace_flat_->all_mutations()) {
        if (rec.mutation_id < snap_next_mutation_id)
            continue;
        if (rec.operator_name == "workspace:merge")
            stamp_lineage_broken_4777 = true;
        if (rolled_count == 0)
            rolled_first = rec.mutation_id;
        rolled_last = rec.mutation_id;
        ++rolled_count;
        state.discarded.push_back({rec.mutation_id, rec.operator_name});
    }
    const std::shared_ptr<FlatSnapshotDefineStamps> stamps = snap_entry.stamps;
    if (stamps && stamps->live_flat != ev.workspace_flat_)
        stamp_lineage_broken_4777 = true;
    // Issue #4782: a restore since the capture swapped
    // content under the (unmirrored) subtree_gen_ cells, so
    // equal gen16 no longer implies equal content. Use the
    // source diff (sound) for this restore.
    // Issue #4792: no longer a lineage break. The diff
    // compares define_ver_ cells, which assign_from_image
    // restores together with the content and which are
    // minted from a never-reused counter, so equal
    // (root, ver) means equal content in every epoch.
    const bool cross_epoch_4792 = snap_entry.restore_epoch != ev.ast_restore_epoch_;
    // Kill switch / A-B bench: AURA_RESTORE_EPOCH_SOURCE_DIFF=1
    // restores the pre-#4792 rule (cross-epoch -> source diff).
    static const bool epoch_source_diff_4792 = [] {
        const char* e = ::aura::config::raw(::aura::config::Key::AURA_RESTORE_EPOCH_SOURCE_DIFF);
        return e && e[0] == '1';
    }();
    if (cross_epoch_4792 && epoch_source_diff_4792)
        stamp_lineage_broken_4777 = true;
    // Issue #4772: a lazy holder takes the stamp path (an
    // empty resolved set reports every live define as
    // removed — what the source diff reported too) unless
    // the #4777 lineage check sends it to the source diff.
    const bool have_stamps =
        stamps && (stamps->lazy || !stamps->by_name.empty()) && !stamp_lineage_broken_4777;
    if (have_stamps && cross_epoch_4792)
        ++ev.ast_restore_cross_epoch_stamp_total_;
    auto& live_stamp_defs = cap.live_stamp_defs;
    auto& live_defs = cap.live_defs;
    if (ev.workspace_flat_ && ev.workspace_pool_) {
        if (have_stamps)
            live_stamp_defs =
                collect_define_change_stamps(*ev.workspace_flat_, *ev.workspace_pool_);
        else
            live_defs = collect_reachable_define_sources(*ev.workspace_flat_, *ev.workspace_pool_);
    }
    dep_graph_synced_pre = ev.restore_dep_graph_synced_fn_ && ev.restore_dep_graph_synced_fn_();
    cap.stamps = stamps;
    cap.have_stamps = have_stamps;
}

// Issue #5032: post-swap publish phase of ast:restore — source republish,
// cache/IR invalidation, dep-graph upkeep and the #4937 rebase, in the
// exact order the single-lambda body used.
void RegSplitParts::ast_restore_publish(Evaluator& ev, AstRestoreState& state,
                                        AstRestoreCapture& cap,
                                        const std::function<void()>& destroy_defuse_index) {
    const auto& snap_entry =
        ev.snapshot_flats_[ev.snapshot_local_index(state.id)]; // Issue #5462: external id
    const std::shared_ptr<FlatSnapshotDefineStamps>& stamps = cap.stamps;
    const bool have_stamps = cap.have_stamps;
    const bool dep_graph_synced_pre = state.dep_graph_synced_pre;
    auto& dep_graph_synced_post = state.dep_graph_synced_post;
    auto& live_stamp_defs = cap.live_stamp_defs;
    auto& live_defs = cap.live_defs;
    if (stamps && stamps->lazy)
        resolve_lazy_define_stamps(*ev.workspace_flat_, *ev.workspace_pool_, *snap_entry.flat,
                                   *stamps);
    // Issue #4772: no recycle_dead_nodes() here. The restored
    // flat IS the image (its size is the capture's, so restore
    // iterations cannot grow it — the #261 concern), and an
    // O(workspace) sweep that frees slots would make the live
    // flat diverge from the image it was just restored from
    // (the next snapshot could no longer share it). The next
    // mutation's own recycle (#4583) reclaims dead slots.
    ev.update_shared_tree_root();
    // Issue #263: verify generation/span consistency after restore.
    ev.last_post_restore_report_ = ev.workspace_flat_->validate_post_restore();
    ev.last_post_restore_violations_ = ev.last_post_restore_report_.violations;
    // Issue #4349: mutate:rebind publishes function_sources_
    // for the new body and does not roll that table back.
    // eval-current specialises from it, so a restore that only
    // swaps the tree reinstalls the mutated lambda.
    std::vector<std::string> changed;
    std::vector<std::string> added;
    std::vector<std::string> removed;
    std::unordered_map<std::string, std::string> snap_defs;
    // Issue #4772: the workspace now holds the snapshot's
    // content, so its defines are the snapshot's defines.
    if (!have_stamps)
        snap_defs = collect_reachable_define_sources(*ev.workspace_flat_, *ev.workspace_pool_);
    changed.reserve(4);
    if (have_stamps) {
        for (const auto& [nm, st] : stamps->by_name) {
            auto it = live_stamp_defs.find(nm);
            if (it == live_stamp_defs.end())
                added.push_back(nm);
            // Issue #4792: unchanged only when the same
            // define node carries the same minted content
            // version; an unknown (0) version is changed.
            else if (it->second.first != st.root || it->second.second != st.ver || st.ver == 0)
                changed.push_back(nm);
        }
        for (const auto& [nm, _] : live_stamp_defs) {
            if (!stamps->by_name.contains(nm))
                removed.push_back(nm);
        }
    } else {
        for (const auto& [nm, src] : snap_defs) {
            auto it = live_defs.find(nm);
            if (it == live_defs.end())
                added.push_back(nm);
            else if (it->second != src)
                changed.push_back(nm);
        }
        for (const auto& [nm, _] : live_defs) {
            if (!snap_defs.contains(nm))
                removed.push_back(nm);
        }
    }
    // Issue #5149: re-bind after the guard releases (finalize). Eval
    // under this Workspace lock would take Mutate inside invalidate.
    state.rebind_names.insert(state.rebind_names.end(), changed.begin(), changed.end());
    state.rebind_names.insert(state.rebind_names.end(), added.begin(), added.end());
    // Issue #4598 phase 3: stamp-mode source lookup — lazily
    // unparse a define ONCE from the frozen capture (node ids
    // align with the stamp roots), memoized on the shared
    // stamps so repeated restores of the same id pay once.
    auto snap_source_of = [&](const std::string& nm) -> const std::string* {
        if (!have_stamps) {
            auto it = snap_defs.find(nm);
            return it == snap_defs.end() ? nullptr : &it->second;
        }
        auto it = stamps->by_name.find(nm);
        if (it == stamps->by_name.end())
            return nullptr;
        auto& st = it->second;
        if (!st.has_source) {
            // Issue #4772: unparse from the restored workspace
            // (bit-identical to the image; node ids align).
            if (st.root != aura::ast::NULL_NODE && st.root < ev.workspace_flat_->size() &&
                !ev.workspace_flat_->is_free_slot(st.root)) {
                st.source =
                    aura::ast::unparse_to_string(*ev.workspace_flat_, *ev.workspace_pool_, st.root);
                ++ev.ast_restore_stamp_unparse_total_;
            }
            st.has_source = true;
        }
        return &st.source;
    };
    constexpr std::size_t kRestoreDiffCap = 48;
    const std::size_t diff_n = changed.size() + added.size() + removed.size();
    const bool small_diff =
        !aura::compiler::typed_audit::production_defaults_active() && diff_n <= kRestoreDiffCap;
    if (ev.update_function_source_fn_) {
        if (small_diff) {
            auto publish = [&](const std::string& nm) {
                const std::string* src = snap_source_of(nm);
                if (src && !src->empty()) {
                    ev.update_function_source_fn_(nm, *src);
                    ++ev.ast_restore_stamp_republish_total_;
                }
            };
            for (const auto& nm : changed)
                publish(nm);
            for (const auto& nm : added)
                publish(nm);
            // Empty source erases the row (removed define).
            for (const auto& nm : removed)
                ev.update_function_source_fn_(nm, "");
        } else {
            if (have_stamps) {
                for (const auto& [nm, _] : stamps->by_name) {
                    const std::string* src = snap_source_of(nm);
                    if (src && !src->empty()) {
                        ev.update_function_source_fn_(nm, *src);
                        ++ev.ast_restore_stamp_republish_total_;
                    }
                }
            } else {
                for (const auto& [nm, src] : snap_defs) {
                    if (!src.empty())
                        ev.update_function_source_fn_(nm, src);
                }
            }
        }
    }
    // Invalidate caches (same as set-code)
    // (ASAN fix #107 leak) delete the old index.
    destroy_defuse_index();
    ev.defuse_affected_syms_.clear();
    if (small_diff && diff_n > 0) {
        // Drop owners of the replaced names and every
        // transitive caller. mark_define_dirty cascades
        // the dirty bit but does not clear owners, so a
        // pre-eval-current call of the caller would still
        // return the inlined post-rebind value (#4349).
        std::unordered_set<std::string> drop;
        std::vector<std::string> q;
        q.insert(q.end(), changed.begin(), changed.end());
        q.insert(q.end(), removed.begin(), removed.end());
        q.insert(q.end(), added.begin(), added.end());
        for (std::size_t qi = 0; qi < q.size(); ++qi) {
            if (!drop.insert(q[qi]).second)
                continue;
            if (!ev.get_dependents_fn_)
                continue;
            for (const auto& c : ev.get_dependents_fn_(q[qi])) {
                if (!c.empty())
                    q.push_back(c);
            }
        }
        for (const auto& nm : drop) {
            // Issue #4349 / #4753: a restore is a workspace
            // REPLACE, not a supersede-by-new-publication.
            // The #4753 deferral (cell still advertises the
            // id) would keep the replaced workspace's
            // publication dispatchable and a stale call
            // would answer with the rolled-back body, so the
            // cone takes the strict invalidate face.
            if (ev.invalidate_ir_define_binding_fn_)
                ev.invalidate_ir_define_binding_fn_(nm);
            else if (ev.drop_ir_define_binding_fn_)
                ev.drop_ir_define_binding_fn_(nm);
        }
        if (ev.mark_define_dirty_fn_) {
            for (const auto& nm : changed)
                ev.mark_define_dirty_fn_(nm);
            for (const auto& nm : removed)
                ev.mark_define_dirty_fn_(nm);
            for (const auto& nm : added)
                ev.mark_define_dirty_fn_(nm);
        }
        if (!added.empty() || !removed.empty() || !changed.empty()) {
            // The stamp diff names every define whose content
            // differs, so with a graph in sync before the swap
            // only the drop cone needs a re-walk (the full
            // rebuild is additive: defines outside the cone
            // re-record the edges they already have). An added define
            // can turn a free Variable in an unchanged body
            // into an edge, and the source diff is not exact
            // (#4777/#4782 lineage breaks) - both rebuild.
            // Kill switch: AURA_RESTORE_DEP_GRAPH_FULL=1.
            // Read per restore (not cached) so an in-process
            // A/B (the regression test) can flip it.
            const char* dep_full_env =
                ::aura::config::raw(::aura::config::Key::AURA_RESTORE_DEP_GRAPH_FULL);
            const bool dep_graph_full_env = dep_full_env && dep_full_env[0] == '1';
            if (have_stamps && added.empty() && dep_graph_synced_pre && !dep_graph_full_env &&
                ev.restore_dep_graph_names_fn_) {
                // The drop cone above erased the edges of every
                // changed define AND of its transitive callers
                // (invalidate_function), so re-walk the whole
                // cone, not just `changed`.
                std::unordered_set<std::string> gone(removed.begin(), removed.end());
                std::vector<std::string> walk;
                walk.reserve(drop.size());
                for (const auto& nm : drop)
                    if (!gone.count(nm))
                        walk.push_back(nm);
                ev.restore_dep_graph_names_fn_(walk);
                ++ev.ast_restore_dep_graph_incremental_total_;
                dep_graph_synced_post = true;
            } else if (ev.repopulate_workspace_dep_graph_fn_) {
                ev.repopulate_workspace_dep_graph_fn_();
                ++ev.ast_restore_dep_graph_full_total_;
                dep_graph_synced_post = true;
            }
        }
    } else if (!small_diff) {
        aura::compiler::MarkAllClearsIrOwners clear_ir_owners;
        if (ev.mark_all_defines_dirty_fn_)
            ev.mark_all_defines_dirty_fn_();
        // Issue #5148: pre_cache → populate_ir_cache_v2 → cache_define →
        // invalidate_function acquires Mutate. The restore guard still
        // holds Workspace here (rank Mutate < Workspace), and the hard
        // canary aborts. mark_all above does not take Mutate. The
        // populate runs in ast_restore_finalize, after the guard drops
        // Workspace, so the two locks are never nested in this order.
        if (ev.pre_cache_workspace_defines_fn_)
            state.defer_ir_precache = true;
    } else {
        // Empty diff: the graph stays as in sync as before.
        dep_graph_synced_post = dep_graph_synced_pre;
    }
    // Issue #4937: the image is the live tree now. The
    // boundary checkpoint still holds the pre-replace
    // children_; rebase before any exit-gate abort.
    ev.rebase_open_mutation_checkpoint_after_flat_replace();
}

// Issue #5251: append one trace ROLLBACK row for a mutation a restore
// discarded. kind / target are inherited from the row that recorded it (while
// that row is still in the ring) and "link" names it, so the attempt stays
// readable after the workspace log compressed it into a summary.
static void trace_discarded_mutation(std::string_view op, std::uint64_t mutation_id,
                                     std::size_t snapshot) {
    const auto origin = aura::evo::trace_origin(mutation_id);
    std::string extras = "\"scope\":\"rollback\",\"mutation\":" + std::to_string(mutation_id);
    if (origin) {
        extras += ",\"link\":";
        aura::evo::json_escape_into(extras, origin->id);
    }
    aura::evo::log_append({.kind = origin ? std::string_view(origin->kind) : op,
                           .target = origin ? std::string_view(origin->target) : std::string_view{},
                           .decision = "ROLLBACK",
                           .reason = "restore snapshot-" + std::to_string(snapshot),
                           .evidence_json = {},
                           .old_src = {},
                           .new_src = {},
                           .parent = {},
                           .dur_ms = 0.0,
                           .mutation_id = mutation_id,
                           .mutation_count = 1,
                           .extras_json = extras,
                           .version = 2});
}

// Issue #5032: post-guard finalize phase of ast:restore (#4782 epoch, #4729
// rollback entry, dep-graph advance, #2920 text restamp).
void RegSplitParts::ast_restore_finalize(Evaluator& ev, AstRestoreState& state) {
    // Issue #5148: Workspace was released with the restore guard. Populate
    // now so invalidate_function can take Mutate without inverting.
    if (state.defer_ir_precache && ev.pre_cache_workspace_defines_fn_) {
        ev.pre_cache_workspace_defines_fn_();
        ++ev.ast_restore_dep_graph_full_total_;
        state.dep_graph_synced_post = true;
        state.defer_ir_precache = false;
    }
    const std::size_t id = state.id;
    const std::uint64_t pre_next_mutation_id = state.pre_next_mutation_id;
    const std::uint64_t rolled_first = state.rolled_first;
    const std::uint64_t rolled_last = state.rolled_last;
    const std::uint64_t rolled_count = state.rolled_count;
    const bool dep_graph_synced_post = state.dep_graph_synced_post;
    ++ev.ast_restore_epoch_; // Issue #4782
    // Issue #4598 phase 3 re-stamped the share identity of every entry
    // aliasing this copy here. Issue #4772: share hits are now exact
    // by construction (the assign leaves the workspace's dirty bits
    // relative to this image), so there is nothing to re-stamp.
    // Issue #4729: the direct assign mirrored the snapshot's log,
    // so the rolled-back suffix disappeared silently. Keep the id
    // counter monotonic across the swap and append one rollback
    // entry naming what was discarded — an external auditor must be
    // able to see the rollback in Aura's own log.
    if (ev.workspace_flat_) {
        ev.workspace_flat_->ensure_next_mutation_id(pre_next_mutation_id);
        if (rolled_count > 0) {
            ev.workspace_flat_->add_mutation(aura::ast::NULL_NODE, "mw:restore", "", "",
                                             "restore snapshot-" + std::to_string(id) +
                                                 " rolled-back=" + std::to_string(rolled_count) +
                                                 " ids=" + std::to_string(rolled_first) + ".." +
                                                 std::to_string(rolled_last));
            // Issue #5251: one ROLLBACK row per discarded mutation, linked to
            // the row that recorded it. The aggregate mw:restore row above
            // stays the workspace log's own summary; the trace keeps every
            // attempt readable instead of only the count.
            for (const auto& gone : state.discarded)
                trace_discarded_mutation(gone.op, gone.mutation_id, id);
        }
        // The rollback entry changes no define: a graph in sync just
        // before it stays in sync after it, so the next restore (or a
        // single rebind, #4682) keeps its incremental path.
        if (dep_graph_synced_post && ev.restore_dep_graph_advance_fn_)
            ev.restore_dep_graph_advance_fn_();
    }
    // Issue #2920: restamp text cache *after* Guard exit (exit may
    // invalidate on log growth). Snapshot source is workspace unparse
    // at snapshot time (#2918).
    // Issue #4772: a lazy entry has no text yet — drop the stale
    // stamp instead (current-source unparses on demand).
    if (ev.snapshot_exists(id)) {
        const auto index = ev.snapshot_local_index(id);
        if (index < ev.snapshot_flats_.size() && ev.snapshot_flats_[index].source_lazy)
            ev.invalidate_workspace_source_text();
        else
            ev.note_workspace_source_text(ev.snapshot_sources_[index]);
    }
    // Issue #5149: Workspace is released. Install the restored bodies
    // into the live cells before the caller runs them. A free function
    // cannot see Evaluator members; this stays inside the member.
    if (!state.rebind_names.empty() && ev.workspace_flat_ && ev.workspace_pool_) {
        auto& flat = *ev.workspace_flat_;
        auto& pool = *ev.workspace_pool_;
        std::unordered_map<std::string, aura::ast::NodeId> by_name;
        for (aura::ast::NodeId id = 0; id < flat.size(); ++id) {
            if (flat.is_free_slot(id))
                continue;
            auto v = flat.get(id);
            if (v.tag != aura::ast::NodeTag::Define || v.sym_id == aura::ast::INVALID_SYM)
                continue;
            by_name.emplace(std::string(pool.resolve(v.sym_id)), id);
        }
        // eval_flat of a Define re-keys top_ onto the workspace pool.
        // Put the caller's pool back (same shape as eval-current).
        struct RestoreTopPool {
            Env& top;
            const aura::ast::StringPool* saved;
            explicit RestoreTopPool(Env& t)
                : top(t)
                , saved(t.pool()) {}
            RestoreTopPool(const RestoreTopPool&) = delete;
            RestoreTopPool& operator=(const RestoreTopPool&) = delete;
            RestoreTopPool(RestoreTopPool&&) = delete;
            RestoreTopPool& operator=(RestoreTopPool&&) = delete;
            ~RestoreTopPool() {
                if (saved && saved != top.pool())
                    top.set_pool(saved);
            }
        } restore_top_pool(ev.top_env());
        for (const auto& name : state.rebind_names) {
            auto it = by_name.find(name);
            if (it == by_name.end())
                continue;
            try {
                flat.force_align_subtree_gen(it->second);
                (void)ev.eval_flat(flat, pool, it->second, ev.top_env());
            } catch (...) {
                // [SILENCE-PRIM-#615] one define failing to re-bind must not
                // fail the restore; the tree is already the snapshot.
            }
        }
    }
    // Issue #5477: the restore guard bumped the content epoch. Unchanged
    // defines keep their existing top_env closures; restamp them so a
    // no-op or repeated restore does not leave every call stale.
    if (ev.workspace_flat_)
        ev.restamp_top_workspace_closures_current_epoch();
}

// Issue #5032: set-code fallback phase of ast:restore, with the #4729
// carried mutation log.
EvalValue RegSplitParts::ast_restore_source_fallback(Evaluator& ev, std::size_t id) {
    // Source-based fallback (existing behavior). Holds its own
    // unique_lock inside set-code; we must not be holding ours
    // (we released above by scope).
    const std::string source = ev.snapshot_source_at(id); // Issue #4772: lazy
    auto source_idx = ev.string_heap_.mint(source);

    auto set_fn = ev.primitives_.lookup("set-code");
    if (!set_fn)
        return make_bool(false);
    // Issue #4729: set-code installs a FRESH FlatAST — capture the live
    // audit log + id counter first so the rollback stays visible and
    // mutation ids stay monotonic across the swap.
    std::pmr::vector<aura::ast::MutationRecord> carried_log(std::pmr::get_default_resource());
    std::uint64_t carried_next = 1;
    if (ev.workspace_flat_) {
        const auto& live_log = ev.workspace_flat_->all_mutations();
        carried_log.assign(live_log.begin(), live_log.end());
        carried_next = ev.workspace_flat_->next_mutation_id();
    }
    // Issue #5251: the snapshot counter names the suffix this fallback
    // discards, so the per-mutation ROLLBACK rows match the main path.
    std::uint64_t snap_next = 0;
    if (ev.snapshot_exists(id)) {
        const auto index = ev.snapshot_local_index(id);
        if (index < ev.snapshot_flats_.size() && ev.snapshot_flats_[index].flat)
            snap_next = ev.snapshot_flats_[index].flat->shell->next_mutation_id();
    }
    auto result = (*set_fn)({make_string(source_idx)});
    // Issue #4400: set-code already returned the effect-deny string.
    // Surface it. Parse merr pairs stay #f.
    if (is_error(result))
        return result;
    const bool ok_fallback = is_bool(result) ? as_bool(result) : false;
    if (ok_fallback)
        ++ev.ast_restore_epoch_; // Issue #4782
    if (ok_fallback && ev.workspace_flat_) {
        ev.workspace_flat_->adopt_mutation_log(carried_log, carried_next);
        if (!carried_log.empty()) {
            ev.workspace_flat_->add_mutation(
                aura::ast::NULL_NODE, "mw:restore", "", "",
                "restore snapshot-" + std::to_string(id) +
                    " rolled-back=" + std::to_string(carried_log.size()) + " source-fallback=1");
            // Issue #5251: the fresh flat lost the live log; keep one trace
            // ROLLBACK per discarded mutation of the snapshot suffix.
            for (const auto& gone : carried_log) {
                if (gone.mutation_id >= snap_next)
                    trace_discarded_mutation(gone.operator_name, gone.mutation_id, id);
            }
        }
    }
    return make_bool(ok_fallback);
}

// Issue #5032: ast:snapshot (workspace checkpoint, #2918 / #2966 / #4772).
void RegSplitParts::register_ast_snapshot_primitive(PrimRegistrar add, Evaluator& ev) {
    // (mutate :snapshot ["name"])
    //   → integer snapshot ID (or -1 on failure)
    //   Stores the persistent EDSL **workspace** source (set-code / mutate
    //   target) as a named checkpoint — dual-workspace Phase 1 (#2918).
    //   Does **not** use bare (current-source) (that is current_flat_).
    //   Names are optional; unnamed snapshots get auto-generated names.
    //
    // Issue #2966 contract (denseness / stdin probes):
    //   Snapshot requires a **non-empty workspace** established by
    //   set-code / mutate:*. Top-level (define …) / (require …) alone
    //   do **not** populate workspace_flat_ — failure returns -1 and
    //   publishes last reason via (query :snapshot-fail-reason) +
    //   query:workspace-snapshot-stats keys (never silent -1 only).
    //   Reasons: :guard-reject | :no-workspace | :empty-source
    //   Successful path uses workspace unparse (#2918).
    //
    // (#107 part 6) Also stores a direct deep-copy of the workspace's
    // FlatAST and StringPool. ast:restore prefers the direct copy
    // (lossless, no reparse) and falls back to the source string
    // only when the direct copy is missing (e.g. for snapshots
    // taken before this feature shipped).
    // Issue #2966: fail-reason codes (Agent-visible, stable).
    // 0=none, 1=guard-reject, 2=no-workspace, 3=empty-source
    constexpr std::uint8_t kSnapFailNone = 0;
    constexpr std::uint8_t kSnapFailGuard = 1;
    constexpr std::uint8_t kSnapFailNoWorkspace = 2;
    constexpr std::uint8_t kSnapFailEmptySource = 3;
    (void)kSnapFailNone;

    ev.primitives().add_hidden(
        "mw:snapshot",
        [&ev, kSnapFailGuard, kSnapFailNoWorkspace,
         kSnapFailEmptySource](std::span<const EvalValue> a) -> EvalValue {
            // Issue #2918: the checkpoint text comes from
            // RegSplitParts::workspace_source_string(ev) — the workspace
            // unparse — never from bare current-source.
            // Issue #1904: MutationBoundaryGuard RAII owns workspace_mtx_ +
            // defuse_version_ + rollback. ok = false on every error path so
            // the Guard's dtor triggers rollback consistently.
            bool ok = true;
            // Issue #4772: a snapshot reads the workspace; it does not edit
            // the tree. Enter the guard on the #4346 quiet path (same arming
            // as maybe_auto_guard_heap_mutate): the ctor skips the panic
            // checkpoint unparse of every define, enter/exit skip the
            // defuse bumps, and exit skips the restamp / densify / linear
            // walks that scale with the workspace. Measured at W=1000 the
            // guard was ~2/3 of each snapshot. The exit re-checks the
            // mutation log, so a snapshot that did log a write still takes
            // the full exit (fail-safe). enter_mutation_boundary consumes the
            // arm and stamps this guard's own checkpoint heap_slot_only.
            ev.heap_slot_quiet_for_next_boundary_ = true;
            // Issue #2124: force try_acquire (quota + metrics); no legacy ctor.
            auto guard_r = aura::compiler::Evaluator::MutationBoundaryGuard::try_acquire(
                ev, /*pending=*/1, &ok);
            // Issue #4772: never leak the arm onto a later AST boundary.
            ev.heap_slot_quiet_for_next_boundary_ = false;
            if (!guard_r) {
                // Issue #2966: observable fail — guard quota/reject.
                ev.note_ast_snapshot_fail(kSnapFailGuard);
                return make_int(-1);
            }
            auto guard = std::move(*guard_r);
            // Issue #2918 / #2966: no workspace → hard fail with reason.
            // Top-level define-only denseness probes hit this arm.
            if (!ev.workspace_flat_ || !ev.workspace_pool_) {
                ok = false;
                ev.note_ast_snapshot_fail(kSnapFailNoWorkspace);
                // Issue #4797: the -1 contract stays (#2966 callers test it),
                // but the first no-workspace failure in a process now says
                // why: top-level defines from a file / -e / --load are not the
                // live workspace, so there is nothing to checkpoint.
                // The note is for the human at a REPL. Piped runs (CI, the
                // case harness) merge stderr into the compared text, so it
                // failed the safe-refactor:* / fix:string-vs-keyword-overlap
                // rows in asan-verify — same class as the #4575 hatch note
                // (bf8b190f5). Pipes stay clean; scripts still have
                // (query :snapshot-fail-reason).
                static std::atomic<bool> s_no_ws_warned{false};
                if (::isatty(::fileno(stderr)) &&
                    !s_no_ws_warned.exchange(true, std::memory_order_relaxed)) {
                    std::println(
                        std::cerr,
                        "WARNING: ast:snapshot -> -1 (:no-workspace): no live workspace "
                        "source. Definitions loaded from a file / -e / --load are not "
                        "tracked in the live AST; install them with (set-code \"...\") "
                        "+ (eval-current) first. See (query :snapshot-fail-reason) (#4797).");
                }
                return make_int(-1);
            }

            // Issue #2918: workspace unparse only (current-source :workspace).
            // Issue #4772: the unparse is O(workspace), so it is deferred.
            // A valid #2920 text stamp is the snapshot string as-is (the
            // set-code text, comments and all). Otherwise the entry stores no
            // text yet (source_lazy): snapshot_source_at() unparses the
            // captured image on first use — byte-identical to unparsing the
            // live flat now, since the image is that flat's content.
            std::string source;
            bool source_lazy = false;
            // Issue #5412 / #4772: a rebind keeps the patched text for
            // current-source :workspace :preserve, but a fork snapshot must
            // still defer its O(workspace) source. Copying the patched text
            // here would make every fork an eager capture and break the
            // structural-sharing contract.
            if (!ev.workspace_source_text_rebind_patched() && ev.workspace_source_text_valid_ &&
                !ev.workspace_source_text_.empty() &&
                ev.workspace_source_text_generation_ == ev.workspace_flat_->generation()) {
                source = ev.workspace_source_text_;
            } else if (ev.workspace_flat_->size() == 0) {
                auto source_opt = workspace_source_string(ev);
                if (!source_opt) {
                    ok = false;
                    ev.note_ast_snapshot_fail(kSnapFailEmptySource);
                    return make_int(-1);
                }
                source = std::move(*source_opt);
            } else {
                source_lazy = true;
            }
            // Issue #2966: empty set-code / vacuous workspace is not a
            // usable denseness checkpoint — fail with :empty-source.
            if (!source_lazy && source.empty() && ev.workspace_flat_->size() == 0) {
                ok = false;
                ev.note_ast_snapshot_fail(kSnapFailEmptySource);
                return make_int(-1);
            }

            // Optional name
            std::string name;
            if (a.size() >= 1 && is_string(a[0])) {
                auto name_idx = as_string_idx(a[0]);
                if (name_idx < ev.string_heap_.size())
                    name = ev.string_at(name_idx);
            }

            // (#107 part 6) Capture the workspace's flat + pool so
            // ast:restore can assign them back losslessly (no reparse).
            // Issue #4772: the capture is a structural-sharing IMAGE, not a
            // deep copy. Every column chunk the workspace has not written
            // since its previous image (the last capture or restore) is
            // shared by pointer; only written chunks are copied, and a
            // written chunk whose bytes still equal the previous image is
            // shared too. A snapshot after a one-define edit therefore costs
            // O(changed chunks + chunk count), not O(workspace). The image
            // is immutable: the live flat keeps mutating its own contiguous
            // columns, never the chunks an image holds.
            // Issue #4598 phase 3 share hits are now exact by construction:
            // a capture that copied no chunk IS the previous image's content
            // (the #4613 set-code case is a fresh FlatAST with no base, so
            // it always copies). The source-text probe, the generation
            // re-stamp, the pre-copy recycle_dead_nodes (#261: dead slots in
            // shared chunks cost nothing) and the eager define-stamp walk
            // are gone; stamps resolve at the first restore from the image's
            // subtree_gen_ capture.
            Evaluator::FlatSnapshot fs;
            try {
                fs.flat = ev.workspace_flat_->capture_image();
                fs.pool = ev.workspace_pool_->capture_image();
                fs.has_flat = true;
                fs.flat_generation = ev.workspace_flat_->generation();
                fs.flat_size = ev.workspace_flat_->size();
                // Lazy stamps: an empty holder, resolved at first restore
                // (by_name filled from the restored tree + image cells).
                fs.stamps = std::make_shared<FlatSnapshotDefineStamps>();
                fs.stamps->lazy = true;
                fs.stamps->live_flat = ev.workspace_flat_; // Issue #4777
                if (ev.workspace_tree_) {
                    auto* wt = static_cast<WorkspaceTree*>(ev.workspace_tree_);
                    if (auto* node = wt->active())
                        fs.cow_epoch = node->cow_epoch;
                }
                const auto fresh = fs.flat->fresh_chunks + fs.pool->fresh_chunks;
                const auto total = fs.flat->total_chunks + fs.pool->total_chunks;
                ev.ast_snapshot_chunks_fresh_total_ += fresh;
                ev.ast_snapshot_chunks_shared_total_ += total - fresh;
                // A share hit: no CONTENT chunk changed since the previous
                // image. Cache-column chunks (dirty bits, type / value
                // caches), the subtree_gen_ stamp column and the append-only
                // pool tail (names interned by unrelated evals) may still be
                // copied — a handful of chunks, never O(workspace).
                if (fs.flat->content_fresh_chunks == 0)
                    ++ev.ast_snapshot_share_hits_total_;
                else
                    ++ev.ast_snapshot_share_misses_total_;
            } catch (...) {
                // [SILENCE-PRIM-#615] OOM during capture — store the
                // source anyway so the snapshot at least exists for
                // diff / fallback restore.
                fs.flat.reset();
                fs.pool.reset();
                fs.has_flat = false;
                fs.stamps.reset();
                ++ev.ast_snapshot_share_misses_total_;
                if (source_lazy) {
                    if (auto s = workspace_source_string(ev))
                        source = std::move(*s);
                    source_lazy = false;
                }
            }
            if (ev.workspace_pool_)
                fs.pool_size = ev.workspace_pool_->data_size();
            fs.restore_epoch = ev.ast_restore_epoch_; // Issue #4782
            fs.source_lazy = source_lazy;
            if (source_lazy)
                ++ev.ast_snapshot_lazy_source_total_;

            const auto id = ev.snapshot_next_id(); // Issue #5462: external id
            ev.snapshot_sources_.push_back(std::move(source));
            ev.snapshot_names_.push_back(name);
            ev.snapshot_flats_.push_back(std::move(fs));
            ev.trim_ast_snapshot_entries();
            // Issue #4271: drop oldest deep FlatAST copies when over cap.
            // Source strings remain so ast:restore can fall back to set-code;
            // snapshot ids stay stable (no renumber). Issue #4772: the cap
            // bounds deep-copy EQUIVALENTS (image weights) plus a distinct-
            // image bound — see Evaluator::trim_ast_snapshot_images.
            ev.trim_ast_snapshot_images();
            // Issue #2966: clear last fail reason on success.
            ev.note_ast_snapshot_ok();
            return make_int(static_cast<std::int64_t>(id));
        });
}

// Issue #5032: ast:snapshot-fail-reason (#2966).
void RegSplitParts::register_ast_snapshot_fail_reason_primitive(PrimRegistrar add, Evaluator& ev) {
    // (query :snapshot-fail-reason)
    //   → keyword of last ast:snapshot failure (#2966).
    //   :none | :guard-reject | :no-workspace | :empty-source
    //   Agents / denseness probes call this after -1 instead of guessing.
    ev.primitives().add_hidden("qr:snapshot-fail-reason",
                               [&ev](std::span<const EvalValue> a) -> EvalValue {
                                   (void)a;
                                   const char* kw = ":none";
                                   switch (ev.last_ast_snapshot_fail_reason()) {
                                       case 1:
                                           kw = ":guard-reject";
                                           break;
                                       case 2:
                                           kw = ":no-workspace";
                                           break;
                                       case 3:
                                           kw = ":empty-source";
                                           break;
                                       default:
                                           kw = ":none";
                                           break;
                                   }
                                   return make_keyword(ev.intern_keyword_slot(kw));
                               });
}

// Issue #5032: workspace introspection prims (#107 part 3, #2737, ast:defs /
// ast:nodes / ast:list-snapshots). Read-only workspace walks.
void RegSplitParts::register_ast_introspection_primitives(PrimRegistrar add, Evaluator& ev) {
    // ── Issue #107 part 3: AST versioning protocol primitive ──────────
    // (ast:version) — return a snapshot of the AST's current versioning
    // state under the ev.workspace_mtx_ (shared lock).
    //
    // The protocol surface returned is:
    //   (defuse-version . (dirty-define-name ...) . (all-define-name ...))
    //   e.g.   (5 . ("f" "g") . ("f" "g" "h"))
    //
    // defuse-version is a monotonic counter incremented by every
    // mutate:* primitive. Caches (DefUseIndex, IR cache v2, JIT
    // symbol table) use it to detect staleness: a cache entry
    // recorded under version N is invalid once version > N.
    //
    // dirty-define-name is the list of top-level defines whose IR
    // cache entry is currently marked dirty (i.e., needs re-lower
    // on next eval-current :jit).
    //
    // all-define-name is the list of all top-level defines in the
    // workspace. The LLM can diff against the previous call's
    // list to detect new / removed defines.
    //
    // This primitive is the LLM-facing surface for the
    // incremental-cache invalidation protocol. A concurrent
    // mutate that mutates between defuse-version read and
    // dirty-list read would be racy in a non-locked
    // implementation; the shared_lock makes the read atomic.
    ObservabilityPrims::register_stats_impl("ast:version", [&ev](const auto&) -> EvalValue {
        Evaluator::WorkspaceSharedLock rlock(ev);
        if (!ev.workspace_flat_ || !ev.workspace_pool_)
            return make_void();

        // Walk the workspace's top-level defines, collecting
        // names + dirty state. The walk is O(N) in the workspace
        // size; acceptable for occasional LLM version queries.
        std::vector<std::string> all_names;
        std::vector<std::string> dirty_names;
        auto& flat = *ev.workspace_flat_;
        for (aura::ast::NodeId id = 0; id < flat.size(); ++id) {
            auto v = flat.get(id);
            if (v.tag != aura::ast::NodeTag::Define)
                continue;
            auto name_str = std::string(ev.workspace_pool_->resolve(v.sym_id));
            if (name_str.empty())
                continue;
            all_names.push_back(name_str);
            if (ev.is_define_dirty_fn_ && ev.is_define_dirty_fn_(name_str))
                dirty_names.push_back(name_str);
        }

        // Build the result list:
        //   (defuse-version . (dirty ...) . (all ...))
        auto str_idx = [&](const std::string& s) -> EvalValue {
            auto idx = ev.string_heap_.mint(s);
            return make_string(idx);
        };
        // Build (all ...) and (dirty ...) lists as nested pairs.
        auto list_of = [&](const std::vector<std::string>& v) -> EvalValue {
            EvalValue r = make_void();
            for (auto it = v.rbegin(); it != v.rend(); ++it) {
                auto pid = ev.pairs_.size();
                ev.pairs_.push_back({str_idx(*it), r});
                r = make_pair(pid);
            }
            return r;
        };
        auto dirty_list = list_of(dirty_names);
        auto all_list = list_of(all_names);
        // Pack: (defuse-version . (dirty ...) . (all ...))
        auto v_pid = ev.pairs_.size();
        ev.pairs_.push_back({make_int(static_cast<std::int64_t>(
                                 ev.defuse_version_.load(std::memory_order_relaxed))),
                             dirty_list});
        auto v_pair = make_pair(v_pid);
        auto final_pid = ev.pairs_.size();
        ev.pairs_.push_back({v_pair, all_list});
        return make_pair(final_pid);
    });

    // (ast:defs)
    //   → ((name . node-id) ...)  top-level (define ...) entries.
    //   Each pair is (symbol-name . node-id-of-define). Used by EDSL
    //   workflows that want to enumerate workspace top-level
    //   bindings without walking node tags manually.
    //   (#108 part 2) Added because lib/std/adaptive.aura documents
    //   (ast:defs) as a core primitive, but it was never wired up.
    //   EDSL benchmark (edsl-snapshot-multi etc.) hits 'unbound
    //   variable: ast:defs' otherwise.
    ObservabilityPrims::register_stats_impl("ast:defs", [&ev](const auto&) -> EvalValue {
        Evaluator::WorkspaceSharedLock rlock(ev);
        if (!ev.workspace_flat_ || !ev.workspace_pool_)
            return make_void();
        auto& flat = *ev.workspace_flat_;
        // Build the (name . node-id) alist in reverse, then return.
        // Order is workspace order (top-level defines are at the
        // top of the flat; later defines come later).
        EvalValue result = make_void();
        // Walk in reverse so that pushes to the front of the list
        // produce the same order as the flat.
        for (std::int64_t id = static_cast<std::int64_t>(flat.size()) - 1; id >= 0; --id) {
            auto v = flat.get(static_cast<aura::ast::NodeId>(id));
            if (v.tag != aura::ast::NodeTag::Define)
                continue;
            auto name_str = std::string(ev.workspace_pool_->resolve(v.sym_id));
            if (name_str.empty())
                continue;
            auto name_idx = ev.string_heap_.mint(name_str);
            // (name . id) pair
            auto entry_pair = ev.pairs_.size();
            ev.pairs_.push_back({make_string(name_idx), make_int(static_cast<std::int64_t>(id))});
            // cons onto result
            auto cons_pair = ev.pairs_.size();
            ev.pairs_.push_back({make_pair(entry_pair), result});
            result = make_pair(cons_pair);
        }
        return result;
    });

    // (ast:nodes)
    //   → (node-id ...)  all node IDs in the workspace, in flat order.
    //   (#108 part 2) Same fix as ast:defs. Documented in
    //   adaptive.aura but never wired up.
    ObservabilityPrims::register_stats_impl("ast:nodes", [&ev](const auto&) -> EvalValue {
        Evaluator::WorkspaceSharedLock rlock(ev);
        if (!ev.workspace_flat_)
            return make_void();
        auto& flat = *ev.workspace_flat_;
        EvalValue result = make_void();
        for (std::int64_t id = static_cast<std::int64_t>(flat.size()) - 1; id >= 0; --id) {
            auto pid = ev.pairs_.size();
            ev.pairs_.push_back({make_int(id), result});
            result = make_pair(pid);
        }
        return result;
    });
    // (ast:node-count) — Issue #2737 denseness metrology
    //   → integer FlatAST size without allocating an O(N) id list.
    //   Prefer over (length (stats:get "ast:nodes")) at large N.
    ObservabilityPrims::register_stats_impl("ast:node-count", [&ev](const auto&) -> EvalValue {
        Evaluator::WorkspaceSharedLock rlock(ev);
        if (!ev.workspace_flat_)
            return make_int(0);
        return make_int(static_cast<std::int64_t>(ev.workspace_flat_->size()));
    });
    // (ast:def-count) — Issue #2737 companion: top-level define count O(N) walk
    // but no pair-list allocation (returns a single int).
    ObservabilityPrims::register_stats_impl("ast:def-count", [&ev](const auto&) -> EvalValue {
        Evaluator::WorkspaceSharedLock rlock(ev);
        if (!ev.workspace_flat_ || !ev.workspace_pool_)
            return make_int(0);
        auto& flat = *ev.workspace_flat_;
        std::int64_t n = 0;
        for (aura::ast::NodeId id = 0; id < flat.size(); ++id) {
            if (flat.is_free_slot(id))
                continue;
            if (flat.get(id).tag == aura::ast::NodeTag::Define)
                ++n;
        }
        return make_int(n);
    });
    // (ast:list-snapshots)
    //   → ((id "name") ...)  list of (snapshot-id . name) pairs
    ObservabilityPrims::register_stats_impl("ast:list-snapshots", [&ev](const auto&) -> EvalValue {
        EvalValue result = make_void();
        for (int i = static_cast<int>(ev.snapshot_count()) - 1; i >= 0; --i) {
            const auto id = ev.snapshot_id_at(static_cast<std::size_t>(i));
            auto name_idx =
                ev.string_heap_.mint(ev.snapshot_names_[i].empty() ? std::format("snapshot-{}", id)
                                                                   : ev.snapshot_names_[i]);
            // Pair: (id . name)
            auto entry_pair = ev.pairs_.size();
            ev.pairs_.push_back({make_int(static_cast<std::int64_t>(id)), make_string(name_idx)});
            // Cons with result list
            auto cons_pair = ev.pairs_.size();
            ev.pairs_.push_back({make_pair(entry_pair), result});
            result = make_pair(cons_pair);
        }
        return result;
    });
}

// Issue #5032: ast:restore registration. The directive body is the phase
// orchestrator; the phases themselves live in the ast_restore_* helpers.
void RegSplitParts::register_ast_restore_primitive(PrimRegistrar add_in, Evaluator& ev,
                                                   std::function<void()> destroy_defuse_index) {
    // The body is installed with add_hidden, not through add_in. The
    // registrar stays the caller's (#4936: do not rebind a function_ref
    // onto itself).
    (void)add_in;

    // (mutate :restore id)
    //   → true on success
    //   Replaces current workspace with a previously snapshotted state.
    //   Caches (def-use, incremental compile state) are invalidated.
    //
    // (#107 part 6) Two restore paths:
    //   1. Direct: copy-assign the snapshot's FlatAST/StringPool into
    //      the workspace's pool/flat. Lossless (mutation_log_,
    //      type_id_, value_cache_ all preserved) and fast (no reparse).
    //   2. Fallback: re-parse the stored source string via set-code.
    //      Used when the snapshot is older (no direct copy) or the
    //      direct copy is missing. Loses any metadata that the parser
    //      doesn't reproduce.
    // We try the direct path first; on failure (e.g. workspace
    // pool/flat is null, which shouldn't happen but be defensive)
    // we fall through to the source path.
    // Issue #4910: the evolution-log wrap has to be the function add_hidden
    // installs. Rebinding `add` and then calling add_hidden directly skipped
    // the wrap, so (mutate :restore) never appended mw:restore. The call
    // stays a literal add_hidden("mw:restore" for the dispatch-only scanners
    // (#5142). Do not route this through a function_ref that aliases itself
    // (#4936: that recurses at startup).
    ev.primitives().add_hidden(
        "mw:restore", PrimFn(evo_wrap_restore_4910([&ev, destroy_defuse_index](
                                                       std::span<const EvalValue> a) -> EvalValue {
            if (a.empty() || !is_int(a[0]))
                return make_bool(false);
            auto id = static_cast<std::size_t>(as_int(a[0]));
            if (!ev.snapshot_exists(id))
                return make_bool(false);
            const std::size_t snap_index = ev.snapshot_local_index(id);

            // Issue #5871: the restore guard dtor must not force a Moving
            // window on the image we are rolling back. Keep the skip armed
            // for the whole primitive (direct copy + source fallback +
            // finalize); the next mutation can compact if it is due.
            struct RestoreDensifySkip {
                Evaluator& ev;
                explicit RestoreDensifySkip(Evaluator& e) noexcept
                    : ev(e) {
                    ev.begin_restore_densify_skip();
                }
                ~RestoreDensifySkip() { ev.end_restore_densify_skip(); }
                RestoreDensifySkip(const RestoreDensifySkip&) = delete;
                RestoreDensifySkip& operator=(const RestoreDensifySkip&) = delete;
            } restore_densify_skip(ev);

            // Issue #4400: the direct copy assigns the snapshot flat with no
            // dispatch effect. Pay Mutate once, before cache clears and before
            // the boundary, and only when this call will take the direct path.
            // Deny returns the effect-deny error and does not fall through to
            // set-code. The source fallback is gated inside set-code (a second
            // check here would consume a single-use grant twice).
            const bool can_direct =
                snap_index < ev.snapshot_flats_.size() && ev.snapshot_flats_[snap_index].has_flat &&
                ev.snapshot_flats_[snap_index].flat && ev.snapshot_flats_[snap_index].pool &&
                ev.workspace_flat_ && ev.workspace_pool_;
            if (can_direct) {
                const std::string_view ast_restore_op = "mw:restore";
                if (!ev.require_effect(aura::compiler::security::kEffectMutate, ast_restore_op, 0,
                                       ev.capability_tenant_id())) {
                    return ev.make_refusal_error(aura::compiler::security::format_deny_reason(
                        aura::compiler::security::kEffectMutate, ev.capability_tenant_id(),
                        "mw:restore"));
                }
            }

            // Clear any previous restore error / eval cache
            ev.clear_set_code_error();
            ev.last_eval_current_result_.reset();
            // Issue #4266 follow-up: ast:restore swaps the workspace contents under
            // the live flat, so the #159 clean-workspace gate sees no dirty bits —
            // drop the cached typecheck report/status too.
            ev.invalidate_typecheck_report_cache();

            // (#107 part 6) Direct path: copy from snapshot's flat/pool
            // into the workspace's flat/pool. This is the lossless
            // restore path — SymIds, mutation_log_, type_id_, value_cache_
            // are all preserved bit-for-bit.
            bool did_direct = false;
            AstRestoreState state;
            state.id = id;
            // Issue #4729: a restore used to only TRUNCATE the log back to the
            // snapshot copy, so a rolled-back mutation left no trace at all.
            // These capture the audit identity of the records the restore
            // discards (and the live id counter) so one rollback entry can be
            // appended afterwards.
            {
                // Issue #1904: MutationBoundaryGuard RAII owns the lock + version bump.
                bool ok = true;
                // Issue #2124: force try_acquire (quota + metrics); no legacy ctor.
                auto guard_r = aura::compiler::Evaluator::MutationBoundaryGuard::try_acquire(
                    ev, /*pending=*/1, &ok);
                if (!guard_r) {
                    return make_bool(false);
                }
                auto guard = std::move(*guard_r);
                if (ev.workspace_read_only_) {
                    ok = false;
                    return make_bool(false);
                }
                if (can_direct) {
                    try {
                        AstRestoreCapture cap;
                        RegSplitParts::ast_restore_capture(ev, state, cap);
                        // Issue #4772: delta assign from the image — chunks the
                        // workspace has not written since its own image base and
                        // that the snapshot shares with that base are skipped.
                        // Issue #4793: dep-graph upkeep may re-walk only the changed
                        // defines when the graph is in sync with the pre-swap
                        // workspace (every unchanged define's edges are then
                        // already recorded). Sampled before the swap replaces
                        // the log.
                        const auto& snap_entry = ev.snapshot_flats_[snap_index];
                        ev.workspace_flat_->assign_from_image(snap_entry.flat);
                        ev.workspace_pool_->assign_from_image(snap_entry.pool);
                        RegSplitParts::ast_restore_publish(ev, state, cap, destroy_defuse_index);
                        did_direct = true;
                    } catch (...) {
                        // [SILENCE-PRIM-#615] Fall through to
                        // source-based restore when the fast path fails.
                        did_direct = false;
                    }
                }
            }
            if (did_direct) {
                RegSplitParts::ast_restore_finalize(ev, state);
                return make_bool(true);
            }

            // Source-based fallback (existing behavior). Holds its own
            // unique_lock inside set-code; we must not be holding ours
            // (we released above by scope).
            return RegSplitParts::ast_restore_source_fallback(ev, state.id);
        })));
}

// Issue #5032: ast:diff (workspace source vs snapshot, #2918).
void RegSplitParts::register_ast_diff_primitive(PrimRegistrar add, Evaluator& ev) {
    // (query :diff [id])
    //   → ((tag . line) ...)
    //   Compares **workspace** source vs a snapshot (#2918 dual-workspace).
    //   If no id given, compares versus the most recent snapshot.
    //   Tags: :same / :removed / :added
    ev.primitives().add_hidden("qr:diff", [&ev](const auto& a) -> EvalValue {
        if (!ev.workspace_flat_ || !ev.workspace_pool_)
            return make_void();

        std::size_t id = 0;
        if (a.empty() || !is_int(a[0])) {
            // Default to most recent snapshot
            if (ev.snapshot_count() == 0)
                return make_void();
            id = ev.snapshot_next_id() - 1;
        } else {
            id = static_cast<std::size_t>(as_int(a[0]));
            if (!ev.snapshot_exists(id))
                return make_void();
        }

        const std::string old_source = ev.snapshot_source_at(id); // Issue #4772: lazy

        // Issue #2918: workspace unparse only (not current_flat_ / bare current-source).
        auto new_opt = workspace_source_string(ev);
        if (!new_opt)
            return make_void();

        return line_diff(ev, old_source, *new_opt);
    });
}

// Issue #5032: ast:summary structural report.
void RegSplitParts::register_ast_summary_primitive(
    PrimRegistrar add, Evaluator& ev,
    std::function<std::optional<std::tuple<std::uint64_t, std::uint64_t, std::uint64_t>>()>
        defuse_summary_stats) {
    // (ast:summary)
    //   → ((:key value) ...)  association list
    //   Returns structural summary of the current workspace:
    //     :total-nodes    — total AST node count
    //     :by-tag         — list of (tag-name . count)
    //     :mutation-count — number of applied mutations
    //     :scopes         — number of lexical scopes (from def-use cache)
    //     :defs           — total tracked definitions
    //     :uses           — total tracked variable uses
    //     :source-length  — source code character count
    ObservabilityPrims::register_stats_impl(
        "ast:summary", [&ev, defuse_summary_stats](const auto&) -> EvalValue {
            if (!ev.workspace_flat_ || !ev.workspace_pool_)
                return make_void();

            auto& flat = *ev.workspace_flat_;
            auto total_nodes = flat.size();

            // Count nodes by type
            std::unordered_map<std::string, std::uint64_t, aura::core::TransparentStringHash,
                               std::equal_to<>>
                type_counts;
            for (aura::ast::NodeId id = 0; id < total_nodes; ++id) {
                auto v = flat.get(id);
                auto& m = aura::ast::meta(v.tag);
                if (m.name != "<gap>" && m.name != "LiteralInt") {
                    type_counts[std::string(m.name)]++;
                } else if (m.name == "LiteralInt") {
                    type_counts["LiteralInt"]++;
                }
            }

            // Ensure tag names that might map to wrong tag due to gap sentinels
            // The gap entries use LiteralInt tag so they miscount; fix here.
            // Actually, the meta function handles this correctly — it returns
            // the meta for a specific tag, not for LiteralInt in general.
            // Re-scan using tag value directly:
            type_counts.clear();
            for (aura::ast::NodeId id = 0; id < total_nodes; ++id) {
                auto v = flat.get(id);
                switch (v.tag) {
                    case aura::ast::NodeTag::LiteralInt:
                        type_counts["LiteralInt"]++;
                        break;
                    case aura::ast::NodeTag::LiteralFloat:
                        type_counts["LiteralFloat"]++;
                        break;
                    case aura::ast::NodeTag::LiteralString:
                        type_counts["LiteralString"]++;
                        break;
                    case aura::ast::NodeTag::Variable:
                        type_counts["Variable"]++;
                        break;
                    case aura::ast::NodeTag::Call:
                        type_counts["Call"]++;
                        break;
                    case aura::ast::NodeTag::IfExpr:
                        type_counts["IfExpr"]++;
                        break;
                    case aura::ast::NodeTag::Lambda:
                        type_counts["Lambda"]++;
                        break;
                    case aura::ast::NodeTag::Let:
                        type_counts["Let"]++;
                        break;
                    case aura::ast::NodeTag::LetRec:
                        type_counts["LetRec"]++;
                        break;
                    case aura::ast::NodeTag::Define:
                        type_counts["Define"]++;
                        break;
                    case aura::ast::NodeTag::Begin:
                        type_counts["Begin"]++;
                        break;
                    case aura::ast::NodeTag::Set:
                        type_counts["Set"]++;
                        break;
                    case aura::ast::NodeTag::Quote:
                        type_counts["Quote"]++;
                        break;
                    case aura::ast::NodeTag::Pair:
                        type_counts["Pair"]++;
                        break;
                    case aura::ast::NodeTag::Export:
                        type_counts["Export"]++;
                        break;
                    case aura::ast::NodeTag::TypeAnnotation:
                        type_counts["TypeAnnotation"]++;
                        break;
                    case aura::ast::NodeTag::Coercion:
                        type_counts["Coercion"]++;
                        break;
                    case aura::ast::NodeTag::Linear:
                        type_counts["Linear"]++;
                        break;
                    case aura::ast::NodeTag::Move:
                        type_counts["Move"]++;
                        break;
                    case aura::ast::NodeTag::Borrow:
                        type_counts["Borrow"]++;
                        break;
                    case aura::ast::NodeTag::MutBorrow:
                        type_counts["MutBorrow"]++;
                        break;
                    case aura::ast::NodeTag::Drop:
                        type_counts["Drop"]++;
                        break;
                    default:
                        type_counts["Other"]++;
                        break;
                }
            }

            // Get def-use index info if available
            std::uint64_t n_scopes = 0, n_defs = 0, n_uses = 0;
            if (auto stats = defuse_summary_stats()) {
                n_scopes = std::get<0>(*stats);
                n_defs = std::get<1>(*stats);
                n_uses = std::get<2>(*stats);
            }

            // Get mutation count
            auto n_mutations = flat.mutation_count();

            // Issue #2918: source length of workspace unparse (not current_flat_).
            std::uint64_t source_len = 0;
            if (auto ws = workspace_source_string(ev))
                source_len = ws->size();

            // Build by-tag list: ((tag-name . count) ...)
            EvalValue by_tag_list = make_void();
            // Sort tags alphabetically for deterministic output
            std::vector<std::pair<std::string, std::uint64_t>> sorted_tags;
            for (auto& [name, count] : type_counts)
                sorted_tags.push_back({name, count});
            std::sort(sorted_tags.begin(), sorted_tags.end());
            for (auto it = sorted_tags.rbegin(); it != sorted_tags.rend(); ++it) {
                auto name_idx = ev.string_heap_.mint(it->first);
                auto entry_pair = ev.pairs_.size();
                ev.pairs_.push_back(
                    {make_string(name_idx), make_int(static_cast<std::int64_t>(it->second))});
                auto cons_pair = ev.pairs_.size();
                ev.pairs_.push_back({make_pair(entry_pair), by_tag_list});
                by_tag_list = make_pair(cons_pair);
            }

            // Build full result as alist: ((:key value) ...)
            auto add_entry = [&](const std::string& key, EvalValue val) -> std::uint64_t {
                auto key_idx = ev.string_heap_.mint(key);
                auto entry_pair = ev.pairs_.size();
                ev.pairs_.push_back({make_string(key_idx), val});
                return entry_pair;
            };

            auto cvt = [&](std::uint64_t n) -> EvalValue {
                auto idx = ev.string_heap_.mint(std::to_string(n));
                return make_string(idx);
            };
            std::uint64_t entry_ids[7];
            entry_ids[0] = add_entry(":total-nodes", cvt(total_nodes));
            entry_ids[1] = add_entry(":mutation-count", cvt(n_mutations));
            entry_ids[2] = add_entry(":source-length", cvt(source_len));
            entry_ids[3] = add_entry(":by-tag", by_tag_list);
            entry_ids[4] = add_entry(":scopes", cvt(n_scopes));
            entry_ids[5] = add_entry(":defs", cvt(n_defs));
            entry_ids[6] = add_entry(":uses", cvt(n_uses));

            EvalValue result = make_void();
            for (int ei = 6; ei >= 0; --ei) {
                auto cons_pair = ev.pairs_.size();
                ev.pairs_.push_back({make_pair(entry_ids[ei]), result});
                result = make_pair(cons_pair);
            }
            return result;
        });
}

// Issue #5032: ast:validate-ownership / ast:validate-nodes.
void RegSplitParts::register_ast_validate_primitives(PrimRegistrar add, Evaluator& ev) {
    // (query :validate-ownership) — Validate ownership invariants after mutations
    // Returns an alist: ((:pass true/false) (:notes (...)))
    // Each note has: (:node <id> :message <str> :kind <str>)
    ev.primitives().add_hidden("qr:validate-ownership", [&ev](const auto&) -> EvalValue {
        if (!ev.workspace_flat_ || !ev.workspace_pool_) {
            // Return early with pass=true if no workspace
            return make_bool(true);
        }

        auto& flat = *ev.workspace_flat_;
        auto& pool = *ev.workspace_pool_;

        // Collect bindings in the AST that involve ownership operations
        std::unordered_set<std::string, aura::core::TransparentStringHash, std::equal_to<>>
            ownership_bindings;
        for (aura::ast::NodeId id = 0; id < flat.size(); ++id) {
            auto v = flat.get(id);
            if ((v.tag == aura::ast::NodeTag::Move || v.tag == aura::ast::NodeTag::Borrow ||
                 v.tag == aura::ast::NodeTag::MutBorrow || v.tag == aura::ast::NodeTag::Drop) &&
                !v.children.empty()) {
                auto inner_v = flat.get(v.child(0));
                if (inner_v.tag == aura::ast::NodeTag::Variable) {
                    auto var_name = std::string(pool.resolve(inner_v.sym_id));
                    if (!var_name.empty())
                        ownership_bindings.insert(var_name);
                }
            }
        }

        if (ownership_bindings.empty()) {
            // Build entry manually (add_entry lambda is defined later)
            auto mk_entry = [&](const std::string& k, EvalValue v) -> std::uint64_t {
                auto kidx = ev.string_heap_.mint(k);
                auto ep = ev.pairs_.size();
                ev.pairs_.push_back({make_string(kidx), v});
                return ep;
            };
            auto val_pass = mk_entry(":pass", make_bool(true));
            auto val_notes = mk_entry(":notes", make_void());
            uint64_t empty_ids[2] = {val_notes, val_pass};
            EvalValue empty_result = make_void();
            for (int ei = 1; ei >= 0; --ei) {
                auto cons_pair = ev.pairs_.size();
                ev.pairs_.push_back({make_pair(empty_ids[ei]), empty_result});
                empty_result = make_pair(cons_pair);
            }
            return empty_result;
        }

        std::vector<aura::compiler::OwnershipNote> notes;
        bool pass = aura::compiler::OwnershipEnv::validate_ownership(flat, pool, flat.root,
                                                                     ownership_bindings, notes);

        // Build result alist
        // ((:pass true/false) (:notes ((:node N :message M :kind K) ...)))
        auto add_entry = [&](const std::string& key, EvalValue val) -> std::uint64_t {
            auto key_idx = ev.string_heap_.mint(key);
            auto entry_pair = ev.pairs_.size();
            ev.pairs_.push_back({make_string(key_idx), val});
            return entry_pair;
        };

        // Build notes list
        EvalValue notes_list = make_void();
        for (auto it = notes.rbegin(); it != notes.rend(); ++it) {
            auto& note = *it;
            auto node_idx = ev.string_heap_.mint(std::to_string(note.node));
            auto msg_idx = ev.string_heap_.mint(note.message);
            auto kind_idx = ev.string_heap_.mint(note.kind);

            // Build note alist: ((:node N :message M :kind K))
            auto entry_node = add_entry(":node", make_string(node_idx));
            auto entry_msg = add_entry(":message", make_string(msg_idx));
            auto entry_kind = add_entry(":kind", make_string(kind_idx));

            // Chain as: (((:kind K) ((:message M) ((:node N) ()))) ())
            // Proper alist: ((:node N) (:message M) (:kind K))
            auto pair3 = ev.pairs_.size();
            ev.pairs_.push_back({make_string(kind_idx), make_void()});
            auto pair2 = ev.pairs_.size();
            ev.pairs_.push_back({make_string(msg_idx), make_pair(pair3)});
            auto pair1 = ev.pairs_.size();
            ev.pairs_.push_back({make_string(node_idx), make_pair(pair2)});

            auto cons_pair = ev.pairs_.size();
            ev.pairs_.push_back({make_pair(pair1), notes_list});
            notes_list = make_pair(cons_pair);
        }

        auto entry_pass = add_entry(":pass", make_bool(pass));
        auto entry_notes = add_entry(":notes", notes_list);
        uint64_t entry_ids[2] = {entry_notes, entry_pass};
        EvalValue result = make_void();
        for (int ei = 1; ei >= 0; --ei) {
            auto cons_pair = ev.pairs_.size();
            ev.pairs_.push_back({make_pair(entry_ids[ei]), result});
            result = make_pair(cons_pair);
        }
        return result;
    });

    // (query :validate-nodes) — Validate all nodes against NodeMeta invariants
    // Returns an alist: ((:pass . #t/#f) (:total . N) (:errors . ((:node N :message M) ...)))
    ev.primitives().add_hidden("qr:validate-nodes", [&ev](const auto&) -> EvalValue {
        if (!ev.workspace_flat_) {
            return make_bool(true);
        }

        auto& flat = *ev.workspace_flat_;
        std::vector<aura::ast::FlatAST::ValidationError> errors;
        auto count = flat.validate_all_nodes(errors);

        // Build alist: ((:pass . #t/#f) (:total . N) (:errors . ...))
        auto add_entry = [&](const std::string& key, EvalValue val) -> std::uint64_t {
            auto key_idx = ev.string_heap_.mint(key);
            auto entry_pair = ev.pairs_.size();
            ev.pairs_.push_back({make_string(key_idx), val});
            return entry_pair;
        };

        // Build errors list: ((:node N :message M) ...)
        EvalValue errors_list = make_void();
        for (auto it = errors.rbegin(); it != errors.rend(); ++it) {
            auto& e = *it;
            auto node_idx = ev.string_heap_.mint(std::to_string(e.node));
            auto msg_idx = ev.string_heap_.mint(e.message);

            auto pair_msg = ev.pairs_.size();
            ev.pairs_.push_back({make_string(msg_idx), make_void()});
            auto pair_node = ev.pairs_.size();
            ev.pairs_.push_back({make_string(node_idx), make_pair(pair_msg)});
            auto cons_pair = ev.pairs_.size();
            ev.pairs_.push_back({make_pair(pair_node), errors_list});
            errors_list = make_pair(cons_pair);
        }

        auto val_pass = add_entry(":pass", make_bool(count == 0));
        auto val_total_k = ev.string_heap_.mint(":total");
        auto val_total_v = ev.string_heap_.mint(std::to_string(count));
        auto entry_total = ev.pairs_.size();
        ev.pairs_.push_back({make_string(val_total_k), make_string(val_total_v)});
        auto entry_errors = add_entry(":errors", errors_list);

        uint64_t eids[3] = {entry_errors, entry_total, val_pass};
        EvalValue result = make_void();
        for (int ei = 2; ei >= 0; --ei) {
            auto cons_pair = ev.pairs_.size();
            ev.pairs_.push_back({make_pair(eids[ei]), result});
            result = make_pair(cons_pair);
        }
        return result;
    });
}

// Issue #5032: ast:stable-ref / ref-valid? / ref-get / ref-serialize family
// (#191 / #291 / #2198 / #278 / #3772).
void RegSplitParts::register_ast_ref_primitives(PrimRegistrar add, Evaluator& ev) {
    // (query :stable-ref-pair node-id) — Issue #191: capture a StableNodeRef
    // (id + current generation) for the given node. Returns a
    // 2-element pair (id . gen) that can be passed to
    // (query :ref-valid-id-gen) and (query :ref-get). Use this in EDSL code
    // to safely hold a reference to a node across multiple
    // mutation / query calls.
    ev.primitives().add_hidden("qr:stable-ref-pair", [&ev](const auto& a) -> EvalValue {
        if (a.empty() || !is_int(a[0]))
            return make_void();
        if (!ev.workspace_flat_)
            return make_void();
        auto id = static_cast<aura::ast::NodeId>(as_int(a[0]));
        // Issue #2224: route Agent-facing ref through export_ref so
        // tenant + fiber stamp is guaranteed (parity with #2152 dispatch
        // required_effects; primary outbound surface for ast: / query: /
        // mutate return paths).
        auto ref = ev.export_ref(id);
        // Pack as (id . gen) pair
        std::size_t pid = ev.pairs_.size();
        ev.pairs_.push_back({make_int(static_cast<std::int64_t>(ref.id)),
                             make_int(static_cast<std::int64_t>(ref.gen))});
        return make_pair(pid);
    });
    // (query :ref-valid-id-gen id gen) — Issue #191: returns #t if the
    // (id, gen) pair is still a valid stable reference. The ref
    // is valid iff:
    //   - id != NULL_NODE
    //   - id is in-bounds
    //   - id's node_gen_ matches gen
    //   - FlatAST's current generation matches gen
    // (the last check is what catches "a structural mutation
    // happened between capture and use" — even if the slot
    // still exists, the structural relationship has changed).
    ev.primitives().add_hidden("qr:ref-valid-id-gen", [&ev](const auto& a) -> EvalValue {
        if (a.size() < 2 || !is_int(a[0]) || !is_int(a[1]))
            return make_bool(false);
        if (!ev.workspace_flat_)
            return make_bool(false);
        auto id = static_cast<aura::ast::NodeId>(as_int(a[0]));
        auto gen = static_cast<std::uint16_t>(as_int(a[1]));
        // Issue #3772: gated re-entry (see ast:ref-get) — foreign or
        // unstamped refs read as invalid (#f) under the consult regime.
        auto ref = aura::ast::FlatAST::StableNodeRef{id, gen};
        if (!ev.restamp_read_ref(ref, "qr:ref-valid-id-gen"))
            return make_bool(false);
        return make_bool(ev.workspace_flat_->is_valid(ref));
    });
    // (query :ref-get id gen) — Issue #191: safely get a node
    // from a stable reference. Returns the node as a value if
    // the ref is valid; void if stale. Useful for EDSL code
    // that wants to query a node it stored earlier without
    // crashing on stale refs.
    //
    // For now, the returned value is a placeholder string
    // containing the node's tag name (so callers can at least
    // see "this is what kind of node it was" even if they
    // can't get the full NodeView through Aura values).
    ev.primitives().add_hidden("qr:ref-get", [&ev](const auto& a) -> EvalValue {
        if (a.size() < 2 || !is_int(a[0]) || !is_int(a[1]))
            return make_void();
        if (!ev.workspace_flat_)
            return make_void();
        auto id = static_cast<aura::ast::NodeId>(as_int(a[0]));
        auto gen = static_cast<std::uint16_t>(as_int(a[1]));
        // Issue #3772: the (id . gen) wire pair is layout-only (tenant
        // dropped at pack time). Re-entry must re-derive occupancy
        // (#3415/#3629) and resolve through the shared gate (#3365)
        // before observe — foreign / unstamped refs deny (IsolationDeny,
        // fiber-joinable) and read as void.
        auto ref = aura::ast::FlatAST::StableNodeRef{id, gen};
        if (!ev.restamp_read_ref(ref, "qr:ref-get"))
            return make_void();
        auto opt = ev.resolve_stamped(ref, 0, "qr:ref-get");
        if (!opt)
            return make_void();
        // Issue #1076: use canonical kNodeMeta name (covers SV/linear/etc).
        std::string_view tag_sv = aura::ast::meta(opt->tag).name;
        if (tag_sv.empty() || tag_sv == "<gap>")
            tag_sv = "Node";
        std::string s =
            std::string("<node:") + std::string(tag_sv) + " id=" + std::to_string(id) + ">";
        return types::make_string(static_cast<std::uint64_t>(ev.push_string_heap(s)));
    });

    // Issue #291: (query :ref-mutation-id id gen [mutation_id workspace_id])
    // — extract the mutation_id_at_capture from a serialized
    // StableNodeRef. Returns the integer; #f if the buffer
    // doesn't match the #291 magic. The serialized form is the
    // 4-tuple (id gen mutation_id workspace_id); callers
    // unpack and pass the mutation_id directly.
    // Issue #5144: dispatch-only. (query :ref-mutation-id) still reaches
    // this body; the public name lives on as query:ref-mutation-id in
    // lib/std/query.aura, so the registration is hidden.
    ev.primitives().add_hidden("qr:ref-mutation-id", [&ev](const auto& a) -> EvalValue {
        if (a.size() < 4 || !is_int(a[0]) || !is_int(a[1]) || !is_int(a[2]) || !is_int(a[3]))
            return make_bool(false);
        return make_int(as_int(a[2]));
    });

    // Issue #291: (query :ref-workspace-id id gen mutation_id workspace_id)
    // — extract the workspace_id (WorkspaceTree layer index)
    // from a serialized StableNodeRef. Returns the integer.
    // Issue #5144: dispatch-only; std replacement is query:ref-workspace-id.
    ev.primitives().add_hidden("qr:ref-workspace-id", [&ev](const auto& a) -> EvalValue {
        if (a.size() < 4 || !is_int(a[0]) || !is_int(a[1]) || !is_int(a[2]) || !is_int(a[3]))
            return make_bool(false);
        return make_int(as_int(a[3]));
    });

    // Issue #291 / #2198: (query :ref-serialize id gen mutation_id workspace_id)
    // — pack a StableNodeRef into a v2 blob (56 bytes; #2198).
    // Returns the blob as a string. Returns #f on bad args.
    // Magic header rejects pre-#291 buffers on deserialize.
    // Optional trailing args (when present as ints):
    //   fiber_id tenant_id wrap_epoch cow_epoch pin(0/1)
    // so Agents can persist full provenance without C++.
    ev.primitives().add_hidden("qr:ref-serialize", [&ev](const auto& a) -> EvalValue {
        if (a.size() < 4 || !is_int(a[0]) || !is_int(a[1]) || !is_int(a[2]) || !is_int(a[3]))
            return make_bool(false);
        if (!ev.workspace_flat_)
            return make_bool(false);
        aura::ast::FlatAST::StableNodeRef ref{};
        ref.id = static_cast<aura::ast::NodeId>(as_int(a[0]));
        ref.gen = static_cast<std::uint16_t>(as_int(a[1]));
        ref.mutation_id_at_capture = static_cast<std::uint64_t>(as_int(a[2]));
        ref.workspace_id = static_cast<std::uint32_t>(as_int(a[3]));
        // Issue #2198: optional Agent provenance args.
        if (a.size() >= 5 && is_int(a[4]))
            ref.fiber_id = static_cast<std::uint32_t>(as_int(a[4]));
        if (a.size() >= 6 && is_int(a[5]))
            ref.tenant_id = static_cast<std::uint64_t>(as_int(a[5]));
        if (a.size() >= 7 && is_int(a[6]))
            ref.wrap_epoch = static_cast<std::uint32_t>(as_int(a[6]));
        if (a.size() >= 8 && is_int(a[7]))
            ref.cow_epoch_at_capture = static_cast<std::uint64_t>(as_int(a[7]));
        if (a.size() >= 9 && is_int(a[8]))
            ref.boundary_pinned = as_int(a[8]) != 0;
        std::uint8_t buf[aura::ast::FlatAST::kStableRefSerializedSize];
        auto n = ev.workspace_flat_->serialize_stable_ref(ref, buf);
        std::string s(reinterpret_cast<const char*>(buf), n);
        std::size_t sidx = ev.string_heap_.mint(s);
        return types::make_string(sidx);
    });

    // Issue #291 / #2198: (query :ref-deserialize string) — unpack a
    // v1 (24) or v2 (56) blob. Returns 4-tuple ((id . gen) .
    // (mutation_id . workspace_id)) for Aura pair-list consumers
    // (pre-#2198 shape preserved). Returns #f if magic mismatch
    // or buffer shorter than v1.
    ev.primitives().add_hidden("qr:ref-deserialize", [&ev](const auto& a) -> EvalValue {
        if (a.empty() || !is_string(a[0]))
            return make_bool(false);
        if (!ev.workspace_flat_)
            return make_bool(false);
        auto sidx = as_string_idx(a[0]);
        if (sidx >= ev.string_heap_.size())
            return make_bool(false);
        const std::string& blob = ev.string_at(sidx);
        // Accept v1 minimum; v2 is larger.
        if (blob.size() < aura::ast::FlatAST::kStableRefSerializedSizeV1)
            return make_bool(false);
        aura::ast::FlatAST::StableNodeRef ref{};
        if (!ev.workspace_flat_->deserialize_stable_ref(
                std::span<const std::uint8_t>{reinterpret_cast<const std::uint8_t*>(blob.data()),
                                              blob.size()},
                ref))
            return make_bool(false);
        // Return as a nested pair: ((id . gen) . (mut_id . ws_id))
        auto pair_id_gen = ev.pairs_.size();
        ev.pairs_.push_back({make_int(static_cast<std::int64_t>(ref.id)),
                             make_int(static_cast<std::int64_t>(ref.gen))});
        auto pair_mut_ws = ev.pairs_.size();
        ev.pairs_.push_back({make_int(static_cast<std::int64_t>(ref.mutation_id_at_capture)),
                             make_int(static_cast<std::int64_t>(ref.workspace_id))});
        auto outer = ev.pairs_.size();
        ev.pairs_.push_back({make_pair(pair_id_gen), make_pair(pair_mut_ws)});
        return make_pair(outer);
    });
    // (ast:stable-refs-valid? refs) — Issue #278: bulk validity
    // check for a list of (id . gen) stable-ref pairs. Returns a
    // list of booleans (#t #f #t ...) in the same order as the
    // input. Useful for AI agent code that has captured a batch
    // of stable-refs (e.g. across a long query→mutate cycle) and
    // wants to quickly check which ones are still valid before
    // using any of them.
    //
    //   (ast:stable-refs-valid? '((1 . 5) (2 . 5) (3 . 6)))
    //   → (#t #t #f)   ; if gen 6 was bumped by a recent mutation
    //
    // Each input element must be a (id . gen) pair where both car
    // and cdr are integers (the shape returned by ast:stable-ref).
    // Malformed entries yield #f. Empty input returns ().
    ObservabilityPrims::register_stats_impl(
        "ast:stable-refs-valid?", [&ev](const auto& a) -> EvalValue {
            if (a.empty() || !ev.workspace_flat_)
                return make_void();
            auto& flat = *ev.workspace_flat_;
            EvalValue result = make_void();
            // Walk the input list. The list is structured as a chain of
            // cons cells: each cons cell has car=element, cdr=next cons
            // cell (or void for end-of-list). We process elements in
            // forward order by collecting them in a vector first, then
            // cons-ing the results in reverse.
            std::vector<EvalValue> elements;
            EvalValue cur = a[0];
            while (is_pair(cur)) {
                auto cons_idx = as_pair_idx(cur);
                auto cons = ev.pairs_.load_slot(PairSlotId::from_size(cons_idx));
                // cons.car is the current element; cons.cdr is the rest.
                elements.push_back(cons.car);
                cur = cons.cdr;
            }
            // Build the result list by cons-ing in reverse (so order is preserved).
            for (auto it = elements.rbegin(); it != elements.rend(); ++it) {
                EvalValue valid_ev = make_bool(false);
                // The element should be a (id . gen) pair where both
                // car and cdr are integers. If it's anything else
                // (e.g. a non-pair, or a pair of strings), yield #f.
                if (is_pair(*it)) {
                    auto ref_idx = as_pair_idx(*it);
                    auto ref = ev.pairs_.load_slot(PairSlotId::from_size(ref_idx));
                    if (is_int(ref.car) && is_int(ref.cdr)) {
                        auto id = static_cast<aura::ast::NodeId>(as_int(ref.car));
                        auto gen = static_cast<std::uint16_t>(as_int(ref.cdr));
                        // Issue #3772: per-element gated re-entry —
                        // foreign / unstamped refs yield #f.
                        auto sref = aura::ast::FlatAST::StableNodeRef{id, gen};
                        if (ev.restamp_read_ref(sref, "ast:stable-refs-valid?"))
                            valid_ev = make_bool(flat.is_valid(sref));
                    }
                }
                auto cons_pair = ev.pairs_.size();
                ev.pairs_.push_back({valid_ev, result});
                result = make_pair(cons_pair);
            }
            return result;
        });
}

// Issue #5032: ast:generation + NodeId lifecycle / post-restore stats (#261,
// #263, #490, #4349).
void RegSplitParts::register_ast_node_maintenance_primitives(PrimRegistrar add, Evaluator& ev) {
    // (query :generation) — Issue #191: return the current
    // generation counter. Used to inspect when a structural
    // mutation has happened (compare the returned value to
    // a previously-captured one).
    ObservabilityPrims::register_stats_impl("qr:generation", [&ev](const auto&) -> EvalValue {
        if (!ev.workspace_flat_)
            return make_int(0);
        return make_int(static_cast<std::int64_t>(ev.workspace_flat_->generation()));
    });
    // Issue #4349: bind the bare Soft name too — the stats-face-only
    // registration left (query :generation) unbound for editor clients
    // (same shape as the #4345 bare query bindings). Args ignored,
    // same as the stats impl above.
    ev.primitives().add_hidden("qr:generation", [&ev](const auto&) -> EvalValue {
        if (!ev.workspace_flat_)
            return make_int(0);
        return make_int(static_cast<std::int64_t>(ev.workspace_flat_->generation()));
    });

    // Issue #261: NodeId lifecycle primitives for long-running
    // AI query→mutate→eval loops.

    // (mutate :recycle-nodes) — mark unreachable slots free for reuse.
    ev.primitives().add_hidden("mw:recycle-nodes", [&ev](const auto&) -> EvalValue {
        // Issue #1904: MutationBoundaryGuard RAII owns the lock + version bump.
        bool ok = true;
        // Issue #2124: force try_acquire (quota + metrics); no legacy ctor.
        auto guard_r =
            aura::compiler::Evaluator::MutationBoundaryGuard::try_acquire(ev, /*pending=*/1, &ok);
        if (!guard_r) {
            return make_void();
        }
        auto guard = std::move(*guard_r);
        if (!ev.workspace_flat_) {
            ok = false;
            return make_int(0);
        }
        return make_int(static_cast<std::int64_t>(ev.workspace_flat_->recycle_dead_nodes()));
    });

    // (mutate :compact-nodes) — densify live nodes into 0..n-1 slots.
    ev.primitives().add_hidden("mw:compact-nodes", [&ev](const auto&) -> EvalValue {
        // Issue #1904: MutationBoundaryGuard RAII owns the lock + version bump.
        bool ok = true;
        // Issue #2124: force try_acquire (quota + metrics); no legacy ctor.
        auto guard_r =
            aura::compiler::Evaluator::MutationBoundaryGuard::try_acquire(ev, /*pending=*/1, &ok);
        if (!guard_r) {
            return make_void();
        }
        auto guard = std::move(*guard_r);
        if (!ev.workspace_flat_) {
            ok = false;
            return make_int(0);
        }
        const auto reclaimed = ev.workspace_flat_->compact_nodes();
        // Issue #490: compact remaps NodeIds — drop stale Evaluator
        // index entries, then optionally eager-rebuild per policy.
        ev.invalidate_tag_arity_index();
        ev.maybe_eager_rebuild_pattern_index_after_cow();
        return make_int(static_cast<std::int64_t>(reclaimed));
    });

    // (query :validate-post-restore) — Issue #263: check generation_ /
    // node_gen_ / parent-child span consistency. Returns a hash with
    // violations, generation, live-nodes, free-slots.
    ev.primitives().add_hidden("qr:validate-post-restore", [&ev](const auto&) -> EvalValue {
        Evaluator::WorkspaceSharedLock rlock(ev);
        if (!ev.workspace_flat_)
            return make_void();
        auto report = ev.workspace_flat_->validate_post_restore();
        std::vector<std::pair<std::string, EvalValue>> kv = {
            {"violations", make_int(static_cast<std::int64_t>(report.violations))},
            {"generation", make_int(static_cast<std::int64_t>(report.generation))},
            {"live-nodes", make_int(static_cast<std::int64_t>(report.live_nodes))},
            {"free-slots", make_int(static_cast<std::int64_t>(report.free_slots))},
        };
        return ev.build_ast_lifecycle_hash(kv);
    });

    // (ast:post-restore-stats) — Issue #263: result of the most recent
    // ast:restore direct-path validation (0 violations = consistent).
    ObservabilityPrims::register_stats_impl(
        "ast:post-restore-stats", [&ev](const auto&) -> EvalValue {
            auto& r = ev.last_post_restore_report_;
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"violations", make_int(static_cast<std::int64_t>(r.violations))},
                {"generation", make_int(static_cast<std::int64_t>(r.generation))},
                {"live-nodes", make_int(static_cast<std::int64_t>(r.live_nodes))},
                {"free-slots", make_int(static_cast<std::int64_t>(r.free_slots))},
            };
            return ev.build_ast_lifecycle_hash(kv);
        });

    // (ast:node-lifecycle-stats) — fragmentation + counter hash.
    ObservabilityPrims::register_stats_impl(
        "ast:node-lifecycle-stats", [&ev](const auto&) -> EvalValue {
            Evaluator::WorkspaceSharedLock rlock(ev);
            if (!ev.workspace_flat_)
                return make_void();
            auto stats = ev.workspace_flat_->node_lifecycle_stats();
            auto frag_bp = static_cast<std::int64_t>(stats.fragmentation_ratio * 10000.0);
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"total-slots", make_int(static_cast<std::int64_t>(stats.total_slots))},
                {"live-nodes", make_int(static_cast<std::int64_t>(stats.live_nodes))},
                {"free-slots", make_int(static_cast<std::int64_t>(stats.free_slots))},
                {"fragmentation-ratio-bp", make_int(frag_bp)},
                {"recycle-total",
                 make_int(static_cast<std::int64_t>(ev.workspace_flat_->node_recycle_total()))},
                {"slot-reuse-count",
                 make_int(static_cast<std::int64_t>(ev.workspace_flat_->node_slot_reuse_count()))},
                {"compact-total",
                 make_int(static_cast<std::int64_t>(ev.workspace_flat_->node_compact_total()))},
            };
            return ev.build_ast_lifecycle_hash(kv);
        });
}

void register_ast_primitives(PrimRegistrar add_in, Evaluator& ev,
                             std::function<void()> destroy_defuse_index,
                             std::function<DefUseSummaryStats()> defuse_summary_stats) {
    // Issue #5032: registration ORDER is part of the surface contract; the
    // parts are called in the order the primitives were always added.
    RegSplitParts::register_ast_snapshot_primitive(add_in, ev);
    RegSplitParts::register_ast_snapshot_fail_reason_primitive(add_in, ev);
    RegSplitParts::register_ast_introspection_primitives(add_in, ev);
    RegSplitParts::register_ast_restore_primitive(add_in, ev, std::move(destroy_defuse_index));
    RegSplitParts::register_ast_diff_primitive(add_in, ev);
    RegSplitParts::register_ast_summary_primitive(add_in, ev, std::move(defuse_summary_stats));
    RegSplitParts::register_ast_validate_primitives(add_in, ev);
    RegSplitParts::register_ast_ref_primitives(add_in, ev);
    RegSplitParts::register_ast_node_maintenance_primitives(add_in, ev);
}

} // namespace aura::compiler::primitives_detail
