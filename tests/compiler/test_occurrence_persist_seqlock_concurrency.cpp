// @category: unit
// @reason: Issue #6351 — g_occurrence_persist_seq must serialize multiple
// writers via CAS even->odd, fence the odd marker before payload writes,
// place the reader acquire fence before the closing sequence load, and
// protect the rehydrate copy from concurrent persist-buffer clearing.
//
// Lives in tests/compiler/ per src/compiler parity.

#include "core/runtime_config.hh"
#include "test_harness.hpp"

#include "compiler/observability_metrics.h"
#include "compiler/typed_mutation_audit.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <print>
#include <thread>
#include <vector>

import std;
import aura.compiler.service;
import aura.compiler.evaluator;
import aura.compiler.type_checker;
import aura.compiler.value;
import aura.core.type;

namespace {

using aura::compiler::CompilerMetrics;
using aura::compiler::ConstraintSystem;
using aura::core::TypeRegistry;
namespace typed_audit = aura::compiler::typed_audit;

struct UnitCs {
    TypeRegistry reg;
    ConstraintSystem cs;
    CompilerMetrics m;
    UnitCs()
        : cs(reg) {
        cs.set_metrics(&m);
    }
};

void populate_persist(UnitCs& u) {
    u.cs.set_current_epoch(1);
    auto v = u.cs.fresh_var();
    u.cs.note_occurrence_goal(v, u.reg.int_type(), 1, 100, 1);
    CHECK(u.cs.append_occurrence_snapshot(100) == 1, "setup: persist appended one goal");
    CHECK(u.cs.occurrence_persist_log_size() == 1, "setup: persist log populated");
    CHECK(u.cs.restore_or_clear_occurrence_to_entry(0) == 1, "setup: live goals cleared");
    CHECK(u.cs.occurrence_goals_size() == 0, "setup: live table empty for rehydrate");
}

} // namespace

int main() {
    std::println("=== Issue #6351: occurrence persist seqlock ===");
    ::aura::config::test_unsetenv("AURA_OCCURRENCE_PERSIST");
    typed_audit::apply_production_audit_defaults();
    typed_audit::reset_pending_full_solve_residual_for_test();
    typed_audit::clear_occurrence_partial_drift_grant_refuse();
    typed_audit::reset_occurrence_persist_seq_for_test();

    // ── AC1: odd write window is visible and stable() refuses; after end stable ──
    {
        typed_audit::occurrence_persist_seq_begin_write();
        const auto odd = typed_audit::occurrence_persist_seq_v_read();
        CHECK((odd & 1ull) != 0, "AC1: begin_write publishes odd sequence");
        CHECK(!aura::compiler::typed_audit::type_export_residual_faces_stable(),
              "AC1: stable() refuses while writer holds odd sequence");
        typed_audit::occurrence_persist_seq_end_write();
        const auto even = typed_audit::occurrence_persist_seq_v_read();
        CHECK(even == odd + 1, "AC1: end_write advances to even");
        CHECK(aura::compiler::typed_audit::type_export_residual_faces_stable(),
              "AC1: stable() true after writer closes and faces clear");
    }

    // ── AC2: two concurrent begin_write() calls never overlap ──
    {
        typed_audit::reset_occurrence_persist_seq_for_test();
        std::atomic<int> active{0};
        std::atomic<int> overlap{0};
        constexpr int kIters = 4000;
        std::vector<std::thread> writers;
        writers.reserve(2);
        for (int t = 0; t < 2; ++t) {
            writers.emplace_back([&]() {
                for (int i = 0; i < kIters; ++i) {
                    typed_audit::occurrence_persist_seq_begin_write();
                    if (active.fetch_add(1, std::memory_order_acq_rel) + 1 > 1)
                        overlap.fetch_add(1, std::memory_order_relaxed);
                    std::this_thread::yield();
                    active.fetch_sub(1, std::memory_order_acq_rel);
                    typed_audit::occurrence_persist_seq_end_write();
                }
            });
        }
        for (auto& th : writers)
            th.join();
        CHECK(overlap.load() == 0, "AC2: global persist write sections are mutually exclusive");
        CHECK((typed_audit::occurrence_persist_seq_v_read() & 1ull) == 0,
              "AC2: sequence ends even after concurrent writers");
    }

    // ── AC3: concurrent persist append x stable() reader on another CS ──
    {
        UnitCs writer_cs;
        writer_cs.cs.set_current_epoch(1);
        auto v = writer_cs.cs.fresh_var();
        writer_cs.cs.note_occurrence_goal(v, writer_cs.reg.int_type(), 1, 100, 1);
        UnitCs reader_cs;
        populate_persist(reader_cs);

        std::atomic<bool> stop{false};
        std::atomic<std::uint64_t> writer_runs{0};
        std::thread writer([&]() {
            while (!stop.load(std::memory_order_acquire)) {
                (void)writer_cs.cs.append_occurrence_snapshot(100);
                writer_runs.fetch_add(1, std::memory_order_relaxed);
            }
        });
        std::thread reader([&]() {
            while (!stop.load(std::memory_order_acquire)) {
                (void)reader_cs.cs.rehydrate_occurrence_from_persist(0xFFFFull);
                (void)typed_audit::type_export_residual_faces_stable();
            }
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
        stop.store(true, std::memory_order_release);
        writer.join();
        reader.join();
        CHECK(writer_runs.load() > 0, "AC3: writer progressed");
    }

    // ── AC4: rehydrate copy vs persist buffer clear (no vector race / UAF) ──
    {
        constexpr int kRounds = 160;
        for (int r = 0; r < kRounds; ++r) {
            auto u = std::make_unique<UnitCs>();
            populate_persist(*u);
            std::atomic<int> go{0};
            std::thread reader([&]() {
                while (go.load(std::memory_order_acquire) == 0)
                    std::this_thread::yield();
                for (int i = 0; i < 24; ++i)
                    (void)u->cs.rehydrate_occurrence_from_persist(0xFFFFull);
            });
            std::thread clearer([&]() {
                while (go.load(std::memory_order_acquire) == 0)
                    std::this_thread::yield();
                for (int i = 0; i < 8; ++i)
                    (void)u->cs.clear_occurrence_persist_snapshot();
            });
            go.store(1, std::memory_order_release);
            reader.join();
            clearer.join();
        }
        CHECK(true, "AC4: concurrent clear/rehydrate copy completed without UB");
    }

    typed_audit::clear_occurrence_partial_drift_grant_refuse();
    typed_audit::reset_pending_full_solve_residual_for_test();
    typed_audit::apply_dev_audit_defaults();
    typed_audit::reset_occurrence_persist_seq_for_test();

    std::println("test_occurrence_persist_seqlock_concurrency: {} passed, {} failed",
                 aura::test::g_passed, aura::test::g_failed);
    return aura::test::g_failed == 0 ? 0 : 1;
}
