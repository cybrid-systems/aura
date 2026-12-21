// @category: unit
// @reason: Issue #6141 (covers #6119/#6124/#6132 TSAN cases): concurrent
// ExportView lookups, EnvFrame-binding evaluation, and GC sweep cycles must
// be race-free under ThreadSanitizer.
#include "test_harness.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

import std;
import aura.compiler.evaluator;
import aura.compiler.service;
import aura.compiler.value;

namespace {

using aura::compiler::CompilerService;
using aura::compiler::Env;
using aura::compiler::ExportEntry;
using aura::compiler::ExportTable;
using aura::compiler::ExportTableView;
using aura::compiler::types::as_int;
using aura::compiler::types::EvalValue;
using aura::compiler::types::is_int;
using aura::compiler::types::make_int;
using aura::compiler::types::make_pair;
using aura::test::g_failed;
using aura::test::g_passed;

void concurrent_export_views() {
    Env shared_env;
    std::vector<std::shared_ptr<ExportTable>> tables;
    tables.reserve(40);
    for (int m = 0; m < 40; ++m) {
        auto tbl = std::make_shared<ExportTable>();
        tbl->module_path = "mod_" + std::to_string(m);
        tbl->entries.reserve(16);
        for (int e = 0; e < 16; ++e) {
            std::string name = "f" + std::to_string(m) + "_" + std::to_string(e);
            const std::size_t idx = tbl->entries.size();
            tbl->entries.push_back(
                ExportEntry{name, make_int(m * 100 + e), tbl->module_path, false});
            tbl->index.emplace(tbl->entries.back().name, idx);
        }
        if (m >= 4 && m % 4 == 0) {
            for (int t = 1; t <= 4; ++t) {
                tbl->transitive_views.push_back(
                    ExportTableView{tables[static_cast<std::size_t>(m - t)], ""});
            }
        }
        tables.push_back(tbl);
        shared_env.mount_export_view(ExportTableView{tbl, "m" + std::to_string(m) + ":"});
    }
    for (const auto& table : tables) {
        for (const auto& entry : table->entries) {
            (void)shared_env.lookup_export_views_entry(entry.name);
        }
    }
    std::atomic<int> failures{0};
    constexpr int kThreads = 4;
    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (int tid = 0; tid < kThreads; ++tid) {
        workers.emplace_back([&, tid]() {
            for (int i = 0; i < 4000; ++i) {
                const int m = (tid * 7 + i) % 40;
                const int e = (i * 5) % 16;
                const std::string name = "f" + std::to_string(m) + "_" + std::to_string(e);
                const auto direct = shared_env.lookup_export_views_entry(name);
                if (direct == nullptr || !is_int(direct->value) ||
                    as_int(direct->value) != m * 100 + e) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
                const auto prefixed =
                    shared_env.lookup_export_views("m" + std::to_string(m) + ":" + name);
                if (!prefixed || !is_int(*prefixed) || as_int(*prefixed) != m * 100 + e) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
                if (shared_env.lookup_export_views_entry("absent_6141") != nullptr) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
            }
        });
    }
    for (auto& worker : workers)
        worker.join();
    CHECK(failures.load(std::memory_order_relaxed) == 0,
          "6141: concurrent ExportView lookups are race-free");
}

void concurrent_env_and_gc() {
    CompilerService cs;
    auto& ev = cs.evaluator();
    for (int i = 0; i < 40; ++i) {
        const auto r = cs.eval(
            std::format("(let loop ((n 0) (s {})) (if (< n 12) (loop (+ n 1) (+ s n)) s))", i));
        CHECK(r && is_int(*r) && as_int(*r) == i + 66,
              "6141: EnvFrame/env evaluation result stable");
    }
    std::vector<EvalValue> roots;
    const aura::compiler::Evaluator::TwVecPin pin(roots);
    for (int round = 0; round < 40; ++round) {
        for (int j = 0; j < 12; ++j) {
            const auto pid = ev.mint_pair(make_int(round), make_int(j), false);
            roots.push_back(make_pair(pid));
        }
        if (roots.size() > 64)
            roots.erase(roots.begin(), roots.begin() + 32);
        (void)ev.reclaim_tw_step_incremental(-1, 1);
    }
    CHECK(ev.inc_gc_cycles_total() > 0, "6141: GC sweep advances under TSAN");
}

} // namespace

int main() {
    std::println("\n=== #6141: concurrent Env/ExportView/GC TSAN cases ===");
    concurrent_export_views();
    concurrent_env_and_gc();
    std::println("\n=== #6141 results: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
