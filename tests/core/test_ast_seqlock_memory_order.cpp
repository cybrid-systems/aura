// @category: unit
// @reason: Issue #6346 — FlatAST soa_write_epoch_ is a seqlock. The writer
// must fence the odd marker before column writes; readers must fence column
// reads before the closing epoch sample. get()/get_core()/scan_let_bind_kind()
// must never return a torn NodeView across concurrent add_node / clear /
// SoAWriteGuard batches.
//
// Lives in tests/core/ per src/core parity.

#include "test_harness.hpp"

#include <atomic>
#include <cstdint>
#include <print>
#include <string>
#include <thread>
#include <vector>

import std;
import aura.core.ast;

namespace {

using aura::ast::FlatAST;
using aura::ast::NodeId;
using aura::ast::NodeTag;
using aura::ast::SymId;

bool valid_base_tag(NodeTag tag) noexcept {
    return tag == NodeTag::Call || tag == NodeTag::Variable;
}

bool valid_default_view(const aura::ast::NodeView& v) noexcept {
    return v.tag == static_cast<NodeTag>(0) && v.int_value == 0 &&
           v.sym_id == aura::ast::INVALID_SYM && v.children.empty();
}

} // namespace

int main() {
    std::println("=== Issue #6346: FlatAST SoA seqlock memory order ===");
    FlatAST flat;
    constexpr int kBase = 64;
    std::vector<NodeId> ids;
    ids.reserve(kBase);
    for (int i = 0; i < kBase; ++i)
        ids.push_back(flat.add_node(NodeTag::Call));
    CHECK(static_cast<int>(flat.size()) == kBase, "setup: base nodes added");

    // ── AC1: concurrent add_node batches x get()/get_core()/scan ──
    {
        std::atomic<bool> stop{false};
        std::atomic<std::uint64_t> bad{0};
        std::atomic<std::uint64_t> reads{0};
        std::thread writer([&]() {
            // A loaded runner can finish the 200 batches before a reader thread
            // is scheduled at all (reads == 0 -> "readers ran" false negative).
            // Keep writing until the readers have sampled the batches; AC3
            // gates its finish the same way.
            int batch = 0;
            do {
                for (int i = 0; i < 8; ++i)
                    (void)flat.add_node(NodeTag::Call);
                ++batch;
                if ((batch & 3) == 0)
                    std::this_thread::yield();
            } while (batch < 200 || reads.load(std::memory_order_relaxed) == 0);
            stop.store(true, std::memory_order_release);
        });
        std::vector<std::thread> readers;
        readers.reserve(3);
        for (int t = 0; t < 3; ++t) {
            readers.emplace_back([&, t]() {
                while (!stop.load(std::memory_order_acquire)) {
                    for (int i = 0; i < kBase; ++i) {
                        const auto id = ids[static_cast<std::size_t>((i + t) % kBase)];
                        const auto v = flat.get(id);
                        const auto c = flat.get_core(id);
                        const auto kind =
                            flat.scan_let_bind_kind(id, static_cast<SymId>(0x1234u + i));
                        if (v.tag != NodeTag::Call || c.tag != NodeTag::Call ||
                            (kind != 1 && kind != 2))
                            bad.fetch_add(1, std::memory_order_relaxed);
                        if (!v.children.empty() || v.sym_id != aura::ast::INVALID_SYM)
                            bad.fetch_add(1, std::memory_order_relaxed);
                        reads.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            });
        }
        writer.join();
        for (auto& th : readers)
            th.join();
        CHECK(reads.load() > 0, "AC1: readers ran");
        CHECK(bad.load() == 0, "AC1: concurrent add_node never tears base NodeViews");
    }

    // ── AC2: SoAWriteGuard batch tag updates x get()/get_core() ──
    {
        std::atomic<bool> stop{false};
        std::atomic<std::uint64_t> bad{0};
        std::atomic<std::uint64_t> reads{0};
        std::thread writer([&]() {
            int iter = 0;
            do {
                auto guard = flat.begin_soa_write();
                const NodeTag next = (iter & 1) == 0 ? NodeTag::Variable : NodeTag::Call;
                for (auto id : ids)
                    flat.set_tag_live_adjusted(id, next);
                ++iter;
                if ((iter & 7) == 0)
                    std::this_thread::yield();
            } while (iter < 300 || reads.load(std::memory_order_relaxed) == 0);
            stop.store(true, std::memory_order_release);
        });
        std::vector<std::thread> readers;
        readers.reserve(2);
        for (int t = 0; t < 2; ++t) {
            readers.emplace_back([&, t]() {
                while (!stop.load(std::memory_order_acquire)) {
                    for (int i = 0; i < kBase; ++i) {
                        const auto id = ids[static_cast<std::size_t>((i + t) % kBase)];
                        const auto v = flat.get(id);
                        const auto c = flat.get_core(id);
                        if (!valid_base_tag(v.tag) || !valid_base_tag(c.tag))
                            bad.fetch_add(1, std::memory_order_relaxed);
                        reads.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            });
        }
        writer.join();
        for (auto& th : readers)
            th.join();
        CHECK(reads.load() > 0, "AC2: readers ran during SoAWriteGuard batches");
        CHECK(bad.load() == 0, "AC2: NodeView tag never mixed/default mid-write");
        CHECK((flat.soa_write_epoch() & 1ull) == 0, "AC2: epoch even after guard release");
    }

    // ── AC3: concurrent clear x get()/get_core() fail-closed / old view ──
    {
        std::atomic<bool> stop{false};
        std::atomic<std::uint64_t> bad{0};
        std::atomic<std::uint64_t> reads{0};
        std::thread writer([&]() {
            flat.clear();
            stop.store(true, std::memory_order_release);
        });
        std::vector<std::thread> readers;
        readers.reserve(2);
        for (int t = 0; t < 2; ++t) {
            readers.emplace_back([&, t]() {
                for (int round = 0; round < 20000; ++round) {
                    const auto id = ids[static_cast<std::size_t>((round + t) % kBase)];
                    const auto v = flat.get(id);
                    const auto c = flat.get_core(id);
                    if (valid_base_tag(v.tag)) {
                        if (c.tag != static_cast<NodeTag>(0) && !valid_base_tag(c.tag))
                            bad.fetch_add(1, std::memory_order_relaxed);
                    } else if (!valid_default_view(v)) {
                        bad.fetch_add(1, std::memory_order_relaxed);
                    }
                    reads.fetch_add(1, std::memory_order_relaxed);
                    if (stop.load(std::memory_order_acquire))
                        break;
                }
            });
        }
        writer.join();
        for (auto& th : readers)
            th.join();
        CHECK(reads.load() > 0, "AC3: readers ran during clear");
        CHECK(bad.load() == 0, "AC3: clear never returns a torn NodeView");
        CHECK(flat.size() == 0, "AC3: clear left flat empty");
    }

    // ── AC4: source invariant — barriers go through aura::util::thread_fence ──
    {
        const auto ast = read_file("src/core/ast.ixx");
        CHECK(ast.find("std::atomic_thread_fence") == std::string::npos,
              "AC4: no direct std::atomic_thread_fence in ast.ixx");
        CHECK(ast.find("aura::util::thread_fence(std::memory_order_release)") != std::string::npos,
              "AC4: writer release fence present");
        CHECK(ast.find("aura::util::thread_fence(std::memory_order_acquire)") != std::string::npos,
              "AC4: reader acquire fence present");
    }

    std::println("test_ast_seqlock_memory_order: {} passed, {} failed", aura::test::g_passed,
                 aura::test::g_failed);
    return aura::test::g_failed == 0 ? 0 : 1;
}
