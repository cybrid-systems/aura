// @category: unit
// @reason: Issue #6132 - verify concurrent reader lifetime protection on
// EnvFrameLookupCache (#6119) and safe value-copying API on
// Env::lookup_export_views_entry (#6124) without returning raw snapshot pointers.
#include "test_harness.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

import std;
import aura.core.ast;
import aura.compiler.evaluator;
import aura.compiler.value;

namespace {

using aura::ast::StringPool;
using aura::ast::SymId;
using aura::compiler::Env;
using aura::compiler::EnvFrame;
using aura::compiler::EnvFrameLookupCache;
using aura::compiler::ExportEntry;
using aura::compiler::ExportTable;
using aura::compiler::ExportTableView;
using aura::compiler::types::as_int;
using aura::compiler::types::is_int;
using aura::compiler::types::make_int;
using aura::test::g_failed;
using aura::test::g_passed;

// AC3: lookup_export_views_entry 不得返回指向快照内部的裸指针
static_assert(
    !std::is_pointer_v<decltype(std::declval<const Env&>().lookup_export_views_entry(""))>,
    "lookup_export_views_entry must not return raw pointer");
static_assert(std::is_same_v<decltype(std::declval<const Env&>().lookup_export_views_entry("")),
                             std::optional<ExportEntry>>,
              "lookup_export_views_entry must return std::optional<ExportEntry>");

void ac1_env_frame_reader_guard_blocks_reset() {
    std::println("\n--- #6132 AC1: EnvFrameLookupCache::reset() drains active ReaderGuard ---");
    StringPool pool;
    EnvFrame frame;
    frame.pool_ = &pool;
    for (int i = 0; i < 64; ++i) {
        const std::string name = "var_" + std::to_string(i);
        frame.bind(name, make_int(1000 + i));
    }

    // 预热索引
    auto warm = frame.lookup_local_name_only("var_32");
    CHECK(warm && is_int(*warm) && as_int(*warm) == 1032, "warmup lookup_local_name_only hit");

    std::atomic<bool> guard_acquired{false};
    std::atomic<bool> release_guard{false};
    std::atomic<bool> reset_finished{false};

    std::thread reader([&]() {
        auto guard = frame.lookup_index_cache().read();
        CHECK(static_cast<bool>(guard), "index present under ReadGuard");
        guard_acquired.store(true, std::memory_order_release);
        while (!release_guard.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        // 在读者释放前，reset 不得完成（旧索引仍存活）
        CHECK(!reset_finished.load(std::memory_order_acquire),
              "reset must wait until active ReaderGuard releases");
        auto slot = guard->lookup_name(frame.bindings_, "var_32");
        CHECK(slot.has_value() && as_int(frame.bindings_[*slot].second) == 1032,
              "index remains valid throughout ReaderGuard lifetime");
    });

    while (!guard_acquired.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }

    std::thread writer([&]() {
        frame.invalidate_lookup_index();
        reset_finished.store(true, std::memory_order_release);
    });

    ::aura::test::pause_for(std::chrono::milliseconds(15));
    CHECK(!reset_finished.load(std::memory_order_acquire),
          "reset blocked while ReaderGuard is active");
    release_guard.store(true, std::memory_order_release);

    reader.join();
    writer.join();
    CHECK(reset_finished.load(std::memory_order_acquire),
          "reset completed cleanly after ReaderGuard released");
}

void ac2_env_frame_concurrent_lookup_and_invalidate() {
    std::println("\n--- #6132 AC2: EnvFrame concurrent lookup vs invalidate/copy-assign ---");
    StringPool pool;
    EnvFrame frame;
    frame.pool_ = &pool;
    constexpr int kCount = 80;
    std::vector<std::string> names;
    std::vector<SymId> syms;
    names.reserve(kCount);
    syms.reserve(kCount);
    for (int i = 0; i < kCount; ++i) {
        names.push_back("k_" + std::to_string(i));
        syms.push_back(pool.intern(names.back()));
        frame.bind(names.back(), make_int(i * 10 + 7));
    }

    std::atomic<bool> stop{false};
    std::atomic<std::int64_t> bad_reads{0};
    std::atomic<std::int64_t> ok_reads{0};

    constexpr int kReaders = 4;
    std::vector<std::thread> readers;
    readers.reserve(kReaders);
    for (int r = 0; r < kReaders; ++r) {
        readers.emplace_back([&, r]() {
            int i = r;
            while (!stop.load(std::memory_order_relaxed)) {
                const std::size_t idx = static_cast<std::size_t>(i % kCount);
                auto v1 = frame.lookup_local_name_only(names[idx]);
                auto v2 = frame.lookup_local_by_symid(syms[idx]);
                const std::int64_t expect = static_cast<std::int64_t>(idx) * 10 + 7;
                if (!v1 || !is_int(*v1) || as_int(*v1) != expect || !v2 || !is_int(*v2) ||
                    as_int(*v2) != expect) {
                    bad_reads.fetch_add(1, std::memory_order_relaxed);
                } else {
                    ok_reads.fetch_add(1, std::memory_order_relaxed);
                }
                ++i;
            }
        });
    }

    // 写者反复触发 invalidate_lookup_index()，强制读者与失效/重建并发竞争。
    // 门槛取读者实际完成量（同 AC3）：重载 runner 上 600 轮可能在读者获得
    // 调度前就跑完，ok_reads 停在 0 造成假阴性。
    int round = 0;
    do {
        frame.invalidate_lookup_index();
        if ((round & 7) == 0)
            std::this_thread::yield();
        ++round;
    } while (round < 600 || ok_reads.load(std::memory_order_relaxed) < 4096);
    stop.store(true, std::memory_order_relaxed);
    for (auto& t : readers)
        t.join();

    CHECK(bad_reads.load() == 0, "zero corrupted reads during concurrent invalidate");
    CHECK(ok_reads.load() > 1000, "readers completed substantial concurrent lookups");
}

void ac3_export_views_concurrent_detach_and_lookup() {
    std::println("\n--- #6132 AC3: lookup_export_views(_entry) concurrent detach & rebuild ---");
    Env env;
    constexpr int kMods = 24;
    std::vector<std::shared_ptr<ExportTable>> tables;
    tables.reserve(kMods);
    for (int m = 0; m < kMods; ++m) {
        auto tbl = std::make_shared<ExportTable>();
        tbl->module_path = "mod_" + std::to_string(m);
        for (int e = 0; e < 16; ++e) {
            std::string name = "m" + std::to_string(m) + "_s" + std::to_string(e);
            const std::size_t idx = tbl->entries.size();
            tbl->entries.push_back(
                ExportEntry{name, make_int(m * 100 + e), tbl->module_path, false});
            tbl->index.emplace(tbl->entries.back().name, idx);
        }
        // 公共符号用于验证卸载后回退到未卸载模块
        const std::size_t sidx = tbl->entries.size();
        tbl->entries.push_back(ExportEntry{"shared_sym", make_int(m + 1), tbl->module_path, false});
        tbl->index.emplace(tbl->entries.back().name, sidx);
        tables.push_back(tbl);
        env.mount_export_view(ExportTableView{tbl, ""});
    }

    // 预热导出视图索引
    auto e0 = env.lookup_export_views_entry("m0_s0");
    CHECK(e0.has_value() && e0->name == "m0_s0" && as_int(e0->value) == 0,
          "lookup_export_views_entry returns valid copied ExportEntry");

    std::atomic<bool> stop{false};
    std::atomic<std::int64_t> bad_reads{0};
    std::atomic<std::int64_t> ok_reads{0};

    constexpr int kReaders = 4;
    std::vector<std::thread> readers;
    readers.reserve(kReaders);
    for (int r = 0; r < kReaders; ++r) {
        readers.emplace_back([&, r]() {
            int i = r;
            while (!stop.load(std::memory_order_relaxed)) {
                // 模块 0 永不卸载，必须始终可读
                auto v0 = env.lookup_export_views("m0_s3");
                if (!v0 || !is_int(*v0) || as_int(*v0) != 3) {
                    bad_reads.fetch_add(1, std::memory_order_relaxed);
                } else {
                    ok_reads.fetch_add(1, std::memory_order_relaxed);
                }
                // 高编号模块会在后台反复 detach/reattach，验证值拷贝不会 UAF
                if ((i & 3) == 0) {
                    auto entry = env.lookup_export_views_entry("shared_sym");
                    if (!entry || !is_int(entry->value) || as_int(entry->value) < 1 ||
                        as_int(entry->value) > kMods) {
                        bad_reads.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                ++i;
            }
        });
    }

    // 反复卸载高编号模块，触发 DetachedFallback 与 rebuild_export_view_index。
    // 以读者实际完成量而非固定轮数为门槛，避免重载 runner 上 30 轮在读者
    // 获得调度前就结束而造成假阴性。
    int round = 0;
    do {
        for (int m = kMods - 1; m >= 1; --m) {
            tables[static_cast<std::size_t>(m)]->detached.store(true, std::memory_order_release);
            if ((m & 3) == 0)
                std::this_thread::yield();
        }
        for (int m = 1; m < kMods; ++m) {
            tables[static_cast<std::size_t>(m)]->detached.store(false, std::memory_order_release);
        }
        ++round;
        std::this_thread::yield();
    } while (round < 30 || ok_reads.load(std::memory_order_relaxed) < 4096);
    stop.store(true, std::memory_order_relaxed);
    for (auto& t : readers)
        t.join();

    CHECK(bad_reads.load() == 0, "zero corrupted reads during concurrent export detach/rebuild");
    CHECK(ok_reads.load() > 1000, "export readers completed substantial concurrent lookups");
}

void ac4_hot_path_microbench() {
    std::println("\n--- #6132 AC4: hot-path microbench (3 runs median) ---");
    StringPool pool;
    EnvFrame frame;
    frame.pool_ = &pool;
    std::array<SymId, 5> syms{};
    for (int i = 0; i < 64; ++i) {
        std::string n = "b_" + std::to_string(i);
        SymId s = pool.intern(n);
        frame.bind(n, make_int(i + 1));
        if (i < 5)
            syms[static_cast<std::size_t>(i)] = s;
    }
    (void)frame.lookup_local_by_symid(syms[0]);

    constexpr int kIters = 40000;
    std::array<double, 3> sym_ns{};
    std::int64_t sink = 0;
    for (int run = 0; run < 3; ++run) {
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < kIters; ++i) {
            for (SymId s : syms) {
                if (auto v = frame.lookup_local_by_symid(s))
                    sink += as_int(*v);
            }
        }
        const auto t1 = std::chrono::steady_clock::now();
        const double ns = std::chrono::duration<double, std::nano>(t1 - t0).count();
        sym_ns[static_cast<std::size_t>(run)] = ns / static_cast<double>(kIters * 5);
    }
    std::sort(sym_ns.begin(), sym_ns.end());
    std::println("[bench-6132] EnvFrame::lookup_local_by_symid median: {:.1f} ns/op (sink={})",
                 sym_ns[1], sink);
    CHECK(sink > 0, "microbench sink non-zero");
}

} // namespace

int main() {
    ac1_env_frame_reader_guard_blocks_reset();
    ac2_env_frame_concurrent_lookup_and_invalidate();
    ac3_export_views_concurrent_detach_and_lookup();
    ac4_hot_path_microbench();
    std::println("\n=== test_env_frame_lookup_cache_race: {} passed, {} failed ===", g_passed,
                 g_failed);
    return g_failed == 0 ? 0 : 1;
}
