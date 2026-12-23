#include "core/scale_constants.hh"
// adaptive_jit.hh - Issue #6027 (adaptive compilation P3): compiled units and
// reverse dependency graph. Also hosts the shared adaptive runtime state used
// by later epic phases (P4 queue, P5 policy, P9 storm policy, P10 budget,
// P11 observability, P12 disk cache).
#ifndef AURA_COMPILER_ADAPTIVE_JIT_HH
#define AURA_COMPILER_ADAPTIVE_JIT_HH

#include "compiler/hotness.hh"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace aura::compiler::adaptive {

using UnitId = std::uint32_t;
inline constexpr UnitId kInvalidUnit = 0xffffffffu;

enum class UnitState : std::uint8_t {
    Queued = 0,
    Compiling = 1,
    Live = 2,
    Invalidated = 3,
    Retired = 4,
    Blacklisted = 5,
};

enum class InvalidateReason : std::uint8_t {
    None = 0,
    Rebind = 1,
    SetCode = 2,
    Rollback = 3,
    Shape = 4,
    Layout = 5,
    Deopt = 6,
    Storm = 7,
    Evict = 8,
    Torn = 9,
    Manual = 10,
};

const char* state_name(UnitState state) noexcept;
const char* invalidate_reason_name(InvalidateReason reason) noexcept;

// P3 UnitKey: source identity + define symbol + source node + body id, plus
// tier and specialization hash so tier1/tier2 are distinct units.
struct UnitKey {
    std::uint64_t source_id = 0;
    std::uint64_t spec_hash = 0;
    std::uint32_t define_sym = kInvalidUnit;
    std::uint32_t source_node = kInvalidUnit;
    std::uint32_t body_id = kInvalidUnit;
    std::uint8_t tier = 1;
    std::array<std::uint8_t, 3> reserved{};
};

inline bool operator==(const UnitKey& lhs, const UnitKey& rhs) noexcept {
    return std::tie(lhs.source_id, lhs.spec_hash, lhs.define_sym, lhs.source_node, lhs.body_id,
                    lhs.tier, lhs.reserved) == std::tie(rhs.source_id, rhs.spec_hash,
                                                        rhs.define_sym, rhs.source_node,
                                                        rhs.body_id, rhs.tier, rhs.reserved);
}

inline auto operator<=>(const UnitKey& lhs, const UnitKey& rhs) noexcept {
    return std::tie(lhs.source_id, lhs.spec_hash, lhs.define_sym, lhs.source_node, lhs.body_id,
                    lhs.tier, lhs.reserved) <=> std::tie(rhs.source_id, rhs.spec_hash,
                                                         rhs.define_sym, rhs.source_node,
                                                         rhs.body_id, rhs.tier, rhs.reserved);
}

struct UnitKeyHash {
    std::size_t operator()(const UnitKey& key) const noexcept {
        std::uint64_t hash = key.source_id * 0x9e3779b97f4a7c15ull;
        hash += key.spec_hash * 0xbf58476d1ce4e5b9ull;
        hash += (static_cast<std::uint64_t>(key.define_sym) << 32u) |
                static_cast<std::uint64_t>(key.source_node);
        hash +=
            (static_cast<std::uint64_t>(key.body_id) << 8u) | static_cast<std::uint64_t>(key.tier);
        return static_cast<std::size_t>(hash);
    }
};

// Dependency key encoding (one 64-bit word keeps the graph compact):
// kind 0 = DefineVersion atomic pointer, 1 = shape id, 2 = layout id,
// 3 = global-constant id.
inline constexpr std::uint64_t kDepKindShift = 62;
inline constexpr std::uint64_t kDepPayloadMask = 0x3fffffffffffffffull;

inline std::uint64_t dep_define_key(const std::atomic<std::uint64_t>* cell) noexcept {
    return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(cell)) & kDepPayloadMask;
}
inline std::uint64_t dep_shape_key(std::uint64_t dep_id) noexcept {
    return (1ull << kDepKindShift) | (dep_id & kDepPayloadMask);
}
inline std::uint64_t dep_layout_key(std::uint64_t dep_id) noexcept {
    return (2ull << kDepKindShift) | (dep_id & kDepPayloadMask);
}
inline std::uint64_t dep_global_key(std::uint64_t dep_id) noexcept {
    return (3ull << kDepKindShift) | (dep_id & kDepPayloadMask);
}
inline bool dep_is_define(std::uint64_t key) noexcept {
    return (key >> kDepKindShift) == 0;
}

struct DepSpec {
    std::uint64_t key = 0;
    std::uint64_t version = 0;
};

struct PublishSpec {
    UnitId unit_id = kInvalidUnit;
    std::uint64_t code_ptr = 0;
    std::vector<DepSpec> deps;
    std::uint64_t profile_hash = 0;
    std::uint64_t ast_hash = 0;
    std::uint32_t code_bytes = 0;
    std::uint32_t data_bytes = 0;
};

struct DepView {
    std::uint64_t key = 0;
    std::uint64_t version = 0;
};

struct UnitSnapshot {
    UnitId id = kInvalidUnit;
    UnitKey key;
    UnitState state = UnitState::Queued;
    std::uint8_t tier = 1;
    std::uint64_t code_ptr = 0;
    std::uint64_t last_used = 0;
    std::uint64_t profile_hash = 0;
    std::uint64_t ast_hash = 0;
    std::uint32_t code_bytes = 0;
    std::uint32_t data_bytes = 0;
    std::uint32_t heat = 0;
    std::uint32_t invalidations = 0;
    InvalidateReason last_reason = InvalidateReason::None;
    std::vector<DepView> deps;
};

struct UnitStats {
    std::uint64_t units = 0;
    std::uint64_t live = 0;
    std::uint64_t queued = 0;
    std::uint64_t compiling = 0;
    std::uint64_t invalidated = 0;
    std::uint64_t retired = 0;
    std::uint64_t blacklisted = 0;
    std::uint64_t published = 0;
    std::uint64_t publish_failed = 0;
    std::uint64_t publish_torn = 0;
    std::uint64_t invalidations = 0;
    std::uint64_t evictions = 0;
    std::uint64_t dropped_stale = 0;
    std::uint64_t compile_attempts = 0;
    std::uint64_t compile_failures = 0;
    std::uint64_t code_bytes = 0;
    std::uint64_t data_bytes = 0;
    std::uint64_t code_budget_bytes = 0;
    std::uint64_t graph_memory_bytes = 0;
};

class UnitGraph {
public:
    UnitGraph() = default;
    ~UnitGraph() = default;
    UnitGraph(const UnitGraph&) = delete;
    UnitGraph& operator=(const UnitGraph&) = delete;

    // Issue #6027: stable UnitId for key, creating a Queued unit if absent.
    UnitId intern(const UnitKey& key);
    [[nodiscard]] UnitId find(const UnitKey& key) const;

    // Publish compiled code. Validates DefineVersion dependencies against the
    // current words; a moved version fails closed (publish_torn++). The test
    // hook runs before validation to model a rebind between snapshot/publish.
    bool publish(const PublishSpec& spec);
    bool publish_new(const UnitKey& key, PublishSpec spec);

    void set_state(UnitId unit_id, UnitState state);
    void note_heat(UnitId unit_id, std::uint32_t delta = 1) noexcept;
    void note_compile_attempt(bool success) noexcept;
    void note_dropped_stale() noexcept;
    void retire(UnitId unit_id, InvalidateReason reason = InvalidateReason::Manual);

    // Invalidate all units that declared a dependency on dep_key. Returns the
    // number of units transitioned to Invalidated.
    std::size_t invalidate_dep(std::uint64_t dep_key, InvalidateReason reason);
    std::size_t invalidate_define_cell(const std::atomic<std::uint64_t>* cell,
                                       InvalidateReason reason);
    std::size_t invalidate_define_name(std::string_view name, InvalidateReason reason);

    [[nodiscard]] UnitSnapshot snapshot(UnitId unit_id) const;
    [[nodiscard]] std::vector<UnitSnapshot> snapshot_all(std::size_t max_units) const;
    [[nodiscard]] std::string
    render_units(std::size_t max_units = ::aura::scale::kTwoHundredFiftySix) const;
    [[nodiscard]] UnitStats stats() const;
    [[nodiscard]] std::size_t memory_bytes() const noexcept;
    [[nodiscard]] bool code_budget_exceeded() const noexcept;
    void set_code_budget_for_test(std::uint64_t bytes) noexcept;
    // Issue #6034: evict the coldest live unit; frees its bytes from stats.
    bool evict_coldest(UnitId* evicted = nullptr) noexcept;

    // P3 publish-torn test hook: runs inside publish() before dependency
    // validation. Production leaves it empty.
    void set_publish_hook_for_test(std::function<void()> hook);
    void clear_for_test();

private:
    class Unit {
    public:
        explicit Unit(const UnitKey& key_in)
            : key(key_in) {}
        Unit(const Unit&) = delete;
        Unit& operator=(const Unit&) = delete;
        ~Unit() = default;

    private:
        friend class UnitGraph;
        UnitKey key;                                 // 32
        std::atomic<std::uint64_t> code_ptr{0};      // 8
        std::atomic<std::uint64_t> last_used{0};     // 8
        std::uint64_t profile_hash = 0;              // 8
        std::uint64_t ast_hash = 0;                  // 8
        std::uint32_t deps_begin = 0;                // 4
        std::uint32_t deps_count = 0;                // 4
        std::uint32_t code_bytes = 0;                // 4
        std::uint32_t data_bytes = 0;                // 4
        std::atomic<std::uint32_t> heat{0};          // 4
        std::atomic<std::uint32_t> invalidations{0}; // 4
        std::atomic<std::uint8_t> state{static_cast<std::uint8_t>(UnitState::Queued)};
        std::atomic<std::uint8_t> last_reason{static_cast<std::uint8_t>(InvalidateReason::None)};
        std::uint16_t pad = 0;
    };
    struct Edge {
        std::uint64_t dep_key = 0;
        std::uint64_t version = 0;
        UnitId unit = kInvalidUnit;
        std::uint32_t next = 0xffffffffu;
    };
    mutable std::mutex mu_;
    std::deque<Unit> units_;
    std::unordered_map<UnitKey, UnitId, UnitKeyHash> index_;
    std::vector<Edge> edges_;
    std::unordered_map<std::uint64_t, std::uint32_t> dep_head_;
    std::vector<DepSpec> dep_store_;
    std::uint64_t next_tick_ = 0;
    std::uint64_t code_budget_bytes_ = 0;
    std::uint64_t published_ = 0;
    std::uint64_t publish_failed_ = 0;
    std::uint64_t publish_torn_ = 0;
    std::uint64_t invalidations_ = 0;
    std::uint64_t evictions_ = 0;
    std::uint64_t dropped_stale_ = 0;
    std::uint64_t compile_attempts_ = 0;
    std::uint64_t compile_failures_ = 0;
    std::function<void()> publish_hook_;
};

UnitGraph& units();

// P4: background compile queue backed by the offload pool (Compile class).
// The scheduler thread never waits on a compile; worker threads each hold a
// private AuraJIT context. AURA_TIER_JIT_SYNC=1 keeps the explicit drain hook.
struct CompileQueueStats {
    std::uint64_t submitted = 0;
    std::uint64_t completed = 0;
    std::uint64_t failed = 0;
    std::uint64_t rejected = 0;
    std::uint32_t max_queue_depth = 0;
    std::uint32_t worker_threads = 0;
    std::uint32_t worker_threads_used = 0;
    std::uint64_t max_scheduler_enqueue_ns = 0;
};

class CompileQueue {
public:
    CompileQueue();
    ~CompileQueue();
    CompileQueue(const CompileQueue&) = delete;
    CompileQueue& operator=(const CompileQueue&) = delete;

    // Enqueue a compile task; returns false when the queue is saturated or
    // shutting down. Never blocks on compilation.
    bool submit(std::function<void()> task, int priority = 0) noexcept;
    [[nodiscard]] std::size_t queued() const noexcept;
    void wait_idle();
    [[nodiscard]] CompileQueueStats stats() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

CompileQueue& compile_queue();

// Issue #6033: unified per-UnitKey deopt storm protection (sliding window +
// exponential backoff). Failures are counted separately from rebind churn.
struct StormDecision {
    bool allow = true;
    std::uint32_t recent_failures = 0;
    std::uint64_t retry_after_ms = 0;
};
void storm_note_guard_failure(const UnitKey& key, std::uint64_t now_ms) noexcept;
void storm_note_rebind(const UnitKey& key, std::uint64_t now_ms) noexcept;
void storm_note_compile_ok(const UnitKey& key) noexcept;
[[nodiscard]] StormDecision storm_check(const UnitKey& key, std::uint64_t now_ms) noexcept;
void storm_reset_for_test() noexcept;

// Issue #6034: unified native code byte budget (default min(2% RAM, 256 MB)).
[[nodiscard]] std::uint64_t code_budget_limit() noexcept;
[[nodiscard]] std::uint64_t code_budget_used() noexcept;
[[nodiscard]] bool code_budget_admit(std::uint64_t bytes) noexcept;
[[nodiscard]] bool code_budget_evict_one(std::uint64_t* freed_bytes = nullptr) noexcept;
void set_code_budget_for_test(std::uint64_t bytes) noexcept;

// Issue #6035: runtime switch, structured trace, aggregated stats.
[[nodiscard]] bool adaptive_enabled() noexcept;
[[nodiscard]] bool trace_enabled() noexcept;
void trace_event(std::string_view event, std::string_view detail) noexcept;
[[nodiscard]] std::vector<std::string> trace_recent(std::size_t max_events) noexcept;
void trace_reset_for_test() noexcept;
[[nodiscard]] std::uint64_t adaptive_now_ms() noexcept;

struct AdaptiveStats {
    std::uint64_t units_total = 0;
    std::uint64_t units_live = 0;
    std::uint64_t units_tier1 = 0;
    std::uint64_t units_tier2 = 0;
    std::uint64_t units_invalidated = 0;
    std::uint64_t compiles = 0;
    std::uint64_t compile_failures = 0;
    std::uint64_t dropped_stale = 0;
    std::uint64_t publish_torn = 0;
    std::uint64_t deopts = 0;
    std::uint64_t guard_failures = 0;
    std::uint64_t invalidations = 0;
    std::uint64_t evictions = 0;
    std::uint64_t storm_blacklist_events = 0;
    std::uint64_t storm_downgrades = 0;
    std::uint64_t code_bytes = 0;
    std::uint64_t code_budget = 0;
    std::uint64_t code_evictions = 0;
    std::uint64_t compile_queue_depth = 0;
    std::uint64_t compile_workers = 0;
    std::uint64_t compile_workers_used = 0;
    std::uint64_t compile_max_enqueue_ns = 0;
    std::uint64_t trace_events = 0;
    std::uint64_t disk_hits = 0;
    std::uint64_t disk_misses = 0;
    std::uint64_t disk_corrupt = 0;
};
[[nodiscard]] AdaptiveStats adaptive_stats() noexcept;
void note_disk_hit() noexcept;
void note_disk_miss() noexcept;
void note_disk_corrupt() noexcept;

// P3 integration helpers used by CompilerService and tier worker.
std::uint64_t define_version_of(const char* name) noexcept;
void invalidate_define_name(std::string_view name, InvalidateReason reason);

// Issue #6032: one entry point for AST/binding/shape changes. The caller
// supplies the changed define names and shape ids; the reverse graph finds
// every affected unit and flips its state without entering LLVM.
struct InvalidateChanges {
    std::vector<std::string_view> define_names;
    std::vector<std::uint64_t> shape_ids;
};
std::size_t invalidate_units_for(const InvalidateChanges& changes, InvalidateReason reason);

} // namespace aura::compiler::adaptive

#endif // AURA_COMPILER_ADAPTIVE_JIT_HH
