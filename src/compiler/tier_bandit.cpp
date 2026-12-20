// tier_bandit.cpp - Issue #6106 (I8): Pure C++26 online cost model / UCB Bandit
// tiered compilation router implementation.
#include "compiler/tier_bandit.hh"

#include "compiler/jit_disk_cache.hh"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <locale>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>

namespace aura::compiler::tier_bandit {

namespace {

    constexpr double kMinCallGain = 0.05;
    constexpr double kMaxCallGain = 500.0;
    constexpr double kMinLoopBoost = 0.0;
    constexpr double kMaxLoopBoost = 16.0;
    constexpr double kMinOpCost = 0.01;
    constexpr double kMaxOpCost = 100.0;
    constexpr double kMinRoiMargin = 0.5;
    constexpr double kMaxRoiMargin = 10.0;
    constexpr double kLearningRate = 0.04;
    constexpr std::uint32_t kDriftStreakLimit = 12;

    double clamp_value(double value, double min_val, double max_val) noexcept {
        if (!std::isfinite(value))
            return min_val;
        return std::clamp(value, min_val, max_val);
    }

    bool parse_double_field(std::string_view raw, double& out) noexcept {
        if (raw.empty())
            return false;
        double parsed = 0.0;
        const char* const begin = std::to_address(raw.begin());
        const char* const end = std::to_address(raw.end());
        const auto res = std::from_chars(begin, end, parsed);
        if (res.ec != std::errc{} || res.ptr != end || !std::isfinite(parsed))
            return false;
        out = parsed;
        return true;
    }

    bool parse_u64_field(std::string_view raw, std::uint64_t& out) noexcept {
        if (raw.empty())
            return false;
        std::uint64_t parsed = 0;
        const char* const begin = std::to_address(raw.begin());
        const char* const end = std::to_address(raw.end());
        const auto res = std::from_chars(begin, end, parsed);
        if (res.ec != std::errc{} || res.ptr != end)
            return false;
        out = parsed;
        return true;
    }

} // namespace

bool bandit_enabled() noexcept {
    const char* raw = std::getenv("AURA_TIER_BANDIT");
    if (raw == nullptr)
        return true;
    const std::string_view value(raw);
    if (value.empty())
        return true;
    return value != "0" && value != "false" && value != "off";
}

RouteOutcome TierBanditRouter::route(std::uint64_t fn_key, TierFeatures features,
                                     bool fallback_promote) noexcept {
    std::scoped_lock const lock(mu_);
    RouteOutcome out;
    ++stats_.decisions;
    stats_.table_bytes = sizeof(SlotTable);

    auto& slot = slots_.at(slot_index(fn_key));
    if (slot.occupied == 0 || slot.fn_key != fn_key) {
        slot = Slot{};
        slot.fn_key = fn_key;
        slot.occupied = 1;
    }

    if (features.last_compile_us == 0 && slot.last_compile_us > 0)
        features.last_compile_us = slot.last_compile_us;

    if (!bandit_enabled()) {
        out.decision =
            fallback_promote ? TierDecision::AsyncLlvmOffload : TierDecision::FastBaseline;
        out.used_fallback = true;
        ++stats_.fallback_decisions;
        if (out.decision == TierDecision::AsyncLlvmOffload)
            ++stats_.offload_decisions;
        else
            ++stats_.baseline_decisions;
        return out;
    }

    // Drift / corruption guard: fall back cleanly to #6029 deterministic threshold.
    if (!weights_valid(weights_) || bad_reward_streak_ >= kDriftStreakLimit) {
        weights_ = OnlineWeights{};
        bad_reward_streak_ = 0;
        out.decision =
            fallback_promote ? TierDecision::AsyncLlvmOffload : TierDecision::FastBaseline;
        out.used_fallback = true;
        ++stats_.fallback_decisions;
        ++stats_.drift_fallbacks;
        if (out.decision == TierDecision::AsyncLlvmOffload)
            ++stats_.offload_decisions;
        else
            ++stats_.baseline_decisions;
        return out;
    }

    out.expected_gain_us = weights_.call_gain * static_cast<double>(features.hist_calls) *
                           (1.0 + weights_.loop_boost * static_cast<double>(features.loop_depth));
    out.est_compile_cost_us = features.last_compile_us > 0
                                  ? static_cast<double>(features.last_compile_us)
                                  : weights_.op_cost * static_cast<double>(features.ir_ops);

    // Hard startup-once filter: never waste LLVM compile on one-shot init code.
    if (features.is_startup_once && features.loop_depth == 0) {
        out.decision = TierDecision::FastBaseline;
        out.startup_skipped = true;
        ++stats_.startup_once_skipped;
        ++stats_.baseline_decisions;
        slot.last_decision = static_cast<std::uint8_t>(out.decision);
        return out;
    }

    // Steady-state hot function invariant: never trap clearly hot functions in baseline.
    if (features.hist_calls >= kHotOverrideCalls) {
        out.decision = TierDecision::AsyncLlvmOffload;
        ++stats_.hot_overrides;
        ++stats_.offload_decisions;
        stats_.cumulative_est_gain_us += out.expected_gain_us;
        slot.last_decision = static_cast<std::uint8_t>(out.decision);
        return out;
    }

    // Base cost-model decision.
    TierDecision chosen = decide_tier(features, weights_);

    // Anti-thrashing hysteresis: hold previous decision while cooldown is active.
    if (slot.cooldown_remaining > 0) {
        --slot.cooldown_remaining;
        chosen = static_cast<TierDecision>(slot.last_decision);
        ++stats_.anti_thrash_holds;
    } else if (weights_.ucb_c > 0.0 && total_pulls_ >= 2 && features.hist_calls >= 4) {
        // Light UCB exploration only for borderline non-startup functions to
        // avoid locking into a suboptimal tier.
        const double cost_scale = std::max(out.est_compile_cost_us, 1.0);
        const double ratio = out.expected_gain_us / cost_scale;
        const bool borderline =
            ratio >= (weights_.roi_margin * 0.5) && ratio <= (weights_.roi_margin * 2.0);
        if (borderline) {
            const double log_total = std::log(static_cast<double>(total_pulls_ + 1));
            struct ArmSample {
                double reward_sum;
                std::uint32_t pulls;
                double prior_mean;
            };
            const auto ucb_score = [&](const ArmSample& arm) noexcept -> double {
                if (arm.pulls == 0)
                    return arm.prior_mean + weights_.ucb_c * std::sqrt(2.0 * log_total);
                const double mean = arm.reward_sum / static_cast<double>(arm.pulls);
                return mean +
                       weights_.ucb_c * std::sqrt(2.0 * log_total / static_cast<double>(arm.pulls));
            };
            const double prior_offload =
                (out.expected_gain_us - out.est_compile_cost_us) / cost_scale;
            const double score_offload =
                ucb_score(ArmSample{slot.offload_reward_sum, slot.offload_pulls, prior_offload});
            const double score_baseline =
                ucb_score(ArmSample{slot.baseline_reward_sum, slot.baseline_pulls, 0.0});
            const TierDecision ucb_choice = score_offload > score_baseline
                                                ? TierDecision::AsyncLlvmOffload
                                                : TierDecision::FastBaseline;
            if (ucb_choice != chosen) {
                chosen = ucb_choice;
                out.explored_ucb = true;
                ++stats_.ucb_explorations;
            }
        }
    }

    const auto prev = static_cast<TierDecision>(slot.last_decision);
    if ((slot.offload_pulls + slot.baseline_pulls) > 0 && chosen != prev) {
        ++slot.consecutive_flips;
        slot.cooldown_remaining =
            std::min<std::uint32_t>(kAntiThrashCooldown * slot.consecutive_flips, 32u);
    } else if (slot.consecutive_flips > 0) {
        --slot.consecutive_flips;
    }

    slot.last_decision = static_cast<std::uint8_t>(chosen);
    out.decision = chosen;
    if (chosen == TierDecision::AsyncLlvmOffload) {
        ++stats_.offload_decisions;
        stats_.cumulative_est_gain_us += out.expected_gain_us;
    } else {
        ++stats_.baseline_decisions;
    }
    return out;
}

void TierBanditRouter::observe_outcome(std::uint64_t fn_key, TierDecision decision,
                                       const TierFeatures& features, double actual_saved_us,
                                       double actual_compile_us) noexcept {
    if (!std::isfinite(actual_saved_us) || !std::isfinite(actual_compile_us))
        return;

    std::scoped_lock const lock(mu_);
    auto& slot = slots_.at(slot_index(fn_key));
    if (slot.occupied == 0 || slot.fn_key != fn_key) {
        slot = Slot{};
        slot.fn_key = fn_key;
        slot.occupied = 1;
    }

    const double reward_us = actual_saved_us - actual_compile_us;
    const double norm_scale = std::max(std::max(actual_compile_us, 1.0), 10.0);
    const double norm_reward = std::clamp(reward_us / norm_scale, -4.0, 4.0);

    if (decision == TierDecision::AsyncLlvmOffload) {
        ++slot.offload_pulls;
        slot.offload_reward_sum += norm_reward;
        if (actual_compile_us > 0.0) {
            slot.last_compile_us =
                static_cast<std::uint32_t>(std::min<double>(actual_compile_us, 60'000'000.0));
        }
    } else {
        ++slot.baseline_pulls;
        slot.baseline_reward_sum += norm_reward;
    }

    ++total_pulls_;
    ++stats_.reward_updates;
    stats_.cumulative_reward_us += reward_us;

    if (reward_us < -2.0 * std::max(actual_compile_us, 50.0))
        ++bad_reward_streak_;
    else
        bad_reward_streak_ = 0;

    if (!weights_valid(weights_)) {
        weights_ = OnlineWeights{};
        return;
    }

    // Online linear weight updates with bounded EMA steps.
    if (features.hist_calls > 0 && actual_saved_us >= 0.0) {
        const double loop_factor =
            1.0 + weights_.loop_boost * static_cast<double>(features.loop_depth);
        const double observed_call_gain =
            actual_saved_us / (static_cast<double>(features.hist_calls) * loop_factor);
        weights_.call_gain = clamp_value(
            weights_.call_gain + kLearningRate * (observed_call_gain - weights_.call_gain),
            kMinCallGain, kMaxCallGain);
    }

    if (features.ir_ops > 0 && actual_compile_us > 0.0) {
        const double observed_op_cost = actual_compile_us / static_cast<double>(features.ir_ops);
        weights_.op_cost =
            clamp_value(weights_.op_cost + kLearningRate * (observed_op_cost - weights_.op_cost),
                        kMinOpCost, kMaxOpCost);
    }

    if (decision == TierDecision::AsyncLlvmOffload) {
        // Positive reward relaxes ROI margin slightly; negative reward tightens it.
        const double delta = reward_us >= 0.0 ? -0.01 : 0.03;
        weights_.roi_margin =
            clamp_value(weights_.roi_margin + delta, kMinRoiMargin, kMaxRoiMargin);
    }

    if (features.loop_depth > 0 && reward_us > 0.0) {
        weights_.loop_boost = clamp_value(weights_.loop_boost + 0.01, kMinLoopBoost, kMaxLoopBoost);
    }

    ++weights_.total_updates;
}

void TierBanditRouter::note_compile_time(std::uint64_t fn_key,
                                         std::chrono::microseconds compile_time) noexcept {
    if (compile_time.count() <= 0)
        return;
    const auto compile_us =
        static_cast<std::uint32_t>(std::min<std::int64_t>(compile_time.count(), 60'000'000));
    std::scoped_lock const lock(mu_);
    auto& slot = slots_.at(slot_index(fn_key));
    if (slot.occupied == 0 || slot.fn_key != fn_key) {
        slot = Slot{};
        slot.fn_key = fn_key;
        slot.occupied = 1;
    }
    if (slot.last_compile_us == 0)
        slot.last_compile_us = compile_us;
    else
        slot.last_compile_us = (slot.last_compile_us * 3u + compile_us) / 4u;
}

std::uint32_t TierBanditRouter::lookup_last_compile_us(std::uint64_t fn_key) const noexcept {
    std::scoped_lock const lock(mu_);
    const auto& slot = slots_.at(slot_index(fn_key));
    if (slot.occupied != 0 && slot.fn_key == fn_key)
        return slot.last_compile_us;
    return 0;
}

OnlineWeights TierBanditRouter::weights() const noexcept {
    std::scoped_lock const lock(mu_);
    return weights_;
}

void TierBanditRouter::set_weights_for_test(const OnlineWeights& weights) noexcept {
    std::scoped_lock const lock(mu_);
    weights_ = weights;
}

BanditStats TierBanditRouter::stats() const noexcept {
    std::scoped_lock const lock(mu_);
    BanditStats out = stats_;
    out.table_bytes = sizeof(SlotTable);
    return out;
}

void TierBanditRouter::reset() noexcept {
    std::scoped_lock const lock(mu_);
    slots_.fill(Slot{});
    weights_ = OnlineWeights{};
    stats_ = BanditStats{};
    stats_.table_bytes = sizeof(SlotTable);
    total_pulls_ = 0;
    bad_reward_streak_ = 0;
}

std::string serialize_weights(const OnlineWeights& weights) {
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss << "v1;cg=" << weights.call_gain << ";lb=" << weights.loop_boost
        << ";oc=" << weights.op_cost << ";rm=" << weights.roi_margin << ";uc=" << weights.ucb_c
        << ";n=" << weights.total_updates;
    return oss.str();
}

bool deserialize_weights(std::string_view text, OnlineWeights& out) noexcept {
    if (!text.starts_with("v1;"))
        return false;
    OnlineWeights parsed;
    bool got_cg = false;
    bool got_lb = false;
    bool got_oc = false;
    bool got_rm = false;
    bool got_uc = false;
    bool got_n = false;

    std::size_t pos = 3;
    while (pos < text.size()) {
        const std::size_t sep = text.find(';', pos);
        const std::string_view token =
            sep == std::string_view::npos ? text.substr(pos) : text.substr(pos, sep - pos);
        const std::size_t eq_pos = token.find('=');
        if (eq_pos == std::string_view::npos)
            return false;
        const std::string_view key = token.substr(0, eq_pos);
        const std::string_view val = token.substr(eq_pos + 1);
        if (key == "cg")
            got_cg = parse_double_field(val, parsed.call_gain);
        else if (key == "lb")
            got_lb = parse_double_field(val, parsed.loop_boost);
        else if (key == "oc")
            got_oc = parse_double_field(val, parsed.op_cost);
        else if (key == "rm")
            got_rm = parse_double_field(val, parsed.roi_margin);
        else if (key == "uc")
            got_uc = parse_double_field(val, parsed.ucb_c);
        else if (key == "n")
            got_n = parse_u64_field(val, parsed.total_updates);
        else
            return false;
        if (sep == std::string_view::npos)
            break;
        pos = sep + 1;
    }

    if (!got_cg || !got_lb || !got_oc || !got_rm || !got_uc || !got_n)
        return false;
    if (!weights_valid(parsed))
        return false;
    out = parsed;
    return true;
}

bool TierBanditRouter::save_weights_to_cache(jit_cache::DiskCache& cache) const {
    const OnlineWeights snap = weights();
    if (!weights_valid(snap))
        return false;
    return cache.store_profile_seed(kBanditWeightsSeedKey, serialize_weights(snap));
}

bool TierBanditRouter::load_weights_from_cache(jit_cache::DiskCache& cache) {
    std::string payload;
    if (!cache.lookup_profile_seed(kBanditWeightsSeedKey, payload))
        return false;
    OnlineWeights loaded;
    if (!deserialize_weights(payload, loaded))
        return false;
    std::scoped_lock const lock(mu_);
    weights_ = loaded;
    bad_reward_streak_ = 0;
    return true;
}

TierBanditRouter& global_router() noexcept {
    static TierBanditRouter router;
    return router;
}

} // namespace aura::compiler::tier_bandit
