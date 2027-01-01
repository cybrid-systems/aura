#include "core/scale_constants.hh"
// Issue #5735: Compile-Time 3-Tier Escape Analysis & Runtime Allocation-Site Feedback.
//
// Unified escape lattice shared across IR passes, IR interpreter, JIT, AOT-C,
// and #5577 region escape checking (header-only, zero third-party deps).
//
// Encoding (preserves backward compatibility with legacy binary escape_map
// consumers and test_ir.cpp where 0 = non-escaping, 1 = escaped):
//   0 = NoEscape   (strictly function-local -> stack / scalar replacement / C stack)
//   1 = Escape     (escapes to global, channel, fiber:spawn, mutate, eval, unknown, or return ->
//   shared heap) 2 = FiberLocal (leaves local op only within fiber/request lifetime ->
//   fiber-private arena)
#ifndef AURA_CORE_ESCAPE_ANALYSIS_HH
#define AURA_CORE_ESCAPE_ANALYSIS_HH
#include "core/runtime_config.hh"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>
extern "C" void* aura_escape_state_global_ptr() noexcept;
namespace aura::escape {
enum class EscapeTier : std::uint8_t {
    NoEscape = 0,
    Escape = 1,
    FiberLocal = 2,
};
[[nodiscard]] constexpr EscapeTier tier_from_byte(std::uint8_t raw) noexcept {
    if (raw == 0)
        return EscapeTier::NoEscape;
    if (raw == 2)
        return EscapeTier::FiberLocal;
    return EscapeTier::Escape;
}
[[nodiscard]] constexpr std::uint8_t tier_to_byte(EscapeTier tier) noexcept {
    return static_cast<std::uint8_t>(tier);
}
[[nodiscard]] constexpr const char* tier_name(EscapeTier tier) noexcept {
    switch (tier) {
        case EscapeTier::NoEscape:
            return "NoEscape";
        case EscapeTier::FiberLocal:
            return "FiberLocal";
        case EscapeTier::Escape:
        default:
            return "Escape";
    }
}
[[nodiscard]] constexpr const char* tier_name_byte(std::uint8_t raw) noexcept {
    return tier_name(tier_from_byte(raw));
}
// Lattice join: NoEscape (0) < FiberLocal (2) < Escape (1).
[[nodiscard]] constexpr EscapeTier join_tier(EscapeTier left, EscapeTier right) noexcept {
    if (left == EscapeTier::Escape || right == EscapeTier::Escape)
        return EscapeTier::Escape;
    if (left == EscapeTier::FiberLocal || right == EscapeTier::FiberLocal)
        return EscapeTier::FiberLocal;
    return EscapeTier::NoEscape;
}
[[nodiscard]] constexpr std::uint8_t join_tier_byte(std::uint8_t left,
                                                    std::uint8_t right) noexcept {
    return tier_to_byte(join_tier(tier_from_byte(left), tier_from_byte(right)));
}
[[nodiscard]] constexpr bool is_no_escape(std::uint8_t raw) noexcept {
    return raw == static_cast<std::uint8_t>(EscapeTier::NoEscape);
}
[[nodiscard]] constexpr bool is_fiber_local(std::uint8_t raw) noexcept {
    return raw == static_cast<std::uint8_t>(EscapeTier::FiberLocal);
}
[[nodiscard]] constexpr bool is_escaped(std::uint8_t raw) noexcept {
    return raw == static_cast<std::uint8_t>(EscapeTier::Escape);
}
// Shared core predicate bridging #5577 region escape rules (S010 return,
// S011 scope, S012 store) with #5735 3-tier escape classification.
[[nodiscard]] constexpr EscapeTier classify_region_escape(bool escapes_return,
                                                          bool escapes_scope_to_fiber,
                                                          bool escapes_external_store) noexcept {
    if (escapes_return || escapes_external_store)
        return EscapeTier::Escape;
    if (escapes_scope_to_fiber)
        return EscapeTier::FiberLocal;
    return EscapeTier::NoEscape;
}
// Runtime toggle: AURA_ESCAPE=0 / off / false disables compile-time escape
// optimization and falls back conservatively to Escape for all sites.
[[nodiscard]] inline bool escape_enabled() noexcept {
    static const bool enabled = []() -> bool {
        const char* env = std::getenv("AURA_ESCAPE");
        if (env == nullptr || *env == '\0')
            return true;
        const std::string_view setting(env);
        if (setting == "0" || setting == "off" || setting == "OFF" || setting == "false" ||
            setting == "FALSE")
            return false;
        return true;
    }();
    return enabled;
}
// Issue #6090 (G6): runtime toggle for sampled allocation-site lifetime
// profiling & arena/shared-heap routing. Default ON (#5965); AURA_ESCAPE_PROFILE=0
// falls back to static escape tiers for A/B comparison.
[[nodiscard]] inline bool escape_profile_enabled() noexcept {
    static const bool enabled = []() -> bool {
        if (!escape_enabled())
            return false;
        const char* env = ::aura::config::raw(::aura::config::Key::AURA_ESCAPE_PROFILE);
        if (env == nullptr || *env == '\0')
            return true;
        const std::string_view setting(env);
        return setting != "0" && setting != "off" && setting != "OFF" && setting != "false" &&
               setting != "FALSE";
    }();
    return enabled;
}
enum class SiteLifetimeClass : std::uint8_t {
    Unknown = 0,
    RequestShort = 1, // >= 80% reclaimed on arena exit, <= 15% promoted -> keep in arena
    Medium = 2,       // mixed lifetime -> follow static EscapeTier
    LongLived = 3,    // >= 50% promoted/escaped -> route directly to shared heap
};
enum class SiteRoute : std::uint8_t {
    Default = 0,
    Arena = 1,
    SharedHeap = 2,
};
// FNV-1a 64-bit hash for stable allocation-site keys.
[[nodiscard]] inline std::uint64_t hash_site_key(std::string_view func_name,
                                                 std::uint32_t site_index) noexcept {
    std::uint64_t hash = 14695981039346656037ull;
    for (const unsigned char byte : func_name) {
        hash ^= static_cast<std::uint64_t>(byte);
        hash *= 1099511628211ull;
    }
    hash ^= static_cast<std::uint64_t>(site_index) * 0x9e3779b97f4a7c15ull;
    hash ^= hash >> 30U;
    hash *= 0xbf58476d1ce4e5b9ull;
    hash ^= hash >> 27U;
    return hash == 0 ? 1ull : hash;
}
// Whitelist of primitives that never store arguments into globals, channels,
// spawned fibers, or reflection/mutation state. Everything NOT listed here is
// conservatively treated as escaping.
[[nodiscard]] inline bool is_fiber_local_safe_prim_name(std::string_view name) noexcept {
    // Reject obvious concurrency / mutation / eval / reflect / FFI prefixes fast.
    if (name.starts_with("channel:") || name.starts_with("fiber:") || name.starts_with("mutate:") ||
        name.starts_with("ast:") || name.starts_with("c-") || name.starts_with("ffi:") ||
        name.starts_with("tcp:") || name.starts_with("net:") || name == "eval" ||
        name == "eval-current" || name == "apply" || name == "import" || name == "require" ||
        name == "set-car!" || name == "set-cdr!") {
        return false;
    }
    static constexpr std::string_view kSafePrims[] = {
        "+",
        "-",
        "*",
        "/",
        "=",
        "<",
        ">",
        "<=",
        ">=",
        "not",
        "modulo",
        "quotient",
        "remainder",
        "min",
        "max",
        "abs",
        "cons",
        "car",
        "cdr",
        "cadr",
        "cddr",
        "caddr",
        "cadddr",
        "list",
        "length",
        "reverse",
        "append",
        "list-ref",
        "pair?",
        "null?",
        "number?",
        "integer?",
        "boolean?",
        "string?",
        "symbol?",
        "vector?",
        "hash?",
        "error?",
        "equal?",
        "eq?",
        "eqv?",
        "hash",
        "hash-ref",
        "hash-length",
        "hash-count",
        "hash-has-key?",
        "hash-keys",
        "hash-values",
        "string-append",
        "string-length",
        "string-ref",
        "substring",
        "string=?",
        "string<?",
        "string>?",
        "string<=?",
        "string>=?",
        "number->string",
        "string->number",
        "vector",
        "make-vector",
        "vector-ref",
        "vector-length",
        "char=?",
        "char<?",
        "char->integer",
        "integer->char",
        "json-parse",
        "json-stringify",
        "format",
        "display",
        "write",
        "newline",
    };
    for (const std::string_view entry : kSafePrims) {
        if (name == entry)
            return true;
    }
    return false;
}
// Per-function inter-procedural escape summary (epoch-invalidated on mutate/rebind/eval).
struct FuncEscapeSummary {
    std::uint32_t func_id = 0;
    std::uint64_t param_escape_mask = 0; // bit i == 1 => param i may escape globally
    std::uint64_t param_return_mask = 0; // bit i == 1 => param i may flow into return value
    bool return_alloc_escapes = false;   // true if return value may be a newly allocated heap ref
    bool has_global_or_io_effect = false;
    bool has_allocations = false;
    bool fiber_local_safe = false; // true => safe to scope fiber-local temps in request arena
    std::uint64_t epoch = 0;
};
// Runtime allocation-site feedback entry (tracks both escape rate and survival/lifetime).
struct AllocSiteFeedback {
    std::atomic<std::uint64_t> site_key{0};
    std::atomic<std::uint64_t> allocs{0};
    std::atomic<std::uint64_t> arena_reclaimed{0}; // died cleanly inside request arena (#6090)
    std::atomic<std::uint64_t> escapes{0};         // promotions out of request arena
    std::atomic<std::uint64_t> survivals{0};       // long-lived / promoted objects
    std::atomic<std::uint64_t> bypass_allocs{0};   // direct shared-heap routed allocs (#6090)
    std::atomic<std::uint64_t> sampled_allocs{0};  // hot-path sampled alloc events (#6090)
    std::atomic<std::uint64_t> bytes_total{0};
    std::atomic<std::uint8_t> static_tier{static_cast<std::uint8_t>(EscapeTier::Escape)};
    std::atomic<std::uint8_t> bypass_arena{
        0}; // 1 => always-escaping / long-lived -> direct shared heap
    std::atomic<std::uint8_t> lifetime_class{static_cast<std::uint8_t>(SiteLifetimeClass::Unknown)};
    std::atomic<std::uint8_t> route_decision{static_cast<std::uint8_t>(SiteRoute::Default)};
    char label[48]{};
};
struct EscapeMetricsSnapshot {
    bool escape_enabled = true;
    bool escape_profile_enabled = true;
    std::uint64_t summary_epoch = 1;
    std::uint64_t static_no_escape = 0;
    std::uint64_t static_fiber_local = 0;
    std::uint64_t static_escape = 0;
    std::uint64_t shared_heap_bytes = 0;
    std::uint64_t fiber_arena_bytes = 0;
    std::uint64_t stack_replaced_bytes = 0;
    std::uint64_t stack_replaced_objs = 0;
    std::uint64_t arena_allocs = 0;
    std::uint64_t arena_promotions = 0;
    std::uint64_t promotion_rate_pct = 0;
    std::uint64_t feedback_sites_tracked = 0;
    std::uint64_t feedback_sites_bypassed = 0;
    std::uint64_t feedback_bypass_allocs = 0;
    std::uint64_t auto_fiber_scopes = 0;
    // Issue #6090 (G6): allocation-site lifecycle profile & routing counters.
    std::uint64_t profile_aggregations = 0;
    std::uint64_t sites_short_lived = 0;
    std::uint64_t sites_medium = 0;
    std::uint64_t sites_long_lived = 0;
    std::uint64_t site_allocs_total = 0;
    std::uint64_t site_arena_reclaimed_total = 0;
    std::uint64_t site_promotions_total = 0;
    std::uint64_t site_sampled_allocs_total = 0;
};
class GlobalEscapeState {
public:
    static constexpr std::size_t kSiteTableCap = 512;
    // Warmup threshold and escape-rate threshold for adaptive arena bypass:
    // after 16 allocations at a site, if >= 50% escaped/promoted (aligned with
    // #5714's high-promotion threshold), bypass arena and allocate directly in
    // the shared heap (Issue #5735 R9).
    static constexpr std::uint64_t kBypassWarmupAllocs = 16;
    static constexpr std::uint64_t kBypassRatePct = 50;
    void bump_summary_epoch() noexcept { summary_epoch_.fetch_add(1, std::memory_order_acq_rel); }
    [[nodiscard]] std::uint64_t summary_epoch() const noexcept {
        return summary_epoch_.load(std::memory_order_acquire);
    }
    void record_static_counts(std::uint64_t no_esc, std::uint64_t fiber_loc,
                              std::uint64_t esc) noexcept {
        static_no_escape_.fetch_add(no_esc, std::memory_order_relaxed);
        static_fiber_local_.fetch_add(fiber_loc, std::memory_order_relaxed);
        static_escape_.fetch_add(esc, std::memory_order_relaxed);
    }
    void note_shared_heap_alloc(std::uint64_t bytes) noexcept {
        shared_heap_bytes_.fetch_add(bytes, std::memory_order_relaxed);
    }
    void note_fiber_arena_alloc(std::uint64_t bytes) noexcept {
        fiber_arena_bytes_.fetch_add(bytes, std::memory_order_relaxed);
        arena_allocs_.fetch_add(1, std::memory_order_relaxed);
    }
    void note_stack_replaced_alloc(std::uint64_t objs, std::uint64_t bytes) noexcept {
        stack_replaced_objs_.fetch_add(objs, std::memory_order_relaxed);
        stack_replaced_bytes_.fetch_add(bytes, std::memory_order_relaxed);
    }
    void note_arena_promotion(std::uint64_t objs) noexcept {
        arena_promotions_.fetch_add(objs, std::memory_order_relaxed);
    }
    void note_auto_fiber_scope() noexcept {
        auto_fiber_scopes_.fetch_add(1, std::memory_order_relaxed);
    }
    AllocSiteFeedback* find_or_insert_site(std::uint64_t key, std::string_view label,
                                           EscapeTier static_tier) noexcept {
        if (key == 0)
            key = 1;
        const std::size_t mask = kSiteTableCap - 1;
        const std::size_t slot = static_cast<std::size_t>(key) & mask;
        for (std::size_t probe = 0; probe < ::aura::scale::kBits32; ++probe) {
            auto& entry = site_slot((slot + probe) & mask);
            std::uint64_t cur = entry.site_key.load(std::memory_order_acquire);
            if (cur == key)
                return &entry;
            if (cur == 0) {
                std::uint64_t expected = 0;
                if (entry.site_key.compare_exchange_strong(expected, key, std::memory_order_acq_rel,
                                                           std::memory_order_acquire)) {
                    entry.static_tier.store(tier_to_byte(static_tier), std::memory_order_relaxed);
                    const std::size_t copied =
                        std::min<std::size_t>(label.size(), sizeof(entry.label) - 1);
                    if (copied > 0) {
                        // The table slot is zero-filled, so the byte after the
                        // copy is already the C-string terminator.
                        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-array-to-pointer-decay)
                        std::memcpy(entry.label, label.data(), copied);
                    }
                    feedback_sites_tracked_.fetch_add(1, std::memory_order_relaxed);
                    return &entry;
                }
                if (expected == key)
                    return &entry;
            }
        }
        return nullptr;
    }
    static constexpr std::uint32_t kHotSampleMask = 15u; // 1-in-16 hot-path sampling (#6090)
    static constexpr std::uint64_t kShortLivedReclaimPct = 80;
    static constexpr std::uint64_t kShortLivedMaxPromoPct = 15;
    // Issue #6090 (G6): single-byte hot-path routing decision (zero inference).
    [[nodiscard]] SiteRoute route_for_site(std::uint64_t key) const noexcept {
        if (!escape_profile_enabled() || key == 0)
            return SiteRoute::Default;
        const std::size_t mask = kSiteTableCap - 1;
        const std::size_t slot = static_cast<std::size_t>(key) & mask;
        for (std::size_t probe = 0; probe < ::aura::scale::kBits32; ++probe) {
            const auto& entry = site_slot((slot + probe) & mask);
            const std::uint64_t cur = entry.site_key.load(std::memory_order_acquire);
            if (cur == key) {
                const auto raw = entry.route_decision.load(std::memory_order_relaxed);
                if (raw == static_cast<std::uint8_t>(SiteRoute::SharedHeap) ||
                    entry.bypass_arena.load(std::memory_order_relaxed) != 0)
                    return SiteRoute::SharedHeap;
                if (raw == static_cast<std::uint8_t>(SiteRoute::Arena))
                    return SiteRoute::Arena;
                return SiteRoute::Default;
            }
            if (cur == 0)
                return SiteRoute::Default;
        }
        return SiteRoute::Default;
    }
    [[nodiscard]] bool should_bypass_arena(std::uint64_t key) const noexcept {
        return route_for_site(key) == SiteRoute::SharedHeap;
    }
    // Issue #6090 (G6): sampled hot-path allocation counter (1-in-16 relaxed
    // increment, zero inference on the mutator hot path).
    void record_site_alloc_sampled(std::uint64_t key, std::string_view label,
                                   EscapeTier static_tier, std::uint64_t bytes,
                                   bool bypassed_arena) noexcept {
        if (!escape_profile_enabled() || key == 0)
            return;
        thread_local std::uint32_t sample_tick = 0;
        if ((sample_tick++ & kHotSampleMask) != 0)
            return;
        constexpr std::uint64_t kWeight = static_cast<std::uint64_t>(kHotSampleMask) + 1;
        if (auto* entry = find_or_insert_site(key, label, static_tier)) {
            entry->sampled_allocs.fetch_add(1, std::memory_order_relaxed);
            if (bypassed_arena)
                entry->bypass_allocs.fetch_add(kWeight, std::memory_order_relaxed);
            else
                entry->allocs.fetch_add(kWeight, std::memory_order_relaxed);
            entry->bytes_total.fetch_add(bytes * kWeight, std::memory_order_relaxed);
        }
        if (bypassed_arena)
            feedback_bypass_allocs_.fetch_add(kWeight, std::memory_order_relaxed);
    }
    void record_site_alloc(std::uint64_t key, std::string_view label, EscapeTier static_tier,
                           std::uint64_t bytes, bool bypassed_arena) noexcept {
        if (auto* entry = find_or_insert_site(key, label, static_tier)) {
            if (bypassed_arena)
                entry->bypass_allocs.fetch_add(1, std::memory_order_relaxed);
            else
                entry->allocs.fetch_add(1, std::memory_order_relaxed);
            entry->bytes_total.fetch_add(bytes, std::memory_order_relaxed);
        }
        if (bypassed_arena)
            feedback_bypass_allocs_.fetch_add(1, std::memory_order_relaxed);
    }
    // Issue #6090 (G6): O(1)-per-request-arena-exit exact lifetime accounting.
    void record_site_arena_exit(std::uint64_t key, std::string_view label, std::uint64_t alloc_objs,
                                std::uint64_t alloc_bytes, std::uint64_t reclaimed_objs,
                                std::uint64_t promoted_objs) noexcept {
        if (key == 0 || alloc_objs == 0)
            return;
        auto* entry = find_or_insert_site(key, label, EscapeTier::FiberLocal);
        if (entry == nullptr)
            return;
        const std::uint64_t total_allocs =
            entry->allocs.fetch_add(alloc_objs, std::memory_order_relaxed) + alloc_objs;
        entry->bytes_total.fetch_add(alloc_bytes, std::memory_order_relaxed);
        if (reclaimed_objs > 0)
            entry->arena_reclaimed.fetch_add(reclaimed_objs, std::memory_order_relaxed);
        if (promoted_objs > 0) {
            const std::uint64_t esc =
                entry->escapes.fetch_add(promoted_objs, std::memory_order_relaxed) + promoted_objs;
            entry->survivals.fetch_add(promoted_objs, std::memory_order_relaxed);
            const std::uint64_t denom = std::max<std::uint64_t>(total_allocs, esc);
            if (escape_profile_enabled() && denom >= kBypassWarmupAllocs &&
                esc * ::aura::scale::kHundred >= denom * kBypassRatePct) {
                entry->lifetime_class.store(static_cast<std::uint8_t>(SiteLifetimeClass::LongLived),
                                            std::memory_order_relaxed);
                entry->route_decision.store(static_cast<std::uint8_t>(SiteRoute::SharedHeap),
                                            std::memory_order_release);
                std::uint8_t prev = 0;
                if (entry->bypass_arena.compare_exchange_strong(prev, 1, std::memory_order_acq_rel,
                                                                std::memory_order_acquire)) {
                    feedback_sites_bypassed_.fetch_add(1, std::memory_order_relaxed);
                }
            }
        } else if (escape_profile_enabled() && total_allocs >= kBypassWarmupAllocs) {
            const std::uint64_t esc = entry->escapes.load(std::memory_order_relaxed);
            const std::uint64_t recl = entry->arena_reclaimed.load(std::memory_order_relaxed);
            if (recl * ::aura::scale::kHundred >= total_allocs * kShortLivedReclaimPct &&
                esc * ::aura::scale::kHundred <= total_allocs * kShortLivedMaxPromoPct) {
                entry->lifetime_class.store(
                    static_cast<std::uint8_t>(SiteLifetimeClass::RequestShort),
                    std::memory_order_relaxed);
                if (entry->bypass_arena.load(std::memory_order_relaxed) == 0) {
                    entry->route_decision.store(static_cast<std::uint8_t>(SiteRoute::Arena),
                                                std::memory_order_release);
                }
            }
        }
    }
    void record_site_escape(std::uint64_t key, std::string_view label,
                            std::uint64_t escaped_objs = 1,
                            std::uint64_t survived_objs = 1) noexcept {
        if (key == 0)
            return;
        if (auto* entry = find_or_insert_site(key, label, EscapeTier::FiberLocal)) {
            const std::uint64_t esc =
                entry->escapes.fetch_add(escaped_objs, std::memory_order_relaxed) + escaped_objs;
            entry->survivals.fetch_add(survived_objs, std::memory_order_relaxed);
            const std::uint64_t allocs = entry->allocs.load(std::memory_order_relaxed);
            const std::uint64_t denom = std::max<std::uint64_t>(allocs, esc);
            if (escape_profile_enabled() && denom >= kBypassWarmupAllocs &&
                esc * ::aura::scale::kHundred >= denom * kBypassRatePct) {
                entry->lifetime_class.store(static_cast<std::uint8_t>(SiteLifetimeClass::LongLived),
                                            std::memory_order_relaxed);
                entry->route_decision.store(static_cast<std::uint8_t>(SiteRoute::SharedHeap),
                                            std::memory_order_release);
                std::uint8_t prev = 0;
                if (entry->bypass_arena.compare_exchange_strong(prev, 1, std::memory_order_acq_rel,
                                                                std::memory_order_acquire)) {
                    feedback_sites_bypassed_.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
    }
    // Issue #6090 (G6): GC-cycle-level aggregation over the bounded 512-slot
    // site table. Classifies warmed-up sites into RequestShort / Medium /
    // LongLived with hysteresis and updates the single-byte route_decision.
    void aggregate_site_profiles() noexcept {
        if (!escape_profile_enabled())
            return;
        std::uint64_t n_short = 0;
        std::uint64_t n_med = 0;
        std::uint64_t n_long = 0;
        for (std::size_t i = 0; i < kSiteTableCap; ++i) {
            auto& entry = site_slot(i);
            if (entry.site_key.load(std::memory_order_acquire) == 0)
                continue;
            const std::uint64_t allocs = entry.allocs.load(std::memory_order_relaxed);
            const std::uint64_t esc = entry.escapes.load(std::memory_order_relaxed);
            const std::uint64_t recl = entry.arena_reclaimed.load(std::memory_order_relaxed);
            const std::uint64_t denom = std::max<std::uint64_t>(allocs, esc);
            if (denom < kBypassWarmupAllocs)
                continue;
            const std::uint64_t promo_pct = (esc * ::aura::scale::kHundred) / denom;
            const std::uint64_t recl_pct = (recl * ::aura::scale::kHundred) / denom;
            const bool was_bypassed = entry.bypass_arena.load(std::memory_order_relaxed) != 0;
            if (promo_pct >= kBypassRatePct ||
                (was_bypassed && promo_pct >= ::aura::scale::kTwentyFive)) {
                entry.lifetime_class.store(static_cast<std::uint8_t>(SiteLifetimeClass::LongLived),
                                           std::memory_order_relaxed);
                entry.route_decision.store(static_cast<std::uint8_t>(SiteRoute::SharedHeap),
                                           std::memory_order_release);
                std::uint8_t prev = 0;
                if (entry.bypass_arena.compare_exchange_strong(prev, 1, std::memory_order_acq_rel,
                                                               std::memory_order_acquire)) {
                    feedback_sites_bypassed_.fetch_add(1, std::memory_order_relaxed);
                }
                ++n_long;
            } else if (recl_pct >= kShortLivedReclaimPct && promo_pct <= kShortLivedMaxPromoPct) {
                entry.lifetime_class.store(
                    static_cast<std::uint8_t>(SiteLifetimeClass::RequestShort),
                    std::memory_order_relaxed);
                entry.route_decision.store(static_cast<std::uint8_t>(SiteRoute::Arena),
                                           std::memory_order_release);
                entry.bypass_arena.store(0, std::memory_order_release);
                ++n_short;
            } else {
                entry.lifetime_class.store(static_cast<std::uint8_t>(SiteLifetimeClass::Medium),
                                           std::memory_order_relaxed);
                entry.route_decision.store(static_cast<std::uint8_t>(SiteRoute::Default),
                                           std::memory_order_release);
                ++n_med;
            }
        }
        sites_short_lived_.store(n_short, std::memory_order_relaxed);
        sites_medium_.store(n_med, std::memory_order_relaxed);
        sites_long_lived_.store(n_long, std::memory_order_relaxed);
        profile_aggregations_.fetch_add(1, std::memory_order_relaxed);
    }
    [[nodiscard]] EscapeMetricsSnapshot snapshot() const noexcept {
        EscapeMetricsSnapshot out;
        out.escape_enabled = escape_enabled();
        out.summary_epoch = summary_epoch_.load(std::memory_order_acquire);
        out.static_no_escape = static_no_escape_.load(std::memory_order_relaxed);
        out.static_fiber_local = static_fiber_local_.load(std::memory_order_relaxed);
        out.static_escape = static_escape_.load(std::memory_order_relaxed);
        out.shared_heap_bytes = shared_heap_bytes_.load(std::memory_order_relaxed);
        out.fiber_arena_bytes = fiber_arena_bytes_.load(std::memory_order_relaxed);
        out.stack_replaced_bytes = stack_replaced_bytes_.load(std::memory_order_relaxed);
        out.stack_replaced_objs = stack_replaced_objs_.load(std::memory_order_relaxed);
        out.arena_allocs = arena_allocs_.load(std::memory_order_relaxed);
        out.arena_promotions = arena_promotions_.load(std::memory_order_relaxed);
        out.promotion_rate_pct =
            out.arena_allocs > 0
                ? std::min<std::uint64_t>(::aura::scale::kHundred,
                                          (out.arena_promotions * ::aura::scale::kHundred) /
                                              out.arena_allocs)
                : 0;
        out.feedback_sites_tracked = feedback_sites_tracked_.load(std::memory_order_relaxed);
        out.feedback_sites_bypassed = feedback_sites_bypassed_.load(std::memory_order_relaxed);
        out.escape_profile_enabled = escape_profile_enabled();
        out.feedback_bypass_allocs = feedback_bypass_allocs_.load(std::memory_order_relaxed);
        out.auto_fiber_scopes = auto_fiber_scopes_.load(std::memory_order_relaxed);
        out.profile_aggregations = profile_aggregations_.load(std::memory_order_relaxed);
        out.sites_short_lived = sites_short_lived_.load(std::memory_order_relaxed);
        out.sites_medium = sites_medium_.load(std::memory_order_relaxed);
        out.sites_long_lived = sites_long_lived_.load(std::memory_order_relaxed);
        std::uint64_t s_allocs = 0;
        std::uint64_t s_recl = 0;
        std::uint64_t s_promo = 0;
        std::uint64_t s_samp = 0;
        for (std::size_t i = 0; i < kSiteTableCap; ++i) {
            const auto& entry = site_slot(i);
            if (entry.site_key.load(std::memory_order_acquire) == 0)
                continue;
            s_allocs += entry.allocs.load(std::memory_order_relaxed) +
                        entry.bypass_allocs.load(std::memory_order_relaxed);
            s_recl += entry.arena_reclaimed.load(std::memory_order_relaxed);
            s_promo += entry.escapes.load(std::memory_order_relaxed);
            s_samp += entry.sampled_allocs.load(std::memory_order_relaxed);
        }
        out.site_allocs_total = s_allocs;
        out.site_arena_reclaimed_total = s_recl;
        out.site_promotions_total = s_promo;
        out.site_sampled_allocs_total = s_samp;
        return out;
    }

private:
    // Index is masked to kSiteTableCap by the caller. at() throws, and these
    // lookups are noexcept.
    [[nodiscard]] AllocSiteFeedback& site_slot(std::size_t index) noexcept {
        return sites_[index]; // NOLINT(cppcoreguidelines-pro-bounds-constant-array-index)
    }
    [[nodiscard]] const AllocSiteFeedback& site_slot(std::size_t index) const noexcept {
        return sites_[index]; // NOLINT(cppcoreguidelines-pro-bounds-constant-array-index)
    }
    std::atomic<std::uint64_t> summary_epoch_{1};
    std::atomic<std::uint64_t> static_no_escape_{0};
    std::atomic<std::uint64_t> static_fiber_local_{0};
    std::atomic<std::uint64_t> static_escape_{0};
    std::atomic<std::uint64_t> shared_heap_bytes_{0};
    std::atomic<std::uint64_t> fiber_arena_bytes_{0};
    std::atomic<std::uint64_t> stack_replaced_bytes_{0};
    std::atomic<std::uint64_t> stack_replaced_objs_{0};
    std::atomic<std::uint64_t> arena_allocs_{0};
    std::atomic<std::uint64_t> arena_promotions_{0};
    std::atomic<std::uint64_t> feedback_sites_tracked_{0};
    std::atomic<std::uint64_t> feedback_sites_bypassed_{0};
    std::atomic<std::uint64_t> feedback_bypass_allocs_{0};
    std::atomic<std::uint64_t> auto_fiber_scopes_{0};
    std::atomic<std::uint64_t> profile_aggregations_{0};
    std::atomic<std::uint64_t> sites_short_lived_{0};
    std::atomic<std::uint64_t> sites_medium_{0};
    std::atomic<std::uint64_t> sites_long_lived_{0};
    std::array<AllocSiteFeedback, kSiteTableCap> sites_{};
};
[[nodiscard]] inline GlobalEscapeState& global_state() noexcept {
    return *static_cast<GlobalEscapeState*>(aura_escape_state_global_ptr());
}
// Thread-local current allocation-site key for attributing runtime arena
// allocations & promotions back to their originating site (Issue #5735 R9).
inline thread_local std::uint64_t tls_current_site_key = 0;
inline thread_local const char* tls_current_site_label = "";
struct ScopedAllocSite {
    ScopedAllocSite(std::uint64_t key, const char* label) noexcept
        : prev_key_(tls_current_site_key)
        , prev_label_(tls_current_site_label) {
        tls_current_site_key = key;
        tls_current_site_label = label != nullptr ? label : "";
    }
    ScopedAllocSite(const ScopedAllocSite&) = delete;
    ScopedAllocSite& operator=(const ScopedAllocSite&) = delete;
    ScopedAllocSite(ScopedAllocSite&&) = delete;
    ScopedAllocSite& operator=(ScopedAllocSite&&) = delete;
    ~ScopedAllocSite() noexcept {
        tls_current_site_key = prev_key_;
        tls_current_site_label = prev_label_;
    }

private:
    std::uint64_t prev_key_;
    const char* prev_label_;
};
// Canonical IROpcode numeric ordinals matching src/compiler/ir.ixx (fixes the
// -2 opcode drift bug in aura_jit.cpp where OpHashSet was 40 instead of 42).
// uint32_t matches IR opcode ordinals. A narrower base would truncate an
// unknown opcode into a named enumerator.
// NOLINTNEXTLINE(performance-enum-size)
enum class IrOp : std::uint32_t {
    Nop = 0,
    ConstI64 = 1,
    ConstF64 = 2,
    Local = 3,
    Arg = 4,
    Add = 5,
    Sub = 6,
    Mul = 7,
    Div = 8,
    Eq = 9,
    Lt = 10,
    Gt = 11,
    Le = 12,
    Ge = 13,
    And = 14,
    Or = 15,
    Not = ::aura::scale::kBits16,
    Branch = ::aura::scale::kSeventeen,
    Jump = ::aura::scale::kEighteen,
    Call = 19,
    Return = ::aura::scale::kTwenty,
    MakeClosure = ::aura::scale::kTwentyOne,
    Capture = ::aura::scale::kTwentyTwo,
    CaptureRef = ::aura::scale::kTwentyThree,
    Apply = ::aura::scale::kTwentyFour,
    NewCell = ::aura::scale::kTwentyFive,
    CellSet = 26,
    CellGet = ::aura::scale::kTwentySeven,
    CastOp = ::aura::scale::kTwentyEight,
    ConstString = 29,
    PrimCall = ::aura::scale::kThirty,
    Primitive = ::aura::scale::kThirtyOne,
    ConstBool = ::aura::scale::kBits32,
    ConstVoid = ::aura::scale::kThirtyThree,
    MakePair = 34,
    Car = 35,
    Cdr = ::aura::scale::kThirtySix,
    Raise = 37,
    IsError = 38,
    TryBegin = 39,
    TryEnd = ::aura::scale::kForty,
    HashRef = 41,
    HashSet = 42,
    HashRemove = 43,
    LinearWrap = 44,
    MoveOp = 45,
    BorrowOp = 46,
    MutBorrowOp = 47,
    DropOp = ::aura::scale::kFortyEight,
    RefCountOp = 49,
    ArenaPush = ::aura::scale::kFifty,
    ArenaPop = 51,
    GuardShape = 52,
    TopCellLoad = 53,
    TopCellStore = 54,
};
// Canonical PrimId numeric ordinals matching src/compiler/ir.ixx kPrimNames.
// uint32_t matches PrimId ordinals. A narrower base would truncate an
// unknown prim id into a named enumerator.
// NOLINTNEXTLINE(performance-enum-size)
enum class IrPrim : std::uint32_t {
    Hash = 0,
    HashLength = 1,
    HashHasKey = 2,
    HashKeys = 3,
    HashValues = 4,
    StringAppend = 5,
    StringLength = 6,
    StringRef = 7,
    Substring = 8,
    StringEq = 9,
    StringLt = 10,
    NumberToString = 11,
    StringToNumber = 12,
    Display = 13,
    Write = 14,
    Newline = 15,
    Error = ::aura::scale::kBits16,
    Assert = ::aura::scale::kSeventeen,
    Read = ::aura::scale::kEighteen,
    ReadFile = 19,
    WriteFile = ::aura::scale::kTwenty,
    FileExists = ::aura::scale::kTwentyOne,
    Gensym = ::aura::scale::kTwentyTwo,
    Apply = ::aura::scale::kTwentyThree,
    Vector = ::aura::scale::kTwentyFour,
    VectorRef = ::aura::scale::kTwentyFive,
    VectorSet = 26,
    VectorLength = ::aura::scale::kTwentySeven,
    VectorP = ::aura::scale::kTwentyEight,
    MakeVector = 29,
    Import = ::aura::scale::kThirty,
    CharEq = ::aura::scale::kThirtyOne,
    CharLt = ::aura::scale::kBits32,
    CharToInteger = ::aura::scale::kThirtyThree,
    IntegerToChar = 34,
    Quotient = 35,
    Remainder = ::aura::scale::kThirtySix,
    ListLength = 37,
    ListRef = 38,
    ListReverse = 39,
    Raise = ::aura::scale::kForty,
    ErrorP = 41,
    PairP = 42,
    NullP = 43,
    StringGt = 44,
    StringGe = 45,
    StringLe = 46,
};
[[nodiscard]] constexpr bool is_alloc_prim(std::uint32_t prim_id) noexcept {
    switch (static_cast<IrPrim>(prim_id)) {
        case IrPrim::Hash:
        case IrPrim::StringAppend:
        case IrPrim::Substring:
        case IrPrim::NumberToString:
        case IrPrim::Vector:
        case IrPrim::MakeVector:
        case IrPrim::ListReverse:
        case IrPrim::HashKeys:
        case IrPrim::HashValues:
            return true;
        default:
            return false;
    }
}
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) — opcode, then PrimCall prim id
[[nodiscard]] constexpr bool is_alloc_opcode(std::uint32_t opcode,
                                             std::uint32_t op0_prim_id = 0) noexcept {
    switch (static_cast<IrOp>(opcode)) {
        case IrOp::MakePair:
        case IrOp::MakeClosure:
        case IrOp::NewCell:
            return true;
        case IrOp::PrimCall:
            return is_alloc_prim(op0_prim_id);
        default:
            return false;
    }
}
// Primitives that only read / inspect / compute scalars from their arguments
// and NEVER retain pointers to them.
[[nodiscard]] constexpr bool is_non_escaping_prim(std::uint32_t prim_id) noexcept {
    switch (static_cast<IrPrim>(prim_id)) {
        case IrPrim::HashLength:
        case IrPrim::HashHasKey:
        case IrPrim::StringAppend:
        case IrPrim::StringLength:
        case IrPrim::StringRef:
        case IrPrim::Substring:
        case IrPrim::StringEq:
        case IrPrim::StringLt:
        case IrPrim::StringGt:
        case IrPrim::StringGe:
        case IrPrim::StringLe:
        case IrPrim::NumberToString:
        case IrPrim::StringToNumber:
        case IrPrim::Display:
        case IrPrim::Write:
        case IrPrim::Newline:
        case IrPrim::Assert:
        case IrPrim::ReadFile:
        case IrPrim::WriteFile:
        case IrPrim::FileExists:
        case IrPrim::VectorLength:
        case IrPrim::VectorP:
        case IrPrim::CharEq:
        case IrPrim::CharLt:
        case IrPrim::CharToInteger:
        case IrPrim::IntegerToChar:
        case IrPrim::Quotient:
        case IrPrim::Remainder:
        case IrPrim::ListLength:
        case IrPrim::ErrorP:
        case IrPrim::PairP:
        case IrPrim::NullP:
            return true;
        default:
            return false;
    }
}
// Primitives whose output may carry references to inputs (or whose inputs are
// stored into the output container): escape propagates result -> args.
[[nodiscard]] constexpr bool is_propagating_prim(std::uint32_t prim_id) noexcept {
    switch (static_cast<IrPrim>(prim_id)) {
        case IrPrim::Hash:
        case IrPrim::HashKeys:
        case IrPrim::HashValues:
        case IrPrim::Vector:
        case IrPrim::VectorRef:
        case IrPrim::MakeVector:
        case IrPrim::ListRef:
        case IrPrim::ListReverse:
            return true;
        default:
            return false;
    }
}
// Lightweight instruction view for unified escape analysis (works on both
// aura::ir::IRInstruction and aura::jit::FlatInstruction with zero copying).
struct InstrView {
    std::uint32_t block_id = 0;
    std::uint32_t opcode = 0;
    std::uint32_t ops[4]{0, 0, 0, 0};
    std::uint8_t linear_state = 0;
};
// Analyze a single function's instructions into a 3-tier escape map and
// optional FuncEscapeSummary.
//
// `callee_summaries`: optional array indexed by IR func_id for inter-procedural
// refinement of direct local closures (`MakeClosure` -> `Call` / `Apply`).
// `prim_names`: optional callback/table mapping Primitive slot index -> name
// for recognizing known fiber-local-safe primitives (like `json-parse`).
// Parameter order matches IRFunction (id, local_count, arg_count).
// arg_count and has_free_vars stay in the signature for callers; this pass
// does not read them.
template <typename ForEachInstrFn, typename LookupPrimNameFn>
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
inline void analyze_function_escape(std::uint32_t func_id, std::uint32_t local_count,
                                    std::uint32_t /*arg_count*/, bool /*has_free_vars*/,
                                    ForEachInstrFn&& for_each_instr,
                                    const std::vector<FuncEscapeSummary>* callee_summaries,
                                    LookupPrimNameFn&& lookup_prim_name,
                                    std::vector<std::uint8_t>& escape_map,
                                    FuncEscapeSummary* out_summary = nullptr) {
    escape_map.assign(local_count, tier_to_byte(EscapeTier::NoEscape));
    // When AURA_ESCAPE=0, conservatively mark every slot as Escape so all
    // downstream tiers disable stack/scalar/arena escape optimizations.
    if (!escape_enabled()) {
        escape_map.assign(local_count, tier_to_byte(EscapeTier::Escape));
        if (out_summary) {
            out_summary->func_id = func_id;
            out_summary->param_escape_mask = ~0ull;
            out_summary->param_return_mask = ~0ull;
            out_summary->return_alloc_escapes = true;
            out_summary->has_global_or_io_effect = true;
            out_summary->has_allocations = true;
            out_summary->fiber_local_safe = false;
            out_summary->epoch = global_state().summary_epoch();
        }
        return;
    }
    auto set_tier = [&](std::uint32_t slot, EscapeTier tier) -> bool {
        if (slot >= local_count)
            return false;
        const std::uint8_t prev = escape_map[slot];
        const std::uint8_t next = join_tier_byte(prev, tier_to_byte(tier));
        if (next != prev) {
            escape_map[slot] = next;
            return true;
        }
        return false;
    };
    // Track which local slots hold a known module-local MakeClosure(func_id),
    // a known Primitive(prim_slot), an Arg(arg_idx), or a scalar/non-ref result.
    static constexpr std::uint32_t kUnknownId = 0xFFFFFFFFu;
    static constexpr std::uint32_t kConflictId = 0xFFFFFFFEu;
    std::vector<std::uint32_t> slot_closure_fn(local_count, kUnknownId);
    std::vector<std::uint32_t> slot_prim_id(local_count, kUnknownId);
    std::vector<std::uint8_t> slot_is_scalar(local_count, 0);
    std::vector<std::uint64_t> slot_arg_mask(local_count, 0);
    std::vector<std::uint8_t> slot_def_count(local_count, 0);
    std::vector<std::uint32_t> cell_closure_fn(local_count, kUnknownId);
    std::vector<std::uint8_t> slot_is_local_cell(local_count, 0);
    std::vector<std::uint8_t> cell_is_scalar(local_count, 0);
    std::vector<std::uint8_t> cell_has_non_scalar(local_count, 0);
    std::vector<std::uint32_t> is_error_src(local_count, kUnknownId);
    std::vector<std::uint32_t> cast_src(local_count, kUnknownId);
    // Map err_block_id -> checked_slot when reached ONLY via `is-error` branch.
    // Aura IR lowers an `is-error r_e, r_v; branch r_e, err_bb, ok_bb` guard
    // after every expression; `err_bb` only executes when `r_v` is an Error
    // value, so `return r_v` inside `err_bb` never escapes a normal allocation.
    std::vector<std::pair<std::uint32_t, std::uint32_t>> error_guard_blocks;
    auto find_error_guard_slot = [&](std::uint32_t bid) -> std::uint32_t {
        for (const auto& guard : error_guard_blocks) {
            if (guard.first == bid)
                return guard.second;
        }
        return kUnknownId;
    };
    bool has_global_or_concurrency_effect = false;
    bool has_allocs = false;
    bool return_is_always_scalar = true;
    std::uint64_t return_arg_mask = 0;
    // Pass 0a: collect direct definitions, error-guard branches, and cell writes.
    for_each_instr([&](const InstrView& instr) {
        const auto ir_op = static_cast<IrOp>(instr.opcode);
        const std::uint32_t dst = (ir_op == IrOp::PrimCall) ? instr.ops[3]
                                  : (ir_op == IrOp::Call)   ? instr.ops[3]
                                  : (ir_op == IrOp::Apply)  ? instr.ops[2]
                                                            : instr.ops[0];
        if (dst < local_count && ir_op != IrOp::Nop && ir_op != IrOp::Branch &&
            ir_op != IrOp::Jump && ir_op != IrOp::Return && ir_op != IrOp::Capture &&
            ir_op != IrOp::CaptureRef && ir_op != IrOp::CellSet && ir_op != IrOp::DropOp &&
            ir_op != IrOp::ArenaPop && ir_op != IrOp::TopCellStore) {
            if (slot_def_count[dst] < ::aura::scale::kMaskFF)
                ++slot_def_count[dst];
        }
        switch (ir_op) {
            case IrOp::ConstI64:
            case IrOp::ConstF64:
            case IrOp::ConstBool:
            case IrOp::ConstVoid:
            case IrOp::Add:
            case IrOp::Sub:
            case IrOp::Mul:
            case IrOp::Div:
            case IrOp::Eq:
            case IrOp::Lt:
            case IrOp::Gt:
            case IrOp::Le:
            case IrOp::Ge:
            case IrOp::And:
            case IrOp::Or:
            case IrOp::Not:
                if (instr.ops[0] < local_count)
                    slot_is_scalar[instr.ops[0]] = 1;
                break;
            case IrOp::IsError:
                if (instr.ops[0] < local_count) {
                    slot_is_scalar[instr.ops[0]] = 1;
                    is_error_src[instr.ops[0]] = instr.ops[1];
                }
                break;
            case IrOp::CastOp:
                if (instr.ops[0] < local_count)
                    cast_src[instr.ops[0]] = instr.ops[1];
                break;
            case IrOp::Branch:
                // Branch(cond, true_bb, false_bb): if cond = IsError(checked),
                // then true_bb is an error-only guard block for checked_slot.
                if (instr.ops[0] < local_count && is_error_src[instr.ops[0]] != kUnknownId) {
                    error_guard_blocks.emplace_back(instr.ops[1], is_error_src[instr.ops[0]]);
                }
                break;
            case IrOp::Arg:
                if (instr.ops[0] < local_count && instr.ops[1] < ::aura::scale::kBits64)
                    slot_arg_mask[instr.ops[0]] |= (1ull << instr.ops[1]);
                break;
            case IrOp::MakeClosure:
                has_allocs = true;
                if (instr.ops[0] < local_count) {
                    if (slot_def_count[instr.ops[0]] == 1)
                        slot_closure_fn[instr.ops[0]] = instr.ops[1];
                    else
                        slot_closure_fn[instr.ops[0]] = kConflictId;
                }
                break;
            case IrOp::Primitive:
                if (instr.ops[0] < local_count)
                    slot_prim_id[instr.ops[0]] = instr.ops[1];
                break;
            case IrOp::MakePair:
                has_allocs = true;
                if (instr.ops[0] < local_count)
                    slot_is_scalar[instr.ops[0]] = 0;
                break;
            case IrOp::NewCell:
                has_allocs = true;
                if (instr.ops[0] < local_count) {
                    slot_is_scalar[instr.ops[0]] = 0;
                    slot_is_local_cell[instr.ops[0]] = 1;
                    cell_is_scalar[instr.ops[0]] = 1;
                }
                break;
            case IrOp::PrimCall:
                if (is_alloc_prim(instr.ops[0]))
                    has_allocs = true;
                if (instr.ops[3] < local_count) {
                    const auto pid = static_cast<IrPrim>(instr.ops[0]);
                    if (pid == IrPrim::HashLength || pid == IrPrim::HashHasKey ||
                        pid == IrPrim::StringLength || pid == IrPrim::StringEq ||
                        pid == IrPrim::StringLt || pid == IrPrim::StringGt ||
                        pid == IrPrim::StringGe || pid == IrPrim::StringLe ||
                        pid == IrPrim::StringToNumber || pid == IrPrim::VectorLength ||
                        pid == IrPrim::VectorP || pid == IrPrim::CharEq || pid == IrPrim::CharLt ||
                        pid == IrPrim::CharToInteger || pid == IrPrim::Quotient ||
                        pid == IrPrim::Remainder || pid == IrPrim::ListLength ||
                        pid == IrPrim::ErrorP || pid == IrPrim::PairP || pid == IrPrim::NullP) {
                        slot_is_scalar[instr.ops[3]] = 1;
                    } else {
                        slot_is_scalar[instr.ops[3]] = 0;
                    }
                }
                break;
            case IrOp::Local:
                if (instr.ops[0] < local_count && instr.ops[1] < local_count) {
                    if (slot_def_count[instr.ops[0]] == 1) {
                        slot_closure_fn[instr.ops[0]] = slot_closure_fn[instr.ops[1]];
                        slot_prim_id[instr.ops[0]] = slot_prim_id[instr.ops[1]];
                        slot_is_scalar[instr.ops[0]] = slot_is_scalar[instr.ops[1]];
                    } else if (instr.ops[0] != instr.ops[1]) {
                        slot_closure_fn[instr.ops[0]] = kConflictId;
                        slot_prim_id[instr.ops[0]] = kUnknownId;
                        slot_is_scalar[instr.ops[0]] &= slot_is_scalar[instr.ops[1]];
                    }
                    slot_arg_mask[instr.ops[0]] |= slot_arg_mask[instr.ops[1]];
                }
                break;
            case IrOp::TopCellStore:
            case IrOp::Raise:
                has_global_or_concurrency_effect = true;
                break;
            case IrOp::CellSet:
                // Only writing to a non-local (captured outer-env) cell mutates
                // outer state; writing to a local NewCell stays function-local.
                if (instr.ops[0] >= local_count || !slot_is_local_cell[instr.ops[0]])
                    has_global_or_concurrency_effect = true;
                if (instr.ops[0] < local_count && instr.ops[1] < local_count) {
                    const std::uint32_t cfn = slot_closure_fn[instr.ops[1]];
                    if (cell_closure_fn[instr.ops[0]] == kUnknownId)
                        cell_closure_fn[instr.ops[0]] = cfn;
                    else if (cell_closure_fn[instr.ops[0]] != cfn)
                        cell_closure_fn[instr.ops[0]] = kConflictId;
                    if (!slot_is_scalar[instr.ops[1]])
                        cell_has_non_scalar[instr.ops[0]] = 1;
                }
                break;
            default:
                break;
        }
    });
    // Pass 0b: propagate local cell facts to CellGet / Local consumers
    // (resolves `let`-bound closures and scalar loop accumulators across CFGs).
    for_each_instr([&](const InstrView& instr) {
        const auto ir_op = static_cast<IrOp>(instr.opcode);
        if (ir_op == IrOp::CellGet && instr.ops[0] < local_count && instr.ops[1] < local_count) {
            const std::uint32_t cfn = cell_closure_fn[instr.ops[1]];
            if (cfn != kUnknownId && cfn != kConflictId && slot_def_count[instr.ops[0]] == 1)
                slot_closure_fn[instr.ops[0]] = cfn;
            if (cell_is_scalar[instr.ops[1]] && !cell_has_non_scalar[instr.ops[1]])
                slot_is_scalar[instr.ops[0]] = 1;
        } else if (ir_op == IrOp::Local && instr.ops[0] < local_count &&
                   instr.ops[1] < local_count) {
            if (slot_closure_fn[instr.ops[0]] == kUnknownId &&
                slot_closure_fn[instr.ops[1]] != kUnknownId &&
                slot_closure_fn[instr.ops[1]] != kConflictId) {
                slot_closure_fn[instr.ops[0]] = slot_closure_fn[instr.ops[1]];
            }
            if (slot_is_scalar[instr.ops[1]] && slot_def_count[instr.ops[0]] == 1)
                slot_is_scalar[instr.ops[0]] = 1;
        }
    });
    // Helper: check if a Call/Apply target is a known safe primitive or local closure.
    auto lookup_callee_summary = [&](std::uint32_t callee_slot) -> const FuncEscapeSummary* {
        if (!callee_summaries || callee_slot >= local_count)
            return nullptr;
        const std::uint32_t fid = slot_closure_fn[callee_slot];
        if (fid == kUnknownId || fid == kConflictId || fid >= callee_summaries->size())
            return nullptr;
        return &(*callee_summaries)[fid];
    };
    auto callee_prim_name = [&](std::uint32_t callee_slot) -> std::string_view {
        if (callee_slot >= local_count || slot_prim_id[callee_slot] == kUnknownId)
            return {};
        return lookup_prim_name(slot_prim_id[callee_slot]);
    };
    // Pass 1: mark direct escape points.
    for_each_instr([&](const InstrView& instr) {
        const auto ir_op = static_cast<IrOp>(instr.opcode);
        switch (ir_op) {
            case IrOp::Return: {
                // Return(value) — returned value escapes to caller UNLESS this
                // block is an `is-error` early-return guard for that exact slot.
                const std::uint32_t ret_slot = instr.ops[0];
                const std::uint32_t err_slot = find_error_guard_slot(instr.block_id);
                const bool is_err_guard_ret =
                    (err_slot != kUnknownId) &&
                    (ret_slot == err_slot ||
                     (ret_slot < local_count && cast_src[ret_slot] == err_slot));
                if (is_err_guard_ret)
                    break;
                if (ret_slot < local_count) {
                    set_tier(ret_slot, EscapeTier::Escape);
                    if (!slot_is_scalar[ret_slot])
                        return_is_always_scalar = false;
                    return_arg_mask |= slot_arg_mask[ret_slot];
                } else {
                    return_is_always_scalar = false;
                }
                break;
            }
            case IrOp::TopCellStore:
                // TopCellStore(cell_index, value_slot) writes a global binding.
            case IrOp::Raise:
                // Raise(result, cause): the exception value escapes the same way.
                set_tier(instr.ops[1], EscapeTier::Escape);
                has_global_or_concurrency_effect = true;
                break;
            case IrOp::CellSet:
                // CellSet(cell, val) — if cell is NOT a local NewCell (i.e. it is a
                // captured outer-env cell), val escapes to outer state!
                if (instr.ops[0] >= local_count || !slot_is_local_cell[instr.ops[0]]) {
                    set_tier(instr.ops[1], EscapeTier::Escape);
                }
                break;
            case IrOp::CellGet:
                // CellGet(dst, cell) — values loaded from a captured outer-env cell
                // live in outer/shared state (e.g. a global hash/vector); storing
                // newly allocated objects into them escapes!
                if (instr.ops[1] >= local_count || !slot_is_local_cell[instr.ops[1]]) {
                    set_tier(instr.ops[0], EscapeTier::Escape);
                }
                break;
            case IrOp::Capture:
            case IrOp::CaptureRef:
                // Capture(closure, env_idx, var) — Issue #740: linear captures
                // always escape to heap; otherwise escape propagates from closure -> var.
                if (instr.linear_state != 0) {
                    set_tier(instr.ops[0], EscapeTier::Escape);
                    set_tier(instr.ops[2], EscapeTier::Escape);
                }
                break;
            case IrOp::Call: {
                // Call(callee, arg_base, arg_count, result)
                const std::uint32_t callee = instr.ops[0];
                const std::uint32_t arg_base = instr.ops[1];
                const std::uint32_t arg_count_c = instr.ops[2];
                const std::string_view pname = callee_prim_name(callee);
                if (!pname.empty()) {
                    if (pname == "json-parse" || pname == "json-stringify" || pname == "format") {
                        has_allocs = true;
                    }
                    if (is_fiber_local_safe_prim_name(pname)) {
                        // Safe primitive: args do NOT escape globally!
                        // Container-mutating safe prims are not in the list above
                        // (hash-set! uses IROpcode::HashSet; set-car!/set-cdr! are excluded).
                        if (pname == "hash-set!") {
                            // If called via Call instead of HashSet, propagate arg0 -> arg1,arg2
                            // in backward pass; do not mark global effect.
                        }
                    } else {
                        has_global_or_concurrency_effect = true;
                        for (std::uint32_t idx = 0; idx < arg_count_c; ++idx)
                            set_tier(arg_base + idx, EscapeTier::Escape);
                    }
                    break;
                }
                if (const auto* sum = lookup_callee_summary(callee)) {
                    // Direct call to known local closure: callee itself does NOT escape!
                    if (sum->has_global_or_io_effect)
                        has_global_or_concurrency_effect = true;
                    if (sum->has_allocations)
                        has_allocs = true;
                    for (std::uint32_t idx = 0; idx < arg_count_c; ++idx) {
                        const bool escapes_in_callee =
                            (idx >= ::aura::scale::kBits64) ||
                            ((sum->param_escape_mask & (1ull << idx)) != 0);
                        if (escapes_in_callee) {
                            set_tier(arg_base + idx, EscapeTier::Escape);
                        } else if (sum->fiber_local_safe) {
                            // Passed into another function within this fiber -> FiberLocal
                            set_tier(arg_base + idx, EscapeTier::FiberLocal);
                        }
                    }
                    break;
                }
                // Unknown dynamic callee: conservative Escape for callee & all args.
                has_global_or_concurrency_effect = true;
                set_tier(callee, EscapeTier::Escape);
                for (std::uint32_t idx = 0; idx < arg_count_c; ++idx)
                    set_tier(arg_base + idx, EscapeTier::Escape);
                break;
            }
            case IrOp::Apply: {
                // Apply(closure, arg_count, result) — args at closure+1 .. closure+arg_count
                const std::uint32_t closure_slot = instr.ops[0];
                const std::uint32_t arg_count_a = instr.ops[1];
                if (const auto* sum = lookup_callee_summary(closure_slot)) {
                    // Internal-only local closure call: closure_slot does NOT escape!
                    if (sum->has_global_or_io_effect)
                        has_global_or_concurrency_effect = true;
                    if (sum->has_allocations)
                        has_allocs = true;
                    for (std::uint32_t idx = 0; idx < arg_count_a; ++idx) {
                        const bool escapes_in_callee =
                            (idx >= ::aura::scale::kBits64) ||
                            ((sum->param_escape_mask & (1ull << idx)) != 0);
                        if (escapes_in_callee)
                            set_tier(closure_slot + 1 + idx, EscapeTier::Escape);
                        else if (sum->fiber_local_safe)
                            set_tier(closure_slot + 1 + idx, EscapeTier::FiberLocal);
                    }
                    break;
                }
                has_global_or_concurrency_effect = true;
                set_tier(closure_slot, EscapeTier::Escape);
                for (std::uint32_t idx = 0; idx < arg_count_a; ++idx)
                    set_tier(closure_slot + 1 + idx, EscapeTier::Escape);
                break;
            }
            case IrOp::PrimCall: {
                // PrimCall(prim_id, arg_base, arg_count, result)
                const std::uint32_t prim_id = instr.ops[0];
                const std::uint32_t arg_base = instr.ops[1];
                const std::uint32_t arg_count_p = instr.ops[2];
                if (is_non_escaping_prim(prim_id) || is_propagating_prim(prim_id) ||
                    static_cast<IrPrim>(prim_id) == IrPrim::VectorSet) {
                    // Handled precisely in backward propagation (no spurious escape).
                } else {
                    // Conservative Escape for Error, Apply, Import, Raise, unknown prims.
                    has_global_or_concurrency_effect = true;
                    for (std::uint32_t idx = 0; idx < arg_count_p; ++idx)
                        set_tier(arg_base + idx, EscapeTier::Escape);
                }
                break;
            }
            case IrOp::HashSet:
                // HashSet(result, hash, keyval_pair):
                // If hash came from a global/arg/escaped slot, backward propagation
                // will propagate hash's tier to keyval_pair. If hash is local (NoEscape),
                // keyval_pair stays NoEscape too!
                if (instr.ops[1] >= local_count)
                    set_tier(instr.ops[2], EscapeTier::Escape);
                break;
            case IrOp::TopCellLoad:
                // Values loaded from globals live in the shared heap.
            case IrOp::Arg:
                // Parameters may be shared-heap containers. Marking the slot
                // Escape does not mark a local allocation unless it is stored
                // into that container.
                set_tier(instr.ops[0], EscapeTier::Escape);
                break;
            default:
                break;
        }
    });
    // Pass 2: fixed-point backward & container-content propagation.
    // `content_escape[slot]` tracks whether elements extracted from container
    // `slot` (via Car/Cdr/HashRef/VectorRef/CellGet) escape, so returning
    // (car (cons inner 3)) keeps the outer pair NoEscape while soundly marking
    // `inner` as Escape!
    std::vector<std::uint8_t> content_escape(local_count, tier_to_byte(EscapeTier::NoEscape));
    auto set_content_tier = [&](std::uint32_t slot, EscapeTier tier) -> bool {
        if (slot >= local_count)
            return false;
        const std::uint8_t prev = content_escape[slot];
        const std::uint8_t next = join_tier_byte(prev, tier_to_byte(tier));
        if (next != prev) {
            content_escape[slot] = next;
            return true;
        }
        return false;
    };
    bool changed = true;
    int iter_guard = 0;
    while (changed && iter_guard < ::aura::scale::kBits64) {
        changed = false;
        ++iter_guard;
        for_each_instr([&](const InstrView& instr) {
            const auto ir_op = static_cast<IrOp>(instr.opcode);
            const auto prop = [&](std::uint32_t from_slot, std::uint32_t to_slot) {
                if (from_slot >= local_count || to_slot >= local_count)
                    return;
                const EscapeTier src_t = tier_from_byte(escape_map[from_slot]);
                if (src_t != EscapeTier::NoEscape) {
                    if (set_tier(to_slot, src_t))
                        changed = true;
                }
            };
            const auto prop_content = [&](std::uint32_t from_slot, std::uint32_t to_container) {
                if (from_slot >= local_count || to_container >= local_count)
                    return;
                const EscapeTier src_t = tier_from_byte(escape_map[from_slot]);
                if (src_t != EscapeTier::NoEscape) {
                    if (set_content_tier(to_container, src_t))
                        changed = true;
                }
                const EscapeTier src_ct = tier_from_byte(content_escape[from_slot]);
                if (src_ct != EscapeTier::NoEscape) {
                    if (set_content_tier(to_container, src_ct))
                        changed = true;
                }
            };
            const auto container_out_tier = [&](std::uint32_t container_slot) -> EscapeTier {
                if (container_slot >= local_count)
                    return EscapeTier::Escape;
                return join_tier(tier_from_byte(escape_map[container_slot]),
                                 tier_from_byte(content_escape[container_slot]));
            };
            switch (ir_op) {
                case IrOp::Local:
                case IrOp::CastOp:
                case IrOp::MoveOp:
                case IrOp::BorrowOp:
                case IrOp::MutBorrowOp:
                case IrOp::LinearWrap:
                case IrOp::RefCountOp:
                case IrOp::GuardShape:
                    prop(instr.ops[0], instr.ops[1]);
                    if (instr.ops[0] < local_count && !slot_is_scalar[instr.ops[0]])
                        prop(instr.ops[1], instr.ops[0]);
                    if (instr.ops[0] < local_count && instr.ops[1] < local_count) {
                        const EscapeTier content_tier =
                            tier_from_byte(content_escape[instr.ops[0]]);
                        if (content_tier != EscapeTier::NoEscape &&
                            set_content_tier(instr.ops[1], content_tier))
                            changed = true;
                    }
                    break;
                case IrOp::MakePair: {
                    // If pair OR its extracted fields escape at tier T, car & cdr escape at T.
                    const EscapeTier content_tier = container_out_tier(instr.ops[0]);
                    if (content_tier != EscapeTier::NoEscape) {
                        if (set_tier(instr.ops[1], content_tier))
                            changed = true;
                        if (set_tier(instr.ops[2], content_tier))
                            changed = true;
                    }
                    break;
                }
                case IrOp::Car:
                case IrOp::Cdr:
                case IrOp::HashRef:
                    // Reading a field does not make the container escape. If the
                    // extracted value escapes, the container's contents escape.
                    // A container that is already Escape (global or arg) yields
                    // a shared-state value.
                    prop_content(instr.ops[0], instr.ops[1]);
                    if (instr.ops[1] < local_count &&
                        tier_from_byte(escape_map[instr.ops[1]]) == EscapeTier::Escape &&
                        instr.ops[0] < local_count && !slot_is_scalar[instr.ops[0]]) {
                        if (set_tier(instr.ops[0], EscapeTier::Escape))
                            changed = true;
                    }
                    break;
                case IrOp::HashSet: {
                    // Storing keyval_pair (ops[2]) into hash (ops[1]):
                    // if hash or result or its contents escape at tier T, keyval_pair escapes at T.
                    prop(instr.ops[0], instr.ops[1]);
                    const EscapeTier hash_tier = join_tier(container_out_tier(instr.ops[1]),
                                                           container_out_tier(instr.ops[0]));
                    if (hash_tier != EscapeTier::NoEscape) {
                        if (set_tier(instr.ops[2], hash_tier))
                            changed = true;
                        if (hash_tier == EscapeTier::Escape)
                            has_global_or_concurrency_effect = true;
                    }
                    break;
                }
                case IrOp::Capture:
                case IrOp::CaptureRef:
                    // Storing var (ops[2]) into closure (ops[0]):
                    // if closure escapes at tier T, var escapes at tier T.
                    prop(instr.ops[0], instr.ops[2]);
                    break;
                case IrOp::CellGet:
                    // Extracting value from cell: if result escapes, cell's stored values escape.
                    prop_content(instr.ops[0], instr.ops[1]);
                    if (instr.ops[1] < local_count && instr.ops[0] < local_count) {
                        if (!slot_is_local_cell[instr.ops[1]]) {
                            if (set_tier(instr.ops[0], EscapeTier::Escape))
                                changed = true;
                        } else if (!slot_is_scalar[instr.ops[0]]) {
                            // Propagate container escape forward to alias loads from the same
                            // local cell so vector-set!/hash-set! on an alias sees the escape.
                            const EscapeTier cell_tier = container_out_tier(instr.ops[1]);
                            if (cell_tier != EscapeTier::NoEscape &&
                                set_tier(instr.ops[0], cell_tier))
                                changed = true;
                        }
                    }
                    break;
                case IrOp::CellSet: {
                    // Storing val (ops[1]) into cell (ops[0]):
                    const EscapeTier content_tier = container_out_tier(instr.ops[0]);
                    if (content_tier != EscapeTier::NoEscape &&
                        set_tier(instr.ops[1], content_tier))
                        changed = true;
                    break;
                }
                case IrOp::PrimCall: {
                    const std::uint32_t prim_id = instr.ops[0];
                    const std::uint32_t arg_base = instr.ops[1];
                    const std::uint32_t arg_count_p = instr.ops[2];
                    const std::uint32_t res = instr.ops[3];
                    if (static_cast<IrPrim>(prim_id) == IrPrim::VectorSet && arg_count_p >= 3) {
                        const EscapeTier vector_tier = container_out_tier(arg_base);
                        if (vector_tier != EscapeTier::NoEscape) {
                            if (set_tier(arg_base + 2, vector_tier))
                                changed = true;
                            if (vector_tier == EscapeTier::Escape)
                                has_global_or_concurrency_effect = true;
                        }
                    } else if ((static_cast<IrPrim>(prim_id) == IrPrim::VectorRef ||
                                static_cast<IrPrim>(prim_id) == IrPrim::ListRef) &&
                               arg_count_p >= 1) {
                        prop_content(res, arg_base);
                        if (arg_base < local_count &&
                            tier_from_byte(escape_map[arg_base]) == EscapeTier::Escape &&
                            res < local_count && !slot_is_scalar[res]) {
                            if (set_tier(res, EscapeTier::Escape))
                                changed = true;
                        }
                    } else if (is_propagating_prim(prim_id)) {
                        const EscapeTier result_tier = container_out_tier(res);
                        if (result_tier != EscapeTier::NoEscape) {
                            for (std::uint32_t idx = 0; idx < arg_count_p; ++idx) {
                                if (set_tier(arg_base + idx, result_tier))
                                    changed = true;
                            }
                        }
                    }
                    break;
                }
                case IrOp::Call: {
                    // Propagate escape tiers for both safe primitives called via Call
                    // and known local closures.
                    const std::uint32_t callee = instr.ops[0];
                    const std::uint32_t arg_base = instr.ops[1];
                    const std::uint32_t arg_count_c = instr.ops[2];
                    const std::uint32_t res = instr.ops[3];
                    const std::string_view pname = callee_prim_name(callee);
                    if (!pname.empty()) {
                        if (pname == "hash-set!" && arg_count_c >= 3) {
                            prop(res, arg_base);
                            const EscapeTier hash_tier =
                                join_tier(container_out_tier(arg_base), container_out_tier(res));
                            if (hash_tier != EscapeTier::NoEscape) {
                                if (set_tier(arg_base + 1, hash_tier))
                                    changed = true;
                                if (set_tier(arg_base + 2, hash_tier))
                                    changed = true;
                                if (hash_tier == EscapeTier::Escape)
                                    has_global_or_concurrency_effect = true;
                            }
                        } else if (pname == "vector-set!" && arg_count_c >= 3) {
                            const EscapeTier vector_tier = container_out_tier(arg_base);
                            if (vector_tier != EscapeTier::NoEscape) {
                                if (set_tier(arg_base + 2, vector_tier))
                                    changed = true;
                                if (vector_tier == EscapeTier::Escape)
                                    has_global_or_concurrency_effect = true;
                            }
                        } else if (arg_count_c >= 1 &&
                                   (pname == "car" || pname == "cdr" || pname == "cadr" ||
                                    pname == "cddr" || pname == "caddr" || pname == "cadddr" ||
                                    pname == "hash-ref" || pname == "hash-keys" ||
                                    pname == "hash-values" || pname == "vector-ref" ||
                                    pname == "list-ref")) {
                            prop_content(res, arg_base);
                            if (arg_base < local_count &&
                                tier_from_byte(escape_map[arg_base]) == EscapeTier::Escape &&
                                res < local_count && !slot_is_scalar[res]) {
                                if (set_tier(res, EscapeTier::Escape))
                                    changed = true;
                            }
                        } else if (pname == "cons" || pname == "list" || pname == "append" ||
                                   pname == "reverse" || pname == "hash" || pname == "vector" ||
                                   pname == "make-vector") {
                            const EscapeTier result_tier = container_out_tier(res);
                            if (result_tier != EscapeTier::NoEscape) {
                                for (std::uint32_t idx = 0; idx < arg_count_c; ++idx) {
                                    if (set_tier(arg_base + idx, result_tier))
                                        changed = true;
                                }
                            }
                        }
                        break;
                    }
                    if (const auto* sum = lookup_callee_summary(callee)) {
                        for (std::uint32_t idx = 0;
                             idx < arg_count_c && idx < ::aura::scale::kBits64; ++idx) {
                            if ((sum->param_return_mask & (1ull << idx)) != 0)
                                prop(res, arg_base + idx);
                        }
                    }
                    break;
                }
                case IrOp::Apply: {
                    const std::uint32_t closure_slot = instr.ops[0];
                    const std::uint32_t arg_count_a = instr.ops[1];
                    const std::uint32_t res = instr.ops[2];
                    if (const auto* sum = lookup_callee_summary(closure_slot)) {
                        for (std::uint32_t idx = 0;
                             idx < arg_count_a && idx < ::aura::scale::kBits64; ++idx) {
                            if ((sum->param_return_mask & (1ull << idx)) != 0)
                                prop(res, closure_slot + 1 + idx);
                        }
                    }
                    break;
                }
                default:
                    break;
            }
        });
    }
    // Pass 3: classify FiberLocal allocations for fiber-local-safe functions
    // (heap-shaped allocations like strings/JSON/vectors that stay within the
    // fiber's request scope and do not escape globally, yet are not scalar-
    // replaceable stack pairs).
    const bool fn_fiber_local_safe = !has_global_or_concurrency_effect && return_is_always_scalar;
    if (fn_fiber_local_safe) {
        for_each_instr([&](const InstrView& instr) {
            const auto ir_op = static_cast<IrOp>(instr.opcode);
            if (ir_op == IrOp::PrimCall) {
                const std::uint32_t pid = instr.ops[0];
                const std::uint32_t res = instr.ops[3];
                if ((static_cast<IrPrim>(pid) == IrPrim::StringAppend ||
                     static_cast<IrPrim>(pid) == IrPrim::Substring ||
                     static_cast<IrPrim>(pid) == IrPrim::NumberToString ||
                     static_cast<IrPrim>(pid) == IrPrim::Vector ||
                     static_cast<IrPrim>(pid) == IrPrim::MakeVector ||
                     static_cast<IrPrim>(pid) == IrPrim::ListReverse) &&
                    res < local_count && is_no_escape(escape_map[res])) {
                    // Heap-sized string/vector temps inside a fiber-local-safe fn
                    // route to the fiber-private arena (FiberLocal).
                    escape_map[res] = tier_to_byte(EscapeTier::FiberLocal);
                }
            } else if (ir_op == IrOp::Call) {
                const std::string_view pname = callee_prim_name(instr.ops[0]);
                const std::uint32_t res = instr.ops[3];
                if ((pname == "json-parse" || pname == "json-stringify" || pname == "format") &&
                    res < local_count && is_no_escape(escape_map[res])) {
                    escape_map[res] = tier_to_byte(EscapeTier::FiberLocal);
                }
            }
        });
    }
    if (out_summary) {
        out_summary->func_id = func_id;
        out_summary->param_escape_mask = 0;
        out_summary->param_return_mask = return_arg_mask;
        for_each_instr([&](const InstrView& instr) {
            if (static_cast<IrOp>(instr.opcode) == IrOp::Arg &&
                instr.ops[1] < ::aura::scale::kBits64 && instr.ops[0] < local_count) {
                // Only mark param as escaping if it is written to a global/external
                // sink (not merely because we initialized Arg slots conservatively).
                // For simple inter-procedural summary: a param escapes if the function
                // has global/concurrency effects or returns it.
                if (has_global_or_concurrency_effect)
                    out_summary->param_escape_mask |= (1ull << instr.ops[1]);
            }
        });
        out_summary->return_alloc_escapes = !return_is_always_scalar;
        out_summary->has_global_or_io_effect = has_global_or_concurrency_effect;
        out_summary->has_allocations = has_allocs;
        out_summary->fiber_local_safe = fn_fiber_local_safe;
        out_summary->epoch = global_state().summary_epoch();
    }
}
} // namespace aura::escape
#endif // AURA_CORE_ESCAPE_ANALYSIS_HH
