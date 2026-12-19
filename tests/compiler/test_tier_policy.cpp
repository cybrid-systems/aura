// @category: unit
// @reason: Issue #6029 - injectable tier policy: tier0->1->2, queue/code
// budget deferral, short-script tier2 refusal, deopt threshold backoff.

#include "test_harness.hpp"

#include "compiler/tier_policy.hh"

#include <cstdint>

namespace tp = aura::compiler::tier_policy;

int main() {
    std::uint64_t now_us = 0;
    auto clock = [&now_us]() -> std::uint64_t { return now_us; };
    tp::Policy policy(clock);
    {
        const auto d = policy.evaluate(0);
        CHECK(!d.promote, "cold unit does not promote");
    }
    policy.note_call(16);
    now_us = 10'000;
    {
        const auto d = policy.evaluate(0);
        CHECK(d.promote && d.target_tier == 1, "tier0 -> tier1 at threshold");
    }
    policy.note_call(300);
    policy.note_profile(true, 32);
    now_us = 100'000;
    {
        const auto d = policy.evaluate(1);
        CHECK(d.promote && d.target_tier == 2, "tier1 -> tier2 with stable profile");
    }
    {
        tp::Policy short_policy(clock);
        now_us = 130'000;
        short_policy.note_call(1000);
        short_policy.note_profile(true, 32);
        const auto d = short_policy.evaluate(1);
        CHECK(!d.promote && std::string_view(d.reason) == "short-script",
              "short script skips tier2");
    }
    {
        tp::Policy queue_policy(clock);
        queue_policy.note_call(1000);
        queue_policy.note_queue_depth(512);
        const auto full = queue_policy.evaluate(0);
        CHECK(!full.promote && std::string_view(full.reason) == "queue-full",
              "full compile queue defers promotion");
        queue_policy.note_queue_depth(400);
        const auto busy = queue_policy.evaluate(0);
        CHECK(busy.effective_threshold > 16, "busy queue raises threshold");
    }
    {
        tp::Policy budget_policy(clock);
        budget_policy.note_call(1000);
        budget_policy.note_code_budget(950, 1000);
        const auto d = budget_policy.evaluate(0);
        CHECK(!d.promote && std::string_view(d.reason) == "code-budget",
              "near-full code cache defers promotion");
    }
    {
        tp::Policy deopt_policy(clock);
        now_us = 200'000;
        deopt_policy.note_call(100);
        const auto base = deopt_policy.evaluate(0);
        deopt_policy.note_deopt();
        deopt_policy.note_deopt();
        deopt_policy.note_deopt();
        const auto backed = deopt_policy.evaluate(0);
        CHECK(backed.effective_threshold >= base.effective_threshold * 2,
              "recent deopts raise threshold");
        now_us = 6'000'000;
        const auto cooled = deopt_policy.evaluate(0);
        CHECK(cooled.effective_threshold == base.effective_threshold,
              "deopt window expiry lowers threshold back");
    }
    std::println("test_tier_policy_6029: {}/{} passed", aura::test::g_passed,
                 aura::test::g_passed + aura::test::g_failed);
    return aura::test::g_failed == 0 ? 0 : 1;
}
