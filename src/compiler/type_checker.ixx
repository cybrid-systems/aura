module;
#include "core/scale_constants.hh"
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include "core/transparent_string_hash.hh" // C++20 heterogeneous-lookup hash for std::unordered_map<std::string, V>
#include "compiler/observability_metrics.h" // Issue #2262: g_partial_cs_* atomics
#include "compiler/typed_mutation_audit.h" // Issue #2277: TypedMutationAuditCounters delta_timeout_*

#include "core/runtime_config.hh"
export module aura.compiler.type_checker;

import std;
import aura.core.consts; // module-owned numeric constants (#901/#905)
import aura.core;
import aura.core.type;
import aura.diag;
import aura.compiler.coercion_map;

namespace aura::compiler {

export class TypeSink;

// Issue #2262: process-wide partial-CS import counters (module-owned).
// Must live in this module: infer_flat_partial bumps them from purview
// and Clang attaches @aura.compiler.type_checker linkage. Consumers
// import this module (or use TypeChecker::partial_cs_import_*()).
export inline std::atomic<std::uint64_t> g_partial_cs_import_total{0};
export inline std::atomic<std::uint64_t> g_partial_cs_import_skip_total{0};
// Issue #2320: process-wide type_dep_graph prune observability (prune walks).
export inline std::atomic<std::uint64_t> g_type_dep_graph_prune_total{0};
export inline std::atomic<std::uint64_t> g_type_dep_graph_entries_dropped{0};
// Issue #5533: names bound from declared_sigs_ into a fresh engine.
// A shared-base hit does not increment. N engines over one sig map
// bind N names once.
export inline std::atomic<std::uint64_t> g_declared_sig_binds{0};
export inline std::uint64_t declared_sig_bind_count() noexcept {
    return g_declared_sig_binds.load(std::memory_order_relaxed);
}
export inline void reset_declared_sig_bind_count() noexcept {
    g_declared_sig_binds.store(0, std::memory_order_relaxed);
}

// Issue #5533: primitives plus declared signatures, snapshotted once
// per sig-map generation and installed with TypeEnv::set_base.
export struct DeclaredSigBase {
    std::shared_ptr<const void> base;
    const void* map = nullptr;
    std::size_t n = 0;
    std::uint32_t gen = 0;
};

// P0-3 (#5662): remaps scratch TypeIds produced by one inference scope
// to global registry ids. Only reachable ids are interned; unresolved
// vars become global residual vars, counted separately.
export class TypeSink {
public:
    TypeSink(aura::core::TypeRegistry& base, aura::core::TypeRegistry& overlay, bool enabled);
    void set_normalizer(std::function<aura::core::TypeId(aura::core::TypeId)> normalizer);
    aura::core::TypeId map(aura::core::TypeId type_id);
    aura::core::TypeId map_var_identity(aura::core::TypeId type_id);
    std::uint32_t map_index(std::uint32_t index);
    // For CS roots stored as raw var indices: global ids stay, a
    // mapped residual stays, and a solved/unknown scratch var is dropped.
    std::optional<std::uint32_t> map_var_index(std::uint32_t index);
    void rewrite_flat(aura::ast::FlatAST& flat);
    void clear_flat(aura::ast::FlatAST& flat);
    void rewrite_coercions(CoercionMap& map);
    [[nodiscard]] std::uint64_t residual_vars() const noexcept { return residual_vars_; }
    [[nodiscard]] std::uint64_t mapped_total() const noexcept { return mapped_total_; }
    [[nodiscard]] std::uint64_t depth_cap_total() const noexcept { return depth_cap_total_; }

private:
    aura::core::TypeId map_impl(aura::core::TypeId type_id, std::uint32_t depth);
    aura::core::TypeId canonical_bound(std::uint32_t depth);
    aura::core::TypeRegistry& base_;
    aura::core::TypeRegistry& overlay_;
    bool enabled_;
    std::function<aura::core::TypeId(aura::core::TypeId)> normalizer_;
    std::unordered_map<std::uint32_t, aura::core::TypeId> memo_;
    struct BoundVar {
        std::uint32_t scratch = 0;
        aura::core::TypeId global{};
    };
    std::vector<BoundVar> bound_;
    std::vector<aura::core::TypeId> canonical_;
    std::uint64_t residual_vars_ = 0;
    std::uint64_t mapped_total_ = 0;
    std::uint64_t depth_cap_total_ = 0;
};

// P0-3 scope: owns one overlay registry for an InferenceEngine run and
// commits every escaped TypeId through the sink before reclaiming it.
export class TypeScratchScope {
public:
    TypeScratchScope(aura::core::TypeRegistry& base, aura::ast::FlatAST& flat,
                     bool enable_partial_scratch = false);
    ~TypeScratchScope();
    TypeScratchScope(const TypeScratchScope&) = delete;
    TypeScratchScope& operator=(const TypeScratchScope&) = delete;
    aura::core::TypeRegistry& types();
    TypeSink& sink();
    [[nodiscard]] bool active() const noexcept { return active_; }
    void commit();
    void abandon();

private:
    aura::core::TypeRegistry* base_;
    aura::ast::FlatAST* flat_;
    std::unique_ptr<aura::core::TypeRegistry> overlay_;
    std::unique_ptr<TypeSink> sink_;
    aura::core::Checkpoint empty_cp_{};
    bool active_ = false;
    bool committed_ = false;
};
// Issue #2355: epoch-stale edge drops (set_cache_epoch advance).
export inline std::atomic<std::uint64_t> g_type_dep_graph_stale_drop_total{0};
// Issue #2355: per-bucket cap evictions (generational compact).
export inline std::atomic<std::uint64_t> g_type_dep_graph_cap_evict_total{0};
// Issue #2355: dirty NodeId invalidation removals.
export inline std::atomic<std::uint64_t> g_type_dep_graph_invalidate_total{0};

// Issue #3044: exhaustive bidirectional synthesize/check coverage.
// Missing NodeTag must not silently become Dynamic under Production.
// Quiet covered path: no extra load (gate lives in synthesize_flat default).
export inline constexpr int kBidirectionalUncoveredTagIssue = 3044;
// Issue #3330: Production synthesize_flat default must fail-closed —
// never return / cache Dynamic after uncovered tag (I1 渐进不撒谎).
// Soft still Warning + Dynamic. Residual of #3044.
export inline constexpr int kBidirectionalUncoveredNoDynamicIssue = 3330;
// Issue #3432: covered Pair empty arm must not cache Dynamic.
// Residual of #976/#3330: Pair stays in the coverage table, but
// synthesize_flat returned dynamic_type() when children.empty().
export inline constexpr int kBidirectionalEmptyPairNoDynamicIssue = 3432;
// Issue #3516: check_flat Set must stamp TypeError when consistent_unify
// fails (mirror synthesize_flat Set). maybe_report skips Dynamic/var/Linear.
export inline constexpr int kCheckFlatSetUnifyErrorIssue = 3516;
// Issue #3698: check_flat Let/LetRec must check_flat the value against a
// TypeAnnotation / declared sig (not synthesize-only). Define must
// check_flat the value against sig or surrounding expected when a sig
// exists. Soft unannotated stays synthesize-only.
export inline constexpr int kCheckFlatLetDefineAnnotationIssue = 3698;
// Issue #3518: empty Linear / empty Call must not synthesize Dynamic
// (same residual as empty Pair #3432). Covered tags; use fresh_var.
export inline constexpr int kBidirectionalEmptyLinearCallNoDynamicIssue = 3518;
// Issue #3700: covered Quote must not cache Dynamic without walking
// children. Production synthesizes inner Calls/Lets then fresh_var.
// Soft keeps Dynamic Quote. Dynamic~T reject for Quote-in-Int is AC2.
export inline constexpr int kBidirectionalQuoteWalkIssue = 3700;
// Issue #3830: empty TypeAnnotation must not synthesize Dynamic
// (same residual as empty Pair #3432 / Linear+Call #3518). Covered
// tag; use fresh_var. Soft/Production same fresh_var hole.
export inline constexpr int kBidirectionalEmptyTypeAnnotationNoDynamicIssue = 3830;

// NOLINTNEXTLINE(misc-include-cleaner) — NodeTag comes from import aura.core.
export [[nodiscard]] constexpr bool is_bidirectional_tag_covered(aura::ast::NodeTag tag) noexcept {
    using T = aura::ast::NodeTag;
    switch (tag) {
        case T::LiteralInt:
        case T::Variable:
        case T::Call:
        case T::IfExpr:
        case T::Lambda:
        case T::Let:
        case T::LetRec:
        case T::Define:
        case T::Begin:
        case T::Set:
        case T::Quote:
        case T::LiteralString:
        case T::MacroDef:
        case T::TypeAnnotation:
        case T::Coercion:
        case T::LiteralFloat:
        case T::Pair:
        case T::DefineType:
        case T::DefineModule:
        case T::Export:
        case T::Linear:
        case T::Move:
        case T::Borrow:
        case T::MutBorrow:
        case T::Drop:
        case T::Interface:
        case T::Modport:
        case T::Property:
        case T::Sequence:
        case T::Assert:
        case T::Covergroup:
        case T::Coverpoint:
        case T::Constraint:
        case T::Class:
            return true;
        default:
            return false; // gap 0x0C, 0, or future tag
    }
}

consteval bool bidirectional_coverage_table_complete() {
    // NOLINTNEXTLINE(misc-include-cleaner) — kNodeTagMax comes from import aura.core.
    for (std::uint32_t i = 1; i <= aura::ast::kNodeTagMax; ++i) {
        if (i == 0x0C)
            continue; // reserved gap, not a mutate-reachable tag
        if (!is_bidirectional_tag_covered(static_cast<aura::ast::NodeTag>(i)))
            return false;
    }
    return true;
}
static_assert(bidirectional_coverage_table_complete(),
              "is_bidirectional_tag_covered must list every non-gap NodeTag (#3044)");

export inline std::atomic<std::uint64_t> g_bidirectional_uncovered_tag_total{0};
export inline std::atomic<std::uint64_t> g_bidirectional_uncovered_tag_hard_reject_total{0};

// Issue #2355: epoch-stamped type-dep edge (mirrors OccurrenceGoal epoch).
// epoch==0 is an untagged sentinel (survives epoch prune — AC1).
export struct TypeDepEdge {
    aura::ast::NodeId nid = 0;
    std::uint64_t epoch = 0;
};

// Issue #2355: per-TypeId vector cap; overflow drops oldest half.
export inline constexpr std::size_t kTypeDepBucketCap = 256;

// Issue #2318: anti-starvation streak gate threshold (env-driven).
// Lazy-init from AURA_DELTA_TRUNCATE_STREAK_FULL env var (default 2).
// C-style digit parse (no exceptions; matches AURA_LOCK_ORDER_CANARY /
// AURA_MUTATION_HOLD_STRICT pattern in this codebase).
[[nodiscard]] inline std::uint64_t delta_truncate_streak_threshold() noexcept {
    static const std::uint64_t cached = []() noexcept -> std::uint64_t {
        const char* env = ::aura::config::raw(::aura::config::Key::AURA_DELTA_TRUNCATE_STREAK_FULL);
        if (env == nullptr || env[0] == '\0')
            return 2ULL; // default 2 consecutive truncates → force full solve
        std::uint64_t value = 0;
        for (const char* cursor = env; *cursor >= '0' && *cursor <= '9'; ++cursor) {
            value = value * 10 + static_cast<std::uint64_t>(*cursor - '0');
        }
        return value > 0 ? value : 2ULL;
    }();
    return cached;
}

// Issue #2992: non-strict ground-type Agent feedback.
//
// Soft / balanced / permissive: `consistent_unify` still treats two
// concrete grounds as consistent (program continues; no EDSL
// benchmark regression). The knob controls the diagnostic:
//   permissive — legacy silent ground consistency
//   balanced   — default; Warning on Int~String and similar pairs
//   strict     — TypeError on those pairs (set_strict(true) also wins)
//
// Issue #3202: Production + Strict additionally returns false from
// consistent_unify (hard-reject; no CastOp). Soft Strict stays true.
// Issue #3430: production_defaults forces effective Strict without
// waiting for Hard-gate set_strict so first-pass infer_flat_partial
// is not Balanced.
// Issue #4009: Dynamic ~ ground T fail-closes on production_hard_face
// (Full or production_defaults), not only Strict∧defaults. var~Dynamic
// still binds Any. Soft / Balanced gradual core unchanged.
//
// Int ↔ Float stays silent. Dynamic ~ T stays fully permissive on Soft.
// Env: AURA_GRADUAL_PERMISSIVENESS=permissive|balanced|strict
// EDSL: (type:set-gradual-permissiveness ...) + compile:bidirectional-stats
export inline constexpr int kProductionStrictGroundUnifyIssue = 3202;
// Issue #3430: production_defaults forces Strict unify without set_strict.
export inline constexpr int kProductionDefaultsForceStrictUnifyIssue = 3430;
// Issue #4009: Dynamic ~ ground T fail-closes on production_hard_face.
export inline constexpr int kProductionHardFaceDynamicUnifyIssue = 4009;
export enum class GradualPermissiveness : std::uint8_t {
    Permissive = 0,
    Balanced = 1,
    Strict = 2,
};

export constexpr std::string_view gradual_permissiveness_name(GradualPermissiveness mode) noexcept {
    switch (mode) {
        case GradualPermissiveness::Permissive:
            return "permissive";
        case GradualPermissiveness::Balanced:
            return "balanced";
        case GradualPermissiveness::Strict:
            return "strict";
    }
    return "balanced";
}

export inline GradualPermissiveness parse_gradual_permissiveness(std::string_view s) noexcept {
    std::array<char, ::aura::scale::kBits16> buf;
    std::size_t n = s.size() < 15 ? s.size() : 15;
    for (std::size_t i = 0; i < n; ++i) {
        char c = s[i];
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
        buf[i] = c;
    }
    buf[n] = '\0';
    std::string_view v{buf.data(), n};
    if (v == "permissive" || v == "0")
        return GradualPermissiveness::Permissive;
    if (v == "strict" || v == "2")
        return GradualPermissiveness::Strict;
    if (v == "balanced" || v == "1")
        return GradualPermissiveness::Balanced;
    return GradualPermissiveness::Balanced;
}

export inline GradualPermissiveness gradual_permissiveness_from_env() noexcept {
    const char* env = ::aura::config::raw(::aura::config::Key::AURA_GRADUAL_PERMISSIVENESS);
    if (env == nullptr || env[0] == '\0')
        return GradualPermissiveness::Balanced;
    return parse_gradual_permissiveness(env);
}

// Issue #2993: type-checker metrics tier. Performance notes:
//
// Production Agent mutate+re-typecheck loops default to Minimal:
// only conflict, timeout, blame-missing, and dynamic-degrade
// counters increment. Full restores every fetch_add (debug /
// audit / benchmark).
//
// Hot paths gated in Minimal: consistent_unify_total,
// consistent_subtype_total, instance_unify_total, worklist
// restart, solve_delta timer + locality/processed counters.
//
// Env: AURA_TYPECHECK_METRICS=minimal|full
// EDSL: (type:set-typecheck-metrics-tier ...) + schema-2993
export enum class TypecheckMetricsTier : std::uint8_t {
    Minimal = 0,
    Full = 1,
};

export constexpr std::string_view typecheck_metrics_tier_name(TypecheckMetricsTier t) noexcept {
    return t == TypecheckMetricsTier::Full ? "full" : "minimal";
}

export inline TypecheckMetricsTier parse_typecheck_metrics_tier(std::string_view s) noexcept {
    std::array<char, ::aura::scale::kBits16> buf;
    std::size_t n = s.size() < 15 ? s.size() : 15;
    for (std::size_t i = 0; i < n; ++i) {
        char c = s[i];
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
        buf[i] = c;
    }
    buf[n] = '\0';
    std::string_view v{buf.data(), n};
    if (v == "full" || v == "1")
        return TypecheckMetricsTier::Full;
    return TypecheckMetricsTier::Minimal;
}

export inline TypecheckMetricsTier typecheck_metrics_tier_from_env() noexcept {
    const char* env = ::aura::config::raw(::aura::config::Key::AURA_TYPECHECK_METRICS);
    if (env == nullptr || env[0] == '\0')
        return TypecheckMetricsTier::Minimal;
    return parse_typecheck_metrics_tier(env);
}

export inline std::atomic<std::uint8_t>& typecheck_metrics_tier_slot() noexcept {
    static std::atomic<std::uint8_t> slot{
        static_cast<std::uint8_t>(typecheck_metrics_tier_from_env())};
    return slot;
}

export inline TypecheckMetricsTier typecheck_metrics_tier() noexcept {
    return static_cast<TypecheckMetricsTier>(
        typecheck_metrics_tier_slot().load(std::memory_order_relaxed));
}

export inline void set_typecheck_metrics_tier(TypecheckMetricsTier t) noexcept {
    typecheck_metrics_tier_slot().store(static_cast<std::uint8_t>(t), std::memory_order_relaxed);
}

export inline bool typecheck_metrics_full() noexcept {
    return typecheck_metrics_tier() == TypecheckMetricsTier::Full;
}

// ── Type Environment ─────────────────────────────────────
export class TypeEnv {
    aura::core::TypeRegistry& reg_;
    struct Binding {
        aura::core::TypeId type;
        bool is_poly = false;
        std::vector<aura::core::TypeId> type_args;
    };
    using ScopeMap = std::unordered_map<std::string, Binding, aura::core::TransparentStringHash,
                                        std::equal_to<>>;
    std::vector<ScopeMap> scopes_;
    // Issue #4682: shared read-only primitive layer under the outermost
    // scope (consulted after every scope, before host_fallback_). Replaces
    // replaying ~300 primitive binds into each new engine.
    std::shared_ptr<const ScopeMap> base_;
    // Issue #4682 fix 3: host top_env names read as host_fallback_type_
    // when no scope binds them (same answer as seeding each one into the
    // outermost scope, without O(host names) binds per engine).
    const std::unordered_set<std::string, aura::core::TransparentStringHash, std::equal_to<>>*
        host_fallback_ = nullptr;
    aura::core::TypeId host_fallback_type_{};

public:
    using HostNameSet =
        std::unordered_set<std::string, aura::core::TransparentStringHash, std::equal_to<>>;
    explicit TypeEnv(aura::core::TypeRegistry& reg);
    void set_host_fallback(const HostNameSet* names, aura::core::TypeId type) noexcept {
        host_fallback_ = names;
        host_fallback_type_ = type;
    }
    void push_scope();
    void pop_scope();
    void bind(std::string name, aura::core::TypeId type);
    aura::core::TypeId lookup(const std::string& name);
    bool is_bound(const std::string& name) const;
    // Issue #5300: true only for a name the host fallback answers. A scope
    // or primitive-base binding wins, so a parameter that shadows a host
    // helper is not treated as that helper.
    bool is_host_fallback_name(const std::string& name) const;
    // Issue #5300: true when a push_scope frame (parameter or let) binds
    // the name. The constructor frame is the host-seed scope and does not
    // count; a shadow there keeps the parameter's own type.
    bool bound_in_inner_scope(const std::string& name) const;
    void collect_names(std::vector<std::string>& out) const;
    // Issue #4557: outermost-scope bindings (name, bound type), for the
    // shared primitive-environment cache. Replayed through bind().
    std::vector<std::pair<std::string, aura::core::TypeId>> top_bindings() const;
    // Issue #4682: snapshot the outermost scope as a shareable base layer,
    // and install one (the outermost scope must still be empty).
    std::shared_ptr<const void> snapshot_top_as_base() const;
    void set_base(std::shared_ptr<const void> base) noexcept {
        base_ = std::static_pointer_cast<const ScopeMap>(std::move(base));
    }
};

// ── Constraint System ────────────────────────────────────
// Issue #2607: max nested ∀ peels for INSTANCE goals. Cap hit leaves
// the constraint on the worklist → TIMEOUT (not infinite instantiate).
export inline constexpr int kInstanceDepthCap = 8;
// Issue #2643: bounded sample of INSTANCE depth-cap hints published on
// TIMEOUT for Agent self-repair (re-instantiate polymorphic call sites
// before full solve). Same cap as suggested_roots (#2548) so Agents get
// a small bounded set. Zero-cost on SOLVED / no INSTANCE goals.
export inline constexpr std::size_t kInstanceRepairHintCap = 8;

export struct Constraint {
    // Issue #2195: SUBTYPE (lhs <: rhs) participates in solve_delta.
    // Issue #2607: INSTANCE (poly schema instance-of mono) with
    // depth-capped ∀ peel + unify. Stable order: EQUAL=0, CONSISTENT=1,
    // SUBTYPE=2, INSTANCE=3 (do not reorder existing values).
    enum Kind { EQUAL, CONSISTENT, SUBTYPE, INSTANCE };
    Kind kind;
    aura::core::TypeId lhs, rhs;
    // Issue #1529: delta blame provenance (0 = unset).
    // Stamped by add_delta from ConstraintSystem active context
    // so cross-delta CONFLICT can dump a full blame chain.
    std::uint64_t source_mutation_id = 0;
    std::uint32_t predicate_cond_node = 0; // NodeId of if-predicate
    std::uint32_t affected_node = 0;       // NodeId in affected set
};

// 2026-12-09 review: the numeric Kind values are an on-disk /
// agent-visible ABI (#2607) — they are copied into
// UnresolvedGraphEdge::kind and delta-blame payloads. Nothing enforced the
// "do not reorder" comment; pin it at compile time instead of in prose.
static_assert(Constraint::EQUAL == 0 && Constraint::CONSISTENT == 1 && Constraint::SUBTYPE == 2 &&
                  Constraint::INSTANCE == 3,
              "Constraint::Kind values are ABI (#2607): append, never reorder");

// Issue #2343: one edge of the TIMEOUT/CONFLICT var↔constraint subgraph.
// Agent-readable: which UF rep still depends on which constraint
// (kind + lhs/rhs TypeIds) so repair prioritizes by degree.
// Defined here (before ConstraintSystem) so export method can reference it.
export struct UnresolvedGraphEdge {
    std::uint32_t var_rep = 0;
    std::uint32_t constraint_index = 0;
    std::uint8_t kind = 0; // Constraint::Kind
    aura::core::TypeId lhs{};
    aura::core::TypeId rhs{};
};

// Caps for #2343 graph export (must stay bounded — no full CS dump).
export inline constexpr std::size_t kUnresolvedGraphEdgeCap = 64;
export inline constexpr std::size_t kUnresolvedGraphSuggestedRootsCap = 8;
// Query ring publishes a smaller sample of edges (layout documented on
// query:type-timeout-repair-stats); full vector may hold up to edge cap.
export inline constexpr std::size_t kUnresolvedGraphEdgeQueryCap = 16;

// Issue #2548: structured reason per suggested root (Agent self-repair
// without free-form diagnostic parsing). Higher numeric value wins when
// a rep appears in multiple seed sets (prefer occurrence / let-poly).
// Issue #2607: Instance ranks above occurrence when degrees tie so
// Agents re-instantiate polymorphic call sites first under TIMEOUT.
export enum class SuggestedRootReason : std::uint8_t {
    Touched = 0,              // plain touched_roots_
    UnresolvedEndpoint = 1,   // only from unresolved constraint endpoints
    PendingFull = 2,          // pending_full_solve_roots_
    LetPoly = 3,              // let_poly_dirty_roots_ ∩ unresolved subgraph
    Occurrence = 4,           // occurrence_priority_roots_ / live goals
    OccurrenceReplayMiss = 5, // live goal refined no longer UF-consistent
    Instance = 6              // unresolved INSTANCE goal endpoint (#2607)
};

// Issue #2548: degree-ranked suggested root with structured reason.
// Parallel to suggested_roots (var_rep only) for #2343 back-compat.
export struct SuggestedRoot {
    std::uint32_t var_rep = 0;
    std::uint8_t reason = 0; // SuggestedRootReason
    std::uint32_t degree = 0;
};

// Issue #2643: per-goal INSTANCE depth-cap hint for Agent self-repair.
// Populated on TIMEOUT path only — consistent_instance fills the
// depth_used / depth_cap on cap hit, callers fill var_rep / poly /
// site_node from the surrounding Constraint. Sample is bounded at
// kInstanceRepairHintCap so Agents get a small bounded set (matches
// suggested_roots discipline from #2548).
export struct InstanceRepairHint {
    std::uint32_t var_rep = 0;    // UF rep of the unresolved goal endpoint
    std::uint32_t depth_used = 0; // depth at which kInstanceDepthCap fired
    std::uint32_t depth_cap = 0;  // = kInstanceDepthCap or env override
    aura::core::TypeId poly{};    // polymorphic side of the INSTANCE goal
    std::uint32_t site_node = 0;  // NodeId (0 if unavailable)
};

// Issue #1877: DeltaBlameFrame.kind for MacroIntroduced hygiene frames
// (Constraint::Kind values are small; 0xFF is reserved for hygiene).
export inline constexpr std::uint8_t kHygieneBlameKind = 0xFF;

// Issue #1529: one frame of a cross-delta blame chain.
export struct DeltaBlameFrame {
    std::uint64_t source_mutation_id = 0;
    std::uint32_t predicate_cond_node = 0;
    std::uint32_t affected_node = 0;
    std::uint32_t constraint_index = UINT32_MAX;
    std::uint8_t kind = 0; // Constraint::Kind, or kHygieneBlameKind (#1877)
};

// Issue #1529 / #1873: full blame chain persisted on CONFLICT
// (and on truncated reverify for partial observability).
// complete == true when root_mutation_id + at least one frame
// carries predicate_cond_node AND at least one carries affected_node
// (the AC triple for AI-debuggable narrow/delta conflicts).
// Issue #1873: partial / truncated_reverify mark chains that
// remain dumpable but missing fields or produced under a
// reverify scan cap — AI self-repair still gets a trail.
export struct DeltaBlameChain {
    std::vector<DeltaBlameFrame> frames;
    std::uint64_t root_mutation_id = 0;
    bool complete = false;
    // Issue #1873: is_complete is the strict view (rich triple
    // AND not partial AND not truncated). `complete` remains
    // the rich-triple flag used by #1529 metrics.
    bool partial = false;
    bool truncated_reverify = false;
    std::size_t unscanned_constraint_count = 0;
    std::size_t missing_provenance_frames = 0;
    // Issue #1877: count of hygiene frames appended (truncation + gate).
    std::size_t hygiene_frame_count = 0;
    [[nodiscard]] bool is_complete() const noexcept {
        return complete && !partial && !truncated_reverify;
    }
    // Issue #1877: append MacroIntroduced hygiene provenance frame so
    // AI self-modify can still trace blocked mutates under truncation.
    void append_hygiene_frame(std::uint32_t node_id, std::uint64_t mutation_id = 0) {
        DeltaBlameFrame f;
        f.source_mutation_id = mutation_id != 0 ? mutation_id : root_mutation_id;
        f.affected_node = node_id;
        f.constraint_index = UINT32_MAX;
        f.kind = kHygieneBlameKind;
        frames.push_back(f);
        ++hygiene_frame_count;
        // Hygiene-only frames do not satisfy the rich triple.
        partial = true;
    }
};

// Issue #118: explicit solve result. The previous `bool solve()`
// returned `true` even when the worklist wasn't empty after the
// pass limit was reached (a soundness hole for AI-generated
// code that produces partial / under-constrained programs).
// The new return value distinguishes the three outcomes:
//
//   SOLVED   — worklist empty; all constraints resolved.
//   CONFLICT — a constraint failed unification; the inference
//              result is unsound and the caller should report
//              a TypeError.
//   TIMEOUT  — pass limit hit with non-empty worklist; some
//              constraints remain unresolved. The caller gets
//              the unresolved list via `unresolved_out` and can
//              report a Warning (permissive mode) or TypeError
//              (strict mode) with the constraint list attached.
export enum class SolveResult : std::uint8_t {
    SOLVED = 0,
    CONFLICT = 1,
    TIMEOUT = 2,
};

// Issue #3003: Production / Full solve_delta must fail-closed on any
// result that is not SOLVED (TIMEOUT / CONFLICT / unresolved). Residual
// of #2277/#2180: some TIMEOUT returns skipped escalate, and infer_flat
// still wrote types + cleared dirty (half-solution authority). Soft
// remains observe-only.
inline constexpr int kDeltaTimeoutFailClosedIssue = 3003;
// Issue #3081: Soft + allow_timeout_commit TIMEOUT is never query:type authority.
inline constexpr int kSoftTimeoutExportNonAuthoritativeIssue = 3081;
// Issue #3331: Soft + allow_timeout_commit TIMEOUT must quarantine live
// priority/pending/touched/let-poly roots so the next empty solve_delta
// is not seeded as residual work. Production still uses #3169 hard clear.
inline constexpr int kSoftTimeoutQuarantineIssue = 3331;
// Issue #3360: residual of #3331/#3203/#3237 — Soft TIMEOUT half-solved
// must never become Agent-visible query:type authority. Refuse the
// export face (bump g_type_export_soft_refuse_observe_total) and
// discard provisional OccurrenceGoals. Soft commit for iteration stays.
export inline constexpr int kSoftTimeoutExportRefuseIssue = 3360;
// Issue #3203: uniform enforcement — Soft TIMEOUT/CONFLICT must not grant
// durable query:type / occurrence TypeId even if persist later stamps grant.
inline constexpr int kSoftTimeoutExportUniformGateIssue = 3203;
// Issue #3237: residual of #3004/#3031/#3203 — production query:type /
// type_export_is_authoritative requires Full-audit residual faces clear
// (pending_full_solve empty). Soft observe unchanged; quiet two loads.
export inline constexpr int kTypeExportFullAuditGateIssue = 3237;

// Issue #3005: ADT variant / match-pattern mutate must put exhaustiveness
// goals into the dirty cone / solve_delta dep-closure. Production / Full
// hard-reject a non-exhaustive (or Dynamic-slide) result; Soft observes;
// Quiet only when the goal was never dirty.
inline constexpr int kAdtExhaustDirtyConeIssue = 3005;
// Issue #4010: via_dynamic match is not exhaustive (struct must not lie).
export inline constexpr int kMatchExhaustViaDynamicNotClosedIssue = 4010;

// Issue #3045: residual of #3005 — variant add / arm delete under-mark
// must still force containing match / exhaustiveness sites into the
// dirty cone (dirty_propagation + evaluator_typecheck + mutate_type_gate).
// Production hard-rejects non-exhaustive after recheck; Soft observe-only;
// Quiet (no ADT ancestor) is zero extra.
inline constexpr int kAdtExhaustUndermarkConeIssue = 3045;

// Issue #3083: residual of #3045 — after ADT / pattern mutate, every
// match whose subject ADT type is in the mutated set must enter the
// reverify cone (no silent under-seed). Production still hard-rejects
// residual under-mark (#3005); Soft observe-only; empty types → 0.
export inline constexpr int kAdtExhaustCompleteSeedIssue = 3083;

// Issue #3236: residual of #3045/#3083 — match node + all arms enter
// type∪IR cone; Production/Full recheck exhaustiveness before
// TypeLinearCommitProof / commit_readiness. Soft observe; quiet no ADT.
export inline constexpr int kAdtExhaustCommitRecheckIssue = 3236;

// Issue #3317: residual of #3236 under concurrent variant add / arm
// delete — outermost success can stamp TypeLinearCommitProof before a
// complete Production exhaust recheck of live matches whose subject
// ADT is in the mutated set. Soft observe; quiet empty mutated-ADT set.
export inline constexpr int kAdtExhaustOutermostRecheckIssue = 3317;

// Issue #3358: residual of #2223/#2264 — ReplaceType / structural mutate
// of a Match / Variant node or its constructor must expand the enclosing
// parent into the dirty cone (expansion of 1) so exhaustiveness cannot
// skip the site. production/Full: adt_ok=false force-rollbacks via the
// unified authority table. Soft observes adt_non_exhaustive_sites_total.
export inline constexpr int kAdtExhaustReplaceTypeConeIssue = 3358;

// Issue #2900 / #2963: Agent-controlled delta TIMEOUT policy (SolverBudget).
// Production never honors allow_timeout_commit (always escalate / reject
// on unsolved via #2277). Soft + allow_timeout_commit: keep TIMEOUT with
// unresolved export; never pretend SOLVED.
// Issue #2963: production default prefers instance repair on dirty /
// pending roots before full-solve after delta TIMEOUT
// (prefer_instance_repair_before_full = true). Soft path still pure
// no-op for default budget (no forced repair walk).
export struct SolverBudget {
    std::uint32_t max_delta_passes = 0; // 0 = default (10)
    // Issue #2963: default true — production TIMEOUT path repairs local
    // dirty + pending_full_solve_roots_ before full-solve escalate.
    // Soft escalate_if_production still skips the repair walk (AC2).
    bool prefer_instance_repair_before_full = true;
    bool allow_timeout_commit = false; // Soft-only; production forces false
    // Issue #2994: locality residual budget. 0 = #2913 compat (any
    // residual → production full escalate). N>0 keeps local SOLVED
    // when last_locality_pruned_ (or dirty residual) ≤ N.
    std::uint32_t max_locality_residual = 0;
    // Issue #2994: merge residual var-reps into pending_full_solve_roots_
    // so the next solve_delta consumes them (no silent drop).
    bool prefer_pending_roots_next = true;
    [[nodiscard]] constexpr bool is_default() const noexcept {
        return max_delta_passes == 0 && prefer_instance_repair_before_full &&
               !allow_timeout_commit && max_locality_residual == 0 && prefer_pending_roots_next;
    }
};
export inline constexpr SolverBudget kSolverBudgetDefault{};
export inline constexpr int kSolverBudgetIssue = 2900;
// Issue #2963: residual production prefer-instance-repair-before-full.
export inline constexpr int kSolverBudgetInstanceRepairIssue = 2963;
// Issue #3511: instance-repair SOLVED must reverify clean dep-closure;
// production truncated BFS cap is TIMEOUT not SOLVED.
export inline constexpr int kInstanceRepairCleanReverifyIssue = 3511;
// Issue #2994: Agent-controlled locality residual budget.
export inline constexpr int kSolverBudgetLocalityIssue = 2994;

// Issue #2278: epoch-scoped OccurrenceGoal table — replaces
// retained_*-only cross-delta stitch with durable replayable
// records that survive `clear_blame_context` (AC1: live goals
// still feed solve_delta priority on the next delta after a
// clear). `epoch` tags the MutationBoundary / TypeChecker cache
// epoch at the time the narrowing applied; goals with
// `epoch < current_cache_epoch` are pruned by `prune_occurrence_goals`
// (no cross-workspace-reset leak — AC2). `refined` is the concrete
// type the var was narrowed to at apply time, so the replay
// path can re-validate the narrowing without re-deriving from
// Union-Find bindings (which may have moved under further unify).
export struct OccurrenceGoal {
    aura::core::TypeId var{};
    aura::core::TypeId refined{};
    std::uint32_t predicate_cond_node = 0;
    std::uint64_t source_mutation_id = 0;
    std::uint64_t epoch = 0;
};

// Issue #2608: compact occurrence snapshot for cross-delta / multi-session
// replay after steal/densify epoch prune. Side table (not MutationRecord
// columns) so soft default stays zero-cost. Cap matches soft-cone (#2560).
export struct OccurrencePersistEntry {
    std::uint64_t source_mutation_id = 0;
    aura::core::TypeId var{};
    aura::core::TypeId refined{};
    std::uint32_t predicate_cond_node = 0;
    std::uint64_t stamp_epoch = 0; // epoch at write (forensic)
};

// Issue #2564 / #3005: ADT match exhaustiveness goal — first-class
// priority root for Soft delta reverify when ADT variants / match arms
// mutate. #3005 unions those roots into the infer_flat_partial dirty
// cone + solve_delta touched/pending seeds (same BFS as #2939).
// Keyed by match_node + adt TypeId index; covered_variants_hash fingerprints
// the arm set so Agents can detect drift. Cap via AURA_ADT_GOAL_TABLE_CAP
// (default 256, same soft-cone discipline as #2560).
export struct AdtMatchGoal {
    std::uint32_t match_node = 0;
    std::uint32_t adt_type_id = 0; // TypeId.index of subject ADT
    std::uint64_t covered_variants_hash = 0;
    std::uint64_t epoch = 0;
};

export class ConstraintSystem {
    aura::core::TypeRegistry& reg_;
    std::vector<Constraint> constraints_;
    std::vector<std::int64_t> parent_;        // Union-Find parent (self=root, -1=uninitialized)
    std::vector<std::uint32_t> rank_;         // Union-Find rank (for union-by-rank)
    std::vector<aura::core::TypeId> binding_; // binding[rep] = concrete type for var rep
    // Issue #4598: the solver union-find is sparse in the global TypeId
    // index. parent_/rank_/binding_ stay the #4310 test mirror
    // (grow_union_find_for_test / union_find_size / abort size). fresh_var
    // and unify do not resize those vectors to the registry high-water,
    // so clear()'s assign is not O(registry). UfSlot is public so
    // AbortCsHighWater (copied into MutationCheckpoint) can name it.
public:
    struct UfSlot {
        std::int64_t parent = -1;
        std::uint32_t rank = 0;
        aura::core::TypeId binding{};
    };

private:
    std::unordered_map<std::uint32_t, UfSlot> uf_sparse_;
    UfSlot& uf_touch(std::uint32_t idx) {
        auto& slot = uf_sparse_[idx];
        if (slot.parent < 0)
            slot.parent = static_cast<std::int64_t>(idx);
        return slot;
    }
    uint64_t fresh_counter_ = 0;
    // Issue #6311: recursion depth guard for occurs_check / unify / consistent_unify.
    static constexpr std::uint32_t kMaxTypeRecursionDepth = 256U;
    std::uint32_t type_recursion_depth_ = 0;
    uint64_t first_free_var_ = 0; // first var index that belongs to this CS

    // Issue #148 prep: dirty-constraint set for incremental
    // solving. add_delta / remove_delta / solve_delta (Phase 2
    // of the issue) will read+write this set. The set stores
    // constraint indices into `constraints_` — when a delta is
    // added, only the new constraints are touched; the
    // existing constraints are reused.
    //
    // Why std::vector<bool> instead of std::set: cache-locality
    // matters for solve loops that scan all constraints. The
    // vector<bool> is checked once per solve iteration; a set
    // would have pointer-chasing on every check.
    std::vector<bool> constraint_dirty_;
    std::size_t dirty_count_ = 0; // O(1) "is anything dirty?"
    // Issue #409: reverse mapping TypeId (var rep) →
    // list of constraint indices that reference it.
    // Used by solve_delta to process only constraints
    // that depend on the mutated variables (instead of
    // processing all dirty constraints). Updated on
    // add / add_delta (the new constraint's var refs
    // get the new index) and on unify (the merged
    // variable inherits the union of both reverse
    // mappings). Pre-#409, solve_delta processed all
    // dirty constraints in O(dirty_count_) — the
    // post-#409 path is O(affected_constraints) where
    // affected_constraints is the union of var_to_
    // constraints for the dirty vars.
    //
    // Stored as unordered_map<uint32_t, vector<size_t>>
    // (keyed by the Union-Find rep, not the raw var
    // index — the rep is what unify produces and is
    // stable across additions). The vectors are
    // append-only (constraints are never removed in
    // the current API); stale entries are filtered
    // out by the dirty bit check at solve_delta time.
    std::unordered_map<std::uint32_t, std::vector<std::size_t>> var_to_constraints_;
    // Issue #466: Union-Find roots whose bindings changed during
    // the current delta solve. Used for lightweight re-verify of
    // clean constraints that may be invalidated by cross-delta
    // unifications.
    std::unordered_set<std::uint32_t> touched_roots_;
    // Issue #745: Union-Find roots from Occurrence-narrowed vars —
    // boosted in effective_reverify_limit + priority scan order.
    std::unordered_set<std::uint32_t> occurrence_priority_roots_;
    // Issue #2278: epoch-scoped live table of narrowing goals.
    // Survives `clear_blame_context` (unlike occurrence_priority_roots_
    // which is delta-time only). `note_occurrence_goal` appends on
    // narrowing apply; `prune_occurrence_goals` drops `epoch < min`.
    std::vector<OccurrenceGoal> occurrence_goals_;
    // Issue #2608: optional persist side buffer (production / env opt-in).
    // Survives prune_occurrence_goals so steal/densify can rehydrate.
    // Issue #6351: the vector itself is also guarded by a small mutex so a
    // concurrent rehydrate copy cannot race clear/append reallocation.
    std::vector<OccurrencePersistEntry> occurrence_persist_log_;
    mutable std::mutex occurrence_persist_log_mu_;
    // Issue #2564 / #3005: ADT match exhaustiveness goals + pending
    // reverify roots (match NodeIds). Survives clear_blame_context;
    // variant / pattern mutate pushes match sites into adt_reverify_roots_
    // and #3005 unions them into the dirty cone / solve_delta seeds.
    std::vector<AdtMatchGoal> adt_match_goals_;
    std::unordered_set<std::uint32_t> adt_reverify_roots_;
    // Issue #1617: Union-Find roots tied to Let-Polymorphism
    // generalization / instantiation sites. Priority between
    // occurrence (4) and plain touched (1); targeted reverify
    // fallback when the clean-scan is truncated.
    std::unordered_set<std::uint32_t> let_poly_dirty_roots_;
    // Issue #1871: Union-Find roots of dirty constraints pruned from
    // the local O(delta) worklist. Merged into the next solve_delta
    // local-root collection so residual dirty is not silently
    // starved after mark_clean of only the local subset.
    std::unordered_set<std::uint32_t> pending_full_solve_roots_;
    // Issue #2065: epoch-processed roots set. Cleared whenever
    // cache_epoch_ advances via set_cache_epoch. collect_for_root +
    // collect_clean_for_root check this set to skip already-processed
    // roots (bump solve_delta_epoch_skip_total for observability).
    std::unordered_set<std::uint32_t> processed_roots_this_epoch_;
    // Issue #2278: current cache epoch (0 = untagged sentinel — pruning
    // never touches goals stamped at epoch 0, preserving backward
    // compat for tests / paths that don't thread an explicit epoch).
    // InferenceEngine::set_cache_epoch advances this and prunes
    // occurrence_goals_ with `epoch > 0 && epoch < new_epoch`.
    std::uint64_t current_epoch_ = 0;

public:
    // Issue #2065: clear the processed-roots set so roots from prior
    // epochs can be re-collected. Called by InferenceEngine::set_cache_epoch
    // when the epoch advances. Public so InferenceEngine (which holds
    // the ConstraintSystem cs_ member) can invoke it from the epoch gate.
    void clear_processed_roots_this_epoch() noexcept { processed_roots_this_epoch_.clear(); }

private:
    // Issue #536: optional hooks for Evaluator observability
    // (touched_roots snapshot + cross-delta CONFLICT detection).
    std::function<void(std::size_t)> on_touched_roots_snapshot_;
    std::function<void()> on_cross_delta_conflict_;
    // Issue #2146: adaptive clean-reverify budget (base + dirty impact).
    static constexpr std::size_t kReverifyCleanScanLimit = 256;
    static constexpr std::size_t kReverifyCleanScanMax = 4096;

public:
    // Issue #2146: expose base/max for Agent / tests (schema + AC1).
    static constexpr std::size_t kReverifyCleanScanLimitPublic = kReverifyCleanScanLimit;
    static constexpr std::size_t kReverifyCleanScanMaxPublic = kReverifyCleanScanMax;

private:
    std::uint64_t active_mutation_id_ = 0;
    // Issue #1529: active occurrence / affected node context stamped
    // onto add_delta constraints (predicate + NodeId sequence).
    std::uint32_t active_predicate_cond_node_ = 0;
    std::uint32_t active_affected_node_ = 0;
    std::vector<std::uint32_t> blame_affected_nodes_;
    // Issue #4174: recover×truncation-clear restore point. Captured BEFORE
    // note_full_solve_cleared_truncation() in the occurrence hard-face full
    // solve recover so that a commit_readiness forced recovered=false (#3108
    // re-gate / other post-recover gate) can put the latched truncation state
    // back. A recover-true that is subsequently denied must not leave a
    // half-clean CS behind (retry would vacuous-SOLVE leftover EQUALs or
    // miss the truncate hard face — stale narrowing / wrong readiness).
    struct RecoverTruncationSnapshot {
        bool valid = false;
        bool reverify_truncated = false;
        std::size_t reverify_unscanned = 0;
        bool blame_truncated_reverify = false;
        bool blame_partial = false;
    };
    DeltaBlameChain last_blame_chain_;
    // Issue #4174: staged truncation restore point (see
    // note_recover_truncation_snapshot / restore_recover_truncation_snapshot).
    RecoverTruncationSnapshot recover_trunc_snap_{};
    // Issue #2024: retained after clear_blame_context for cross-delta
    // stitching when the next record_cross_delta_blame_hit has no active
    // mutation stamp yet (dirty cascade gap).
    std::uint64_t retained_mutation_id_ = 0;
    std::uint32_t retained_predicate_cond_node_ = 0;
    // Issue #1873: set by reverify_clean_constraints_for_touched
    // so record_cross_delta_blame_hit can mark truncated chains.
    bool last_reverify_truncated_ = false;
    std::size_t last_reverify_unscanned_ = 0;
    // Issue #2318: anti-starvation streak counter — N consecutive truncated
    // delta solves → force one full solve() (per AC2). Reset on !truncate.
    // Per-ConstraintSystem state (long-lived via TypeChecker::solve_delta_cs_
    // so multi-round mutate shares state per #2220).
    std::size_t truncate_streak_ = 0;
    // Issue #2308: production_escalated_ flipped true when
    // escalate_if_production took the #2277 full-solve path.
    // SolverSnapshot reads this to expose production_escalated
    // without re-running escalate_if_production (which mutates state).
    // Issue #2913: also flipped when locality-SLO escalate runs full solve.
    bool production_escalated_ = false;
    // Issue #3757: set only by clear_partial_goals_and_unresolved after
    // a production TIMEOUT / CONFLICT partial-clear. Next solve_delta_impl
    // must full-solve leftover constraints_ instead of vacuous-SOLVED on
    // dirty_count_==0. Consumed on leftover SOLVED (keep latched on
    // CONFLICT / TIMEOUT so a later empty delta cannot stamp green).
    // Soft / Off never set this (helper early-returns). Not the same as
    // production_escalated_ — a successful production escalate SOLVED
    // leaves constraints_ populated and must still allow empty-delta SOLVED.
    bool pending_full_after_partial_clear_ = false;
    // Issue #2913: last solve_delta locality residual (dirty constraints
    // deferred outside the local root worklist). Soft observes; production
    // / Full escalate to full solve (or reject if still unsolved).
    std::size_t last_locality_pruned_ = 0;
    // Issue #2146: last effective_reverify_limit() observed by reverify.
    std::size_t last_reverify_limit_used_ = kReverifyCleanScanLimit;
    // Issue #2107: one-shot test hook (see force_next_delta_timeout_for_test).
    bool force_next_delta_timeout_ = false;
    // Issue #2260: sticky truncated_reverify for inject / Agent tests.
    // Survives solve_delta's per-call marker clear so the boundary
    // hard-gate cannot silent-green after anti-starve full-solve.
    bool force_truncated_reverify_sticky_ = false;
    // Issue #3003: force-timeout this call stays raw TIMEOUT so #2107/#2963
    // can inject then escalate themselves. Natural TIMEOUT still escalates.
    bool forced_timeout_this_call_ = false;
    // Issue #2900: Agent SolverBudget (default = current behavior).
    SolverBudget solver_budget_{};
    // Issue #2146: test-only reverify limit pin (0 = adaptive).
    std::size_t force_reverify_limit_ = 0;
    void note_touched_var(aura::core::TypeId id);
    [[nodiscard]] std::uint32_t union_find_rep_index(aura::core::TypeId id) const;
    [[nodiscard]] int constraint_reverify_priority(std::size_t idx) const;
    bool constraint_references_touched(const Constraint& c) const;
    [[nodiscard]] std::size_t effective_reverify_limit() const noexcept;
    void record_cross_delta_blame_hit();
    // Issue #1873: append a partial blame trail when reverify hit
    // the scan cap without a hard CONFLICT (still dumpable).
    void record_truncated_partial_blame(std::size_t scanned, std::size_t candidates);
    void update_blame_chain_completeness_rate() noexcept;
    bool reverify_clean_constraints_for_touched();
    // Dependency closure for reverify_clean_constraints_for_touched.
    // Fills last_reverify_truncated_ / last_reverify_unscanned_ and the
    // closure metrics. Returns the clean constraints to reverify.
    std::unordered_set<std::size_t> collect_reverify_closure(std::size_t scan_limit);
    struct DeltaWorklist {
        std::vector<std::size_t> worklist;
        std::vector<bool> seen;
        std::size_t pruned = 0;
        bool have_local_roots = false;
    };
    DeltaWorklist build_delta_worklist();
    // nullopt: the worklist passes finished and the caller should reverify.
    // CONFLICT: unify failed and the caller returns it.
    std::optional<SolveResult> run_delta_worklist(DeltaWorklist& work,
                                                  std::vector<Constraint>* unresolved_out);
    void clear_touched_roots() { touched_roots_.clear(); }
    // Issue #3169: production fail-closed after TIMEOUT / instance-repair
    // failure — clears any partial goal / unresolved state that would
    // otherwise leak into subsequent query:type / Agent loops (I3 from
    // 2026-08 type-system review: 半解不得出厂). Called from
    // escalate_if_production on every Production exit path where the
    // post-repair full solve did not reach SOLVED. Soft / Off / unit-test
    // default: counter not bumped (production_defaults_active gate),
    // zero behavioural change (AC2). Quiet: only called on production
    // + non-SOLVED path — zero extra atomics on the happy SOLVED path
    // (AC3). Bumps solve_delta_partial_cleared_total on metrics_ when
    // production_defaults_active() (AC4 additive observability).
    // Issue #3757: also mark_clean() so constraint_dirty_ stays in
    // lockstep with dirty_count_, and latch pending_full_after_partial_clear_
    // so the next solve_delta cannot vacuous-SOLVE leftover EQUALs.
    void clear_partial_goals_and_unresolved() noexcept;
    // Issue #3331 / #3360: Soft-only quarantine after allow_timeout_commit
    // TIMEOUT export. Clears the same four root sets as #3169 plus
    // dirty_count_, discards provisional OccurrenceGoals (#3360),
    // keeps occurrence_persist_log_, bumps
    // solve_delta_soft_timeout_quarantine_total when any set was
    // non-empty (zero extra atomics when already empty). Production
    // early-returns — hard clear stays clear_partial_goals_and_unresolved.
    void soft_quarantine_partial_goals_after_timeout() noexcept;
    // Issue #466: when true, consistent_unify records constraints
    // via add_delta for incremental solve_delta replay.
    bool delta_record_mode_ = false;
    // Issue #3202: effective GradualPermissiveness for the unify boolean.
    // Strict + production_defaults → hard-reject Int~String. Default
    // Balanced: quiet path skips production_defaults_active().
    GradualPermissiveness unify_gradual_mode_ = GradualPermissiveness::Balanced;

public:
    explicit ConstraintSystem(aura::core::TypeRegistry& reg);
    void add(Constraint c);
    // Issue #148: incremental constraint management. add_delta
    // appends a new constraint AND marks it dirty. solve_delta
    // re-solves only the dirty subset (constraints added since
    // the last solve). No dependency tracking yet — unification
    // can still touch other constraints' variables, but the
    // resulting unifications are persistent in the Union-Find
    // so downstream consumers see the correct bindings. For
    // larger delta sets (mutation touching N type ids), the
    // AC's ≥60% reduction comes from skipping the (M-N) clean
    // constraints in the worklist scan.
    //
    // Issue #432 / #466 / #2939: after the dirty worklist pass,
    // solve_delta re-verifies a **bounded dependency closure** of
    // clean constraints over var_to_constraints_ (seeds =
    // touched ∪ occurrence ∪ let-poly ∪ pending_full_solve;
    // BFS expands UF endpoint reps). Cap = effective_reverify_limit();
    // cap hit → remaining frontier → pending_full_solve (no silent
    // drop). Cross-delta conflicts return SolveResult::CONFLICT
    // without a full solve() fallback. Metrics:
    // delta_conflict_reverify_total / delta_conflict_detected_total
    // + delta_reverify_closure_{nodes,edges,cap_hit}_total (#2939).
    void add_delta(Constraint c);
    // Issue #118: returns SolveResult. If the result is TIMEOUT,
    // `unresolved_out` (if non-null) is filled with the constraints
    // that remained on the worklist when the pass limit was
    // reached. The caller can then attach the list to a
    // diagnostic so AI agents can see exactly which constraints
    // are still under-constrained.
    SolveResult solve(std::vector<Constraint>* unresolved_out = nullptr);
    // Issue #148: incremental solve — iterate only the dirty
    // subset. Returns SolveResult::SOLVED if all dirty
    // constraints unify cleanly, SolveResult::CONFLICT on
    // any unification failure, SolveResult::TIMEOUT if the
    // pass limit is hit before fixpoint.
    SolveResult solve_delta(std::vector<Constraint>* unresolved_out = nullptr);
    // Issue #258: split-out implementation of solve_delta().
    // The public solve_delta() wraps this with a timer that
    // accumulates into CompilerMetrics::delta_solve_time_us.
    // Splitting lets the wrapper use a uniform RAII-style
    // pattern without duplicating the early-return paths.
    // Issue #3003: wrapper is the SSOT escalate for TIMEOUT
    // paths impl returns raw (force-timeout / dirty==0 truncated
    // reverify). Leftover-worklist escalate inside impl is
    // skipped when production_escalated_ already flipped.
    SolveResult solve_delta_impl(std::vector<Constraint>* unresolved_out);
    // Issue #258: metrics pointer for solve_delta() timing.
    // Set by CompilerService::typecheck_full() and
    // incremental_infer() via set_metrics() (same pattern as
    // the JIT / IR interpreter). Null by default (unit tests
    // that construct ConstraintSystem directly don't need it).
    void* metrics_ = nullptr;

    void set_metrics(void* m) { metrics_ = m; }
    // Issue #3202: Production + Strict hard-reject on ground unify.
    void set_unify_gradual_mode(GradualPermissiveness p) noexcept { unify_gradual_mode_ = p; }
    [[nodiscard]] GradualPermissiveness unify_gradual_mode() const noexcept {
        return unify_gradual_mode_;
    }
    // Issue #2993: Full-tier only. Conflict/timeout/blame/degrade
    // still use metrics_ != nullptr.
    [[nodiscard]] bool metrics_full() const noexcept {
        return metrics_ != nullptr && typecheck_metrics_full();
    }
    // Issue #2277: production-default TIMEOUT escalation (Option A — Issue body).
    // If `prior` is SolveResult::TIMEOUT AND production_defaults_active(),
    // attempt one-shot full fixpoint (this->solve(unresolved_out)); if still
    // not SOLVED, the caller MUST treat the result as failed (no half-solved
    // ship under production defaults). Always returns a SolveResult; bumps
    // TypedMutationAuditCounters::delta_timeout_full_solve_total on each
    // escalation attempt and delta_timeout_reject_total when full solve did
    // not reach SOLVED. Under sandbox/dev (production_defaults_active()==false)
    // this is a pure no-op pass-through, preserving the soft TIMEOUT + #2107
    // unresolved-export path (AC3 invariant).
    // Issue #2900 / #2963: when SolverBudget is non-default:
    //   - production: still escalates (budget cannot disable / allow half-solved);
    //     bumps solver_budget_full_escalate_total
    //   - Soft + allow_timeout_commit: keep TIMEOUT (never SOLVED); bump
    //     solver_budget_timeout_export_total; #3331 quarantines live
    //     priority/pending/touched/let-poly roots (not persist log)
    //   - Soft + default: pass-through (unchanged)
    // Issue #2963: production + prefer_instance_repair_before_full (default)
    // true) → try local dirty / pending-root instance repair before full
    // solve; never ship TIMEOUT / half-solved under production.
    SolveResult escalate_if_production(SolveResult prior,
                                       std::vector<Constraint>* unresolved_out = nullptr);
    // Issue #2963: local instance repair over dirty + pending_full_solve
    // roots (no full constraint scan). Called from escalate_if_production
    // under production when prefer_instance_repair_before_full. Returns
    // SOLVED when local cone fixpoint clears; TIMEOUT residual → caller
    // full-solves; CONFLICT propagates. Zero-cost when no dirty / roots.
    // Issue #3253: production reindexes unmapped INSTANCE/SUBTYPE edges
    // (densify/steal remount) and refuses SOLVED while unprocessed dirty
    // remains — never half-green. Soft/Off skip the extra scan.
    SolveResult try_instance_repair_before_full(std::vector<Constraint>* unresolved_out = nullptr);
    // Issue #2913: solve_delta locality SLO. When the prior delta returned
    // SOLVED but locality deferred residual dirty (last_locality_pruned_ > 0
    // or dirty_count_ residual), Soft observes + allows; production / Full
    // escalate to one full solve() (reject if still unsolved). Quiet local
    // SOLVED (no residual) → zero cost pass-through. TIMEOUT already handled
    // by escalate_if_production (#2277) — this gate is the residual anti
    // silent under-constrain path.
    SolveResult
    escalate_locality_slo_if_production(SolveResult prior,
                                        std::vector<Constraint>* unresolved_out = nullptr);
    [[nodiscard]] std::size_t last_locality_pruned() const noexcept {
        return last_locality_pruned_;
    }
    // Issue #2913: test inject residual for Soft/prod matrix (production code
    // leaves this at 0; solve_delta_impl overwrites from real prune count).
    void force_locality_pruned_for_test(std::size_t n) noexcept { last_locality_pruned_ = n; }
    // Issue #2994: merge dirty constraint var-reps into pending_full_solve
    // so the next solve_delta drains residual (budget-allow path).
    void handoff_locality_residual_to_pending();
    // Issue #3031: before composite / lockless commit stamp — if
    // pending_full_solve_roots_ or last_locality_pruned_ residual,
    // production/Full force one escalate; still dirty → TIMEOUT reject.
    // Soft: observe + allow. Quiet (no residual): zero extra work.
    // Issue #3253: dirty_count_ residual (empty pending/locality) is
    // also a production drain face — repair SOLVED + remount leftover.
    SolveResult
    drain_pending_full_solve_before_commit(std::vector<Constraint>* unresolved_out = nullptr);
    void seed_pending_full_solve_root_for_test(std::uint32_t rep) {
        pending_full_solve_roots_.insert(rep);
    }
    // Issue #4251: read-only membership probe so a UF-merge retarget
    // (pending seed must follow r2→r1) is observable without mutating it.
    [[nodiscard]] bool pending_full_solve_root_present_for_test(std::uint32_t rep) const noexcept {
        return pending_full_solve_roots_.count(rep) > 0;
    }
    // Issue #3253: test inject — drop reverse-index so remount-incomplete
    // INSTANCE edges can be observed by production repair reindex.
    void drop_var_to_constraints_entry_for_test(std::uint32_t rep) {
        var_to_constraints_.erase(rep);
    }
    [[nodiscard]] bool var_indexed_for_test(std::uint32_t rep) const {
        return var_to_constraints_.find(rep) != var_to_constraints_.end();
    }
    [[nodiscard]] bool var_constraint_indexed_for_test(std::uint32_t rep, std::size_t idx) const {
        auto it = var_to_constraints_.find(rep);
        if (it == var_to_constraints_.end())
            return false;
        return std::find(it->second.begin(), it->second.end(), idx) != it->second.end();
    }
    // Issue #2900: Agent SolverBudget surface (null/default = current behavior).
    void set_solver_budget(SolverBudget b) noexcept { solver_budget_ = b; }
    void clear_solver_budget() noexcept { solver_budget_ = kSolverBudgetDefault; }
    [[nodiscard]] SolverBudget solver_budget() const noexcept { return solver_budget_; }
    // Issue #2107: synthetic over-limit for Agent tests — next solve_delta
    // returns TIMEOUT with the built worklist as unresolved (no process).
    // Auto-clears after one call. Production code must leave this false.
    void force_next_delta_timeout_for_test(bool v = true) noexcept {
        force_next_delta_timeout_ = v;
    }
    // Issue #2343 / #2548: export a bounded var↔constraint dependency
    // subgraph for Agent self-repair. Seeds from touched / occurrence /
    // let-poly / pending roots union unresolved endpoints + occurrence
    // goal replay misses, then walks var_to_constraints_ (capped).
    // suggested_roots ranked by degree DESC then reason DESC (prefer
    // occurrence / let-poly over plain touched). Parallel
    // suggested_root_reasons_out carries SuggestedRootReason tags.
    // Zero allocation when outs stay empty (caller only invokes on
    // TIMEOUT / non-empty CONFLICT). Caps unchanged (#2548 AC4).
    void export_unresolved_var_constraint_graph(
        const std::vector<Constraint>& unresolved, std::vector<UnresolvedGraphEdge>& edges_out,
        std::vector<std::uint32_t>& suggested_roots_out,
        std::size_t edge_cap = kUnresolvedGraphEdgeCap,
        std::size_t root_cap = kUnresolvedGraphSuggestedRootsCap,
        std::vector<std::uint8_t>* suggested_root_reasons_out = nullptr,
        std::vector<std::uint32_t>* suggested_root_degrees_out = nullptr);
    // Issue #2146: pin clean-reverify scan limit for truncation tests
    // (0 = use adaptive effective_reverify_limit). Production leaves 0.
    void force_reverify_limit_for_test(std::size_t lim = 0) noexcept {
        force_reverify_limit_ = lim;
    }
    // Issue #2260: pin truncated_reverify through the next solve_delta
    // calls (inject / boundary hard-gate). Production leaves false.
    void force_truncated_reverify_for_test() noexcept {
        force_truncated_reverify_sticky_ = true;
        last_reverify_truncated_ = true;
        last_blame_chain_.truncated_reverify = true;
        last_blame_chain_.partial = true;
        if (last_reverify_unscanned_ == 0)
            last_reverify_unscanned_ = 1;
    }
    // Issue #2508: shared gate body. Reads metrics_ (void*) when non-null.
    // Returns true if caller should replace prior result with out_result.
    // CompilerMetrics is not in the signature — header type must not cross
    // the module interface (GCC treats GMF vs impl-unit includes as distinct).
    bool check_truncate_anti_starve_impl(std::vector<Constraint>* unresolved_out, SolveResult prior,
                                         SolveResult& out_result);
    // Issue #2318 / #2508: anti-starvation streak gate after solve_delta_impl.
    // On truncate: ++streak. When streak ≥ AURA_DELTA_TRUNCATE_STREAK_FULL
    // (default 2):
    //   1) If occurrence_goals_ / priority roots live → one goal-priority
    //      reverify with elevated limit (#2508). Recovered → reset streak,
    //      no full solve.
    //   2) Still truncated → full solve() + force-full counter (#2318).
    // Happy path (!truncate): streak=0, zero extra solve work.
    SolveResult check_truncate_anti_starve(std::vector<Constraint>* unresolved_out = nullptr);
    // Issue #2508: one elevated occurrence/let-poly goal reverify pass.
    // Returns true when last_reverify_truncated_ is cleared after the pass.
    // Zero cost when no goals and no priority roots.
    bool try_goal_priority_reverify_before_full() noexcept;
    [[nodiscard]] bool last_reverify_truncated() const noexcept { return last_reverify_truncated_; }
    // Issue #2458: after a successful full ConstraintSystem::solve() on the
    // truncate-commit hard path, clear stale delta-reverify truncation so
    // SolverSnapshot / commit gate see a clean post-fixpoint surface.
    // Does not synthesize a complete blame triple (incomplete non-vacuous
    // blame still fails the gate under production).
    void note_full_solve_cleared_truncation() noexcept {
        last_reverify_truncated_ = false;
        last_reverify_unscanned_ = 0;
        last_blame_chain_.truncated_reverify = false;
        if (last_blame_chain_.complete && last_blame_chain_.missing_provenance_frames == 0)
            last_blame_chain_.partial = false;
        else if (last_blame_chain_.truncated_reverify)
            last_blame_chain_.partial = true;
    }
    // Issue #4174: recover×truncation-clear restore point — snapshot capture
    // and restore. The struct lives with the member declarations above; the
    // capture/restore pair sits next to note_full_solve_cleared_truncation
    // (the clear it compensates).
    void note_recover_truncation_snapshot() noexcept {
        recover_trunc_snap_.valid = true;
        recover_trunc_snap_.reverify_truncated = last_reverify_truncated_;
        recover_trunc_snap_.reverify_unscanned = last_reverify_unscanned_;
        recover_trunc_snap_.blame_truncated_reverify = last_blame_chain_.truncated_reverify;
        recover_trunc_snap_.blame_partial = last_blame_chain_.partial;
    }
    // Issue #4174: restore the staged snapshot (no-op without one). Returns
    // true when a pending snapshot was consumed (rollback actually fired).
    [[nodiscard]] bool restore_recover_truncation_snapshot() noexcept {
        if (!recover_trunc_snap_.valid)
            return false;
        last_reverify_truncated_ = recover_trunc_snap_.reverify_truncated;
        last_reverify_unscanned_ = recover_trunc_snap_.reverify_unscanned;
        last_blame_chain_.truncated_reverify = recover_trunc_snap_.blame_truncated_reverify;
        last_blame_chain_.partial = recover_trunc_snap_.blame_partial;
        recover_trunc_snap_.valid = false;
        return true;
    }
    // Issue #2308: forensic / Agent-visible accessor — true when the
    // last escalate_if_production call took the production full-solve
    // path (delta_timeout_full_solve_total bumped). SolverSnapshot
    // reads this so Agents can detect production escalation end-to-end.
    [[nodiscard]] bool production_escalated() const noexcept { return production_escalated_; }
    [[nodiscard]] std::size_t last_reverify_unscanned() const noexcept {
        return last_reverify_unscanned_;
    }
    // Issue #2146: last adaptive reverify scan limit used by
    // reverify_clean_constraints_for_touched (Agent / tests).
    [[nodiscard]] std::size_t last_reverify_limit_used() const noexcept {
        return last_reverify_limit_used_;
    }
    // Issue #2146: public adaptive budget (base 256 + dirty/occ/let-poly/pending).
    [[nodiscard]] std::size_t reverify_limit() const noexcept { return effective_reverify_limit(); }
    // Issue #536: wire solve_delta touched_roots snapshot +
    // cross-delta conflict hooks to Evaluator counters.
    void set_solve_delta_observability_hooks(std::function<void(std::size_t)> on_snapshot,
                                             std::function<void()> on_conflict) {
        on_touched_roots_snapshot_ = std::move(on_snapshot);
        on_cross_delta_conflict_ = std::move(on_conflict);
    }
    // Issue #466: enable constraint recording in consistent_unify
    // for incremental solve_delta paths (infer_flat_partial).
    void set_delta_record_mode(bool on) noexcept { delta_record_mode_ = on; }
    [[nodiscard]] bool delta_record_mode() const noexcept { return delta_record_mode_; }
    // Issue #690 / #1924: link cross-delta conflicts to the active mutation
    // for blame-chain completeness metrics. typed_mutate / infer_flat_partial
    // must set this before any add_delta / add_deferred_coercion.
    void set_active_mutation_id(std::uint64_t id) noexcept {
        active_mutation_id_ = id;
        // Issue #2147: O(1) coercion provenance context for apply_coercion_map.
        aura::compiler::set_coercion_active_mutation_context(id, active_predicate_cond_node_);
    }
    [[nodiscard]] std::uint64_t active_mutation_id() const noexcept { return active_mutation_id_; }
    // Issue #1529: stamp occurrence predicate + primary affected node
    // onto subsequent add_delta constraints (and blame chain dump).
    void set_active_blame_context(std::uint32_t predicate_cond_node,
                                  std::uint32_t affected_node = 0) noexcept {
        active_predicate_cond_node_ = predicate_cond_node;
        active_affected_node_ = affected_node;
        // Issue #2147: keep TLS coercion context in sync with blame stamps.
        aura::compiler::set_coercion_active_mutation_context(active_mutation_id_,
                                                             predicate_cond_node);
    }
    [[nodiscard]] std::uint32_t active_predicate_cond_node() const noexcept {
        return active_predicate_cond_node_;
    }
    [[nodiscard]] std::uint32_t active_affected_node() const noexcept {
        return active_affected_node_;
    }
    void push_blame_affected_node(std::uint32_t node) noexcept {
        if (node != 0)
            blame_affected_nodes_.push_back(node);
    }
    // Issue #1924 / #2024 / #2307: clear active stamps.
    // preserve_last=true keeps last_blame_chain_ dumpable. Issue #2024:
    // even when preserve_last=false, a *complete* chain is retained
    // (forensic self-evo rollback under dirty cascade). Issue #2307:
    // retained_mutation_id_ / retained_predicate_cond_node_ are
    // FORENSIC-ONLY for occurrence priority (#2307 AC1:
    // occurrence_goals_ is the sole authority). solve_delta_occurrence
    // restores active_mutation_id from retained for #2028 provenance
    // continuity but does not seed the priority worklist from them.
    // Multi-delta occurrence priority is preserved by replaying the
    // live OccurrenceGoal table (epoch == 0 untagged OR epoch ==
    // current_epoch) in solve_delta_occurrence.
    void clear_blame_context(bool preserve_last = false) noexcept {
        // Snapshot continuity anchors before zeroing actives (forensic
        // trail only; not consulted by solve_delta_occurrence after #2307).
        if (active_mutation_id_ != 0)
            retained_mutation_id_ = active_mutation_id_;
        if (active_predicate_cond_node_ != 0)
            retained_predicate_cond_node_ = active_predicate_cond_node_;
        active_mutation_id_ = 0;
        active_predicate_cond_node_ = 0;
        active_affected_node_ = 0;
        blame_affected_nodes_.clear();
        if (!preserve_last) {
            // Keep complete chains across dirty-cascade clears.
            if (!last_blame_chain_.is_complete())
                last_blame_chain_ = {};
            // else: retain frames for Agent rollback / multi-delta blame
        }
    }
    [[nodiscard]] const DeltaBlameChain& last_blame_chain() const noexcept {
        return last_blame_chain_;
    }
    // Issue #2221: test/Agent helpers — force complete or incomplete
    // last_blame_chain without a full infer_flat_partial pass.
    void force_last_blame_incomplete_for_test(std::uint64_t mutation_id = 2221,
                                              std::uint32_t affected_node = 1) noexcept {
        last_blame_chain_ = {};
        last_blame_chain_.root_mutation_id = mutation_id;
        last_blame_chain_.complete = false;
        last_blame_chain_.partial = true;
        DeltaBlameFrame f;
        f.source_mutation_id = mutation_id;
        f.predicate_cond_node = 0; // missing triple → incomplete
        f.affected_node = affected_node;
        f.constraint_index = UINT32_MAX;
        f.kind = 0;
        last_blame_chain_.frames.push_back(f);
        last_blame_chain_.missing_provenance_frames = 1;
    }
    // Issue #4171: force an EMPTY last_blame_chain (frames.empty() &&
    // !complete) — the vacuous face the live-TC fill previously treated as
    // OK even after a real mutate. The blame gate must consult the
    // mutation face (txn_dirty / commit_cs_has_work), not frames.empty()
    // alone.
    void force_last_blame_empty_for_test() noexcept { last_blame_chain_ = {}; }
    void force_last_blame_complete_for_test(std::uint64_t mutation_id = 2221,
                                            std::uint32_t predicate = 7,
                                            std::uint32_t affected_node = 3) noexcept {
        last_blame_chain_ = {};
        last_blame_chain_.root_mutation_id = mutation_id;
        last_blame_chain_.complete = true;
        last_blame_chain_.partial = false;
        last_blame_chain_.truncated_reverify = false;
        last_blame_chain_.missing_provenance_frames = 0;
        DeltaBlameFrame f;
        f.source_mutation_id = mutation_id;
        f.predicate_cond_node = predicate;
        f.affected_node = affected_node;
        f.constraint_index = UINT32_MAX;
        f.kind = 0;
        last_blame_chain_.frames.push_back(f);
    }
    // Issue #2024 / #2307 / #2028: cross-delta continuity anchors
    // captured by clear_blame_context. Agents / tests may read these for
    // blame-chain forensics. solve_delta_occurrence restores
    // active_mutation_id from retained for provenance continuity (#2028)
    // but does not seed occurrence priority from them (#2307 —
    // occurrence_goals_ is the sole authority for priority replay).
    [[nodiscard]] std::uint64_t retained_mutation_id() const noexcept {
        return retained_mutation_id_;
    }
    [[nodiscard]] std::uint32_t retained_predicate_cond_node() const noexcept {
        return retained_predicate_cond_node_;
    }
    // Issue #1877: append MacroIntroduced hygiene frame onto last blame chain
    // (tests + mutate hygiene gate; also auto-pulled on truncation).
    void append_hygiene_blame_frame(std::uint32_t node_id, std::uint64_t mutation_id = 0);
    // Issue #466: mark a type variable root as touched for the
    // post-delta clean-constraint re-verify scan.
    // record_goal: narrowing apply appends an OccurrenceGoal. Replay
    // (#4583) passes false so a re-inject of priority roots does not
    // duplicate the live table. Default true keeps apply call sites.
    void mark_touched_on_delta(aura::core::TypeId var, bool occurrence_narrow = false,
                               bool record_goal = true);
    // Issue #1617: mark a Let-Polymorphism free/instantiated var as a
    // high-priority dirty root for solve_delta worklist + re-generalize.
    void mark_let_poly_dirty(aura::core::TypeId var);
    [[nodiscard]] std::size_t touched_roots_size() const noexcept { return touched_roots_.size(); }
    // Issue #2283: expose the actual touched_roots set so infer_flat_partial
    // can build touched_type_ids from CS touched_roots (in addition to
    // occurrence targets + rebinding type change) for the systematic
    // type_dep_graph_ merge.
    [[nodiscard]] const std::unordered_set<std::uint32_t>& touched_roots() const noexcept {
        return touched_roots_;
    }
    [[nodiscard]] std::size_t let_poly_dirty_roots_size() const noexcept {
        return let_poly_dirty_roots_.size();
    }
    [[nodiscard]] std::size_t occurrence_priority_roots_size() const noexcept {
        return occurrence_priority_roots_.size();
    }
    // Issue #2278: epoch-scoped OccurrenceGoal table API.
    //   - note_occurrence_goal: append (var, refined, pred, mut, epoch)
    //     on narrowing apply. `epoch` is the CS-internal current_epoch_
    //     (set by InferenceEngine::set_cache_epoch). Goals with
    //     epoch == 0 are treated as untagged sentinels and never
    //     pruned (preserves backward compat for tests that don't
    //     thread an explicit epoch).
    //   - prune_occurrence_goals: drop goals with `epoch > 0 &&
    //     epoch < min_epoch` (stale after cache advance). Bumps
    //     occurrence_goal_stale_drop_total metric. Returns the
    //     count of dropped goals.
    //   - occurrence_goals_size / occurrence_goals_for_test: read-only
    //     accessors for tests + Agent diagnostics.
    //   - set_current_epoch / current_epoch: InferenceEngine pushes
    //     the new cache_epoch_ here on advance; mark_touched_on_delta
    //     reads it when stamping occurrence_goals_.
    void note_occurrence_goal(aura::core::TypeId var, aura::core::TypeId refined,
                              std::uint32_t predicate_cond_node, std::uint64_t source_mutation_id,
                              std::uint64_t epoch) noexcept;
    [[nodiscard]] std::size_t prune_occurrence_goals(std::uint64_t min_epoch) noexcept;
    // Issue #2622: drop goals whose predicate_cond_node is in the dirty set
    // (single invalidate authority with predicate_memo). Zero cost when empty.
    [[nodiscard]] std::size_t
    drop_occurrence_goals_for_conds(std::span<const std::uint32_t> cond_nodes) noexcept;
    // Issue #3408: drop goals whose var field equals the given TypeId.
    // Used by Set assignment hygiene to clear stale refinements of the
    // assigned name (I4 «过期窄化仍能用» after set!). Bumps the same
    // occurrence_goal_stale_drop_total counter as the conds variant.
    // Zero cost when occurrence_goals_ is empty.
    [[nodiscard]] std::size_t
    drop_occurrence_goals_for_var_type(aura::core::TypeId var_type) noexcept;
    [[nodiscard]] std::size_t occurrence_goals_size() const noexcept {
        return occurrence_goals_.size();
    }
    [[nodiscard]] const std::vector<OccurrenceGoal>& occurrence_goals_for_test() const noexcept {
        return occurrence_goals_;
    }
    // Issue #3158: AC2 — abort restore-or-clear. Truncates live
    // occurrence_goals_ back to the boundary-entry size so residual
    // narrowing goals added during the failed boundary do not poison
    // the next delta's priority + fingerprint + stamp face. Reuses
    // the live table (no parallel goal table per issue non-goals).
    // If the live table is smaller than the entry baseline (already
    // pruned mid-boundary by steal / densify), no structural write —
    // the smaller live table is the post-prune authority and we let
    // the existing prune_occurrence_goals contract own it. Returns
    // the number of goals dropped (0 if no-op or underflow).
    //
    // Call site: MutationBoundaryGuard abort path (production/Full
    // only), AFTER clear_type_linear_commit_proof_on_abort +
    // clear_coercion_commit_readiness_on_abort, BEFORE any post-abort
    // IR/JIT lookup that could elide on a stale stamp face.
    [[nodiscard]] std::size_t
    restore_or_clear_occurrence_to_entry(std::size_t entry_size) noexcept {
        const auto live = occurrence_goals_.size();
        if (live <= entry_size)
            return 0; // no-op: underflow (already pruned) or exact match
        const auto dropped = live - entry_size;
        occurrence_goals_.resize(entry_size);
        return dropped;
    }

    // Issue #4310: production/Full boundary enter copies the solve face
    // that infer writes beside occurrence goals. Abort truncates the
    // constraint and ADT tables to that high-water and puts the
    // union-find arrays and the four root sets back. Occurrence goals
    // stay on restore_or_clear_occurrence_to_entry.
    struct AbortCsHighWater {
        bool captured = false;
        std::size_t constraints_size = 0;
        std::vector<std::int64_t> parent;
        std::vector<std::uint32_t> rank;
        std::vector<aura::core::TypeId> binding;
        // Issue #4598: solver state. Restored with the test-mirror vectors.
        std::unordered_map<std::uint32_t, UfSlot> uf_sparse;
        std::size_t adt_match_goals_size = 0;
        std::unordered_set<std::uint32_t> touched_roots;
        std::unordered_set<std::uint32_t> occurrence_priority_roots;
        std::unordered_set<std::uint32_t> let_poly_dirty_roots;
        std::unordered_set<std::uint32_t> pending_full_solve_roots;
    };
    [[nodiscard]] AbortCsHighWater snapshot_abort_high_water() const {
        AbortCsHighWater h;
        h.captured = true;
        h.constraints_size = constraints_.size();
        h.parent = parent_;
        h.rank = rank_;
        h.binding = binding_;
        h.uf_sparse = uf_sparse_;
        h.adt_match_goals_size = adt_match_goals_.size();
        h.touched_roots = touched_roots_;
        h.occurrence_priority_roots = occurrence_priority_roots_;
        h.let_poly_dirty_roots = let_poly_dirty_roots_;
        h.pending_full_solve_roots = pending_full_solve_roots_;
        return h;
    }
    void restore_abort_high_water(AbortCsHighWater&& h) noexcept {
        if (!h.captured)
            return;
        if (constraints_.size() > h.constraints_size) {
            constraints_.resize(h.constraints_size);
            if (constraint_dirty_.size() > h.constraints_size)
                constraint_dirty_.resize(h.constraints_size);
            dirty_count_ = 0;
            for (std::size_t i = 0; i < constraint_dirty_.size(); ++i) {
                if (constraint_dirty_[i])
                    ++dirty_count_;
            }
            for (auto it = var_to_constraints_.begin(); it != var_to_constraints_.end();) {
                auto& vec = it->second;
                std::erase_if(vec, [&](std::size_t idx) { return idx >= h.constraints_size; });
                if (vec.empty())
                    it = var_to_constraints_.erase(it);
                else
                    ++it;
            }
        }
        parent_ = std::move(h.parent);
        rank_ = std::move(h.rank);
        binding_ = std::move(h.binding);
        uf_sparse_ = std::move(h.uf_sparse);
        if (adt_match_goals_.size() > h.adt_match_goals_size)
            adt_match_goals_.resize(h.adt_match_goals_size);
        touched_roots_ = std::move(h.touched_roots);
        occurrence_priority_roots_ = std::move(h.occurrence_priority_roots);
        let_poly_dirty_roots_ = std::move(h.let_poly_dirty_roots);
        pending_full_solve_roots_ = std::move(h.pending_full_solve_roots);
    }
    [[nodiscard]] std::size_t constraints_size() const noexcept { return constraints_.size(); }
    [[nodiscard]] std::size_t union_find_size() const noexcept { return parent_.size(); }
    void grow_union_find_for_test() {
        parent_.push_back(-1);
        rank_.push_back(0);
        binding_.push_back({});
    }
    void seed_abort_priority_roots_for_test(std::uint32_t rep) {
        touched_roots_.insert(rep);
        occurrence_priority_roots_.insert(rep);
        let_poly_dirty_roots_.insert(rep);
    }

    // Issue #2644: batch-level TypeVar refined consistency (anti SOLVED-but-drift).
    // Groups occurrence_goals_ by UF rep and checks pairwise consistent_unify
    // / subtype either direction. Returns true when all live goals for the same
    // var agree on refined; false on any pair that fails consistent_unify both
    // ways (drift detected). Zero cost on empty occurrence_goals_ (AC4).
    // Caller decides observe-only (Soft) vs reject (production/Full).
    [[nodiscard]] bool check_occurrence_refined_consistency() noexcept;
    // Issue #2608 / #2896 / #2910: OccurrenceGoal persist / rehydrate.
    // Soft default OFF (zero writes). Production defaults OR Full OR
    // AURA_OCCURRENCE_PERSIST=1 enables; AURA_OCCURRENCE_PERSIST=0 forces off.
    // Cap via AURA_OCCURRENCE_PERSIST_CAP (default 256, soft-cone discipline).
    //   append: copy live goals into side buffer (truncate excess).
    //   rehydrate: if live table empty, restore from buffer (epoch=0
    //   sentinel so prune does not immediately drop them).
    // #2910: densify/steal green stamps freeze CS truth AFTER rehydrate.
    [[nodiscard]] static bool occurrence_persist_enabled() noexcept;
    [[nodiscard]] static std::size_t occurrence_persist_cap() noexcept;
    // Returns number of entries written (0 when disabled / empty goals).
    std::size_t append_occurrence_snapshot(std::uint64_t mutation_id = 0) noexcept;
    // Issue #4533: restamp live occurrence goals onto the session audit mid
    // before the persist snapshot — goals are noted under the AST
    // mutation-log id (set_active_mutation_id), and the persist rows must
    // join the session mid. Production/Full only; non-zero ids only.
    void restamp_occurrence_goals_for_persist(std::uint64_t mid) noexcept;
    // Issue #3170: clear the long-lived occurrence persist buffer
    // (occurrence_persist_log_) without touching live occurrence_goals_.
    // Called on abort / nested / force-rollback paths and when the
    // outermost-success fingerprint guard rejects the snapshot (mismatch
    // → treat as abort). Returns number of entries cleared. Quiet path
    // (no buffer entries) → 0. Used by aura_clear_occurrence_persist_
    // buffer C ABI + clear_occurrence_persist_buffer() wrapper.
    std::size_t clear_occurrence_persist_snapshot() noexcept;
    // Returns number of goals rehydrated (0 when disabled / live non-empty /
    // buffer empty). preferred_mid=0 → latest mid present in buffer.
    std::size_t rehydrate_occurrence_from_persist(std::uint64_t preferred_mid = 0) noexcept;
    // Issue #3004: Full audit / outermost failure discards live provisional
    // goals and restores the last durable persist snapshot (if any).
    // Returns number of live goals dropped. Soft empty → 0.
    std::size_t discard_provisional_occurrence_goals() noexcept;
    [[nodiscard]] std::size_t occurrence_persist_log_size() const noexcept {
        std::lock_guard<std::mutex> lock(occurrence_persist_log_mu_);
        return occurrence_persist_log_.size();
    }
    [[nodiscard]] const std::vector<OccurrencePersistEntry>&
    occurrence_persist_log_for_test() const noexcept {
        return occurrence_persist_log_;
    }
    // Issue #2359: pure epoch-health helpers for query surface.
    // max_epoch: highest goal.epoch in the table (0 when empty).
    // stale_vs_epoch: goals with epoch > 0 && epoch < `epoch` (same
    // predicate as prune_occurrence_goals would drop). Untagged (0)
    // sentinels are never counted stale.
    [[nodiscard]] std::uint64_t occurrence_goals_max_epoch() const noexcept {
        std::uint64_t m = 0;
        for (const auto& g : occurrence_goals_) {
            if (g.epoch > m)
                m = g.epoch;
        }
        return m;
    }
    [[nodiscard]] std::size_t occurrence_goals_stale_vs_epoch(std::uint64_t epoch) const noexcept {
        std::size_t n = 0;
        for (const auto& g : occurrence_goals_) {
            if (g.epoch > 0 && g.epoch < epoch)
                ++n;
        }
        return n;
    }
    void set_current_epoch(std::uint64_t epoch) noexcept { current_epoch_ = epoch; }
    [[nodiscard]] std::uint64_t current_epoch() const noexcept { return current_epoch_; }
    // Issue #2564 / #3005: ADT match goal table API.
    // note: upsert by match_node (cap-enforced). invalidate: drop goals for
    // adt_type_id and push match_node into reverify roots. drain: move
    // reverify roots out for Soft delta / partial recheck. Zero cost when
    // table empty (AC2). #3005: seed_adt_reverify_from_match_nodes covers
    // pattern-node mutate (match in dirty set, ADT type id unchanged).
    void note_adt_match_goal(std::uint32_t match_node, std::uint32_t adt_type_id,
                             std::uint64_t covered_variants_hash) noexcept;
    [[nodiscard]] std::size_t invalidate_adt_goals_for(std::uint32_t adt_type_id) noexcept;
    // Issue #3005: push dirty match NodeIds into reverify roots (pattern
    // mutate). Returns newly inserted count. Zero cost on empty input.
    [[nodiscard]] std::size_t
    seed_adt_reverify_from_match_nodes(const std::vector<std::uint32_t>& nodes) noexcept;
    // Issue #3005: seed subject ADT TypeId into touched + pending_full_solve
    // so solve_delta dep-closure BFS sees the exhaustiveness obligation.
    void note_adt_exhaust_dirty_type(std::uint32_t adt_type_id) noexcept;
    // Issue #3045: under-mark force — insert match NodeIds into reverify
    // roots when the Agent dirtied only a constructor / single arm.
    // Empty input → 0 (Quiet).
    [[nodiscard]] std::size_t
    force_adt_exhaust_undermark_from_match_nodes(const std::vector<std::uint32_t>& nodes) noexcept;
    // Issue #3083: complete seed — every goal whose adt_type_id is in
    // the mutated set enters reverify + pending_full_solve. Empty
    // types / empty table → 0 (AC4).
    [[nodiscard]] std::size_t
    seed_adt_matches_for_dirty_types(const std::vector<std::uint32_t>& adt_type_ids) noexcept;
    [[nodiscard]] std::size_t adt_match_goals_size() const noexcept {
        return adt_match_goals_.size();
    }
    [[nodiscard]] std::size_t adt_reverify_roots_size() const noexcept {
        return adt_reverify_roots_.size();
    }
    [[nodiscard]] const std::vector<AdtMatchGoal>& adt_match_goals_for_test() const noexcept {
        return adt_match_goals_;
    }
    // Drain pending reverify match NodeIds (clears internal set).
    std::vector<std::uint32_t> drain_adt_reverify_roots() noexcept;
    // Absorb TLS pending roots from ADT variant invalidate (static path).
    void absorb_pending_adt_reverify_roots() noexcept;
    // Cap for table (env AURA_ADT_GOAL_TABLE_CAP, default 256).
    [[nodiscard]] static std::size_t adt_goal_table_cap() noexcept;
    // Issue #1871: size of pending full-solve root backlog.
    [[nodiscard]] std::size_t pending_full_solve_roots_size() const noexcept {
        return pending_full_solve_roots_.size();
    }
    // O(1) "is the constraint set dirty?". True iff
    // add_delta has been called since the last clear or solve.
    bool is_dirty() const { return dirty_count_ > 0; }
    // Issue #3757: test-only walk of constraint_dirty_ (private bits).
    // After production partial-clear, dirty_count_==0 must also mean
    // no leftover dirty bits (lockstep with mark_clean).
    [[nodiscard]] bool has_constraint_dirty_bit_for_test() const noexcept {
        for (bool b : constraint_dirty_) {
            if (b)
                return true;
        }
        return false;
    }
    [[nodiscard]] bool pending_full_after_partial_clear_for_test() const noexcept {
        return pending_full_after_partial_clear_;
    }
    // Issue #2180: import dirty constraints + priority roots + blame
    // anchors from a short-lived InferenceEngine CS into the long-lived
    // TypeChecker / Evaluator commit CS so composite_txn_commit can
    // re-run solve_delta_occurrence on real post-partial state.
    void import_delta_marks_from(ConstraintSystem& src);
    // P0-3: same import, with every TypeId/root remapped out of the
    // inference scope's scratch index space first.
    void import_delta_marks_from(ConstraintSystem& src, TypeSink& sink);
    // O(n) clear of dirty flags without removing constraints.
    // Useful when a full solve() has run and we want to reset
    // the delta tracking without losing constraint state.
    void mark_clean() {
        std::fill(constraint_dirty_.begin(), constraint_dirty_.end(), false);
        dirty_count_ = 0;
    }
    // Issue #1414: hash helpers used by
    // CompilerService::solved_delta_cache_ as cache key.
    // compute_dirty_set_hash() hashes the current set of dirty
    // constraints (indices + kind + lhs + rhs). Two dirty sets
    // with the same content hash identically. compute_vars_hash()
    // hashes the current Union-Find state (parent_ + binding_ +
    // rank_) so cache invalidates when bindings change between
    // solve_delta calls. Both helpers are O(n) but cheaper than
    // a full solve_delta worklist scan for small delta sets.
    [[nodiscard]] std::uint64_t compute_dirty_set_hash() const;
    [[nodiscard]] std::uint64_t compute_vars_hash() const;
    void clear();
    aura::core::TypeId fresh_var();
    // Issue #4557: while non-null, fresh_var_named appends each new var
    // (the primitive-env cache records them); adopt_var replays one on a
    // later ConstraintSystem without allocating a registry entry.
    std::vector<aura::core::TypeId>* fresh_log_ = nullptr;
    void adopt_var(aura::core::TypeId id, bool unnamed);
    // Issue #79: variant that takes a name hint, so the resulting type var
    // shows up in error messages as a meaningful name (e.g. 'a' or 'xs')
    // instead of the default '__t<N>'. The hint may be empty.
    aura::core::TypeId fresh_var_named(std::string_view hint);
    // Union-Find core
    aura::core::TypeId find_var(aura::core::TypeId id);
    // Issue #6312: read-only union-find queries without path compression.
    [[nodiscard]] aura::core::TypeId find_var_const(aura::core::TypeId type_id) const noexcept;
    [[nodiscard]] aura::core::TypeId find_const(aura::core::TypeId type_id) const noexcept;
    bool unify(aura::core::TypeId t1, aura::core::TypeId t2);
    aura::core::TypeId find(aura::core::TypeId id); // normalize via Union-Find
    bool consistent_unify(aura::core::TypeId t1, aura::core::TypeId t2);
    bool consistent_subtype(aura::core::TypeId sub, aura::core::TypeId sup);
    // Issue #2607: INSTANCE goal — peel ∀ layers (bounded) then unify.
    // Returns: true = solved; false = hard conflict (non-forall mismatch).
    // Depth-cap hits return true but set *depth_capped_out when provided;
    // callers re-queue the goal so solve_delta ends TIMEOUT (not CONFLICT).
    // Issue #2643: when `hint_out` is non-null and depth-cap fires,
    // consistent_instance fills hint_out->depth_used / depth_cap so the
    // caller can complete the hint (var_rep / poly / site_node) without
    // re-running the recursive peel. Additive parameter — existing
    // callers default to nullptr.
    bool consistent_instance(aura::core::TypeId poly_or_lhs, aura::core::TypeId mono_or_rhs,
                             int depth = 0, bool* depth_capped_out = nullptr,
                             InstanceRepairHint* hint_out = nullptr);
    bool occurs_check(aura::core::TypeId var, aura::core::TypeId ty);
    aura::core::TypeId normalize(aura::core::TypeId id);
};

// ── Ownership Environment (M4 Linear) ──────────────────────
export enum class OwnershipState : std::uint8_t {
    Owned,       // 拥有唯一所有权
    Moved,       // 所有权已转移
    Borrowed,    // 被不可变借用中
    MutBorrowed, // 被可变借用中
};

export struct OwnershipNote {
    aura::ast::NodeId node;
    std::string message;
    std::string kind; // "use-after-move" | "double-borrow" | "leaked-linear" | "invalid-state"
    // Issue #260: link post-mutation notes to MutationLog + BlameInfo.
    std::optional<std::uint64_t> source_mutation_id;
    std::optional<aura::diag::BlameInfo> blame;
};

export class OwnershipEnv {
    std::vector<std::unordered_map<std::string, OwnershipState, aura::core::TransparentStringHash,
                                   std::equal_to<>>>
        scopes_;
    // Tracks which variable bindings have had structural mutations applied
    // and need ownership re-validation on the next validate pass.
    std::unordered_set<std::string, aura::core::TransparentStringHash, std::equal_to<>>
        ownership_dirty_;

public:
    explicit OwnershipEnv() { scopes_.emplace_back(); }

    void push_scope() { scopes_.emplace_back(); }
    void pop_scope() {
        if (scopes_.size() > 1)
            scopes_.pop_back();
    }

    void mark(const std::string& name, OwnershipState st) {
        // Always write to the current (innermost) scope.
        // This ensures that when the scope ends (pop_scope), the outer scope's
        // original state is restored — critical for lexical borrow scoping.
        scopes_.back()[name] = st;
    }

    OwnershipState get(const std::string& name) const {
        for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
            auto f = it->find(name);
            if (f != it->end())
                return f->second;
        }
        return OwnershipState::Owned; // unknown vars assumed Owned
    }

    // Can read the variable (owned or imm-borrowed)
    bool can_use(const std::string& name) const {
        auto st = get(name);
        return st == OwnershipState::Owned || st == OwnershipState::Borrowed;
    }

    // Can move the variable (only if fully owned, no outstanding borrows)
    bool can_move(const std::string& name) const { return get(name) == OwnershipState::Owned; }

    // Can drop the variable (only if fully owned)
    bool can_drop(const std::string& name) const { return get(name) == OwnershipState::Owned; }

    // Can imm-borrow (allowed if owned or already imm-borrowed)
    bool can_borrow(const std::string& name) const {
        auto st = get(name);
        return st == OwnershipState::Owned || st == OwnershipState::Borrowed;
    }

    // Can mut-borrow (only if owned, exclusive access)
    bool can_mut_borrow(const std::string& name) const {
        return get(name) == OwnershipState::Owned;
    }

    std::string state_name(OwnershipState st) const {
        switch (st) {
            case OwnershipState::Owned:
                return "owned";
            case OwnershipState::Moved:
                return "moved";
            case OwnershipState::Borrowed:
                return "borrowed";
            case OwnershipState::MutBorrowed:
                return "mut-borrowed";
        }
        return "unknown";
    }

    // ── Ownership Dirt Tracking ───────────────────────────────
    // After structural mutations, mark affected bindings as ownership-dirty.
    void mark_ownership_dirty(const std::string& name) { ownership_dirty_.insert(name); }
    void mark_ownership_dirty_subtree(const std::vector<std::string>& names) {
        for (auto& n : names)
            ownership_dirty_.insert(n);
    }
    bool is_ownership_dirty(const std::string& name) const {
        return ownership_dirty_.count(name) > 0;
    }
    void clear_ownership_dirty() { ownership_dirty_.clear(); }
    const std::unordered_set<std::string, aura::core::TransparentStringHash, std::equal_to<>>&
    ownership_dirty_bindings() const {
        return ownership_dirty_;
    }

    // ── Post-Mutation Ownership Validation ────────────────────
    // Walks the AST within the dirty set, re-simulates ownership flow,
    // and reports any violations. Returns true if all checks pass.
    static bool validate_ownership(
        const aura::ast::FlatAST& flat, const aura::ast::StringPool& pool, aura::ast::NodeId root,
        const std::unordered_set<std::string, aura::core::TransparentStringHash, std::equal_to<>>&
            dirty_bindings,
        std::vector<OwnershipNote>& notes_out);

    // Issue #117: full re-simulation mode. Walks the AST to
    // discover ALL linear-typed bindings (not just dirty ones)
    // and validates them as a single pass. Slower than the
    // dirty-only mode, but catches:
    //   - cross-function ownership flows (linear passed as
    //     argument to another function, where the callee
    //     moves it but the caller's dirty set doesn't include
    //     the callee's locals)
    //   - closure-captured linear resources (the closure
    //     body moves the captured value, but the closure
    //     itself isn't in the dirty set)
    //   - global-scope linear bindings (let-bound at top
    //     level, no enclosing scope to mark them as leaked
    //     in the dirty-only path)
    //
    // The function uses the type_id_ field on FlatAST (populated
    // by a prior infer_flat call) to discover linear-typed
    // bindings. The caller is expected to have run infer_flat
    // before calling this.
    //
    // Issue #1387/#1410/#1417: discovers type-driven linear
    // bindings (value / Let type_id registered via
    // `register_linear` / `linear_of`, plus TypeAnnotation
    // type-name lookup), not just syntactic `(Linear ...)`
    // wrappers. Sources are combined via set union
    // (defense in depth). Move/drop paths clear Owned so
    // properly consumed bindings do not report leaked-linear.
    //
    // The `reg` parameter is REQUIRED (not defaulted). Old 3-arg
    // callers fail to compile, which is the intended signal that
    // the silent-fallback code path is being removed.
    static bool validate_ownership_full(const aura::ast::FlatAST& flat,
                                        const aura::ast::StringPool& pool,
                                        const aura::core::TypeRegistry& reg, aura::ast::NodeId root,
                                        std::vector<OwnershipNote>& notes_out);

    // Internal: shared implementation of the post-hoc ownership
    // walk. Public callers should use validate_ownership or
    // validate_ownership_full. Kept separate so the two
    // discovery paths can share the same walk.
    static bool validate_ownership_impl(
        const aura::ast::FlatAST& flat, const aura::ast::StringPool& pool, aura::ast::NodeId root,
        const std::unordered_set<std::string, aura::core::TransparentStringHash, std::equal_to<>>&
            dirty_bindings,
        std::vector<OwnershipNote>& notes_out);
};

// Issue #1531: AST-level linear escape re-analysis for dirty
// bindings (pairs OwnershipEnv validation with escape sites:
// Call args, Lambda returns, CellSet/Hash-style stores).
export struct LinearEscapeAnalysisResult {
    std::size_t bindings_scanned = 0;
    std::size_t escape_sites = 0;
    std::size_t escape_reanalysis_hits = 0;
    std::size_t dirty_revalidate_hits = 0;
    std::size_t escape_while_borrowed = 0;
    std::size_t escape_after_move = 0;
    // Issue #2263: binding names that must not elide MoveOp at lower.
    std::unordered_set<std::string> escape_after_move_bindings;
    std::unordered_set<std::string> escape_while_borrowed_bindings;
};

// Issue #1875: compact escape summary for IR consumers after
// post-mutation OwnershipEnv validation (dirty + full paths).
// Issue #2263: published to ownership_escape_lowering_gate for MoveOp.
export struct OwnershipEscapeSummary {
    std::size_t dirty_bindings = 0;
    std::size_t escape_sites = 0;
    std::size_t violations = 0;
    bool full_pass_ran = false;
    bool dirty_pass_ran = false;
    LinearEscapeAnalysisResult escape;

    // True when binding is known escape-after-move or escape-while-borrowed.
    [[nodiscard]] bool blocks_move_elision(std::string_view name) const {
        if (name.empty())
            return false;
        const std::string key(name);
        return escape.escape_after_move_bindings.count(key) > 0 ||
               escape.escape_while_borrowed_bindings.count(key) > 0;
    }
};

// Walk dirty linear bindings and report escape-related ownership
// violations into notes_out (kinds: "escape-while-borrowed",
// "escape-after-move"). Returns false if any violation found.
// Always fills `out` counters for metrics.
export bool analyze_linear_escape_for_dirty(
    const aura::ast::FlatAST& flat, const aura::ast::StringPool& pool, aura::ast::NodeId root,
    const std::unordered_set<std::string, aura::core::TransparentStringHash, std::equal_to<>>&
        dirty_bindings,
    std::vector<OwnershipNote>& notes_out, LinearEscapeAnalysisResult& out);

// Issue #2563 / #2612 / #2623: cross-closure free-capture linear escape discovery.
// Scans Lambda sites (cone-capped) for free uses of dirty linear bindings that
// are not lambda params. Soft default depth 1 skips nested Lambda interiors
// (outer for-loop still visits nested Lambda nodes whose id is in range).
// production_defaults default depth 2; AURA_LINEAR_CROSS_CLOSURE_DEPTH 0..3
// (0 = disable / zero cost; hard max 3). Nested entry from body walk so
// free-captures under nested closures remain discoverable when nested node
// ids fall outside the cone id window. Truncation under hard is fail-closed
// at the caller (#2623). Returns true when no escape sites found.
// cone_cap=0 → scan full size.
export struct CrossClosureEscapeResult {
    std::size_t sites_scanned = 0;       // Lambda nodes visited (top-level loop)
    std::size_t escape_sites = 0;        // free dirty linear captures
    std::size_t nodes_scanned = 0;       // AST nodes walked (cone-bounded)
    std::size_t cap_truncations = 0;     // 1 if cone_cap truncated workspace
    std::size_t depth_cap = 1;           // effective depth (0..3) for this run
    std::size_t depth2_entries = 0;      // nested Lambda bodies entered (#2612/#2623)
    std::size_t depth2_escape_sites = 0; // escapes found at nested depth only
};

export bool discover_cross_closure_linear_escapes(
    const aura::ast::FlatAST& flat, const aura::ast::StringPool& pool,
    const std::unordered_set<std::string, aura::core::TransparentStringHash, std::equal_to<>>&
        dirty_bindings,
    std::size_t cone_cap, CrossClosureEscapeResult& out);

// Issue #1458: discover linear-related bindings under a subtree
// for post-mutate rebind/set-body ownership validation.
// Issue #4936: the linear-op tree walk. Exported so a test can run it;
// infer still calls this same function.
export bool subtree_has_linear_ops(const aura::ast::FlatAST& flat, aura::ast::NodeId root);

export void discover_linear_bindings_in_subtree(
    const aura::ast::FlatAST& flat, const aura::ast::StringPool& pool, aura::ast::NodeId root,
    std::unordered_set<std::string, aura::core::TransparentStringHash, std::equal_to<>>& out);

// Issue #281: moved to the module interface so the
// InferenceEngine's predicate memo can use it as a value
// type. The struct is unchanged from the pre-#281 .cpp
// declaration (var_name, refined_type, is_negation).
export struct OccurrenceInfoFlat {
    std::string var_name;
    aura::core::TypeId refined_type;
    bool is_negation = false;
    // Issue #342: provenance fields. The predicate
    // name (e.g. "number?", "string?") and the source
    // cond NodeId are recorded so subsequent
    // diagnostics can attach a BlameInfo with the
    // Narrowing party. Pre-#342 only the var_name +
    // refined_type were tracked; post-mutation or
    // error path diagnostics couldn't point to the
    // specific predicate that produced the
    // narrowing.
    //
    // source_cond_id: 0 = no source (defensive;
    // should always be set in the normal path).
    std::string predicate_name;
    std::uint32_t source_cond_id = 0;
};
export class InferenceEngine {
    aura::core::TypeRegistry& reg_;
    aura::diag::DiagnosticCollector& diag_;
    ConstraintSystem cs_;
    TypeEnv env_;
    OwnershipEnv ownership_env_;
    aura::diag::SourceLocation cur_loc_; // location of expression being checked

    // Issue #79: strict type-check mode. In strict mode, cross-type
    // coercions (Int ↔ String, Int ↔ Bool, Float ↔ String) are reported
    // as TypeError instead of being silently coerced. Plumbed from
    // TypeChecker::infer_flat.
    bool strict_ = false;

    // Issue #103: permissive (LLM-friendly) mode. When true and
    // strict_ is false, inference errors degrade gracefully — the
    // constraint solver reports a Warning (not TypeError) and the
    // synthesized type falls back to Dynamic instead of aborting.
    // Goal: the LLM's first try at a function passes typecheck
    // (with caveats) rather than being blocked by a strict failure.
    // Strict mode wins: in strict mode, this flag has no effect
    // and errors are still TypeError.
    bool permissive_ = true;

    // Issue #2992: 3-level ground-type diagnostic knob. Distinct from
    // Issue #103 `permissive_` (solver TIMEOUT policy). Default
    // Balanced. set_strict(true) still wins (effective Strict).
    GradualPermissiveness gradual_permissiveness_ = gradual_permissiveness_from_env();

    // Issue #4397: evaluator primitive table, without importing the evaluator.
    // Null (unit tests, lowering) still reports UnboundVariable.
    bool (*registered_prim_probe_)(const void* ctx, std::string_view name) noexcept = nullptr;
    const void* registered_prim_ctx_ = nullptr;
    // Issue #4587: host top_env names. Seeded as Dynamic when the workspace
    // flat does not already give them a type. Empty for unit tests.
    std::vector<std::string> host_visible_names_;
    // Issue #4682 fix 3: prebuilt filtered set shared from the TypeChecker
    // (rebuilt only when the host names change). Non-null => seed installs
    // a TypeEnv fallback instead of binding every name.
    std::shared_ptr<const TypeEnv::HostNameSet> host_name_set_;
    // Issue #5300: names the vector seed actually bound as Dynamic in the
    // outermost scope. The full recheck does not install host_fallback_,
    // so a call of one of these is an unknown host helper, not a proven
    // Any. An inner binding is excluded at the call site.
    TypeEnv::HostNameSet seeded_host_dyn_;

    // ADT constructors are looked up via TypeRegistry::get_adt_constructors().
    // Issue #5938: parametric ADTs need a concrete Variant instance per
    // constructor call (`(Box Int)` distinct from `(Box String)`), so the
    // constructor definition and the instance cache live here.
    struct AdtCtorDef {
        std::string adt_name;
        std::vector<std::string> param_names;
        std::vector<aura::core::TypeId> param_vars;
        std::vector<aura::core::TypeId> field_types;
        std::vector<std::string> variant_names;
        std::vector<std::vector<aura::core::TypeId>> variant_fields;
    };
    std::unordered_map<std::string, AdtCtorDef, aura::core::TransparentStringHash, std::equal_to<>>
        ctor_defs_;
    std::unordered_map<std::string, aura::core::TypeId> adt_instances_;
    // Issue #5939 / #6308: element types for container instances keyed by
    // full (generation, index) TypeId so reclaimed indices cannot collide.
    static constexpr std::uint64_t container_type_key(aura::core::TypeId tid) noexcept {
        return (static_cast<std::uint64_t>(tid.generation) << 32U) |
               static_cast<std::uint64_t>(tid.index);
    }
    std::unordered_map<std::uint64_t, aura::core::TypeId> vector_elems_;
    struct HashKv {
        aura::core::TypeId key{};
        aura::core::TypeId val{};
    };
    std::unordered_map<std::uint64_t, HashKv> hash_kv_;
    // Issue #6310: fail-fast duplicate primitive registration tracker.
    std::unordered_set<std::string, aura::core::TransparentStringHash, std::equal_to<>>
        registered_primitives_;
    // Issue #6311: recursion depth guard for synthesize_flat / check_flat.
    static constexpr std::uint32_t kMaxAstRecursionDepth = 512U;
    std::uint32_t ast_recursion_depth_ = 0;
    std::optional<aura::core::TypeId>
    synthesize_flat_container_call(aura::ast::FlatAST& flat, const aura::ast::StringPool& pool,
                                   aura::ast::NodeView v);
    // Issue #5941: resolve a canonical type expression (`Int`, `(List Int)`,
    // `(-> Int Int)`, `(Hash String Int)`, an ADT application, …). Reports
    // an unknown name (with a did-you-mean) when `report` is set.
    std::optional<aura::core::TypeId> resolve_type_spec(std::string_view spec, bool report,
                                                        aura::diag::SourceLocation loc);
    // Issue #5941: instantiate an ADT definition with concrete type args.
    aura::core::TypeId instantiate_adt_instance(const AdtCtorDef& def,
                                                const std::vector<aura::core::TypeId>& args);
    // Issue #5941: resolved type of a TypeAnnotation node (simple or compound).
    aura::core::TypeId annotation_type(aura::ast::FlatAST& flat, const aura::ast::StringPool& pool,
                                       aura::ast::NodeId id, bool report);
    // Issue #3698: check_flat Let/Define annotation lookup door (reports
    // unknown names). Kept as its own name for the source-cite gate.
    aura::core::TypeId annotation_type_of(aura::ast::FlatAST& flat,
                                          const aura::ast::StringPool& pool,
                                          aura::ast::NodeId node_id);
    aura::core::TypeId container_instance_type(aura::core::TypeTag tag, std::string_view prefix,
                                               std::string_view suffix);
    // Issue #5938: subject type of the innermost __match_tmp being
    // synthesized, so pattern bindings can take their field types from the
    // ADT variant instead of the tag-list extraction expression.
    std::vector<aura::core::TypeId> active_match_subjects_;
    std::optional<aura::core::TypeId>
    synthesize_flat_adt_ctor_call(aura::ast::FlatAST& flat, const aura::ast::StringPool& pool,
                                  aura::ast::NodeView v);
    std::optional<aura::core::TypeId> match_binding_field_type(const aura::ast::FlatAST& flat,
                                                               const aura::ast::StringPool& pool,
                                                               aura::ast::NodeId node_id) const;

    // Issue #280: most recent IfExpr's narrowing evidence bitmask.
    // Bit assignments (match the bitmask tests in tests/test_issue_280.cpp):
    //   kNarrowNumber = 1 << 0   (number? / integer?)
    //   kNarrowString = 1 << 1   (string?)
    //   kNarrowBool   = 1 << 2   (boolean?)
    //   kNarrowVoid   = 1 << 3   (null? / void?)
    //   kNarrowPair   = 1 << 4   (pair?)
    //   kNarrowList   = 1 << 5   (list?)
    //   kNarrowFloat  = 1 << 6   (float?)
    //   kNarrowHash   = 1 << 7   (hash?)
    //   kNarrowSymbol = 1 << 8   (symbol?)
    //   kNarrowProc   = 1 << 9   (procedure?)
    //   kNarrowCustom = 1 << 10  (type? "Name")
    std::uint32_t last_if_narrowing_ = 0;
    // Issue #691: predicate cond NodeId from the most recent
    // occurrence-narrowing context (for CoercionMap blame).
    std::uint32_t last_predicate_cond_id_ = 0;
    void add_deferred_coercion(const aura::ast::FlatAST& flat, aura::ast::NodeId parent,
                               std::uint32_t child_index, aura::ast::NodeId original_child,
                               std::uint32_t type_tag, std::uint32_t type_id,
                               std::uint32_t src_line, std::uint32_t src_col,
                               std::uint64_t explicit_source_mutation_id = 0,
                               std::uint32_t explicit_predicate_cond_node = 0,
                               std::uint32_t explicit_narrow_evidence = 0);

public:
    // Issue #79: set strict mode. Called by TypeChecker::infer_flat
    // before delegating to the engine. Issue #3202: also syncs CS unify mode.
    void set_strict(bool s) {
        strict_ = s;
        cs_.set_unify_gradual_mode(effective_gradual_permissiveness());
    }

    // Issue #103: set permissive mode. Default is true. Set to
    // false to opt into the old behavior (error on constraint
    // solve failure, even in non-strict mode). Strict mode
    // (set_strict(true)) always wins — strict+permissive = strict.
    void set_permissive(bool p) { permissive_ = p; }

    // Issue #2992: AURA_GRADUAL_PERMISSIVENESS knob (permissive|
    // balanced|strict). Default Balanced. set_strict(true) wins.
    // Issue #3202: also syncs CS unify mode for Production hard-reject.
    void set_gradual_permissiveness(GradualPermissiveness p) noexcept {
        gradual_permissiveness_ = p;
        cs_.set_unify_gradual_mode(effective_gradual_permissiveness());
    }
    [[nodiscard]] GradualPermissiveness gradual_permissiveness() const noexcept {
        return gradual_permissiveness_;
    }
    [[nodiscard]] GradualPermissiveness effective_gradual_permissiveness() const noexcept {
        // Issue #3430: production_defaults is Strict without waiting for
        // Hard-gate set_strict (I1 residual of #3202). Soft / Off keep
        // set_strict / env Balanced.
        if (aura::compiler::typed_audit::production_defaults_active())
            return GradualPermissiveness::Strict;
        return strict_ ? GradualPermissiveness::Strict : gradual_permissiveness_;
    }
    void maybe_report_ground_inconsistency(aura::core::TypeId inferred,
                                           aura::core::TypeId expected);

    // Issue #168 Phase 1: set the cache epoch. CompilerService
    // calls this before every infer_flat with the current
    // mutation_epoch_ (#166). The engine uses it to gate the
    // Issue #2286: getter was placed in wrong class (InferenceEngine at
    // line 828, not TypeChecker at line 1568). The real TypeChecker
    // getter is added separately below at the TypeChecker struct.
    void set_cache_epoch(std::uint64_t epoch) {
        // Issue #2065: when the epoch advances, clear ConstraintSystem's
        // processed_roots_this_epoch_ so roots from prior epochs can be
        // re-collected by collect_for_root (InferenceEngine owns cs_).
        if (epoch != cache_epoch_) {
            cs_.clear_processed_roots_this_epoch();
            // Issue #2278: tag the new epoch + prune stale
            // OccurrenceGoal entries (epoch > 0 && epoch < new_epoch).
            // Untagged goals (epoch == 0) survive — they predate the
            // epoch-aware path or were recorded from a CS context
            // that never set current_epoch_. Replay path in
            // solve_delta_occurrence pulls live goals back into the
            // priority worklist (AC1: survives clear_blame_context).
            cs_.set_current_epoch(epoch);
            cs_.prune_occurrence_goals(epoch);
        }
        // Issue #2065: when the epoch advances, clear ConstraintSystem's
        // processed_roots_this_epoch_ so roots from prior epochs can be
        // re-collected by collect_for_root (InferenceEngine owns cs_).
        if (epoch != cache_epoch_) {
            cs_.clear_processed_roots_this_epoch();
            // Issue #2278: tag the new epoch + prune stale
            // OccurrenceGoal entries (epoch > 0 && epoch < new_epoch).
            // Untagged goals (epoch == 0) survive — they predate the
            // epoch-aware path or were recorded from a CS context
            // that never set current_epoch_. Replay path in
            // solve_delta_occurrence pulls live goals back into the
            // priority worklist (AC1: survives clear_blame_context).
            cs_.set_current_epoch(epoch);
            cs_.prune_occurrence_goals(epoch);
        }
        cache_epoch_ = epoch;
    }
    // Issue #258: forward the metrics pointer to the
    // ConstraintSystem so solve_delta timing accumulates
    // into CompilerMetrics::delta_solve_time_us.
    // Issue #1420: also keep a local copy for bidirectional
    // check_flat_call counters (compile_bidirectional_*).
    void set_metrics(void* m) {
        metrics_ = m;
        cs_.set_metrics(m);
    }
    // Issue #4397: a primitive the evaluator registered but this env did not
    // give a signature typechecks as Dynamic instead of UnboundVariable.
    void set_registered_prim_probe(bool (*probe)(const void* ctx, std::string_view name) noexcept,
                                   const void* ctx) noexcept {
        registered_prim_probe_ = probe;
        registered_prim_ctx_ = ctx;
    }
    // Issue #4587: copied onto the short-lived engine before seed.
    void set_host_visible_names(std::vector<std::string> names) {
        host_visible_names_ = std::move(names);
    }
    void set_host_name_set(std::shared_ptr<const TypeEnv::HostNameSet> s) {
        host_name_set_ = std::move(s);
    }
    // Issue #536: forward solve_delta observability hooks.
    void set_solve_delta_observability_hooks(std::function<void(std::size_t)> on_snapshot,
                                             std::function<void()> on_conflict) {
        cs_.set_solve_delta_observability_hooks(std::move(on_snapshot), std::move(on_conflict));
    }
    // Issue #690 / #1924: mutation-scoped touched_roots seeding for
    // infer_flat_partial structural typed mutation.
    void set_active_mutation_id(std::uint64_t id) noexcept { cs_.set_active_mutation_id(id); }
    [[nodiscard]] std::uint64_t active_mutation_id() const noexcept {
        return cs_.active_mutation_id();
    }
    // Issue #1529 / #1924: forward blame provenance context to ConstraintSystem.
    void set_active_blame_context(std::uint32_t predicate_cond_node,
                                  std::uint32_t affected_node = 0) noexcept {
        cs_.set_active_blame_context(predicate_cond_node, affected_node);
    }
    [[nodiscard]] std::uint32_t active_predicate_cond_node() const noexcept {
        return cs_.active_predicate_cond_node();
    }
    [[nodiscard]] std::uint32_t active_affected_node() const noexcept {
        return cs_.active_affected_node();
    }
    void push_blame_affected_node(std::uint32_t node) noexcept {
        cs_.push_blame_affected_node(node);
    }
    void clear_blame_context(bool preserve_last = false) noexcept {
        cs_.clear_blame_context(preserve_last);
    }
    [[nodiscard]] const DeltaBlameChain& last_blame_chain() const noexcept {
        return cs_.last_blame_chain();
    }
    // Issue #2221: test injects for composite blame-complete gate.
    void force_last_blame_incomplete_for_test(std::uint64_t mutation_id = 2221,
                                              std::uint32_t affected_node = 1) noexcept {
        cs_.force_last_blame_incomplete_for_test(mutation_id, affected_node);
    }
    void force_last_blame_complete_for_test(std::uint64_t mutation_id = 2221,
                                            std::uint32_t predicate = 7,
                                            std::uint32_t affected_node = 3) noexcept {
        cs_.force_last_blame_complete_for_test(mutation_id, predicate, affected_node);
    }
    // Issue #2024: cross-delta continuity anchors.
    [[nodiscard]] std::uint64_t retained_mutation_id() const noexcept {
        return cs_.retained_mutation_id();
    }
    [[nodiscard]] std::uint32_t retained_predicate_cond_node() const noexcept {
        return cs_.retained_predicate_cond_node();
    }
    [[nodiscard]] std::size_t constraint_touched_roots_size() const noexcept {
        return cs_.touched_roots_size();
    }
    // Issue #1414: expose ConstraintSystem so
    // CompilerService::solve_delta_cached can compute the
    // (dirty_set_hash, vars_hash) cache key. Read-only-ish
    // (callers should not mutate cs_ state directly — use the
    // public ConstraintSystem methods or TypeChecker wrappers).
    [[nodiscard]] ConstraintSystem& constraint_system() noexcept { return cs_; }
    [[nodiscard]] const ConstraintSystem& constraint_system() const noexcept { return cs_; }
    // P0-3: the engine's UF view of a type, used by TypeSink before it
    // leaves the scratch scope. Mirrors root normalize in synthesize_flat.
    [[nodiscard]] aura::core::TypeId normalize_for_sink(aura::core::TypeId type_id) {
        return cs_.normalize(type_id);
    }
    void seed_mutation_touched_roots(const aura::ast::FlatAST& flat,
                                     const aura::ast::StringPool& pool,
                                     const std::vector<aura::ast::NodeId>& occurrence_targets,
                                     std::uint64_t mutation_id);
    std::uint64_t epoch_invalidations() const { return epoch_invalidations_; }

    // Issue #283 follow-up #5: bidirectional-mode flag. When
    // true (default), check_flat's If branch applies Occurrence
    // Typing narrowing. When false, check_flat falls back to
    // the original uniform check (no narrowing). CompilerService
    // sets this from its own bidirectional_mode_ before each
    // infer_flat call.
    void set_bidirectional_mode(bool b) noexcept { bidirectional_mode_ = b; }
    bool bidirectional_mode() const noexcept { return bidirectional_mode_; }

    // Issue #281: predicate memoization stats accessors. Test/
    // observability can read these to verify the memo is doing
    // useful work (high hit rate = same-condition re-analysis
    // being skipped).
    std::uint64_t predicate_memo_hits() const noexcept { return predicate_memo_hits_; }
    std::uint64_t predicate_memo_misses() const noexcept { return predicate_memo_misses_; }
    std::uint64_t predicate_memo_evictions() const noexcept { return predicate_memo_evictions_; }
    // Issue #1872: partial LRU overflow evictions (vs epoch wholesale).
    std::uint64_t predicate_memo_partial_evictions() const noexcept {
        return predicate_memo_partial_evictions_;
    }
    // Issue #1923: count of targeted (affected-set) memo invalidations.
    std::uint64_t predicate_memo_targeted_invalidations() const noexcept {
        return predicate_memo_targeted_invalidations_;
    }
    // Issue #2068: selective predicate-memo invalidation counter. Bumped
    // by invalidate_predicate_memo_for_var_names (drops only entries that
    // mention affected SymIds) + invalidate_predicate_memo_for_min_gen
    // (drops entries with epoch < min_gen).
    std::uint64_t predicate_memo_selective_invalidate_total() const noexcept {
        return predicate_memo_selective_invalidate_total_;
    }
    std::size_t predicate_memo_size() const noexcept { return predicate_memo_.size(); }
    // Issue #2359: pure scan — count memo entries whose stored epoch
    // does not match the live cache_epoch_ (stale-vs-epoch lag after
    // epoch advance without selective invalidate / prune). Zero cost
    // when the memo is empty; O(n) bounded by PREDICATE_MEMO_MAX_ENTRIES.
    [[nodiscard]] std::size_t predicate_memo_stale_vs_epoch() const noexcept {
        std::size_t n = 0;
        for (const auto& e : predicate_memo_) {
            if (e.second.epoch != cache_epoch_)
                ++n;
        }
        return n;
    }
    // Issue #434: per-node occurrence dirty recovery.
    // Returns the lifetime total of narrowing
    // re-analyses triggered by dirty If nodes.
    std::uint64_t narrowing_dirty_recovery() const noexcept { return narrowing_dirty_recovery_; }

    // Issue #280: capture narrowing evidence from the most
    // recent IfExpr synthesize. Bitmask values are defined
    // below (kNarrowString = 1 << 1, kNarrowNumber = 1 << 2,
    // etc.). When no narrowing was applied the value is 0.
    //
    // Lowering queries this in flatten_expr_if's Branch emit
    // so the resulting Branch instruction can carry a hint
    // to DeadCoercionEliminationPass / JIT.
    void set_last_narrowing_evidence(std::uint32_t mask) noexcept { last_if_narrowing_ = mask; }
    std::uint32_t last_narrowing_evidence() const noexcept { return last_if_narrowing_; }

public:
    using DeclaredModuleMap =
        std::unordered_map<std::string, std::string, aura::core::TransparentStringHash,
                           std::equal_to<>>;
    using DeclaredSigMap = std::unordered_map<std::string, aura::core::TypeId,
                                              aura::core::TransparentStringHash, std::equal_to<>>;
    // declared_modules: name → module_path, 用于跨模块错误定位.
    // Issue #5533: pointer into the caller's map. The engine only reads it.
    const DeclaredModuleMap* declared_modules_ = nullptr;

    // declared_sigs: name → TypeId, for binding declared type
    // signatures (from inject_type_sigs) to the env. We pass this
    // explicitly instead of relying on the registry's __decl_ name
    // scan, because after TypeId interning multiple names can map
    // to the same TypeId and the last writer wins the name field.
    // (See #77 regression follow-up: the 312-5 test in
    // test_regression.py / test_aura_type_multi_func failed because
    // add/mul dedup'd to one entry, mul's name overwrote add's.)
    // Issue #5533: pointer, same lifetime rule as declared_modules_.
    const DeclaredSigMap* declared_sigs_ = nullptr;

    // Issue #5321: innermost node being synthesized (diagnostic attribution).
    aura::ast::NodeId cur_node_ = ~0u;
    aura::ast::NodeId cur_node() const noexcept { return cur_node_; }

    // Issue #5321: engine-side filter for the production TypeError scan.
    // nullptr keeps the historical behaviour (every diagnostic counts).
    const std::unordered_set<std::uint32_t>* diag_scope_nodes_ = nullptr;
    const std::unordered_set<std::uint64_t>* diag_scope_locs_ = nullptr;
    void set_diag_scope(const std::unordered_set<std::uint32_t>* nodes,
                        const std::unordered_set<std::uint64_t>* locs) noexcept {
        diag_scope_nodes_ = nodes;
        diag_scope_locs_ = locs;
    }

    // Issue #72: per-engine incremental typecheck stats.
    // Accumulated on TypeChecker (via stats()) for visibility.
    struct InnerStats {
        std::uint64_t cache_hits = 0;
        std::uint64_t cache_misses = 0;
        std::uint64_t stale_cache = 0;
        // Issue #412: cache hits rescued by the gen check.
        // Pre-#412 these were counted as stale_cache (the
        // free_vars check rejected them). Post-#412 the
        // generation counter confirms the binding structure
        // didn't change, so the polymorphic TYPE_VAR
        // children are still valid for this query. The
        // gen_saved / (stale_cache + gen_saved) ratio
        // measures the improvement.
        std::uint64_t gen_saved = 0;
        // Issue #412 follow-up #1: per-binding gen
        // rescues. Bumped when the cache hit path
        // accepts an entry because the per-binding gen
        // matches (the global gen had advanced but THIS
        // binding hadn't changed). Finer than the
        // global gen alone.
        std::uint64_t per_binding_gen_hits = 0;
        // Issue #386: deep integration of Occurrence
        // Typing narrowing into the inference core.
        // 3 observability counters that measure the
        // application paths the engine took. The full
        // #386 scope is wiring narrowing into the
        // let/if/combined paths, strengthening
        // consistent_unify for refined types, and
        // leveraging per-node occurrence-dirty for
        // targeted re-analysis. This scope-limited
        // slice ships the wiring + observability:
        //   - narrowing_applied_total: count of
        //     times narrowing was successfully pushed
        //     into a let-body or if-then scope
        //     (env_.bind(occ->var_name, occ->refined_type)
        //     was actually reached and accepted by
        //     consistent_unify).
        //   - narrowing_skipped_total: count of
        //     times narrowing was analyzed but
        //     REJECTED (e.g. var not in env, refined
        //     type not more specific, narrowing was
        //     a negation in a then-branch).
        //   - narrowing_reanalyzed_total: count of
        //     times the engine re-analyzed a
        //     narrowing (post-mutation or
        //     cache_epoch advance). The
        //     re-analysis rate is a per-session
        //     tuning signal — a high rate indicates
        //     the cache is dropping too eagerly.
        std::uint64_t narrowing_applied = 0;
        std::uint64_t narrowing_skipped = 0;
        std::uint64_t narrowing_reanalyzed = 0;
        // Issue #338: and/or precision observability.
        // Bumped when TypeRegistry::meet / join
        // fires in the (and ...) / (or ...) branch
        // of analyze_predicate_flat.
        std::uint64_t and_or_meet_uses = 0;
        std::uint64_t and_or_join_uses = 0;
        // Issue #434: per-node occurrence dirty
        // recovery. Bumped when the If node is
        // dirty AND the predicate memo missed.
        std::uint64_t narrowing_dirty_recovery = 0;
        // Issue #390: schema cache observability.
        // Bumped in the cache hit path when the
        // schema_cache column was consulted.
        std::uint64_t schema_cache_lookups = 0;
        std::uint64_t schema_cache_hits = 0;
        // Issue #411 follow-up #1: per-symbol re-inference
        // path tracking. per_symbol_used_total counts how
        // many mutations took the per-symbol path; the
        // companion visited_total is the total number of
        // nodes visited (use-sites only) across all those
        // invocations. ancestor_* mirror the same for the
        // fallback path. The derived
        // per_symbol_visited_avg =
        // per_symbol_visited_total / max(per_symbol_used,
        // 1) tells the user the average number of nodes
        // re-inferred per per-symbol mutation.
        std::uint64_t per_symbol_used_total = 0;
        std::uint64_t per_symbol_visited_total = 0;
        std::uint64_t ancestor_used_total = 0;
        std::uint64_t ancestor_visited_total = 0;
        // Issue #411 fu1 follow-up #3: per-DefUseIndex
        // re-inference path tracking. per_defuse_index_used
        // counts how many mutations took the O(uses)
        // per-DefUseIndex path (fastest). walk_fallback
        // counts how many times the path fell back to the
        // O(n) walk (tracker present but sym not in it —
        // signals index coverage gaps).
        std::uint64_t per_defuse_index_used_total = 0;
        std::uint64_t per_defuse_index_walk_fallback_total = 0;
    };
    InnerStats stats_;
    InnerStats stats() const { return stats_; }

    // Issue #168 Phase 1: cache epoch gate. CompilerService
    // sets this before every infer_flat call to the current
    // mutation_epoch_ (#166). The engine compares it to
    // last_inference_epoch_ at the start of infer_flat: if
    // they differ, the cache is globally invalidated
    // (coarse — re-infer everything). This catches stale
    // cache results from mutations that didn't set
    // is_dirty correctly (the issue's repro scenario).
    //
    // Tradeoff: invalidates MORE than strictly necessary
    // (whole cache vs per-node). But provably correct for
    // the bug class the issue describes.
    std::uint64_t cache_epoch_ = 0;
    std::uint64_t last_inference_epoch_ = 0;
    // Counter for how many times the epoch gate invalidated
    // the cache (visible via stats for debugging).
    std::uint64_t epoch_invalidations_ = 0;
    // Per-call flag: true at the start of infer_flat if the
    // epoch advanced (forces a re-infer of this call's nodes
    // even if is_dirty is false). Reset by the next call to
    // infer_flat that sees the same epoch.
    bool epoch_invalidated_ = false;
    // Issue #283 follow-up #5: when false, check_flat skips
    // the Occurrence Typing narrowing application in the If
    // branch. Used as a fast-path opt-out for workspaces
    // where bidirectional is too eager / slow.
    bool bidirectional_mode_ = true;
    // Issue #1420: CompilerMetrics* for bidirectional check
    // counters in check_flat_call (set via set_metrics).
    void* metrics_ = nullptr;
    // Issue #466: incremental solve_delta path for
    // infer_flat_partial multi-node re-inference.
    bool incremental_delta_record_ = false;
    bool incremental_delta_solve_ = false;
    // Issue #3003: last solve outcome + type-export authority.
    SolveResult last_solve_status_ = SolveResult::SOLVED;
    bool last_type_export_authoritative_ = true;
    // Issue #4684: the most recent InferenceEngine::lub call under the
    // production face reported its ground gate (TypeError + Void). The
    // IfExpr arm consumes this to stamp the node error and leave the
    // join uncached/dirty instead of clear_dirty'ing a solved Void.
    bool last_join_gate_error_ = false;
    // Issue #5300: a variable joined with a scalar ground remembers that
    // ground (keyed by the fresh var's TypeId index). The next branch can
    // join the same ground without publishing Dynamic — Dynamic made the
    // following integer branch look like Dynamic~Int and trip the #4684
    // gate. A different ground still fails that gate.
    std::unordered_map<std::uint32_t, aura::core::TypeTag> join_ground_;
    // Issue #5363: source positions (line<<32|col) that already reported an
    // "if branches join …" TypeError. A cond lowers to nested ifs at one
    // range, and a recheck revisits the same if; one range gets one
    // understandable join diagnostic instead of a contradictory stack.
    std::unordered_set<std::uint64_t> join_error_locs_;

    // Issue #281: per-condition memoization for analyze_predicate_flat.
    // Keyed by cond NodeId + the epoch at which the predicate was
    // analyzed. On lookup, if the stored epoch matches cache_epoch_
    // we return the cached OccurrenceInfoFlat without re-walking
    // the predicate AST. This is the predicate-specific
    // counterpart to the coarse epoch gate above (which
    // invalidates the *whole* type cache on epoch change).
    //
    // When the epoch advances (#168 path), pre-#1923 cleared the memo
    // wholesale. Issue #1923: keep entries; stale-epoch lookups miss
    // automatically, and invalidate_predicate_memo_for_nodes() drops
    // only affected conds after infer_flat_partial builds its set.
    //
    // Issue #1872: on size overflow (not epoch change) we do
    // *partial* LRU eviction via last_used stamps instead of
    // wholesale clear — preserves hot predicate entries under
    // high-mutation workspaces that thrash the 4096 cap.
    // Issue #2461: per-If stable narrowing cache key =
    //   (cond_shape_hash × epoch × refined_type_id)
    // Hit only when all three match; epoch alone is insufficient
    // when cond body mutates mid-epoch without dirt bits.
    struct PredicateMemoEntry {
        aura::ast::NodeId cond_id{};
        std::uint64_t epoch = 0;
        std::optional<OccurrenceInfoFlat> result; // nullopt = no narrowing found
        std::uint64_t last_used = 0;              // #1872 LRU stamp (bounded_lru)
        // Issue #2068: captured var_names from the predicate body. Used by
        // invalidate_predicate_memo_for_var_names to drop only the entries
        // that mention affected SymIds (selective invalidation) instead of
        // evicting unrelated entries via LRU thrashing.
        std::vector<std::string> captured_var_names;
        // Issue #2461: structural cond shape (hash_node_shape) + refined TypeId.
        std::uint64_t cond_shape_hash = 0;
        aura::core::TypeId refined{}; // 0 / invalid when no narrowing
    };
    // Issue #2461: Agent-visible structural key hit/miss (sibling of
    // predicate_memo_hits_/misses_ which are epoch-only historically).
    std::uint64_t occurrence_cache_key_hits_ = 0;
    std::uint64_t occurrence_cache_key_misses_ = 0;
    // Issue #2622: correlation when memo refined ≠ goal refined for same cond.
    std::uint64_t occurrence_memo_goal_diverge_total_ = 0;
    std::uint64_t occurrence_sync_after_dirty_total_ = 0;
    [[nodiscard]] std::uint64_t occurrence_cache_key_hits() const noexcept {
        return occurrence_cache_key_hits_;
    }
    [[nodiscard]] std::uint64_t occurrence_cache_key_misses() const noexcept {
        return occurrence_cache_key_misses_;
    }
    std::unordered_map<aura::ast::NodeId, PredicateMemoEntry> predicate_memo_;
    std::uint64_t predicate_memo_hits_ = 0;
    std::uint64_t predicate_memo_misses_ = 0;
    std::uint64_t predicate_memo_evictions_ = 0; // epoch clear + partial overflow events
    // Issue #1872: overflow-only partial LRU eviction events
    // (subset of predicate_memo_evictions_ that were not
    // epoch wholesale clears).
    std::uint64_t predicate_memo_partial_evictions_ = 0;
    // Issue #1923: partial invalidations by affected NodeId (not full epoch).
    std::uint64_t predicate_memo_targeted_invalidations_ = 0;
    std::uint64_t predicate_memo_selective_invalidate_total_ = 0;
    std::uint64_t predicate_memo_clock_ = 0; // monotonic access stamp for LRU
    // Issue #434: per-node occurrence dirty
    // tracking. The narrowing_dirty_recovery_total
    // counter bumps when the engine re-analyzes
    // a narrowing because the If node was in the
    // dirty range (post-mutation re-inference).
    // Distinct from narrowing_reanalyzed (which is
    // the predicate memo miss counter). The dirty
    // recovery signal is a per-session indicator
    // of how often post-mutation re-inference is
    // re-running narrowing analysis on dirty
    // nodes.
    std::uint64_t narrowing_dirty_recovery_ = 0;
    // Issue #281 follow-up #5 / #1872: bound the predicate memo.
    // The memo is keyed by cond NodeId which is stable across
    // mutations within an epoch. Without a cap, a workspace
    // with many distinct (string? x) predicates across
    // functions can grow the map unbounded. Pre-#1872 we
    // cleared the entire memo when it exceeded this threshold;
    // post-#1872 we LRU-evict down to half capacity so hot
    // entries survive under high mutation.
    // 4096 entries ≈ a few hundred functions, well below
    // typical workspace sizes.
    static constexpr std::size_t PREDICATE_MEMO_MAX_ENTRIES = 4096;
    // Issue #1872: when size > MAX, drop oldest until size <=
    // MAX/2 (amortize O(n) victim scans across inserts).
    void evict_predicate_memo_if_over_capacity();
    // Issue #1923: drop memo entries only for affected cond NodeIds
    // (and If nodes whose cond is in the set). Prefer over epoch
    // wholesale clear for infer_flat_partial paths.
    void invalidate_predicate_memo_for_nodes(std::span<const aura::ast::NodeId> nodes,
                                             const aura::ast::FlatAST* flat = nullptr);
    // Prefer evicting stale-epoch entries first when over capacity.
    void prune_predicate_memo_stale_epochs();
    // Issue #2622: single dirty-key authority — invalidate memo for
    // affected If/cond nodes AND drop matching OccurrenceGoals (engine CS
    // + optional long-lived solve_delta CS). Zero cost when affected empty.
    // Returns goals dropped. Bumps occurrence_memo_goal_diverge_total on
    // pre-sync refined mismatch (memo vs goal for same cond).
    std::size_t sync_occurrence_after_dirty(std::span<const aura::ast::NodeId> affected,
                                            const aura::ast::FlatAST* flat = nullptr,
                                            ConstraintSystem* long_lived_cs = nullptr) noexcept;
    [[nodiscard]] std::uint64_t occurrence_memo_goal_diverge_total() const noexcept {
        return occurrence_memo_goal_diverge_total_;
    }
    [[nodiscard]] std::uint64_t occurrence_sync_after_dirty_total() const noexcept {
        return occurrence_sync_after_dirty_total_;
    }
    // Issue #2068: selective predicate-memo invalidation by affected
    // var_names (drop only entries that mention affected SymIds) OR by
    // min_gen (drop entries captured under an older generation). Returns
    // # entries dropped. Bumps predicate_memo_selective_invalidate_total_.
    std::size_t
    invalidate_predicate_memo_for_var_names(const std::unordered_set<std::string>& affected);
    std::size_t invalidate_predicate_memo_for_min_gen(std::uint64_t min_gen);

    // Issue #116: defer CoercionNode insertion to a separate
    // explicit pass. The type checker no longer mutates the
    // FlatAST's parent→child links; instead it accumulates
    // coercion intent here, and the caller applies it via
    // `apply_coercion_map(flat, take_coercions())` once type
    // checking is done. This preserves `ast:snapshot` /
    // `ast:rollback` semantics and makes the type checker safe
    // to call on versioned/shared FlatASTs.
    CoercionMap coercions_;
    const CoercionMap& coercions() const { return coercions_; }
    CoercionMap take_coercions() { return std::move(coercions_); }

    InferenceEngine(aura::core::TypeRegistry& reg, aura::diag::DiagnosticCollector& diag);

    // FlatAST inference entries
    aura::core::TypeId infer_flat(aura::ast::FlatAST& flat, const aura::ast::StringPool& pool,
                                  aura::ast::NodeId node, bool preserve_cs = false);
    // Issue #3003: last solve_delta/solve outcome for this engine.
    // last_type_export_authoritative is sticky-false within a
    // preserve_cs multi-node partial (AND of per-node results).
    [[nodiscard]] SolveResult last_solve_status() const noexcept { return last_solve_status_; }
    // Issue #3203: never grant on TIMEOUT/CONFLICT even if the flag was stamped.
    // Quiet SOLVED: one compare then the flag (no production_defaults load).
    // Issue #3237: query:type residual-face gate lives on Evaluator (process
    // pending_full_solve face is not a per-engine latch).
    [[nodiscard]] bool type_export_is_authoritative() const noexcept {
        if (last_solve_status_ != SolveResult::SOLVED)
            return false;
        return last_type_export_authoritative_;
    }
    [[nodiscard]] bool last_type_export_authoritative() const noexcept {
        return type_export_is_authoritative();
    }
    void set_incremental_delta_mode(bool record, bool use_delta_solve) noexcept {
        incremental_delta_record_ = record;
        incremental_delta_solve_ = use_delta_solve;
    }
    void check_flat(aura::ast::FlatAST& flat, const aura::ast::StringPool& pool,
                    aura::ast::NodeId id, aura::core::TypeId expected);
    void check_flat_if(aura::ast::FlatAST& flat, const aura::ast::StringPool& pool,
                       aura::ast::NodeId id, aura::ast::NodeView v, aura::core::TypeId expected);
    void check_flat_if_narrowing(aura::ast::FlatAST& flat, const aura::ast::StringPool& pool,
                                 aura::ast::NodeId id, aura::ast::NodeView v,
                                 aura::core::TypeId expected, aura::ast::NodeId cond_id,
                                 aura::ast::NodeId then_id);
    // Issue #2348: ADT match (__match_tmp Let) check-mode — pattern
    // membership vs subject ADT, body checked under expected, exhaustiveness
    // retained. Opt-out when bidirectional_mode_ is false (synthesize-only).
    void check_flat_match(aura::ast::FlatAST& flat, const aura::ast::StringPool& pool,
                          aura::ast::NodeId id, aura::ast::NodeView v, aura::core::TypeId expected);
    void init_primitive_env_part0(aura::core::TypeId Int, aura::core::TypeId Bool,
                                  aura::core::TypeId Float, aura::core::TypeId String,
                                  aura::core::TypeId Dyn, aura::core::TypeId Void,
                                  aura::core::TypeId Vector, aura::core::TypeId Hash);
    void init_primitive_env_part1(aura::core::TypeId Int, aura::core::TypeId Bool,
                                  aura::core::TypeId Float, aura::core::TypeId String,
                                  aura::core::TypeId Dyn, aura::core::TypeId Void,
                                  aura::core::TypeId Vector, aura::core::TypeId Hash);
    void init_primitive_env_part2(aura::core::TypeId Int, aura::core::TypeId Bool,
                                  aura::core::TypeId Float, aura::core::TypeId String,
                                  aura::core::TypeId Dyn, aura::core::TypeId Void,
                                  aura::core::TypeId Vector, aura::core::TypeId Hash);
    std::optional<aura::core::TypeId> synthesize_flat_call_arith(aura::ast::FlatAST& flat,
                                                                 const aura::ast::StringPool& pool,
                                                                 aura::ast::NodeView v,
                                                                 aura::ast::NodeId func_id);
    std::optional<aura::core::TypeId> synthesize_flat_try_cache(aura::ast::FlatAST& flat,
                                                                aura::ast::NodeId id);
    aura::core::TypeId synthesize_flat_macro_def(aura::ast::FlatAST& flat,
                                                 const aura::ast::StringPool& pool,
                                                 aura::ast::NodeView v);
    aura::core::TypeId synthesize_flat_define_module(aura::ast::FlatAST& flat,
                                                     const aura::ast::StringPool& pool,
                                                     aura::ast::NodeView v);
    aura::core::TypeId synthesize_flat_define_type(aura::ast::FlatAST& flat,
                                                   const aura::ast::StringPool& pool,
                                                   aura::ast::NodeView v);

    // Initialize environment with primitive type signatures
    void init_primitive_env();
    void init_primitive_env_uncached(); // Issue #4557: first engine per registry generation

    // Bind declared type sigs (from inject_type_sigs) to the env.
    // Called by TypeChecker::infer_flat after construction so the
    // explicit name → TypeId map takes effect.
    void bind_declared_sigs();
    // Install module/sig pointers. On a cache hit, set_base and skip
    // the per-name bind. Otherwise bind and snapshot when cache != nullptr.
    void apply_declared_sigs(const DeclaredModuleMap& module_src, const DeclaredSigMap& sigs,
                             DeclaredSigBase* cache);

    // Issue #100: expose is_coercible for unit tests. The compile-time
    // C++ tests in tests/test_ir.cpp construct an InferenceEngine
    // directly and call is_coercible on synthetic types (Record /
    // Variant / ADT width matching). Marking it public keeps the
    // production callers (TypeChecker::check_flat) using it as a
    // private member; only the test surface sees it. Adding "public"
    // here doesn't widen the type-checker module's external API — it
    // only relaxes the class's access modifier inside the module.
public:
    bool is_coercible(aura::core::TypeId from, aura::core::TypeId to);

    // Issue #518 P0 Phase 1: post-mutation occurrence typing
    // re-narrowing. Re-runs analyze_predicate_flat on dirty
    // if-contexts in `affected_ids`, clears kOccurrenceDirty
    // + occurrence-stale bits, and bumps narrowing observability
    // counters. Returns the number of if-contexts refreshed.
    std::size_t reanalyze_occurrence_contexts(aura::ast::FlatAST& flat,
                                              const aura::ast::StringPool& pool,
                                              const std::vector<aura::ast::NodeId>& affected_ids);

    // Issue #518 P0 Phase 1: expand `affected` with Variable
    // use-sites of narrowed bindings inside dirty if-contexts
    // so the subsequent infer loop re-checks them under the
    // refreshed OccurrenceInfoFlat.
    void propagate_narrowing_to_uses(aura::ast::FlatAST& flat, const aura::ast::StringPool& pool,
                                     std::vector<aura::ast::NodeId>& affected);

    // Issue #518: optional hooks for Evaluator observability
    // counters (narrowing_refresh_count_,
    // selective_recheck_count_). Invoked once per refreshed
    // if-context in reanalyze_occurrence_contexts.
    void set_narrowing_observability_hooks(std::function<void()> on_refresh,
                                           std::function<void()> on_selective) {
        on_narrowing_refresh_ = std::move(on_refresh);
        on_selective_recheck_ = std::move(on_selective);
    }

    // Issue #2357 / #2514: public read of synth hard-fail (engine is
    // short-lived; TypeChecker / Evaluator lift sticky before destroy).
    [[nodiscard]] bool linear_synth_hard_fail() const noexcept { return linear_synth_hard_fail_; }
    [[nodiscard]] std::uint64_t linear_synth_violation_count() const noexcept {
        return linear_synth_violation_count_;
    }
    // Issue #2514: reset after MutationBoundary / hard-gate consumes the signal.
    void clear_linear_synth_hard_fail() noexcept {
        linear_synth_hard_fail_ = false;
        linear_synth_violation_count_ = 0;
    }
    [[nodiscard]] bool uncovered_bidirectional_tag_hard_fail() const noexcept {
        return uncovered_bidirectional_tag_hard_fail_;
    }
    [[nodiscard]] std::uint64_t uncovered_bidirectional_tag_count() const noexcept {
        return uncovered_bidirectional_tag_count_;
    }

    // Issue #4363: a partial re-infer of one Define does not walk a later
    // sibling value define, so `pet` looks unbound and the hard gate never
    // sees String. Bind live top-level literal defines before the cone.
    void seed_workspace_value_defines(aura::ast::FlatAST& flat, const aura::ast::StringPool& pool);

private:
    std::function<void()> on_narrowing_refresh_;
    std::function<void()> on_selective_recheck_;
    // FlatAST per-node-type inference
    aura::core::TypeId synthesize_flat(aura::ast::FlatAST& flat, const aura::ast::StringPool& pool,
                                       aura::ast::NodeId id, aura::ast::NodeView v);
    // Issue #118: takes FlatAST& + NodeId so diagnostic paths
    // can call set_node_error() at the offending node. The
    // previous signature only took NodeView, which made it
    // impossible to tag the AST node where the error was
    // detected (AuraQuery's `has-error?` was silently broken
    // for unbound-variable and module-member lookups).
    aura::core::TypeId synthesize_flat_var(aura::ast::FlatAST& flat,
                                           const aura::ast::StringPool& pool, aura::ast::NodeId id,
                                           aura::ast::NodeView v);
    aura::core::TypeId synthesize_flat_call(aura::ast::FlatAST& flat,
                                            const aura::ast::StringPool& pool,
                                            aura::ast::NodeView v);
    // Issue #4397: evaluator core forms. try binds each catch var; while
    // covers the statement shape and the thunk-lambda shape.
    aura::core::TypeId synthesize_flat_try_form(aura::ast::FlatAST& flat,
                                                const aura::ast::StringPool& pool,
                                                aura::ast::NodeView v);
    // Issue #5090: (require)/(import) in workspace source is a load form.
    aura::core::TypeId synthesize_flat_require_form(aura::ast::FlatAST& flat,
                                                    const aura::ast::StringPool& pool,
                                                    aura::ast::NodeView v);
    aura::core::TypeId synthesize_flat_while_form(aura::ast::FlatAST& flat,
                                                  const aura::ast::StringPool& pool,
                                                  aura::ast::NodeView v);
    aura::core::TypeId synthesize_flat_lambda(aura::ast::FlatAST& flat,
                                              const aura::ast::StringPool& pool,
                                              aura::ast::NodeView v,
                                              // Issue #384: bidirectional check-mode plumbing
                                              // (first slice). When the caller of this lambda
                                              // knows the expected function type (e.g. the
                                              // argument position in a typed call), threading
                                              // it here lets the lambda's params and body
                                              // return be constrained directly, instead of
                                              // synthesizing fresh vars and only unifying
                                              // post-hoc at the call site. Default-invalid
                                              // preserves the existing synthesize-only path.
                                              aura::core::TypeId expected_type = {});
    aura::core::TypeId synthesize_flat_if(aura::ast::FlatAST& flat,
                                          const aura::ast::StringPool& pool,
                                          aura::ast::NodeId if_id, aura::ast::NodeView v);
    // Issue #627: shared predicate memo/epoch resolution for
    // synthesize_flat_if and check_flat If branches.
    struct IfPredicateResolve {
        std::optional<OccurrenceInfoFlat> occ;
        bool stale_narrowing = false;
    };
    IfPredicateResolve resolve_if_predicate_occurrence(aura::ast::FlatAST& flat,
                                                       const aura::ast::StringPool& pool,
                                                       aura::ast::NodeId if_id,
                                                       aura::ast::NodeId cond_id, bool check_mode);
    std::uint32_t compute_if_narrowing_evidence_mask(const aura::ast::FlatAST& flat,
                                                     const aura::ast::StringPool& pool,
                                                     aura::ast::NodeId cond_id,
                                                     const OccurrenceInfoFlat& occ) const;
    aura::core::TypeId synthesize_flat_let(aura::ast::FlatAST& flat,
                                           const aura::ast::StringPool& pool,
                                           aura::ast::NodeId node_id, aura::ast::NodeView v,
                                           bool is_rec);
    aura::core::TypeId synthesize_flat_begin(aura::ast::FlatAST& flat,
                                             const aura::ast::StringPool& pool,
                                             aura::ast::NodeView v);
    aura::core::TypeId synthesize_flat_annotation(aura::ast::FlatAST& flat,
                                                  const aura::ast::StringPool& pool,
                                                  aura::ast::NodeView v);
    // Issue #3700: peel Quote from synthesize_flat so the switch stays
    // inside the #3044/#3330 source-cite window. Production walks
    // children then fresh_var; Soft keeps Dynamic.
    aura::core::TypeId synthesize_flat_quote(aura::ast::FlatAST& flat,
                                             const aura::ast::StringPool& pool,
                                             aura::ast::NodeView v);
    // Issue #903 Phase 1: peel ownership-ops from synthesize_flat switch.
    aura::core::TypeId synthesize_flat_move(aura::ast::FlatAST& flat,
                                            const aura::ast::StringPool& pool,
                                            aura::ast::NodeView v);
    aura::core::TypeId synthesize_flat_borrow(aura::ast::FlatAST& flat,
                                              const aura::ast::StringPool& pool,
                                              aura::ast::NodeView v);
    aura::core::TypeId synthesize_flat_mut_borrow(aura::ast::FlatAST& flat,
                                                  const aura::ast::StringPool& pool,
                                                  aura::ast::NodeView v);
    aura::core::TypeId synthesize_flat_drop(aura::ast::FlatAST& flat,
                                            const aura::ast::StringPool& pool,
                                            aura::ast::NodeView v);

    // Issue #2357 Phase 1: first-class linear Move/Drop/MutBorrow violation
    // during synthesize (not only post-mutate audit). Reports TypeError under
    // production_defaults || strict_, Warning otherwise; set_node_error;
    // bumps linear_synth_violation_total; optional mark_touched_on_delta.
    // Returns true when hard fail policy is active.
    bool note_linear_synth_violation(aura::ast::FlatAST& flat, aura::ast::NodeId node_id,
                                     std::string_view violation_kind, const std::string& msg,
                                     const std::string& suggestion,
                                     aura::core::TypeId binding_ty = {});

    // Issue #3044 / #3330: uncovered NodeTag in synthesize_flat default.
    // Production/strict → TypeError + hard fail; Soft → Warning + counter.
    // Does not change the returned TypeId — caller must not return
    // Dynamic under hard (#3330).
    bool note_uncovered_bidirectional_tag(aura::ast::FlatAST& flat, aura::ast::NodeId node_id,
                                          aura::ast::NodeTag tag);

    // Issue #2357: private sticky flags (public accessors above).
    bool linear_synth_hard_fail_ = false;
    std::uint64_t linear_synth_violation_count_ = 0;
    bool uncovered_bidirectional_tag_hard_fail_ = false;
    std::uint64_t uncovered_bidirectional_tag_count_ = 0;

    void check_flat_call(aura::ast::FlatAST& flat, const aura::ast::StringPool& pool,
                         aura::ast::NodeView v, aura::core::TypeId expected);
    void check_flat_lambda(aura::ast::FlatAST& flat, const aura::ast::StringPool& pool,
                           aura::ast::NodeView v, aura::core::TypeId expected);

    aura::core::TypeId lub(aura::core::TypeId a, aura::core::TypeId b);

    // Register all built-in primitives in the type environment
    // variadic: dotted rest (FuncType.variadic). Min arity is
    // param_types.size()-1. Issue #4398.
    void register_primitive(std::string name, std::vector<aura::core::TypeId> param_types,
                            aura::core::TypeId ret_type, bool variadic = false);
    // variadic: same dotted-rest flag as register_primitive. Issue #4398.
    void register_poly_primitive(std::string name, std::vector<aura::core::TypeId> param_types,
                                 aura::core::TypeId ret_type,
                                 std::vector<aura::core::TypeId> type_vars, bool variadic = false);
};

// ── TypeChecker — Public API ─────────────────────────────
// Issue #212 Phase 1d: pure-function extraction of the
// type-checker hot path. The result struct + free function
// below mirror the pattern in `aura.compiler.constant_folding`
// (Cycle 1 of #212) and `aura.compiler.compute_kind` /
// `aura.compiler.arity` (existing). The TypeChecker struct
// itself becomes a thin wrapper that holds per-instance
// state (declared-sig maps, strict mode, cache epoch,
// accumulated stats) and routes through the pure function.
//
// Why extract this:
//   - The hot path (`infer_flat`) is called from many sites
//     (service.ixx, main.cpp CLI, mutation primitives, typed-
//     mutate, partial re-inference, etc.). A pure function
//     makes the call graph explicit and testable in isolation
//     (no TypeChecker lifecycle).
//   - Strict-mode + cache-epoch + declared-sigs are caller
//     state. Today they're baked into TypeChecker member
//     fields. With the pure function, the caller passes them
//     in explicitly — same semantics, but the function
//     becomes a black box that any caller can drive.
//   - The result struct bundles the inferred type + the
//     deferred coercion map + the per-call cache stats, so
//     the caller doesn't need to call into the TypeChecker
//     to get the stats or take the coercions.
export struct TypeCheckResult {
    aura::core::TypeId inferred_type{}; // default-constructed = invalid
    CoercionMap coercions;              // deferred coercion intent
    std::uint64_t cache_hits = 0;
    std::uint64_t cache_misses = 0;
    std::uint64_t stale_cache = 0;
    // Issue #412: cache hits rescued by the gen check.
    // See InnerStats::gen_saved.
    std::uint64_t gen_saved = 0;

    // Issue #280: narrowing evidence bitmask captured from the
    // outermost IfExpr's predicate in the root expression. See
    // kNarrow* constants and narrowing_bit_for() below.
    // 0 = no narrowing applied (no predicate found, or the
    //     predicate wasn't recognized).
    std::uint32_t narrow_evidence = 0;

    // Issue #2514 / #2357: synth hard-fail from this pure check call.
    // Soft Warning path leaves this false (recoverable).
    bool linear_synth_hard_fail = false;
    std::uint64_t linear_synth_violation_count = 0;
    // Issue #3044: uncovered NodeTag hard-fail from this pure check call.
    bool uncovered_bidirectional_tag_hard_fail = false;
    std::uint64_t uncovered_bidirectional_tag_count = 0;

    // Issue #281: predicate memo stats. Mirrors the
    // InferenceEngine's internal counters, copied into the
    // result for the caller. hit_rate ≈ hits / (hits + misses).
    std::uint64_t predicate_memo_hits = 0;
    std::uint64_t predicate_memo_misses = 0;
    std::uint64_t predicate_memo_evictions = 0;
    // Issue #1872: partial LRU overflow evictions only.
    std::uint64_t predicate_memo_partial_evictions = 0;

    // Issue #386: narrowing observability (per-call
    // result). See InnerStats::narrowing_applied /
    // narrowing_skipped / narrowing_reanalyzed for the
    // full rationale. These mirror the 3
    // observability counters on the engine, copied into
    // the result for the caller.
    std::uint64_t narrowing_applied = 0;
    std::uint64_t narrowing_skipped = 0;
    std::uint64_t narrowing_reanalyzed = 0;
    // Issue #338: per-call and/or precision.
    // See InnerStats for the full rationale.
    std::uint64_t and_or_meet_uses = 0;
    std::uint64_t and_or_join_uses = 0;
    // Issue #434: per-call dirty recovery. See
    // InnerStats for the full rationale.
    std::uint64_t narrowing_dirty_recovery = 0;
    // Issue #390: per-call schema cache
    // observability. See InnerStats for the full
    // rationale.
    std::uint64_t schema_cache_lookups = 0;
    std::uint64_t schema_cache_hits = 0;
    // Issue #3081: Soft TIMEOUT / CONFLICT is not query:type authority.
    bool type_export_authoritative = true;
    SolveResult last_solve_status = SolveResult::SOLVED;
};

// Pure: type-check a FlatAST subtree and return the inferred
// type + deferred coercions + per-call stats. Constructs a
// short-lived InferenceEngine internally; the engine is the
// same as the legacy TypeChecker::infer_flat used.
//
// All caller state (declared-sigs, module-src, strict, cache
// epoch) is passed in as parameters. No `this`, no member
// access. The function is the canonical entry point; the
// TypeChecker struct is a thin convenience wrapper for
// callers that want to accumulate state across calls.
//
// The `sigs` map is the *resolved* form (name → TypeId), as
// produced by `TypeChecker::inject_type_sigs`. The string→string
// form stays in `inject_type_sigs` (the stateful setup step);
// this pure function assumes resolution has already happened.
export TypeCheckResult type_check_flat_pure(
    aura::ast::FlatAST& flat, const aura::ast::StringPool& pool, aura::ast::NodeId root,
    aura::core::TypeRegistry& types, aura::diag::DiagnosticCollector& diag,
    const std::unordered_map<std::string, aura::core::TypeId, aura::core::TransparentStringHash,
                             std::equal_to<>>& sigs = {},
    const std::unordered_map<std::string, std::string, aura::core::TransparentStringHash,
                             std::equal_to<>>& module_src = {},
    bool strict = false, std::uint64_t cache_epoch = 0,
    void* metrics = nullptr,        // Issue #258: optional metrics pointer
    bool bidirectional_mode = true, // Issue #283 follow-up #5
    GradualPermissiveness gradual_permissiveness = GradualPermissiveness::Balanced, // Issue #2992
    // Issue #4397: null probe keeps UnboundVariable (pass_impls, unit tests).
    bool (*registered_prim_probe)(const void* ctx, std::string_view name) noexcept = nullptr,
    const void* registered_prim_ctx = nullptr,
    // Issue #4587: null leaves host names unbound (pass_impls, unit tests).
    const std::vector<std::string>* host_visible_names = nullptr,
    // Issue #5533: optional shared sig base. Null keeps the per-call bind.
    DeclaredSigBase* sig_base = nullptr)
    // Issue #213 follow-up: C++26 contract. The function
    // is total: it handles any `root` (including
    // NULL_NODE — returns an invalid TypeId), any sigs /
    // module_src maps (empty maps are the default). The
    // only precondition is that `diag` is a live
    // DiagnosticCollector (i.e. not moved-from). This is
    // implicit at the language level.
    pre(true);

// Issue #2995: unified Occurrence narrowing commit health. Agents fold
// persist / fence / fingerprint / face bits into one snapshot instead of
// joining #2938 / #2910 / #2704 / #2909 / #2911 surfaces.
// Soft + empty / no faces → pure loads (no persist write, no recover).
// production + face → needs_recover; ensure_* runs the existing
// try_occurrence_hard_face_full_solve_recover once (no second solver).
export inline constexpr std::uint32_t kOccurrenceCommitFaceEmptyAfterFence = 1u << 0;
export inline constexpr std::uint32_t kOccurrenceCommitFaceConeOutside = 1u << 1;
export inline constexpr std::uint32_t kOccurrenceCommitFaceRefinedDrift = 1u << 2;
export inline constexpr std::uint32_t kOccurrenceCommitFaceFingerprintMismatch = 1u << 3;
export inline constexpr int kOccurrenceCommitHealthIssue = 2995;
export struct OccurrenceCommitHealth {
    std::uint32_t faces_bitmask = 0;
    std::size_t goals_live = 0;
    std::size_t persist_size = 0;
    bool fingerprint_ok = true;
    bool needs_recover = false;
    bool recovered_ok = false;
};

export struct TypeChecker {
    aura::core::TypeRegistry& types;
    aura::core::TypeId infer_flat(aura::ast::FlatAST& flat, const aura::ast::StringPool& pool,
                                  aura::ast::NodeId node, aura::diag::DiagnosticCollector& diag);

    // 注入自定义类型签名（来自 declare-type / 模块类型声明）
    // 在 infer_flat 前调用。name_to_sig: (name → "param1 param2|rettype")。
    // 格式示例: "Int Int|Int" 表示 (Int, Int) -> Int
    // module_src: name → 来源模块文件（用于跨模块错误定位）
    void inject_type_sigs(
        const std::unordered_map<std::string, std::string, aura::core::TransparentStringHash,
                                 std::equal_to<>>& sigs,
        const std::unordered_map<std::string, std::string, aura::core::TransparentStringHash,
                                 std::equal_to<>>& module_src = {});
    // Issue #5533: the sig-base cache filled by the first engine after inject.
    DeclaredSigBase& declared_sig_base() noexcept { return declared_sig_base_; }

    // 查询已注入类型的来源模块名
    std::string declared_type_module(const std::string& name) const;

    // Issue #72: access the incremental typecheck stats across
    // infer_flat calls. The InferenceEngine is short-lived (per
    // infer_flat), so we accumulate stats on the TypeChecker
    // itself for visibility.
    struct IncrementalStats {
        std::uint64_t cache_hits = 0;
        std::uint64_t cache_misses = 0;
        std::uint64_t stale_cache = 0;
        // Issue #412: cache hits rescued by the gen check.
        // See InnerStats::gen_saved for the full rationale.
        // gen_saved + (stale_cache - gen_saved) is the
        // breakdown of how many pre-#412 stale_cache
        // rejections were false positives (now hits) vs.
        // real staleness (still rejected).
        std::uint64_t gen_saved = 0;
        // Issue #412 follow-up #1: per-binding gen
        // rescues. See InnerStats::per_binding_gen_hits
        // for the full rationale.
        std::uint64_t per_binding_gen_hits = 0;
        // Issue #386: narrowing observability
        // (per-call result). See InnerStats for the
        // full rationale. The narrowing counters
        // measure which of the 3 application paths
        // the engine took.
        std::uint64_t narrowing_applied = 0;
        std::uint64_t narrowing_skipped = 0;
        std::uint64_t narrowing_reanalyzed = 0;
        // Issue #338: aggregated and/or precision.
        // See InnerStats for the full rationale.
        std::uint64_t and_or_meet_uses = 0;
        std::uint64_t and_or_join_uses = 0;
        // Issue #434: aggregated dirty recovery.
        std::uint64_t narrowing_dirty_recovery = 0;
        // Issue #390: aggregated schema cache.
        std::uint64_t schema_cache_lookups = 0;
        std::uint64_t schema_cache_hits = 0;
        // Issue #281 / #340 / #1781: predicate_memo_ stats
        // (analyze_predicate_flat hit/miss/eviction).
        std::uint64_t predicate_memo_hits = 0;
        std::uint64_t predicate_memo_misses = 0;
        std::uint64_t predicate_memo_evictions = 0;
        // Issue #1872: partial LRU overflow evictions.
        std::uint64_t predicate_memo_partial_evictions = 0;
        // Issue #411 follow-up #1: per-symbol re-inference
        // path tracking. See InnerStats for the full
        // field-by-field rationale.
        std::uint64_t per_symbol_used_total = 0;
        std::uint64_t per_symbol_visited_total = 0;
        std::uint64_t ancestor_used_total = 0;
        std::uint64_t ancestor_visited_total = 0;
        // Issue #411 fu1 follow-up #3: per-DefUseIndex
        // re-inference path tracking. See InnerStats
        // for the full rationale.
        std::uint64_t per_defuse_index_used_total = 0;
        std::uint64_t per_defuse_index_walk_fallback_total = 0;
        // Issue #411 fu1 fu4: per-DefUseIndex visited
        // count (the actual O(uses) cost in nodes).
        // Bumped on the per-DefUseIndex path when the
        // indexed lookup returns the use-sites directly
        // (no O(n) walk). Pre-fu4 this was 0 because the
        // per-DefUseIndex path still did the O(n) walk
        // (the metric only fired, the actual work was
        // O(n)). Post-fu4 this is the real wall-clock
        // signal: the ratio of per_defuse_index_visited
        // to per_symbol_visited tells the user how much
        // wall-clock work the optimization is saving.
        std::uint64_t per_defuse_index_visited_total = 0;
        // Issue #1407 R1: constraint solution cache
        // observability. cs_cache_lookups bumps on every
        // cs_cache_lookup() call; cs_cache_hits bumps only
        // when the lookup found a valid entry (epoch + hash
        // match). Hit rate ≈ cs_cache_hits / cs_cache_lookups.
        // High hit rate means repeated infer_flat calls on
        // the same NodeId with the same AST shape are
        // skipping the constraint solver entirely.
        std::uint64_t cs_cache_lookups = 0;
        std::uint64_t cs_cache_hits = 0;
    };
    IncrementalStats stats() const { return stats_; }
    void reset_stats() { stats_ = {}; }

    // Issue #168: gate the type cache by the global mutation
    // epoch. CompilerService calls this with the current
    // mutation_epoch_ (#166) before every infer_flat. The
    // epoch is stored on the TypeChecker and forwarded to
    // the per-call InferenceEngine, which uses it to
    // invalidate the cache on epoch advance.
    // Issue #2286: getter for OwnershipEscapeSummary publish key. The
    // TypeChecker publishes the escape summary under (metrics, cache_epoch);
    // CompilerService reads the same key via this getter to set the
    // thread-local current_escape_key before lowering, so the
    // escape_blocks_move_elision_for_current lookup matches.
    [[nodiscard]] std::uint64_t cache_epoch() const noexcept { return cache_epoch_; }
    // Issue #4397: copied onto both short-lived engines (infer_flat and
    // infer_flat_partial). Null leaves unregistered names unbound.
    void set_registered_prim_probe(bool (*probe)(const void* ctx, std::string_view name) noexcept,
                                   const void* ctx) noexcept {
        registered_prim_probe_ = probe;
        registered_prim_ctx_ = ctx;
    }
    // Issue #4587: host top_env names for both short-lived engines.
    void set_host_visible_names(std::vector<std::string> names) {
        host_visible_names_ = std::move(names);
        host_name_set_.reset(); // Issue #4682 fix 3: rebuilt lazily
    }
    // Issue #4682 (opt): fingerprint of the host-name set last seeded into
    // this checker (0 = never). Post-mutate typecheck skips re-seeding when
    // the evaluator's top_env names are unchanged.
    [[nodiscard]] std::uint64_t host_visible_names_fp() const noexcept { return host_names_fp_; }
    void set_host_visible_names_fp(std::uint64_t fp) noexcept { host_names_fp_ = fp; }
    // Issue #2355: on epoch advance, prune type_dep edges stamped at older
    // epochs (epoch > 0 && epoch < new_epoch). AC3: same epoch → no-op.
    void set_cache_epoch(std::uint64_t epoch) {
        if (epoch != cache_epoch_) {
            if (epoch > 0)
                prune_type_dep_graph_epoch(epoch);
            cache_epoch_ = epoch;
        }
    }
    // Issue #2552 / #2622: joint steal/densify freshness fence for
    // OccurrenceGoal + type_dep + predicate_memo epoch authority.
    // On LayoutStamp-success restamp (or Moving densify that clears
    // escape keys): advance cache_epoch → prune type_dep epoch edges +
    // long-lived solve_delta_cs_ occurrence goals. Soft/hard-fail steal
    // paths must NOT call this. AC4: same epoch → zero prune cost
    // (returns 0, counters stable). Returns occurrence goals dropped.
    // Bumps occurrence_goal_steal_prune_total / type_dep_steal_prune_total
    // when an advance actually prunes.
    // Issue #2622: also clears last_predicate_memo_* snapshots so Agents
    // never see memo stale_vs_epoch rise without a joint goal prune.
    std::size_t note_steal_or_densify_epoch_fence(std::uint64_t new_epoch) noexcept {
        if (new_epoch == 0 || new_epoch == cache_epoch_)
            return 0; // AC4: zero cost when epoch unchanged
        // type_dep epoch prune via set_cache_epoch (records stale drops).
        const auto edges_before = type_dep_graph_edge_count();
        set_cache_epoch(new_epoch);
        const auto edges_after = type_dep_graph_edge_count();
        const auto edges_dropped = edges_before > edges_after ? edges_before - edges_after : 0;
        // OccurrenceGoal prune on long-lived CS (sole authority for
        // solve_delta_occurrence priority under multi-delta).
        if (metrics_)
            solve_delta_cs_.set_metrics(metrics_);
        solve_delta_cs_.set_current_epoch(new_epoch);
        const auto goals_dropped = solve_delta_cs_.prune_occurrence_goals(new_epoch);
        // Issue #2622: joint memo epoch authority — ephemeral engine memo
        // dies at partial end; clear Agent-facing stale snapshot so fence
        // cannot leave memo stale_vs_epoch ahead of goals.
        last_predicate_memo_live_ = 0;
        last_predicate_memo_stale_vs_epoch_ = 0;
        // Issue #2608 / #2641 / #2896 / #2910: after steal/densify prune,
        // rehydrate from persist side buffer so priority roots stay
        // non-empty when a prior outermost success wrote a snapshot.
        // Soft: disabled path returns 0 (zero cost). On miss under
        // production/Full, latch #2704 occurrence_empty_after_fence face
        // so commit_readiness hard-rejects (no half-green empty priority
        // roots). Prefer CS truth for TypeLinearCommitProof after
        // successful rehydrate (#2842 / #2910 densify stamp order).
        // Issue #3232: rehydrate consults abort_authority_blocks_rehydrate
        // (nested AbortAuthorityHold) so densify cannot restore persist
        // onto a dual-topology abort still in flight.
        if (goals_dropped > 0 && solve_delta_cs_.occurrence_goals_size() == 0) {
            const auto n_reh = solve_delta_cs_.rehydrate_occurrence_from_persist(
                /*preferred_mid=*/0);
            if (n_reh == 0 && solve_delta_cs_.occurrence_persist_enabled()) {
                if (metrics_) {
                    auto* m = static_cast<CompilerMetrics*>(metrics_);
                    m->occurrence_persist_rehydrate_miss_total.fetch_add(1,
                                                                         std::memory_order_relaxed);
                }
                // Issue #2896 / #2704: face latch (was surface-only until now).
                const bool hard = aura::compiler::typed_audit::production_defaults_active() ||
                                  aura::compiler::typed_audit::get_strategy() ==
                                      aura::compiler::typed_audit::AuditStrategy::Full;
                aura::compiler::typed_audit::note_occurrence_empty_after_fence(hard);
                // Issue #2981: same-exit proof bind — stamp reject before
                // trail Success so Agents cannot hold a green proof with
                // empty goals. Later densify/steal stamps re-check CS truth.
                if (hard) {
                    // Issue #4564: proof epoch slot is the Mutation epoch.
                    // new_epoch stays the occurrence/cache fence above.
                    (void)aura::compiler::typed_audit::
                        build_type_linear_commit_proof_from_live_with_outcome(
                            ::aura::core::current_mutation_epoch(),
                            /*would_allow_commit=*/false, /*linear_ok=*/false,
                            /*live_goal_count_hint=*/0, /*goal_fingerprint=*/0,
                            /*goal_truth_from_cs=*/true, /*force_reason=*/11);
                    aura::compiler::typed_audit::g_type_linear_proof_reject_empty_after_fence_total
                        .fetch_add(1, std::memory_order_relaxed);
                    aura::compiler::typed_audit::publish_type_linear_proof_outcome(
                        aura::compiler::typed_audit::kTypeLinearProofOutcomeReject);
                }
                // Issue #3032: invalidate in-flight linear_fast_path +
                // force deopt/revalidate so Move/Drop cannot keep a
                // pre-miss green stamp. Soft: observe only.
                (void)aura::compiler::typed_audit::invalidate_fast_path_on_rehydrate_miss();
            } else if (n_reh > 0) {
                // Issue #3032: bind CS truth before any later green stamp.
                aura::compiler::typed_audit::note_rehydrate_success_bind(
                    static_cast<std::uint64_t>(solve_delta_cs_.occurrence_goals_size()), 0);
            }
        }
        if (metrics_) {
            auto* m = static_cast<CompilerMetrics*>(metrics_);
            m->occurrence_goal_steal_prune_total.fetch_add(1, std::memory_order_relaxed);
            if (goals_dropped > 0)
                m->occurrence_goal_steal_prune_entries_total.fetch_add(goals_dropped,
                                                                       std::memory_order_relaxed);
            m->type_dep_steal_prune_total.fetch_add(1, std::memory_order_relaxed);
            if (edges_dropped > 0)
                m->type_dep_steal_prune_entries_total.fetch_add(edges_dropped,
                                                                std::memory_order_relaxed);
            // Issue #2622: fence joint memo+goal authority wired.
            m->occurrence_memo_goal_fence_joint_total.fetch_add(1, std::memory_order_relaxed);
        }
        // Issue #2995: single-shot health / recover AFTER #2910
        // fence → rehydrate → miss latch. Do not reorder densify
        // stamp (#2910); stamp sites remain later. Same ensure
        // entry as outermost success — no third recover path.
        (void)ensure_occurrence_commit_or_recover();
        return goals_dropped;
    }
    // Issue #2608: outermost success boundary hook — persist live goals
    // into the long-lived solve_delta_cs_ side buffer when enabled.
    std::size_t maybe_persist_occurrence_snapshot(std::uint64_t mutation_id = 0) noexcept {
        if (metrics_)
            solve_delta_cs_.set_metrics(metrics_);
        // Issue #4533: restamp live goals onto the session mid before the
        // snapshot (see restamp_occurrence_goals_for_persist).
        solve_delta_cs_.restamp_occurrence_goals_for_persist(mutation_id);
        return solve_delta_cs_.append_occurrence_snapshot(mutation_id);
    }
    // Issue #3170: outermost-success fingerprint guard — clear the long-lived
    // occurrence persist buffer without touching live occurrence_goals_.
    // Called on abort / nested / force-rollback paths and when the
    // outermost-success fingerprint guard rejects the staged snapshot
    // (mismatch → treat as abort, I4 from 2026-08 type-system review —
    // 半解不得出厂). Quiet path (no buffer entries) → 0.
    std::size_t clear_occurrence_persist_snapshot() noexcept {
        if (metrics_)
            solve_delta_cs_.set_metrics(metrics_);
        return solve_delta_cs_.clear_occurrence_persist_snapshot();
    }
    // Issue #3004: discard live provisional goals on Full audit failure.
    std::size_t discard_provisional_occurrence_snapshot() noexcept {
        if (metrics_)
            solve_delta_cs_.set_metrics(metrics_);
        return solve_delta_cs_.discard_provisional_occurrence_goals();
    }
    // Issue #258: plumb the CompilerMetrics pointer through
    // to ConstraintSystem::solve_delta() for timing. Today
    // solve_delta isn't called from infer_flat_partial, so
    // this is a future-use hook — but having the plumbing
    // in place means the actual optimization wiring in
    // a follow-up issue can just call set_metrics(&metrics)
    // and start timing automatically.
    void set_metrics(void* m) { metrics_ = m; }
    void* metrics_ = nullptr;

    // Issue #518: wire Evaluator narrowing observability
    // counters to the actual re-narrow path in
    // infer_flat_partial (not Guard stub bumps).
    void set_on_narrowing_refresh(std::function<void()> fn) {
        on_narrowing_refresh_ = std::move(fn);
    }
    void set_on_selective_recheck(std::function<void()> fn) {
        on_selective_recheck_ = std::move(fn);
    }
    // Issue #536: solve_delta touched_roots + cross-delta conflict hooks.
    void set_on_touched_roots_snapshot(std::function<void(std::size_t)> fn) {
        on_touched_roots_snapshot_ = std::move(fn);
    }
    void set_on_cross_delta_conflict(std::function<void()> fn) {
        on_cross_delta_conflict_ = std::move(fn);
    }

    // Issue #518: number of if-contexts refreshed on the
    // most recent infer_flat_partial call (0 if none).
    std::uint64_t last_occurrence_refresh_count() const noexcept {
        return last_occurrence_refresh_count_;
    }
    // Issue #2180: occurrence TypeIds + live-CS flag from last
    // infer_flat_partial (threaded into composite_txn_commit).
    [[nodiscard]] const std::vector<aura::core::TypeId>& last_occurrence_vars() const noexcept {
        // Issue #3203: no live refined TypeId from a half-solved CS.
        if (!type_export_is_authoritative()) {
            static const std::vector<aura::core::TypeId> kEmpty;
            return kEmpty;
        }
        return last_occurrence_vars_;
    }
    [[nodiscard]] bool last_partial_cs_live() const noexcept { return last_partial_cs_live_; }
    // Issue #3003 / #3081: last infer_flat / infer_flat_partial solve
    // status and whether query:type / get-inferred-type may treat
    // written types as authority. Production / Full + not SOLVED →
    // false. Soft + TIMEOUT / CONFLICT (allow_timeout_commit included)
    // also false — half-solutions are never Agent-visible truth.
    [[nodiscard]] bool delta_scope_active() const noexcept { return delta_scope_active_; }
    // Issue #5321: a diagnostic identical (message + position) to one the last
    // committed full check already reported is pre-existing, not this
    // mutation's obligation.
    [[nodiscard]] static std::uint64_t diag_fingerprint(const aura::diag::Diagnostic& d);
    [[nodiscard]] bool diag_is_baseline(const aura::diag::Diagnostic& d) const;
    void record_baseline_diagnostics(std::span<const aura::diag::Diagnostic> diags,
                                     std::size_t from);
    [[nodiscard]] bool delta_scope_allows(std::uint32_t node_id, std::uint64_t loc_key) const;
    [[nodiscard]] static std::uint64_t diag_loc_key(std::uint32_t line,
                                                    std::uint32_t col) noexcept {
        return (static_cast<std::uint64_t>(line) << ::aura::scale::kBits32) | col;
    }
    void publish_delta_scope(const aura::ast::FlatAST& flat, std::uint32_t target_node,
                             std::uint32_t parent_node,
                             const std::vector<aura::ast::NodeId>& affected);
    [[nodiscard]] SolveResult last_delta_solve_status() const noexcept {
        return last_delta_solve_status_;
    }

    // Issue #4170: test-only seed — stamps the status a prior TIMEOUT/CONFLICT
    // delta solve would have left so commit_readiness's stale-snapshot hazard
    // (recover SOLVED re-gated on the pre-recover fill) is reproducible
    // without driving a real solver timeout. Production never calls this;
    // reach it via aura_typed_audit_test_seed_commit_solve_status (C ABI).
    void note_last_delta_solve_status_for_test(SolveResult s) noexcept {
        last_delta_solve_status_ = s;
    }
    // Issue #3203: Soft TIMEOUT/CONFLICT never exports durable TypeIds.
    // Quiet SOLVED: compare last_delta_solve_status_ first (no extra atomic).
    // Issue #3237: query:type residual-face gate lives on Evaluator.
    // Issue #3624: #3307 budget-allow keeps local SOLVED while residual is
    // handed to pending_full_solve; only the Evaluator consulted the face,
    // so TypeChecker-level export/query (last_occurrence_vars,
    // commit_cs_live, copy_infer authority) still exported refined TypeIds
    // mid-batch. Refuse the residual face here too — until the #3190 drain
    // clears it (note_pending_full_solve_residual(0) on drain SOLVED). Soft
    // never latches (#3307) — quiet Soft SOLVED: unchanged.
    [[nodiscard]] bool type_export_is_authoritative() const noexcept {
        if (last_delta_solve_status_ != SolveResult::SOLVED)
            return false;
        if (!last_type_export_authoritative_)
            return false;
        if (!aura::compiler::typed_audit::type_export_residual_faces_clear())
            return false;
        return aura::compiler::typed_audit::type_export_residual_faces_stable();
    }
    [[nodiscard]] bool last_type_export_authoritative() const noexcept {
        return type_export_is_authoritative();
    }
    // Issue #5321: a boundary that passed under the delta-scoped diagnostic
    // face re-grants the export authority the unscoped face demoted.
    void note_scoped_type_export_authoritative() noexcept {
        last_type_export_authoritative_ = true;
    }
    void clear_last_type_export_authoritative() noexcept {
        last_type_export_authoritative_ = false;
        last_partial_cs_live_ = false;
    }
    // Issue #2621: last infer_flat_partial cone soft/hard truncate fidelity.
    [[nodiscard]] bool last_partial_cone_truncated() const noexcept {
        return last_partial_cone_truncated_;
    }
    [[nodiscard]] std::uint64_t last_partial_cone_dropped() const noexcept {
        return last_partial_cone_dropped_;
    }
    // Issue #2460: true when last infer_flat_partial ownership re-sim
    // failed (dirty linear set). Soft = notes+Warning; production/strict
    // also set_node_error TypeError. Boundary Full audit still runs.
    [[nodiscard]] bool last_partial_linear_revalidate_fail() const noexcept {
        return last_partial_linear_revalidate_fail_;
    }
    // Issue #2514: sticky synth hard-fail from last infer_flat /
    // infer_flat_partial (engine is short-lived). Soft Warning does NOT
    // set this. Boundary / finish_mutate_hard_gate consume via clear.
    // Counter ownership: linear_synth_* (#2357) = synthesize phase;
    // linear_invariant_fail = post-mutate audit only (no double-count when
    // synth hard-fail forces early exit before audit linear walk).
    // Issue #5476: the persistent TypeChecker is shared by the eval thread
    // and fiber bodies (boundary clear / post-mutate typecheck / automatic
    // typecheck). These flags are plain data today; atomics keep the
    // read-modify-write well-defined without a lock on the inference path.
    [[nodiscard]] bool last_linear_synth_hard_fail() const noexcept {
        return last_linear_synth_hard_fail_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t last_linear_synth_violation_count() const noexcept {
        return last_linear_synth_violation_count_.load(std::memory_order_relaxed);
    }
    void clear_last_linear_synth_hard_fail() noexcept {
        last_linear_synth_hard_fail_.store(false, std::memory_order_relaxed);
        last_linear_synth_violation_count_.store(0, std::memory_order_relaxed);
    }
    // Issue #3044: sticky uncovered-tag hard-fail from last infer.
    [[nodiscard]] bool last_uncovered_bidirectional_tag_hard_fail() const noexcept {
        return last_uncovered_bidirectional_tag_hard_fail_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t last_uncovered_bidirectional_tag_count() const noexcept {
        return last_uncovered_bidirectional_tag_count_.load(std::memory_order_relaxed);
    }
    void clear_last_uncovered_bidirectional_tag() noexcept {
        last_uncovered_bidirectional_tag_hard_fail_.store(false, std::memory_order_relaxed);
        last_uncovered_bidirectional_tag_count_.store(0, std::memory_order_relaxed);
    }
    // Issue #2180 / #2262: solve_delta_cs_ after partial import (commit reuse).
    // True when the long-lived CS has dirty/touched/occurrence work after
    // any infer_flat_partial (not only composite).
    [[nodiscard]] bool commit_cs_has_work() const noexcept {
        return last_partial_cs_live_ || solve_delta_cs_.is_dirty() ||
               solve_delta_cs_.touched_roots_size() > 0 ||
               solve_delta_cs_.occurrence_priority_roots_size() > 0 ||
               solve_delta_cs_.let_poly_dirty_roots_size() > 0 || !last_occurrence_vars_.empty();
    }
    // Issue #2262: process-wide import counters (test/Agent surface).
    [[nodiscard]] static std::uint64_t partial_cs_import_total() noexcept {
        return g_partial_cs_import_total.load(std::memory_order_relaxed);
    }
    [[nodiscard]] static std::uint64_t partial_cs_import_skip_total() noexcept {
        return g_partial_cs_import_skip_total.load(std::memory_order_relaxed);
    }

    // Issue #283 follow-up #5 / #627: bidirectional-mode opt-out.
    // Forwarded to InferenceEngine in infer_flat / infer_flat_partial.
    void set_bidirectional_mode(bool b) noexcept { bidirectional_mode_ = b; }
    [[nodiscard]] bool bidirectional_mode() const noexcept { return bidirectional_mode_; }

    // Issue #627: narrowing evidence captured by the most recent
    // infer_flat_partial call (for post-mutate lowering freshness).
    [[nodiscard]] std::uint32_t last_partial_narrowing_evidence() const noexcept {
        return last_partial_narrowing_evidence_;
    }
    // Issue #2359: last predicate-memo epoch-health snapshot from the
    // most recent infer_flat_partial (engine is short-lived; Agents
    // read these via query:type-incremental-fidelity-stats when no
    // long-lived guard_infer_engine is present).
    [[nodiscard]] std::size_t last_predicate_memo_live() const noexcept {
        return last_predicate_memo_live_;
    }
    [[nodiscard]] std::size_t last_predicate_memo_stale_vs_epoch() const noexcept {
        return last_predicate_memo_stale_vs_epoch_;
    }

    // Issue #130: cache hit rate (0.0 .. 1.0). Computed
    // as hits / (hits + misses + stale). Returns 0.0 if
    // no incremental checks have been done. Useful for
    // profiling mutation-heavy workloads: a high hit rate
    // (e.g. >0.7) means the dirty-tracking is working
    // well; a low hit rate (e.g. <0.3) means most
    // mutations touch too much of the AST.
    double cache_hit_rate() const {
        const auto s = stats_;
        const std::uint64_t total = s.cache_hits + s.cache_misses + s.stale_cache;
        if (total == 0)
            return 0.0;
        return static_cast<double>(s.cache_hits) / static_cast<double>(total);
    }

    // Issue #148 Phase 4: partial re-inference entry point.
    // Given a MutationRecord, identify the affected node set
    // (via affected_subtree_from_mutation), re-infer each
    // affected node incrementally (add_delta + solve_delta
    // per node), and update IncrementalStats. The unaffected
    // nodes keep their cached type_id (cache hit).
    //
    // The MVP does per-node re-inference. A more efficient
    // batched approach (re-synthesize the subtree once, then
    // solve_delta) is a follow-up if the benchmark in Phase 6
    // shows the per-node overhead is significant.
    //
    // Returns the number of nodes that were re-inferred.
    // cache_hits is the number of nodes that were NOT in the
    // affected set (i.e. kept their cached type_id).
    std::size_t infer_flat_partial(aura::ast::FlatAST& flat, const aura::ast::StringPool& pool,
                                   const aura::ast::MutationRecord& rec,
                                   aura::diag::DiagnosticCollector& diag);

    // Issue #411 fu1 follow-up #3: per-DefUseIndex-tracker-
    // aware overload. When `per_defuse_index_tracker` is
    // non-null AND the mutation record's sym_id is in the
    // tracker, the O(uses) per-DefUseIndex path is used
    // (replaces the O(n) per_symbol walk with an O(K)
    // lookup where K is the use-site count for that
    // specific binding). When the tracker is null or the
    // sym isn't tracked, falls back to the existing
    // O(n) `affected_subtree_for_symbol` walk. Falls back
    // further to the ancestor walk if neither path yields
    // a non-empty affected set.
    //
    // The metric bumps (per_symbol vs per_defuse_index vs
    // ancestor) tell the user which path was used. The
    // speedup ratio =
    // per_defuse_index_visited_total /
    // per_symbol_reinfer_visited_total (over time)
    // measures the optimization's effectiveness.
    std::size_t infer_flat_partial(aura::ast::FlatAST& flat, const aura::ast::StringPool& pool,
                                   const aura::ast::MutationRecord& rec,
                                   aura::diag::DiagnosticCollector& diag,
                                   void* per_defuse_index_tracker,
                                   std::span<const aura::ast::MutationRecord> extra_recs = {});

    // Issue #2516: documented dirty-transaction entry for typed_mutate
    // partial paths. Same implementation as infer_flat_partial; the name
    // source-cites the fixed order:
    //   1. invalidate_type_dep_for_nodes(dirty seeds)
    //   2. re-infer / re-record type dependencies
    //   3. mirror_type_affected_to_cascade(post-infer affected)
    //   3b. remirror_persisted_residual_castops (#3120 / #3228) after wipe
    //       (including empty cone — columnar under-mark)
    // Empty dirty → no invalidate / no mirror cost. Prefer this name in
    // new call sites; existing infer_flat_partial callers already run
    // the same ordered txn (single production body).
    //
    // Issue #2560: after cone build (primary + type_dep + cascade + #2283
    // merge), soft/hard cone caps apply before phase 1 (env
    // AURA_PARTIAL_CONE_SOFT / HARD; per-TypeId fan-out
    // AURA_TYPE_DEP_FANOUT_CAP). Order of #2516 phases is unchanged.
    //
    // Issue #3686: extra_recs unions additional MutationRecords into the
    // partial cone (Production/Full outermost Guard batch). Empty span
    // (Soft/Off or single-op) is zero extra — still log.back() only.
    std::size_t
    infer_flat_partial_with_dirty_txn(aura::ast::FlatAST& flat, const aura::ast::StringPool& pool,
                                      const aura::ast::MutationRecord& rec,
                                      aura::diag::DiagnosticCollector& diag,
                                      void* per_defuse_index_tracker = nullptr,
                                      std::span<const aura::ast::MutationRecord> extra_recs = {}) {
        return infer_flat_partial(flat, pool, rec, diag, per_defuse_index_tracker, extra_recs);
    }

    // Issue #116: deferred CoercionNode insertion. infer_flat
    // now collects coercion intent in this map rather than
    // mutating the FlatAST directly. The caller is expected
    // to apply it via `apply_coercion_map(flat, take_coercions())`
    // after type checking is done — typically right before
    // lowering to IR. The map is consumed (moved-out) on take
    // so subsequent infer_flat calls start from an empty map.
    const CoercionMap& last_coercions() const { return last_coercions_; }
    CoercionMap take_coercions() { return std::move(last_coercions_); }
    // Issue #3545: persist-reject undo of apply_coercion_map mark_eliminated.
    void unmark_eliminated_recent(std::size_t n) noexcept { last_coercions_.unmark_eliminated(n); }
    // Issue #3318: restamp leftover CoercionMap blame onto the live
    // session / mutation-epoch mid (outermost success). Empty map: 0.
    void restamp_coercion_epoch_blame() noexcept { last_coercions_.restamp_epoch_blame(); }

    // Convenience: infer_flat + apply deferred coercions to
    // the FlatAST in one call. Use this when the caller is
    // about to lower the AST to IR and needs CoercionNodes
    // present. For pure type-checking paths (e.g. the
    // `typecheck` command that just reports types) the plain
    // `infer_flat` is sufficient and avoids unnecessary work.
    aura::core::TypeId infer_flat_apply(aura::ast::FlatAST& flat, aura::ast::StringPool& pool,
                                        aura::ast::NodeId node,
                                        aura::diag::DiagnosticCollector& diag) {
        auto tid = infer_flat(flat, pool, node, diag);
        auto cm = take_coercions();
        if (!cm.empty()) {
            // Issue #1425: identity elision inside apply_coercion_map.
            DeadCoercionAstStats dce_stats;
            apply_coercion_map(flat, cm, &dce_stats, &cm);
            (void)dce_stats;
            // Issue #1615: post-coercion linear reval is invoked from
            // check_before_lowering / Evaluator typecheck paths (declaration
            // lives after this class body).
        }
        return tid;
    }

    // Issue #79: strict type-check mode.
    //
    // When strict == true, `is_coercible` rejects cross-type coercions
    // (e.g. Int ↔ String) and the type-checker reports them as hard
    // `TypeError` diagnostics rather than silent `Note`s that pass
    // through `has_errors() == false`. Dynamic ↔ X (gradual core) is
    // still allowed in both modes.
    //
    // Default is `false` for backward compatibility with existing
    // callers (EDSL, tests). `CompilerService::typecheck()` opts in
    // because that's what users mean by "typecheck".
    void set_strict(bool s) {
        strict_ = s;
        solve_delta_cs_.set_unify_gradual_mode(effective_gradual_permissiveness());
    }
    bool is_strict() const { return strict_; }

    // Issue #2992: ground-type diagnostic knob. Forwarded to the
    // per-call InferenceEngine. set_strict(true) still wins.
    // Issue #3202: also syncs long-lived CS unify mode.
    // Issue #3430: production_defaults forces Strict (SSOT).
    void set_gradual_permissiveness(GradualPermissiveness p) noexcept {
        gradual_permissiveness_ = p;
        solve_delta_cs_.set_unify_gradual_mode(effective_gradual_permissiveness());
    }
    [[nodiscard]] GradualPermissiveness gradual_permissiveness() const noexcept {
        return gradual_permissiveness_;
    }
    [[nodiscard]] GradualPermissiveness effective_gradual_permissiveness() const noexcept {
        // Issue #3430: production_defaults is Strict without waiting for
        // Hard-gate set_strict (I1 residual of #3202). Soft / Off keep
        // set_strict / env Balanced.
        if (aura::compiler::typed_audit::production_defaults_active())
            return GradualPermissiveness::Strict;
        return strict_ ? GradualPermissiveness::Strict : gradual_permissiveness_;
    }

    explicit TypeChecker(aura::core::TypeRegistry& reg)
        : types(reg)
        , solve_delta_cs_(reg) {
        // Issue #3202 / #3430: env-default Strict and production_defaults
        // must reach the long-lived CS without a later set_strict.
        solve_delta_cs_.set_unify_gradual_mode(effective_gradual_permissiveness());
        // Issue #3380: ctor no longer installs a process-global recover
        // hook. Recover is bound to the commit TypeChecker used by
        // persist via the Evaluator TLS handle (set at outermost
        // enter_mutation_boundary, cleared at outermost exit — same
        // shape as #3379's live_policy fill). Last-TC-wins on a
        // process-global slot was a half-green close of #2962 under
        // steal × dual-Evaluator (a stack TypeChecker built in
        // run_post_mutate_typecheck_no_lock could overwrite the slot
        // and a vacuous SOLVED on the wrong CS would clear the
        // victim's faces).
    }

    // Issue #2750 / #2909 / #2962: full ConstraintSystem::solve recover for
    // occurrence faces and cone-truncate + outside-If goal drop force-closure.
    // Returns true only when SOLVED (occurrence roots / narrowing restored
    // enough to commit). #2962: CONFLICT/TIMEOUT is hard fail (half-green
    // close — MutationBoundary must not ship). #2909: after SOLVED, non-empty
    // occurrence_goals_ OR priority roots preferred; empty CS with SOLVED
    // still clears truncate stamp so fingerprint path is not half-green on
    // vacuous workspaces.
    [[nodiscard]] bool try_occurrence_hard_face_full_solve_recover() noexcept {
        try {
            // Issue #2909: one elevated goal-priority reverify before full
            // solve when residual occurrence priority / goals exist.
            (void)solve_delta_cs_.try_goal_priority_reverify_before_full();
            std::vector<Constraint> unresolved;
            const auto full = solve_delta_cs_.solve(&unresolved);
            // Issue #2962: only SOLVED counts as recover success (commit gate).
            if (full == SolveResult::SOLVED) {
                // Issue #4170: the full solve does not touch the delta solve
                // status tracker, so recover SOLVED used to leave
                // last_delta_solve_status_ at the pre-recover TIMEOUT/CONFLICT
                // — commit_readiness's #3108 re-gate then false-rejected the
                // legitimate recover off the stale snapshot. Stamp SOLVED so
                // the post-recover live status matches the recover outcome.
                last_delta_solve_status_ = SolveResult::SOLVED;
                // Issue #4174: stage the truncation restore point BEFORE the
                // clear — commit_readiness may still force recovered=false
                // (#3108 re-gate / other post-recover gate) after this fn
                // returns true, and the denied commit must not keep the
                // half-clean cleared state (retry vacuous-SOLVEs leftover
                // EQUALs / misses the truncate hard face).
                solve_delta_cs_.note_recover_truncation_snapshot();
                recover_trunc_pending_ = true;
                recover_trunc_cone_truncated_ = last_partial_cone_truncated_;
                recover_trunc_cone_dropped_ = last_partial_cone_dropped_;
                solve_delta_cs_.note_full_solve_cleared_truncation();
                // Clear engine-local truncate stamp so next fidelity proof
                // does not re-observe half-green truncate (#2842 fingerprint).
                last_partial_cone_truncated_ = false;
                last_partial_cone_dropped_ = 0;
                return true;
            }
            // CONFLICT / TIMEOUT / other → recover fail (commit hard-reject).
        } catch (...) {
            // [SILENCE-PRIM-#1669] Issue #2750: recover path must not throw past
            // commit_readiness — fail closed by returning false (class A).
        }
        return false;
    }
    // Issue #4174: roll back the truncation clear staged by the last recover-
    // true. commit_readiness calls the C ABI wrapper
    // (aura_typed_audit_recover_truncation_rollback) whenever a post-recover
    // gate (#3108 re-gate) forces recovered=false, so a denied commit leaves
    // the CS consistently LATCHED — not half-clean. Restores both layers:
    // the ConstraintSystem reverify/blame truncation snapshot and the
    // engine-local cone truncate stamps. Returns true when a pending snapshot
    // was consumed (a rollback actually fired); false = nothing pending
    // (fresh TC, accept path, already rolled back) — idempotent.
    [[nodiscard]] bool rollback_occurrence_recover_truncation_clear() noexcept {
        if (!recover_trunc_pending_)
            return false;
        recover_trunc_pending_ = false;
        (void)solve_delta_cs_.restore_recover_truncation_snapshot();
        last_partial_cone_truncated_ = recover_trunc_cone_truncated_;
        last_partial_cone_dropped_ = recover_trunc_cone_dropped_;
        return true;
    }
    // Issue #3380: recover is invoked directly on the commit TC bound
    // to the live Evaluator (C ABI
    // aura_typed_audit_try_occurrence_hard_face_full_solve_recover in
    // evaluator_mutation_boundary.cpp). No process-global fn/ctx slot
    // (last-TC-wins is closed).

    // Issue #2995: pure health snapshot. Soft + empty goals / no faces
    // is loads only (no persist write, no recover, counters stable).
    [[nodiscard]] OccurrenceCommitHealth evaluate_occurrence_commit_health() const noexcept {
        OccurrenceCommitHealth h;
        h.goals_live = solve_delta_cs_.occurrence_goals_size();
        h.persist_size = solve_delta_cs_.occurrence_persist_log_size();
        using namespace aura::compiler::typed_audit;
        if (occurrence_empty_after_fence_total_v_read() > 0)
            h.faces_bitmask |= kOccurrenceCommitFaceEmptyAfterFence;
        if (cone_outside_goal_drop_total_v_read() > 0)
            h.faces_bitmask |= kOccurrenceCommitFaceConeOutside;
        if (refined_consistency_drift_face_hit())
            h.faces_bitmask |= kOccurrenceCommitFaceRefinedDrift;
        std::uint64_t live_fp = 0;
        const auto& goals = solve_delta_cs_.occurrence_goals_for_test();
        if (!goals.empty()) {
            std::uint64_t acc = ::aura::core::consts::kFnvOffsetBasis;
            const auto n = goals.size() < kProofGoalFingerprintMaxGoals
                               ? goals.size()
                               : kProofGoalFingerprintMaxGoals;
            for (std::size_t i = 0; i < n; ++i) {
                const auto& g = goals[i];
                acc = mix_occurrence_goal_into_fingerprint(acc, g.var.index, g.refined.index,
                                                           g.predicate_cond_node,
                                                           g.source_mutation_id, g.epoch);
            }
            live_fp = (acc != 0) ? acc : 1;
        }
        const auto stamped_fp = last_proof_goal_fingerprint_v_read();
        const auto stamped_n = last_proof_live_goal_count_v_read();
        const bool have_stamp = stamped_fp != 0 || stamped_n != 0;
        h.fingerprint_ok = !have_stamp || stamped_fp == live_fp;
        if (!h.fingerprint_ok)
            h.faces_bitmask |= kOccurrenceCommitFaceFingerprintMismatch;
        const bool hard = production_defaults_active() || get_strategy() == AuditStrategy::Full;
        // Issue #3418: overflow is not a matching prefix — expose via the
        // existing fingerprint-mismatch face (no new query key). Soft observes.
        if (hard && goals.size() > kProofGoalFingerprintMaxGoals) {
            h.fingerprint_ok = false;
            h.faces_bitmask |= kOccurrenceCommitFaceFingerprintMismatch;
        }
        // Recover authority: empty_after_fence / cone_outside / refined_drift
        // (AC2). Fingerprint mismatch is Agent-visible but does not force
        // recover (rehydrate stamps epoch=0, which would false-positive).
        const auto recover_faces = h.faces_bitmask & (kOccurrenceCommitFaceEmptyAfterFence |
                                                      kOccurrenceCommitFaceConeOutside |
                                                      kOccurrenceCommitFaceRefinedDrift);
        h.needs_recover = hard && recover_faces != 0;
        h.recovered_ok = occurrence_commit_health_recovered_ok_v_read() != 0;
        return h;
    }

    // Issue #2995: Soft → evaluate only. production + needs_recover →
    // exactly one try_occurrence_hard_face_full_solve_recover. Success
    // clears face stamps per existing recover semantics. Fail leaves
    // faces so commit_readiness still uses existing force_reason codes.
    bool ensure_occurrence_commit_or_recover() noexcept {
        auto h = evaluate_occurrence_commit_health();
        if (!h.needs_recover)
            return true;
        using namespace aura::compiler::typed_audit;
        g_occurrence_commit_health_ensure_total.fetch_add(1, std::memory_order_relaxed);
        const bool ok = try_occurrence_hard_face_full_solve_recover();
        if (ok) {
            clear_cone_outside_goal_drop_for_test();
            clear_occurrence_empty_after_fence_for_test();
            clear_partial_cone_truncate_for_test();
            g_refined_consistency_drift_face.store(0, std::memory_order_relaxed);
            g_occurrence_hard_face_recover_success_total.fetch_add(1, std::memory_order_relaxed);
            g_occurrence_commit_health_recover_ok_total.fetch_add(1, std::memory_order_relaxed);
            g_occurrence_commit_health_recovered_ok.store(1, std::memory_order_relaxed);
        } else {
            g_occurrence_hard_face_recover_fail_total.fetch_add(1, std::memory_order_relaxed);
            g_occurrence_commit_health_recover_fail_total.fetch_add(1, std::memory_order_relaxed);
            g_occurrence_commit_health_recovered_ok.store(0, std::memory_order_relaxed);
        }
        h = evaluate_occurrence_commit_health();
        publish_occurrence_commit_health(h.faces_bitmask, static_cast<std::uint64_t>(h.goals_live),
                                         static_cast<std::uint64_t>(h.persist_size),
                                         h.needs_recover, ok, h.fingerprint_ok);
        return ok;
    }

    // Issue #1414: expose a persistent ConstraintSystem so
    // CompilerService::solve_delta_cached can key its cache by
    // dirty_set_hash / vars_hash across calls. Distinct from the
    // short-lived InferenceEngine::cs_ used during infer_flat.
    [[nodiscard]] ConstraintSystem& constraint_system() noexcept { return solve_delta_cs_; }
    [[nodiscard]] const ConstraintSystem& constraint_system() const noexcept {
        return solve_delta_cs_;
    }
    // Issue #2221: test injects for composite blame-complete gate
    // (forwards to the persistent solve_delta ConstraintSystem).
    void force_last_blame_incomplete_for_test(std::uint64_t mutation_id = 2221,
                                              std::uint32_t affected_node = 1) noexcept {
        solve_delta_cs_.force_last_blame_incomplete_for_test(mutation_id, affected_node);
    }
    void force_last_blame_complete_for_test(std::uint64_t mutation_id = 2221,
                                            std::uint32_t predicate = 7,
                                            std::uint32_t affected_node = 3) noexcept {
        solve_delta_cs_.force_last_blame_complete_for_test(mutation_id, predicate, affected_node);
    }
    // Issue #4171: empty-chain inject on the persistent solve_delta CS —
    // the surface aura_typed_audit_fill_from_live_tc reads via
    // constraint_system() (same CS commit_cs_has_work() consults).
    void force_last_blame_empty_for_test() noexcept {
        solve_delta_cs_.force_last_blame_empty_for_test();
    }

    // Issue #5876: post-infer FORMATTED type snapshot of the previous partial
    // cone. Formatted strings survive per-infer FUNC interning (raw type ids
    // do not: every infer allocates a fresh FUNC entry, so an id diff marks
    // every caller "changed"). The phase-3 mirror helper owns the lifecycle
    // through this seam, so the state stays private (#4837 module tidy).
    [[nodiscard]] bool cone_mirror_already_mirrored(std::uint64_t mutation_id) const noexcept {
        return mutation_id != 0 && mutation_id == last_mirrored_mutation_id_;
    }
    // nullptr when this id has no baseline entry yet (new subtree: mirror it).
    [[nodiscard]] const std::string* cone_mirror_prev_type(std::uint32_t node_id) const noexcept {
        const auto it = last_cone_post_types_.find(node_id);
        return it == last_cone_post_types_.end() ? nullptr : &it->second;
    }
    // Issue #5876: the outermost Guard can run a second post-mutate typecheck
    // in the same boundary (#3658). Record that this mutation's IR marks are
    // already placed so the second pass does not re-mirror the cone.
    void note_cone_mirror_placed(std::uint64_t mutation_id) noexcept {
        last_mirrored_mutation_id_ = mutation_id;
    }
    void reset_cone_mirror_baseline(std::size_t reserve_n) {
        last_cone_post_types_.clear();
        last_cone_post_types_.reserve(reserve_n);
    }
    void record_cone_mirror_type(std::uint32_t node_id, std::string type) {
        last_cone_post_types_.emplace(node_id, std::move(type));
    }

private:
    // Issue #1414: TypeChecker-owned ConstraintSystem for the
    // solve_delta cache path (see constraint_system()).
    ConstraintSystem solve_delta_cs_;

    // name → 模块源文件路径（来自 inject_type_sigs 的 module_src）
    std::unordered_map<std::string, std::string, aura::core::TransparentStringHash, std::equal_to<>>
        type_module_src_;

    // name → declared TypeId, set by inject_type_sigs and passed
    // to InferenceEngine so each declared name can be bound to
    // the env even if its TypeId is shared with another name
    // (post-#70 interning).
    std::unordered_map<std::string, aura::core::TypeId, aura::core::TransparentStringHash,
                       std::equal_to<>>
        type_sigs_;
    // Issue #5533: invalidated at the start of inject_type_sigs.
    DeclaredSigBase declared_sig_base_{};

    // Issue #72: incremental typecheck stats (accumulated across
    // infer_flat calls for test visibility).
    IncrementalStats stats_{};

    // Issue #79: strict type-check mode. When true, the InferenceEngine
    // rejects cross-type coercions (Int ↔ String, Int ↔ Bool, etc.) and
    // reports them as TypeError instead of silently coercing via Notes.
    bool strict_ = false;

    // Issue #2992: ground-type diagnostic knob (env default Balanced).
    GradualPermissiveness gradual_permissiveness_ = gradual_permissiveness_from_env();

    // Issue #168: cache epoch. Set by CompilerService to the
    // global mutation_epoch_ (#166) before each infer_flat
    // call. Forwarded to the per-call InferenceEngine, which
    // invalidates its cache on epoch advance.
    std::uint64_t cache_epoch_ = 0;

    // Issue #5876: post-infer FORMATTED type snapshot of the previous partial
    // cone, plus the mutation id whose IR marks were already placed (see the
    // cone_mirror_* seam above).
    std::unordered_map<std::uint32_t, std::string> last_cone_post_types_;
    std::uint64_t last_mirrored_mutation_id_ = 0;

    // Issue #4397: evaluator Primitives* plus lookup, held as a function
    // pointer so this module does not import aura.compiler.evaluator.
    bool (*registered_prim_probe_)(const void* ctx, std::string_view name) noexcept = nullptr;
    const void* registered_prim_ctx_ = nullptr;
    // Issue #4587: host bindings the workspace flat does not declare.
    std::vector<std::string> host_visible_names_;
    std::uint64_t host_names_fp_ = 0;
    // Issue #4682 fix 3: filtered host-name set handed to each engine.
    std::shared_ptr<const TypeEnv::HostNameSet> host_name_set_;

    // Issue #1407 R1: ConstraintSolver engine-level cache.
    // Per NodeId, store the (epoch, constraints_hash, solve_result)
    // tuple that was observed on the most recent infer_flat call.
    // A repeat call with the same (NodeId, epoch, hash) skips
    // the constraint solver entirely — returns the cached
    // SolveResult. The cache lives on the TypeChecker (not the
    // per-call InferenceEngine) because the engine is
    // short-lived and re-constructed every infer_flat.
    //
    // Why this matters: today every infer_flat call builds a
    // fresh ConstraintSystem, runs cs_.add() N times for the
    // node's children, and runs cs_.solve() — even when the
    // same node is inferred over and over with no mutation in
    // between. The constraint solver is the dominant cost on
    // large workspaces; caching its outcome per NodeId turns
    // a typical repeat-infer into an O(1) hash lookup.
    //
    // Invalidated by:
    //   - epoch advance (any mutation that bumps mutation_epoch_
    //     and is propagated here via set_cache_epoch)
    //   - constraints hash mismatch (the AST changed shape under
    //     the same NodeId — e.g. a typed_mutation rewrote the body)
    //
    // Bound: cap at 4096 entries; on overflow, evict the entire
    // cache (cheap, repopulates on demand). Same pattern as
    // predicate_memo_.
    static constexpr std::size_t CS_CACHE_MAX_ENTRIES = 4096;
    struct CachedConstraintSolution {
        std::uint64_t epoch = 0;
        std::uint64_t constraints_hash = 0;
        SolveResult result = SolveResult::SOLVED;
        aura::core::TypeId inferred_type{}; // Issue #1407 R1: also cache the inferred type
    };
    std::unordered_map<aura::ast::NodeId, CachedConstraintSolution> cs_cache_;

public:
    // Issue #1407 R1: look up a cached constraint solution.
    // Returns true (and fills `out_result` + `out_type`) on a
    // hit (epoch + constraints_hash match); returns false on
    // miss or when called without a prior set_cache_epoch.
    [[nodiscard]] bool cs_cache_lookup(aura::ast::NodeId id, std::uint64_t expected_epoch,
                                       std::uint64_t constraints_hash, SolveResult& out_result,
                                       aura::core::TypeId& out_type) noexcept {
        ++stats_.cs_cache_lookups;
        auto it = cs_cache_.find(id);
        if (it == cs_cache_.end())
            return false;
        if (it->second.epoch != expected_epoch)
            return false;
        if (it->second.constraints_hash != constraints_hash)
            return false;
        ++stats_.cs_cache_hits;
        out_result = it->second.result;
        out_type = it->second.inferred_type;
        return true;
    }
    // Issue #1407 R1: store a constraint solution. Bumps
    // predicate_memo_evictions_-style counter on overflow.
    void cs_cache_store(aura::ast::NodeId id, std::uint64_t epoch, std::uint64_t constraints_hash,
                        SolveResult result, aura::core::TypeId inferred_type) {
        if (cs_cache_.size() >= CS_CACHE_MAX_ENTRIES) {
            // Wholesale eviction (same pattern as predicate_memo_).
            cs_cache_.clear();
        }
        cs_cache_[id] = CachedConstraintSolution{epoch, constraints_hash, result, inferred_type};
    }
    // Issue #1407 R1: clear the cache (e.g. on arena reset or
    // explicit test setup). Test-visible via stats_ counters.
    void cs_cache_clear() noexcept { cs_cache_.clear(); }
    [[nodiscard]] std::size_t cs_cache_size() const noexcept { return cs_cache_.size(); }
    // Issue #1407 R1: hash a Constraint set. Used by callers
    // (InferenceEngine / ConstraintSystem path) to compute the
    // fingerprint stored alongside the cached SolveResult.
    // Cheap O(N) mix over kind + lhs.index + rhs.index; not
    // cryptographically strong — just needs to detect "same
    // shape" reliably.
    static std::uint64_t hash_constraints(const std::vector<Constraint>& cs) noexcept {
        std::uint64_t h = 1469598103934665603ull; // FNV-1a 64-bit offset
        for (const auto& c : cs) {
            h ^= static_cast<std::uint64_t>(c.kind);
            h *= ::aura::core::consts::kFnvPrime;
            h ^= static_cast<std::uint64_t>(c.lhs.index);
            h *= ::aura::core::consts::kFnvPrime;
            h ^= static_cast<std::uint64_t>(c.rhs.index);
            h *= ::aura::core::consts::kFnvPrime;
        }
        // Mix in the count so an empty set ≠ 1-element set ≠ 2-element set.
        h ^= static_cast<std::uint64_t>(cs.size());
        h *= ::aura::core::consts::kFnvPrime;
        return h;
    }
    // Issue #1407 R1: hash a single AST node's "type-relevant
    // shape" — tag, sym_id, integer / float value, and the
    // hashes of immediate children. This is the fingerprint
    // used to validate a cached SolveResult: if the AST shape
    // under the NodeId hasn't changed, the constraints
    // generated will be the same and the cached solve outcome
    // is safe to reuse.
    //
    // Bounded depth (8) so a deep AST doesn't cause a stack
    // overflow or an O(n²) hash walk on every lookup. The
    // fingerprint is for cache validation only — collisions
    // cause a (rare) cache miss, never a wrong type.
    static std::uint64_t hash_node_shape(const aura::ast::FlatAST& flat, aura::ast::NodeId id,
                                         std::uint32_t depth = 0) noexcept;
    // Issue #1407 R1: same shape hash, but computed from an
    // already-fetched NodeView (avoids the flat.get call in
    // the recursive step). Internal helper.
    static std::uint64_t hash_node_shape_recursive(const aura::ast::FlatAST& flat,
                                                   const aura::ast::NodeView& v,
                                                   std::uint32_t depth) noexcept;

    // Issue #518: Evaluator observability hooks + last refresh
    // count from infer_flat_partial.
    std::function<void()> on_narrowing_refresh_;
    std::function<void()> on_selective_recheck_;
    std::function<void(std::size_t)> on_touched_roots_snapshot_;
    std::function<void()> on_cross_delta_conflict_;
    std::uint64_t last_occurrence_refresh_count_ = 0;
    // Issue #2180: occurrence vars + CS-live flag for composite commit reuse.
    std::vector<aura::core::TypeId> last_occurrence_vars_;
    bool last_partial_cs_live_ = false;
    // Issue #3003: last solve + type-export authority (Production fail-closed).
    SolveResult last_delta_solve_status_ = SolveResult::SOLVED;
    // Issue #5321 (delta-scoped proof): node + position scope of the last
    // partial pass. A TypeError outside it belongs to a re-typed caller body.
    std::unordered_set<std::uint32_t> delta_scope_nodes_;
    std::unordered_set<std::uint64_t> delta_scope_locs_;
    bool delta_scope_active_ = false;
    std::unordered_map<std::uint64_t, std::uint32_t> baseline_diag_counts_;
    bool last_type_export_authoritative_ = true;
    // Issue #2621: last partial cone truncate (soft/hard overflow #2560).
    bool last_partial_cone_truncated_ = false;
    std::uint64_t last_partial_cone_dropped_ = 0;
    // Issue #4174: pending truncation restore point staged by the last
    // recover-true (see rollback_occurrence_recover_truncation_clear).
    bool recover_trunc_pending_ = false;
    bool recover_trunc_cone_truncated_ = false;
    std::uint64_t recover_trunc_cone_dropped_ = 0;
    // Issue #2672: drift-injection soak for #2646 cone-truncate outside-cone
    // invalidate. Test-only helper — forces the per-call state that
    // infer_flat_partial would set when its partial cone is truncated
    // (last_partial_cone_truncated_ + last_partial_cone_dropped_), and
    // mirrors to the process-wide atomics via
    // typed_audit::publish_partial_cone_truncate so #2621
    // commit_readiness gate sees the truncated state. Hermetic —
    // no production cost outside test builds. AC1/AC2 path drives the
    // existing #2646 wiring at infer_flat_partial cone-truncate branch
    // (type_checker_impl.cpp:8035-8066); AC4 ordering invariant
    // (outside invalidate AFTER #2622 sync) is preserved unchanged.
    //
    // Note: declared on TypeChecker (NOT InferenceEngine) because the
    // last_partial_cone_* members live on TypeChecker — the engine is
    // short-lived per infer_flat call, so per-call state is accumulated
    // on the long-lived TypeChecker for visibility.
    void force_partial_cone_truncate_for_test(std::uint64_t dropped_count) noexcept;
    // Issue #2460: last infer_flat_partial dirty ownership re-sim failed.
    bool last_partial_linear_revalidate_fail_ = false;
    // Issue #2514: sticky linear-synth hard-fail from last engine life.
    std::atomic<bool> last_linear_synth_hard_fail_{false};
    std::atomic<std::uint64_t> last_linear_synth_violation_count_{0};
    std::atomic<bool> last_uncovered_bidirectional_tag_hard_fail_{false};
    std::atomic<std::uint64_t> last_uncovered_bidirectional_tag_count_{0};

    // Issue #283 follow-up #5 / #627: plumb bidirectional flag
    // from CompilerService into per-call InferenceEngine instances.
    bool bidirectional_mode_ = true;
    // Issue #627: last narrowing evidence from infer_flat_partial.
    std::uint32_t last_partial_narrowing_evidence_ = 0;
    // Issue #2359: last predicate-memo epoch-health snapshot (engine
    // is ephemeral; Agents query these after partial).
    std::size_t last_predicate_memo_live_ = 0;
    std::size_t last_predicate_memo_stale_vs_epoch_ = 0;

    // Issue #116: see last_coercions() / take_coercions() above.
    CoercionMap last_coercions_;

    // Issue #387: Type Dependency Graph — maps TypeId → list of
    // NodeIds that reference that type. Built incrementally as
    // set_type_with_gen() stamps types onto AST nodes during
    // inference. The full scope (#387 AC) is "single-node
    // mutation triggers O(affected) re-inference instead of broad
    // re-check" — the actual re-inference wiring is a follow-up;
    // this scope-limited close ships the data structure +
    // observability surface.
    //
    // Keyed by raw TypeId (uint32_t), value is epoch-stamped edges
    // (Issue #2355 TypeDepEdge). Epoch-0 edges are untagged sentinels
    // (survive epoch prune). Per-bucket cap kTypeDepBucketCap bounds
    // long AI sessions. Reset on clear() / TypeChecker destroy.
    std::unordered_map<std::uint32_t, std::vector<TypeDepEdge>> type_dep_graph_;

    // Issue #387: type dep graph observability (3 counters).
    // type_dep_graph_size = number of distinct TypeIds tracked
    // type_dep_graph_lookups = total lookups via
    //                            affected_nodes_for_type()
    // type_dep_graph_hits = lookups that found >= 1 dependent
    //                        node (a "real" hit; non-hits are
    //                        TypeIds nobody references, often
    //                        TypeVars that were unified away)
    std::uint64_t type_dep_graph_lookups_ = 0;
    std::uint64_t type_dep_graph_hits_ = 0;

public:
    // Issue #387 / #2355: record that NodeId `node` references TypeId
    // `tid`. Stamps cache_epoch_ on the edge. Cap per-bucket at
    // kTypeDepBucketCap with generational compact (drop oldest half).
    void record_type_dependency(std::uint32_t tid, aura::ast::NodeId node) {
        if (tid == 0)
            return; // 0 = uninitialized, skip
        auto& vec = type_dep_graph_[tid];
        if (vec.size() >= kTypeDepBucketCap) {
            // Generational compact: drop oldest half of the bucket.
            const auto drop = vec.size() / 2;
            vec.erase(vec.begin(), vec.begin() + static_cast<std::ptrdiff_t>(drop));
            g_type_dep_graph_cap_evict_total.fetch_add(1, std::memory_order_relaxed);
            if (metrics_) {
                static_cast<CompilerMetrics*>(metrics_)->type_dep_graph_cap_evict_total.fetch_add(
                    1, std::memory_order_relaxed);
            }
        }
        vec.push_back(TypeDepEdge{node, cache_epoch_});
    }

    // Issue #387: query the affected-node set for a TypeId.
    // Returns NodeIds from stamped edges. Callers should filter
    // against the current FlatAST (stale entries from re-inferred
    // nodes whose type changed).
    //
    // Bumps type_dep_graph_lookups_; bumps type_dep_graph_hits_
    // iff the returned vector is non-empty.
    //
    // Note: not const — bumps the observability counters.
    std::vector<aura::ast::NodeId> affected_nodes_for_type(std::uint32_t tid) {
        ++type_dep_graph_lookups_;
        std::vector<aura::ast::NodeId> out;
        auto it = type_dep_graph_.find(tid);
        if (it != type_dep_graph_.end() && !it->second.empty()) {
            ++type_dep_graph_hits_;
            out.reserve(it->second.size());
            for (const auto& e : it->second)
                out.push_back(e.nid);
        }
        return out;
    }

    // Issue #387: number of distinct TypeIds tracked.
    std::size_t type_dep_graph_size() const { return type_dep_graph_.size(); }

    // Issue #2355: total live edges across all TypeId buckets (for AC2 bound).
    [[nodiscard]] std::size_t type_dep_graph_edge_count() const noexcept {
        std::size_t n = 0;
        for (const auto& [_, edges] : type_dep_graph_)
            n += edges.size();
        return n;
    }

    // Issue #2355 Phase A: drop edges with epoch > 0 && epoch < min_epoch.
    // Epoch-0 sentinel edges survive (AC1). min_epoch==0 → no-op (AC3).
    // Returns number of edges dropped.
    std::size_t prune_type_dep_graph_epoch(std::uint64_t min_epoch) noexcept {
        if (min_epoch == 0)
            return 0;
        std::size_t dropped = 0;
        for (auto& [tid, edges] : type_dep_graph_) {
            (void)tid;
            const auto before = edges.size();
            edges.erase(std::remove_if(edges.begin(), edges.end(),
                                       [min_epoch](const TypeDepEdge& e) {
                                           return e.epoch > 0 && e.epoch < min_epoch;
                                       }),
                        edges.end());
            dropped += before - edges.size();
        }
        if (dropped > 0) {
            g_type_dep_graph_stale_drop_total.fetch_add(dropped, std::memory_order_relaxed);
            g_type_dep_graph_entries_dropped.fetch_add(dropped, std::memory_order_relaxed);
            if (metrics_) {
                auto* m = static_cast<CompilerMetrics*>(metrics_);
                m->type_dep_graph_stale_drop_total.fetch_add(dropped, std::memory_order_relaxed);
                m->type_dep_graph_entries_dropped.fetch_add(dropped, std::memory_order_relaxed);
            }
        }
        g_type_dep_graph_prune_total.fetch_add(1, std::memory_order_relaxed);
        if (metrics_) {
            static_cast<CompilerMetrics*>(metrics_)->type_dep_graph_prune_total.fetch_add(
                1, std::memory_order_relaxed);
        }
        return dropped;
    }

    // Issue #2320 / #2355: prune stale NodeIds from type_dep_graph_ against
    // live FlatAST. Bounded live entries — long multi-round Agent sessions
    // grow vectors without bound; this drops out-of-range / type_id mismatch.
    // For each bucket, drop edges whose nid is out of range or whose
    // current flat.type_id(nid) no longer equals the bucket TypeId.
    // Bumps type_dep_graph_prune_total + type_dep_graph_entries_dropped.
    // #387 live_filter (in affected_nodes_for_type) ensures no
    // false-negative empty affected for still-typed nodes (#2320 AC3).
    void prune_type_dep_graph(const aura::ast::FlatAST& flat) {
        std::uint64_t dropped = 0;
        const auto flat_size = flat.size();
        for (auto& [tid, nodes] : type_dep_graph_) {
            const auto before = nodes.size();
            nodes.erase(std::remove_if(nodes.begin(), nodes.end(),
                                       [&](const TypeDepEdge& e) {
                                           const auto n = e.nid;
                                           if (n >= flat_size)
                                               return true;
                                           if (flat.type_id(n) != tid)
                                               return true;
                                           return false;
                                       }),
                        nodes.end());
            dropped += (before - nodes.size());
        }
        g_type_dep_graph_prune_total.fetch_add(1, std::memory_order_relaxed);
        g_type_dep_graph_entries_dropped.fetch_add(dropped, std::memory_order_relaxed);
        if (metrics_ && dropped > 0) {
            auto* m = static_cast<CompilerMetrics*>(metrics_);
            m->type_dep_graph_prune_total.fetch_add(1, std::memory_order_relaxed);
            m->type_dep_graph_entries_dropped.fetch_add(dropped, std::memory_order_relaxed);
        } else if (metrics_) {
            static_cast<CompilerMetrics*>(metrics_)->type_dep_graph_prune_total.fetch_add(
                1, std::memory_order_relaxed);
        }
    }

    // Issue #2355 Phase B: remove dirty NodeIds from all type_dep buckets
    // (after expand / before re-infer re-records). Empty span → no-op (AC3).
    std::size_t invalidate_type_dep_for_nodes(std::span<const aura::ast::NodeId> dirty) noexcept {
        if (dirty.empty())
            return 0;
        std::unordered_set<aura::ast::NodeId> dead(dirty.begin(), dirty.end());
        std::size_t dropped = 0;
        for (auto& [tid, edges] : type_dep_graph_) {
            (void)tid;
            const auto before = edges.size();
            edges.erase(std::remove_if(edges.begin(), edges.end(),
                                       [&](const TypeDepEdge& e) { return dead.count(e.nid) > 0; }),
                        edges.end());
            dropped += before - edges.size();
        }
        if (dropped > 0) {
            g_type_dep_graph_invalidate_total.fetch_add(dropped, std::memory_order_relaxed);
            if (metrics_) {
                static_cast<CompilerMetrics*>(metrics_)->type_dep_graph_invalidate_total.fetch_add(
                    dropped, std::memory_order_relaxed);
            }
        }
        return dropped;
    }

    // Issue #387: clear the graph (e.g., on set-code when the
    // entire AST is rebuilt from scratch).
    void clear_type_dep_graph() {
        type_dep_graph_.clear();
        type_dep_graph_lookups_ = 0;
        type_dep_graph_hits_ = 0;
    }

    // Issue #387: getters for observability.
    std::uint64_t type_dep_graph_lookups() const { return type_dep_graph_lookups_; }
    std::uint64_t type_dep_graph_hits() const { return type_dep_graph_hits_; }
};

// Issue #147: post-mutation invariant check. Walks the dirty subtree
// implied by a single MutationRecord (descendants of target_node plus
// the dirty ancestors via mark_dirty_upward), re-validates linear
// ownership on dirty bindings, and emits a note for each occurrence
// narrowing live in the dirty scope (so the caller can warn or block
// under Strict mode).
//
// Issue #1538 (combined pipeline with #1478): this is the TYPE-CHECKER
// half of post-mutation linear validation (OwnershipEnv::validate_ownership
// on dirty Linear bindings). The RUNTIME half is
// Evaluator::linear_post_mutate_enforce / linear_post_mutate_enforce_all.
// Callers (CompilerService::typed_mutate) should run BOTH:
//   1. post_mutation_invariant_check (or PostMutationInvariantVisitor)
//   2. linear_post_mutate_enforce_all
// See docs/design/linear-validation.md.
//
// `reg` is the persistent TypeRegistry from CompilerService; the
// analyze_predicate_flat call inside needs it to look up refinement
// types. notes_out is appended to (not cleared) so callers can chain
// multiple checks. Returns:
//   - NotChecked if MutationRecord is malformed (NULL_NODE etc.) and
//     no useful work could be done.
//   - Ok if the check ran and produced zero notes.
//   - Warnings if the check produced any notes. The mode-based
//     decision (warn vs block) is the caller's responsibility — this
//     function does not see InvariantCheckMode by design (kept pure).
export aura::ast::InvariantStatus
post_mutation_invariant_check(aura::ast::FlatAST& flat, const aura::ast::StringPool& pool,
                              aura::core::TypeRegistry& reg, const aura::ast::MutationRecord& rec,
                              std::vector<OwnershipNote>& notes_out, void* metrics = nullptr,
                              std::uint64_t cache_epoch = 0);

// Issue #610: bump linear ownership post-mutate observability
// counters (revalidation, violations, leaks) into CompilerMetrics.
export void record_linear_ownership_mutation_metrics(
    void* metrics, bool revalidated, const std::vector<OwnershipNote>& ownership_notes, bool pass);

// Issue #1615: post-coercion linear ownership revalidation.
// Walks CoercionMap entries (and already-applied Coercion nodes) that
// touch Linear-typed bindings; re-runs OwnershipEnv::validate_ownership
// on the affected dirty set; stamps metrics for linear_coercion_reval
// and narrow_evidence propagation. Call after apply_coercion_map.
// Returns notes generated (0 = clean).
export std::size_t revalidate_linear_after_coercion(aura::ast::FlatAST& flat,
                                                    const aura::ast::StringPool& pool,
                                                    aura::core::TypeRegistry& reg,
                                                    const CoercionMap& map,
                                                    std::vector<OwnershipNote>* notes_out = nullptr,
                                                    void* metrics = nullptr);

// Issue #612: re-sync TypeRegistry ADT constructor lists from
// DefineType nodes in the dirty scope and invalidate cached
// match exhaustiveness for affected ADT subject types.
export void refresh_adt_constructors_for_dirty_define_types(
    aura::ast::FlatAST& flat, const aura::ast::StringPool& pool, aura::core::TypeRegistry& reg,
    const std::vector<aura::ast::NodeId>& dirty_nodes, void* metrics = nullptr);

// Issue #3045 / #3083: walk ancestors of dirty constructor / match-arm
// nodes, refresh DefineType ctor lists, complete-seed every match of
// the mutated ADT types, and mark sites via dirty cone-force.
// Empty dirty / no ADT ancestor → 0 (Quiet).
export std::size_t
force_adt_exhaust_undermark_into_cone(aura::ast::FlatAST& flat, const aura::ast::StringPool& pool,
                                      aura::core::TypeRegistry& reg,
                                      const std::vector<aura::ast::NodeId>& dirty_nodes,
                                      ConstraintSystem* cs = nullptr, void* metrics = nullptr);

// Issue #3358: cone expansion of 1. If `node` is a Match / Variant
// (DefineType) or its constructor, force the enclosing parent into the
// dirty cone so ReplaceType cannot skip exhaustiveness. Quiet: not
// ADT-related or node==0 → 0 extra.
export std::size_t force_enclosing_match_parent_into_cone(aura::ast::FlatAST& flat,
                                                          aura::ast::NodeId node);

// Issue #3317: complete recheck of every live match whose subject ADT
// appears in the mutated type set, after drain + residual face clear
// on outermost success. Reuses force_adt_exhaust_* + #3005 reject /
// Soft observe counters. Production/Full: false → caller rejects
// TypeLinearCommitProof (no green stamp / no grant). Soft: true
// (observe only). Quiet empty mutated-ADT set: true, zero extra.
export [[nodiscard]] bool
recheck_all_live_adt_exhaust_before_proof(aura::ast::FlatAST* flat,
                                          const aura::ast::StringPool* pool, void* type_registry,
                                          ConstraintSystem* cs = nullptr, void* metrics = nullptr);

// Issue #692: incremental ADT exhaustiveness + pattern provenance refresh
// for infer_flat_partial structural typed mutation.
export void revalidate_adt_typed_mutation_scope(aura::ast::FlatAST& flat,
                                                const aura::ast::StringPool& pool,
                                                aura::core::TypeRegistry& reg,
                                                const std::vector<aura::ast::NodeId>& subtree_roots,
                                                const aura::ast::MutationRecord& rec,
                                                std::uint64_t cache_epoch, void* metrics = nullptr);

// Issue #260: ADT match exhaustiveness for a single __match_tmp let node.
// Returns missing constructor names (empty if complete, wildcard, or N/A).
export std::vector<std::string> analyze_match_exhaustiveness(const aura::ast::FlatAST& flat,
                                                             const aura::ast::StringPool& pool,
                                                             aura::core::TypeRegistry& reg,
                                                             aura::ast::NodeId let_node);

// Issue #1532: structured exhaustiveness result for AI-readable diag
// + typed_mutate re-check dashboards.
export struct MatchExhaustivenessResult {
    bool checked = false;          // true if a real ADT subject + match site
    bool exhaustive = true;        // false if missing ctors or via_dynamic (#4010)
    bool via_dynamic = false;      // Issue #3005: subject slid to Dynamic
    std::string subject_type_name; // ADT type name when known
    std::vector<std::string> missing_constructors;
    std::vector<std::string> all_constructors; // full ctor set from registry
    aura::ast::NodeId match_let_node = aura::ast::NULL_NODE;
};

// Issue #1532: first-class check API. Wraps analyze_match_exhaustiveness
// and fills the full ctor set for diagnostics. Does not emit diag —
// callers decide Warning vs TypeError based on strict mode.
export MatchExhaustivenessResult check_match_exhaustiveness(const aura::ast::FlatAST& flat,
                                                            const aura::ast::StringPool& pool,
                                                            aura::core::TypeRegistry& reg,
                                                            aura::ast::NodeId let_node);

// Format missing constructors for human/AI diagnostics.
export std::string format_match_exhaustiveness_message(const MatchExhaustivenessResult& r);

// Issue #148 Phase 3: identify the affected node set for a mutation.
// Returns NodeIds in the dirty subtree (descendants of the mutated
// target) + the dirty-upward chain (ancestors marked by
// mark_dirty_upward). Used by InferenceEngine::infer_flat in Phase 4
// to scope partial re-inference to just the affected nodes — skipping
// untouched subtrees that would re-infer the same types.
//
// Walk strategy (matches post_mutation_invariant_check):
//   1. Pick walk_root = parent_id (subtree-level mutation) or
//      target_node (typed mutation on existing node).
//   2. collect_descendants(walk_root) — the entire dirty subtree.
//   3. Climb from rec.target_node via FlatAST::parent_of (public
//      accessor) to add the dirty-upward ancestor chain.
//   4. Safety-bounded ancestor walk to defend against parent_
//      cycles in malformed FlatASTs.
//
// Returns an empty vector if walk_root is NULL or out-of-range
// (the caller can then fall back to a full infer_flat).
//
// Issue #1456: prefers target_node over parent_id and stops
// dirty-upward at Define/Let/Module boundaries so multi-form
// workspaces do not re-infer sibling bindings.
// Issue #1528: infer_flat_partial further refines the set via
// type_dep_graph_ (TypeVar use-sites only) + solve_delta local
// worklist prune (touched / occurrence roots).
export std::vector<aura::ast::NodeId>
affected_subtree_from_mutation(const aura::ast::FlatAST& flat,
                               const aura::ast::MutationRecord& rec);

// Issue #410: per-symbol affected subtree. The companion to
// affected_subtree_from_mutation above. Instead of walking
// the target_node's parent chain (ancestor-only), this walks
// every node in the flat looking for Variable nodes whose
// sym_id matches the input — that's the true "set of nodes
// affected by a change to symbol sym_id".
//
// Why this matters: today TypeChecker::affected_subtree_from_mutation
// returns descendants + dirty-upward ancestors. For a single
// `mutate:rebind` on `(define x 1)` inside a 50-binding body,
// the ancestor chain marks the whole body dirty (and infers
// every binding's type from scratch). With per-symbol
// granularity, only the ~3-5 nodes that USE `x` are in the
// affected set — the other 45 bindings keep their cached
// types.
//
// The set returned is exactly the nodes that re-infer_flat_partial
// would visit if #410 Phase 2/2 wires this into
// infer_flat_partial. The Phase 1/2 close ships this as a
// standalone helper so the observability primitive can
// measure the savings.
//
// Returns empty vector if sym_id is INVALID_SYM or the flat
// has no Variable nodes referencing it. O(n) walk — the
// production path (when DefUseIndex is built) can use
// DefUseIndex::query_def_use(sym).uses instead, which is O(uses).
export std::vector<aura::ast::NodeId> affected_subtree_for_symbol(const aura::ast::FlatAST& flat,
                                                                  aura::ast::SymId sym_id);

// Issue #274: post-mutation invariant visitor for run_mutation_pipeline.
// Skips records already checked; accumulates notes and worst status.
// apply_status_updates() writes invariant_status back to the log
// (visit_mutation takes const MutationRecord& per the concept).
export class PostMutationInvariantVisitor {
public:
    PostMutationInvariantVisitor(const aura::ast::StringPool& pool, aura::core::TypeRegistry& reg,
                                 void* metrics = nullptr, std::uint64_t cache_epoch = 0)
        : pool_(pool)
        , reg_(reg)
        , metrics_(metrics)
        , cache_epoch_(cache_epoch) {}

    void visit_mutation(aura::ast::FlatAST& flat, const aura::ast::MutationRecord& rec) {
        if (rec.invariant_status != aura::ast::InvariantStatus::NotChecked) {
            // Issue #4539: a stamped Warnings is the first audit's verdict —
            // the Full partial recovery re-runs the audit on the same log,
            // and the second pass must not LOSE the stamped deny (the old
            // bare skip flipped type_ok green on the re-run).
            if (rec.invariant_status == aura::ast::InvariantStatus::Warnings)
                worst_ = aura::ast::InvariantStatus::Warnings;
            return;
        }
        std::vector<OwnershipNote> notes;
        auto st =
            post_mutation_invariant_check(flat, pool_, reg_, rec, notes, metrics_, cache_epoch_);
        if (st != rec.invariant_status)
            status_updates_[rec.mutation_id] = st;
        if (st == aura::ast::InvariantStatus::Warnings) {
            worst_ = aura::ast::InvariantStatus::Warnings;
            for (auto& n : notes)
                notes_out_.push_back(std::move(n));
        }
    }

    bool has_error() const { return false; }

    aura::ast::InvariantStatus worst_status() const { return worst_; }
    const std::vector<OwnershipNote>& notes() const { return notes_out_; }

    void apply_status_updates(aura::ast::FlatAST& flat) const {
        if (status_updates_.empty())
            return;
        auto& log = flat.all_mutations();
        std::size_t remaining = status_updates_.size();
        for (std::size_t i = log.size(); i > 0 && remaining > 0; --i) {
            const std::size_t idx = i - 1;
            const auto it = status_updates_.find(log[idx].mutation_id);
            if (it == status_updates_.end())
                continue;
            --remaining;
            if (log[idx].invariant_status == it->second)
                continue;
            log[idx].invariant_status = it->second;
            // Issue #5312: a frozen snapshot chunk must see this stamp.
            // Tail records (the usual post-rebind case) are not published
            // yet, so this is a no-op there.
            flat.note_mutation_record_written(idx);
        }
    }

private:
    const aura::ast::StringPool& pool_;
    aura::core::TypeRegistry& reg_;
    void* metrics_ = nullptr;
    // Issue #2286: cache_epoch_ passed through to post_mutation_invariant_check
    // so the OwnershipEscapeSummary publish key matches what the CompilerService
    // thread-local lookup uses (scoped gate per (eval, cow_gen)).
    std::uint64_t cache_epoch_ = 0;
    aura::ast::InvariantStatus worst_ = aura::ast::InvariantStatus::Ok;
    std::vector<OwnershipNote> notes_out_;
    std::unordered_map<std::uint64_t, aura::ast::InvariantStatus> status_updates_;
};

static_assert(aura::ast::MutationVisitor<PostMutationInvariantVisitor>);

// ── Issue #2028: stable constraint solver surface ─────────────────────────
// Delta-oriented solve + provenance-tracked Let-Poly instantiate + selective
// ADT/GuardShape re-narrow under dirty roots. Used by AI self-evo hot paths
// (typed mutate / dirty cascade) without re-deriving internal solve_delta
// priority policy.

// Result of solve_delta_occurrence (cross-delta stability snapshot).
// Issue #2107: structured TIMEOUT / partial unresolved export so Agents
// can self-repair without parsing free-form diagnostics.
export struct SolveDeltaOccurrenceResult {
    SolveResult status = SolveResult::SOLVED;
    std::size_t occurrence_priority_roots = 0;
    std::size_t let_poly_roots = 0;
    std::size_t touched_roots = 0;
    // True when blame chain is complete or retained mutation/predicate
    // anchors preserve continuity across clear_blame_context.
    bool provenance_continuity = false;
    // Issue #2107: constraints still on the worklist (TIMEOUT) or the
    // failing constraint (CONFLICT, when available). Empty on SOLVED.
    // Callers may also receive the same list via unresolved_out.
    std::vector<Constraint> unresolved;
    // From reverify scan cap / last_blame_chain (what to expand next).
    std::size_t unscanned_constraint_count = 0;
    bool truncated_reverify = false;
    // Unique affected_node ids from unresolved + blame frames (Agent
    // repair set — no free-form diagnostic parsing required).
    std::vector<std::uint32_t> unresolved_affected_nodes;
    // Issue #2343: bounded var↔constraint dependency subgraph on
    // TIMEOUT / CONFLICT (empty on SOLVED — zero-cost happy path).
    // Edges: {var_rep, constraint_index, kind, lhs, rhs}, cap 64.
    // suggested_roots: top-k TypeId reps by degree in the subgraph (k≤8).
    std::vector<UnresolvedGraphEdge> unresolved_graph_edges;
    std::vector<std::uint32_t> suggested_roots;
    // Issue #2548: parallel structured reason + degree per suggested root
    // (same length as suggested_roots; empty on SOLVED).
    std::vector<std::uint8_t> suggested_root_reasons;
    std::vector<std::uint32_t> suggested_root_degrees;
    // Issue #2548: count of occurrence goals whose refined failed
    // consistent_unify vs live UF (replay miss) during this export.
    std::size_t occurrence_replay_miss_count = 0;
    // How many suggested roots carry LetPoly / Occurrence* reasons.
    std::size_t let_poly_suggested_count = 0;
    std::size_t occurrence_suggested_count = 0;
    // Issue #2643: bounded sample of INSTANCE depth-cap hints for
    // Agent self-repair (re-instantiate polymorphic call sites before
    // full solve). Populated on TIMEOUT path only — empty on SOLVED
    // (zero-cost happy path). Cap matches kInstanceRepairHintCap = 8.
    std::vector<InstanceRepairHint> instance_repair_hints;
};

// Issue #2028: mark occurrence vars, restore retained blame anchors if
// needed, then solve_delta. Only touched / occurrence / let-poly roots
// participate in the incremental worklist (existing solve_delta policy).
// metrics: optional CompilerMetrics* for agent-visible counters.
// Issue #2107: always fills result.unresolved on TIMEOUT (and optionally
// CONFLICT); mirrors into unresolved_out when non-null. Strict vs
// permissive TypeError/Warning policy is unchanged at InferenceEngine.
// Issue #2308: Agent-stable SolverSnapshot — unified post-solve surface
// that always answers "what failed, which nodes to touch next, is blame
// complete?". Pure read (no solve side effects); safe to call from
// composite_txn_commit / boundary type-proof reject / audit without
// re-parsing free-form diagnostics. When `last` is non-null the
// status / unresolved / repair_nodes fields reflect that result;
// otherwise the snapshot is built purely from cs.last_blame_chain()
// and the underlying flags (status defaults to SOLVED, unresolved +
// repair_nodes empty).
export struct SolverSnapshot {
    SolveResult status = SolveResult::SOLVED;
    std::vector<Constraint> unresolved;
    DeltaBlameChain blame;
    // Unique affected / predicate node ids Agents should touch next.
    // Cap matches SolveDeltaOccurrenceResult::unresolved_affected_nodes
    // (kAffectedSampleCap = 16) so the query ring stays small.
    std::vector<std::uint32_t> repair_nodes;
    bool truncated_reverify = false;
    std::size_t unscanned_constraint_count = 0;
    bool provenance_continuity = false;
    // Issue #2277 / #2308: true if escalate_if_production took the
    // full-solve path on the most recent TIMEOUT — Agent-visible signal
    // that production reject policy engaged.
    bool production_escalated = false;
    // Issue #2643: bounded sample of INSTANCE depth-cap hints mirrored
    // from SolveDeltaOccurrenceResult::instance_repair_hints (TIMEOUT
    // path only; empty on SOLVED — zero-cost happy path).
    std::vector<InstanceRepairHint> instance_repair_hints;
};

export SolverSnapshot snapshot_constraint_system(ConstraintSystem& cs,
                                                 const SolveDeltaOccurrenceResult* last = nullptr);

// Issue #2458: outermost commit gate after a delta snapshot.
// Soft: truncated / incomplete blame → observe only, allow commit.
// Hard (production_defaults / Full / AURA_TRUNCATE_COMMIT_HARD): one full
// solve; still truncated / !SOLVED / incomplete non-vacuous blame → reject;
// recovered → allow. Happy path (clean snap): no extra full solve.
export struct TruncateCommitGateResult {
    bool allow = true;
    bool observed = false;
    bool rejected = false;
    bool recovered = false;
    bool attempted_full_solve = false;
    SolverSnapshot snap{};
};

export TruncateCommitGateResult
commit_ok_after_delta_snapshot(ConstraintSystem& cs,
                               const SolveDeltaOccurrenceResult* last = nullptr,
                               std::vector<Constraint>* unresolved_out = nullptr);

export SolveDeltaOccurrenceResult
solve_delta_occurrence(ConstraintSystem& cs,
                       std::span<const aura::core::TypeId> occurrence_vars = {},
                       std::vector<Constraint>* unresolved_out = nullptr, void* metrics = nullptr);

// Issue #2028: instantiate ∀ with fresh CS vars, stamp mark_let_poly_dirty
// + mutation/blame provenance for each fresh binder. Returns body type
// (or invalid when forall_id is not FORALL).
export aura::core::TypeId
let_poly_instantiate_with_provenance(ConstraintSystem& cs, aura::core::TypeRegistry& reg,
                                     aura::core::TypeId forall_id, std::uint64_t mutation_id = 0,
                                     std::uint32_t provenance_node = 0, void* metrics = nullptr);

// Issue #2028: selective ADT match exhaustiveness + IfExpr occurrence
// sites under dirty roots (no full-workspace re-infer). Returns count of
// sites re-checked. Integrates refresh_adt_constructors_for_dirty_define_types.
export std::size_t selective_adt_guardshape_renarrow(
    aura::ast::FlatAST& flat, const aura::ast::StringPool& pool, aura::core::TypeRegistry& reg,
    const std::vector<aura::ast::NodeId>& dirty_roots, void* metrics = nullptr);

} // namespace aura::compiler
