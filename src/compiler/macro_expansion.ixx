// Issue #265: hygienic macro cloning + inner expansion helpers.
// Extracted from evaluator_eval_flat.cpp for isolated testing.
// No Evaluator state — operates only on FlatAST + StringPool.

module;
#include "core/scale_constants.hh"

#include <atomic>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>
#include "core/transparent_string_hash.hh" // C++20 heterogeneous-lookup hash for std::unordered_map<std::string, V>

export module aura.compiler.macro_expansion;

import std;
import aura.core.ast;

namespace aura::compiler::macro_exp {

// Issue #365: MAX_HYGIENE_DEPTH — hard safety ceiling on recursive
// clone_macro_body nesting. Exported so tests + other modules
// can read it (and so operators can detect when their macros
// are close to the limit via compile-time diagnostic).
//
// Issue #1392: raised from 256 → 1024. Modern Linux default
// thread stack is 8MB; 256 was conservative (only pathological
// inputs triggered the silent NULL_NODE fallback). When the
// limit IS exceeded the fallback is still observable via
// `g_macro_origin_provenance_errors` atomic counter (read
// through `(compile:macro-origin-provenance-errors)` primitive).
// Returning a NodeId-typed merr would require changing the
// function signature (invasive); observability path is the
// scope-limited fix.
//
// Issue #2101: MAX_HYGIENE_DEPTH remains the immutable hard
// ceiling. Runtime / capability / MacroSelfEvo policy may only
// *tighten* the effective limit (never raise past this).
export constexpr int MAX_HYGIENE_DEPTH = 1024;

// Issue #2101: process-wide runtime hygiene depth/pass caps.
// Scope: process-wide atomics (not per-tenant / per-fiber) — a
// concurrent set on one fiber is immediately visible to expand
// on another. Capability (MacroSelfEvo) can only tighten further.
//
// set_hygiene_depth_cap(n): n must be in [1, MAX_HYGIENE_DEPTH];
// returns false if rejected (above hard ceiling or n < 1).
// set_hygiene_pass_cap(n): n==0 clears (no runtime pass clamp);
// n>0 clamps max_passes; returns false if n < 0.
// Defaults: depth=MAX, pass=0 (no runtime pass clamp).
export int hard_hygiene_depth_limit() noexcept;    // == MAX_HYGIENE_DEPTH
export int runtime_hygiene_depth_cap() noexcept;   // process-wide setter value
export int runtime_hygiene_pass_cap() noexcept;    // 0 = no runtime pass clamp
export bool set_hygiene_depth_cap(int n) noexcept; // reject if n∉[1,MAX]
// Issue #3684: production face — true when the last hygiene stamp is an
// inner-expand deny code (depth/pass/steal/cap/gensym + same-flat/
// name-map-shared/concurrent-top-level). eval_flat consults after
// expand_inner_macros so a half-expanded body is never evaluated.
// Issue #3888: sticky global 4/5 still consults this fiber's ceiling stamp.
export bool inner_expand_production_limit_deny() noexcept;
// Issue #3685: pass-loop variant — the base five codes plus the
// ConcurrentCloneGuard refuse codes (8/9/10) for macro_expand_all's
// single-thread pass loop.
export bool inner_expand_production_limit_deny_all() noexcept;
export bool set_hygiene_pass_cap(int n) noexcept; // reject if n<0; 0 clears
export void reset_hygiene_runtime_caps_for_test() noexcept;
// Live effective limit that the next expand / clone will enforce:
// min(hard, runtime depth cap, capability max_depth when tightening).
export int effective_hygiene_depth_limit() noexcept;
// Live effective pass cap: min of runtime pass cap (if >0) and
// capability max_expansion_passes (if >0); 0 means "no extra clamp".
export int effective_hygiene_pass_cap() noexcept;

// Issue #1245 Phase 1: concurrent macro-clone hygiene counters (defined in .cpp).
export extern std::atomic<std::uint64_t> g_macro_clone_concurrent_fiber_total;
export extern std::atomic<std::uint64_t> g_macro_clone_hygiene_dirty_total;
// Issue #2021: live occupancy + peak concurrent top-level clone_macro_body.
export extern std::atomic<std::uint64_t> g_macro_clone_in_flight;
export extern std::atomic<std::uint64_t> g_macro_clone_concurrent_peak;

// Issue #1247–#1248 Phase 1: macro-origin provenance + hygiene tracer.
export extern std::atomic<std::uint64_t> g_macro_origin_provenance_errors;
export extern std::atomic<std::uint64_t> g_hygiene_tracer_expansions;
export extern std::atomic<std::uint64_t> g_hygiene_tracer_depth_max;

// Issue #1652 / #2020: expand success + hygiene-violation totals (Agent diagnostics).
export extern std::atomic<std::uint64_t> g_macro_expansion_total;
export extern std::atomic<std::uint64_t> g_macro_introduced_nodes_created_total;
export extern std::atomic<std::uint64_t> g_hygiene_violation_in_macro_expand_total;
// Issue #2242 build cascade: pre-existing latent — these atomics were defined
// inline in macro_expansion.cpp but not exported via the module interface, so
// other TUs (e.g. evaluator_primitives_obs_eval.cpp) hit 'not declared' errors
// after module BMI regeneration. Forward-declared here to fix the visibility.
export extern std::atomic<std::uint64_t> g_macro_self_evo_fiber_violation_budget;
export extern std::atomic<std::uint64_t> g_macro_self_evo_fiber_violation_deny_total;

// Issue #2018 / #2169: rest-param gensyms (`__rest_<name>_<serial>`) applied
// in clone_macro_body pre-scan / rename path. Process-wide serial for fiber
// concurrent uniqueness (#2169).
export extern std::atomic<std::uint64_t> g_macro_rest_param_hygiene_total;
// Issue #2169: rest rename skipped while allow_rest_hygiene is on (incomplete
// path / depth fallback) — Agent-visible hard signal vs successful total.
export extern std::atomic<std::uint64_t> g_macro_rest_param_hygiene_incomplete_total;
// Process-wide gensym serial (never resets; concurrent expand unique).
export extern std::atomic<std::uint64_t> g_macro_rest_gensym_serial;

// Issue #2019: post-expand MacroIntroduced generation restamp calls.
export extern std::atomic<std::uint64_t> g_macro_restamp_after_flat_total;
// Issue #2096: per-cloned-subtree MacroIntroduced restamp counter
// (subtree-local coherence at expand exit + critical mutate entry).
export extern std::atomic<std::uint64_t> g_macro_expand_mutate_restamp_total;
// Issue #2098: per-cloned-subtree schema-cache + dirty/provenance
// stamp counter (clone_macro_body walk visibility for rest-param
// + nested qq + schema_cache copy paths).
export extern std::atomic<std::uint64_t> g_macro_schema_cache_dirty_stamped_total;
// Issue #2169 nested qq rest-param hits + schema_cache rest stamp totals
// (defs in macro_expansion.cpp; tests/query surfaces import these).
export extern std::atomic<std::uint64_t> g_macro_rest_param_nested_qq_hits_total;
export extern std::atomic<std::uint64_t> g_macro_schema_cache_rest_stamped_total;
// Issue #2097: per-fiber hygiene query counters (Agent-throttlable
// surface under concurrent self-evo / fiber-steal; #2021's depth /
// concurrent counters are process-wide; #2097 adds per-fiber-id keyed
// map + per-fiber query counters).
export extern std::atomic<std::uint64_t> g_fiber_hygiene_query_total;
export extern std::atomic<std::uint64_t> g_fiber_hygiene_violation_per_fiber_total;
// Issue #3575: per-fiber map cap + LRU eviction of idle slots (append END).
export inline constexpr std::size_t kFiberHygieneStatsMapCap = 4096;
export inline constexpr int kFiberHygieneStatsEvictIssue = 3575;
export extern std::atomic<std::uint64_t> g_fiber_hygiene_stats_evicted_total;

// Issue #2023: MacroSelfEvo capability gate observability.
export extern std::atomic<std::uint64_t> g_macro_self_evo_denied_total;
export extern std::atomic<std::uint64_t> g_macro_self_evo_allowed_total;
export extern std::atomic<std::uint64_t> g_macro_self_evo_pass_clamp_total;
export extern std::atomic<std::uint64_t> g_macro_self_evo_depth_clamp_total;
// Issue #2243: surfaces alongside the existing 4 macros.
export extern std::atomic<std::uint64_t> g_macro_self_evo_force_hygienic_denied_total;
export extern std::atomic<std::uint64_t> g_macro_self_evo_gensym_map_size_exceeded_total;
// Issue #2804: clone-walk rename_binding ceiling denials (vs pre-scan).
export extern std::atomic<std::uint64_t> g_clone_walk_gensym_ceiling_exceeded_total;
// Issue #2811: rename_binding_pre ceiling denials without hyg_ctr advance
// (prevented serial drift).
export extern std::atomic<std::uint64_t> g_gensym_serial_drift_total;
// Issue #2805: dotted-rest fallback refused to rename a hygiene_builtin.
export extern std::atomic<std::uint64_t> g_dotted_rest_builtin_rename_prevented_total;
// Issue #2806: concurrent top-level clone_macro_body entries (depth=0 while
// another top-level clone is already in-flight).
export extern std::atomic<std::uint64_t> g_clone_macro_body_concurrent_top_level_total;
// Issue #3028: same-FlatAST concurrent writer reject + steal abort.
export extern std::atomic<std::uint64_t> g_macro_clone_same_flat_reject_total;
export extern std::atomic<std::uint64_t> g_macro_clone_steal_abort_total;
// Issue #3303: nested-depth steal-check observation (metric only, no
// Soft/Off behavior change). Bumped on each nested clone walk (depth>0)
// that reaches the steal-check site at new_id != NULL_NODE, regardless
// of whether a steal was detected. Lets agents observe how often the
// nested check fires vs how often it actually aborts. Top-level depth
// does not bump this — g_macro_clone_steal_abort_total covers the
// top-level detection path.
export extern std::atomic<std::uint64_t> g_macro_clone_nested_steal_check_total;
export extern std::atomic<std::uint8_t> g_macro_clone_last_reject_reason;
// Issue #3029: last ceiling/depth/pass limit reason (Agent-stable).
// Issue #3215: codes 4/5 = hygiene-macro-introduced / hygiene-rest-unmarked.
export extern std::atomic<std::uint8_t> g_macro_hygiene_last_limit_reason;
export inline constexpr std::uint8_t kHygieneLimitReasonNone = 0;
export inline constexpr std::uint8_t kHygieneLimitReasonGensymCeiling = 1;
export inline constexpr std::uint8_t kHygieneLimitReasonDepthLimit = 2;
export inline constexpr std::uint8_t kHygieneLimitReasonPassLimit = 3;
export inline constexpr std::uint8_t kHygieneLimitReasonMacroIntroduced = 4;
export inline constexpr std::uint8_t kHygieneLimitReasonRestUnmarked = 5;
// Issue #3303: nested-steal-abort (mid-walk steal detected at any depth).
// Previously the steal-abort path stored kHygieneLimitReasonPassLimit (3),
// which was semantically wrong — pass-limit and steal-abort are distinct
// reasons. The new code 6 lets agent replay distinguish "hygiene ceiling
// failed" (3) from "fiber-steal during expand walk" (6).
export inline constexpr std::uint8_t kHygieneLimitReasonStealAbort = 6;
// Issue #3304: capability-deny sentinel. Capability denials (MacroSelfEvo
// not granted / provenance fence / policy missing / zero limits) are
// stamped via the parallel kCapabilityDenyReason* family in
// capability_model.hh. The last_limit_reason atomic family stores either
// a hygiene code (0..9) or the sentinel 7 to signal "see capability
// reason instead". Agent tooling keys on the 7 sentinel to switch into
// capability-replay mode (which uses capability_deny_last_reason_string()).
export inline constexpr std::uint8_t kHygieneLimitReasonCapabilityDeny = 7;
// Issue #3321: 16-slot ConcurrentCloneGuard reject reasons (append-only).
// Same-flat / shared-name_map collisions previously only bumped atomics
// + g_macro_clone_last_reject_reason (codes 2/4, overlapping depth-limit /
// macro-introduced). Agent hygiene_last_limit_reason_string() now has
// distinct stable strings. last_reject_reason 2/4 stay for #3028/#3094.
export inline constexpr std::uint8_t kHygieneLimitReasonSameFlatReject = 8;
export inline constexpr std::uint8_t kHygieneLimitReasonNameMapShared = 9;
// Issue #3544: production concurrent top-level clone refuse (try_lock).
export inline constexpr std::uint8_t kHygieneLimitReasonConcurrentTopLevel = 10;
export inline constexpr int kConcurrentCloneProdZeroHalfTreeIssue = 3321;
export inline constexpr int kConcurrentTopLevelCloneIssue = 3544;
export void note_hygiene_last_limit_reason(std::uint8_t code) noexcept;
// Issue #3609: the reexpand choke (Evaluator::post_mutation_macro_reexpand)
// consumes the same live-Evaluator principal as clone / expand-all (#3378
// parity) — resolves aura_evaluator_resolve_current_for_macro +
// capability_tenant_id, default_tenant only when no Evaluator is wired.
export std::uint16_t tenant_for_macro_self_evo_check() noexcept;
// Issue #3341: stamp the process-global last_limit_reason AND a specific
// fiber's FiberHygieneStats.last_limit_reason. Concurrent fibers no longer
// last-writer-wins on the only Agent-visible reason. Tests use this to
// simulate two fibers without a live Fiber TLS. Production
// note_hygiene_last_limit_reason(code) routes through current fiber id.
export void note_hygiene_last_limit_reason_for_fiber(std::uint32_t fiber_id,
                                                     std::uint8_t code) noexcept;
export [[nodiscard]] const char* hygiene_last_limit_reason_string() noexcept;
// Issue #2807: pre_scan stopped at unquote-splicing (caller-scope boundary).
export extern std::atomic<std::uint64_t> g_unquote_splicing_hygiene_mismatch_total;
// Issue #2808: stamp_rest_param_hygiene MacroIntroduced marker set / skipped.
export extern std::atomic<std::uint64_t> g_stamp_rest_param_marker_set_total;
export extern std::atomic<std::uint64_t> g_stamp_rest_param_marker_skipped_total;
// Issue #2809: expand_inner_macros qq-unwrap targeted vs full restamp.
export extern std::atomic<std::uint64_t> g_macro_expand_targeted_restamp_total;
export extern std::atomic<std::uint64_t> g_macro_expand_full_restamp_total;
// Issue #2810: clone_macro_body MacroIntroduced repin dual-wrote per-Evaluator.
export extern std::atomic<std::uint64_t> g_clone_macro_provenance_per_evaluator_total;
// Issue #3543: typed MacroHygiene SE emits from note_hygiene_last_limit_reason.
// Append END per #2906.
export inline constexpr int kHygieneViolationSeIssue = 3543;
export extern std::atomic<std::uint64_t> g_hygiene_violation_se_emit_total;
// Issue #3544: production concurrent top-level clone refuse (try_lock miss).
// Append END per #2906. Observation-only g_clone_macro_body_concurrent_top_level_total
// stays (#2806 Soft overlap).
export extern std::atomic<std::uint64_t> g_clone_macro_body_concurrent_refused_total;

export struct MacroExpansionDef {
    std::vector<std::string> params;
    bool dotted = false;
    aura::ast::FlatAST* flat = nullptr;
    aura::ast::StringPool* pool = nullptr;
    aura::ast::NodeId body_id = aura::ast::NULL_NODE;
    bool stdlib_module = false;
};

// Issue #2097: per-fiber hygiene metrics for Agent query under concurrent
// self-evo / fiber-steal. Each fiber's expansion state (depth snapshot,
// hygiene violations observed on that fiber, gensym map occupancy) is
// kept per-fiber-id so Agents can throttle / diagnose without log scraping.
// Zero-cost when fiber_id not requested — the per-fiber map is only
// populated on expand entry/exit events (same hot path that already bumps
// the global atomics); the hash lookup is amortized.
// Issue #3575: the map is bounded (kFiberHygieneStatsMapCap). Insert of a
// new fiber_id at cap LRU-evicts an idle slot (clone_in_flight==0;
// all-in-flight falls back to global LRU) and bumps
// g_fiber_hygiene_stats_evicted_total. Soft/Off still only fill on expand
// events — the cap is the observation map, not clone behavior.
export struct FiberHygieneStats {
    int depth = 0;
    std::uint64_t violations = 0;
    std::size_t gensym_map_size = 0;
    // Issue #3341: same codes as g_macro_hygiene_last_limit_reason (0–10).
    // Process-global atomic is last-writer-wins under concurrent fibers;
    // this field is the per-fiber Agent-replay surface.
    std::uint8_t last_limit_reason = 0;
    // Issue #3544: steal mid-clone unwind slot. 1 while this fiber holds a
    // top-level ConcurrentCloneGuard claim. Cleared on guard dtor and on
    // steal abort / provenance-repin unwind. Append END.
    std::uint8_t clone_in_flight = 0;
    // Issue #3575: LRU bookkeeping for map eviction. Not an Agent query
    // field — get_fiber_hygiene_metrics still returns zeros for unknown
    // or evicted ids. Append END.
    std::uint64_t last_touch_seq = 0;
};

// Snapshot a fiber's accumulated hygiene state. Returns a default-constructed
// FiberHygieneStats (all zeros) if the fiber_id has no recorded expand events
// or the slot was LRU-evicted (#3575).
export [[nodiscard]] FiberHygieneStats get_fiber_hygiene_metrics(std::uint32_t fiber_id) noexcept;
// Issue #3575: live occupancy of the bounded per-fiber map (≤ cap).
export [[nodiscard]] std::size_t fiber_hygiene_stats_map_size() noexcept;

// Clone a FlatAST subtree with optional param substitution and
// hygienic renaming (name_map). hyg_ctr is per-call (instance-local).
//
// Issue #3574 depth-limit contract (Soft/Off unique exceed form):
// when hygiene_depth >= effective limit (min of hard MAX_HYGIENE_DEPTH,
// runtime cap, capability — #2101), the recursive frame returns
// NULL_NODE and stamps kHygieneLimitReasonDepthLimit +
// g_macro_origin_provenance_errors. The parent keeps the cloned node
// and stores NULL_NODE as that child (a hole at the limit-depth path).
// Callers MUST handle NULL_NODE children; this is the only depth-exceed
// shape on the no-boundary path. Production may fail-closed restore the
// whole clone (ExpandCheckpointGuard). Boundary rollback is
// test_hygiene_checkpoint — not reimplemented here.
export aura::ast::NodeId clone_macro_body(
    aura::ast::FlatAST& target, aura::ast::StringPool& target_pool, aura::ast::FlatAST& source,
    aura::ast::StringPool& source_pool, aura::ast::NodeId body_id,
    const std::unordered_map<std::string, aura::ast::NodeId, aura::core::TransparentStringHash,
                             std::equal_to<>>* subst = nullptr,
    std::unordered_map<std::string, std::string, aura::core::TransparentStringHash,
                       std::equal_to<>>* name_map = nullptr,
    aura::ast::SyntaxMarker cloned_marker = aura::ast::SyntaxMarker::User,
    // Issue #4309: size recorded before this frame's add_* calls.
    // static_cast<std::size_t>(-1) captures target.size() at entry.
    // A node is owned iff id >= owned_floor && id < target.size().
    std::size_t owned_floor = static_cast<std::size_t>(-1),
    // Issue #6258 / #5195: true for runtime-shipped lib/std hygienic macros.
    bool stdlib_macro = false);

export aura::ast::NodeId expand_inner_macros(
    aura::ast::FlatAST* flat, aura::ast::StringPool* pool, aura::ast::NodeId root, int depth,
    int max_depth,
    const std::unordered_map<std::string, MacroExpansionDef, aura::core::TransparentStringHash,
                             std::equal_to<>>& macros);

export aura::ast::NodeId macro_expand_all(aura::ast::FlatAST& flat, aura::ast::StringPool& pool,
                                          aura::ast::NodeId root,
                                          int max_passes = ::aura::scale::kBits32,
                                          bool stdlib_module = false);

// Issue #4687: install a successfully expanded non-root macro Call into
// the LIVE tree slot that actually lists it. `live_root` is the root of
// the tree being expanded. parent_of(old_child) is only the CALLER edge
// (#4309/#4649 keeps a live caller's reverse link on a shared subst
// argument); the slot itself comes from a forward walk of the live tree
// rooted at `live_root` (a per-pass child -> live-parent map), so a
// dead caller's stale reverse chain is never trusted. Returns true when
// a slot was rewritten. The caller edge is preserved by the existing
// splice_child_keep_caller_edge, so the caller's syntax does not move.
// `live_slots` is an optional per-pass child -> live-parent map
// (macro_expand_all rebuilds it at most once per pass and updates it on
// every splice); nullptr falls back to a one-shot live-tree walk.
export bool splice_expansion_into_live_slot(
    aura::ast::FlatAST& flat, aura::ast::NodeId live_root, aura::ast::NodeId old_child,
    aura::ast::NodeId new_child,
    std::unordered_map<aura::ast::NodeId, aura::ast::NodeId>* live_slots = nullptr);

// Issue #3153: stamp_rest_param_hygiene was static inline in
// macro_expansion.cpp — only the macro_expand_all / expand_inner_macros
// paths inside that TU could call it. eval_flat dotted-rest + reexpand_call
// call sites need the same helper (without stamp, rest-list spine nodes
// are missing kMacroExpansion + MacroIntroduced marker, so mutate:replace-
// subtree / rebind gates don't see them and self-evo can rewrite rest
// structure without :allow-macro?). Re-exposed here as export; definition
// stays in macro_expansion.cpp as inline (ODR-safe across TUs).
export void stamp_rest_param_hygiene(aura::ast::FlatAST& target, const aura::ast::FlatAST& source,
                                     aura::ast::NodeId src_body_id, aura::ast::NodeId list_root);

} // namespace aura::compiler::macro_exp
