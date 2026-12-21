// dual_version_table.hh - Issue #6105 (I7): BEAM-style Current/Old dual-version
// atomic function table for runtime mutate:rebind fast path, in-flight call
// safety, #6032 precise invalidation, offload:* background re-specialization,
// and #6034 deferred old-version reclamation.
#ifndef AURA_COMPILER_DUAL_VERSION_TABLE_HH
#define AURA_COMPILER_DUAL_VERSION_TABLE_HH

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include "core/transparent_string_hash.hh"
#include <unordered_map>
#include <vector>

namespace aura::offload {
class OffloadPool;
}

namespace aura::compiler::rebind_rt {

// Callback invoked when a retired FunctionVersion is finally reclaimed after
// its in_flight count reaches zero (#6034 deferred reclamation).
using ReclaimCallback = void (*)(std::uint64_t version, std::uint64_t code_bytes,
                                 void* ctx) noexcept;

// Immutable descriptor for one published version of a rebound function.
struct FunctionVersion {
    std::uint64_t version = 0;
    std::uint64_t interface_hash = 0;
    std::uint64_t body_hash = 0;
    std::uint64_t value_bits = 0;
    std::uint64_t native_code_bytes = 0;
    std::atomic<std::uint64_t> in_flight{0};
    std::atomic<bool> retired{false};
    ReclaimCallback on_reclaim = nullptr;
    void* reclaim_ctx = nullptr;
};

struct PublishRequest {
    std::string name;
    std::uint64_t interface_hash = 0;
    std::uint64_t body_hash = 0;
    std::uint64_t value_bits = 0;
    std::uint64_t native_code_bytes = 0;
    bool interface_changed = false;
    bool trigger_background_respec = true;
    std::vector<std::string> callers;
    ReclaimCallback on_reclaim = nullptr;
    void* reclaim_ctx = nullptr;
};

struct PublishResult {
    std::uint64_t version = 0;
    std::uint64_t previous_version = 0;
    bool interface_changed = false;
    bool same_body_skipped = false;
    bool bg_respec_enqueued = false;
    std::size_t reclaimed_count = 0;
};

struct DualVersionStats {
    std::uint64_t publishes_total = 0;
    std::uint64_t early_cutoff_same_body_total = 0;
    std::uint64_t interface_unchanged_fast_path_total = 0;
    std::uint64_t interface_changed_cascade_total = 0;
    std::uint64_t active_slots = 0;
    std::uint64_t retired_pending = 0;
    std::uint64_t reclaimed_total = 0;
    std::uint64_t reclaimed_code_bytes = 0;
    std::uint64_t bg_respec_submitted = 0;
    std::uint64_t bg_respec_completed = 0;
    std::uint64_t bg_respec_dropped = 0;
    std::uint64_t in_flight_calls_total = 0;
    std::uint64_t in_flight_calls_peak = 0;
};

// Runtime switch: enabled by default (#5965 default = high performance).
// Set AURA_REBIND_FAST_PATH=0 to fall back for A/B comparison.
[[nodiscard]] bool fast_path_enabled() noexcept;

// BEAM-style Current/Old dual-version atomic function table.
class DualVersionTable {
public:
    // RAII guard pinning a FunctionVersion for the duration of an in-flight call.
    // Holds no mutex during execution; decrements in_flight on destruction.
    class CallGuard {
    public:
        CallGuard() = default;
        CallGuard(DualVersionTable* owner, std::shared_ptr<FunctionVersion> ver) noexcept;
        ~CallGuard();

        CallGuard(const CallGuard&) = delete;
        CallGuard& operator=(const CallGuard&) = delete;
        CallGuard(CallGuard&& other) noexcept;
        CallGuard& operator=(CallGuard&& other) noexcept;

        [[nodiscard]] bool valid() const noexcept { return ver_ != nullptr; }
        [[nodiscard]] const FunctionVersion* get() const noexcept { return ver_.get(); }
        [[nodiscard]] std::uint64_t version() const noexcept { return ver_ ? ver_->version : 0; }
        [[nodiscard]] std::uint64_t value_bits() const noexcept {
            return ver_ ? ver_->value_bits : 0;
        }
        void release() noexcept;

    private:
        DualVersionTable* owner_ = nullptr;
        std::shared_ptr<FunctionVersion> ver_;
    };

    DualVersionTable();
    ~DualVersionTable();

    DualVersionTable(const DualVersionTable&) = delete;
    DualVersionTable& operator=(const DualVersionTable&) = delete;
    DualVersionTable(DualVersionTable&&) = delete;
    DualVersionTable& operator=(DualVersionTable&&) = delete;

    // Process-wide singleton used by mutate:rebind.
    [[nodiscard]] static DualVersionTable& global();

    // Atomically publishes a new version for req.name:
    //  - current -> old; new -> current
    //  - prior old -> deferred retirement queue (#6034)
    //  - triggers #6032 precise invalidation and optional offload:* background
    //    re-specialization without blocking the caller on LLVM compilation.
    [[nodiscard]] PublishResult publish(const PublishRequest& req);

    // Records a same-body early-cutoff hit without bumping version.
    void note_same_body_cutoff() noexcept;

    // Acquires the current version for an in-flight call.
    [[nodiscard]] CallGuard enter_call(std::string_view name);

    // Inspects current/old versions for diagnostics and tests.
    [[nodiscard]] std::shared_ptr<const FunctionVersion>
    current_version(std::string_view name) const;
    [[nodiscard]] std::shared_ptr<const FunctionVersion> old_version(std::string_view name) const;

    // Checks whether a previously published normalized source matches (for
    // pre-parse early-cutoff).
    [[nodiscard]] bool matches_cached_body_hash(std::string_view name,
                                                std::uint64_t body_hash) const;

    // Reclaims all retired versions whose in_flight count has reached zero.
    std::size_t reclaim_retired();

    // Waits until all queued background re-specialization jobs finish (tests).
    void drain_background_for_test();

    // Clears all slots, retired entries, and counters (tests).
    void reset_for_test();

    [[nodiscard]] DualVersionStats stats() const noexcept;

private:
    struct Slot {
        mutable std::shared_mutex mtx;
        std::shared_ptr<FunctionVersion> current;
        std::shared_ptr<FunctionVersion> old;
        std::uint64_t next_version = 1;
    };

    struct BgRespecTask {
        std::string name;
        std::uint64_t version = 0;
        std::uint64_t interface_hash = 0;
        bool interface_changed = false;
        std::vector<std::string> callers;
    };

    std::shared_ptr<Slot> get_or_create_slot(std::string_view name);
    std::shared_ptr<Slot> find_slot(std::string_view name) const;
    void enqueue_retired(std::shared_ptr<FunctionVersion> ver);
    bool submit_background_respec(BgRespecTask task);
    void ensure_offload_pool();
    void note_call_enter() noexcept;
    void note_call_leave() noexcept;

    mutable std::shared_mutex slots_mtx_;
    std::unordered_map<std::string, std::shared_ptr<Slot>, aura::core::TransparentStringHash,
                       std::equal_to<>>
        slots_;

    mutable std::mutex retired_mtx_;
    std::vector<std::shared_ptr<FunctionVersion>> retired_;

    std::mutex pool_mtx_;
    std::unique_ptr<aura::offload::OffloadPool> pool_;
    std::atomic<std::uint64_t> bg_in_flight_{0};

    std::atomic<std::uint64_t> publishes_total_{0};
    std::atomic<std::uint64_t> early_cutoff_same_body_total_{0};
    std::atomic<std::uint64_t> interface_unchanged_fast_path_total_{0};
    std::atomic<std::uint64_t> interface_changed_cascade_total_{0};
    std::atomic<std::uint64_t> reclaimed_total_{0};
    std::atomic<std::uint64_t> reclaimed_code_bytes_{0};
    std::atomic<std::uint64_t> bg_respec_submitted_{0};
    std::atomic<std::uint64_t> bg_respec_completed_{0};
    std::atomic<std::uint64_t> bg_respec_dropped_{0};
    std::atomic<std::uint64_t> in_flight_calls_active_{0};
    std::atomic<std::uint64_t> in_flight_calls_total_{0};
    std::atomic<std::uint64_t> in_flight_calls_peak_{0};
};

} // namespace aura::compiler::rebind_rt

#endif // AURA_COMPILER_DUAL_VERSION_TABLE_HH
