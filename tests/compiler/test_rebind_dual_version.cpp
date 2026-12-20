// @category: unit
// @reason: Issue #6105 (I7): BEAM-style Current/Old dual-version atomic function
//          table, in-flight call safety, #6032 precise invalidation, offload:*
//          background re-specialization, #6034 deferred reclamation, and
//          end-to-end mutate:rebind incremental fast path.
#include "compiler/dual_version_table.hh"
#include "compiler/module_fingerprint.hh"
#include "core/runtime_config.hh"

#include <atomic>
#include <cassert>
#include <cstdint>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

import std;
import aura.compiler.service;
import aura.compiler.value;

namespace {

using aura::compiler::CompilerService;
using aura::compiler::rebind_rt::DualVersionTable;
using aura::compiler::rebind_rt::PublishRequest;
using aura::compiler::types::as_int;
using aura::compiler::types::is_int;

struct ReclaimTracker {
    std::atomic<std::uint64_t> callbacks{0};
    std::atomic<std::uint64_t> last_version{0};
    std::atomic<std::uint64_t> total_bytes{0};
};

void on_test_reclaim(std::uint64_t version, std::uint64_t code_bytes, void* ctx) noexcept {
    auto* tracker = static_cast<ReclaimTracker*>(ctx);
    if (tracker == nullptr)
        return;
    tracker->callbacks.fetch_add(1, std::memory_order_relaxed);
    tracker->last_version.store(version, std::memory_order_relaxed);
    tracker->total_bytes.fetch_add(code_bytes, std::memory_order_relaxed);
}

void test_dual_version_lifecycle_and_deferred_reclaim() {
    DualVersionTable table;
    ReclaimTracker tracker;

    // Publish v1
    PublishRequest r1;
    r1.name = "score";
    r1.interface_hash = 0x1001;
    r1.body_hash = aura::compiler::fingerprint::compute_body_hash("(lambda (x) (+ x 1))");
    r1.value_bits = 101;
    r1.native_code_bytes = 512;
    r1.trigger_background_respec = false;
    r1.on_reclaim = &on_test_reclaim;
    r1.reclaim_ctx = &tracker;
    const auto p1 = table.publish(r1);
    assert(p1.version == 1);
    assert(!p1.same_body_skipped);

    // Same normalized body (extra whitespace/comments) -> early cutoff
    PublishRequest r1_dup = r1;
    r1_dup.body_hash =
        aura::compiler::fingerprint::compute_body_hash("  ;; comment\n (lambda (x) (+ x 1))  ");
    const auto p1_dup = table.publish(r1_dup);
    assert(p1_dup.same_body_skipped);
    assert(p1_dup.version == 1);

    // Pin v1 with an in-flight call
    auto g1 = table.enter_call("score");
    assert(g1.valid());
    assert(g1.version() == 1);
    assert(g1.value_bits() == 101);

    // Publish v2 (same interface, new body): v1 becomes old, v2 becomes current
    PublishRequest r2 = r1;
    r2.body_hash = aura::compiler::fingerprint::compute_body_hash("(lambda (x) (+ x 2))");
    r2.value_bits = 202;
    r2.native_code_bytes = 640;
    const auto p2 = table.publish(r2);
    assert(p2.version == 2);
    assert(p2.previous_version == 1);
    assert(!p2.interface_changed);

    // New caller immediately sees v2 while g1 still holds v1
    auto g2 = table.enter_call("score");
    assert(g2.valid());
    assert(g2.version() == 2);
    assert(g2.value_bits() == 202);
    assert(g1.version() == 1);
    assert(table.old_version("score") != nullptr);
    assert(table.old_version("score")->version == 1);
    assert(tracker.callbacks.load() == 0);

    // Publish v3 while g1 is STILL in-flight: v1 moves to deferred retirement queue
    PublishRequest r3 = r1;
    r3.interface_hash = 0x2002;
    r3.body_hash = aura::compiler::fingerprint::compute_body_hash("(lambda (x y) (+ x y))");
    r3.value_bits = 303;
    r3.native_code_bytes = 768;
    const auto p3 = table.publish(r3);
    assert(p3.version == 3);
    assert(p3.interface_changed);
    assert(tracker.callbacks.load() == 0);
    assert(table.stats().retired_pending == 1);

    // Release g1 -> v1 is automatically reclaimed (#6034 deferred reclamation)
    g1.release();
    assert(tracker.callbacks.load() == 1);
    assert(tracker.last_version.load() == 1);
    assert(tracker.total_bytes.load() == 512);
    assert(table.stats().retired_pending == 0);
    assert(table.stats().reclaimed_total == 1);
    assert(table.stats().reclaimed_code_bytes == 512);

    g2.release();
    const auto st = table.stats();
    assert(st.publishes_total == 3);
    assert(st.early_cutoff_same_body_total == 1);
    assert(st.interface_unchanged_fast_path_total == 2);
    assert(st.interface_changed_cascade_total == 1);
}

void test_concurrent_readers_and_rapid_rebind() {
    DualVersionTable table;
    constexpr int kReaderThreads = 4;
    constexpr int kRebinds = 160;
    std::atomic<bool> done{false};
    std::atomic<std::uint64_t> reads_ok{0};

    PublishRequest init;
    init.name = "hot_fn";
    init.interface_hash = 0xabc;
    init.body_hash = 1;
    init.value_bits = 1000;
    init.trigger_background_respec = false;
    (void)table.publish(init);

    std::vector<std::thread> readers;
    readers.reserve(kReaderThreads);
    for (int t = 0; t < kReaderThreads; ++t) {
        readers.emplace_back([&] {
            std::uint64_t last_seen = 0;
            while (!done.load(std::memory_order_acquire)) {
                auto guard = table.enter_call("hot_fn");
                if (guard.valid()) {
                    const std::uint64_t v = guard.version();
                    const std::uint64_t bits = guard.value_bits();
                    assert(bits == v * 1000);
                    assert(v >= last_seen);
                    last_seen = v;
                    reads_ok.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }

    for (int i = 2; i <= kRebinds + 1; ++i) {
        PublishRequest req;
        req.name = "hot_fn";
        req.interface_hash = 0xabc;
        req.body_hash = static_cast<std::uint64_t>(i);
        req.value_bits = static_cast<std::uint64_t>(i) * 1000;
        req.native_code_bytes = 256;
        req.trigger_background_respec = (i % 10 == 0);
        (void)table.publish(req);
    }

    done.store(true, std::memory_order_release);
    for (auto& th : readers)
        th.join();

    table.drain_background_for_test();
    (void)table.reclaim_retired();

    const auto st = table.stats();
    assert(reads_ok.load() > 0);
    assert(st.retired_pending == 0);
    assert(st.reclaimed_total == static_cast<std::uint64_t>(kRebinds - 1));
    assert(st.bg_respec_submitted == st.bg_respec_completed);
    assert(st.bg_respec_submitted > 0);
}

void test_end_to_end_mutate_rebind_fast_path() {
    ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
    auto& global_tbl = DualVersionTable::global();
    global_tbl.reset_for_test();

    CompilerService svc;
    auto r0 = svc.eval("(set-code \"(define f (lambda (x) (+ x 1)))\n"
                       "(define caller (lambda (x) (+ (f x) 10)))\")\n"
                       "(eval-current)\n"
                       "(typecheck-current)\n"
                       "(caller 5)");
    assert(r0.has_value());
    assert(is_int(*r0) && as_int(*r0) == 16);

    // 1. Same-signature body change -> fast path publish
    auto r1 = svc.eval("(mutate :rebind \"f\" \"(lambda (x) (+ x 2))\" \"v2\")\n"
                       "(caller 5)");
    assert(r1.has_value());
    assert(is_int(*r1) && as_int(*r1) == 17);
    const auto st1 = global_tbl.stats();
    assert(st1.publishes_total >= 1);
    assert(st1.interface_unchanged_fast_path_total >= 1);
    const auto ver_after_r1 = global_tbl.current_version("f");
    assert(ver_after_r1 != nullptr);
    const std::uint64_t v1_num = ver_after_r1->version;

    // 2. Identical body (comments/whitespace only) -> same-body early-cutoff
    auto r2 = svc.eval("(mutate :rebind \"f\" \";; noop\n(lambda (x) (+ x 2))\" \"same\")\n"
                       "(caller 5)");
    assert(r2.has_value());
    assert(is_int(*r2) && as_int(*r2) == 17);
    const auto st2 = global_tbl.stats();
    assert(st2.early_cutoff_same_body_total >= 1);
    assert(global_tbl.current_version("f")->version == v1_num);

    // 3. Failed rebind (parse error) must NOT advance DualVersionTable or corrupt state
    auto r_bad = svc.eval("(mutate :rebind \"f\" \"(lambda (x) (+ x\" \"bad\")");
    (void)r_bad;
    assert(global_tbl.current_version("f")->version == v1_num);
    auto r_after_bad = svc.eval("(caller 5)");
    assert(r_after_bad.has_value());
    assert(is_int(*r_after_bad) && as_int(*r_after_bad) == 17);

    // 4. Another same-signature body change -> version advances to v2, old is v1
    auto r3 = svc.eval("(mutate :rebind \"f\" \"(lambda (x) (+ x 10))\" \"v3\")\n"
                       "(caller 5)");
    assert(r3.has_value());
    assert(is_int(*r3) && as_int(*r3) == 25);
    assert(global_tbl.current_version("f")->version == v1_num + 1);
    assert(global_tbl.old_version("f") != nullptr);
    assert(global_tbl.old_version("f")->version == v1_num);

    global_tbl.drain_background_for_test();
}

} // namespace

int main() {
    test_dual_version_lifecycle_and_deferred_reclaim();
    test_concurrent_readers_and_rapid_rebind();
    test_end_to_end_mutate_rebind_fast_path();
    std::cout << "test_rebind_dual_version: ALL PASSED\n";
    return 0;
}
