// @category: unit
// @reason: Issue #6028 - offload-backed adaptive compile queue: non-blocking
// enqueue, >=2 worker threads observed, all jobs completed, bounded queue.

#include "test_harness.hpp"

#include "compiler/adaptive_jit.hh"

#include <atomic>
#include <chrono>
#include <thread>

namespace ae = aura::compiler::adaptive;

int main() {
    using namespace std::chrono_literals;
    auto& queue = ae::compile_queue();
    const auto before = queue.stats();
    std::atomic<int> ran{0};
    const auto start_time = std::chrono::steady_clock::now();
    constexpr int kJobs = 48;
    for (int i = 0; i < kJobs; ++i) {
        const bool accepted = queue.submit([&ran]() {
            ran.fetch_add(1, std::memory_order_relaxed);
            std::this_thread::sleep_for(1ms);
        });
        CHECK(accepted, "compile queue accepts task");
    }
    const auto enqueue_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now() - start_time)
                                .count();
    CHECK(enqueue_ns < 10'000'000, "scheduler enqueues without waiting on compiles");
    queue.wait_idle();
    CHECK(ran.load() == kJobs, "all compile tasks ran");
    const auto after = queue.stats();
    CHECK(after.submitted - before.submitted >= static_cast<std::uint64_t>(kJobs),
          "submitted count");
    CHECK(after.completed - before.completed >= static_cast<std::uint64_t>(kJobs),
          "completed count");
    CHECK(after.worker_threads >= 2, "pool configured with >=2 workers");
    CHECK(after.worker_threads_used >= 2, "parallel compiles used >=2 pool threads");
    CHECK(after.rejected == before.rejected, "no tasks rejected under capacity");
    std::println("test_adaptive_compile_queue_6028: {}/{} passed", aura::test::g_passed,
                 aura::test::g_passed + aura::test::g_failed);
    return aura::test::g_failed == 0 ? 0 : 1;
}
