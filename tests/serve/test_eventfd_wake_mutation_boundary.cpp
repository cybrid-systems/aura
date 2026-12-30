// @category: unit
// @reason: Issue #6336 — clarify #3553 eventfd/IO wake vs live MutationBoundary.
//
// #3553's comment claimed a delayed-resume gate; #6336 records the actual
// contract: a legitimately parked BlockingIO waiter cannot hold an outermost
// Guard (#2200/#4721/#4853 park rejection), so resuming it cannot bypass
// force-safepoint for a holder. While any boundary is held, the scheduler
// conservatively sets force_safepoint_requested_ on the waking fiber and counts
// it; the next cooperative edge consumes the flag (#3133). This test proves
// both halves with a live holder and an eventfd wake.

#include "test_harness.hpp"

#include "compiler/typed_mutation_audit.h"
#include "serve/fiber.h"
#include "serve/scheduler.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <print>
#include <string>
#include <thread>
#include <unistd.h>

import std;
import aura.compiler.evaluator;
import aura.compiler.service;
import aura.compiler.value;

namespace {

using aura::compiler::CompilerService;
using aura::compiler::Evaluator;
using aura::serve::Fiber;
using aura::serve::Scheduler;
using aura::serve::YieldReason;

static void eventfd_wake_holder_interleaving_test() {
    std::println("\n--- #6336: MutationBoundary held x eventfd/IO wake ---");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    apply_production_audit_defaults();
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "6336: warm evaluator");
    Evaluator& ev = cs.evaluator();

    const auto force0 = aura::serve::eventfd_wake_force_safepoint_total_v_read();
    Scheduler sched(3);
    std::atomic<int> holder_held{0};
    std::atomic<int> release_holder{0};
    std::atomic<int> holder_done{0};
    std::atomic<int> waiter_fd{-1};
    std::atomic<int> waiter_stage{0};
    std::atomic<bool> holder_ok{false};
    std::atomic<bool> holder_yield_rejected{false};
    std::atomic<bool> waiter_force_before{false};
    std::atomic<bool> waiter_force_after{true};
    std::atomic<int> waiter_reason{-1};
    std::atomic<std::uint32_t> held_during_wake{0};

    const bool spawned_holder = sched.spawn([&] {
        bool ok = true;
        auto gr = Evaluator::MutationBoundaryGuard::try_acquire(ev, 1, &ok);
        if (!gr || !*gr) {
            holder_done.store(1, std::memory_order_release);
            return;
        }
        auto g = std::move(*gr);
        holder_ok.store(g->is_outermost(), std::memory_order_release);
        holder_held.store(1, std::memory_order_release);
        const auto rej_before = Fiber::yield_while_mutation_held_total();
        Fiber::yield(YieldReason::BlockingIO);
        holder_yield_rejected.store(Fiber::yield_while_mutation_held_total() > rej_before,
                                    std::memory_order_release);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (release_holder.load(std::memory_order_acquire) == 0 &&
               std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        g.reset();
        holder_done.store(1, std::memory_order_release);
    }) != nullptr;

    const bool spawned_waiter = sched.spawn([&] {
        auto* self = aura::serve::g_current_fiber;
        if (!self) {
            waiter_stage.store(-1, std::memory_order_release);
            return;
        }
        const auto wait_holder = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (holder_held.load(std::memory_order_acquire) == 0 &&
               std::chrono::steady_clock::now() < wait_holder)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        waiter_fd.store(self->eventfd(), std::memory_order_release);
        waiter_stage.store(1, std::memory_order_release);
        Fiber::yield(YieldReason::BlockingIO);
        waiter_force_before.store(self->is_force_safepoint_requested(), std::memory_order_relaxed);
        waiter_reason.store(static_cast<int>(self->last_yield_reason()), std::memory_order_relaxed);
        held_during_wake.store(aura_process_mutation_boundary_held_count(),
                               std::memory_order_relaxed);
        Fiber::check_gc_safepoint();
        waiter_force_after.store(self->is_force_safepoint_requested(), std::memory_order_relaxed);
        waiter_stage.store(2, std::memory_order_release);
    }) != nullptr;

    CHECK(spawned_holder && spawned_waiter, "6336: holder + waiter fibers spawned");
    std::thread runner([&] { sched.run(); });

    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while ((holder_held.load(std::memory_order_acquire) == 0 ||
            waiter_stage.load(std::memory_order_acquire) < 1) &&
           std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(holder_held.load(std::memory_order_acquire) == 1, "6336: holder acquired boundary");
    CHECK(waiter_stage.load(std::memory_order_acquire) >= 1, "6336: waiter published eventfd");

    const int fd = waiter_fd.load(std::memory_order_acquire);
    CHECK(fd >= 0, "6336: waiter eventfd valid");
    // Let the worker commit the Waiting park + re-arm epoll before the first
    // write (same discipline as the #5538 eventfd wakeup regression).
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    while (fd >= 0 && waiter_stage.load(std::memory_order_acquire) < 2 &&
           std::chrono::steady_clock::now() < deadline + std::chrono::seconds(10)) {
        const std::uint64_t one = 1;
        const ssize_t n = ::write(fd, &one, sizeof(one));
        (void)n;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    CHECK(waiter_stage.load(std::memory_order_acquire) == 2,
          "6336: waiter resumed and consumed force-safepoint");
    release_holder.store(1, std::memory_order_release);
    auto done_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (holder_done.load(std::memory_order_acquire) == 0 &&
           std::chrono::steady_clock::now() < done_deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    sched.stop();
    runner.join();

    CHECK(holder_done.load(std::memory_order_acquire) == 1, "6336: holder finished");
    CHECK(holder_ok.load(std::memory_order_acquire), "6336: holder owned outermost guard");
    CHECK(holder_yield_rejected.load(std::memory_order_acquire),
          "6336: holder BlockingIO yield rejected while guard live");
    const auto force1 = aura::serve::eventfd_wake_force_safepoint_total_v_read();
    CHECK(force1 > force0, "6336: eventfd wake under held boundary set force-safepoint");
    CHECK(waiter_force_before.load(std::memory_order_acquire),
          "6336: woken waiter observed pending force flag");
    CHECK(waiter_reason.load(std::memory_order_relaxed) ==
              static_cast<int>(YieldReason::BlockingIO),
          "6336: wake did not retag waiter as MutationBoundary");
    CHECK(held_during_wake.load(std::memory_order_acquire) > 0,
          "6336: holder boundary still held during waiter resume");
    CHECK(!waiter_force_after.load(std::memory_order_acquire),
          "6336: waiter cooperative edge consumed force flag");
    CHECK(aura_process_mutation_boundary_held_count() == 0,
          "6336: boundary held count cleared after holder exit");

    const auto sched_src = read_file("src/serve/scheduler.cpp");
    CHECK(sched_src.find("Issue #6336") != std::string::npos,
          "6336 AC1: scheduler cites clarified semantics");
    CHECK(sched_src.find("NOT a") != std::string::npos &&
              sched_src.find("delayed-resume gate") != std::string::npos,
          "6336 AC1: comment states wake is not a delayed-resume gate");
    CHECK(sched_src.find("#2200/#4721/#4853") != std::string::npos,
          "6336 AC1: comment states holder park-rejection proof");
    CHECK(sched_src.find("set_yield_reason(YieldReason::MutationBoundary)") == std::string::npos,
          "6336 AC1: wake never retags non-holder");

    apply_dev_audit_defaults();
}

} // namespace

int main() {
    eventfd_wake_holder_interleaving_test();
    std::println("\n=== test_eventfd_wake_mutation_boundary: {} passed, {} failed ===",
                 aura::test::g_passed, aura::test::g_failed);
    return aura::test::g_failed ? 1 : 0;
}
