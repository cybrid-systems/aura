// @category: unit
// @reason: Issue #6134 — HeapKind + GcHeapTraits compile-time registry, strong
// enum class Mark tri-state transitions, GcMarkRegistry dispatch, zero-overhead
// layout, and C++26 contract enforcement.

#include "compiler/gc_heap_registry.hh"
#include "compiler/gc_mark_table.hh"
#include "test_harness.hpp"

#include <array>
#include <cstddef>
#include <cstdio>
#include <print>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <type_traits>
#include <unistd.h>
#include <vector>

using namespace aura::compiler;

namespace {

int g_pass = 0;
int g_fail = 0;

void check(bool cond, std::string_view msg) {
    if (cond) {
        ++g_pass;
        std::println("  PASS: {}", msg);
    } else {
        ++g_fail;
        std::println("  FAIL: {}", msg);
    }
}

// Compile-time negative check: any HeapKind without a registered GcHeapTraits<K>
// specialization fails to satisfy HasGcHeapTraits (and instantiating GcHeapTraits<K>
// directly is a hard compile error because the primary template is undefined).
template <HeapKind K>
concept HasGcHeapTraits = requires { sizeof(GcHeapTraits<K>); } && GcManagedHeap<GcHeapTraits<K>>;

static_assert(HasGcHeapTraits<HeapKind::Pair>);
static_assert(HasGcHeapTraits<HeapKind::JitPair>);
static_assert(HasGcHeapTraits<HeapKind::Vector>);
static_assert(HasGcHeapTraits<HeapKind::Cell>);
static_assert(HasGcHeapTraits<HeapKind::Error>);
static_assert(HasGcHeapTraits<HeapKind::String>);
static_assert(HasGcHeapTraits<HeapKind::Float>);
static_assert(HasGcHeapTraits<HeapKind::JitString>);
static_assert(HasGcHeapTraits<HeapKind::Hash>);
static_assert(HasGcHeapTraits<HeapKind::Opaque>);
static_assert(!HasGcHeapTraits<HeapKind::Count>,
              "Unregistered HeapKind::Count must not satisfy HasGcHeapTraits");
static_assert(!HasGcHeapTraits<static_cast<HeapKind>(99)>,
              "Arbitrary unregistered HeapKind must not satisfy HasGcHeapTraits");

// Zero-overhead layout & non-polymorphic invariants.
static_assert(sizeof(Mark) == 1);
static_assert(std::is_trivially_copyable_v<Mark>);
static_assert(sizeof(FastMarkView) == 2 * sizeof(void*));
static_assert(!std::is_polymorphic_v<GcMarkArray>);
static_assert(!std::is_polymorphic_v<GcMarkRegistry>);
static_assert(!std::is_polymorphic_v<FastMarkView>);
static_assert(AllHeapKinds::count == kHeapKindCount);
static_assert(kHeapKindCount == 10);

struct MockBoundsProvider {
    std::array<std::size_t, kHeapKindCount> bounds{};

    template <HeapKind K> [[nodiscard]] std::size_t heap_high_water() const noexcept {
        return bounds[static_cast<std::size_t>(K)];
    }
};

#if defined(__cpp_contracts)
template <typename Fn> bool expect_contract_abort(Fn&& fn) {
    std::fflush(stdout);
    const pid_t pid = ::fork();
    if (pid == 0) {
        // Silence stderr in child so expected contract diagnostics don't pollute test output.
        ::close(STDERR_FILENO);
        fn();
        ::_exit(0);
    }
    if (pid < 0)
        return false;
    int status = 0;
    (void)::waitpid(pid, &status, 0);
    return WIFSIGNALED(status) || (WIFEXITED(status) && WEXITSTATUS(status) != 0);
}
#endif

void test_mark_tristate_transitions() {
    std::println("\n--- #6134: Mark enum & GcMarkArray tri-state transitions ---");
    GcMarkArray arr;
    arr.reset_to(8);
    check(arr.size() == 8, "reset_to sizes array to 8");
    check(arr.no_residual_young(), "fresh array has no residual Mark::Young");
    check(arr.is_dead(0) && !arr.is_live(0), "fresh slot is Mark::Dead");

    // Dead -> Old
    arr.mark_old(1, GcMarkStage::Marking);
    check(arr.is_old(1) && arr.is_live(1) && !arr.is_young(1), "slot 1 is Mark::Old");
    arr.mark_old(1, GcMarkStage::Marking);
    check(arr.is_old(1), "Old -> Old is idempotent");

    // Dead -> Young
    arr.mark_young(2, GcMarkStage::Marking);
    check(arr.is_young(2) && arr.is_live(2) && !arr.is_old(2), "slot 2 is Mark::Young");
    check(!arr.no_residual_young(), "no_residual_young detects Mark::Young");

    // Dead -> Young via shade, then promote_in_sweep
    arr.shade(3, Mark::Young, GcMarkStage::Marking);
    check(arr.is_young(3), "shade Dead -> Young marks slot 3 Young");

    arr.promote_in_sweep(2, GcMarkStage::Sweeping);
    check(arr.is_old(2), "promote_in_sweep transitions Young -> Old");
    const std::size_t promoted = arr.promote_range_in_sweep(0, arr.size(), GcMarkStage::Sweeping);
    check(promoted == 1, "promote_range_in_sweep promoted remaining Young slot 3");
    check(arr.is_old(3), "slot 3 is now Mark::Old");
    check(arr.no_residual_young(), "no_residual_young passes after sweep promotion");
    arr.verify_sweep_complete();

    // Clear in sweep & grow_to preserving existing marks.
    arr.clear_in_sweep(1, GcMarkStage::Sweeping);
    check(arr.is_dead(1), "clear_in_sweep clears slot 1 to Mark::Dead");
    arr.grow_to(12);
    check(arr.size() == 12, "grow_to extends size to 12");
    check(arr.is_old(2) && arr.is_old(3) && arr.is_dead(1) && arr.is_dead(11),
          "grow_to preserves existing marks and zero-fills new slots");

    // ByteMarkTable atomic bridge.
    ByteMarkTable tbl{arr, Mark::Old};
    check(tbl.test_and_set(5), "ByteMarkTable::test_and_set Dead -> Old returns true");
    check(!tbl.test_and_set(5), "ByteMarkTable::test_and_set Old -> Old returns false");
    check(arr.is_old(5), "ByteMarkTable wrote Mark::Old into GcMarkArray");
}

void test_registry_dispatch() {
    std::println("\n--- #6134: GcMarkRegistry AllHeapKinds compile-time dispatch ---");
    GcMarkRegistry reg;
    MockBoundsProvider bounds;
    for (std::size_t i = 0; i < kHeapKindCount; ++i)
        bounds.bounds[i] = 10 + i * 3;

    reg.reset_all(bounds, /*include_hash=*/true);
    check(reg.marks<HeapKind::Pair>().size() ==
              bounds.bounds[static_cast<std::size_t>(HeapKind::Pair)] +
                  kIncrementalPairSeenHeadroom,
          "reset_all applies Pair headroom from GcHeapTraits<HeapKind::Pair>");
    check(reg.marks<HeapKind::String>().size() ==
              bounds.bounds[static_cast<std::size_t>(HeapKind::String)],
          "reset_all sizes String mark array to exact bound");
    check(reg.marks<HeapKind::Hash>().size() ==
              bounds.bounds[static_cast<std::size_t>(HeapKind::Hash)],
          "reset_all sizes Hash mark array when include_hash=true");

    // Mark Young across multiple heaps, grow_all, then promote_all_young.
    (void)reg.marks<HeapKind::Pair>().mark_young(0, GcMarkStage::Marking);
    (void)reg.marks<HeapKind::Vector>().mark_young(1, GcMarkStage::Marking);
    (void)reg.marks<HeapKind::Float>().mark_young(2, GcMarkStage::Marking);
    (void)reg.marks<HeapKind::Hash>().mark_young(3, GcMarkStage::Marking);
    check(!reg.all_no_residual_young(), "all_no_residual_young detects residual Young");

    for (auto& b : bounds.bounds)
        b += 7;
    reg.grow_all(bounds, /*include_hash=*/true);
    check(reg.marks<HeapKind::Vector>().is_young(1), "grow_all preserves existing Young marks");
    check(reg.marks<HeapKind::Vector>().size() ==
              bounds.bounds[static_cast<std::size_t>(HeapKind::Vector)],
          "grow_all extends Vector mark array");

    const std::size_t total_promoted = reg.promote_all_young(GcMarkStage::Sweeping);
    check(total_promoted == 4, "promote_all_young promoted all 4 Young marks across heaps");
    check(reg.all_no_residual_young(), "all_no_residual_young passes after promote_all_young");
    reg.verify_sweep_complete();

    // Verify AllHeapKinds::seen_names covers every registered HeapKind uniquely.
    std::size_t visited = 0;
    AllHeapKinds::for_each([&]<HeapKind K>() {
        using Traits = GcHeapTraits<K>;
        ++visited;
        check(!std::string_view(Traits::name).empty() &&
                  !std::string_view(Traits::seen_name).empty(),
              std::string("traits metadata populated for ") + std::string(Traits::name));
    });
    check(visited == kHeapKindCount, "AllHeapKinds::for_each visits all 10 registered heaps");
}

void test_contracts() {
    std::println("\n--- #6134: C++26 contracts enforcement ---");
#if defined(__cpp_contracts)
    check(expect_contract_abort([] {
              GcMarkArray arr;
              arr.reset_to(4);
              (void)arr.mark_old(4, GcMarkStage::Marking); // out-of-bounds: pre(i < size())
          }),
          "C++26 contract: out-of-bounds mark_old triggers pre(i < size()) violation");

    check(expect_contract_abort([] {
              GcMarkArray arr;
              arr.reset_to(4);
              (void)arr.mark_old(0, GcMarkStage::Sweeping); // wrong stage: contract_assert
          }),
          "C++26 contract: mark_old during Sweeping triggers stage contract violation");

    check(
        expect_contract_abort([] {
            GcMarkArray arr;
            arr.reset_to(4);
            (void)arr.mark_young(2, GcMarkStage::Marking);
            arr.verify_sweep_complete(); // residual Mark::Young: post(no_residual_young())
        }),
        "C++26 contract: verify_sweep_complete with residual Mark::Young triggers post violation");
#else
    std::println(
        "  (skipping runtime contract-abort checks: __cpp_contracts not enabled on this compiler)");
#endif
}

void test_source_invariants() {
    std::println("\n--- #6134: evaluator_gc.cpp zero hand-maintained seen_*.resize/assign ---");
    const std::string gc = aura::test::aura_read_repo_file("src/compiler/evaluator_gc.cpp");
    check(!gc.empty(), "evaluator_gc.cpp readable");
    const std::array<std::string_view, 10> names = {
        "seen_pair",   "seen_jit_pair", "seen_vec",        "seen_ev_cell", "seen_err",
        "seen_string", "seen_float",    "seen_jit_string", "seen_hash",    "seen_opaque",
    };
    bool any_manual_resize_or_assign = false;
    for (const auto n : names) {
        if (gc.find(std::string(n) + ".resize(") != std::string::npos ||
            gc.find(std::string(n) + ".assign(") != std::string::npos) {
            any_manual_resize_or_assign = true;
        }
    }
    check(!any_manual_resize_or_assign,
          "evaluator_gc.cpp contains zero manual seen_*.resize(...) / seen_*.assign(...) calls");
}

} // namespace

int main() {
    std::println("=== Issue #6134: GC HeapKind/GcHeapTraits registry & Mark tri-state ===");
    test_mark_tristate_transitions();
    test_registry_dispatch();
    test_contracts();
    test_source_invariants();
    std::println("\n=== #6134 results: {} passed, {} failed ===", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
