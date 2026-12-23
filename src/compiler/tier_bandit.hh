#include "core/scale_constants.hh"
// tier_bandit.hh - Issue #6106 (I8): Pure C++26 online cost model / UCB Bandit
// tiered compilation router. Hot-path O(1) lookup, stats table < 50 KB.
#ifndef AURA_COMPILER_TIER_BANDIT_HH
#define AURA_COMPILER_TIER_BANDIT_HH

#include <array>
#include <chrono>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>

namespace aura::compiler::jit_cache {
class DiskCache;
}

namespace aura::compiler::tier_bandit {

enum class TierDecision : std::uint8_t {
    FastBaseline = 0,
    AsyncLlvmOffload = 1,
};

struct TierFeatures {
    std::uint32_t ir_ops = 0;          // IR instruction count (upper bound on compile cost)
    std::uint32_t loop_depth = 0;      // Max loop nesting depth
    std::uint32_t hist_calls = 0;      // Historical call count (hotness / #6037 Profile Seed)
    std::uint32_t last_compile_us = 0; // Historical LLVM compile time (microseconds)
    bool is_startup_once = false;      // Called once during module initialization
};

struct OnlineWeights {
    double call_gain = 1.0;   // Estimated execution time saved per call (us)
    double loop_boost = 0.5;  // Per-loop-depth execution gain multiplier
    double op_cost = 0.15;    // Estimated LLVM compile cost per IR op (us)
    double roi_margin = 1.25; // Required ROI safety margin
    double ucb_c = 0.35;      // UCB exploration coefficient
    std::uint64_t total_updates = 0;
};

[[nodiscard]] inline bool weights_valid(const OnlineWeights& weights) noexcept {
    if (!std::isfinite(weights.call_gain) || !std::isfinite(weights.loop_boost) ||
        !std::isfinite(weights.op_cost) || !std::isfinite(weights.roi_margin) ||
        !std::isfinite(weights.ucb_c)) {
        return false;
    }
    return weights.call_gain >= 0.05 && weights.call_gain <= 500.0 && weights.loop_boost >= 0.0 &&
           weights.loop_boost <= 16.0 && weights.op_cost >= 0.01 && weights.op_cost <= 100.0 &&
           weights.roi_margin >= 0.5 && weights.roi_margin <= 10.0 && weights.ucb_c >= 0.0 &&
           weights.ucb_c <= 5.0;
}

// Pure O(1) hot-path cost model decision function.
[[nodiscard]] inline TierDecision decide_tier(const TierFeatures& features,
                                              const OnlineWeights& weights) noexcept {
    if (features.is_startup_once && features.loop_depth == 0)
        return TierDecision::FastBaseline;
    const double expected_exec_gain_us =
        weights.call_gain * static_cast<double>(features.hist_calls) *
        (1.0 + weights.loop_boost * static_cast<double>(features.loop_depth));
    const double est_compile_cost_us = features.last_compile_us > 0
                                           ? static_cast<double>(features.last_compile_us)
                                           : weights.op_cost * static_cast<double>(features.ir_ops);
    if (expected_exec_gain_us > est_compile_cost_us * weights.roi_margin)
        return TierDecision::AsyncLlvmOffload;
    return TierDecision::FastBaseline;
}

struct BanditStats {
    std::uint64_t decisions = 0;
    std::uint64_t offload_decisions = 0;
    std::uint64_t baseline_decisions = 0;
    std::uint64_t startup_once_skipped = 0;
    std::uint64_t ucb_explorations = 0;
    std::uint64_t fallback_decisions = 0;
    std::uint64_t drift_fallbacks = 0;
    std::uint64_t reward_updates = 0;
    std::uint64_t anti_thrash_holds = 0;
    std::uint64_t hot_overrides = 0;
    std::uint64_t table_bytes = 0;
    double cumulative_est_gain_us = 0.0;
    double cumulative_reward_us = 0.0;
};

struct RouteOutcome {
    TierDecision decision = TierDecision::FastBaseline;
    bool used_fallback = false;
    bool explored_ucb = false;
    bool startup_skipped = false;
    double expected_gain_us = 0.0;
    double est_compile_cost_us = 0.0;
};

inline constexpr std::uint64_t kBanditWeightsSeedKey = 0x6106b4ad17000001ull;
inline constexpr std::size_t kBanditTableSlots = 512;
inline constexpr std::uint32_t kHotOverrideCalls = 512;
inline constexpr std::uint32_t kAntiThrashCooldown = 4;

// Compact fixed-size O(1) direct-mapped UCB Bandit router (< 50 KB total).
class TierBanditRouter {
public:
    struct Slot {
        std::uint64_t fn_key = 0;
        std::uint32_t last_compile_us = 0;
        std::uint32_t offload_pulls = 0;
        std::uint32_t baseline_pulls = 0;
        std::uint32_t consecutive_flips = 0;
        double offload_reward_sum = 0.0;
        double baseline_reward_sum = 0.0;
        std::uint32_t cooldown_remaining = 0;
        std::uint8_t last_decision = 0;
        std::uint8_t occupied = 0;
        std::uint16_t pad = 0;
    };
    using SlotTable = std::array<Slot, kBanditTableSlots>;
    static_assert(sizeof(SlotTable) <
                      std::size_t{::aura::scale::kFifty} * std::size_t{::aura::scale::kOneK},
                  "TierBanditRouter stats table must stay strictly below 50 KB");

    TierBanditRouter() = default;
    ~TierBanditRouter() = default;
    TierBanditRouter(const TierBanditRouter&) = delete;
    TierBanditRouter& operator=(const TierBanditRouter&) = delete;

    // Decide whether to stay on FastBaseline or offload to LLVM.
    // fallback_promote is the #6029 deterministic threshold decision used when
    // AURA_TIER_BANDIT=0 or weight drift triggers a safety fallback.
    [[nodiscard]] RouteOutcome route(std::uint64_t fn_key, TierFeatures features,
                                     bool fallback_promote) noexcept;

    // Online weight and UCB arm update from observed execution savings and
    // actual compile duration: reward = actual_saved_us - actual_compile_us.
    void observe_outcome(std::uint64_t fn_key, TierDecision decision, const TierFeatures& features,
                         double actual_saved_us, double actual_compile_us) noexcept;

    // Lightweight hook called by background compile workers to record compile
    // latency for future cost estimates.
    void note_compile_time(std::uint64_t fn_key, std::chrono::microseconds compile_time) noexcept;

    [[nodiscard]] std::uint32_t lookup_last_compile_us(std::uint64_t fn_key) const noexcept;
    [[nodiscard]] OnlineWeights weights() const noexcept;
    void set_weights_for_test(const OnlineWeights& weights) noexcept;
    [[nodiscard]] BanditStats stats() const noexcept;
    [[nodiscard]] std::size_t table_bytes() const noexcept { return sizeof(SlotTable); }
    void reset() noexcept;

    bool save_weights_to_cache(jit_cache::DiskCache& cache) const;
    bool load_weights_from_cache(jit_cache::DiskCache& cache);

private:
    static std::size_t slot_index(std::uint64_t fn_key) noexcept {
        std::uint64_t mixed = fn_key ^ (fn_key >> 33u);
        mixed *= 0xff51afd7ed558ccdull;
        mixed ^= (mixed >> 33u);
        return static_cast<std::size_t>(mixed & (kBanditTableSlots - 1u));
    }

    mutable std::mutex mu_;
    SlotTable slots_{};
    OnlineWeights weights_{};
    BanditStats stats_{};
    std::uint64_t total_pulls_ = 0;
    std::uint32_t bad_reward_streak_ = 0;
};

[[nodiscard]] bool bandit_enabled() noexcept;
[[nodiscard]] std::string serialize_weights(const OnlineWeights& weights);
[[nodiscard]] bool deserialize_weights(std::string_view text, OnlineWeights& out) noexcept;
TierBanditRouter& global_router() noexcept;

} // namespace aura::compiler::tier_bandit

#endif // AURA_COMPILER_TIER_BANDIT_HH
