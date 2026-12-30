// @category: unit
// @reason: Issue #6333 — fiber:join inside a real MutationBoundary releases the
// hold and fails closed instead of spinning on rejected Fiber::yield (which
// starved same-worker children on single-worker schedulers and deadlocked
// multi-worker children needing workspace_mtx_).
//
//   AC1: real MutationBoundary + fiber:join releases hold, fails closed, and
//        yields without rejected-yield spin
//   AC2: single-worker (both serve-async BlockingIO and scheduler-fiber Explicit
//        paths) completes promptly without starving the same-worker child
//   AC3: multi-worker child needing workspace_mtx_ (mutate:rebind) completes
//        without deadlock
//   AC4: no-boundary fiber:join and soft orch window (#4853) remain unchanged
//   AC5: regression tests with built-in timeout watchdog registered in build

#include "core/runtime_config.hh"
#include "test_harness.hpp"

#include "compiler/messaging_bridge.h"
#include "serve/fiber.h"
#include "serve/scheduler.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <print>
#include <thread>
#include <unistd.h>

extern "C" std::size_t aura_evaluator_mutation_boundary_depth();
extern "C" int aura_orch_agent_body_try_acquire_ex(int register_soft_boundary);
extern "C" void aura_orch_agent_body_release_guard();

import std;
import aura.compiler.evaluator;
import aura.compiler.service;
import aura.compiler.value;

namespace {

using aura::compiler::CompilerService;
using aura::compiler::Evaluator;
using aura::compiler::types::as_int;
using aura::compiler::types::is_int;
using aura::serve::Fiber;
using aura::serve::Scheduler;
using aura::test::g_failed;
using aura::test::g_passed;

struct MessagingBridgeGuard {
    MessagingBridgeGuard() = default;
    MessagingBridgeGuard(const MessagingBridgeGuard&) = delete;
    MessagingBridgeGuard& operator=(const MessagingBridgeGuard&) = delete;
    ~MessagingBridgeGuard() {
        aura::messaging::g_fiber_spawn = nullptr;
        aura::messaging::g_fiber_lookup = nullptr;
        aura::messaging::g_fiber_yield = nullptr;
        aura::messaging::g_current_compiler_service = nullptr;
    }
};

void install_scheduler_bridge(CompilerService& cs, Scheduler& sched, bool install_yield_and_lookup,
                              int forced_child_affinity = -1) {
    aura::messaging::g_current_compiler_service = &cs;
    aura::messaging::g_fiber_spawn = [&sched,
                                      forced_child_affinity](std::function<void()> fn) -> int64_t {
        int aff = forced_child_affinity;
        if (aff < 0) {
            aff = 0;
            if (aura::serve::g_current_fiber) {
                const int parent_aff = aura::serve::g_current_fiber->affinity();
                if (parent_aff >= 0)
                    aff = parent_aff;
                else {
                    aura::serve::g_current_fiber->set_affinity(0);
                    aff = 0;
                }
            }
        }
        auto* svc = static_cast<aura::compiler::CompilerService*>(
            aura::messaging::g_current_compiler_service);
        void* ev = svc ? static_cast<void*>(&svc->evaluator()) : nullptr;
        return aura::serve::spawn_with_pinned_body(sched, ev, std::move(fn), aff);
    };
    if (install_yield_and_lookup) {
        aura::messaging::g_fiber_lookup = +[](int64_t fid) -> void* {
            return static_cast<void*>(
                aura::serve::g_scheduler
                    ? aura::serve::g_scheduler->fiber_by_id(static_cast<std::uint64_t>(fid))
                    : nullptr);
        };
        aura::messaging::g_fiber_yield = []() {
            if (aura::serve::g_current_fiber)
                aura::serve::Fiber::yield();
        };
    } else {
        aura::messaging::g_fiber_lookup = nullptr;
        aura::messaging::g_fiber_yield = nullptr;
    }
}

// AC1 + AC2a: Single-worker serve-async path (BlockingIO park).
void test_single_worker_serve_async_real_boundary() {
    std::println(
        "\n--- #6333 Test 1: Single-worker serve-async real MutationBoundary x fiber:join ---");
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "warm eval");
    auto& ev = cs.evaluator();

    Scheduler sched(1);
    MessagingBridgeGuard bridge_guard;
    install_scheduler_bridge(cs, sched, /*install_yield_and_lookup=*/true,
                             /*forced_child_affinity=*/0);

    const auto rej_before = Fiber::yield_while_mutation_held_total();
    bool guard_ok = true;
    bool acquired = false;
    bool depth_zero_after_join = false;
    bool held_false_after_join = false;
    int64_t join_val = -1;

    sched.spawn_with_affinity(
        [&]() {
            auto g = Evaluator::MutationBoundaryGuard::try_acquire(ev, /*pending=*/1, &guard_ok);
            acquired = g.has_value();
            if (!g)
                return;
            auto r = cs.eval("(fiber:join (fiber:spawn (lambda () (+ 20 22))))");
            if (r && is_int(*r))
                join_val = as_int(*r);
            depth_zero_after_join = (aura_evaluator_mutation_boundary_depth() == 0);
            held_false_after_join = !ev.mutation_boundary_held();
        },
        0);
    sched.run();

    const auto rej_after = Fiber::yield_while_mutation_held_total();
    CHECK(acquired, "6333/T1: acquired real MutationBoundaryGuard");
    CHECK(join_val == 42, "6333/T1: same-worker child ran and fiber:join returned 42");
    CHECK(!guard_ok, "6333/T1: in-flight mutation marked fail-closed");
    CHECK(depth_zero_after_join, "6333/T1: boundary depth dropped to 0 before/after join");
    CHECK(held_false_after_join, "6333/T1: mutation_boundary_held cleared before/after join");
    CHECK(rej_after == rej_before, "6333/T1: zero rejected-yield spins");
}

// AC1 + AC2b: Single-worker scheduler-fiber Explicit-yield path (g_fiber_yield == nullptr).
void test_single_worker_explicit_yield_real_boundary() {
    std::println(
        "\n--- #6333 Test 2: Single-worker Explicit-yield real MutationBoundary x fiber:join ---");
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "warm eval");
    auto& ev = cs.evaluator();

    Scheduler sched(1);
    MessagingBridgeGuard bridge_guard;
    install_scheduler_bridge(cs, sched, /*install_yield_and_lookup=*/false,
                             /*forced_child_affinity=*/0);

    const auto rej_before = Fiber::yield_while_mutation_held_total();
    bool guard_ok = true;
    bool acquired = false;
    bool depth_zero_after_join = false;
    int64_t join_val = -1;

    sched.spawn_with_affinity(
        [&]() {
            auto g = Evaluator::MutationBoundaryGuard::try_acquire(ev, /*pending=*/1, &guard_ok);
            acquired = g.has_value();
            if (!g)
                return;
            auto r = cs.eval("(fiber:join (fiber:spawn (lambda () (+ 30 47))))");
            if (r && is_int(*r))
                join_val = as_int(*r);
            depth_zero_after_join = (aura_evaluator_mutation_boundary_depth() == 0);
        },
        0);
    sched.run();

    const auto rej_after = Fiber::yield_while_mutation_held_total();
    CHECK(acquired, "6333/T2: acquired real MutationBoundaryGuard");
    CHECK(join_val == 77, "6333/T2: same-worker child ran and fiber:join returned 77");
    CHECK(!guard_ok, "6333/T2: in-flight mutation marked fail-closed");
    CHECK(depth_zero_after_join, "6333/T2: boundary depth dropped to 0");
    CHECK(rej_after == rej_before, "6333/T2: zero rejected-yield spins");
}

// AC3: Multi-worker deadlock prevention — child on worker 1 needs workspace_mtx_.
void test_multi_worker_child_needs_workspace_mtx() {
    std::println(
        "\n--- #6333 Test 3: Multi-worker real MutationBoundary x child workspace_mtx_ ---");
    CompilerService cs;
    cs.set_code("(define (target-6333) 10)");
    CHECK(cs.eval_current().has_value(), "define target-6333");
    auto& ev = cs.evaluator();

    Scheduler sched(2);
    MessagingBridgeGuard bridge_guard;
    install_scheduler_bridge(cs, sched, /*install_yield_and_lookup=*/true,
                             /*forced_child_affinity=*/1);

    const auto rej_before = Fiber::yield_while_mutation_held_total();
    const auto dv_before = ev.defuse_version_snapshot();
    bool parent_ok = true;
    bool parent_acquired = false;
    int64_t join_val = -1;

    sched.spawn_with_affinity(
        [&]() {
            auto g = Evaluator::MutationBoundaryGuard::try_acquire(ev, /*pending=*/1, &parent_ok);
            parent_acquired = g.has_value();
            if (!g)
                return;
            // Child runs on worker 1 and executes mutate:rebind which requires workspace_mtx_.
            auto r = cs.eval("(fiber:join (fiber:spawn (lambda () "
                             "(begin (mutate:rebind 'target-6333 '(lambda () 99)) 99))))");
            if (r && is_int(*r))
                join_val = as_int(*r);
        },
        0);
    sched.run();

    const auto rej_after = Fiber::yield_while_mutation_held_total();
    CHECK(parent_acquired, "6333/T3: parent acquired real MutationBoundaryGuard");
    CHECK(join_val == 99,
          "6333/T3: child acquired workspace_mtx_, rebound target-6333, returned 99");
    CHECK(!parent_ok, "6333/T3: parent mutation marked fail-closed");
    CHECK(ev.defuse_version_snapshot() > dv_before,
          "6333/T3: child mutation acquired workspace_mtx_ and bumped defuse_version");
    CHECK(rej_after == rej_before, "6333/T3: zero rejected-yield spins");
}

// AC4: No-boundary fiber:join and soft orch window (#4853) remain unchanged.
void test_no_boundary_and_soft_orch_window_unchanged() {
    std::println("\n--- #6333 Test 4: No-boundary & soft orch window (#4853) unchanged ---");
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "warm eval");

    // 4a: No boundary (serve-async path)
    {
        Scheduler sched(1);
        MessagingBridgeGuard bridge_guard;
        install_scheduler_bridge(cs, sched, /*install_yield_and_lookup=*/true,
                                 /*forced_child_affinity=*/0);
        int64_t join_val = -1;
        sched.spawn_with_affinity(
            [&]() {
                auto r = cs.eval("(fiber:join (fiber:spawn (lambda () (+ 11 31))))");
                if (r && is_int(*r))
                    join_val = as_int(*r);
            },
            0);
        sched.run();
        CHECK(join_val == 42, "6333/T4a: no-boundary fiber:join returns 42");
    }

    // 4b: Soft orch window (#4853, real_depth == 0, Explicit yield path)
    {
        Scheduler sched(1);
        MessagingBridgeGuard bridge_guard;
        install_scheduler_bridge(cs, sched, /*install_yield_and_lookup=*/false,
                                 /*forced_child_affinity=*/0);
        const auto rej_before = Fiber::yield_while_mutation_held_total();
        int64_t join_val = -1;
        bool soft_active_before = false;
        bool soft_active_after = false;
        bool real_depth_zero = false;
        sched.spawn_with_affinity(
            [&]() {
                if (aura_orch_agent_body_try_acquire_ex(1) != 0)
                    return;
                auto* self = aura::serve::g_current_fiber;
                soft_active_before = self && self->orch_agent_boundary_active();
                auto r = cs.eval("(fiber:join (fiber:spawn (lambda () (+ 50 5))))");
                if (r && is_int(*r))
                    join_val = as_int(*r);
                soft_active_after = self && self->orch_agent_boundary_active();
                real_depth_zero = self && (self->mutation_safety_snapshot().real_depth == 0);
                aura_orch_agent_body_release_guard();
            },
            0);
        sched.run();
        const auto rej_after = Fiber::yield_while_mutation_held_total();
        CHECK(soft_active_before, "6333/T4b: soft orch window active before join");
        CHECK(join_val == 55, "6333/T4b: soft orch window fiber:join returns 55");
        CHECK(soft_active_after, "6333/T4b: soft orch window remains active after join");
        CHECK(real_depth_zero, "6333/T4b: soft orch window real_depth stays 0");
        CHECK(rej_after == rej_before, "6333/T4b: zero rejected-yield spins in soft orch window");
    }
}

} // namespace

int main() {
    ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
    std::atomic<bool> done{false};
    std::jthread watchdog([&done]() {
        for (int i = 0; i < 300; ++i) {
            if (done.load(std::memory_order_acquire))
                return;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        std::println(stderr, "FATAL: test_fiber_join_mutation_boundary timed out (>30s)!");
        _exit(99);
    });

    test_single_worker_serve_async_real_boundary();
    test_single_worker_explicit_yield_real_boundary();
    test_multi_worker_child_needs_workspace_mtx();
    test_no_boundary_and_soft_orch_window_unchanged();

    done.store(true, std::memory_order_release);
    std::println("\n=== test_fiber_join_mutation_boundary: {} passed, {} failed ===", g_passed,
                 g_failed);
    return g_failed ? 1 : 0;
}
