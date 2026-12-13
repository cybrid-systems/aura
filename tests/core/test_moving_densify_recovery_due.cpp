// @category: unit
// @reason: Issue #5918 — sticky Moving recovery must not walk the known-root inventory when no
// arena is due.
//
//   AC1: should_auto_moving_compact_ignoring_sticky() reads the feature
//        flag + fragmentation + cooldown while the sticky trap is armed.
//   AC2: should_auto_moving_compact() still honours the sticky trap.
//   AC3: Phase 5 gates the auto-recover call on
//        moving_compact_due_under_recovery().
//   AC4: a deferred recovery publishes had=true / pin=false so the health
//        window cannot read would_allow_mutate=true while sticky is armed.

#include "test_harness.hpp"

#include <cstdint>
#include <fstream>
#include <print>
#include <string>

import std;
import aura.core.arena;

using aura::test::g_failed;
using aura::test::g_passed;

namespace {

std::string read_source(const char* rel) {
#ifdef AURA_SOURCE_DIR
    const std::string root = std::string(AURA_SOURCE_DIR) + "/" + rel;
#else
    const std::string root = std::string(rel);
#endif
    std::ifstream in(root);
    if (!in) {
        std::ifstream up(std::string("../") + rel);
        if (!up)
            return {};
        return std::string((std::istreambuf_iterator<char>(up)), std::istreambuf_iterator<char>());
    }
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

struct FeatureFace {
    int moving = 0;
    std::uint8_t sticky = 0;
    std::uint64_t last_ms = 0;
    FeatureFace() {
        moving = aura::ast::g_moving_compact_enabled_pref.load(std::memory_order_relaxed);
        sticky =
            aura::ast::g_moving_incomplete_remap_sticky_densify_off.load(std::memory_order_relaxed);
        last_ms = aura::ast::g_last_moving_compact_ms.load(std::memory_order_relaxed);
        aura::ast::g_moving_compact_enabled_pref.store(1, std::memory_order_relaxed);
        aura::ast::g_last_moving_compact_ms.store(0, std::memory_order_relaxed);
    }
    ~FeatureFace() {
        aura::ast::g_moving_compact_enabled_pref.store(moving, std::memory_order_relaxed);
        aura::ast::g_last_moving_compact_ms.store(last_ms, std::memory_order_relaxed);
        aura::ast::g_moving_incomplete_remap_sticky_densify_off.store(sticky,
                                                                      std::memory_order_release);
    }
};

} // namespace

int main() {
    std::println("=== Issue #5918: sticky recovery due gate ===");

    {
        FeatureFace face;
        aura::ast::arm_moving_incomplete_remap_sticky();
        CHECK(aura::ast::moving_incomplete_remap_sticky_densify_off(), "AC1: sticky armed");
        CHECK(aura::ast::moving_compact_enabled() == 0,
              "AC1: sticky closes moving_compact_enabled");
        CHECK(aura::ast::should_auto_moving_compact_ignoring_sticky(0.50),
              "AC1: recovery due reads feature + fragmentation past sticky");
        CHECK(!aura::ast::should_auto_moving_compact(0.50),
              "AC2: normal due path still honours sticky");
        CHECK(!aura::ast::should_auto_moving_compact_ignoring_sticky(0.10),
              "AC1: low fragmentation is not due");

        aura::ast::stamp_last_moving_compact_now();
        CHECK(!aura::ast::should_auto_moving_compact_ignoring_sticky(0.50),
              "AC1: cooldown suppresses a second recovery window");
    }

    {
        const auto mb = read_source("src/compiler/evaluator_mutation_boundary.cpp");
        const auto rec = mb.find("if (typed_audit::production_defaults_active() &&");
        const auto gate = mb.find("moving_compact_due_under_recovery()", rec);
        const auto call = mb.find("recover_moving_sticky_densify_off(/*retry_densify=*/true)", rec);
        const auto soft = mb.find("recovery_soft_gated", rec);
        const auto deferred = mb.find("recovery_deferred = true", rec);
        CHECK(rec != std::string::npos, "AC3: Phase 5 auto-recover block present");
        CHECK(gate != std::string::npos, "AC3: auto-recover consults the recovery due predicate");
        CHECK(call != std::string::npos, "AC3: recovery call retained");
        CHECK(gate < call, "AC3: due gate precedes the recovery call");
        CHECK(soft != std::string::npos && soft < call,
              "AC5: soft-gated skip precedes the recovery call");
        CHECK(deferred != std::string::npos, "AC4: skipped recovery is marked deferred");
        const auto pub = mb.find("recovery_deferred", deferred + 1);
        CHECK(pub != std::string::npos, "AC4: deferred flag reaches the window publish");
        const auto not_due = mb.find("recovery_not_due", rec);
        const auto clear = mb.find("clear_agent_throttle_for_moving_densify()", rec);
        CHECK(not_due != std::string::npos, "AC6: not-due is tracked separately");
        CHECK(clear != std::string::npos && not_due < clear,
              "AC6: not-due clears the agent throttle so later mutates admit");
    }

    std::println("=== #5918 results: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
