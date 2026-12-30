// @category: unit
// @reason: Issue #6335 — ScopedParallel region-key mutation-log rollback isolation.
//
// AC1: two overlapping RegionExclusive guards, one commits and one fails; the
//      committed sibling's mutation-log record stays Committed.
// AC2: the failed region's own records are all rolled back.
// AC3: legacy key-0 rollback_to_size behavior is unchanged.
// AC4: regression runs clean under normal / ASAN / TSAN.

#include "test_harness.hpp"

#include "compiler/mutation_concurrency_health.hh"
#include "compiler/observability_metrics.h"
#include "compiler/typed_mutation_audit.h"
#include "core/fiber_context.hh"

#include <atomic>
#include <cstdint>
#include <memory>
#include <print>
#include <string>
#include <thread>

import std;
import aura.compiler.evaluator;
import aura.compiler.service;
import aura.compiler.value;
import aura.core.ast;

extern "C" void aura_test_reset_region_admit_state() noexcept;

namespace {

using aura::ast::MutationStatus;
using aura::compiler::CompilerService;
using aura::compiler::Evaluator;
using aura::compiler::MutationConcurrencyHealthSnapshot;

static void ac6335_dual_region_rollback_isolation() {
    std::println("\n--- #6335: region-key filtered mutation-log rollback ---");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    aura_test_reset_region_admit_state();
    aura::compiler::reset_mutation_concurrency_health_admit_for_test();
    MutationConcurrencyHealthSnapshot clean;
    aura::compiler::set_mutation_concurrency_health_admit_snapshot_for_test(clean);
    apply_dev_audit_defaults();
    CompilerService cs;
    CHECK(cs.eval("(mutate :set-concurrent-mutation-policy 1)").has_value(),
          "6335 AC1: opt-in ScopedParallel");
    CHECK(cs.eval("(set-code \"(define (ac6335-id x) x)\")").has_value(),
          "6335: install workspace definition");
    CHECK(cs.eval("(eval-current)").has_value(), "6335: eval workspace definition");
    Evaluator& ev = cs.evaluator();
    ev.set_workspace_region_concurrency_enabled(true);
    auto* flat = ev.workspace_flat();
    CHECK(flat != nullptr, "6335: workspace flat present");
    if (flat == nullptr) {
        apply_dev_audit_defaults();
        aura::compiler::reset_mutation_concurrency_health_admit_for_test();
        aura_test_reset_region_admit_state();
        return;
    }

    constexpr std::uint64_t key_a = 1;
    constexpr std::uint64_t key_b = 2;
    CHECK(Evaluator::workspace_region_shard(key_a) != Evaluator::workspace_region_shard(key_b),
          "6335: distinct shards");
    std::atomic<int> a_ready{0};
    std::atomic<int> b_done{0};
    bool a_region = false;
    bool b_region = false;
    std::string a_err;
    std::string b_err;

    // A enters first (its checkpoint is before B's record). B commits while
    // A is still live, then A appends and fails. The release/acquire handoff
    // gives TSAN a happens-before chain across the serialized FlatAST
    // operations while the two region guards genuinely overlap.
    std::thread ta([&] {
        std::unique_ptr<Evaluator::MutationBoundaryGuard> g;
        bool ok = true;
        auto gr = Evaluator::MutationBoundaryGuard::try_acquire_for_region(ev, key_a, 1, &ok);
        if (!gr || !*gr) {
            a_err = gr ? gr.error().message : "no-result";
        } else {
            g = std::move(*gr);
            a_region = g->is_region_mode();
        }
        a_ready.store(1, std::memory_order_release);
        if (!g)
            return;
        while (b_done.load(std::memory_order_acquire) == 0)
            std::this_thread::yield();
        flat->add_mutation_with_rollback(aura::ast::NULL_NODE, "ac6335-a-1", "Dyn", "Dyn", "a1",
                                         MutationStatus::Committed, 0, 0, 0, false);
        flat->add_mutation_with_rollback(aura::ast::NULL_NODE, "ac6335-a-2", "Dyn", "Dyn", "a2",
                                         MutationStatus::Committed, 0, 0, 0, false);
        g->mark_failed();
        g.reset();
    });

    std::thread tb([&] {
        while (a_ready.load(std::memory_order_acquire) == 0)
            std::this_thread::yield();
        bool ok = true;
        auto gr = Evaluator::MutationBoundaryGuard::try_acquire_for_region(ev, key_b, 1, &ok);
        if (!gr || !*gr) {
            b_err = gr ? gr.error().message : "no-result";
        } else {
            auto gb = std::move(*gr);
            b_region = gb->is_region_mode();
            flat->add_mutation_with_rollback(aura::ast::NULL_NODE, "ac6335-b-1", "Dyn", "Dyn", "b1",
                                             MutationStatus::Committed, 0, 0, 0, false);
            gb.reset();
        }
        b_done.store(1, std::memory_order_release);
    });
    ta.join();
    tb.join();

    CHECK(a_err.empty(), "6335 AC1: A acquires region guard");
    CHECK(b_err.empty(), "6335 AC1: B acquires region guard");
    CHECK(a_region && b_region, "6335 AC1: both guards are RegionExclusive");
    CHECK(aura::core::fiber_ctx::active().mutation_region_key == 0,
          "6335: guard dtor restores fiber region key");

    bool saw_a1 = false;
    bool saw_a2 = false;
    bool saw_b = false;
    MutationStatus a1_status = MutationStatus::RolledBack;
    MutationStatus a2_status = MutationStatus::RolledBack;
    MutationStatus b_status = MutationStatus::RolledBack;
    std::uint64_t a1_key = 0;
    std::uint64_t a2_key = 0;
    std::uint64_t b_key = 0;
    for (const auto& rec : flat->mutation_log_view()) {
        if (rec.operator_name == "ac6335-a-1") {
            saw_a1 = true;
            a1_status = rec.status;
            a1_key = rec.region_key;
        } else if (rec.operator_name == "ac6335-a-2") {
            saw_a2 = true;
            a2_status = rec.status;
            a2_key = rec.region_key;
        } else if (rec.operator_name == "ac6335-b-1") {
            saw_b = true;
            b_status = rec.status;
            b_key = rec.region_key;
        }
    }
    CHECK(saw_b && b_status == MutationStatus::Committed, "6335 AC1: sibling commit preserved");
    CHECK(b_key == key_b, "6335 AC1: sibling record carries its region key");
    CHECK(saw_a1 && a1_status == MutationStatus::RolledBack && a1_key == key_a,
          "6335 AC2: failed region record 1 rolled back");
    CHECK(saw_a2 && a2_status == MutationStatus::RolledBack && a2_key == key_a,
          "6335 AC2: failed region record 2 rolled back");

    std::println("\n--- #6335 AC3: legacy key-0 unfiltered rollback unchanged ---");
    const auto legacy_base = flat->mutation_log_size();
    flat->add_mutation_with_rollback(aura::ast::NULL_NODE, "ac6335-global-1", "Dyn", "Dyn", "g1",
                                     MutationStatus::Committed, 0, 0, 0, false);
    const auto rolled = flat->rollback_to_size(legacy_base);
    bool saw_global = false;
    MutationStatus global_status = MutationStatus::Committed;
    std::uint64_t global_key = 1;
    for (const auto& rec : flat->mutation_log_view()) {
        if (rec.operator_name == "ac6335-global-1") {
            saw_global = true;
            global_status = rec.status;
            global_key = rec.region_key;
        }
    }
    CHECK(rolled >= 1 && saw_global && global_status == MutationStatus::RolledBack,
          "6335 AC3: legacy rollback_to_size rolls global record");
    CHECK(global_key == 0, "6335 AC3: SingleWriter/global record region key is 0");

    apply_dev_audit_defaults();
    aura::compiler::reset_mutation_concurrency_health_admit_for_test();
    aura_test_reset_region_admit_state();
}

} // namespace

int main() {
    ac6335_dual_region_rollback_isolation();
    std::println("\n=== test_region_rollback_isolation: {} passed, {} failed ===",
                 aura::test::g_passed, aura::test::g_failed);
    return aura::test::g_failed ? 1 : 0;
}
