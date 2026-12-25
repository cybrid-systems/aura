// hotness.hh — Issue #6025 (adaptive compilation P1): unified hotness counters.
//
// One counter table for every compilable unit (top-level define, named-let
// loop, closure body), keyed by the source unit (define symbol + source node
// + body id), not by a name string: anonymous closures and dotted calls are
// counted too. The table is bounded (bounded_lru.h), decays lazily on a global
// tick, and increments on the hot path with a relaxed atomic add.
//
// P1 only records counters; the tier-up policy (P5) consumes them later.

#ifndef AURA_COMPILER_HOTNESS_H
#define AURA_COMPILER_HOTNESS_H

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace aura::compiler::hotness {

inline constexpr std::uint32_t kInvalidId = 0xffffffffu;
inline constexpr std::size_t kDefaultCap = 2048;
inline constexpr std::uint64_t kDefaultGcPerTick = 256;

// Compilation-unit identity for hotness (the P3 UnitKey subset P1 needs).
// `source_id` is the owning AST/source identity (FlatAST name_res_uid) so
// units from different parses never share a row. `define_sym` is
// INVALID_SYM for anonymous lambdas / named-let loop bodies.
struct UnitKey {
    // NOLINTNEXTLINE(misc-non-private-member-variables-in-classes)
    std::uint64_t source_id = 0;
    // NOLINTNEXTLINE(misc-non-private-member-variables-in-classes)
    std::uint32_t define_sym = kInvalidId;
    // NOLINTNEXTLINE(misc-non-private-member-variables-in-classes)
    std::uint32_t source_node = kInvalidId;
    // NOLINTNEXTLINE(misc-non-private-member-variables-in-classes)
    std::uint32_t body_id = kInvalidId;

    [[nodiscard]] bool operator==(const UnitKey&) const noexcept = default;
};

struct UnitKeyHash {
    [[nodiscard]] std::size_t operator()(const UnitKey& key) const noexcept {
        std::uint64_t hash = (key.source_id + 0x9e3779b97f4a7c15ull) * 0xbf58476d1ce4e5b9ull;
        hash += (static_cast<std::uint64_t>(key.define_sym) + 0x94d049bb133111ebull) *
                0xd6e8feb86659fd93ull;
        hash += (static_cast<std::uint64_t>(key.source_node) + 0xa0761d6478bd642full) *
                0xe7037ed1a0b428dbull;
        hash += (static_cast<std::uint64_t>(key.body_id) + 0x8ebc6af09c88c6e3ull) *
                0x589965cc75374cc3ull;
        return static_cast<std::size_t>(hash);
    }
};

struct HotnessCounter {
    std::atomic<std::uint32_t> calls{0};
    std::atomic<std::uint32_t> backedges{0};
    // Decay epoch the counter has been shifted to (lazy decay state).
    std::atomic<std::uint64_t> epoch{0};
};

struct Stats {
    std::size_t table_size = 0;
    std::size_t table_cap = 0;
    std::uint64_t total_calls = 0;
    std::uint64_t total_backedges = 0;
    std::uint64_t decays = 0;
    std::uint64_t evictions = 0;
    std::uint64_t tick = 0;
    bool enabled = true;
};

// Lifecycle (#6202): per-top-level-define activation observation. Default off:
// no side table is allocated and the hot path pays one predictable flag test.
// Keyed by the define's (source_id, define_sym) so nested lambdas/loops do not
// create extra rows; the name is registered at define bind / lowering.
struct BindingObservation {
    std::string name;
    std::uint64_t source_id = 0;
    std::uint32_t define_sym = kInvalidId;
    std::uint64_t activations = 0;
    std::uint64_t hits_since_bind = 0;
    std::uint64_t last_hit_tick = 0;
    std::uint64_t last_hit_ms = 0;
    std::uint64_t bound_epoch = 0;
    std::uint64_t bound_ms = 0;
};

class HotnessTable {
public:
    HotnessTable();
    ~HotnessTable() = default;
    HotnessTable(const HotnessTable&) = delete;
    HotnessTable& operator=(const HotnessTable&) = delete;

    [[nodiscard]] bool enabled() const noexcept { return enabled_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::size_t cap() const noexcept { return cap_.load(std::memory_order_relaxed); }
    [[nodiscard]] bool lifecycle_enabled() const noexcept {
        return lifecycle_enabled_.load(std::memory_order_relaxed);
    }
    void set_lifecycle_enabled(bool enabled) noexcept {
        lifecycle_enabled_.store(enabled, std::memory_order_relaxed);
    }

    // Register/resolve a top-level define name (cold path: evaluation/lowering).
    void lifecycle_note_binding(std::uint64_t source_id, std::uint32_t define_sym,
                                std::string_view name, std::uint64_t epoch = 0);
    // A successful mutate:rebind resets hits-since-bind and records the epoch.
    void lifecycle_note_rebind(std::uint64_t source_id, std::uint32_t define_sym,
                               std::string_view name, std::uint64_t epoch);
    // Snapshot bounded rows, optionally filtered by define name.
    [[nodiscard]] std::vector<BindingObservation> lifecycle_snapshot(std::string_view filter = {});

    // Hot path: one relaxed fetch_add after a TLS cache hit. Returns the
    // post-increment count (saturating at UINT32_MAX).
    std::uint32_t record_call(const UnitKey& key, std::uint32_t delta = 1) noexcept;
    std::uint32_t record_backedge(const UnitKey& key, std::uint32_t delta = 1) noexcept;

    // Current count with lazy decay applied; 0 when the unit has no row.
    std::uint32_t calls_for(const UnitKey& key) noexcept;
    std::uint32_t backedges_for(const UnitKey& key) noexcept;

    // Advance the global decay tick (idle decay: one right shift per tick).
    void advance_tick(std::uint32_t ticks = 1) noexcept;
    // Called once per completed GC cycle; advances the tick every
    // AURA_HOTNESS_GC_TICKS cycles (default 256; 0 disables auto ticks).
    void note_gc_cycle() noexcept;

    [[nodiscard]] Stats snapshot() noexcept;

    // Test hooks.
    void reset_for_test() noexcept;
    void set_cap_for_test(std::size_t cap) noexcept;

private:
    struct Entry {
        std::shared_ptr<HotnessCounter> counter;
        std::uint64_t last_used = 0;
    };

    class BindingKey {
    public:
        constexpr BindingKey() noexcept = default;
        constexpr explicit BindingKey(std::pair<std::uint64_t, std::uint32_t> parts) noexcept
            : source_id_(parts.first)
            , define_sym_(parts.second) {}
        [[nodiscard]] constexpr std::uint64_t source_id() const noexcept { return source_id_; }
        [[nodiscard]] constexpr std::uint32_t define_sym() const noexcept { return define_sym_; }
        [[nodiscard]] bool operator==(const BindingKey&) const noexcept = default;

    private:
        std::uint64_t source_id_ = 0;
        std::uint32_t define_sym_ = kInvalidId;
    };

    struct BindingKeyHash {
        [[nodiscard]] std::size_t operator()(const BindingKey& key) const noexcept {
            std::uint64_t hash = (key.source_id() + 0x9e3779b97f4a7c15ull) * 0xbf58476d1ce4e5b9ull;
            hash += (static_cast<std::uint64_t>(key.define_sym()) + 0x94d049bb133111ebull) *
                    0xd6e8feb86659fd93ull;
            return static_cast<std::size_t>(hash);
        }
    };

    struct LifecycleCounter {
        // High 32 bits: total activations; low 32 bits: hits since bind.
        // One relaxed fetch_add keeps the enabled hot-path cost to one RMW.
        std::atomic<std::uint64_t> packed_counts{0};
        std::atomic<std::uint64_t> last_hit_tick{0};
        std::atomic<std::uint64_t> last_hit_ms{0};
        std::atomic<std::uint64_t> bound_epoch{0};
        std::atomic<std::uint64_t> bound_ms{0};
    };

    struct LifecycleEntry {
        std::shared_ptr<LifecycleCounter> counter;
        std::string name;
        std::uint64_t last_used = 0;
    };

    std::shared_ptr<HotnessCounter> lookup_or_create_(const UnitKey& key);
    std::shared_ptr<HotnessCounter> lookup_(const UnitKey& key) noexcept;
    void touch_(const UnitKey& key) noexcept;
    void decay_(HotnessCounter& counter, std::uint64_t target_tick) noexcept;
    std::uint32_t record_counter_(const UnitKey& key, bool backedge, std::uint32_t delta) noexcept;
    std::shared_ptr<LifecycleCounter> lifecycle_get_or_create_locked_(BindingKey key,
                                                                      std::uint64_t stamp);
    void lifecycle_touch_(const BindingKey& key) noexcept;
    void record_lifecycle_hit_(const UnitKey& key, std::uint32_t delta) noexcept;

    std::mutex mu_;
    std::unordered_map<UnitKey, Entry, UnitKeyHash> entries_;
    std::mutex lifecycle_mu_;
    std::unordered_map<BindingKey, LifecycleEntry, BindingKeyHash> lifecycle_entries_;
    std::atomic<std::uint64_t> lifecycle_clock_{0};
    std::atomic<std::uint64_t> lifecycle_gen_{1};
    std::atomic<std::uint64_t> lifecycle_evictions_{0};
    std::atomic<bool> lifecycle_enabled_{false};
    std::uint64_t clock_ = 0;
    std::atomic<std::uint64_t> gen_{1};
    std::atomic<std::uint64_t> tick_{0};
    std::atomic<std::uint64_t> gc_cycles_{0};
    std::atomic<std::uint64_t> decays_{0};
    std::atomic<std::uint64_t> evictions_{0};
    std::atomic<std::size_t> cap_{kDefaultCap};
    std::atomic<std::uint64_t> gc_per_tick_{kDefaultGcPerTick};
    std::atomic<bool> enabled_{true};
};

// One process-wide table (defined in hotness.cpp so module partitions share it).
HotnessTable& table() noexcept;

inline UnitKey make_key(std::uint64_t source_id, std::uint32_t define_sym,
                        std::uint32_t source_node, std::uint32_t body_id) noexcept {
    return UnitKey{source_id, define_sym, source_node, body_id};
}

inline bool enabled() noexcept {
    return table().enabled();
}

inline std::uint32_t record_call(const UnitKey& key) noexcept {
    return table().record_call(key);
}

inline std::uint32_t record_backedge(const UnitKey& key) noexcept {
    return table().record_backedge(key);
}

inline std::uint32_t calls_for(const UnitKey& key) noexcept {
    return table().calls_for(key);
}

inline void lifecycle_note_binding(std::uint64_t source_id, std::uint32_t define_sym,
                                   std::string_view name, std::uint64_t epoch = 0) {
    table().lifecycle_note_binding(source_id, define_sym, name, epoch);
}

inline void lifecycle_note_rebind(std::uint64_t source_id, std::uint32_t define_sym,
                                  std::string_view name, std::uint64_t epoch) {
    table().lifecycle_note_rebind(source_id, define_sym, name, epoch);
}

} // namespace aura::compiler::hotness

// JIT entry hooks (called from generated native code).
extern "C" void aura_hotness_record_call(std::uint64_t source_id, std::uint32_t define_sym,
                                         std::uint32_t source_node, std::uint32_t body_id) noexcept;
extern "C" void aura_hotness_record_backedge(std::uint64_t source_id, std::uint32_t define_sym,
                                             std::uint32_t source_node,
                                             std::uint32_t body_id) noexcept;
// Issue #6025: batched JIT back-edge updates (one native call per batch).
extern "C" void aura_hotness_record_backedge_delta(std::uint64_t source_id,
                                                   std::uint32_t define_sym,
                                                   std::uint32_t source_node, std::uint32_t body_id,
                                                   std::uint32_t delta) noexcept;

#endif // AURA_COMPILER_HOTNESS_H
