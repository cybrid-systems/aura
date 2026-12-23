// dirty_propagation.ixx — Issue #1206 Phase 1 scaffold + Issue #1575 Phase 2:
// automatic BFS cascade, IR dirty bridges, DirtyAwarePass integration hooks.

module;
#include "core/scale_constants.hh"

#include "core/fiber_context.hh"           // Issue #4716: fiber-local execution context
#include "core/transparent_string_hash.hh" // #2247 dual-graph string maps
#include "compiler/typed_mutation_audit.h" // Issue #3065: Production/Full cone persist gate
#include <contracts>

export module aura.compiler.dirty_propagation;

import std;

export namespace aura::compiler::dirty {

inline constexpr int kDirtyPropagationPhase = 2; // #1575: cascade + bridges

using NodeId = std::uint32_t;

// ── Metrics (#1575 / #2063 / #2106) ────────────────────────────
// Module-level atomics so Agent / tests can observe cascade health
// without going through CompilerService.
//
// Issue #2063: cascade_mark_dirty bumps dirty_skip_subtree on
// summary-dirty early-exit. Issue #2106: callers / CompilerService
// register g_cascade_skip_subtree_metrics (CompilerMetrics::
// cascade_skip_subtree_total); flush_dirty_skip_subtree_to_metrics
// exchanges the file-scope counter into that sink so nested
// cascades never double-count (exchange zeros the source).
// Issue #3417: Production/Full must not take the 1-hop skip — the
// skip predicate only inspects immediate dependents, so a dirty
// frontier can hide a clean grandchild (densify remount / ADT arm
// add / incomplete prior cascade). Soft/Off keep the 1-hop skip.
inline constexpr int kCascadeSkipSubtreeFullConeIssue = 3417;
inline std::atomic<std::uint64_t> dirty_skip_subtree{0};
inline std::atomic<std::uint64_t> dirty_propagation_bfs_hits{0};
inline std::atomic<std::uint64_t> manual_propagate_deprecated_count{0};
// Running sum of BFS depths + sample count → dirty_cascade_depth_avg.
inline std::atomic<std::uint64_t> dirty_cascade_depth_sum{0};
inline std::atomic<std::uint64_t> dirty_cascade_depth_samples{0};
inline std::atomic<std::uint64_t> dirty_cascade_nodes_marked_total{0};
inline std::atomic<std::uint64_t> dirty_sync_from_ir_total{0};
inline std::atomic<std::uint64_t> dirty_push_to_ir_total{0};
// Issue #3264: cascade roots discarded because g_pipeline_dep_graph was
// unset. Quiet empty-root flush does not bump (zero extra).
inline std::atomic<std::uint64_t> cascade_roots_dropped_no_dep_graph_total{0};

// Issue #2191: type affected-subtree cone mirrored into DepGraph cascade.
// type_dirty_cone_mirrored_total — AST NodeIds pushed as cascade roots.
// type_ir_cone_union_size_{sum,samples} — avg |type ∪ IR dirty| after mirror.
inline std::atomic<std::uint64_t> type_dirty_cone_mirrored_total{0};
inline std::atomic<std::uint64_t> type_ir_cone_union_size_sum{0};
inline std::atomic<std::uint64_t> type_ir_cone_union_samples{0};
// Issue #3045: match / exhaustiveness sites forced into the type∪IR cone
// when Agent under-marked a Variant / constructor / match-arm.
inline std::atomic<std::uint64_t> adt_exhaust_undermark_force_total{0};
// Issue #3065: DeadCoercion elim / residual CastOp nodes forced into the
// type∪IR cone so a remutate of the same site re-enters typecheck.
inline constexpr int kDeadCoercionElimConeIssue = 3065;
inline std::atomic<std::uint64_t> dead_coercion_elim_cone_force_total{0};
inline std::atomic<std::uint32_t> dead_coercion_elim_cone_wired{1};

// Issue #2106: optional sink → CompilerMetrics::cascade_skip_subtree_total.
// Set by CompilerService ctor (or tests); null when no service is live.
inline std::atomic<std::uint64_t>* g_cascade_skip_subtree_metrics = nullptr;

inline void set_cascade_skip_subtree_metrics(std::atomic<std::uint64_t>* sink) noexcept {
    g_cascade_skip_subtree_metrics = sink;
}

// Exchange file-scope dirty_skip_subtree into the metrics sink.
// Returns the drained count (0 if sink is null — leaves file-scope
// intact so unit tests without a service can still load it).
// Exchange semantics: nested cascade_mark_dirty / cascade_mark_dirty_many
// must not double-count the same skips into metrics.
[[nodiscard]] inline std::uint64_t flush_dirty_skip_subtree_to_metrics() noexcept {
    auto* sink = g_cascade_skip_subtree_metrics;
    if (!sink)
        return 0;
    const auto n = dirty_skip_subtree.exchange(0, std::memory_order_relaxed);
    if (n)
        sink->fetch_add(n, std::memory_order_relaxed);
    return n;
}

// Agent-visible total: metrics sink (if set) + any unflushed file-scope.
[[nodiscard]] inline std::uint64_t cascade_skip_subtree_visible() noexcept {
    std::uint64_t n = dirty_skip_subtree.load(std::memory_order_relaxed);
    if (g_cascade_skip_subtree_metrics)
        n += g_cascade_skip_subtree_metrics->load(std::memory_order_relaxed);
    return n;
}

struct DirtyPropagationStats {
    std::uint64_t marks = 0;
    std::uint64_t propagations = 0;
    std::uint64_t queries = 0;
    std::uint64_t clean_hits = 0;
    std::uint64_t bfs_cascades = 0;
    std::uint64_t bfs_nodes_marked = 0;
};

inline DirtyPropagationStats g_dirty_propagation_stats{};

[[nodiscard]] inline double dirty_cascade_depth_avg() noexcept {
    const auto n = dirty_cascade_depth_samples.load(std::memory_order_relaxed);
    if (n == 0)
        return 0.0;
    const auto s = dirty_cascade_depth_sum.load(std::memory_order_relaxed);
    return static_cast<double>(s) / static_cast<double>(n);
}

// ── DepGraph: adjacency list for automatic cascade ─────────────
// Edge meaning: dirty propagates from `from` to each dependent in
// adj[from] (BFS along called_by / dataflow dependents).
//
// Independent of CompilerService::dep_graph_ (string-keyed function
// names). Tests and passes can build a lightweight NodeId graph;
// service may mirror function-level edges via encode_fn_node().
struct DepGraph {
    std::unordered_map<NodeId, std::vector<NodeId>> adj;

    void add_edge(NodeId from, NodeId to) {
        auto& v = adj[from];
        // Dedup cheap path for small fan-out (typical nested lambda).
        if (std::find(v.begin(), v.end(), to) == v.end())
            v.push_back(to);
    }

    void add_edges(NodeId from, std::initializer_list<NodeId> tos) {
        for (NodeId t : tos)
            add_edge(from, t);
    }

    void clear() { adj.clear(); }

    [[nodiscard]] bool empty() const noexcept { return adj.empty(); }

    [[nodiscard]] std::size_t edge_count() const noexcept {
        std::size_t n = 0;
        for (const auto& [_, v] : adj)
            n += v.size();
        return n;
    }

    // Outgoing dependents (may be empty).
    [[nodiscard]] const std::vector<NodeId>* dependents(NodeId id) const {
        auto it = adj.find(id);
        if (it == adj.end())
            return nullptr;
        return &it->second;
    }
};

// ── DirtySet: dense bitset + sparse set for tagged hybrid NodeIds ─
//
// Issue #2110/#2187/#2191 encode fn / block-dep / ast-dep nodes with
// high tag bits (e.g. encode_fn_node(1) → 0x80000001). Using those as
// dense bitset indices would allocate ~2^31 bits (~256 MiB) and spend
// seconds in memset / dirty_nodes() scans — the root of CI "hangs" on
// every mutate:rebind (mark_define_dirty → hybrid_node_cascade_).
//
// Dense path: low AST / local-block ids (no high tags, < kMaxDenseSize).
// Sparse path: any tagged hybrid id or id >= kMaxDenseSize.
struct DirtySet {
    std::vector<bool> bits;
    std::unordered_set<NodeId> sparse;

    // Cap dense growth (~128 KiB for vector<bool>). Above this, mark()
    // uses sparse storage so a single bad id cannot multi-GB allocate.
    static constexpr std::size_t kMaxDenseSize = 1u << 20; // 1M nodes

    // bit31=fn, bit30=block-dep, bit29=ast-dep (see encode_* below).
    static constexpr NodeId kHybridTagMask = 0xE0000000u;

    [[nodiscard]] static bool uses_sparse(NodeId id) noexcept {
        return (id & kHybridTagMask) != 0 || static_cast<std::size_t>(id) >= kMaxDenseSize;
    }

    void ensure(std::size_t n) {
        if (n > kMaxDenseSize)
            return; // refuse multi-GB growth; caller should use sparse
        if (bits.size() < n)
            bits.resize(n, false);
    }

    void mark(NodeId id) {
        if (uses_sparse(id)) {
            sparse.insert(id);
            ++g_dirty_propagation_stats.marks;
            return;
        }
        ensure(static_cast<std::size_t>(id) + 1);
        bits[id] = true;
        ++g_dirty_propagation_stats.marks;
    }

    // Issue #1575: non-stats peek for bridges / cascade internals.
    [[nodiscard]] bool is_dirty(NodeId id) const noexcept {
        if (uses_sparse(id))
            return sparse.contains(id);
        return id < bits.size() && bits[id];
    }

    // Issue #1206 pairwise API — kept for backward compat.
    // Issue #1575: counts as deprecated manual use; prefer cascade_mark_dirty.
    // Historical semantics: set target dirty when from dirty; only bump
    // propagations (not marks).
    [[deprecated("Issue #1575: prefer cascade_mark_dirty / propagate_closure with DepGraph")]]
    void propagate(NodeId from, NodeId to) {
        manual_propagate_deprecated_count.fetch_add(1, std::memory_order_relaxed);
        if (!is_dirty(from))
            return;
        if (uses_sparse(to)) {
            sparse.insert(to);
        } else {
            ensure(static_cast<std::size_t>(to) + 1);
            bits[to] = true;
        }
        ++g_dirty_propagation_stats.propagations;
    }

    // Non-deprecated internal pairwise used by cascade (does not bump
    // manual_propagate_deprecated_count).
    void propagate_edge(NodeId from, NodeId to) {
        if (!is_dirty(from))
            return;
        if (uses_sparse(to)) {
            sparse.insert(to);
        } else {
            ensure(static_cast<std::size_t>(to) + 1);
            bits[to] = true;
        }
        ++g_dirty_propagation_stats.propagations;
    }

    [[nodiscard]] bool query(NodeId id) {
        ++g_dirty_propagation_stats.queries;
        if (!is_dirty(id)) {
            ++g_dirty_propagation_stats.clean_hits;
            return false;
        }
        return true;
    }

    void clear() {
        bits.assign(bits.size(), false);
        sparse.clear();
    }

    [[nodiscard]] std::size_t dirty_count() const noexcept {
        std::size_t n = sparse.size();
        for (std::size_t i = 0; i < bits.size(); ++i)
            if (bits[i])
                ++n;
        return n;
    }

    // Collect all currently-dirty node ids (for tests / dashboards).
    // O(|dense dirty| + |sparse|) — never O(max NodeId).
    [[nodiscard]] std::vector<NodeId> dirty_nodes() const {
        std::vector<NodeId> out;
        out.reserve(sparse.size() + ::aura::scale::kBits16);
        for (std::size_t i = 0; i < bits.size(); ++i)
            if (bits[i])
                out.push_back(static_cast<NodeId>(i));
        for (NodeId id : sparse)
            out.push_back(id);
        return out;
    }
};

inline DirtySet g_global_dirty{};

// Issue #3264: mutex serializes set_pipeline_dep_graph vs flush
// dereference, and g_global_dirty writes inside flush (TLS roots
// invite multi-thread drain; DirtySet has no thread-safety).
inline std::mutex g_pipeline_cascade_mtx;

// Optional pipeline dep graph for DirtyAwarePass auto-cascade (#1575 AC2).
// Issue #3264: atomic pointer — release store / acquire load.
inline std::atomic<const DepGraph*> g_pipeline_dep_graph{nullptr};
// Issue #4716: the cascade-root list belongs to the pipeline drain that is
// running, not to the OS thread: a drain that yields (IR/JIT callback into
// the evaluator) and resumes on another worker must flush ITS roots, and a
// sibling drain on the same worker must not inherit them. Lives in the
// running fiber's context.
inline std::vector<NodeId>& t_pipeline_cascade_roots() noexcept {
    return aura::core::fiber_ctx::active().cascade_roots;
}

inline void set_pipeline_dep_graph(const DepGraph* g) noexcept {
    std::scoped_lock<std::mutex> lock(g_pipeline_cascade_mtx);
    g_pipeline_dep_graph.store(g, std::memory_order_release);
}

[[nodiscard]] inline const DepGraph* pipeline_dep_graph() noexcept {
    return g_pipeline_dep_graph.load(std::memory_order_acquire);
}

inline void note_pipeline_cascade_root(NodeId root) {
    t_pipeline_cascade_roots().push_back(root);
}

inline void clear_pipeline_cascade_roots() noexcept {
    t_pipeline_cascade_roots().clear();
}

// ── BFS cascade (#1575 AC1) ────────────────────────────────────
// Mark root dirty, then BFS along DepGraph edges, marking every
// reachable dependent. Returns number of newly-marked nodes
// (including root if it was clean). Depth = max BFS level.
// Supports instruction-level nodes: just put inst ids in the graph.
inline std::size_t cascade_mark_dirty(DirtySet& set, NodeId root, const DepGraph& g) {
    dirty_propagation_bfs_hits.fetch_add(1, std::memory_order_relaxed);
    ++g_dirty_propagation_stats.bfs_cascades;

    const bool root_was_clean = !set.is_dirty(root);
    set.mark(root);

    std::queue<std::pair<NodeId, std::uint32_t>> q; // node, depth
    std::unordered_set<NodeId> visited;
    q.push({root, 0});
    visited.insert(root);

    std::size_t marked = root_was_clean ? 1 : 0;
    std::uint32_t max_depth = 0;
    // Issue #3417: Production/Full drop skip_subtree (1-hop all-dirty is
    // not a full-cone proof). Soft/Off keep the #2063 1-hop skip and
    // dirty_skip_subtree observe (AC3 zero-cost contract).
    const bool hard = aura::compiler::typed_audit::production_defaults_active() ||
                      aura::compiler::typed_audit::get_strategy() ==
                          aura::compiler::typed_audit::AuditStrategy::Full;

    while (!q.empty()) {
        auto [cur, depth] = q.front();
        q.pop();
        max_depth = std::max(max_depth, depth);
        const auto* deps = g.dependents(cur);
        if (!deps)
            continue;
        for (NodeId nxt : *deps) {
            if (visited.contains(nxt))
                continue;
            visited.insert(nxt);
            if (!set.is_dirty(nxt)) {
                set.mark(nxt);
                ++marked;
            } else {
                // Already dirty — still traverse (other paths may reach new nodes).
                // But mark() is idempotent; count only new marks.
            }
            // Ensure dirty even if already marked (propagate_edge for stats).
            set.propagate_edge(cur, nxt);
            // Issue #2063: summary-dirty early-exit. If nxt is already
            // dirty AND its entire dependent cone is already dirty, we
            // can skip the BFS expansion below it (a previously-completed
            // cascade has fully marked its subtree, so re-visiting those
            // nodes produces zero new marks). The skip_count metric makes
            // this observable to the Agent.
            // Issue #3417: 1-hop all-dirty is not sufficient under
            // production/Full — grandchildren / new DepGraph edges
            // reachable only through nxt would never be visited.
            bool skip_subtree = false;
            if (!hard && set.is_dirty(nxt) && depth + 1 > 0) {
                const auto* sub_deps = g.dependents(nxt);
                bool all_dirty = sub_deps && !sub_deps->empty();
                if (all_dirty) {
                    for (NodeId sub_nxt : *sub_deps) {
                        if (!set.is_dirty(sub_nxt)) {
                            all_dirty = false;
                            break;
                        }
                    }
                }
                if (all_dirty && sub_deps && !sub_deps->empty()) {
                    skip_subtree = true;
                    // Issue #2063 / #2106: bump file-scope dirty_skip_subtree.
                    // End-of-cascade flush_dirty_skip_subtree_to_metrics()
                    // exchanges into CompilerMetrics::cascade_skip_subtree_total
                    // when the service has registered the metrics sink.
                    dirty_skip_subtree.fetch_add(1, std::memory_order_relaxed);
                }
            }
            if (!skip_subtree)
                q.push({nxt, depth + 1});
        }
    }

    dirty_cascade_depth_sum.fetch_add(max_depth, std::memory_order_relaxed);
    dirty_cascade_depth_samples.fetch_add(1, std::memory_order_relaxed);
    dirty_cascade_nodes_marked_total.fetch_add(marked, std::memory_order_relaxed);
    g_dirty_propagation_stats.bfs_nodes_marked += marked;
    // Issue #2106: transfer summary-dirty skips into CompilerMetrics.
    // Exchange zeros dirty_skip_subtree so a subsequent flush (or nested
    // cascade_mark_dirty_many entry) does not re-add the same events.
    (void)flush_dirty_skip_subtree_to_metrics();
    return marked;
}

// Alias: compute transitive dirty closure from root.
inline std::size_t propagate_closure(DirtySet& set, NodeId root, const DepGraph& g) {
    return cascade_mark_dirty(set, root, g);
}

// Multi-root cascade (union of closures).
inline std::size_t cascade_mark_dirty_many(DirtySet& set, std::span<const NodeId> roots,
                                           const DepGraph& g) {
    std::size_t total = 0;
    for (NodeId r : roots)
        total += cascade_mark_dirty(set, r, g);
    return total;
}

// Drain thread-local cascade roots into g_global_dirty (pass_manager hook).
// Issue #2106: each cascade_mark_dirty already flushes skip counts into
// metrics; final flush is a no-op safety net if any residual remains.
// Issue #3264: lock + acquire-load the graph; count dropped roots when
// the graph is unset. Empty-root flush is a no-op (zero extra).
inline std::size_t flush_pipeline_cascade_roots() {
    std::scoped_lock<std::mutex> lock(g_pipeline_cascade_mtx);
    const DepGraph* graph = g_pipeline_dep_graph.load(std::memory_order_acquire);
    if (t_pipeline_cascade_roots().empty()) {
        (void)flush_dirty_skip_subtree_to_metrics();
        return 0; // Issue #3264: empty-root flush is zero extra
    }
    if (!graph) {
        cascade_roots_dropped_no_dep_graph_total.fetch_add(t_pipeline_cascade_roots().size(),
                                                           std::memory_order_relaxed);
        // Full/production: preserve roots until a graph is registered.
        // Soft/Off: drop after counting (legacy).
        const bool hard = aura::compiler::typed_audit::production_defaults_active() ||
                          aura::compiler::typed_audit::get_strategy() ==
                              aura::compiler::typed_audit::AuditStrategy::Full;
        if (!hard)
            t_pipeline_cascade_roots().clear();
        (void)flush_dirty_skip_subtree_to_metrics();
        return 0;
    }
    std::size_t n = 0;
    for (NodeId r : t_pipeline_cascade_roots())
        n += cascade_mark_dirty(g_global_dirty, r, *graph);
    t_pipeline_cascade_roots().clear();
    (void)flush_dirty_skip_subtree_to_metrics();
    return n;
}

// ── IR dirty bridges (#1575 AC3) ───────────────────────────────
// Map a per-block (or per-instruction) dirty column into DirtySet
// at [base, base+n). Inverse pushes DirtySet bits back to the column.
inline void sync_from_ir_dirty(DirtySet& dest, std::span<const std::uint8_t> ir_dirty,
                               NodeId base = 0) {
    dirty_sync_from_ir_total.fetch_add(1, std::memory_order_relaxed);
    for (std::size_t i = 0; i < ir_dirty.size(); ++i) {
        if (ir_dirty[i])
            dest.mark(base + static_cast<NodeId>(i));
    }
}

inline void push_to_ir_dirty(const DirtySet& src, std::span<std::uint8_t> ir_dirty,
                             NodeId base = 0) {
    dirty_push_to_ir_total.fetch_add(1, std::memory_order_relaxed);
    for (std::size_t i = 0; i < ir_dirty.size(); ++i) {
        if (src.is_dirty(base + static_cast<NodeId>(i)))
            ir_dirty[i] = 1;
    }
}

// Convenience: merge local DirtySet into g_global_dirty.
inline void push_to_global(const DirtySet& src) {
    std::scoped_lock<std::mutex> lock(g_pipeline_cascade_mtx);
    for (std::size_t i = 0; i < src.bits.size(); ++i) {
        if (src.bits[i])
            g_global_dirty.mark(static_cast<NodeId>(i));
    }
    for (NodeId id : src.sparse)
        g_global_dirty.mark(id);
}

// Convenience: copy g_global_dirty into dest (OR-merge).
inline void pull_from_global(DirtySet& dest) {
    std::scoped_lock<std::mutex> lock(g_pipeline_cascade_mtx);
    for (std::size_t i = 0; i < g_global_dirty.bits.size(); ++i) {
        if (g_global_dirty.bits[i])
            dest.mark(static_cast<NodeId>(i));
    }
    for (NodeId id : g_global_dirty.sparse)
        dest.mark(id);
}

// Encode (func_idx, block_idx) into a dense NodeId space for bridges.
// Layout: node = (func_idx << 16) | block_idx  (block_idx < 65536).
// High bit clear → block node (Issue #2110 hybrid: distinct from fn nodes).
[[nodiscard]] inline NodeId encode_block_node(std::uint16_t func_idx,
                                              std::uint16_t block_idx) noexcept {
    // bit31 is reserved for function nodes; a 16-bit func_idx >= 0x8000 used
    // to flip bit31 and alias is_fn_node (#6133).
    contract_assert((func_idx & 0x8000u) == 0);
    return (static_cast<NodeId>(func_idx) << ::aura::scale::kBits16) |
           static_cast<NodeId>(block_idx);
}

[[nodiscard]] inline std::pair<std::uint16_t, std::uint16_t> decode_block_node(NodeId id) noexcept {
    return {static_cast<std::uint16_t>(id >> ::aura::scale::kBits16),
            static_cast<std::uint16_t>(id & 0xFFFFu)};
}

// Issue #2110: function-level NodeId for hybrid cascade with string dep_graph_.
// Layout: high bit set, lower 31 bits = dense slot assigned by CompilerService.
// Dirty propagates along edges the same way as block nodes (callee → caller).
inline constexpr NodeId kFnNodeTag = 0x80000000u;

[[nodiscard]] inline NodeId encode_fn_node(std::uint32_t fn_slot) noexcept {
    contract_assert(fn_slot <= 0x7FFFFFFFu);
    return kFnNodeTag | static_cast<NodeId>(fn_slot);
}

[[nodiscard]] inline bool is_fn_node(NodeId id) noexcept {
    return (id & kFnNodeTag) != 0;
}

[[nodiscard]] inline std::uint32_t decode_fn_slot(NodeId id) noexcept {
    return static_cast<std::uint32_t>(id & 0x7FFFFFFFu);
}

// Issue #2187: block-level DepGraph edge targets (cross-define unique).
// Distinct from encode_block_node (IR bridge local (fi,bi) without
// caller identity). Layout:
//   bit31 = 0 (not fn node)
//   bit30 = 1 (block-dep tag)
//   bits[29:15] = caller_fn_slot (15 bits)
//   bits[14:8]  = func_idx within define (7 bits)
//   bits[7:0]   = block_idx (8 bits)
// Dirty propagates: encode_fn_node(callee) → encode_block_dep_node(caller,…)
// so cascade from a mutated callee marks only the call-site block.
inline constexpr NodeId kBlockDepTag = 0x40000000u;

[[nodiscard]] inline NodeId encode_block_dep_node(std::uint32_t caller_slot, std::uint16_t func_idx,
                                                  std::uint16_t block_idx) noexcept {
    contract_assert(caller_slot <= 0x7FFFu);
    contract_assert(func_idx <= 0x7Fu);
    contract_assert(block_idx <= 0xFFu);
    return kBlockDepTag | (static_cast<NodeId>(caller_slot) << 15) |
           (static_cast<NodeId>(func_idx) << 8) | static_cast<NodeId>(block_idx);
}

[[nodiscard]] inline bool is_block_dep_node(NodeId id) noexcept {
    return (id & kFnNodeTag) == 0 && (id & kBlockDepTag) != 0;
}

struct BlockDepDecode {
    std::uint32_t caller_slot = 0;
    std::uint16_t func_idx = 0;
    std::uint16_t block_idx = 0;
};

[[nodiscard]] inline BlockDepDecode decode_block_dep_node(NodeId id) noexcept {
    BlockDepDecode d;
    d.caller_slot = static_cast<std::uint32_t>((id >> 15) & 0x7FFFu);
    d.func_idx = static_cast<std::uint16_t>((id >> 8) & 0x7Fu);
    d.block_idx = static_cast<std::uint16_t>(id & 0xFFu);
    return d;
}

// Issue #3656: string `calls` empty is not "no callee" when the node
// graph still has encode_fn_node / block-dep edges for this slot
// (incoming callee→caller, outgoing as callee, or call-site block-dep).
// Production partial must treat that as an unknown cone. Pure — no
// metrics. Soft callers skip the consult.
[[nodiscard]] inline bool node_dep_has_fn_edges_for_slot(const DepGraph& node_dep,
                                                         std::uint32_t slot) noexcept {
    const auto fn = encode_fn_node(slot);
    if (const auto* deps = node_dep.dependents(fn); deps && !deps->empty())
        return true;
    for (const auto& [from, tos] : node_dep.adj) {
        if (!is_fn_node(from))
            continue;
        for (const auto t : tos) {
            if (t == fn)
                return true;
            if (is_block_dep_node(t) && decode_block_dep_node(t).caller_slot == slot)
                return true;
        }
    }
    return false;
}

// Issue #2191: AST NodeId cone for type partial ↔ IR cascade unify.
// Layout (distinct from fn / block-dep / local block encodings):
//   bit31 = 0, bit30 = 0, bit29 = 1 (kAstDepTag)
//   bits[28:0] = FlatAST NodeId
// Used so type-affected subtrees share a dirty cone with hybrid
// cascade (#2110/#2187) without colliding with encode_block_node.
inline constexpr NodeId kAstDepTag = 0x20000000u;
inline constexpr NodeId kNullAstNodeId = ~NodeId{0};
[[nodiscard]] inline bool is_present_ast_node(NodeId nid) noexcept {
    return nid != 0 && nid != kNullAstNodeId;
}

[[nodiscard]] inline NodeId encode_ast_dep_node(NodeId ast_nid) noexcept {
    contract_assert((ast_nid & 0xE0000000u) == 0);
    return kAstDepTag | ast_nid;
}

[[nodiscard]] inline bool is_ast_dep_node(NodeId id) noexcept {
    return (id & kFnNodeTag) == 0 && (id & kBlockDepTag) == 0 && (id & kAstDepTag) != 0;
}

[[nodiscard]] inline NodeId decode_ast_dep_node(NodeId id) noexcept {
    return id & 0x1FFFFFFFu;
}

// Last mirrored type cone (AST NodeIds, not encoded). Thread-local for
// tests / Agent dashboards after infer_flat_partial.
inline thread_local std::vector<NodeId> t_last_type_cone_ast{};
// Issue #4682 fix 1: AST-dep marks the last mirror added to g_global_dirty
// (not dirty before, not since persisted by a force_* path).
inline thread_local std::vector<NodeId> t_mirror_owned_deps{};
inline void disown_mirror_dep(NodeId dep) noexcept {
    auto& v = t_mirror_owned_deps;
    for (std::size_t i = 0; i < v.size(); ++i) {
        if (v[i] == dep) {
            v[i] = v.back();
            v.pop_back();
            return;
        }
    }
}

// Issue #3120: residual CastOp source AST / containing-block persist
// that survives mirror_type_affected_to_cascade's wipe of
// t_last_type_cone_ast. Production sweep notes leftover sites here;
// type txn remirrors them after the post-infer cone is installed.
// Soft / quiet: never written.
inline constexpr int kResidualCastopTypeTxnRemirrorIssue = 3120;
inline thread_local std::vector<NodeId> t_residual_castop_ast{};
inline thread_local std::vector<NodeId> t_residual_castop_blocks{};
// Issue #3347: C ABI remirror latches this when n>0 (cone was missing
// persist). infer_flat_partial clears after re-typecheck or empty-affected.
// Not set by remirror_persisted_residual_castops (post-infer keep-alive).
inline thread_local bool t_residual_castop_undermark_pending = false;

// Issue #4157: persist freshness epoch. A densify (#4155) or a
// store_define_v2 / per-fn partial store rebuilds the AST/IR content —
// persist NodeIds captured before the latest densify/store can alias
// recycled Ids in a rebuilt source_to_ir_map (the #4155 false-positive
// shape: #3618 fail-closes an attribution FAILURE, not a stale-alias
// SUCCESS). note_residual_castop_sites stamps the current content epoch
// on every non-empty re-observe; the #3986 Shape-flip fail-closed in
// service keeps Shape prefer-partial only when the persist is FRESH
// (write epoch == content epoch). Production/Full callers only — Soft /
// Off never consult the flip gate.
inline constexpr int kResidualCastopFreshPersistIssue = 4157;
inline thread_local std::uint64_t t_residual_castop_content_epoch{0};
inline thread_local std::uint64_t t_residual_castop_write_epoch{0};

inline void bump_residual_castop_persist_content_epoch() noexcept {
    ++t_residual_castop_content_epoch;
}

[[nodiscard]] inline bool residual_castop_persist_fresh() noexcept {
    return t_residual_castop_write_epoch == t_residual_castop_content_epoch;
}

[[nodiscard]] inline bool residual_castop_persist_active() noexcept {
    using aura::compiler::typed_audit::AuditStrategy;
    using aura::compiler::typed_audit::get_strategy;
    using aura::compiler::typed_audit::production_defaults_active;
    return production_defaults_active() || get_strategy() == AuditStrategy::Full;
}

inline void note_residual_id(std::vector<NodeId>& dst, NodeId id) noexcept {
    if (id == 0)
        return;
    for (NodeId x : dst) {
        if (x == id)
            return;
    }
    dst.push_back(id);
}

inline void note_residual_castop_sites(std::span<const NodeId> ast,
                                       std::span<const NodeId> blocks) noexcept {
    if (!residual_castop_persist_active())
        return;
    if (ast.empty() && blocks.empty())
        return;
    for (NodeId id : ast)
        note_residual_id(t_residual_castop_ast, id);
    for (NodeId id : blocks)
        note_residual_id(t_residual_castop_blocks, id);
    // #4157: re-observing live sites (even all-duplicates) re-proves
    // freshness — stamp the current content epoch.
    t_residual_castop_write_epoch = t_residual_castop_content_epoch;
}

inline void reset_residual_castop_persist_for_test() noexcept {
    t_residual_castop_ast.clear();
    t_residual_castop_blocks.clear();
    t_residual_castop_undermark_pending = false;
    // #4157: re-zero the freshness epochs so members start hermetic.
    t_residual_castop_content_epoch = 0;
    t_residual_castop_write_epoch = 0;
}

[[nodiscard]] inline std::size_t residual_castop_persist_size() noexcept {
    return t_residual_castop_ast.size() + t_residual_castop_blocks.size();
}

[[nodiscard]] inline std::span<const NodeId> residual_castop_persist_ast() noexcept {
    return t_residual_castop_ast;
}
[[nodiscard]] inline std::span<const NodeId> residual_castop_persist_blocks() noexcept {
    return t_residual_castop_blocks;
}

[[nodiscard]] inline const std::vector<NodeId>& last_type_cone_ast() noexcept {
    return t_last_type_cone_ast;
}

// Issue #2556: soft size of the hybrid type∪IR dirty cone for DCE Agents.
// |last type AST cone| + non-AST dirty nodes (fn/block encodings). Zero
// allocation; empty → 0 so DeadCoercionPass takes full-scan or soft-empty path.
[[nodiscard]] inline std::size_t type_ir_union_cone_size() noexcept {
    std::size_t ir_n = 0;
    {
        const std::scoped_lock<std::mutex> lock(g_pipeline_cascade_mtx);
        for (NodeId d : g_global_dirty.dirty_nodes()) {
            if (!is_ast_dep_node(d))
                ++ir_n;
        }
    }
    return t_last_type_cone_ast.size() + ir_n;
}

// Issue #2556: true when type∪IR cone has any mark (partial DCE eligible).
[[nodiscard]] inline bool type_ir_union_cone_nonempty() noexcept {
    if (!t_last_type_cone_ast.empty())
        return true;
    const std::scoped_lock<std::mutex> lock(g_pipeline_cascade_mtx);
    return !g_global_dirty.dirty_nodes().empty();
}

[[nodiscard]] inline double type_ir_cone_union_size_avg() noexcept {
    const auto n = type_ir_cone_union_samples.load(std::memory_order_relaxed);
    if (n == 0)
        return 0.0;
    return static_cast<double>(type_ir_cone_union_size_sum.load(std::memory_order_relaxed)) /
           static_cast<double>(n);
}

// Pull cascade / global-dirty AST dep nodes into out (decoded NodeIds).
// Used to seed infer_flat_partial when IR cascade marked AST-linked dirty.
inline void pull_cascade_ast_dirty_into(std::vector<NodeId>& out) {
    // Issue #4682 fix 1: tagged AST-dep ids live in the sparse set; skip
    // the dense scan of dirty_nodes() (same ids, no vector copy).
    {
        const std::scoped_lock<std::mutex> lock(g_pipeline_cascade_mtx);
        for (NodeId d : g_global_dirty.sparse) {
            if (is_ast_dep_node(d))
                out.push_back(decode_ast_dep_node(d));
        }
    }
    // Also scan pending pipeline cascade roots not yet flushed.
    for (NodeId r : t_pipeline_cascade_roots()) {
        if (is_ast_dep_node(r))
            out.push_back(decode_ast_dep_node(r));
    }
}

// Issue #2191 / #2516: after infer_flat_partial re-infer (phase 3 of the
// dirty txn), mirror the post-infer type cone into the pipeline DepGraph
// cascade so DirtyAware / partial re-lower see type ∪ IR authority.
// Must run AFTER invalidate_type_dep + re-infer re-record (#2516 AC3);
// empty span → zero cost (AC4).
// Returns number of distinct AST nodes mirrored.
inline std::size_t mirror_type_affected_to_cascade(std::span<const NodeId> affected_ast) {
    const std::scoped_lock<std::mutex> lock(g_pipeline_cascade_mtx);
    // Issue #4682 fix 1: the previous cone's AST-dep marks were set only so
    // the pipeline / reverse pull of THAT mutation saw them. Nothing ever
    // cleared them, so every later infer_flat_partial pulled the cone of
    // every earlier rebind (affected grew with rebind count). Drop the marks
    // this mirror added last time (only ones that were not already dirty and
    // were not re-forced durable since).
    if (!t_mirror_owned_deps.empty()) {
        // The pending pipeline roots this mirror noted are dropped too when
        // no pass pipeline flushed them (else they pile up per rebind).
        std::unordered_set<NodeId> owned(t_mirror_owned_deps.begin(), t_mirror_owned_deps.end());
        for (NodeId dep : t_mirror_owned_deps)
            g_global_dirty.sparse.erase(dep);
        std::erase_if(t_pipeline_cascade_roots(), [&](NodeId r) { return owned.contains(r); });
    }
    t_mirror_owned_deps.clear();
    t_last_type_cone_ast.clear();
    if (affected_ast.empty()) {
        // Still sample union size so avg tracks quiet windows.
        std::size_t ir_n = 0;
        for (NodeId d : g_global_dirty.dirty_nodes()) {
            if (!is_ast_dep_node(d))
                ++ir_n;
        }
        type_ir_cone_union_size_sum.fetch_add(ir_n, std::memory_order_relaxed);
        type_ir_cone_union_samples.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    std::unordered_set<NodeId> seen;
    seen.reserve(affected_ast.size() * 2);
    t_last_type_cone_ast.reserve(affected_ast.size());
    std::size_t mirrored = 0;
    for (NodeId nid : affected_ast) {
        if (!is_present_ast_node(nid))
            continue; // absent / NULL_NODE
        if (!seen.insert(nid).second)
            continue;
        t_last_type_cone_ast.push_back(nid);
        const NodeId dep = encode_ast_dep_node(nid);
        note_pipeline_cascade_root(dep);
        // Immediate mark so reverse pull + DirtySet queries see the cone
        // even before flush_pipeline_cascade_roots (pass_manager entry).
        if (!g_global_dirty.is_dirty(dep) && DirtySet::uses_sparse(dep))
            t_mirror_owned_deps.push_back(dep);
        g_global_dirty.mark(dep);
        ++mirrored;
    }
    if (mirrored)
        type_dirty_cone_mirrored_total.fetch_add(mirrored, std::memory_order_relaxed);

    // Union size = |type AST cone| + |non-AST dirty in global DirtySet|
    // (fn / block-dep / local block encodings from #2110/#2187).
    std::size_t ir_n = 0;
    for (NodeId d : g_global_dirty.dirty_nodes()) {
        if (!is_ast_dep_node(d))
            ++ir_n;
    }
    const std::size_t union_sz = mirrored + ir_n;
    type_ir_cone_union_size_sum.fetch_add(union_sz, std::memory_order_relaxed);
    type_ir_cone_union_samples.fetch_add(1, std::memory_order_relaxed);
    return mirrored;
}

// Issue #3045 / #3236 / #3317: force exhaustiveness match sites (and,
// from #3236, their arm children) into the type∪IR dirty cone. Called
// when Agent under-marked a Variant / constructor / match-arm so the
// containing match never entered affected. Empty span → zero extra
// (Quiet / AC3). evaluator_typecheck + mutate_type_gate Hard +
// outermost persist (#3317 recheck_all_live_adt_exhaust_before_proof)
// still reject if the recheck stays non-exhaustive (Production / Full).
inline std::size_t force_adt_exhaust_sites_into_cone(std::span<const NodeId> match_sites) {
    if (match_sites.empty())
        return 0; // Quiet: no ADT touch → zero extra beyond existing dirty
    std::size_t n = 0;
    for (NodeId nid : match_sites) {
        if (!is_present_ast_node(nid))
            continue;
        // Cascade root for this pass only. Do not persist on
        // g_global_dirty — the next mutate's pull_cascade_ast_dirty_into
        // would treat a reused NodeId as still-dirty (unbound-var after
        // rebind). End-of-infer mirror_type_affected_to_cascade marks
        // the live affected cone.
        note_pipeline_cascade_root(encode_ast_dep_node(nid));
        ++n;
    }
    if (n)
        adt_exhaust_undermark_force_total.fetch_add(n, std::memory_order_relaxed);
    return n;
}

// Issue #3358: cone expansion of 1. Force the enclosing parent
// (Match / Variant) into the type∪IR dirty cone so ReplaceType of a
// constructor cannot skip exhaustiveness. parent==0 → 0 extra (Quiet).
// Reuses force_adt_exhaust_sites_into_cone (no new process-wide lock).
inline std::size_t expand_adt_enclosing_parent_into_cone(NodeId parent) {
    if (!is_present_ast_node(parent))
        return 0;
    NodeId one = parent;
    return force_adt_exhaust_sites_into_cone(std::span<const NodeId>(&one, 1));
}

// Issue #3065: after DeadCoercion elim (AST identity / IR CastOp) persist
// the eliminated NodeIds into the type∪IR dirty cone so a remutate of the
// same site re-enters typecheck (AC1). Unions into last_type_cone_ast —
// does not wipe a post-infer cone (unlike a bare
// mirror_type_affected_to_cascade of only the elim span). Soft / quiet
// (empty span, or neither production nor Full) → 0 extra, no new bits
// (AC2). Samples type_ir_union_cone metrics so the enlarged cone is
// visible (AC3).
inline std::size_t force_dead_coercion_elim_into_cone(std::span<const NodeId> elim_ast) {
    if (elim_ast.empty())
        return 0; // Quiet: no elim → zero extra
    const std::scoped_lock<std::mutex> lock(g_pipeline_cascade_mtx);
    using aura::compiler::typed_audit::AuditStrategy;
    using aura::compiler::typed_audit::get_strategy;
    using aura::compiler::typed_audit::production_defaults_active;
    if (!production_defaults_active() && get_strategy() != AuditStrategy::Full)
        return 0; // Soft: observe-only, no permanent dirty bits
    std::unordered_set<NodeId> seen(t_last_type_cone_ast.begin(), t_last_type_cone_ast.end());
    std::size_t added = 0;
    for (NodeId nid : elim_ast) {
        if (!is_present_ast_node(nid))
            continue;
        if (!seen.insert(nid).second)
            continue;
        t_last_type_cone_ast.push_back(nid);
        const NodeId dep = encode_ast_dep_node(nid);
        note_pipeline_cascade_root(dep);
        g_global_dirty.mark(dep);
        disown_mirror_dep(dep); // Issue #4682 fix 1: persisted mark stays
        ++added;
    }
    if (added == 0)
        return 0;
    type_dirty_cone_mirrored_total.fetch_add(added, std::memory_order_relaxed);
    dead_coercion_elim_cone_force_total.fetch_add(added, std::memory_order_relaxed);
    std::size_t ir_n = 0;
    for (NodeId d : g_global_dirty.dirty_nodes()) {
        if (!is_ast_dep_node(d))
            ++ir_n;
    }
    type_ir_cone_union_size_sum.fetch_add(t_last_type_cone_ast.size() + ir_n,
                                          std::memory_order_relaxed);
    type_ir_cone_union_samples.fetch_add(1, std::memory_order_relaxed);
    return added;
}

// Issue #3065: residual CastOp with no source_ast_node_id — persist the
// containing IR block encodings so type_ir_union_cone_nonempty is true
// for the next remutate (same dirty-column path as a type change).
// Soft / empty → 0.
inline std::size_t force_residual_castop_blocks_into_cone(std::span<const NodeId> encoded_blocks) {
    if (encoded_blocks.empty())
        return 0;
    const std::scoped_lock<std::mutex> lock(g_pipeline_cascade_mtx);
    using aura::compiler::typed_audit::AuditStrategy;
    using aura::compiler::typed_audit::get_strategy;
    using aura::compiler::typed_audit::production_defaults_active;
    if (!production_defaults_active() && get_strategy() != AuditStrategy::Full)
        return 0;
    std::size_t n = 0;
    for (NodeId enc : encoded_blocks) {
        if (enc == 0)
            continue;
        g_global_dirty.mark(enc);
        note_pipeline_cascade_root(enc);
        ++n;
    }
    if (n == 0)
        return 0;
    dead_coercion_elim_cone_force_total.fetch_add(n, std::memory_order_relaxed);
    std::size_t ir_n = 0;
    for (NodeId d : g_global_dirty.dirty_nodes()) {
        if (!is_ast_dep_node(d))
            ++ir_n;
    }
    type_ir_cone_union_size_sum.fetch_add(t_last_type_cone_ast.size() + ir_n,
                                          std::memory_order_relaxed);
    type_ir_cone_union_samples.fetch_add(1, std::memory_order_relaxed);
    return n;
}

// Issue #4154: durability probe for the persisted residual sites. True
// when at least one site is still durably marked in the global dirty set
// (AST dep mark or IR block mark) — i.e. the type∪IR union cone still
// reaches those sites, so the next remutate re-enters typecheck.
[[nodiscard]] inline bool residual_persist_sites_durable() noexcept {
    const std::scoped_lock<std::mutex> lock(g_pipeline_cascade_mtx);
    for (NodeId nid : t_residual_castop_ast) {
        if (is_present_ast_node(nid) && g_global_dirty.is_dirty(encode_ast_dep_node(nid)))
            return true;
    }
    for (NodeId enc : t_residual_castop_blocks) {
        if (enc != 0 && g_global_dirty.is_dirty(enc))
            return true;
    }
    return false;
}

// Issue #3120: after type-txn wipe of last_type_cone_ast, re-union
// persisted residual CastOp source AST / containing blocks so a
// previously cone-skipped site re-enters type∪IR (or forces full).
// Soft / empty persist → 0 extra. Reuses #3065 force_* (no new keys).
inline std::size_t remirror_persisted_residual_castops() noexcept {
    if (!residual_castop_persist_active())
        return 0;
    if (t_residual_castop_ast.empty() && t_residual_castop_blocks.empty())
        return 0;
    const auto n_ast = force_dead_coercion_elim_into_cone(t_residual_castop_ast);
    const auto n_blk = force_residual_castop_blocks_into_cone(t_residual_castop_blocks);
    // Issue #4154: nonempty persist span + added==0 (seen-set short-circuit
    // after a SOA columnar dirty rebuild / IR-only CastOp site without a
    // durable AST/column mark) can leave the type∪IR union cone still empty
    // for those sites — incremental typecheck skips while IR still executes
    // the prior lowering (miss stamp → miss revalidate, #3065/#3120
    // residual). Latch the existing #3031 pending_full_solve readiness face
    // (no new model): commit / typed-entry refuse until a successful
    // remirror or full re-infer (drain SOLVED clears via note(0)). Benign
    // keep-alive stays latch-free — a site whose dep/block mark survives
    // reports durable above (#3347 AC3); Soft / Off never reaches here (the
    // persist gate above returns 0, no permanent bits).
    if (n_ast + n_blk == 0 && !residual_persist_sites_durable()) {
        aura::compiler::typed_audit::note_pending_full_solve_residual(
            t_residual_castop_ast.size() + t_residual_castop_blocks.size(),
            /*hard=*/true);
    }
    return n_ast + n_blk;
}

// Issue #3228: residual CastOp persist + empty type∪IR cone (columnar /
// SoA under-mark after DeadCoercion). Production remirrors persist so
// the next mutate re-typechecks; Soft / empty persist → 0 extra.
// Reuses #3065/#3120 force_* (no new query key).
inline constexpr int kResidualCastopUndermarkConeIssue = 3228;
// Issue #3347: single-boundary / lockless commit_readiness + grant must
// remirror (via C ABI) before auto_partial / empty_cs / type authority.
inline constexpr int kResidualCastopReadinessUndermarkIssue = 3347;
// Issue #3349: re-union persist into type∪IR before partial-relower
// impact_ub (decision-time cone lag after #3120 / #3228).
inline constexpr int kDeadCoercionPersistBeforePartialIssue = 3349;
inline std::size_t force_residual_castop_undermark_into_cone() noexcept {
    return remirror_persisted_residual_castops();
}

// Issue #3102 AC1: truncate the last type cone to a previously-captured
// entry size. Pops the trailing entries that were appended during the
// mutation boundary (the #3065 persistence path). Returns the entries
// truncated (0 when the cone already smaller than the bound — defensive).
// Soft/Quiet: caller may pass zero (no-op when cone already empty).
inline std::size_t truncate_type_cone_to_size(std::size_t entry_size) noexcept {
    if (t_last_type_cone_ast.size() <= entry_size)
        return 0;
    const auto removed = t_last_type_cone_ast.size() - entry_size;
    t_last_type_cone_ast.resize(entry_size);
    return removed;
}

// Issue #3102 AC3: DeadCoercion decision invalidate gen. Monotonic counter
// bumped on the abort path when coerced nodes were force-dirtied.
// DeadCoercionPass consults at run() — if the gen has changed since
// last_run_gen_, the pass forces a full-scan (drops stale IR CastOp
// decisions keyed off the pre-abort type view). Quiet → no bumps.
inline std::atomic<std::uint64_t> g_dead_coercion_decision_invalidate_gen{0};
inline std::atomic<std::uint64_t> g_dead_coercion_decision_invalidate_total{0};

inline void bump_dead_coercion_decision_invalidate() noexcept {
    g_dead_coercion_decision_invalidate_gen.fetch_add(1, std::memory_order_relaxed);
    g_dead_coercion_decision_invalidate_total.fetch_add(1, std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t dead_coercion_decision_invalidate_gen() noexcept {
    return g_dead_coercion_decision_invalidate_gen.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t dead_coercion_decision_invalidate_total() noexcept {
    return g_dead_coercion_decision_invalidate_total.load(std::memory_order_relaxed);
}

inline void reset_dead_coercion_decision_invalidate_for_test() noexcept {
    g_dead_coercion_decision_invalidate_gen.store(0, std::memory_order_relaxed);
    g_dead_coercion_decision_invalidate_total.store(0, std::memory_order_relaxed);
}

// Issue #3347: latch when the C ABI remirror added persist nodes (cone
// was under-marked). Bumps decision invalidate so success-path readiness
// cannot consult stale DeadCoercion decisions. added==0 → no-op.
inline void note_residual_castop_undermark_pending(std::size_t added) noexcept {
    if (added == 0)
        return;
    t_residual_castop_undermark_pending = true;
    bump_dead_coercion_decision_invalidate();
}
inline void clear_residual_castop_undermark_pending() noexcept {
    t_residual_castop_undermark_pending = false;
}
[[nodiscard]] inline bool residual_castop_undermark_pending() noexcept {
    return t_residual_castop_undermark_pending;
}

// Issue #4155: Phase-5 Moving densify success relocates FlatAST NodeIds
// (same #3985 production/Full invalidation surface). Persisted residual
// CastOp AST / block NodeIds captured pre-densify can alias recycled Ids
// once a later store_define_v2 rebuilds source_to_ir_map, so
// mark_entry_from_dead_coercion_persist_ would false-attribute the WRONG
// block while the real type-changed CastOp site stays clean (#3618
// fail-closes only when attribution FAILS — a false-positive bypasses it).
// No densify
// NodeId map reaches this surface, so drop the stale persist instead of
// remapping, and bump the #3102 decision-invalidate gen so
// DeadCoercionPass full-scans instead of consulting decisions keyed off
// the pre-densify type view. Empty persist: no-op (no bump). Soft / Off
// never reach the densify call site (service gates production/Full first).
inline constexpr int kResidualCastopDensifyClearIssue = 4155;
inline void reset_residual_castop_persist_after_densify() noexcept {
    if (t_residual_castop_ast.empty() && t_residual_castop_blocks.empty())
        return;
    t_residual_castop_ast.clear();
    t_residual_castop_blocks.clear();
    bump_dead_coercion_decision_invalidate();
    // #4157: the densify is itself a content epoch — a persist write
    // stamped before it must not read as fresh for the next Shape-flip
    // consult.
    bump_residual_castop_persist_content_epoch();
}

// Sync multi-function block dirty matrix [func][block] into DirtySet.
inline void sync_from_block_dirty_matrix(DirtySet& dest,
                                         const std::vector<std::vector<std::uint8_t>>& per_func) {
    dirty_sync_from_ir_total.fetch_add(1, std::memory_order_relaxed);
    for (std::size_t fi = 0; fi < per_func.size(); ++fi) {
        const auto& fb = per_func[fi];
        contract_assert(fi <= 0x7FFFu && fb.size() <= 0x10000u);
        for (std::size_t bi = 0; bi < fb.size(); ++bi) {
            if (fb[bi])
                dest.mark(encode_block_node(static_cast<std::uint16_t>(fi),
                                            static_cast<std::uint16_t>(bi)));
        }
    }
}

inline void push_to_block_dirty_matrix(const DirtySet& src,
                                       std::vector<std::vector<std::uint8_t>>& per_func) {
    dirty_push_to_ir_total.fetch_add(1, std::memory_order_relaxed);
    for (std::size_t fi = 0; fi < per_func.size(); ++fi) {
        auto& fb = per_func[fi];
        contract_assert(fi <= 0x7FFFu && fb.size() <= 0x10000u);
        for (std::size_t bi = 0; bi < fb.size(); ++bi) {
            if (src.is_dirty(encode_block_node(static_cast<std::uint16_t>(fi),
                                               static_cast<std::uint16_t>(bi))))
                fb[bi] = 1;
        }
    }
}


// Issue #2247: pure parity primitives. Both helpers are pure — no
// metrics bump, no side effects beyond the graphs passed in.
//
// graphs_consistent: returns true when every string-graph edge
// (callee → caller via dep_graph_[callee].called_by) has a
// corresponding NodeId edge (encode_fn_node(callee_slot) →
// encode_fn_node(caller_slot)) in node_dep. Compares edge counts
// + per-fn dependent sets.
//
// Issue #3657: Production/Full treats an unslotted string edge as a
// parity miss (return false) so partial peel cannot ignore a never-
// mirrored cross-fn edge. Soft/Off keep the historical `continue`
// (never mirrored; not a parity violation) — zero extra. Rebuild still
// skips unslotted names (string graph remains authority; occupy slot
// via record_dependency / ensure_dep_fn_slot_ before remirror).
//
// name_to_slot maps string names → fn slots (CompilerService maintains
// this via dep_name_to_slot_; passed in here as a const ref so we
// don't need a back-pointer into CompilerService).
//
// FunctionDepEntry mirrors CompilerService::DepEntry for pure helpers
// (called_by is the reverse edge used by cascade / parity). Template
// helpers below accept any Entry with a called_by vector so service
// DepEntry and this test-side type both work.
struct FunctionDepEntry {
    std::vector<std::string> calls;
    std::vector<std::string> called_by;
};

template <typename Entry>
[[nodiscard]] inline bool graphs_consistent(
    const std::unordered_map<std::string, Entry, aura::core::TransparentStringHash,
                             std::equal_to<>>& string_dep,
    const DepGraph& node_dep,
    const std::unordered_map<std::string, std::uint32_t, aura::core::TransparentStringHash,
                             std::equal_to<>>& name_to_slot) noexcept {
    // For each string-graph callee→caller edge, check corresponding
    // NodeId edge exists. If any missing, return false.
    // Issue #3657: Production/Full — unslotted string edge is
    // inconsistent (not "never mirrored, skip"). Soft/Off: continue.
    const bool hard_unslotted = aura::compiler::typed_audit::production_defaults_active() ||
                                aura::compiler::typed_audit::get_strategy() ==
                                    aura::compiler::typed_audit::AuditStrategy::Full;
    for (const auto& [callee, entry] : string_dep) {
        const auto callee_it = name_to_slot.find(callee);
        if (callee_it == name_to_slot.end()) {
            if (hard_unslotted && !entry.called_by.empty())
                return false; // Issue #3657: production unslotted string edge
            continue;         // never mirrored; not a parity violation (Soft)
        }
        const auto fn_from = encode_fn_node(callee_it->second);
        for (const auto& caller : entry.called_by) {
            const auto caller_it = name_to_slot.find(caller);
            if (caller_it == name_to_slot.end()) {
                if (hard_unslotted)
                    return false; // Issue #3657: production unslotted caller
                continue;         // never mirrored; not a parity violation (Soft)
            }
            const auto fn_to = encode_fn_node(caller_it->second);
            const auto* deps = node_dep.dependents(fn_from);
            if (!deps)
                return false;
            bool found = false;
            for (const auto& n : *deps) {
                if (n == fn_to) {
                    found = true;
                    break;
                }
            }
            if (!found)
                return false;
        }
    }
    return true;
}

// Rebuild NodeId-graph from string-graph. Clears node_dep.adj and
// re-populates from string-graph via encode_fn_node mapping. Pure
// (no metrics). Caller bumps the dual_dep_graph_parity_fail_total
// metric after this returns (so tests can verify the metric path).
template <typename Entry>
inline void rebuild_node_dep_graph_from_string(
    DepGraph& node_dep,
    const std::unordered_map<std::string, Entry, aura::core::TransparentStringHash,
                             std::equal_to<>>& string_dep,
    const std::unordered_map<std::string, std::uint32_t, aura::core::TransparentStringHash,
                             std::equal_to<>>& name_to_slot) noexcept {
    node_dep.adj.clear();
    for (const auto& [callee, entry] : string_dep) {
        const auto callee_it = name_to_slot.find(callee);
        if (callee_it == name_to_slot.end())
            continue;
        const auto fn_from = encode_fn_node(callee_it->second);
        for (const auto& caller : entry.called_by) {
            const auto caller_it = name_to_slot.find(caller);
            if (caller_it == name_to_slot.end())
                continue;
            const auto fn_to = encode_fn_node(caller_it->second);
            node_dep.add_edge(fn_from, fn_to);
        }
    }
}

// Issue #2247: parity check counter (process-atomic; mirrors the
// per-CompilerMetrics counter in observability_metrics.h). Useful for
// pure unit tests that don't have a CompilerService instance.
inline std::atomic<std::uint64_t>& g_dual_dep_graph_parity_check_total_atomic() noexcept {
    static std::atomic<std::uint64_t> v{0};
    return v;
}

inline std::atomic<std::uint64_t>& g_dual_dep_graph_parity_fail_total_atomic() noexcept {
    static std::atomic<std::uint64_t> v{0};
    return v;
}

// File-scope Strict toggle (mirrors g_source_to_ir_strict from #2244).
// When set: ensure_dual_dep_graph_parity forces NodeId rebuild on
// mismatch + marks all callers dirty. When 0 (default / unit-test):
// rebuild optional, no hard force.
inline std::atomic<std::uint8_t>& g_dual_dep_graph_strict_atomic() noexcept {
    static std::atomic<std::uint8_t> v{0};
    return v;
}

inline void set_dual_dep_graph_strict(int strict_mode) noexcept {
    g_dual_dep_graph_strict_atomic().store(strict_mode != 0 ? 1 : 0, std::memory_order_relaxed);
}

inline bool dual_dep_graph_strict_enabled() noexcept {
    return g_dual_dep_graph_strict_atomic().load(std::memory_order_relaxed) != 0;
}

// Issue #3187: production fail-closed default. When production_defaults_active
// is on (or get_strategy() == AuditStrategy::Full), the Strict dual-dep-graph
// fail-closed path fires by default — no need to call set_dual_dep_graph_strict
// explicitly. Soft / Off stays zero-cost (strict/production both false).
// Closes the residual dual-graph fork window under lockless batch / cross-
// fiber record_dependency: production now walks ALL callers in dep_graph_
// (set-deduped) under the same dep_graph_mtx_ exclusive window as the
// rebuild, force-dirties them, and bumps parity_fail — same surface as
// Issue #3165 Strict but enabled by production_defaults_active() too.
// No new metric key (reuses dual_dep_graph_parity_fail_total).
// No second proof model: rebuild_node_dep_graph_from_string remains the
// SSOT rebuild primitive (#2247 AC2).
inline bool dual_dep_graph_strict_or_production() noexcept {
    // Issue #3187: production fail-closed default. Short-circuit on the
    // explicit-Strict toggle first so Soft/Off skips the production
    // check (zero extra cost on quiet windows — only a single relaxed
    // atomic load of g_dual_dep_graph_strict_atomic()).
    if (dual_dep_graph_strict_enabled())
        return true;
    using aura::compiler::typed_audit::AuditStrategy;
    using aura::compiler::typed_audit::get_strategy;
    using aura::compiler::typed_audit::production_defaults_active;
    return production_defaults_active() || get_strategy() == AuditStrategy::Full;
}

} // namespace aura::compiler::dirty

extern "C" std::uint64_t aura_dual_dep_graph_parity_check_v_read() noexcept {
    return aura::compiler::dirty::g_dual_dep_graph_parity_check_total_atomic().load(
        std::memory_order_relaxed);
}

extern "C" std::uint64_t aura_dual_dep_graph_parity_fail_v_read() noexcept {
    return aura::compiler::dirty::g_dual_dep_graph_parity_fail_total_atomic().load(
        std::memory_order_relaxed);
}

extern "C" void aura_set_dual_dep_graph_strict(int strict_mode) noexcept {
    aura::compiler::dirty::set_dual_dep_graph_strict(strict_mode);
}

extern "C" void aura_test_set_dual_dep_graph_strict(int v) noexcept {
    aura::compiler::dirty::set_dual_dep_graph_strict(v);
}

// Issue #3347: C ABI for commit_readiness_live_policy / grant (header
// stays TypeChecker- and dirty-module-free). Remirror then latch pending
// when nodes were added; bump decision invalidate so stale DeadCoercion
// decisions cannot be consulted after a readiness grant. Soft / empty
// persist → 0 extra (force returns 0, no latch). Weak stub in
// test_concurrent_stubs.cpp for light-link binaries.
extern "C" std::size_t aura_force_residual_castop_undermark_into_cone() noexcept {
    const auto n = aura::compiler::dirty::force_residual_castop_undermark_into_cone();
    aura::compiler::dirty::note_residual_castop_undermark_pending(n);
    return n;
}

extern "C" int aura_residual_castop_undermark_pending() noexcept {
    return aura::compiler::dirty::residual_castop_undermark_pending() ? 1 : 0;
}

extern "C" void aura_reset_residual_castop_persist_for_test() noexcept {
    aura::compiler::dirty::reset_residual_castop_persist_for_test();
}
