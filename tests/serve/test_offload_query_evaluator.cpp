// @category: unit
// @reason: Issue #5844 — concurrent offload jobs must not leave the
// process-wide scheduler-hook evaluator on a destroyed Evaluator.
//
// Each offload job builds a private CompilerService on its pool thread. Its
// Evaluator used to be published to g_scheduler_stats_evaluator and restored
// on teardown with a blind store of the value seen at construction. Two jobs
// whose lifetimes overlap (A built, B built, A gone, B gone) then restored the
// fallback to A after A was destroyed, and the serve worker's next resume read
// A's freed ArenaGroup (test_offload hung in dist arm64).
//
//   AC1: a private service publishes only to its own thread's slot; another
//        thread (empty slot) still sees the session Evaluator.
//   AC2: after the overlapping A/B lifetimes the process-wide fallback is the
//        session Evaluator again, never A or B.
//   AC3: a non-private nested service still publishes process-wide and gives
//        the slot back on teardown (pre-#5844 behaviour kept).

#include "test_harness.hpp"

#include "compiler/messaging_bridge.h"
#include "compiler/stats_registry_suppress.h"

#include <condition_variable>
#include <mutex>
#include <optional>
#include <print>
#include <thread>

import std;
import aura.compiler.evaluator;
import aura.compiler.service;

namespace {

using aura::compiler::CompilerService;
using aura::compiler::Evaluator;

// The fallback as a thread with an empty slot sees it (the serve worker).
const Evaluator* fallback_from_fresh_thread() {
    const Evaluator* seen = nullptr;
    std::thread([&] { seen = Evaluator::get_query_evaluator(); }).join();
    return seen;
}

// Same scope shape as offload_job.cpp's PrivateEvalScope.
struct PrivateScope {
    bool prev_suppress = false;
    PrivateScope() {
        aura::messaging::set_offload_private_eval(true);
        prev_suppress = aura::compiler::set_stats_registration_suppressed(true);
    }
    ~PrivateScope() {
        aura::compiler::set_stats_registration_suppressed(prev_suppress);
        aura::messaging::set_offload_private_eval(false);
    }
    PrivateScope(const PrivateScope&) = delete;
    PrivateScope& operator=(const PrivateScope&) = delete;
    PrivateScope(PrivateScope&&) = delete;
    PrivateScope& operator=(PrivateScope&&) = delete;
};

// Steps run in a fixed order across the two job threads.
struct Sequencer {
    std::mutex mu;
    std::condition_variable cv;
    int step = 0;
    void wait_for(int s) {
        std::unique_lock lock(mu);
        cv.wait(lock, [&] { return step >= s; });
    }
    void advance_to(int s) {
        {
            std::lock_guard lock(mu);
            step = s;
        }
        cv.notify_all();
    }
};

void overlapping_private_jobs(const Evaluator* session) {
    Sequencer seq;
    const Evaluator* a_ptr = nullptr;
    const Evaluator* b_ptr = nullptr;
    const Evaluator* a_own_slot = nullptr;
    const Evaluator* while_both_live = nullptr;

    std::thread job_a([&] {
        PrivateScope scope;
        std::optional<CompilerService> a;
        a.emplace();
        a_ptr = &a->evaluator();
        a_own_slot = Evaluator::get_query_evaluator();
        seq.advance_to(1);
        seq.wait_for(2); // B is built
        a.reset();       // A goes first
        seq.advance_to(3);
    });
    std::thread job_b([&] {
        seq.wait_for(1);
        PrivateScope scope;
        std::optional<CompilerService> b;
        b.emplace();
        b_ptr = &b->evaluator();
        while_both_live = fallback_from_fresh_thread();
        seq.advance_to(2);
        seq.wait_for(3); // A is gone
        b.reset();
        seq.advance_to(4);
    });
    job_a.join();
    job_b.join();

    CHECK(a_own_slot == a_ptr, "AC1: private job sees its own Evaluator on its thread");
    CHECK(while_both_live == session, "AC1: private jobs do not replace the process-wide fallback");
    const Evaluator* after = fallback_from_fresh_thread();
    CHECK(after == session, "AC2: fallback is the session Evaluator after A then B end");
    CHECK(after != a_ptr && after != b_ptr, "AC2: fallback never names a destroyed job Evaluator");
}

void nested_public_service_restores(const Evaluator* session) {
    const Evaluator* inner_ptr = nullptr;
    const Evaluator* while_inner = nullptr;
    std::thread([&] {
        CompilerService inner;
        inner_ptr = &inner.evaluator();
        while_inner = fallback_from_fresh_thread();
    }).join();
    CHECK(while_inner == inner_ptr, "AC3: a non-private service still publishes process-wide");
    CHECK(fallback_from_fresh_thread() == session,
          "AC3: the non-private service hands the slot back on teardown");
}

} // namespace

int main() {
    CompilerService session;
    const Evaluator* session_ev = &session.evaluator();
    CHECK(fallback_from_fresh_thread() == session_ev, "setup: session is the fallback");
    overlapping_private_jobs(session_ev);
    nested_public_service_restores(session_ev);
    std::println("test_offload_query_evaluator: {} passed, {} failed", aura::test::g_passed,
                 aura::test::g_failed);
    return aura::test::g_failed == 0 ? 0 : 1;
}
