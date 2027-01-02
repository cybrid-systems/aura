// @category: unit
// @reason: Issue #4774 - aura::fiber_rt links standalone (no Evaluator / JIT).
//
// This binary links ONLY aura::fiber_rt (which pulls aura::core) - no
// aura_test_objects, no evaluator, no JIT, no reflect, no stub TU of its own.
// Before #4774 an embedder had to hand-roll a ucontext fiber because the
// serve Fiber / Scheduler only linked next to the Evaluator.
//   AC1: a Scheduler runs fibers that yield and resume on worker threads
//        (state survives two yields).
//   AC2: many fibers across 2 workers all complete.
//   AC3: a fiber body sees a fiber context: fiber_ctx::active() inside a body
//        is not the thread's plain fallback, and outside it is.
//   AC4: the Evaluator-side hooks are injectable: fiber.cpp's fiber-id
//        provider landed in the fiber_rt default slot, and the scheduler's
//        long-mutation hook was wired while the scheduler ran.
//   AC5: a plain thread's fallback Context is freed when the thread exits
//        (the CLI thread backend runs one std::thread per fiber, so a raw
//        thread_local pointer leaked ~0.5 KB per fiber:spawn).

#include "core/runtime_config.hh"
#include "core/fiber_context.hh"
#include "serve/fiber.h"
#include "serve/scheduler.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>

extern "C" {
using aura_fiber_rt_fiber_id_fn = std::uint64_t (*)();
using aura_fiber_rt_long_mutation_fn = void (*)(std::uint64_t, std::uint64_t);
aura_fiber_rt_fiber_id_fn aura_fiber_rt_current_fiber_id_fn() noexcept;
aura_fiber_rt_long_mutation_fn aura_fiber_rt_long_mutation_hook() noexcept;
}

namespace {
int g_pass = 0;
int g_fail = 0;
void check(bool ok, const char* what) {
    std::printf("  %s: %s\n", ok ? "PASS" : "FAIL", what);
    (ok ? g_pass : g_fail)++;
}

bool wait_for(const std::atomic<int>& v, int want) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (v.load() != want && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return v.load() == want;
}

void ac1_yield_resume() {
    std::printf("\n--- #4774 AC1: fiber yield/resume, no Evaluator linked ---\n");
    std::atomic<int> counter{0};
    aura::serve::Scheduler sched(1);
    sched.set_idle_auto_stop(false);
    sched.spawn([&counter] {
        counter.fetch_add(1);
        aura::serve::Fiber::yield();
        counter.fetch_add(10);
        aura::serve::Fiber::yield();
        counter.fetch_add(100);
    });
    std::thread io([&sched] { sched.run(); });
    const bool ok = wait_for(counter, 111);
    sched.stop();
    io.join();
    check(ok, "AC1: body state survives two yields (1+10+100 = 111)");
}

void ac2_many_fibers() {
    std::printf("\n--- #4774 AC2: 200 fibers on 2 workers ---\n");
    constexpr int kFibers = 200;
    std::atomic<int> done{0};
    aura::serve::Scheduler sched(2);
    sched.set_idle_auto_stop(false);
    for (int i = 0; i < kFibers; ++i) {
        sched.spawn([&done] {
            for (int k = 0; k < 3; ++k)
                aura::serve::Fiber::yield(aura::serve::YieldReason::Explicit);
            done.fetch_add(1);
        });
    }
    std::thread io([&sched] { sched.run(); });
    const bool ok = wait_for(done, kFibers);
    sched.stop();
    io.join();
    check(ok, "AC2: every fiber completed");
}

void ac3_fiber_context() {
    std::printf("\n--- #4774 AC3: fiber_ctx inside a body ---\n");
    namespace fc = aura::core::fiber_ctx;
    const fc::Context* outside = &fc::active();
    std::atomic<const fc::Context*> inside{nullptr};
    std::atomic<int> ran{0};
    aura::serve::Scheduler sched(1);
    sched.set_idle_auto_stop(false);
    sched.spawn([&] {
        inside.store(&fc::active());
        ran.store(1);
    });
    std::thread io([&sched] { sched.run(); });
    const bool ok = wait_for(ran, 1);
    sched.stop();
    io.join();
    check(ok && inside.load() != nullptr && inside.load() != outside,
          "AC3: the body ran on its own fiber context, not the caller's");
}

// FloatLocalArmGuard (#4524) pushes its arm stack before evaluating a call
// argument and pops it afterwards. That evaluation can suspend and the fiber
// can resume on another worker, so the stack must belong to the fiber.
// Two fibers alternate on one worker: each pushes its own arm, yields, and
// must still see its own arm on resume. A thread_local stack fails this.
[[gnu::noinline]] std::thread::id current_os_thread_id() noexcept {
    return std::this_thread::get_id();
}

void float_local_arm_follows_fiber() {
    std::printf("\n--- FloatLocalArmGuard stack is fiber-bound ---\n");
    namespace fc = aura::core::fiber_ctx;
    std::atomic<int> step{0};
    std::atomic<int> bad{0};
    std::atomic<int> done{0};
    auto push = [](std::uint32_t n) {
        auto& c = fc::active();
        if (c.float_local_arm_depth < 16)
            c.float_local_arm_nodes[c.float_local_arm_depth++] = n;
    };
    auto top_is = [](std::uint32_t n) {
        const auto& c = fc::active_fresh();
        return c.float_local_arm_depth > 0 &&
               c.float_local_arm_nodes[c.float_local_arm_depth - 1] == n;
    };
    aura::serve::Scheduler sched(1);
    sched.set_idle_auto_stop(false);
    sched.spawn([&] {
        if (fc::active_fresh().float_local_arm_depth != 0)
            bad.fetch_add(1);
        push(11);
        step.store(1);
        while (step.load() < 2)
            aura::serve::Fiber::yield();
        if (!top_is(11) || fc::active_fresh().float_local_arm_depth != 1)
            bad.fetch_add(1);
        --fc::active_fresh().float_local_arm_depth;
        if (fc::active_fresh().float_local_arm_depth != 0)
            bad.fetch_add(1);
        done.fetch_add(1);
    });
    sched.spawn([&] {
        while (step.load() < 1)
            aura::serve::Fiber::yield();
        if (fc::active_fresh().float_local_arm_depth != 0)
            bad.fetch_add(1);
        push(22);
        step.store(2);
        aura::serve::Fiber::yield();
        if (!top_is(22) || fc::active_fresh().float_local_arm_depth != 1)
            bad.fetch_add(1);
        --fc::active_fresh().float_local_arm_depth;
        done.fetch_add(1);
    });
    std::thread io([&sched] { sched.run(); });
    const bool ok = wait_for(done, 2);
    sched.stop();
    io.join();
    check(ok && bad.load() == 0,
          "float-local arm stack stays with its fiber across yields on a shared worker");

    // Multi-worker migration: push distinct arm stacks on fibers, park them,
    // and resume each fiber on a different worker thread so every fiber
    // migrates across OS threads while its arm stack is live.
    std::atomic<int> mig_bad{0};
    std::atomic<int> mig_done{0};
    std::atomic<int> migrated{0};
    aura::serve::Scheduler msched(4);
    msched.set_idle_auto_stop(false);
    constexpr int kMigFibers = 16;
    std::atomic<aura::serve::Fiber*> parked[kMigFibers]{};
    for (int f = 0; f < kMigFibers; ++f) {
        msched.spawn([&, f] {
            const auto tag = static_cast<std::uint32_t>(100 + f);
            const auto start_tid = current_os_thread_id();
            if (fc::active_fresh().float_local_arm_depth != 0)
                mig_bad.fetch_add(1);
            push(tag);
            auto* self = aura::serve::g_current_fiber;
            self->set_state(aura::serve::FiberState::Waiting);
            parked[f].store(self, std::memory_order_release);
            aura::serve::Fiber::yield(aura::serve::YieldReason::Explicit);
            if (current_os_thread_id() != start_tid)
                migrated.fetch_add(1);
            if (!top_is(tag) || fc::active_fresh().float_local_arm_depth != 1)
                mig_bad.fetch_add(1);
            --fc::active_fresh().float_local_arm_depth;
            if (fc::active_fresh().float_local_arm_depth != 0)
                mig_bad.fetch_add(1);
            mig_done.fetch_add(1);
        });
    }
    std::thread mio([&msched] { msched.run(); });
    for (int f = 0; f < kMigFibers; ++f) {
        while (parked[f].load(std::memory_order_acquire) == nullptr)
            std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    // Wait briefly for the originating workers to finish switching off the
    // parked fibers before re-enqueuing each on a different worker.
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    for (int f = 0; f < kMigFibers; ++f) {
        aura::serve::Fiber* fb = parked[f].load(std::memory_order_acquire);
        const int target = (f + 1) % 4;
        fb->set_state(aura::serve::FiberState::Ready);
        msched.worker(target)->enqueue(fb);
    }
    const bool mok = wait_for(mig_done, kMigFibers);
    msched.stop();
    mio.join();
    check(mok && mig_bad.load() == 0 && migrated.load() > 0,
          "float-local arm stack survives cross-worker migration");
}

void ac4_hooks() {
    std::printf("\n--- #4774 AC4: injectable Evaluator-side hooks ---\n");
    check(aura_fiber_rt_current_fiber_id_fn() != nullptr,
          "AC4: fiber.cpp installed its fiber-id provider into the fiber_rt slot");
    std::atomic<int> ran{0};
    std::atomic<bool> wired{false};
    aura::serve::Scheduler sched(1);
    sched.set_idle_auto_stop(false);
    sched.spawn([&] {
        wired.store(aura_fiber_rt_long_mutation_hook() != nullptr);
        ran.store(1);
    });
    std::thread io([&sched] { sched.run(); });
    const bool ok = wait_for(ran, 1);
    sched.stop();
    io.join();
    check(ok && wired.load(), "AC4: the running scheduler wired its long-mutation hook");
}
// Issue #5527: one yield+resume pair per loop. Workers come from
// AURA_5527_WORKERS (default 1). Pair count from AURA_5527_N (default 1e6).
void bench_a() {
    const char* nenv = std::getenv("AURA_5527_N");
    const char* wenv = std::getenv("AURA_5527_WORKERS");
    const int pairs = nenv ? std::atoi(nenv) : 1000000;
    const int workers = wenv ? std::atoi(wenv) : 1;
    const int nworkers = workers < 1 ? 1 : workers;
    const int nfiber = nworkers;
    const int each = pairs / nfiber;
    std::atomic<int> done{0};
    aura::serve::Scheduler sched(static_cast<std::size_t>(nworkers));
    sched.set_idle_auto_stop(false);
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < nfiber; ++i) {
        sched.spawn([&done, each] {
            for (int k = 0; k < each; ++k)
                aura::serve::Fiber::yield();
            done.fetch_add(1, std::memory_order_release);
        });
    }
    std::thread io([&sched] { sched.run(); });
    const bool ok = wait_for(done, nfiber);
    const auto t1 = std::chrono::steady_clock::now();
    sched.stop();
    io.join();
    const double sec = std::chrono::duration<double>(t1 - t0).count();
    const double per_pair_ns = (sec * 1e9) / static_cast<double>(each * nfiber);
    std::printf("5527 bench workers=%d fibers=%d pairs=%d ok=%d sec=%.6f ns_per_pair=%.1f\n",
                nworkers, nfiber, each * nfiber, ok ? 1 : 0, sec, per_pair_ns);
}

void ac5_plain_context_freed_at_thread_exit() {
    std::printf("\n--- AC5: plain fallback Context freed at thread exit ---\n");
    using namespace aura::core::fiber_ctx;
    const std::uint64_t live0 = aura_fiber_ctx_plain_live();
    const std::uint64_t made0 = aura_fiber_ctx_plain_total();
    constexpr int kThreads = 64;
    for (int i = 0; i < kThreads; ++i) {
        std::thread t([] { (void)active().treg_top; });
        t.join();
    }
    check(aura_fiber_ctx_plain_total() - made0 == kThreads,
          "each plain thread created its own fallback Context");
    check(aura_fiber_ctx_plain_live() == live0,
          "every fallback Context was freed when its thread exited");
}
} // namespace

int main() {
    std::printf("=== Issue #4774: aura::fiber_rt standalone embed ===\n");
    // Issue #3586: an unarmed multi-worker pool is refused outside a sandbox
    // decision; this host takes the documented escape for AC2.
    ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
    if (std::getenv("AURA_5527_BENCH")) {
        bench_a();
        return 0;
    }
    ac1_yield_resume();
    ac2_many_fibers();
    ac3_fiber_context();
    float_local_arm_follows_fiber();
    ac4_hooks();
    ac5_plain_context_freed_at_thread_exit();
    std::printf("\n=== Results: %d passed, %d failed ===\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
