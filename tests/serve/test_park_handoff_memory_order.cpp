// @category: unit
// @reason: Issue #6348 — Fiber park/wake hand-off is a Dekker pattern
// (write Intend / publish ready, then read the other side). Without seq_cst
// fences on both sides arm64 can lose the wake. Also the offload await early
// break path must restore FiberState::Running after cancelling the hand-off.
//
// Lives in tests/serve/ per src/serve parity.

#include "test_harness.hpp"

#include "offload/offload_service.h"
#include "offload/offload_pool.h"
#include "serve/fiber.h"
#include "serve/scheduler.h"

#include <array>
#include <cerrno>
#include <cstdio>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>
#include <utility>
#include <memory>
#include <print>
#include <string_view>
#include <thread>
#include <vector>

#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

using aura::serve::Fiber;
using aura::serve::FiberState;
using aura::serve::Scheduler;

bool wait_atomic(const std::atomic<int>& value, int expected, int timeout_ms = 8000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (value.load(std::memory_order_acquire) < expected) {
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

// Simulated park/wake Dekker handshake on the session park cell.
// One thread publishes Intend then checks ready; the other publishes ready
// then calls note_park_handoff_ready(). Every round must be observed by at
// least one side (ready before Intend, or note sees Intend/Parked and owes).
void test_park_handoff_dekker_stress() {
    std::println("\n--- #6348: park handoff Dekker lost-wake stress ---");
    auto fiber = std::make_unique<Fiber>([]() {});
    constexpr int kRounds = 12000;

    std::atomic<std::uint64_t> round_start{0};
    std::atomic<int> finished{0};
    std::atomic<bool> ready{false};
    std::atomic<bool> woke{false};
    std::atomic<std::uint64_t> lost{0};

    std::thread suspender([&]() {
        for (int r = 1; r <= kRounds; ++r) {
            while (round_start.load(std::memory_order_acquire) < static_cast<std::uint64_t>(r))
                std::this_thread::yield();
            fiber->begin_park_handoff();
            if (ready.load(std::memory_order_acquire)) {
                fiber->cancel_park_handoff();
                woke.store(true, std::memory_order_release);
            } else {
                const bool requeued = fiber->commit_park_handoff();
                if (requeued)
                    woke.store(true, std::memory_order_release);
            }
            finished.fetch_add(1, std::memory_order_acq_rel);
        }
    });
    std::thread waker([&]() {
        for (int r = 1; r <= kRounds; ++r) {
            while (round_start.load(std::memory_order_acquire) < static_cast<std::uint64_t>(r))
                std::this_thread::yield();
            ready.store(true, std::memory_order_seq_cst);
            if (fiber->note_park_handoff_ready())
                woke.store(true, std::memory_order_release);
            finished.fetch_add(1, std::memory_order_acq_rel);
        }
    });

    for (int r = 1; r <= kRounds; ++r) {
        ready.store(false, std::memory_order_relaxed);
        woke.store(false, std::memory_order_relaxed);
        finished.store(0, std::memory_order_release);
        round_start.store(static_cast<std::uint64_t>(r), std::memory_order_release);
        while (finished.load(std::memory_order_acquire) < 2)
            std::this_thread::yield();
        if (!woke.load(std::memory_order_acquire)) {
            lost.fetch_add(1, std::memory_order_relaxed);
            break;
        }
    }
    suspender.join();
    waker.join();
    CHECK(lost.load() == 0, "park handoff: no lost wake across Dekker rounds");
}

// fd readiness arriving tight against wait_fd's park.
void test_wait_fd_lost_wake_stress() {
    std::println("\n--- #6348: wait_fd ready-vs-park stress ---");
    auto sched = std::make_unique<Scheduler>(4);
    sched->set_idle_auto_stop(false);
    std::thread runner([&] { sched->run(); });

    constexpr int kWaiters = 48;
    std::vector<std::array<int, 2>> pipes(static_cast<std::size_t>(kWaiters));
    for (auto& p : pipes) {
        CHECK(::pipe(p.data()) == 0, "pipe created");
    }
    std::atomic<int> ready_count{0};
    Scheduler* sched_ptr = sched.get();
    for (int i = 0; i < kWaiters; ++i) {
        auto* p = &pipes[static_cast<std::size_t>(i)];
        sched->spawn([p, &ready_count, sched_ptr]() {
            const auto st = sched_ptr->wait_fd((*p)[0], EPOLLIN, 3000, nullptr, nullptr, nullptr);
            if (st == aura::serve::FdWaitStatus::Ready)
                ready_count.fetch_add(1, std::memory_order_relaxed);
        });
    }
    std::thread writer([&]() {
        const char x = 'x';
        for (int i = 0; i < kWaiters; ++i) {
            if ((i % 3) == 0)
                std::this_thread::yield();
            const ssize_t w = ::write(pipes[static_cast<std::size_t>(i)][1], &x, 1);
            (void)w;
        }
    });
    const bool all = wait_atomic(ready_count, kWaiters, 8000);
    writer.join();
    CHECK(all, "wait_fd: every waiter observed readiness (no lost wake)");
    sched->stop();
    runner.join();
    for (auto& p : pipes) {
        ::close(p[0]);
        ::close(p[1]);
    }
}

// Offload completion tight against await, plus early-break Running restore.
void test_offload_await_early_break_and_stress() {
    std::println("\n--- #6348: offload await early-break state + completion stress ---");
    auto sched = std::make_unique<Scheduler>(4);
    sched->set_idle_auto_stop(false);
    aura::offload::OffloadPool::Config cfg;
    cfg.threads = 2;
    cfg.queue_cap = 128;
    aura::offload::OffloadService::instance().start(sched.get(), cfg);
    std::thread runner([&] { sched->run(); });

    constexpr int kFibers = 32;
    constexpr int kIters = 12;
    std::atomic<int> done_iters{0};
    std::atomic<int> bad_state{0};
    for (int f = 0; f < kFibers; ++f) {
        sched->spawn([&]() {
            auto* self = aura::serve::g_current_fiber;
            auto input = std::make_shared<aura::offload::SnapshotInput>();
            input->source = "(+ 1 2)";
            for (int i = 0; i < kIters; ++i) {
                auto sub = aura::offload::OffloadService::instance().submit(
                    [](const aura::offload::SnapshotInput&, std::stop_token) {
                        aura::offload::Result r;
                        r.artifact = "ok";
                        return r;
                    },
                    input);
                if (sub.status == aura::offload::SubmitStatus::Accepted) {
                    aura::offload::OffloadService::instance().await(sub.ticket);
                    if (self->state() != FiberState::Running)
                        bad_state.fetch_add(1, std::memory_order_relaxed);
                }
                done_iters.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    const auto dl = std::chrono::steady_clock::now() + std::chrono::seconds(12);
    while (done_iters.load(std::memory_order_acquire) < kFibers * kIters &&
           std::chrono::steady_clock::now() < dl) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK(done_iters.load() == kFibers * kIters, "offload: all awaits completed (no hang)");
    CHECK(bad_state.load() == 0, "offload: state Running across await paths");

    // Race a nonterminal ticket against await_for's early-break check.
    // A ticket that turns terminal between the first terminal check and the
    // post-state-check load breaks out before yield; state must be Running.
    auto ticket = std::make_shared<aura::offload::Ticket>();
    ticket->status.store(aura::offload::Status::Running, std::memory_order_release);
    std::atomic<bool> stop_waker{false};
    std::thread waker([&]() {
        while (!stop_waker.load(std::memory_order_acquire)) {
            ticket->status.store(aura::offload::Status::Running, std::memory_order_release);
            std::this_thread::yield();
            ticket->status.store(aura::offload::Status::Done, std::memory_order_release);
            std::this_thread::yield();
        }
    });
    std::atomic<int> toggle_done{0};
    std::atomic<int> toggle_bad{0};
    sched->spawn([&]() {
        auto* self = aura::serve::g_current_fiber;
        for (int i = 0; i < 120; ++i) {
            (void)aura::offload::OffloadService::instance().await_for(ticket,
                                                                      std::chrono::milliseconds(1));
            if (self->state() != FiberState::Running)
                toggle_bad.fetch_add(1, std::memory_order_relaxed);
        }
        toggle_done.store(1, std::memory_order_release);
    });
    const auto dl2 = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    while (toggle_done.load(std::memory_order_acquire) == 0 &&
           std::chrono::steady_clock::now() < dl2) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    stop_waker.store(true, std::memory_order_release);
    waker.join();
    CHECK(toggle_done.load() == 1, "offload: early-break toggle loop completed");
    CHECK(toggle_bad.load() == 0, "offload: early break leaves state Running");

    sched->stop();
    runner.join();
    aura::offload::OffloadService::instance().stop();
    sched.reset();
}

[[gnu::noinline]] Fiber* fresh_current_fiber() noexcept {
    return aura::serve::g_current_fiber;
}

[[gnu::noinline]] aura::serve::WorkerContext* fresh_worker_ctx() noexcept {
    return aura::serve::g_worker_ctx;
}

// A fiber that yields can resume on another worker. Everything after the
// resume must use that worker's TLS, and a newly spawned fiber must already
// be registered when its first offload completion arrives.
void test_offload_migration_keeps_current_fiber() {
    std::println("\n--- offload migration: current fiber and worker context ---");
    auto sched = std::make_unique<Scheduler>(4);
    sched->set_idle_auto_stop(false);
    aura::offload::OffloadPool::Config cfg;
    cfg.threads = 2;
    cfg.queue_cap = 128;
    aura::offload::OffloadService::instance().start(sched.get(), cfg);
    std::thread runner([&] { sched->run(); });

    constexpr int kFibers = 32;
    constexpr int kIters = 8;
    std::atomic<int> done{0};
    std::atomic<int> bad_fiber{0};
    std::atomic<int> bad_worker{0};
    std::atomic<int> unregistered{0};
    std::mutex ctx_mu;
    std::map<std::thread::id, aura::serve::WorkerContext*> contexts;
    Scheduler* sp = sched.get();

    for (int index = 0; index < kFibers; ++index) {
        auto body = [index, sp, &done, &bad_fiber, &bad_worker, &unregistered, &ctx_mu,
                     &contexts]() {
            Fiber* self = fresh_current_fiber();
            const auto self_id = aura_fiber_current_id();
            if (sp->fiber_by_id(self_id) != self)
                unregistered.fetch_add(1, std::memory_order_relaxed);
            auto input = std::make_shared<aura::offload::SnapshotInput>();
            input->source = "(+ 1 2)";
            for (int i = 0; i < kIters; ++i) {
                if ((i + index) % 3 == 0)
                    Fiber::yield(aura::serve::YieldReason::Explicit);
                else if ((i + index) % 3 == 1)
                    Fiber::yield();

                auto sub = aura::offload::OffloadService::instance().submit(
                    [](const aura::offload::SnapshotInput&, std::stop_token) {
                        aura::offload::Result r;
                        r.artifact = "ok";
                        return r;
                    },
                    input);
                if (fresh_current_fiber() != self)
                    bad_fiber.fetch_add(1, std::memory_order_relaxed);
                if (sub.status == aura::offload::SubmitStatus::Accepted) {
                    if (sub.ticket->fiber_id != self_id) {
                        // Awaiting through another fiber's identity would
                        // corrupt that fiber; record the failure and stop.
                        bad_fiber.fetch_add(1, std::memory_order_relaxed);
                        done.fetch_add(1, std::memory_order_release);
                        return;
                    }
                    if (i % 2 == 0)
                        aura::offload::OffloadService::instance().await(sub.ticket);
                    else
                        (void)aura::offload::OffloadService::instance().await_for(
                            sub.ticket, std::chrono::milliseconds(7000));
                }
                if (fresh_current_fiber() != self)
                    bad_fiber.fetch_add(1, std::memory_order_relaxed);

                const auto thread = std::this_thread::get_id();
                auto* ctx = fresh_worker_ctx();
                {
                    std::scoped_lock lock(ctx_mu);
                    auto [it, inserted] = contexts.emplace(thread, ctx);
                    if (ctx == nullptr || (!inserted && it->second != ctx))
                        bad_worker.fetch_add(1, std::memory_order_relaxed);
                    for (const auto& [other_thread, other_ctx] : contexts) {
                        if (other_thread != thread && other_ctx == ctx) {
                            bad_worker.fetch_add(1, std::memory_order_relaxed);
                            break;
                        }
                    }
                }
            }
            done.fetch_add(1, std::memory_order_release);
        };
        if (index % 8 == 7)
            (void)sched->spawn_with_affinity(std::move(body), index % 4);
        else
            (void)sched->spawn(std::move(body));
    }

    CHECK(wait_atomic(done, kFibers, 8000), "offload migration: every fiber completed");
    CHECK(bad_fiber.load() == 0, "offload migration: current fiber is the executing fiber");
    CHECK(bad_worker.load() == 0, "offload migration: worker context belongs to current thread");
    CHECK(unregistered.load() == 0,
          "offload migration: spawned fibers are registered before running");

    sched->stop();
    runner.join();
    aura::offload::OffloadService::instance().stop();
    sched.reset();
}

// CI runners often give the process a readable stdin pipe, whereas a local
// run from /dev/null never delivers a stdin event. A generic wake of an
// offload waiter and the offload completion must have a single owner.
void test_offload_wake_has_single_owner() {
    std::println("\n--- offload park: one owner across completion and generic wakes ---");
    auto fiber = std::make_unique<Fiber>([]() {});
    CHECK(fiber->claim_alternative_wake(), "non-offload park: generic wake allowed");

    // Generic wake first, then the offload completion.
    fiber->begin_offload_park_handoff();
    CHECK(!fiber->commit_offload_park_handoff(), "offload park committed");
    CHECK(fiber->claim_alternative_wake(), "generic wake claims the offload park");
    CHECK(!fiber->note_offload_park_ready(),
          "offload completion does not enqueue after a generic wake");
    CHECK(!fiber->claim_alternative_wake(), "second generic wake does not enqueue");
    fiber->cancel_offload_park_handoff();

    // Offload completion first, then a generic wake.
    fiber->begin_offload_park_handoff();
    CHECK(!fiber->commit_offload_park_handoff(), "offload park committed again");
    CHECK(fiber->note_offload_park_ready(), "offload completion claims the parked fiber");
    CHECK(!fiber->claim_alternative_wake(),
          "generic wake does not enqueue after the offload completion");
    fiber->cancel_offload_park_handoff();

    // Generic wake while the fiber is still switching out: worker requeues.
    fiber->begin_offload_park_handoff();
    CHECK(!fiber->claim_alternative_wake(), "generic wake during yield is deferred");
    CHECK(fiber->commit_offload_park_handoff(), "worker requeues the deferred generic wake");
    CHECK(!fiber->note_offload_park_ready(),
          "offload completion does not enqueue after the worker requeued");
    fiber->cancel_offload_park_handoff();

    // Concurrent generic wake and offload completion: exactly one enqueues.
    constexpr int kRounds = 2000;
    std::atomic<int> requested{0};
    std::atomic<int> completed{0};
    std::atomic<int> wins{0};
    std::thread other([&]() {
        for (int round = 1; round <= kRounds; ++round) {
            while (requested.load(std::memory_order_acquire) < round)
                std::this_thread::yield();
            if (fiber->note_offload_park_ready())
                wins.fetch_add(1, std::memory_order_relaxed);
            completed.store(round, std::memory_order_release);
        }
    });
    int bad = 0;
    for (int round = 1; round <= kRounds; ++round) {
        fiber->begin_offload_park_handoff();
        (void)fiber->commit_offload_park_handoff();
        wins.store(0, std::memory_order_relaxed);
        requested.store(round, std::memory_order_release);
        if (fiber->claim_alternative_wake())
            wins.fetch_add(1, std::memory_order_relaxed);
        while (completed.load(std::memory_order_acquire) < round)
            std::this_thread::yield();
        if (wins.load(std::memory_order_acquire) != 1)
            ++bad;
        fiber->cancel_offload_park_handoff();
    }
    other.join();
    CHECK(bad == 0, "concurrent generic wake and offload completion enqueue exactly once");
}

void test_offload_with_readable_stdin() {
    std::println("\n--- offload migration with readable stdin (pipe and closed socket) ---");
    for (int mode = 0; mode < 2; ++mode) {
        int fds[2] = {-1, -1};
        const int made = mode == 0 ? ::pipe(fds) : ::socketpair(AF_UNIX, SOCK_STREAM, 0, fds);
        CHECK(made == 0, "readable stdin descriptors created");
        if (made != 0)
            continue;
        const char byte = 'x';
        const ssize_t written = ::write(fds[1], &byte, 1);
        CHECK(written == 1, "readable stdin input written");
        if (mode == 1) {
            ::close(fds[1]);
            fds[1] = -1;
        }
        (void)std::fflush(nullptr);
        const pid_t child = ::fork();
        if (child == 0) {
            if (::dup2(fds[0], STDIN_FILENO) < 0)
                ::_exit(126);
            if (fds[0] != STDIN_FILENO)
                ::close(fds[0]);
            if (fds[1] >= 0)
                ::close(fds[1]);
            char self[] = "/proc/self/exe";
            char arg[] = "--readable-stdin-child";
            char* args[] = {self, arg, nullptr};
            ::execv("/proc/self/exe", args);
            ::_exit(127);
        }
        ::close(fds[0]);
        if (fds[1] >= 0)
            ::close(fds[1]);
        int status = 0;
        pid_t waited = -1;
        if (child > 0) {
            do {
                waited = ::waitpid(child, &status, 0);
            } while (waited < 0 && errno == EINTR);
        }
        CHECK(child > 0 && waited == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
              mode == 0 ? "offload test passes with readable pipe on stdin"
                        : "offload test passes with closed socket on stdin");
    }
}

} // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::string_view(argv[1]) == "--readable-stdin-child") {
        test_offload_await_early_break_and_stress();
        test_offload_migration_keeps_current_fiber();
        std::println("test_park_handoff_memory_order: {} passed, {} failed", aura::test::g_passed,
                     aura::test::g_failed);
        return aura::test::g_failed == 0 ? 0 : 1;
    }
    std::println("=== Issue #6348: park/wake handoff memory order + state restore ===");
    test_park_handoff_dekker_stress();
    bool dekker_only = false;
    for (int i = 1; i < argc; ++i) {
        if (std::string_view(argv[i]) == "--dekker-only")
            dekker_only = true;
    }
    if (!dekker_only) {
        test_wait_fd_lost_wake_stress();
        test_offload_await_early_break_and_stress();
        test_offload_migration_keeps_current_fiber();
        test_offload_wake_has_single_owner();
        test_offload_with_readable_stdin();
    }
    std::println("test_park_handoff_memory_order: {} passed, {} failed", aura::test::g_passed,
                 aura::test::g_failed);
    return aura::test::g_failed == 0 ? 0 : 1;
}
