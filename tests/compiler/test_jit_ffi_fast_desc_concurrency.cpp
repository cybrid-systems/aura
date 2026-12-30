// @category: unit
// @reason: Issue #6347 — JIT FFI fast-slot descriptor payload must be atomic
// relaxed, writers must release-fence the odd sequence marker before payload
// stores and readers must acquire-fence payload reads before the closing
// sequence check. Concurrent re-registration x invocation must never hand a
// torn (fn_ptr, ret_type, nargs, arg_types) snapshot to the caller.
//
// Lives in tests/compiler/ per src/compiler parity.

#include "test_harness.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <print>
#include <thread>
#include <vector>

extern "C" void aura_jit_set_ffi_fast_owner(const void* owner_sh);
extern "C" void aura_jit_register_ffi_fast_desc(const void* owner_sh, std::uint64_t fidx,
                                                void* fn_ptr, int ret_type, const int* arg_types,
                                                std::size_t nargs);
extern "C" int aura_jit_ffi_fast_invoke_test(std::uint64_t fidx, const std::int64_t* args,
                                             std::int32_t argc, std::int64_t* out);

namespace {

constexpr std::uint64_t kFidx = 37;
constexpr std::int64_t kSpecialVoid = 11;

int g_owner_token = 0;

std::int64_t fn_a() noexcept {
    return 111;
}
std::int64_t fn_b() noexcept {
    return 222;
}

template <typename F> void* fn_to_void(F f) noexcept {
    static_assert(sizeof(void*) == sizeof(f));
    void* p = nullptr;
    std::memcpy(&p, &f, sizeof(p));
    return p;
}

} // namespace

int main() {
    std::println("=== Issue #6347: JIT FFI fast-slot descriptor seqlock ===");
    aura_jit_set_ffi_fast_owner(&g_owner_token);

    // Deterministic baseline: both descriptor generations are accepted.
    void* const ptr_a = fn_to_void(&fn_a);
    void* const ptr_b = fn_to_void(&fn_b);
    aura_jit_register_ffi_fast_desc(&g_owner_token, kFidx, ptr_a, /*ret_type=*/1, nullptr, 0);
    std::int64_t out = -1;
    int ok = aura_jit_ffi_fast_invoke_test(kFidx, nullptr, 0, &out);
    CHECK(ok == 1 && out == 222, "baseline: int return boxed (111<<1)");
    aura_jit_register_ffi_fast_desc(&g_owner_token, kFidx, ptr_b, /*ret_type=*/0, nullptr, 0);
    out = -1;
    ok = aura_jit_ffi_fast_invoke_test(kFidx, nullptr, 0, &out);
    CHECK(ok == 1 && out == kSpecialVoid, "baseline: void descriptor writes kSpecialVoid");

    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> invokes{0};
    std::atomic<std::uint64_t> hits{0};
    std::atomic<std::uint64_t> torn{0};

    std::thread writer([&]() {
        std::uint64_t i = 0;
        while (!stop.load(std::memory_order_acquire)) {
            if ((i & 1u) == 0)
                aura_jit_register_ffi_fast_desc(&g_owner_token, kFidx, ptr_a, /*ret_type=*/1,
                                                nullptr, 0);
            else
                aura_jit_register_ffi_fast_desc(&g_owner_token, kFidx, ptr_b, /*ret_type=*/0,
                                                nullptr, 0);
            ++i;
        }
    });

    std::vector<std::thread> readers;
    for (int t = 0; t < 3; ++t) {
        readers.emplace_back([&]() {
            while (!stop.load(std::memory_order_acquire)) {
                std::int64_t value = -1;
                invokes.fetch_add(1, std::memory_order_relaxed);
                if (aura_jit_ffi_fast_invoke_test(kFidx, nullptr, 0, &value) == 1) {
                    hits.fetch_add(1, std::memory_order_relaxed);
                    // Complete generation A: fn_a + Int -> 222.
                    // Complete generation B: fn_b + Void -> 11.
                    // Torn fn_b + Int would yield 444.
                    if (value != 222 && value != kSpecialVoid)
                        torn.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    stop.store(true, std::memory_order_release);
    writer.join();
    for (auto& th : readers)
        th.join();

    std::println("  invokes={} hits={} torn={}", invokes.load(), hits.load(), torn.load());
    CHECK(invokes.load() > 0, "stress: readers ran");
    CHECK(hits.load() > 0, "stress: fast path hit");
    CHECK(torn.load() == 0, "stress: no torn descriptor generation observed");

    // Leave the slot quiescent for any later test in the same process.
    aura_jit_register_ffi_fast_desc(&g_owner_token, kFidx, nullptr, /*ret_type=*/0, nullptr, 0);
    aura_jit_set_ffi_fast_owner(nullptr);

    std::println("test_jit_ffi_fast_desc_concurrency: {} passed, {} failed", aura::test::g_passed,
                 aura::test::g_failed);
    return aura::test::g_failed == 0 ? 0 : 1;
}
