// @category: unit
// @reason: Issue #6139 - production memory pressure grading, request
// admission (503 / tenant isolation), GC/safepoint progress watchdog, and
// AURA_* switch tier inventory.
//
// Covers:
// - Normal -> Elevated -> Critical -> Exhausted thresholds + monotonic actions
// - Critical rejects new work via 503; Exhausted isolates by tenant only
// - watchdog emits one diagnostic after the threshold and fails under test flag
// - all runtime switches have a generated tier entry
#include "test_harness.hpp"

#include "core/gc_watchdog.hh"
#include "core/heap_budget.hh"
#include "core/runtime_config.hh"

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <string>

import std;
import aura.compiler.service;
import aura.compiler.value;

namespace {

using aura::heap_budget::MemoryPressure;
using aura::test::g_failed;
using aura::test::g_passed;

std::filesystem::path self_exe(const char* argv0) {
    std::error_code error;
    auto path = std::filesystem::read_symlink("/proc/self/exe", error);
    if (!error && !path.empty())
        return path;
    return std::filesystem::path(argv0 != nullptr ? argv0 : "./test_memory_pressure_levels");
}

void ac1_classification() {
    std::println("\n--- #6139 AC1: pressure thresholds and actions ---");
    using aura::heap_budget::classify_pressure;
    constexpr std::uint64_t kBudget = 1000;
    CHECK(classify_pressure(699, kBudget) == MemoryPressure::Normal, "69.9% is Normal");
    CHECK(classify_pressure(700, kBudget) == MemoryPressure::Elevated, "70% is Elevated");
    CHECK(classify_pressure(899, kBudget) == MemoryPressure::Elevated, "89.9% is Elevated");
    CHECK(classify_pressure(900, kBudget) == MemoryPressure::Critical, "90% is Critical");
    CHECK(classify_pressure(999, kBudget) == MemoryPressure::Critical, "99.9% is Critical");
    CHECK(classify_pressure(1000, kBudget) == MemoryPressure::Exhausted, "100% is Exhausted");
    CHECK(classify_pressure(0, kBudget, true) == MemoryPressure::Exhausted,
          "allocation failure latches Exhausted");
    CHECK(classify_pressure(500, 0) == MemoryPressure::Normal, "unknown budget is Normal");
    CHECK(!aura::heap_budget::pressure_actions(MemoryPressure::Normal).early_gc,
          "Normal has no early GC");
    CHECK(aura::heap_budget::pressure_actions(MemoryPressure::Elevated).early_gc,
          "Elevated triggers early GC");
    const auto critical = aura::heap_budget::pressure_actions(MemoryPressure::Critical);
    CHECK(critical.early_gc && critical.reject_new_requests && !critical.isolate_tenant,
          "Critical rejects new requests");
    const auto exhausted = aura::heap_budget::pressure_actions(MemoryPressure::Exhausted);
    CHECK(exhausted.early_gc && exhausted.reject_new_requests && exhausted.isolate_tenant,
          "Exhausted isolates tenant");
}

void ac2_admission_and_tenant_isolation() {
    std::println("\n--- #6139 AC2: 503 admission and tenant isolation ---");
    auto& published = aura::heap_budget::published_pressure_level();
    aura::heap_budget::clear_pressure_isolation_for_test();
    published.store(static_cast<std::uint8_t>(MemoryPressure::Critical), std::memory_order_release);
    CHECK(aura::heap_budget::request_should_reject(), "Critical rejects requests");
    CHECK(aura::heap_budget::admission_http_status() == 503, "Critical maps to HTTP 503");
    published.store(static_cast<std::uint8_t>(MemoryPressure::Normal), std::memory_order_release);
    CHECK(!aura::heap_budget::request_should_reject(), "Normal admits requests");
    CHECK(aura::heap_budget::isolate_tenant_for_pressure(7), "tenant 7 isolated");
    CHECK(aura::heap_budget::request_should_reject(7), "isolated tenant rejected");
    CHECK(!aura::heap_budget::request_should_reject(8), "other tenant still admitted");
    CHECK(aura::heap_budget::admission_http_status(7) == 503, "isolated tenant gets 503");
    CHECK(aura::heap_budget::admission_http_status(8) == 200, "other tenant gets 200");
    aura::heap_budget::clear_pressure_isolation_for_test();
    CHECK(!aura::heap_budget::request_should_reject(7), "clear resets isolation");
}

void ac3_watchdog() {
    std::println("\n--- #6139 AC3: GC/safepoint watchdog ---");
    using namespace aura::gc_watchdog;
    aura::config::set_override(aura::config::Key::AURA_GC_WATCHDOG_MS, "100");
    reset_for_test();
    const std::uint64_t now = now_us();
    note_cycle_start(42);
    note_safepoint(now);
    note_progress(now - 250'000);
    CHECK(poll(3, WatchdogCounters{7, 9}, now), "stale GC progress emits watchdog");
    CHECK(stalls_total().load(std::memory_order_relaxed) == 1, "stall counter increments once");
    CHECK(!poll(3, WatchdogCounters{7, 9}, now + 500'000), "one diagnostic per stall episode");
    note_progress(now + 500'000);
    CHECK(!poll(3, WatchdogCounters{7, 9}, now + 500'000), "fresh progress clears stall");
    note_cycle_end();
    aura::config::clear_override(aura::config::Key::AURA_GC_WATCHDOG_MS);
}

void run_watchdog_fail_child() {
    using namespace aura::gc_watchdog;
    reset_for_test();
    const std::uint64_t now = now_us();
    note_cycle_start(77);
    note_safepoint(now);
    note_progress(now - 5'000'000);
    (void)poll(4, WatchdogCounters{1, 2}, now);
    std::println("unreachable: watchdog fail flag did not terminate");
}

void ac4_watchdog_fail_child(const char* argv0) {
    std::println("\n--- #6139 AC4: watchdog fail-close under test flag ---");
    const auto exe = self_exe(argv0);
    const std::string command =
        std::format("env AURA_MEMORY_PRESSURE_CHILD=watchdog_fail AURA_GC_WATCHDOG_MS=1 "
                    "AURA_GC_WATCHDOG_FAIL=1 '{}' >/dev/null 2>&1",
                    exe.string());
    CHECK(std::system(command.c_str()) != 0, "watchdog fail flag exits non-zero");
}

void ac5_switch_grading() {
    std::println("\n--- #6139 AC5: AURA_* switch grading ---");
    CHECK(aura::config::entries().size() >= 259, "all AURA switches are listed");
    CHECK(aura::config::kTierCount == aura::config::kEntryCount,
          "every switch has a generated tier");
    CHECK(aura::config::tier(aura::config::Key::AURA_HEAP_MAX) ==
              aura::config::ConfigTier::Production,
          "AURA_HEAP_MAX is Production");
    CHECK(aura::config::tier(aura::config::Key::AURA_GC_WATCHDOG_FAIL) ==
              aura::config::ConfigTier::TestOnly,
          "AURA_GC_WATCHDOG_FAIL is TestOnly");
    const auto doc = aura::test::aura_read_repo_file("docs/runtime-switch-grading.md");
    CHECK(doc.find("AURA_HEAP_MAX") != std::string::npos, "switch doc lists AURA_HEAP_MAX");
    const auto abort_doc = aura::test::aura_read_repo_file("docs/abort-audit.md");
    CHECK(abort_doc.find("storm listener slots exhausted") != std::string::npos,
          "abort audit records the fixed recoverable site");
}

} // namespace

int main(int argc, char** argv) {
    if (const char* mode = std::getenv("AURA_MEMORY_PRESSURE_CHILD");
        mode != nullptr && std::string_view(mode) == "watchdog_fail") {
        run_watchdog_fail_child();
        return 0;
    }
    std::println("=== #6139: memory pressure levels and GC watchdog ===");
    ac1_classification();
    ac2_admission_and_tenant_isolation();
    ac3_watchdog();
    ac4_watchdog_fail_child(argc > 0 ? argv[0] : nullptr);
    ac5_switch_grading();
    std::println("\n=== #6139 results: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
