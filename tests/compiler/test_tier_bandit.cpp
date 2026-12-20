// @category: unit
// @reason: Issue #6106 (I8) - pure C++26 online cost model / UCB Bandit tiered
// compilation router: O(1) lookup, < 50 KB stats table, startup-once filter,
// online weight update, drift fallback, anti-thrash, Profile Seed persistence.

#include "test_harness.hpp"

#include "compiler/jit_disk_cache.hh"
#include "compiler/tier_bandit.hh"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <print>

namespace tb = aura::compiler::tier_bandit;

int main() {
    // 1. Stats table memory strictly < 50 KB.
    {
        tb::TierBanditRouter router;
        CHECK(router.table_bytes() < 50u * 1024u, "stats table memory must be < 50 KB");
        CHECK(router.table_bytes() == sizeof(tb::TierBanditRouter::SlotTable),
              "table_bytes matches SlotTable size");
    }

    // 2. Startup-once function with loop_depth == 0 stays on FastBaseline.
    {
        tb::OnlineWeights weights;
        tb::TierFeatures startup_fn;
        startup_fn.ir_ops = 120;
        startup_fn.loop_depth = 0;
        startup_fn.hist_calls = 1;
        startup_fn.is_startup_once = true;
        CHECK(tb::decide_tier(startup_fn, weights) == tb::TierDecision::FastBaseline,
              "startup-once without loops must not enter LLVM");

        // Startup function with heavy loop and high hist_calls can still offload.
        startup_fn.loop_depth = 2;
        startup_fn.hist_calls = 200;
        CHECK(tb::decide_tier(startup_fn, weights) == tb::TierDecision::AsyncLlvmOffload,
              "loop-heavy function with strong gain routes to AsyncLlvmOffload");
    }

    // 3. Short-lived agent candidate stays on FastBaseline; hot steady-state offloads.
    {
        tb::TierBanditRouter router;
        tb::TierFeatures short_candidate;
        short_candidate.ir_ops = 600;
        short_candidate.loop_depth = 0;
        short_candidate.hist_calls = 3;
        short_candidate.is_startup_once = false;
        const auto d_short = router.route(1001, short_candidate, false);
        CHECK(d_short.decision == tb::TierDecision::FastBaseline,
              "short-lived agent candidate avoids costly LLVM compile");

        tb::TierFeatures hot_steady;
        hot_steady.ir_ops = 150;
        hot_steady.loop_depth = 1;
        hot_steady.hist_calls = 1024;
        hot_steady.is_startup_once = false;
        const auto d_hot = router.route(1002, hot_steady, true);
        CHECK(d_hot.decision == tb::TierDecision::AsyncLlvmOffload,
              "steady-state hot function always offloads to LLVM");
    }

    // 4. Online linear weight update from Reward = saved_us - compile_us.
    {
        tb::TierBanditRouter router;
        const auto before = router.weights();
        tb::TierFeatures feat;
        feat.ir_ops = 200;
        feat.loop_depth = 1;
        feat.hist_calls = 100;
        for (int i = 0; i < 10; ++i) {
            router.observe_outcome(2001, tb::TierDecision::AsyncLlvmOffload, feat, 800.0, 200.0);
        }
        const auto after = router.weights();
        CHECK(after.total_updates == 10, "reward updates counted");
        CHECK(after.call_gain > before.call_gain, "positive reward increases call_gain");
        CHECK(after.op_cost > before.op_cost, "observed op_cost adapts toward actual");
        CHECK(router.lookup_last_compile_us(2001) == 200, "last_compile_us cached in slot");
    }

    // 5. Weight drift / NaN detection safely falls back to #6029 deterministic policy.
    {
        tb::TierBanditRouter router;
        tb::OnlineWeights bad;
        bad.call_gain = std::numeric_limits<double>::quiet_NaN();
        router.set_weights_for_test(bad);
        tb::TierFeatures feat;
        feat.ir_ops = 50;
        feat.hist_calls = 50;
        const auto d = router.route(3001, feat, true);
        CHECK(d.used_fallback && d.decision == tb::TierDecision::AsyncLlvmOffload,
              "NaN weight triggers deterministic #6029 fallback");
        const auto st = router.stats();
        CHECK(st.drift_fallbacks == 1, "drift fallback metric incremented");
        CHECK(tb::weights_valid(router.weights()), "weights reset to valid defaults after drift");
    }

    // 6. Anti-thrash hysteresis prevents repeated flip-flopping.
    {
        tb::TierBanditRouter router;
        tb::TierFeatures borderline;
        borderline.ir_ops = 200;
        borderline.loop_depth = 0;
        borderline.hist_calls = 40;
        // Seed pulls so UCB is active.
        router.observe_outcome(4001, tb::TierDecision::FastBaseline, borderline, 0.0, 0.0);
        router.observe_outcome(4002, tb::TierDecision::AsyncLlvmOffload, borderline, 100.0, 40.0);
        int flips = 0;
        tb::TierDecision prev = router.route(4003, borderline, false).decision;
        for (int i = 0; i < 20; ++i) {
            const auto cur = router.route(4003, borderline, false).decision;
            if (cur != prev) {
                ++flips;
                prev = cur;
            }
        }
        CHECK(flips <= 2, "anti-thrash cooldown prevents compile jitter");
    }

    // 7. Cross-process weight persistence via DiskCache Profile Seed.
    {
        const auto tmp_dir = std::filesystem::temp_directory_path() / "aura_test_tier_bandit_6106";
        std::filesystem::remove_all(tmp_dir);
        aura::compiler::jit_cache::DiskCache cache(tmp_dir);
        tb::TierBanditRouter writer;
        tb::OnlineWeights custom;
        custom.call_gain = 2.75;
        custom.loop_boost = 1.25;
        custom.op_cost = 0.32;
        custom.roi_margin = 1.5;
        custom.ucb_c = 0.4;
        custom.total_updates = 42;
        writer.set_weights_for_test(custom);
        CHECK(writer.save_weights_to_cache(cache), "weights saved to Profile Seed cache");

        tb::TierBanditRouter reader;
        CHECK(reader.load_weights_from_cache(cache), "weights loaded from Profile Seed cache");
        const auto loaded = reader.weights();
        CHECK(std::abs(loaded.call_gain - custom.call_gain) < 1e-6, "call_gain round-trips");
        CHECK(std::abs(loaded.op_cost - custom.op_cost) < 1e-6, "op_cost round-trips");
        CHECK(loaded.total_updates == 42, "total_updates round-trips");
        std::filesystem::remove_all(tmp_dir);
    }

    // 8. O(1) hot-path microbenchmark + startup-once workload comparison.
    {
        tb::OnlineWeights weights;
        tb::TierFeatures feat;
        feat.ir_ops = 128;
        feat.loop_depth = 1;
        feat.hist_calls = 64;
        constexpr int kIters = 1'000'000;
        const auto t0 = std::chrono::steady_clock::now();
        std::uint64_t offloads = 0;
        for (int i = 0; i < kIters; ++i) {
            feat.hist_calls = static_cast<std::uint32_t>((i & 127) + 1);
            if (tb::decide_tier(feat, weights) == tb::TierDecision::AsyncLlvmOffload)
                ++offloads;
        }
        const auto dt_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                               std::chrono::steady_clock::now() - t0)
                               .count();
        const double ns_per_call = static_cast<double>(dt_ns) / static_cast<double>(kIters);
        CHECK(offloads > 0 && offloads < static_cast<std::uint64_t>(kIters),
              "decide_tier splits cold and hot functions");
        std::println("tier_bandit decide_tier: {:.2f} ns/call ({} iters, offloads={})", ns_per_call,
                     kIters, offloads);
    }

    // 9. Startup-once workload: 200 startup-once init fns + 20 steady-state hot fns.
    {
        tb::TierBanditRouter router;
        std::uint64_t startup_offloads = 0;
        std::uint64_t hot_offloads = 0;
        for (std::uint64_t i = 0; i < 200; ++i) {
            tb::TierFeatures f;
            f.ir_ops = 80;
            f.loop_depth = 0;
            f.hist_calls = 1;
            f.is_startup_once = true;
            if (router.route(5000 + i, f, true).decision == tb::TierDecision::AsyncLlvmOffload)
                ++startup_offloads;
        }
        for (std::uint64_t i = 0; i < 20; ++i) {
            tb::TierFeatures f;
            f.ir_ops = 120;
            f.loop_depth = 1;
            f.hist_calls = 600;
            f.is_startup_once = false;
            if (router.route(6000 + i, f, true).decision == tb::TierDecision::AsyncLlvmOffload)
                ++hot_offloads;
        }
        CHECK(startup_offloads == 0, "0/200 startup-once functions enter LLVM");
        CHECK(hot_offloads == 20, "20/20 hot steady-state functions enter LLVM");
        const auto st = router.stats();
        CHECK(st.startup_once_skipped == 200, "startup_once_skipped == 200");
    }

    // 10. A/B switch: AURA_TIER_BANDIT=0 routes via #6029 fallback.
    {
        ::setenv("AURA_TIER_BANDIT", "0", 1);
        CHECK(!tb::bandit_enabled(), "AURA_TIER_BANDIT=0 disables bandit");
        tb::TierBanditRouter router;
        tb::TierFeatures startup_fn;
        startup_fn.ir_ops = 80;
        startup_fn.hist_calls = 1;
        startup_fn.is_startup_once = true;
        const auto d = router.route(7001, startup_fn, true);
        CHECK(d.used_fallback && d.decision == tb::TierDecision::AsyncLlvmOffload,
              "AURA_TIER_BANDIT=0 defers to #6029 fallback");
        ::unsetenv("AURA_TIER_BANDIT");
        CHECK(tb::bandit_enabled(), "default enables bandit");
    }

    std::println("test_tier_bandit_6106: {}/{} passed", aura::test::g_passed,
                 aura::test::g_passed + aura::test::g_failed);
    return aura::test::g_failed == 0 ? 0 : 1;
}
