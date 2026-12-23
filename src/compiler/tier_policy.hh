#include "core/scale_constants.hh"
// tier_policy.hh - Issue #6029 (adaptive compilation P5): tier promotion
// policy, thresholds and cost model.
#ifndef AURA_COMPILER_TIER_POLICY_HH
#define AURA_COMPILER_TIER_POLICY_HH

#include <algorithm>
#include <cstdint>
#include <deque>
#include <functional>

namespace aura::compiler::tier_policy {

struct Config {
    std::uint64_t tier1_threshold = ::aura::scale::kBits16;
    std::uint64_t tier2_threshold = ::aura::scale::kTwoHundredFiftySix;
    std::uint64_t call_weight = 1;
    std::uint64_t backedge_weight = 3;
    std::uint64_t short_script_ms = ::aura::scale::kFifty;
    std::uint64_t deopt_window_ms = ::aura::scale::kFiveThousand;
    std::uint32_t deopt_threshold = 3;
    std::uint32_t queue_capacity = ::aura::scale::kFiveTwelve;
    // Estimated per-call benefit (nanoseconds) of moving up a tier.
    std::uint64_t tier1_call_benefit_ns = ::aura::scale::kHundred;
    std::uint64_t tier2_call_benefit_ns = ::aura::scale::kFiveHundred;
    // Estimated compile cost base (nanoseconds) + per-instruction cost.
    std::uint64_t compile_base_cost_ns = 400;
    std::uint64_t compile_instr_cost_ns = 5;
};

struct Inputs {
    std::uint32_t calls = 0;
    std::uint32_t backedges = 0;
    std::uint8_t current_tier = 0;
    bool profile_stable = false;
    std::uint32_t profile_observations = 0;
    std::uint64_t elapsed_ms = 0;
    std::uint32_t queue_depth = 0;
    std::uint64_t code_budget_used = 0;
    std::uint64_t code_budget_capacity = 0;
    std::uint32_t recent_deopts = 0;
    std::uint64_t ir_instructions = ::aura::scale::kBits64;
    std::uint64_t code_bytes_estimate = ::aura::scale::kFiveTwelve;
    std::uint64_t avg_compile_us = 0;
};

struct Decision {
    bool promote = false;
    std::uint8_t target_tier = 0;
    std::uint64_t effective_threshold = 0;
    std::uint64_t weighted_heat = 0;
    std::uint64_t expected_benefit_ns = 0;
    std::uint64_t expected_cost_ns = 0;
    const char* reason = "cold";
};

// Pure decision function, usable by tests and the tier worker.
[[nodiscard]] inline Decision decide_tier(const Inputs& inputs, const Config& cfg = {}) noexcept {
    Decision out;
    out.target_tier = inputs.current_tier;
    out.weighted_heat = static_cast<std::uint64_t>(inputs.calls) * cfg.call_weight +
                        static_cast<std::uint64_t>(inputs.backedges) * cfg.backedge_weight;
    if (inputs.current_tier >= 2) {
        out.reason = "max-tier";
        return out;
    }
    const bool want_tier2 = inputs.current_tier >= 1;
    std::uint64_t base_threshold = want_tier2 ? cfg.tier2_threshold : cfg.tier1_threshold;
    // Backoff under a deopt storm: each recent failure doubles the threshold.
    const std::uint32_t shift = std::min<std::uint32_t>(inputs.recent_deopts, 4);
    base_threshold <<= shift;
    if (inputs.queue_depth >= cfg.queue_capacity) {
        out.effective_threshold = base_threshold;
        out.reason = "queue-full";
        return out;
    }
    if (inputs.queue_depth * 4 >= cfg.queue_capacity * 3)
        base_threshold *= 2;
    if (inputs.code_budget_capacity != 0 &&
        inputs.code_budget_used * 10 >= inputs.code_budget_capacity * 9) {
        out.effective_threshold = base_threshold;
        out.reason = "code-budget";
        return out;
    }
    if (inputs.code_budget_capacity != 0 &&
        inputs.code_budget_used * 5 >= inputs.code_budget_capacity * 4)
        base_threshold *= 2;
    out.effective_threshold = base_threshold;
    if (want_tier2) {
        if (inputs.elapsed_ms < cfg.short_script_ms) {
            out.reason = "short-script";
            return out;
        }
        if (!inputs.profile_stable) {
            out.reason = "profile-unstable";
            return out;
        }
    }
    if (out.weighted_heat < base_threshold) {
        out.reason = "below-threshold";
        return out;
    }
    const std::uint64_t per_call =
        want_tier2 ? cfg.tier2_call_benefit_ns : cfg.tier1_call_benefit_ns;
    out.expected_benefit_ns = static_cast<std::uint64_t>(inputs.calls) * per_call +
                              static_cast<std::uint64_t>(inputs.backedges) * per_call * 2;
    const std::uint64_t compile_cost =
        inputs.avg_compile_us != 0
            ? inputs.avg_compile_us * ::aura::scale::kThousand
            : cfg.compile_base_cost_ns + inputs.ir_instructions * cfg.compile_instr_cost_ns;
    out.expected_cost_ns = compile_cost + static_cast<std::uint64_t>(inputs.code_bytes_estimate);
    if (out.expected_benefit_ns < out.expected_cost_ns) {
        out.reason = "benefit-below-cost";
        return out;
    }
    out.promote = true;
    out.target_tier = static_cast<std::uint8_t>(inputs.current_tier + 1);
    out.reason = out.target_tier == 2 ? "promote-tier2" : "promote-tier1";
    return out;
}

// Stateful/injectable policy object: clock and counters can be driven
// deterministically by unit tests.
class Policy {
public:
    using Clock = std::function<std::uint64_t()>;

    explicit Policy(Clock clock = Clock{}, Config cfg = {})
        : clock_(std::move(clock))
        , cfg_(cfg)
        , start_us_(clock_ ? clock_() : 0) {}

    void note_call(std::uint32_t count = 1) noexcept { calls_ += count; }
    void note_backedge(std::uint32_t count = 1) noexcept { backedges_ += count; }
    void note_profile(bool stable, std::uint32_t observations = 1) noexcept {
        profile_stable_ = stable;
        profile_observations_ += observations;
    }
    void note_deopt() noexcept {
        const auto now = now_us();
        deopts_.push_back(now);
        while (!deopts_.empty() && now > deopts_.front() + cfg_.deopt_window_ms * 1000ull)
            deopts_.pop_front();
    }
    void note_queue_depth(std::uint32_t depth) noexcept { queue_depth_ = depth; }
    void note_code_budget(std::uint64_t used, std::uint64_t capacity) noexcept {
        code_used_ = used;
        code_capacity_ = capacity;
    }
    void set_elapsed_ms_for_test(std::uint64_t ms) noexcept { elapsed_ms_ = ms; }
    [[nodiscard]] std::uint64_t elapsed_ms() const noexcept {
        if (!clock_)
            return elapsed_ms_;
        const auto now = clock_();
        return now >= start_us_ ? (now - start_us_) / 1000ull : 0;
    }
    [[nodiscard]] Decision
    evaluate(std::uint8_t current_tier, std::uint64_t ir_instructions = ::aura::scale::kBits64,
             std::uint64_t code_bytes = ::aura::scale::kFiveTwelve) const noexcept {
        Inputs inputs;
        inputs.calls = static_cast<std::uint32_t>(std::min<std::uint64_t>(calls_, 0xffffffffu));
        inputs.backedges =
            static_cast<std::uint32_t>(std::min<std::uint64_t>(backedges_, 0xffffffffu));
        inputs.current_tier = current_tier;
        inputs.profile_stable = profile_stable_;
        inputs.profile_observations = profile_observations_;
        const auto now = now_us();
        while (!deopts_.empty() && now > deopts_.front() + cfg_.deopt_window_ms * 1000ull)
            deopts_.pop_front();
        inputs.elapsed_ms = elapsed_ms();
        inputs.queue_depth = queue_depth_;
        inputs.code_budget_used = code_used_;
        inputs.code_budget_capacity = code_capacity_;
        inputs.recent_deopts =
            static_cast<std::uint32_t>(std::min<std::size_t>(deopts_.size(), 0xffffffffu));
        inputs.ir_instructions = ir_instructions;
        inputs.code_bytes_estimate = code_bytes;
        return decide_tier(inputs, cfg_);
    }
    [[nodiscard]] const Config& config() const noexcept { return cfg_; }

private:
    [[nodiscard]] std::uint64_t now_us() const noexcept { return clock_ ? clock_() : elapsed_us_; }

    Clock clock_;
    Config cfg_;
    std::uint64_t start_us_ = 0;
    std::uint64_t elapsed_us_ = 0;
    std::uint64_t elapsed_ms_ = 0;
    std::uint64_t calls_ = 0;
    std::uint64_t backedges_ = 0;
    bool profile_stable_ = false;
    std::uint32_t profile_observations_ = 0;
    mutable std::deque<std::uint64_t> deopts_;
    std::uint32_t queue_depth_ = 0;
    std::uint64_t code_used_ = 0;
    std::uint64_t code_capacity_ = 0;
};

} // namespace aura::compiler::tier_policy

#endif // AURA_COMPILER_TIER_POLICY_HH
