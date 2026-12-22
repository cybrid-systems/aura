// evaluator_defuse_index.cpp — P1-a: DefUseIndex + defuse_index_destroy
// aura.compiler.evaluator module partition.

module;
#include "core/published_snapshot.hh"

#include "observability_metrics.h"
#include "runtime_shared.h"

module aura.compiler.evaluator;

import std;
import aura.core.ast;
import aura.compiler.value;

namespace aura::compiler {

using EvalValue = types::EvalValue;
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

struct DefUseIndex {
    using NodeId = aura::ast::NodeId;
    using SymId = aura::ast::SymId;
    using FlatAST = aura::ast::FlatAST;
    using StringPool = aura::ast::StringPool;
    using NodeTag = aura::ast::NodeTag;
    static constexpr auto INVALID_SYM = aura::ast::INVALID_SYM;
    static constexpr std::uint32_t kNoScope = std::numeric_limits<std::uint32_t>::max();

    struct ScopeNode {
        NodeId node = 0;
        std::uint32_t parent = kNoScope;
        std::uint32_t first_child = 0;
        std::uint32_t child_count = 0;
        std::uint32_t def_first = 0;
        std::uint32_t def_count = 0;
        std::uint32_t ref_first = 0;
        std::uint32_t ref_count = 0;
        std::uint32_t use_first = 0;
        std::uint32_t use_count = 0;
        bool dirty = false;
        bool tombstoned = false;
    };

    struct SymRef {
        SymId sym = INVALID_SYM;
        std::uint32_t use_start = 0;
        std::uint32_t use_count = 0;
    };

    // Issue #6120: 64-bit unpacked (start, count) range removes the 16-bit
    // 65535 overflow limit on sym_scopes_vals_ offset and per-sym scope count.
    struct SymRange {
        std::uint32_t start = 0;
        std::uint32_t count = 0;
    };

    // Arena data — all flat vectors, no pointers
    std::vector<ScopeNode> scopes_;
    std::vector<SymId> def_syms_;
    std::vector<NodeId> def_nodes_;
    std::vector<SymRef> refs_;
    std::vector<NodeId> uses_;

    // Issue #6120: O(1) dense NodeId -> scope_idx maps eliminate O(N * scopes)
    // quadratic scans during build, collect_uses, and mark_dirty.
    std::vector<std::uint32_t> node_to_scope_;
    std::vector<std::uint32_t> scope_node_to_idx_;
    std::vector<std::vector<std::uint32_t>> scope_children_;
    std::vector<std::vector<NodeId>> scope_calls_;
    std::vector<std::uint32_t> dirty_scopes_;

    // Cross-scope: sym → all scopes that define/reference it
    std::vector<SymId> sym_scopes_keys_;
    std::vector<std::uint32_t> sym_scopes_vals_;
    std::vector<SymRange> sym_to_range_;
    std::size_t live_sym_scope_entries_ = 0;

    // ── Call-graph index (#10) ─────────────────────────────────
    // callers_of_: SymId → all Call nodes that call this symbol
    // built during build(), enables O(1) query_callers
    std::unordered_map<SymId, std::vector<NodeId>> callers_of_;
    // callee_of_: NodeId → SymId (only for Call nodes)
    // enables O(1) callee lookup from a call site
    std::vector<SymId> callee_of_;

    FlatAST* flat_ = nullptr;
    StringPool* pool_ = nullptr;
    bool built_ = false;
    std::size_t flat_size_at_build_ = 0;
    std::size_t root_child_count_at_build_ = 0;
    std::uint16_t flat_gen_at_build_ = 0;
    NodeId root_at_build_ = aura::ast::NULL_NODE;

    // ── Per-symbol version (Issue #107 part 5) ──────────────────
    std::unordered_set<SymId> stale_syms_;
    std::uint64_t global_version_ = 0;

    void touch_sym(SymId s) {
        if (s == INVALID_SYM)
            return;
        stale_syms_.insert(s);
        ++global_version_;
    }

    void touch_syms(const std::unordered_set<SymId>& syms) {
        if (syms.empty())
            return;
        for (auto s : syms) {
            if (s != INVALID_SYM)
                stale_syms_.insert(s);
        }
        ++global_version_;
    }

    bool is_sym_stale(SymId s) const { return stale_syms_.count(s) > 0; }
    void mark_sym_fresh(SymId s) { stale_syms_.erase(s); }

    void mark_syms_fresh(const std::unordered_set<SymId>& syms) {
        for (auto s : syms)
            stale_syms_.erase(s);
    }

    void mark_all_fresh() { stale_syms_.clear(); }
    std::size_t stale_count() const { return stale_syms_.size(); }
    std::uint64_t current_version() const { return global_version_; }

    void destroy() {
        scopes_.clear();
        def_syms_.clear();
        def_nodes_.clear();
        refs_.clear();
        uses_.clear();
        node_to_scope_.clear();
        scope_node_to_idx_.clear();
        scope_children_.clear();
        scope_calls_.clear();
        dirty_scopes_.clear();
        sym_scopes_keys_.clear();
        sym_scopes_vals_.clear();
        sym_to_range_.clear();
        live_sym_scope_entries_ = 0;
        callers_of_.clear();
        callee_of_.clear();
        stale_syms_.clear();
        global_version_ = 0;
        flat_ = nullptr;
        pool_ = nullptr;
        built_ = false;
        flat_size_at_build_ = 0;
        root_child_count_at_build_ = 0;
        flat_gen_at_build_ = 0;
        root_at_build_ = aura::ast::NULL_NODE;
    }

    static bool is_scope_creator_tag(NodeTag tag) noexcept {
        switch (tag) {
            case NodeTag::Define:
            case NodeTag::Lambda:
            case NodeTag::Let:
            case NodeTag::LetRec:
            case NodeTag::Begin:
            // Issue #317: SV Interface + Modport create their own scope.
            case NodeTag::Interface:
            case NodeTag::Modport:
                return true;
            default:
                return false;
        }
    }

    void collect_scope_defs_for_node(const FlatAST& flat, NodeId nid, ScopeNode& sn) {
        const auto v = flat.get(nid);
        sn.def_first = static_cast<std::uint32_t>(def_syms_.size());
        switch (v.tag) {
            case NodeTag::Define:
                def_syms_.push_back(v.sym_id);
                def_nodes_.push_back(nid);
                break;
            case NodeTag::Lambda:
                for (auto pid : v.params) {
                    def_syms_.push_back(pid);
                    def_nodes_.push_back(nid);
                }
                break;
            case NodeTag::Let:
            case NodeTag::LetRec:
                def_syms_.push_back(v.sym_id);
                def_nodes_.push_back(nid);
                break;
            case NodeTag::Interface:
                def_syms_.push_back(v.sym_id);
                def_nodes_.push_back(nid);
                break;
            case NodeTag::Modport:
                def_syms_.push_back(v.sym_id);
                def_nodes_.push_back(nid);
                for (std::uint32_t pi = 0; pi < 64U; ++pi) {
                    const auto port_sym = flat.param_at(nid, pi);
                    if (port_sym == INVALID_SYM)
                        break;
                    def_syms_.push_back(port_sym);
                    def_nodes_.push_back(nid);
                }
                break;
            default:
                break;
        }
        sn.def_count = static_cast<std::uint32_t>(def_syms_.size()) - sn.def_first;
    }

    // ── Build from scratch ──────────────────────────────────────
    // O(N) single-DFS build using dense NodeId -> scope_idx arrays.
    void build(FlatAST& flat, StringPool& pool) {
        destroy();
        flat_ = &flat;
        pool_ = &pool;
        const std::size_t n_nodes = flat.size();
        flat_size_at_build_ = n_nodes;
        root_child_count_at_build_ =
            (flat.root < n_nodes) ? flat.get(flat.root).children.size() : 0;
        flat_gen_at_build_ = flat.generation();
        root_at_build_ = flat.root;

        // Pre-allocate
        def_syms_.reserve(n_nodes / 4 + 1);
        def_nodes_.reserve(n_nodes / 4 + 1);
        uses_.reserve(n_nodes / 2 + 1);
        refs_.reserve(n_nodes / 4 + 1);
        node_to_scope_.assign(n_nodes, kNoScope);
        scope_node_to_idx_.assign(n_nodes, kNoScope);

        // Root scope (module-level: flat.root)
        scopes_.push_back({});
        scopes_.back().node = flat.root;
        scopes_.back().dirty = false;
        scope_children_.emplace_back();
        scope_calls_.emplace_back();
        if (flat.root < n_nodes) {
            node_to_scope_[flat.root] = 0;
            scope_node_to_idx_[flat.root] = 0;
        }

        // Pass 1: single DFS over reachable AST — builds scope tree, collects
        // defs, and populates node_to_scope_ / scope_node_to_idx_ in O(N).
        struct Frame {
            NodeId node_id;
            std::uint32_t scope_idx;
            std::size_t child_idx;
        };
        std::vector<Frame> stack;
        if (flat.root < n_nodes)
            stack.push_back({flat.root, 0, 0});

        while (!stack.empty()) {
            auto& f = stack.back();
            const auto v = flat.get(f.node_id);

            if (f.child_idx == 0) {
                if (is_scope_creator_tag(v.tag) && f.node_id != flat.root) {
                    const auto scope_idx = static_cast<std::uint32_t>(scopes_.size());
                    ScopeNode sn;
                    sn.node = f.node_id;
                    sn.parent = f.scope_idx;
                    sn.dirty = false;
                    scopes_.push_back(sn);
                    scope_children_.emplace_back();
                    scope_calls_.emplace_back();

                    auto& parent = scopes_[f.scope_idx];
                    if (parent.child_count == 0)
                        parent.first_child = scope_idx;
                    parent.child_count++;
                    scope_children_[f.scope_idx].push_back(scope_idx);

                    collect_scope_defs_for_node(flat, f.node_id, scopes_[scope_idx]);
                    scope_node_to_idx_[f.node_id] = scope_idx;
                    f.scope_idx = scope_idx;
                }
                node_to_scope_[f.node_id] = f.scope_idx;
            }

            if (f.child_idx < v.children.size()) {
                const auto child = v.child(f.child_idx);
                const auto child_scope = f.scope_idx;
                f.child_idx++;
                if (child < n_nodes)
                    stack.push_back({child, child_scope, 0});
            } else {
                stack.pop_back();
            }
        }

        // Pass 2: collect uses per scope in O(N) using node_to_scope_.
        collect_uses(flat);

        // Pass 3: add any unfound defs from full scan (O(N) via scope_node_to_idx_).
        for (NodeId sid = 0; sid < n_nodes; ++sid) {
            const auto sv = flat.get(sid);
            SymId def_sym = INVALID_SYM;
            if (sv.tag == NodeTag::Define || sv.tag == NodeTag::Let || sv.tag == NodeTag::LetRec)
                def_sym = sv.sym_id;

            if (def_sym != INVALID_SYM) {
                std::uint32_t found_scope = scope_node_to_idx_[sid];
                if (found_scope == kNoScope)
                    found_scope = 0;

                auto& sn = scopes_[found_scope];
                bool exists = false;
                for (std::uint32_t d = 0; d < sn.def_count; ++d) {
                    if (def_syms_[sn.def_first + d] == def_sym) {
                        exists = true;
                        break;
                    }
                }

                if (!exists) {
                    const std::uint32_t old_first = sn.def_first;
                    const std::uint32_t old_count = sn.def_count;
                    const auto new_first = static_cast<std::uint32_t>(def_syms_.size());
                    for (std::uint32_t d = 0; d < old_count; ++d) {
                        def_syms_.push_back(def_syms_[old_first + d]);
                        def_nodes_.push_back(def_nodes_[old_first + d]);
                    }
                    def_syms_.push_back(def_sym);
                    def_nodes_.push_back(sid);
                    sn.def_first = new_first;
                    sn.def_count = old_count + 1;
                }
            }
        }

        // Pass 4: build cross-scope sym index (64-bit SymRange, no 16-bit cap).
        build_sym_index();

        // Pass 5: build call-graph index (#10) and per-scope call lists.
        build_call_graph(flat);

        mark_all_fresh();
        built_ = true;
    }

    // ── Collect uses: O(N) using precomputed node_to_scope_ ─────
    void collect_uses(FlatAST& flat) {
        const std::size_t n_nodes = flat.size();
        const std::size_t n_scopes = scopes_.size();

        std::vector<std::vector<std::pair<SymId, NodeId>>> scope_vars(n_scopes);
        for (NodeId id = 0; id < n_nodes; ++id) {
            const auto v = flat.get(id);
            if (v.tag == NodeTag::Variable) {
                const std::uint32_t si = node_to_scope_[id];
                if (si < n_scopes && !scopes_[si].tombstoned)
                    scope_vars[si].emplace_back(v.sym_id, id);
            }
        }

        for (std::uint32_t si = 0; si < n_scopes; ++si) {
            auto& sn = scopes_[si];
            sn.ref_first = static_cast<std::uint32_t>(refs_.size());
            sn.use_first = static_cast<std::uint32_t>(uses_.size());

            auto& vars = scope_vars[si];
            if (!vars.empty()) {
                if (vars.size() > 1) {
                    std::stable_sort(vars.begin(), vars.end(), [](const auto& a, const auto& b) {
                        return a.first < b.first;
                    });
                }
                std::size_t idx = 0;
                while (idx < vars.size()) {
                    const SymId sym = vars[idx].first;
                    SymRef sr;
                    sr.sym = sym;
                    sr.use_start = static_cast<std::uint32_t>(uses_.size());
                    std::size_t end = idx;
                    while (end < vars.size() && vars[end].first == sym) {
                        uses_.push_back(vars[end].second);
                        ++end;
                    }
                    sr.use_count = static_cast<std::uint32_t>(end - idx);
                    refs_.push_back(sr);
                    idx = end;
                }
            }

            sn.ref_count = static_cast<std::uint32_t>(refs_.size()) - sn.ref_first;
            sn.use_count = static_cast<std::uint32_t>(uses_.size()) - sn.use_first;
        }
    }

    // ── Build sym → scopes index (64-bit SymRange, no 16-bit cap) ──
    void build_sym_index() {
        SymId max_sym = 0;
        for (std::uint32_t si = 0; si < scopes_.size(); ++si) {
            const auto& sn = scopes_[si];
            if (sn.tombstoned)
                continue;
            for (std::uint32_t d = 0; d < sn.def_count; ++d) {
                const auto s = def_syms_[sn.def_first + d];
                if (s != INVALID_SYM && s > max_sym)
                    max_sym = s;
            }
            for (std::uint32_t r = 0; r < sn.ref_count; ++r) {
                const auto s = refs_[sn.ref_first + r].sym;
                if (s != INVALID_SYM && s > max_sym)
                    max_sym = s;
            }
        }

        sym_to_range_.assign(static_cast<std::size_t>(max_sym) + 1U, SymRange{});

        // Two-pass counting sort into sym_scopes_vals_ (O(defs + refs), zero hash map).
        for (std::uint32_t si = 0; si < scopes_.size(); ++si) {
            const auto& sn = scopes_[si];
            if (sn.tombstoned)
                continue;
            for (std::uint32_t d = 0; d < sn.def_count; ++d) {
                const auto s = def_syms_[sn.def_first + d];
                if (s != INVALID_SYM && s <= max_sym)
                    sym_to_range_[s].count++;
            }
            for (std::uint32_t r = 0; r < sn.ref_count; ++r) {
                const auto s = refs_[sn.ref_first + r].sym;
                if (s != INVALID_SYM && s <= max_sym)
                    sym_to_range_[s].count++;
            }
        }

        std::uint32_t total = 0;
        for (auto& rng : sym_to_range_) {
            rng.start = total;
            total += rng.count;
        }

        sym_scopes_keys_.assign(total, INVALID_SYM);
        sym_scopes_vals_.assign(total, 0U);
        live_sym_scope_entries_ = total;

        std::vector<std::uint32_t> write_pos(sym_to_range_.size(), 0U);
        for (std::size_t s = 0; s < sym_to_range_.size(); ++s)
            write_pos[s] = sym_to_range_[s].start;

        for (std::uint32_t si = 0; si < scopes_.size(); ++si) {
            const auto& sn = scopes_[si];
            if (sn.tombstoned)
                continue;
            for (std::uint32_t d = 0; d < sn.def_count; ++d) {
                const auto sym = def_syms_[sn.def_first + d];
                if (sym != INVALID_SYM && sym <= max_sym) {
                    const std::uint32_t pos = write_pos[sym]++;
                    sym_scopes_keys_[pos] = sym;
                    sym_scopes_vals_[pos] = (si << 1U) | 1U;
                }
            }
            for (std::uint32_t r = 0; r < sn.ref_count; ++r) {
                const auto sym = refs_[sn.ref_first + r].sym;
                if (sym != INVALID_SYM && sym <= max_sym) {
                    const std::uint32_t pos = write_pos[sym]++;
                    sym_scopes_keys_[pos] = sym;
                    sym_scopes_vals_[pos] = (si << 1U);
                }
            }
        }
    }

    // ── Build call-graph index (#10) ────────────────────────────
    void build_call_graph(FlatAST& flat) {
        callers_of_.clear();
        const std::size_t n_nodes = flat.size();
        callee_of_.assign(n_nodes, INVALID_SYM);
        for (auto& sc : scope_calls_)
            sc.clear();

        for (NodeId id = 0; id < n_nodes; ++id) {
            if (node_to_scope_[id] == kNoScope)
                continue;
            const auto v = flat.get(id);
            if (v.tag == NodeTag::Call && !v.children.empty()) {
                const auto callee = flat.get(v.child(0));
                if (callee.tag == NodeTag::Variable && callee.sym_id != INVALID_SYM) {
                    callers_of_[callee.sym_id].push_back(id);
                    callee_of_[id] = callee.sym_id;
                    const std::uint32_t si = node_to_scope_[id];
                    if (si < scope_calls_.size())
                        scope_calls_[si].push_back(id);
                }
            }
        }
    }

    // ── Query: def-use for a symbol ─────────────────────────────
    struct DefUseResult {
        std::vector<NodeId> defs;
        std::vector<NodeId> uses;
    };

    DefUseResult query_def_use(SymId sym) const {
        DefUseResult r;
        if (sym >= sym_to_range_.size())
            return r;

        const auto rng = sym_to_range_[sym];
        if (rng.count == 0)
            return r;

        for (std::uint32_t i = rng.start; i < rng.start + rng.count; ++i) {
            const std::uint32_t val = sym_scopes_vals_[i];
            const std::uint32_t scope_idx = val >> 1U;
            if (scope_idx >= scopes_.size() || scopes_[scope_idx].tombstoned)
                continue;
            const auto& sn = scopes_[scope_idx];
            if ((val & 1U) != 0U) {
                for (std::uint32_t d = 0; d < sn.def_count; ++d) {
                    if (def_syms_[sn.def_first + d] == sym)
                        r.defs.push_back(def_nodes_[sn.def_first + d]);
                }
            } else {
                for (std::uint32_t ri = 0; ri < sn.ref_count; ++ri) {
                    const auto& ref = refs_[sn.ref_first + ri];
                    if (ref.sym == sym) {
                        for (std::uint32_t u = 0; u < ref.use_count; ++u)
                            r.uses.push_back(uses_[ref.use_start + u]);
                    }
                }
            }
        }
        return r;
    }

    // ── Query: caller nodes for a symbol ────────────────────────
    SymId query_callee(NodeId node) const {
        if (node < callee_of_.size())
            return callee_of_[node];
        return INVALID_SYM;
    }

    std::vector<NodeId> query_callers(SymId sym, FlatAST& flat) const {
        if (built_) {
            const auto it = callers_of_.find(sym);
            if (it != callers_of_.end())
                return it->second;
            return {};
        }
        std::vector<NodeId> callers;
        for (NodeId id = 0; id < flat.size(); ++id) {
            const auto v = flat.get(id);
            if (v.tag == NodeTag::Call && !v.children.empty()) {
                const auto callee = flat.get(v.child(0));
                if (callee.tag == NodeTag::Variable && callee.sym_id == sym)
                    callers.push_back(id);
            }
        }
        return callers;
    }

    // ── Mark scope containing a node as dirty (O(1) via node_to_scope_) ──
    void mark_scope_dirty(std::uint32_t scope_idx) {
        if (scope_idx >= scopes_.size() || scopes_[scope_idx].tombstoned)
            return;
        if (!scopes_[scope_idx].dirty) {
            scopes_[scope_idx].dirty = true;
            dirty_scopes_.push_back(scope_idx);
        }
    }

    void mark_dirty(NodeId node) {
        if (!built_ || scopes_.empty())
            return;
        if (node < scope_node_to_idx_.size() && scope_node_to_idx_[node] != kNoScope) {
            mark_scope_dirty(scope_node_to_idx_[node]);
            return;
        }
        if (node < node_to_scope_.size() && node_to_scope_[node] != kNoScope) {
            mark_scope_dirty(node_to_scope_[node]);
            return;
        }
        // Unknown node (e.g. newly appended at root): fall back to marking root dirty.
        mark_scope_dirty(0);
    }

    // Mark all scopes that define or reference any symbol in `syms`.
    // Returns true if at least one non-root scope was marked and root was not marked.
    bool mark_dirty_for_syms(const std::unordered_set<SymId>& syms) {
        if (!built_ || scopes_.empty() || syms.empty())
            return false;
        bool marked_any = false;
        for (const auto sym : syms) {
            if (sym >= sym_to_range_.size())
                continue;
            const auto rng = sym_to_range_[sym];
            for (std::uint32_t i = rng.start; i < rng.start + rng.count; ++i) {
                const std::uint32_t si = sym_scopes_vals_[i] >> 1U;
                if (si < scopes_.size() && !scopes_[si].tombstoned) {
                    if (si == 0)
                        return false;
                    mark_scope_dirty(si);
                    marked_any = true;
                }
            }
        }
        return marked_any;
    }

    // ── True per-dirty-scope incremental rebuild (Issue #6120) ──
    bool rebuild_dirty(FlatAST& flat, StringPool& pool) {
        if (!built_ || flat_ != &flat || flat.size() < flat_size_at_build_ || scopes_.empty()) {
            build(flat, pool);
            return true;
        }
        if (dirty_scopes_.empty())
            return false;

        // If root scope is dirty or root's direct child count changed, do full build.
        const std::size_t cur_root_children =
            (flat.root < flat.size()) ? flat.get(flat.root).children.size() : 0;
        if (scopes_[0].dirty || cur_root_children != root_child_count_at_build_) {
            build(flat, pool);
            return true;
        }

        // Prune dirty_scopes_ to root-most dirty scopes (skip scopes whose ancestor is also dirty).
        std::vector<std::uint32_t> roots;
        roots.reserve(dirty_scopes_.size());
        for (const std::uint32_t si : dirty_scopes_) {
            if (si >= scopes_.size() || scopes_[si].tombstoned || !scopes_[si].dirty)
                continue;
            bool ancestor_dirty = false;
            std::uint32_t p = scopes_[si].parent;
            while (p != kNoScope && p < scopes_.size()) {
                if (scopes_[p].dirty) {
                    ancestor_dirty = true;
                    break;
                }
                p = scopes_[p].parent;
            }
            if (!ancestor_dirty)
                roots.push_back(si);
        }
        if (roots.empty()) {
            dirty_scopes_.clear();
            return false;
        }

        // Grow dense NodeId tables if flat expanded.
        const std::size_t n_nodes = flat.size();
        if (node_to_scope_.size() < n_nodes)
            node_to_scope_.resize(n_nodes, kNoScope);
        if (scope_node_to_idx_.size() < n_nodes)
            scope_node_to_idx_.resize(n_nodes, kNoScope);
        if (callee_of_.size() < n_nodes)
            callee_of_.resize(n_nodes, INVALID_SYM);

        std::unordered_set<std::uint32_t> removed_or_rebuilt_scopes;
        std::unordered_set<SymId> affected_syms;
        std::vector<std::uint32_t> newly_active_scopes;

        auto erase_call_site = [&](NodeId call_id) {
            if (call_id >= callee_of_.size())
                return;
            const SymId callee = callee_of_[call_id];
            if (callee == INVALID_SYM)
                return;
            callee_of_[call_id] = INVALID_SYM;
            const auto it = callers_of_.find(callee);
            if (it != callers_of_.end()) {
                auto& vec = it->second;
                std::erase(vec, call_id);
                if (vec.empty())
                    callers_of_.erase(it);
            }
        };

        auto record_scope_syms = [&](std::uint32_t si) {
            const auto& sn = scopes_[si];
            for (std::uint32_t d = 0; d < sn.def_count; ++d) {
                const auto s = def_syms_[sn.def_first + d];
                if (s != INVALID_SYM)
                    affected_syms.insert(s);
            }
            for (std::uint32_t r = 0; r < sn.ref_count; ++r) {
                const auto s = refs_[sn.ref_first + r].sym;
                if (s != INVALID_SYM)
                    affected_syms.insert(s);
            }
        };

        for (const std::uint32_t root_si : roots) {
            // 1. Collect old subtree scopes of root_si and tear down old data.
            std::vector<std::uint32_t> old_sub;
            old_sub.push_back(root_si);
            for (std::size_t q = 0; q < old_sub.size(); ++q) {
                const std::uint32_t cur = old_sub[q];
                for (const std::uint32_t ch : scope_children_[cur]) {
                    if (ch < scopes_.size() && !scopes_[ch].tombstoned)
                        old_sub.push_back(ch);
                }
            }

            for (const std::uint32_t os : old_sub) {
                removed_or_rebuilt_scopes.insert(os);
                record_scope_syms(os);
                for (const NodeId cid : scope_calls_[os])
                    erase_call_site(cid);
                scope_calls_[os].clear();
                scope_children_[os].clear();
                scopes_[os].dirty = false;
                if (os != root_si) {
                    if (scopes_[os].node < scope_node_to_idx_.size() &&
                        scope_node_to_idx_[scopes_[os].node] == os) {
                        scope_node_to_idx_[scopes_[os].node] = kNoScope;
                    }
                    scopes_[os].tombstoned = true;
                    scopes_[os].def_count = 0;
                    scopes_[os].ref_count = 0;
                    scopes_[os].use_count = 0;
                    scopes_[os].child_count = 0;
                }
            }

            // 2. Re-walk ONLY root_si's subtree in flat.
            const NodeId root_node = scopes_[root_si].node;
            scopes_[root_si].child_count = 0;
            scopes_[root_si].first_child = 0;
            collect_scope_defs_for_node(flat, root_node, scopes_[root_si]);
            scope_node_to_idx_[root_node] = root_si;
            node_to_scope_[root_node] = root_si;

            std::vector<std::uint32_t> sub_scopes;
            sub_scopes.push_back(root_si);

            // Map from local index in sub_scopes -> (sym, var_node)
            std::unordered_map<std::uint32_t, std::vector<std::pair<SymId, NodeId>>> local_vars;

            struct Frame {
                NodeId node_id;
                std::uint32_t scope_idx;
                std::size_t child_idx;
            };
            std::vector<Frame> stack;
            stack.push_back({root_node, root_si, 0});

            while (!stack.empty()) {
                auto& f = stack.back();
                const auto v = flat.get(f.node_id);

                if (f.child_idx == 0) {
                    if (f.node_id != root_node && is_scope_creator_tag(v.tag)) {
                        const auto new_si = static_cast<std::uint32_t>(scopes_.size());
                        ScopeNode sn;
                        sn.node = f.node_id;
                        sn.parent = f.scope_idx;
                        sn.dirty = false;
                        scopes_.push_back(sn);
                        scope_children_.emplace_back();
                        scope_calls_.emplace_back();

                        auto& parent = scopes_[f.scope_idx];
                        if (parent.child_count == 0)
                            parent.first_child = new_si;
                        parent.child_count++;
                        scope_children_[f.scope_idx].push_back(new_si);

                        collect_scope_defs_for_node(flat, f.node_id, scopes_[new_si]);
                        scope_node_to_idx_[f.node_id] = new_si;
                        sub_scopes.push_back(new_si);
                        f.scope_idx = new_si;
                    }
                    node_to_scope_[f.node_id] = f.scope_idx;

                    if (v.tag == NodeTag::Variable) {
                        local_vars[f.scope_idx].emplace_back(v.sym_id, f.node_id);
                    } else if (v.tag == NodeTag::Call && !v.children.empty()) {
                        const auto callee = flat.get(v.child(0));
                        if (callee.tag == NodeTag::Variable && callee.sym_id != INVALID_SYM) {
                            callers_of_[callee.sym_id].push_back(f.node_id);
                            callee_of_[f.node_id] = callee.sym_id;
                            scope_calls_[f.scope_idx].push_back(f.node_id);
                        }
                    }
                }

                if (f.child_idx < v.children.size()) {
                    const auto child = v.child(f.child_idx);
                    const auto child_scope = f.scope_idx;
                    f.child_idx++;
                    if (child < n_nodes)
                        stack.push_back({child, child_scope, 0});
                } else {
                    stack.pop_back();
                }
            }

            // 3. Emit refs_ and uses_ for each scope in sub_scopes.
            for (const std::uint32_t si : sub_scopes) {
                auto& sn = scopes_[si];
                sn.ref_first = static_cast<std::uint32_t>(refs_.size());
                sn.use_first = static_cast<std::uint32_t>(uses_.size());

                const auto it = local_vars.find(si);
                if (it != local_vars.end() && !it->second.empty()) {
                    auto& vars = it->second;
                    std::sort(vars.begin(), vars.end(), [](const auto& a, const auto& b) {
                        return a.first != b.first ? a.first < b.first : a.second < b.second;
                    });
                    std::size_t idx = 0;
                    while (idx < vars.size()) {
                        const SymId sym = vars[idx].first;
                        SymRef sr;
                        sr.sym = sym;
                        sr.use_start = static_cast<std::uint32_t>(uses_.size());
                        std::size_t end = idx;
                        while (end < vars.size() && vars[end].first == sym) {
                            uses_.push_back(vars[end].second);
                            ++end;
                        }
                        sr.use_count = static_cast<std::uint32_t>(end - idx);
                        refs_.push_back(sr);
                        idx = end;
                    }
                }
                sn.ref_count = static_cast<std::uint32_t>(refs_.size()) - sn.ref_first;
                sn.use_count = static_cast<std::uint32_t>(uses_.size()) - sn.use_first;

                record_scope_syms(si);
                newly_active_scopes.push_back(si);
            }
        }

        // 4. Patch sym_to_range_ / sym_scopes_vals_ ONLY for affected_syms.
        SymId max_affected = 0;
        for (const auto s : affected_syms) {
            if (s != INVALID_SYM && s > max_affected)
                max_affected = s;
        }
        if (static_cast<std::size_t>(max_affected) >= sym_to_range_.size())
            sym_to_range_.resize(static_cast<std::size_t>(max_affected) + 1U, SymRange{});

        // Group new entries from newly_active_scopes by sym.
        std::unordered_map<SymId, std::vector<std::uint32_t>> new_entries_by_sym;
        for (const std::uint32_t si : newly_active_scopes) {
            const auto& sn = scopes_[si];
            for (std::uint32_t d = 0; d < sn.def_count; ++d) {
                const auto sym = def_syms_[sn.def_first + d];
                if (sym != INVALID_SYM)
                    new_entries_by_sym[sym].push_back((si << 1U) | 1U);
            }
            for (std::uint32_t r = 0; r < sn.ref_count; ++r) {
                const auto sym = refs_[sn.ref_first + r].sym;
                if (sym != INVALID_SYM)
                    new_entries_by_sym[sym].push_back(si << 1U);
            }
        }

        std::vector<std::uint32_t> merged;
        for (const auto sym : affected_syms) {
            if (sym == INVALID_SYM)
                continue;
            const auto old_rng = sym_to_range_[sym];
            merged.clear();
            merged.reserve(old_rng.count + 4U);

            for (std::uint32_t i = old_rng.start; i < old_rng.start + old_rng.count; ++i) {
                const std::uint32_t val = sym_scopes_vals_[i];
                const std::uint32_t si = val >> 1U;
                if (removed_or_rebuilt_scopes.count(si) == 0 && si < scopes_.size() &&
                    !scopes_[si].tombstoned) {
                    merged.push_back(val);
                }
            }
            const auto nit = new_entries_by_sym.find(sym);
            if (nit != new_entries_by_sym.end()) {
                for (const std::uint32_t val : nit->second)
                    merged.push_back(val);
            }

            if (live_sym_scope_entries_ >= old_rng.count)
                live_sym_scope_entries_ -= old_rng.count;
            else
                live_sym_scope_entries_ = 0;
            live_sym_scope_entries_ += merged.size();

            if (merged.empty()) {
                sym_to_range_[sym] = SymRange{0U, 0U};
            } else {
                const auto new_start = static_cast<std::uint32_t>(sym_scopes_vals_.size());
                for (const std::uint32_t val : merged) {
                    sym_scopes_keys_.push_back(sym);
                    sym_scopes_vals_.push_back(val);
                }
                sym_to_range_[sym] = SymRange{new_start, static_cast<std::uint32_t>(merged.size())};
            }
        }

        // Compact sym_scopes_vals_ if dead entries exceed 2x live entries (bounded memory).
        if (sym_scopes_vals_.size() > 65536U &&
            sym_scopes_vals_.size() > live_sym_scope_entries_ * 2U) {
            build_sym_index();
        }

        dirty_scopes_.clear();
        flat_size_at_build_ = n_nodes;
        root_child_count_at_build_ = cur_root_children;
        flat_gen_at_build_ = flat.generation();
        root_at_build_ = flat.root;
        mark_syms_fresh(affected_syms);
        return true;
    }

    // ── Incremental: update callers_of_ for specific syms ─────
    void update_callers_for(FlatAST& flat, const std::unordered_set<SymId>& affected_syms) {
        if (!built_ || affected_syms.empty())
            return;
        for (auto sym : affected_syms)
            callers_of_.erase(sym);
        for (NodeId id = 0; id < callee_of_.size(); ++id) {
            if (callee_of_[id] != INVALID_SYM && affected_syms.count(callee_of_[id]))
                callee_of_[id] = INVALID_SYM;
        }
        for (NodeId id = 0; id < flat.size(); ++id) {
            if (id >= node_to_scope_.size() || node_to_scope_[id] == kNoScope)
                continue;
            const auto v = flat.get(id);
            if (v.tag == NodeTag::Call && !v.children.empty()) {
                const auto callee = flat.get(v.child(0));
                if (callee.tag == NodeTag::Variable && callee.sym_id != INVALID_SYM &&
                    affected_syms.count(callee.sym_id)) {
                    callers_of_[callee.sym_id].push_back(id);
                    callee_of_[id] = callee.sym_id;
                }
            }
        }
        flat_gen_at_build_ = flat.generation();
        root_at_build_ = flat.root;
        mark_syms_fresh(affected_syms);
    }
};

// ── DefUseIndex PublishedSnapshot slot (Issue #6136) ────────────
struct DefUseIndexSlot {
    aura::core::PublishedSnapshot<DefUseIndex> snapshot;
    mutable std::mutex touch_mtx;
    std::unordered_set<aura::ast::SymId> pending_stale_syms;
    std::uint64_t touched_version = 0;

    void touch_sym(aura::ast::SymId sym) {
        if (sym == aura::ast::INVALID_SYM)
            return;
        std::scoped_lock lk(touch_mtx);
        pending_stale_syms.insert(sym);
        ++touched_version;
    }

    void clear_stale_syms(const std::unordered_set<aura::ast::SymId>& syms) {
        std::scoped_lock lk(touch_mtx);
        for (auto s : syms)
            pending_stale_syms.erase(s);
    }

    void clear_all_stale() {
        std::scoped_lock lk(touch_mtx);
        pending_stale_syms.clear();
    }

    [[nodiscard]] std::size_t stale_count() const {
        std::scoped_lock lk(touch_mtx);
        return pending_stale_syms.size();
    }

    [[nodiscard]] std::uint64_t current_version() const {
        std::scoped_lock lk(touch_mtx);
        return touched_version;
    }
};

static DefUseIndexSlot* ensure_defuse_slot_locked(void*& raw_slot) {
    if (!raw_slot) {
        std::unique_ptr<DefUseIndexSlot> fresh = std::make_unique<DefUseIndexSlot>();
        raw_slot = fresh.release();
    }
    return static_cast<DefUseIndexSlot*>(raw_slot);
}

void defuse_index_invalidate(void* slot) noexcept {
    if (!slot)
        return;
    static_cast<DefUseIndexSlot*>(slot)->snapshot.invalidate();
}

void defuse_index_destroy(void** slot) {
    if (!slot || !*slot)
        return;
    const std::unique_ptr<DefUseIndexSlot> owned{static_cast<DefUseIndexSlot*>(*slot)};
    *slot = nullptr;
    owned->snapshot.invalidate();
}

// Issue #6122 / #6136: indexed caller lookup for query:calls via PublishedSnapshot<DefUseIndex>.
std::vector<aura::ast::NodeId> Evaluator::query_callers_indexed(aura::ast::SymId sym) {
    if (!workspace_flat_ || !workspace_pool_ || sym == aura::ast::INVALID_SYM)
        return {};
    DefUseIndexSlot* slot = nullptr;
    {
        std::scoped_lock<std::mutex> dlock(defuse_index_mtx_);
        slot = ensure_defuse_slot_locked(defuse_index_);

        std::unordered_set<aura::ast::SymId> affected_sym_ids;
        if (!defuse_affected_syms_.empty()) {
            for (const auto& name : defuse_affected_syms_) {
                const auto s = workspace_pool_->intern(name);
                if (s != aura::ast::INVALID_SYM)
                    affected_sym_ids.insert(s);
            }
        }
        defuse_affected_syms_.clear();

        auto cur = slot->snapshot.snapshot_shared();
        if (!cur) {
            auto fresh = std::make_shared<DefUseIndex>();
            fresh->build(*workspace_flat_, *workspace_pool_);
            slot->clear_all_stale();
            (void)slot->snapshot.publish(std::move(fresh));
            (void)defuse_version_.fetch_add(1, std::memory_order_acq_rel);
            defuse_rebuild_count_++;
            // Issue #3638: cold build-from-scratch walks the whole tree =
            // defuse-axis full-scan fallback (single bump per query call).
            g_query_full_scan_fallback_total.fetch_add(1, std::memory_order_relaxed);
        } else if (affected_sym_ids.empty() && cur->built_ && cur->flat_ == workspace_flat_ &&
                   workspace_flat_->size() == cur->flat_size_at_build_ &&
                   workspace_flat_->generation() == cur->flat_gen_at_build_ &&
                   workspace_flat_->root == cur->root_at_build_) {
            g_query_index_hit_total.fetch_add(1, std::memory_order_relaxed);
        } else if (!affected_sym_ids.empty() &&
                   workspace_flat_->size() == cur->flat_size_at_build_ &&
                   cur->flat_ == workspace_flat_) {
            auto next = std::make_shared<DefUseIndex>(*cur);
            next->update_callers_for(*workspace_flat_, affected_sym_ids);
            slot->clear_stale_syms(affected_sym_ids);
            (void)slot->snapshot.publish(std::move(next));
            (void)defuse_version_.fetch_add(1, std::memory_order_acq_rel);
            ++defuse_incremental_updates_;
            if (compiler_metrics_) {
                auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
                m->defuse_incremental_updates_total.fetch_add(1, std::memory_order_relaxed);
            }
            g_query_index_hit_total.fetch_add(1, std::memory_order_relaxed);
        } else {
            bool did_incremental = false;
            if (!affected_sym_ids.empty()) {
                const std::size_t cur_root_children =
                    (workspace_flat_->root < workspace_flat_->size())
                        ? workspace_flat_->get(workspace_flat_->root).children.size()
                        : 0;
                if (cur->flat_ == workspace_flat_ &&
                    workspace_flat_->size() > cur->flat_size_at_build_ &&
                    cur_root_children == cur->root_child_count_at_build_) {
                    auto next = std::make_shared<DefUseIndex>(*cur);
                    if (next->mark_dirty_for_syms(affected_sym_ids)) {
                        next->rebuild_dirty(*workspace_flat_, *workspace_pool_);
                        slot->clear_stale_syms(affected_sym_ids);
                        (void)slot->snapshot.publish(std::move(next));
                        (void)defuse_version_.fetch_add(1, std::memory_order_acq_rel);
                        ++defuse_incremental_updates_;
                        if (compiler_metrics_) {
                            auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
                            m->defuse_incremental_updates_total.fetch_add(
                                1, std::memory_order_relaxed);
                        }
                        g_query_index_hit_total.fetch_add(1, std::memory_order_relaxed);
                        did_incremental = true;
                    }
                }
            }
            if (!did_incremental) {
                auto fresh = std::make_shared<DefUseIndex>();
                fresh->build(*workspace_flat_, *workspace_pool_);
                slot->clear_all_stale();
                (void)slot->snapshot.publish(std::move(fresh));
                (void)defuse_version_.fetch_add(1, std::memory_order_acq_rel);
                defuse_rebuild_count_++;
                ++defuse_full_rebuild_fallbacks_;
                // Issue #3638: cold build-from-scratch walks the whole tree =
                // defuse-axis full-scan fallback (single bump per query call).
                g_query_full_scan_fallback_total.fetch_add(1, std::memory_order_relaxed);
                if (compiler_metrics_) {
                    auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
                    m->defuse_full_rebuild_fallbacks_total.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
    }
    auto guard = slot->snapshot.read();
    if (!guard)
        return {};
    return guard->query_callers(sym, *workspace_flat_);
}

// Issue #6120: direct DefUseIndex regression + microbenchmark self-test.
bool run_defuse_index_6120_self_test(std::string& report) {
    using aura::ast::FlatAST;
    using aura::ast::NodeId;
    using aura::ast::StringPool;
    using aura::ast::SymId;

    std::ostringstream oss;

    // 1. Large scope count (2000 scopes) + single-scope dirty incremental rebuild equivalence
    //    and microbenchmark vs full build.
    {
        FlatAST flat;
        StringPool pool;
        constexpr std::uint32_t kNumScopes = 2000;
        const SymId helper_sym = pool.intern("helper_fn");
        const SymId alt_sym = pool.intern("alt_fn");

        std::vector<NodeId> top_defs;
        top_defs.reserve(kNumScopes + 2U);
        top_defs.push_back(flat.add_define(helper_sym, flat.add_literal(1)));
        top_defs.push_back(flat.add_define(alt_sym, flat.add_literal(2)));

        std::vector<NodeId> fn_defs;
        fn_defs.reserve(kNumScopes);
        for (std::uint32_t i = 0; i < kNumScopes; ++i) {
            const SymId fn_sym = pool.intern("fn_" + std::to_string(i));
            const NodeId callee_var = flat.add_variable(helper_sym);
            const NodeId arg = flat.add_literal(static_cast<std::int64_t>(i));
            const std::array<NodeId, 1> call_args{arg};
            const NodeId call = flat.add_call(callee_var, call_args);
            const NodeId def = flat.add_define(fn_sym, call);
            fn_defs.push_back(def);
            top_defs.push_back(def);
        }
        flat.root = flat.add_begin(top_defs);

        DefUseIndex idx;
        const auto t_build0 = std::chrono::steady_clock::now();
        idx.build(flat, pool);
        const auto t_build1 = std::chrono::steady_clock::now();
        const double build_ms =
            std::chrono::duration<double, std::milli>(t_build1 - t_build0).count();

        const auto du_helper_before = idx.query_def_use(helper_sym);
        const auto callers_before = idx.query_callers(helper_sym, flat);
        if (du_helper_before.defs.size() != 1 || du_helper_before.uses.size() != kNumScopes ||
            callers_before.size() != kNumScopes) {
            oss << "FAIL: initial 2000-scope build mismatch (defs=" << du_helper_before.defs.size()
                << ", uses=" << du_helper_before.uses.size()
                << ", callers=" << callers_before.size() << ")";
            report = oss.str();
            return false;
        }

        // Mutate a single scope (fn_1000): replace its body call from helper_fn -> alt_fn.
        const NodeId target_def = fn_defs[1000];
        const NodeId new_callee = flat.add_variable(alt_sym);
        const NodeId new_arg = flat.add_literal(9999);
        const std::array<NodeId, 1> new_args{new_arg};
        const NodeId new_call = flat.add_call(new_callee, new_args);
        flat.set_child(target_def, 0, new_call);

        const auto t_inc0 = std::chrono::steady_clock::now();
        idx.mark_dirty(target_def);
        const bool did_inc = idx.rebuild_dirty(flat, pool);
        const auto t_inc1 = std::chrono::steady_clock::now();
        const double inc_ms = std::chrono::duration<double, std::milli>(t_inc1 - t_inc0).count();

        if (!did_inc) {
            report = "FAIL: rebuild_dirty returned false after mark_dirty";
            return false;
        }

        // Compare incremental result against a fresh full build.
        DefUseIndex fresh;
        fresh.build(flat, pool);

        auto sort_vec = [](std::vector<NodeId> v) {
            std::sort(v.begin(), v.end());
            return v;
        };
        for (const SymId s : {helper_sym, alt_sym, pool.intern("fn_1000"), pool.intern("fn_0")}) {
            const auto a = idx.query_def_use(s);
            const auto b = fresh.query_def_use(s);
            if (sort_vec(a.defs) != sort_vec(b.defs) || sort_vec(a.uses) != sort_vec(b.uses)) {
                oss << "FAIL: incremental query_def_use mismatch for sym " << s;
                report = oss.str();
                return false;
            }
            if (sort_vec(idx.query_callers(s, flat)) != sort_vec(fresh.query_callers(s, flat))) {
                oss << "FAIL: incremental query_callers mismatch for sym " << s;
                report = oss.str();
                return false;
            }
        }
        if (idx.query_callee(new_call) != alt_sym) {
            report = "FAIL: incremental query_callee mismatch for new_call";
            return false;
        }

        oss << "[bench #6120] 2000-scope full build: " << build_ms
            << " ms, single-scope rebuild_dirty: " << inc_ms << " ms";
    }

    // 2. sym_scopes_vals_ > 65535 overflow regression (previously truncated at 16-bit).
    {
        FlatAST flat;
        StringPool pool;
        constexpr std::uint32_t kScopes = 70000;
        const SymId shared_sym = pool.intern("shared_over_65535");
        const SymId tail_sym = pool.intern("tail_after_65535");

        std::vector<NodeId> top;
        top.reserve(kScopes + 2U);
        top.push_back(flat.add_define(shared_sym, flat.add_literal(0)));
        for (std::uint32_t i = 0; i < kScopes; ++i) {
            const SymId s = pool.intern("s_" + std::to_string(i));
            top.push_back(flat.add_define(s, flat.add_variable(shared_sym)));
        }
        top.push_back(flat.add_define(tail_sym, flat.add_variable(tail_sym)));
        flat.root = flat.add_begin(top);

        DefUseIndex idx;
        idx.build(flat, pool);

        const auto du_shared = idx.query_def_use(shared_sym);
        const auto du_tail = idx.query_def_use(tail_sym);
        if (idx.sym_scopes_vals_.size() <= 65535U || du_shared.uses.size() != kScopes ||
            du_shared.defs.size() != 1U || du_tail.defs.size() != 1U || du_tail.uses.size() != 1U) {
            oss << " | FAIL: >65535 sym_scopes_vals_ regression (vals="
                << idx.sym_scopes_vals_.size() << ", shared_uses=" << du_shared.uses.size()
                << ", tail_defs=" << du_tail.defs.size() << ", tail_uses=" << du_tail.uses.size()
                << ")";
            report = oss.str();
            return false;
        }
        oss << " | >65535 boundary OK (sym_scopes_vals_=" << idx.sym_scopes_vals_.size()
            << ", shared_uses=" << du_shared.uses.size() << ")";
    }

    report = oss.str();
    return true;
}

void Evaluator::install_defuse_subsystem() {
    // ═══════════════════════════════════════════════════════════════
    // P9: Def-Use Analysis (P1 — scope-level cached, Issue #6136 PublishedSnapshot)
    // ═══════════════════════════════════════════════════════════════

    dep_caller_fn_ = [](void* slot_ptr, aura::ast::SymId sym) -> std::vector<aura::ast::NodeId> {
        if (!slot_ptr)
            return {};
        auto* slot = static_cast<DefUseIndexSlot*>(slot_ptr);
        auto guard = slot->snapshot.read();
        if (!guard)
            return {};
        auto result = guard->query_def_use(sym);
        return std::move(result.uses);
    };

    defuse_touch_fn_ = [](void* slot_ptr, aura::ast::SymId sym) {
        if (!slot_ptr)
            return;
        auto* slot = static_cast<DefUseIndexSlot*>(slot_ptr);
        slot->touch_sym(sym);
    };

    // Helper: ensure PublishedSnapshot<DefUseIndex> is up-to-date, returning the slot handle.
    auto ensure_defuse = [this]() -> void* {
        std::scoped_lock<std::mutex> dlock(defuse_index_mtx_);
        if (!workspace_flat_ || !workspace_pool_)
            return nullptr;
        auto* slot = ensure_defuse_slot_locked(defuse_index_);
        auto cur = slot->snapshot.snapshot_shared();
        if (!cur) {
            auto fresh = std::make_shared<DefUseIndex>();
            fresh->build(*workspace_flat_, *workspace_pool_);
            slot->clear_all_stale();
            (void)slot->snapshot.publish(std::move(fresh));
            (void)defuse_version_.fetch_add(1, std::memory_order_acq_rel);
            defuse_rebuild_count_++;
            defuse_affected_syms_.clear();
            // Issue #3638: cold build-from-scratch walks the whole tree =
            // defuse-axis full-scan fallback (single bump per query call).
            g_query_full_scan_fallback_total.fetch_add(1, std::memory_order_relaxed);
            return slot;
        }

        std::unordered_set<aura::ast::SymId> affected_sym_ids;
        if (!defuse_affected_syms_.empty()) {
            for (auto& name : defuse_affected_syms_) {
                auto sym = workspace_pool_->intern(name);
                if (sym != aura::ast::INVALID_SYM)
                    affected_sym_ids.insert(sym);
            }
        }
        defuse_affected_syms_.clear();

        if (affected_sym_ids.empty() && cur->built_ && cur->flat_ == workspace_flat_ &&
            workspace_flat_->size() == cur->flat_size_at_build_ &&
            workspace_flat_->generation() == cur->flat_gen_at_build_ &&
            workspace_flat_->root == cur->root_at_build_) {
            g_query_index_hit_total.fetch_add(1, std::memory_order_relaxed);
            return slot;
        }

        if (!affected_sym_ids.empty()) {
            if (workspace_flat_->size() == cur->flat_size_at_build_ &&
                cur->flat_ == workspace_flat_) {
                auto next = std::make_shared<DefUseIndex>(*cur);
                next->update_callers_for(*workspace_flat_, affected_sym_ids);
                slot->clear_stale_syms(affected_sym_ids);
                (void)slot->snapshot.publish(std::move(next));
                (void)defuse_version_.fetch_add(1, std::memory_order_acq_rel);
                ++defuse_incremental_updates_;
                if (compiler_metrics_) {
                    auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
                    m->defuse_incremental_updates_total.fetch_add(1, std::memory_order_relaxed);
                }
                g_query_index_hit_total.fetch_add(1, std::memory_order_relaxed);
                return slot;
            }
            const std::size_t cur_root_children =
                (workspace_flat_->root < workspace_flat_->size())
                    ? workspace_flat_->get(workspace_flat_->root).children.size()
                    : 0;
            if (cur->flat_ == workspace_flat_ &&
                workspace_flat_->size() > cur->flat_size_at_build_ &&
                cur_root_children == cur->root_child_count_at_build_) {
                auto next = std::make_shared<DefUseIndex>(*cur);
                if (next->mark_dirty_for_syms(affected_sym_ids)) {
                    next->rebuild_dirty(*workspace_flat_, *workspace_pool_);
                    slot->clear_stale_syms(affected_sym_ids);
                    (void)slot->snapshot.publish(std::move(next));
                    (void)defuse_version_.fetch_add(1, std::memory_order_acq_rel);
                    ++defuse_incremental_updates_;
                    if (compiler_metrics_) {
                        auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
                        m->defuse_incremental_updates_total.fetch_add(1, std::memory_order_relaxed);
                    }
                    g_query_index_hit_total.fetch_add(1, std::memory_order_relaxed);
                    return slot;
                }
            }
        }

        auto fresh = std::make_shared<DefUseIndex>();
        fresh->build(*workspace_flat_, *workspace_pool_);
        slot->clear_all_stale();
        (void)slot->snapshot.publish(std::move(fresh));
        (void)defuse_version_.fetch_add(1, std::memory_order_acq_rel);
        defuse_rebuild_count_++;
        ++defuse_full_rebuild_fallbacks_;
        // Issue #3638: cold build-from-scratch walks the whole tree =
        // defuse-axis full-scan fallback (single bump per query call).
        g_query_full_scan_fallback_total.fetch_add(1, std::memory_order_relaxed);
        if (compiler_metrics_) {
            auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
            m->defuse_full_rebuild_fallbacks_total.fetch_add(1, std::memory_order_relaxed);
        }
        return slot;
    };

    auto nodes_to_list = [this](std::span<const DefUseIndex::NodeId> nodes) -> EvalValue {
        std::scoped_lock lock(alloc_storage_lock_);
        EvalValue list = make_void();
        for (auto it = nodes.rbegin(); it != nodes.rend(); ++it) {
            auto pid = pairs_.size();
            pairs_.push_back({make_int(static_cast<std::int64_t>(*it)), list});
            list = make_pair(pid);
        }
        return list;
    };

    auto def_use_pair = [this, nodes_to_list](const DefUseIndex& idx,
                                              aura::ast::SymId sym) -> EvalValue {
        auto result = idx.query_def_use(sym);
        auto def_list = nodes_to_list(result.defs);
        auto use_list = nodes_to_list(result.uses);
        std::scoped_lock lock(alloc_storage_lock_);
        auto result_pid = pairs_.size();
        pairs_.push_back({def_list, use_list});
        return make_pair(result_pid);
    };

    primitives_detail::register_defuse_query_primitives(
        prim_registrar(), *this, workspace_mtx_, workspace_flat_, workspace_pool_, string_heap_,
        ensure_defuse,
        [this, def_use_pair](void* slot_ptr, aura::ast::SymId sym) -> EvalValue {
            auto* slot = static_cast<DefUseIndexSlot*>(slot_ptr);
            if (!slot)
                return make_void();
            auto guard = slot->snapshot.read();
            if (!guard)
                return make_void();
            return def_use_pair(*guard, sym);
        },
        [this, def_use_pair](void* slot_ptr, aura::ast::NodeId target) -> EvalValue {
            auto* slot = static_cast<DefUseIndexSlot*>(slot_ptr);
            if (!slot)
                return make_void();
            auto& flat = *workspace_flat_;
            auto v = flat.get(target);
            aura::ast::SymId defined_sym = aura::ast::INVALID_SYM;
            switch (v.tag) {
                case aura::ast::NodeTag::Define:
                case aura::ast::NodeTag::Let:
                case aura::ast::NodeTag::LetRec:
                    defined_sym = v.sym_id;
                    break;
                default:
                    return make_merr("type-error", "node " + std::to_string(target) +
                                                       " is not a definition node");
            }
            if (defined_sym == aura::ast::INVALID_SYM)
                return make_merr("internal", "definition node has invalid symbol id");
            auto guard = slot->snapshot.read();
            if (!guard)
                return make_void();
            return def_use_pair(*guard, defined_sym);
        },
        [this, nodes_to_list](void* slot_ptr, aura::ast::SymId sym) -> EvalValue {
            auto* slot = static_cast<DefUseIndexSlot*>(slot_ptr);
            if (!slot)
                return make_void();
            auto guard = slot->snapshot.read();
            if (!guard)
                return make_void();
            auto& flat = *workspace_flat_;
            auto duo = guard->query_def_use(sym);
            auto callers = guard->query_callers(sym, flat);
            auto def_list = nodes_to_list(duo.defs);
            auto use_list = nodes_to_list(duo.uses);
            auto caller_list = nodes_to_list(callers);
            std::scoped_lock lock(alloc_storage_lock_);
            auto c1 = pairs_.size();
            pairs_.push_back({caller_list, make_void()});
            auto c2 = pairs_.size();
            pairs_.push_back({use_list, make_pair(c1)});
            auto c3 = pairs_.size();
            pairs_.push_back({def_list, make_pair(c2)});
            return make_pair(c3);
        },
        [this](void* slot_ptr) -> EvalValue {
            std::scoped_lock<std::mutex> dlock(defuse_index_mtx_);
            auto* slot = static_cast<DefUseIndexSlot*>(slot_ptr);
            if (!slot)
                slot = ensure_defuse_slot_locked(defuse_index_);
            auto fresh = std::make_shared<DefUseIndex>();
            fresh->build(*workspace_flat_, *workspace_pool_);
            slot->clear_all_stale();
            (void)slot->snapshot.publish(std::move(fresh));
            const auto ver = defuse_version_.fetch_add(1, std::memory_order_acq_rel) + 1;
            defuse_rebuild_count_++;
            defuse_affected_syms_.clear();
            return make_int(static_cast<std::int64_t>(ver));
        },
        [this](void* slot_ptr) -> EvalValue {
            auto* slot = static_cast<DefUseIndexSlot*>(slot_ptr);
            if (!slot)
                return make_void();
            auto guard = slot->snapshot.read();
            if (!guard)
                return make_void();
            auto& flat = *workspace_flat_;
            auto make_kv = [&](std::string_view k, std::int64_t v) -> types::EvalValue {
                std::scoped_lock lock(alloc_storage_lock_);
                auto kv_ref = make_pair(pairs_.size());
                auto k_sym = string_heap_.mint(std::string(k));
                types::EvalValue car = make_string(k_sym);
                types::EvalValue cdr = make_int(v);
                pairs_.push_back(Pair{car, cdr});
                return kv_ref;
            };
            auto stats = make_void();
            auto push_kv = [&](std::string_view k, std::int64_t v) {
                std::scoped_lock lock(alloc_storage_lock_);
                auto kv_ref = make_kv(k, v);
                auto new_ref = make_pair(pairs_.size());
                pairs_.push_back(Pair{kv_ref, stats});
                stats = new_ref;
            };
            push_kv("nodes", static_cast<std::int64_t>(flat.size()));
            push_kv("scopes", static_cast<std::int64_t>(guard->scopes_.size()));
            push_kv("def-syms", static_cast<std::int64_t>(guard->def_syms_.size()));
            push_kv("refs", static_cast<std::int64_t>(guard->refs_.size()));
            push_kv("callers", static_cast<std::int64_t>(guard->callers_of_.size()));
            push_kv("rebuilds", static_cast<std::int64_t>(defuse_rebuild_count_));
            push_kv("stale-syms", static_cast<std::int64_t>(slot->stale_count()));
            push_kv("defuse-version", static_cast<std::int64_t>(slot->current_version()));
            return stats;
        },
        [this](const std::string& k, const std::string& m) { return make_merr(k, m); });

    primitives_detail::register_ast_primitives(
        prim_registrar(), *this, [this]() { defuse_index_destroy(&defuse_index_); },
        [this]() -> std::optional<std::tuple<std::uint64_t, std::uint64_t, std::uint64_t>> {
            auto* slot = static_cast<DefUseIndexSlot*>(defuse_index_);
            if (!slot)
                return std::nullopt;
            auto guard = slot->snapshot.read();
            if (!guard || !guard->built_)
                return std::nullopt;
            return std::make_tuple(static_cast<std::uint64_t>(guard->scopes_.size()),
                                   static_cast<std::uint64_t>(guard->def_syms_.size()),
                                   static_cast<std::uint64_t>(guard->uses_.size()));
        });

    // Issue #2628: query:def-use is private (query :def-use dispatch only).
}
} // namespace aura::compiler
