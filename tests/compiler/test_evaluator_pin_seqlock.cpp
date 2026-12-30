// @category: unit
// @reason: Issue #6352 — pin_compiler_service()/pin_type_registry() must
// load the raw back-pointer atomically and acquire-fence between the pointer
// load and the closing generation check. Concurrent rebind/pin stress must be
// data-race free and never return a torn pointer.
//
// Lives in tests/compiler/ per src/compiler parity.

#include "test_harness.hpp"

#include <atomic>
#include <cstdint>
#include <print>
#include <thread>
#include <vector>

import std;
import aura.compiler.evaluator;
import aura.compiler.service;

namespace {

using aura::compiler::Evaluator;

} // namespace

int main() {
    std::println("=== Issue #6352: evaluator raw-pointer pin memory order ===");
    Evaluator ev;
    int svc_a = 0;
    int svc_b = 0;
    int reg_a = 0;
    int reg_b = 0;

    // Deterministic pin / revalidate on quiescent rebinds.
    ev.set_compiler_service(&svc_a);
    auto pin_svc = ev.pin_compiler_service();
    CHECK(static_cast<bool>(pin_svc) && pin_svc.ptr == &svc_a, "setup: service pin A");
    CHECK(ev.compiler_service_pin_valid(pin_svc), "setup: service pin valid");
    ev.set_compiler_service(&svc_b);
    CHECK(!ev.compiler_service_pin_valid(pin_svc), "rebind invalidates old service pin");
    auto pin_svc2 = ev.pin_compiler_service();
    CHECK(pin_svc2.ptr == &svc_b && ev.compiler_service_pin_valid(pin_svc2),
          "rebind: new service pin valid");

    ev.set_type_registry(&reg_a);
    auto pin_reg = ev.pin_type_registry();
    CHECK(pin_reg.ptr == &reg_a && ev.type_registry_pin_valid(pin_reg), "setup: registry pin A");
    ev.set_type_registry(&reg_b);
    CHECK(!ev.type_registry_pin_valid(pin_reg), "rebind invalidates old registry pin");
    auto pin_reg2 = ev.pin_type_registry();
    CHECK(pin_reg2.ptr == &reg_b && ev.type_registry_pin_valid(pin_reg2),
          "rebind: new registry pin valid");

    // Concurrent rebind x pin/pin_valid. The production surface documents that
    // rebind happens under eval quiescence; the pointers are still atomic so
    // the formal data race is gone and pin snapshots stay whole.
    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> bad{0};
    std::atomic<std::uint64_t> valid_hits{0};
    std::thread rebinder([&]() {
        bool flip = false;
        while (!stop.load(std::memory_order_acquire)) {
            if (!flip) {
                ev.set_compiler_service(&svc_a);
                ev.set_type_registry(&reg_a);
            } else {
                ev.set_compiler_service(&svc_b);
                ev.set_type_registry(&reg_b);
            }
            flip = !flip;
        }
    });
    std::vector<std::thread> readers;
    readers.reserve(3);
    for (int t = 0; t < 3; ++t) {
        readers.emplace_back([&]() {
            while (!stop.load(std::memory_order_acquire)) {
                const auto ps = ev.pin_compiler_service();
                if (ps.ptr != nullptr && ps.ptr != &svc_a && ps.ptr != &svc_b)
                    bad.fetch_add(1, std::memory_order_relaxed);
                if (ev.compiler_service_pin_valid(ps))
                    valid_hits.fetch_add(1, std::memory_order_relaxed);
                const auto pr = ev.pin_type_registry();
                if (pr.ptr != nullptr && pr.ptr != &reg_a && pr.ptr != &reg_b)
                    bad.fetch_add(1, std::memory_order_relaxed);
                if (ev.type_registry_pin_valid(pr))
                    valid_hits.fetch_add(1, std::memory_order_relaxed);
                (void)ev.compiler_service_generation();
                (void)ev.type_registry_generation();
            }
        });
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    stop.store(true, std::memory_order_release);
    rebinder.join();
    for (auto& th : readers)
        th.join();

    CHECK(bad.load() == 0, "concurrent rebind: pin never observed a torn pointer");
    CHECK(valid_hits.load() > 0, "concurrent rebind: valid pin snapshots observed");

    // Restore quiescent null wiring to leave the Evaluator harmless.
    ev.set_type_registry(nullptr);
    ev.set_compiler_service(nullptr);
    std::println("test_evaluator_pin_seqlock: {} passed, {} failed", aura::test::g_passed,
                 aura::test::g_failed);
    return aura::test::g_failed == 0 ? 0 : 1;
}
