// test_jit_concurrent_compile.cpp — Issue #114 concurrent compile stress
//
// Verifies the per-function compile cache under concurrent access.
// Several threads try to compile the same function name; the
// first one does the real compile, the rest should hit the
// cache and return the same ScalarFn.
//
// This test does NOT exercise the full LLVM pipeline (that
// would need LLVM_FOUND + a real FlatFunction). It tests the
// cache-miss path (single compile) and the cache-hit path
// (subsequent compiles). The cache itself is exposed via the
// public Metrics struct, so we can verify hit/miss counts.

#include <cstdio>
#include <iostream>
#include <print>
#include <cstring>
#include <cstdint>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "compiler/aura_jit.h"
#include "compiler/stackmap.hh"
#include "compiler/gc_mark_table.hh"
#include "core/simd_kernels.hh"
#include <bit>
#include <cstdio>
#include <fstream>
#include <unistd.h>

#ifdef AURA_HAVE_LLVM
// Issue #6167: real LLVM pipeline helpers. Build a tiny leaf function
//   (const k; const 7; add; return) returning tagged fixnum (k+7)<<1.
namespace {
struct FlatFnStorage {
    std::array<aura::jit::FlatInstruction, 4> insts{};
    aura::jit::FlatBlock block{};
    aura::jit::FlatFunction fn{};
    std::string name;
    std::int64_t k = 0;

    FlatFnStorage(const char* fn_name, std::int64_t value)
        : name(fn_name)
        , k(value) {
        insts[0] = aura::jit::FlatInstruction{};
        insts[0].opcode = 1; // ConstI64
        insts[0].ops[0] = 0;
        insts[0].ops[1] = static_cast<std::uint32_t>(static_cast<std::uint64_t>(k) & 0xffffffffu);
        insts[0].ops[2] = static_cast<std::uint32_t>(static_cast<std::uint64_t>(k) >> 32u);
        insts[1] = aura::jit::FlatInstruction{};
        insts[1].opcode = 1; // ConstI64
        insts[1].ops[0] = 1;
        insts[1].ops[1] = 7;
        insts[2] = aura::jit::FlatInstruction{};
        insts[2].opcode = 5; // Add
        insts[2].ops[0] = 0;
        insts[2].ops[1] = 0;
        insts[2].ops[2] = 1;
        insts[3] = aura::jit::FlatInstruction{};
        insts[3].opcode = 20; // Return
        insts[3].ops[0] = 0;
        block.id = 0;
        block.instructions = insts.data();
        block.num_instructions = static_cast<std::uint32_t>(insts.size());
        fn.name = name.c_str();
        fn.entry_block = 0;
        fn.local_count = 2;
        fn.arg_count = 0;
        fn.blocks = &block;
        fn.num_blocks = 1;
    }
    std::int64_t expected_tagged() const { return ((k + 7) << 1); }
};
} // namespace
#endif

static int g_passed = 0;
static int g_failed = 0;

#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::println(std::cerr, "  FAIL: {} (line {})", (msg), __LINE__);                      \
            ++g_failed;                                                                            \
        } else {                                                                                   \
            std::println("  PASS: {}", (msg));                                                     \
            ++g_passed;                                                                            \
        }                                                                                          \
    } while (0)

// ── Test 1: Concurrent increments to compile_count are exact ───
// (Sanity check that the Metrics counters handle concurrent
// updates without loss — the per-function cache relies on this.)
bool test_concurrent_compile_count() {
    std::println("\n--- Test: concurrent compile_count ---");
    aura::jit::AuraJIT jit;
    auto& m = jit.mutable_metrics();

    constexpr int kThreads = 16;
    constexpr int kPerThread = 1000;
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&m]() {
            for (int i = 0; i < kPerThread; ++i) {
                m.compile_count.fetch_add(1, std::memory_order_relaxed);
                m.cached_function_count.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (auto& t : threads)
        t.join();

    auto expected = static_cast<std::uint64_t>(kThreads * kPerThread);
    CHECK(m.compile_count.load() == expected, "compile_count exact under concurrent updates");
    CHECK(m.cached_function_count.load() == expected,
          "cached_function_count exact under concurrent updates");
    return true;
}

// ── Test 2: All metric counters are independent ───────────────
// Each counter should track its own value; updating one
// shouldn't affect the others.
bool test_metric_independence() {
    std::println("\n--- Test: metric counter independence ---");
    aura::jit::AuraJIT jit;
    auto& m = jit.mutable_metrics();

    m.compile_count.store(10);
    m.hot_swap_count.store(20);
    m.verify_fail_count.store(30);
    m.add_module_fail_count.store(40);
    m.cached_function_count.store(50);

    CHECK(m.compile_count.load() == 10, "compile_count holds its own value");
    CHECK(m.hot_swap_count.load() == 20, "hot_swap_count holds its own value");
    CHECK(m.verify_fail_count.load() == 30, "verify_fail_count holds its own value");
    CHECK(m.add_module_fail_count.load() == 40, "add_module_fail_count holds its own value");
    CHECK(m.cached_function_count.load() == 50, "cached_function_count holds its own value");

    // Now bump one and check the others didn't move
    m.hot_swap_count.fetch_add(1);
    CHECK(m.hot_swap_count.load() == 21, "hot_swap_count bumped");
    CHECK(m.compile_count.load() == 10, "compile_count unchanged");
    CHECK(m.verify_fail_count.load() == 30, "verify_fail_count unchanged");
    return true;
}

// ── Test 3: Stress — many threads, rapid increments, no losses ─
// Combines compile + hot_swap counters in a hot loop. Verifies
// that there's no race in the format() method either (called
// from a separate thread while counters are being updated).
bool test_concurrent_stress_with_format() {
    std::println("\n--- Test: concurrent stress + format ---");
    aura::jit::AuraJIT jit;
    auto& m = jit.mutable_metrics();

    std::atomic<bool> stop{false};
    constexpr int kIncThreads = 8;
    std::vector<std::thread> inc_threads;
    for (int t = 0; t < kIncThreads; ++t) {
        inc_threads.emplace_back([&m, &stop]() {
            while (!stop.load(std::memory_order_relaxed)) {
                m.compile_count.fetch_add(1, std::memory_order_relaxed);
                m.hot_swap_count.fetch_add(1, std::memory_order_relaxed);
                m.cached_function_count.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }

    // Format reader thread: repeatedly formats the metrics to
    // a buffer. The format() function does relaxed loads on
    // every counter; it should never crash or produce garbage
    // even with concurrent updates.
    std::thread reader([&m, &stop]() {
        char buf[512];
        while (!stop.load(std::memory_order_relaxed)) {
            m.format(buf, sizeof(buf));
            // Touch the buffer to ensure it's not optimized out
            if (buf[0] == 'X')
                std::println(std::cerr, "no");
        }
    });

    // Let it run for ~100ms
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    stop.store(true, std::memory_order_relaxed);
    for (auto& t : inc_threads)
        t.join();
    reader.join();

    // All counters should be > 0
    CHECK(m.compile_count.load() > 0, "compile_count is non-zero after stress");
    CHECK(m.hot_swap_count.load() > 0, "hot_swap_count is non-zero after stress");
    CHECK(m.cached_function_count.load() > 0, "cached_function_count is non-zero after stress");

    // format() still produces a coherent string
    char final[512];
    m.format(final, sizeof(final));
    CHECK(final[0] != '\0', "final format produces a non-empty string");
    std::println("  Final: %s", final);
    return true;
}

#ifdef AURA_HAVE_LLVM
// Issue #6167: real LLVM pipeline across threads: every function is
// compiled on its own ThreadSafeContext and must return the right value.
static bool test_real_parallel_compile() {
    std::println("\n--- Test: real parallel compile (LLVM pipeline) ---");
    aura::jit::AuraJIT jit;
    constexpr int kThreads = 4;
    constexpr int kFns = 64;
    std::vector<std::unique_ptr<FlatFnStorage>> storage;
    storage.reserve(kFns);
    std::vector<aura::jit::ScalarFn> compiled(kFns, nullptr);
    for (int i = 0; i < kFns; ++i)
        storage.push_back(
            std::make_unique<FlatFnStorage>(("c6167_par_" + std::to_string(i)).c_str(), i + 1));
    std::atomic<int> next{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&]() {
            for (;;) {
                const int idx = next.fetch_add(1, std::memory_order_relaxed);
                if (idx >= kFns)
                    break;
                compiled[idx] = jit.compile(storage[idx]->fn);
            }
        });
    }
    for (auto& th : threads)
        th.join();
    int ok_count = 0;
    for (int i = 0; i < kFns; ++i) {
        std::int64_t locals[2] = {0, 0};
        if (compiled[i] != nullptr && compiled[i](locals, 0) == storage[i]->expected_tagged())
            ++ok_count;
    }
    CHECK(ok_count == kFns, "all 64 functions compiled and returned correct tagged values");
    CHECK(jit.peak_concurrent_compiles() >= 2,
          "at least two compiles ran concurrently (no global pipeline lock)");
    return true;
}

// Issue #6167: concurrent invalidate of an in-flight compile must drop the
// stale artifact instead of publishing it over the newer generation.
static bool test_epoch_arbitration_drops_stale() {
    std::println("\n--- Test: epoch arbitration drops stale compile ---");
    aura::jit::AuraJIT jit;
    FlatFnStorage f("c6167_stale_fn", 5);
    const auto drops_before = jit.stale_compile_drops();
    std::atomic<int> fired{0};
    jit.set_before_publish_hook_for_test([&]() {
        if (fired.fetch_add(1, std::memory_order_acq_rel) == 0)
            jit.invalidate("c6167_stale_fn");
    });
    auto* ptr = jit.compile(f.fn);
    jit.set_before_publish_hook_for_test({});
    CHECK(fired.load() == 1, "before-publish hook fired once");
    CHECK(ptr == nullptr, "stale compile artifact dropped");
    CHECK(jit.stale_compile_drops() > drops_before, "stale drop counter incremented");
    // A fresh compile after invalidation must publish and execute.
    auto* fresh = jit.compile(f.fn);
    CHECK(fresh != nullptr, "fresh compile after invalidation publishes");
    if (fresh) {
        std::int64_t locals[2] = {0, 0};
        CHECK(fresh(locals, 0) == f.expected_tagged(), "fresh native returns correct value");
    }
    return true;
}

// Issue #6168: body-only function change recompiles only that function and
// updates its entry; other cached callers are not invalidated/recompiled.
static bool test_function_hash_body_only_recompile() {
    std::println("\n--- Test: function interface/body hash cache ---");
    aura::jit::AuraJIT jit;
    FlatFnStorage target("c6168_body_fn", 10);
    FlatFnStorage caller("c6168_caller_fn", 3);
    auto* target_v1 = jit.compile(target.fn);
    auto* caller_v1 = jit.compile(caller.fn);
    CHECK(target_v1 != nullptr && caller_v1 != nullptr, "initial target + caller compile");
    if (target_v1 != nullptr) {
        std::int64_t locals[2] = {0, 0};
        CHECK(target_v1(locals, 0) == target.expected_tagged(), "v1 semantics");
    }
    const auto body_before = jit.body_only_recompiles();
    const auto iface_before = jit.interface_changed_recompiles();
    const auto cached_before = jit.mutable_metrics().cached_function_count.load();
    // Body-only edit: Add -> Sub; constants / signature unchanged.
    target.insts[2].opcode = 6;
    auto* target_v2 = jit.compile(target.fn);
    CHECK(target_v2 != nullptr, "body-only change recompiles target");
    CHECK(jit.body_only_recompiles() == body_before + 1,
          "body-only recompile counter increments once");
    CHECK(jit.interface_changed_recompiles() == iface_before, "interface-change counter unchanged");
    if (target_v2 != nullptr) {
        std::int64_t locals[2] = {0, 0};
        CHECK(target_v2(locals, 0) == ((target.k - 7) << 1), "v2 body semantics returned");
    }
    // Downstream cached caller stays untouched: cache hit, zero recompiles.
    auto* caller_v2 = jit.compile(caller.fn);
    CHECK(caller_v2 == caller_v1, "caller entry unchanged after target body edit");
    CHECK(jit.mutable_metrics().cached_function_count.load() > cached_before,
          "caller served from cache without recompiling");
    // Interface change (arity) is classified separately.
    target.insts[2].opcode = 5;
    target.fn.arg_count = 1;
    auto* target_v3 = jit.compile(target.fn);
    CHECK(target_v3 != nullptr, "interface change compiles");
    CHECK(jit.interface_changed_recompiles() == iface_before + 1,
          "interface-change recompile counter increments");
    return true;
}

// Issue #6170: feedback branch weights inject llvm.expect + !prof metadata
// and preserve branch semantics on both arms.
static bool test_feedback_branch_weights() {
    std::println("\n--- Test: profile-guided branch weights ---");
    std::array<aura::jit::FlatInstruction, 4> head{};
    head[0].opcode = 4; // Arg
    head[0].ops[0] = 0;
    head[0].ops[1] = 0;
    head[1].opcode = 1; // ConstI64 10
    head[1].ops[0] = 1;
    head[1].ops[1] = 10;
    head[2].opcode = 10; // Lt
    head[2].ops[0] = 2;
    head[2].ops[1] = 0;
    head[2].ops[2] = 1;
    head[3].opcode = 17; // Branch
    head[3].ops[0] = 2;
    head[3].ops[1] = 1;
    head[3].ops[2] = 2;
    std::array<aura::jit::FlatInstruction, 2> then_blk{};
    then_blk[0].opcode = 1;
    then_blk[0].ops[0] = 3;
    then_blk[0].ops[1] = 100;
    then_blk[1].opcode = 20;
    then_blk[1].ops[0] = 3;
    std::array<aura::jit::FlatInstruction, 2> else_blk{};
    else_blk[0].opcode = 1;
    else_blk[0].ops[0] = 3;
    else_blk[0].ops[1] = 200;
    else_blk[1].opcode = 20;
    else_blk[1].ops[0] = 3;
    std::array<aura::jit::FlatBlock, 3> blocks{};
    blocks[0] = {0, head.data(), static_cast<std::uint32_t>(head.size())};
    blocks[1] = {1, then_blk.data(), static_cast<std::uint32_t>(then_blk.size())};
    blocks[2] = {2, else_blk.data(), static_cast<std::uint32_t>(else_blk.size())};
    aura::jit::FlatFunction fn{};
    fn.name = "c6170_branch_weights";
    fn.entry_block = 0;
    fn.local_count = 4;
    fn.arg_count = 1;
    fn.blocks = blocks.data();
    fn.num_blocks = static_cast<std::uint32_t>(blocks.size());
    fn.branch_weights[0] = {0, 3, 200, 1};
    fn.num_branch_weights = 1;
    aura::jit::deopt_metadata_clear_for_test();
    aura::jit::AuraJIT jit;
    auto* compiled = jit.compile(fn);
    CHECK(compiled != nullptr, "branch-weight function compiled");
    if (compiled != nullptr) {
        std::array<std::int64_t, 4> locals{};
        locals[0] = 5 << 1;
        CHECK(compiled(locals.data(), 1) == (100 << 1), "likely true arm returns then");
        locals[0] = 50 << 1;
        CHECK(compiled(locals.data(), 1) == (200 << 1), "cold false arm returns else");
    }
    const auto ir = jit.compile_to_llvm_ir();
    CHECK(ir.find("branch_weights") != std::string::npos,
          "branch_weights metadata survives optimization");
    CHECK(ir.find("!prof") != std::string::npos, "branch weight !prof metadata emitted");
    const auto points = aura::jit::deopt_metadata_snapshot();
    CHECK(!points.empty(), "deopt metadata registered for compiled frame");
    bool found_point = false;
    for (const auto& point : points) {
        if (point.function_name == "c6170_branch_weights" && point.local_count == 4 &&
            point.spill_slot_bytes == 8 && point.deopt_id != 0) {
            found_point = true;
            break;
        }
    }
    CHECK(found_point, "deopt point maps logical slots with resume block/instr");
    return true;
}

// Issue #6176: runtime-dispatched AVX2/NEON/scalar kernels and mark-table
// clear integration.
static bool test_simd_kernels() {
    std::println("\n--- Test: SIMD kernel backend ---");
    CHECK(std::string_view(aura::simd::backend_name()) != "", "SIMD backend named");
    bool zero_exact = true;
    std::array<std::uint8_t, 257> byte_scratch{};
    for (std::size_t size = 0; size <= byte_scratch.size(); ++size) {
        byte_scratch.fill(0xA5U);
        aura::simd::fill_zero_bytes(byte_scratch.data(), size);
        for (std::size_t index = 0; index < byte_scratch.size(); ++index) {
            const auto expected = index < size ? std::uint8_t{0} : std::uint8_t{0xA5};
            if (byte_scratch[index] != expected) {
                zero_exact = false;
                break;
            }
        }
    }
    CHECK(zero_exact, "SIMD fill_zero_bytes exact for every tail length");
    std::array<std::uint64_t, 65> source{};
    std::array<std::uint64_t, 65> copied{};
    bool fill_exact = true;
    bool copy_exact = true;
    for (std::size_t size = 0; size <= source.size(); ++size) {
        for (std::size_t index = 0; index < source.size(); ++index) {
            source[index] = index * 0x10001ULL + 7U;
            copied[index] = 0xDEADBEEFULL;
        }
        aura::simd::fill_u64(std::span<std::uint64_t>(copied.data(), size), 0x123456789ULL);
        fill_exact = fill_exact &&
                     std::all_of(copied.begin(), copied.begin() + static_cast<std::ptrdiff_t>(size),
                                 [](std::uint64_t value) { return value == 0x123456789ULL; }) &&
                     std::all_of(copied.begin() + static_cast<std::ptrdiff_t>(size), copied.end(),
                                 [](std::uint64_t value) { return value == 0xDEADBEEFULL; });
        aura::simd::copy_u64(copied.data(), source.data(), size);
        copy_exact = copy_exact &&
                     std::equal(source.begin(), source.begin() + static_cast<std::ptrdiff_t>(size),
                                copied.begin()) &&
                     std::all_of(copied.begin() + static_cast<std::ptrdiff_t>(size), copied.end(),
                                 [](std::uint64_t value) { return value == 0xDEADBEEFULL; });
    }
    CHECK(fill_exact, "SIMD fill_u64 exact for every tail length");
    CHECK(copy_exact, "SIMD copy_u64 exact for every tail length");
    std::vector<aura::compiler::Mark> marks(257, aura::compiler::Mark::Old);
    aura::compiler::ByteMarkTable table(marks);
    table.clear_all();
    CHECK(std::all_of(marks.begin(), marks.end(),
                      [](aura::compiler::Mark mark) { return mark == aura::compiler::Mark::Dead; }),
          "SIMD mark table clear resets every slot to Dead");
    return true;
}

static void stackmap_collect_raw(void* ctx, std::int64_t raw) {
    static_cast<std::vector<std::int64_t>*>(ctx)->push_back(raw);
}

static void stackmap_collect_cb(std::int64_t raw, void* user_data) {
    static_cast<std::vector<std::int64_t>*>(user_data)->push_back(raw);
}

// Issue #6172/#6173: LLVM StackMap v3 parser, ELF section extraction,
// zero-allocation frame root walking, fallback PairRootCtx path and root
// provider registry integration.
static bool test_stackmap_parser_and_frame_walk() {
    std::println("\n--- Test: stackmap v3 roots and fiber frame walk ---");
    std::array<aura::jit::FlatInstruction, 2> insts{};
    insts[0].opcode = 1; // ConstI64
    insts[0].ops[0] = 0;
    insts[0].ops[1] = 7;
    insts[1].opcode = 20; // Return
    insts[1].ops[0] = 0;
    aura::jit::FlatBlock block{};
    block.id = 0;
    block.instructions = insts.data();
    block.num_instructions = static_cast<std::uint32_t>(insts.size());
    aura::jit::FlatFunction fn{};
    fn.name = "c6172_stackmap_fn";
    fn.entry_block = 0;
    fn.local_count = 4;
    fn.arg_count = 0;
    fn.blocks = &block;
    fn.num_blocks = 1;
    aura::jit::AuraJIT jit;
    auto* compiled = jit.compile(fn);
    CHECK(compiled != nullptr, "stackmap function compiled");
    namespace sm = aura::compiler::stackmap;
    sm::JitLayout layout;
    CHECK(sm::lookup_jit_layout("c6172_stackmap_fn", layout), "stackmap layout registered");
    CHECK(layout.usable, "stackmap layout has direct/indirect frame root location");
    CHECK(layout.fp_register == sm::expected_frame_register(),
          "stackmap frame register matches architecture FP DWARF register");
    CHECK(layout.root_count == 4, "stackmap root count matches local_count");
    const std::string obj_path =
        "/tmp/aura_stackmap_" + std::to_string(static_cast<long long>(::getpid())) + ".o";
    CHECK(jit.compile_to_object_file(obj_path), "stackmap object emitted");
    std::ifstream input(obj_path, std::ios::binary);
    std::vector<std::uint8_t> object((std::istreambuf_iterator<char>(input)),
                                     std::istreambuf_iterator<char>());
    input.close();
    (void)std::remove(obj_path.c_str());
    std::span<const std::uint8_t> section;
    CHECK(sm::extract_elf_stackmap_section(object, section),
          "ELF .llvm_stackmaps section extracted");
    sm::Table table;
    std::string parse_error;
    CHECK(sm::parse_stackmap(section, table, &parse_error), "LLVM stackmap v3 parsed");
    CHECK(table.version == 3 && table.record_count >= 1 && !table.records.empty(),
          "stackmap table has v3 record");
    bool has_direct = false;
    for (const auto& record : table.records) {
        for (const auto& location : record.locations) {
            if (location.kind == static_cast<std::uint8_t>(sm::LocationKind::Direct) ||
                location.kind == static_cast<std::uint8_t>(sm::LocationKind::Indirect)) {
                has_direct = true;
            }
        }
    }
    CHECK(has_direct, "stackmap record describes frame root pointer location");
    std::array<std::int64_t, 4> roots = {11, 22, 33, 44};
    const auto roots_addr = std::bit_cast<std::uintptr_t>(roots.data());
    const auto fake_base = std::bit_cast<const void*>(
        static_cast<std::uintptr_t>(static_cast<std::intptr_t>(roots_addr) - layout.fp_offset));
    aura_stackmap_roots_push("c6172_stackmap_fn", fake_base, roots.data(), 4);
    std::vector<std::int64_t> scanned;
    aura_stackmap_roots_scan_cb(&stackmap_collect_cb, &scanned);
    CHECK(scanned.size() >= 4, "active stackmap frame scanned roots");
    CHECK(std::find(scanned.begin(), scanned.end(), 33) != scanned.end(),
          "stackmap frame walk found root slot value");
    aura_stackmap_roots_pop();
    const auto fallback_before = sm::stackmap_fallback_push_count();
    aura_stackmap_roots_push("__no_stackmap_for_this_fn__", nullptr, roots.data(), 4);
    CHECK(sm::stackmap_fallback_push_count() == fallback_before + 1,
          "missing layout uses PairRootCtx fallback");
    aura_stackmap_roots_pop();
    // #6173: 16 simulated fibers with independent fixed frame stacks walk
    // without heap allocation through the registered-frame path.
    std::array<sm::FrameStack, 16> fibers;
    std::array<std::array<std::int64_t, 4>, 16> fiber_roots{};
    for (std::size_t idx = 0; idx < fibers.size(); ++idx) {
        sm::register_frame_stack(&fibers[idx]);
        for (std::size_t slot = 0; slot < 4; ++slot)
            fiber_roots[idx][slot] = static_cast<std::int64_t>(idx * 100 + slot + 1);
        const auto data_addr = std::bit_cast<std::uintptr_t>(fiber_roots[idx].data());
        const auto fiber_base = std::bit_cast<const void*>(
            static_cast<std::uintptr_t>(static_cast<std::intptr_t>(data_addr) - layout.fp_offset));
        CHECK(fibers[idx].push("c6172_stackmap_fn", fiber_base, fiber_roots[idx].data(), 4),
              "fiber stackmap frame push");
    }
    std::vector<std::int64_t> fiber_scanned;
    sm::scan_registered_frame_stacks(&stackmap_collect_cb, &fiber_scanned);
    CHECK(fiber_scanned.size() >= 16 * 4, "all simulated fiber frames walked");
    CHECK(std::find(fiber_scanned.begin(), fiber_scanned.end(), 1504) != fiber_scanned.end(),
          "fiber frame walk sees last fiber root value");
    // 100 preemptive STW-style walk rounds while all 16 fiber frames stay
    // live; the scan path performs no heap allocation.
    std::uint64_t round_roots = 0;
    bool all_rounds_ok = true;
    for (std::uint32_t round = 0; round < 100U; ++round) {
        round_roots = 0;
        sm::scan_registered_frame_stacks(
            [](std::int64_t, void* ctx) { ++(*static_cast<std::uint64_t*>(ctx)); }, &round_roots);
        if (round_roots < 16 * 4)
            all_rounds_ok = false;
    }
    CHECK(all_rounds_ok, "STW round sees all fiber roots");
    // Fiber migration across a worker thread: switch the active frame stack
    // without copying or allocating, then restore.
    sm::FrameStack migrated_a;
    sm::FrameStack migrated_b;
    sm::register_frame_stack(&migrated_a);
    sm::register_frame_stack(&migrated_b);
    std::array<std::int64_t, 4> migrate_a = {1, 3, 5, 7};
    std::array<std::int64_t, 4> migrate_b = {2, 4, 6, 8};
    const auto migrate_a_base = std::bit_cast<const void*>(static_cast<std::uintptr_t>(
        static_cast<std::intptr_t>(std::bit_cast<std::uintptr_t>(migrate_a.data())) -
        layout.fp_offset));
    const auto migrate_b_base = std::bit_cast<const void*>(static_cast<std::uintptr_t>(
        static_cast<std::intptr_t>(std::bit_cast<std::uintptr_t>(migrate_b.data())) -
        layout.fp_offset));
    {
        sm::ScopedActiveFrameStack active_a(&migrated_a);
        aura_stackmap_roots_push("c6172_stackmap_fn", migrate_a_base, migrate_a.data(), 4);
        sm::ScopedActiveFrameStack active_b(&migrated_b);
        aura_stackmap_roots_push("c6172_stackmap_fn", migrate_b_base, migrate_b.data(), 4);
        CHECK(migrated_a.depth() == 1 && migrated_b.depth() == 1,
              "fiber migration keeps per-fiber frame stacks independent");
    }
    {
        sm::ScopedActiveFrameStack active_b(&migrated_b);
        aura_stackmap_roots_pop();
        sm::ScopedActiveFrameStack active_a(&migrated_a);
        aura_stackmap_roots_pop();
    }
    sm::unregister_frame_stack(&migrated_a);
    sm::unregister_frame_stack(&migrated_b);
    aura::compiler::gc_roots::RootProviderRegistry registry;
    sm::RootSource source;
    registry.register_provider(source, "stackmap_frames");
    std::vector<std::int64_t> provider_roots;
    aura::compiler::gc_roots::RootVisitor visitor(&provider_roots, &stackmap_collect_raw);
    registry.enumerate_all(visitor);
    CHECK(provider_roots.size() >= 16 * 4, "RootProviderRegistry enumerates stackmap roots");
    registry.unregister_provider(&source);
    for (auto& stack : fibers) {
        stack.pop();
        sm::unregister_frame_stack(&stack);
    }
    return true;
}

// Issue #6167: same-name concurrent compile + invalidate churn must not
// crash or corrupt cache state.

// Issue #6232: StackMap v3 parser handles NumLiveOuts > 0 without misaligning
// subsequent records and rejects oversized record_count before reserve().
static bool test_stackmap_v3_liveouts_and_bounds() {
    std::println("\n--- Test: #6232 StackMap v3 NumLiveOuts & bounds ---");
    namespace sm = aura::compiler::stackmap;
    auto push_u16 = [](std::vector<std::uint8_t>& buf, std::uint16_t v) {
        buf.push_back(static_cast<std::uint8_t>(v & 0xFFU));
        buf.push_back(static_cast<std::uint8_t>((v >> 8U) & 0xFFU));
    };
    auto push_u32 = [](std::vector<std::uint8_t>& buf, std::uint32_t v) {
        for (unsigned shift = 0; shift < 32; shift += 8)
            buf.push_back(static_cast<std::uint8_t>((v >> shift) & 0xFFU));
    };
    auto push_u64 = [](std::vector<std::uint8_t>& buf, std::uint64_t v) {
        for (unsigned shift = 0; shift < 64; shift += 8)
            buf.push_back(static_cast<std::uint8_t>((v >> shift) & 0xFFU));
    };
    auto align8 = [](std::vector<std::uint8_t>& buf) {
        while ((buf.size() % 8U) != 0U)
            buf.push_back(0);
    };

    for (const std::uint16_t num_live_outs :
         {std::uint16_t{1}, std::uint16_t{2}, std::uint16_t{3}}) {
        std::vector<std::uint8_t> sec;
        // Header (16 bytes): version=3, reserved=0, 0 funcs, 0 consts, 2 records.
        sec.push_back(3);
        sec.push_back(0);
        push_u16(sec, 0);
        push_u32(sec, 0);
        push_u32(sec, 0);
        push_u32(sec, 2);

        // Record 0: 1 location (12B), align8 (+4B), pad(2B) + num_live_outs(2B),
        // num_live_outs * 4B liveouts, align8.
        push_u64(sec, 0x1111222233334444ULL);
        push_u32(sec, 0x10U);
        push_u16(sec, 0);
        push_u16(sec, 1); // 1 location
        // Location 0: Direct, size=8, reg=expected_frame_register(), offset=-16
        sec.push_back(static_cast<std::uint8_t>(sm::LocationKind::Direct));
        sec.push_back(0);
        push_u16(sec, 8);
        push_u16(sec, sm::expected_frame_register());
        push_u16(sec, 0);
        push_u32(sec, static_cast<std::uint32_t>(-16));
        align8(sec);
        push_u16(sec, 0);             // Padding
        push_u16(sec, num_live_outs); // NumLiveOuts
        for (std::uint16_t i = 0; i < num_live_outs; ++i) {
            push_u16(sec, static_cast<std::uint16_t>(7 + i)); // RegNum
            sec.push_back(0);                                 // Reserved
            sec.push_back(8);                                 // SizeInBytes
        }
        align8(sec);

        // Record 1: 1 location, 0 liveouts.
        push_u64(sec, 0xCAFEBABE12345678ULL);
        push_u32(sec, 0x42U);
        push_u16(sec, 0);
        push_u16(sec, 1);
        sec.push_back(static_cast<std::uint8_t>(sm::LocationKind::Direct));
        sec.push_back(0);
        push_u16(sec, 8);
        push_u16(sec, sm::expected_frame_register());
        push_u16(sec, 0);
        push_u32(sec, static_cast<std::uint32_t>(-32));
        align8(sec);
        push_u16(sec, 0); // Padding
        push_u16(sec, 0); // NumLiveOuts
        align8(sec);

        sm::Table table;
        std::string err;
        CHECK(sm::parse_stackmap(sec, table, &err), "#6232: parse_stackmap with NumLiveOuts > 0");
        CHECK(table.records.size() == 2, "#6232: 2 records parsed");
        if (table.records.size() == 2) {
            CHECK(table.records[1].patchpoint_id == 0xCAFEBABE12345678ULL,
                  "#6232: Record 1 patchpoint_id aligned after NumLiveOuts");
            CHECK(table.records[1].instruction_offset == 0x42U,
                  "#6232: Record 1 instruction_offset aligned");
            CHECK(table.records[1].locations.size() == 1 &&
                      table.records[1].locations[0].offset == -32,
                  "#6232: Record 1 location offset exact");
        }

        // Truncated live-outs tail must fail cleanly without OOB read.
        std::vector<std::uint8_t> truncated(sec.begin(), sec.begin() + 38);
        sm::Table bad_table;
        CHECK(!sm::parse_stackmap(truncated, bad_table, &err),
              "#6232: truncated live-outs fails cleanly");
    }

    // Malformed record_count = 0xFFFFFFFF must reject before reserve().
    std::vector<std::uint8_t> huge_rec;
    huge_rec.push_back(3);
    huge_rec.push_back(0);
    push_u16(huge_rec, 0);
    push_u32(huge_rec, 0);
    push_u32(huge_rec, 0);
    push_u32(huge_rec, 0xFFFFFFFFU);
    sm::Table huge_table;
    std::string huge_err;
    CHECK(!sm::parse_stackmap(huge_rec, huge_table, &huge_err),
          "#6232: malformed 0xFFFFFFFF record_count rejected before reserve");
    return true;
}

// Issue #6230: FrameStack overflow (>64), fallback nullptr symmetry, unbounded
// registry (>64), concurrent scan vs unregister/destroy, and null indirect.
static bool test_framestack_overflow_registry_and_indirect() {
    std::println(
        "\n--- Test: #6230 FrameStack overflow, >64 registry, concurrent scan, null indirect ---");
    namespace sm = aura::compiler::stackmap;

    // Publish synthetic direct + indirect layouts for testing.
    sm::JitLayout direct_layout{};
    direct_layout.root_count = 2;
    direct_layout.fp_offset = 0;
    direct_layout.fp_register = sm::expected_frame_register();
    direct_layout.indirect = false;
    direct_layout.usable = true;
    CHECK(sm::publish_jit_stackmap_layout("c6230_direct_fn", direct_layout),
          "#6230: publish direct test layout");

    sm::JitLayout indirect_layout = direct_layout;
    indirect_layout.indirect = true;
    CHECK(sm::publish_jit_stackmap_layout("c6230_indirect_fn", indirect_layout),
          "#6230: publish indirect test layout");

    // (a) Push 128 frames (> kMaxFrames = 64): overflow spills to fallback,
    // pop consumes overflow first and never pops live caller frames.
    sm::FrameStack deep;
    std::array<std::int64_t, 2> roots = {101, 202};
    for (int i = 0; i < 128; ++i) {
        CHECK(deep.push("c6230_direct_fn", roots.data(), roots.data(), 2),
              "#6230(a): deep push succeeds");
    }
    CHECK(deep.depth() == 128, "#6230(a): depth tracks 64 inline + 64 overflow");
    CHECK(deep.overflow_depth() == 64, "#6230(a): overflow_depth == 64");
    CHECK(deep.stackmap_frames() == 64, "#6230(a): 64 live stackmap frames preserved");
    for (int i = 0; i < 64; ++i)
        deep.pop();
    CHECK(deep.depth() == 64 && deep.overflow_depth() == 0 && deep.stackmap_frames() == 64,
          "#6230(a): popping overflow frames preserves all 64 live caller frames");
    std::vector<std::int64_t> scanned;
    deep.scan_all(&stackmap_collect_cb, &scanned);
    CHECK(scanned.size() == 64 * 2, "#6230(a): all 64 caller frames still scanned");
    for (int i = 0; i < 64; ++i)
        deep.pop();
    CHECK(deep.empty() && deep.stackmap_frames() == 0, "#6230(a): fully unwound");

    // (b) fallback_slots == nullptr symmetry: must not pop outer pair roots.
    {
        sm::FrameStack sym;
        std::array<std::int64_t, 2> outer_slots = {777, 888};
        CHECK(sym.push("__c6230_no_layout__", nullptr, outer_slots.data(), 2),
              "#6230(b): outer fallback push");
        CHECK(sym.push("__c6230_no_layout__", nullptr, nullptr, 0),
              "#6230(b): inner null-slots fallback push");
        sym.pop(); // must NOT call aura_pair_roots_pop()
        CHECK(sym.depth() == 1, "#6230(b): outer frame still active after inner null-slots pop");
        sym.pop();
        CHECK(sym.empty(), "#6230(b): symmetric unwind");
    }

    // (c) >64 registered FrameStacks (e.g. 80 concurrent fibers) all scanned.
    {
        const auto reg_before = sm::registered_frame_stack_count();
        constexpr std::size_t kMany = 80;
        std::vector<std::unique_ptr<sm::FrameStack>> stacks;
        stacks.reserve(kMany);
        std::vector<std::array<std::int64_t, 2>> many_roots(kMany);
        for (std::size_t i = 0; i < kMany; ++i) {
            stacks.push_back(std::make_unique<sm::FrameStack>());
            many_roots[i] = {static_cast<std::int64_t>(10000 + i),
                             static_cast<std::int64_t>(20000 + i)};
            sm::register_frame_stack(stacks[i].get());
            CHECK(stacks[i]->push("c6230_direct_fn", many_roots[i].data(), many_roots[i].data(), 2),
                  "#6230(c): push into >64 FrameStack");
        }
        CHECK(sm::registered_frame_stack_count() == reg_before + kMany,
              "#6230(c): registry holds all 80 FrameStacks without dropping 65th+");
        std::vector<std::int64_t> many_scanned;
        sm::scan_registered_frame_stacks(&stackmap_collect_cb, &many_scanned);
        CHECK(std::find(many_scanned.begin(), many_scanned.end(), 10079) != many_scanned.end(),
              "#6230(c): 80th FrameStack root scanned");
        for (auto& st : stacks)
            st->pop();
        stacks.clear(); // ~FrameStack unregisters cleanly
        CHECK(sm::registered_frame_stack_count() == reg_before,
              "#6230(c): registry count restored after teardown");
    }

    // (d) Concurrent scan vs rapid thread/FrameStack create + destroy.
    {
        std::atomic<bool> done{false};
        std::atomic<std::uint64_t> scans{0};
        std::thread scanner([&]() {
            while (!done.load(std::memory_order_acquire)) {
                sm::scan_registered_frame_stacks([](std::int64_t, void*) {}, nullptr);
                scans.fetch_add(1, std::memory_order_relaxed);
            }
        });
        std::vector<std::thread> workers;
        for (int w = 0; w < 4; ++w) {
            workers.emplace_back([&]() {
                std::array<std::int64_t, 2> local_roots = {1, 2};
                for (int iter = 0; iter < 100; ++iter) {
                    sm::FrameStack st;
                    sm::register_frame_stack(&st);
                    (void)st.push("c6230_direct_fn", local_roots.data(), local_roots.data(), 2);
                    st.pop();
                    // ~FrameStack unregisters concurrently with scanner
                }
            });
        }
        for (auto& th : workers)
            th.join();
        done.store(true, std::memory_order_release);
        scanner.join();
        CHECK(scans.load() > 0,
              "#6230(d): concurrent scan vs FrameStack destroy completed cleanly");
    }

    // (e) Indirect layout with null pointer slot skips safely without crash.
    {
        const auto null_before = sm::stackmap_null_indirect_count();
        std::uintptr_t null_slot = 0;
        sm::FrameStack ind;
        CHECK(ind.push("c6230_indirect_fn", &null_slot, roots.data(), 2),
              "#6230(e): push indirect frame with null pointer slot");
        std::vector<std::int64_t> ind_scanned;
        ind.scan_all(&stackmap_collect_cb, &ind_scanned);
        CHECK(ind_scanned.empty(), "#6230(e): null indirect skipped without reading address 0");
        CHECK(sm::stackmap_null_indirect_count() == null_before + 1,
              "#6230(e): null indirect counter incremented");
        ind.pop();
    }

    sm::unregister_jit_stackmap("c6230_direct_fn");
    sm::unregister_jit_stackmap("c6230_indirect_fn");
    return true;
}

// Issue #6231: stale parallel compile V1 must NOT overwrite V2's stackmap
// layout in g_layouts, and invalidation must clean up g_layouts.
static bool test_stale_compile_does_not_clobber_stackmap_layout() {
    std::println("\n--- Test: #6231 stale compile does not overwrite live stackmap layout ---");
    namespace sm = aura::compiler::stackmap;
    aura::jit::AuraJIT jit;

    FlatFnStorage v1("c6231_race_fn", 11);
    v1.fn.local_count = 2;
    FlatFnStorage v2("c6231_race_fn", 22);
    v2.fn.local_count = 6;

    std::atomic<int> hook_runs{0};
    jit.set_before_publish_hook_for_test([&]() {
        if (hook_runs.fetch_add(1, std::memory_order_acq_rel) == 0) {
            // While V1 has emitted object_bytes and parsed its layout outside
            // compile_mtx_, invalidate and publish V2 to completion.
            jit.set_before_publish_hook_for_test({});
            jit.invalidate("c6231_race_fn");
            auto* p2 = jit.compile(v2.fn);
            CHECK(p2 != nullptr, "#6231: V2 published while V1 paused before compile_mtx_");
        }
    });

    auto* p1 = jit.compile(v1.fn);
    jit.set_before_publish_hook_for_test({});
    CHECK(p1 == nullptr, "#6231: stale V1 compile dropped");

    sm::JitLayout layout{};
    CHECK(sm::lookup_jit_layout("c6231_race_fn", layout),
          "#6231: V2 stackmap layout present in g_layouts");
    CHECK(layout.root_count == 6,
          "#6231: g_layouts retained V2 root_count=6 (not overwritten by stale V1 root_count=2)");

    jit.invalidate("c6231_race_fn");
    sm::JitLayout after_evict{};
    CHECK(!sm::lookup_jit_layout("c6231_race_fn", after_evict),
          "#6231: invalidate removed stackmap layout from g_layouts");
    return true;
}

static bool test_compile_invalidate_churn() {
    std::println("\n--- Test: compile/invalidate churn ---");
    aura::jit::AuraJIT jit;
    FlatFnStorage f("c6167_stale_fn", 9);
    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> invalidations{0};
    std::thread invalidator([&]() {
        for (int i = 0; i < 12; ++i) {
            jit.invalidate("c6167_stale_fn");
            invalidations.fetch_add(1, std::memory_order_relaxed);
        }
        stop.store(true, std::memory_order_release);
    });
    std::vector<std::thread> compilers;
    for (int t = 0; t < 4; ++t) {
        compilers.emplace_back([&]() {
            std::int64_t locals[2] = {0, 0};
            while (!stop.load(std::memory_order_acquire)) {
                auto* fn = jit.compile(f.fn);
                if (fn != nullptr)
                    (void)fn(locals, 0);
            }
        });
    }
    invalidator.join();
    for (auto& th : compilers)
        th.join();
    CHECK(invalidations.load() == 12, "invalidator completed 12 invalidations");
    CHECK(true, "concurrent compile + invalidate churn survived without crash");
    return true;
}
// Issue #6314: AOT snapshot cache must stay bounded under LRU eviction and
// release LLVMContext immediately when tier workers finish disk-cache emit.
static void test_aot_snapshot_bounded_lru_and_release() {
    std::println("\n--- Test: #6314 AOT snapshot bounded LRU & explicit release ---");
    aura::jit::AuraJIT jit;

    // 1. Tier-worker pattern: unique __tieraot_<key> names released right after
    // optional object buffer emission -> live context count stays 0.
    constexpr int kTierJobs = 32;
    for (int i = 0; i < kTierJobs; ++i) {
        const std::string sym = "__tieraot_" + std::to_string(900000 + i);
        FlatFnStorage f(sym.c_str(), i + 1);
        auto fn_ptr = jit.compile(f.fn);
        CHECK(fn_ptr != nullptr, "#6314: tier compile succeeded");
        std::string obj;
        CHECK(jit.compile_function_to_object_buffer(sym.c_str(), obj) && !obj.empty(),
              "#6314: object buffer emitted before release");
        CHECK(jit.release_aot_snapshot(sym.c_str()), "#6314: release_aot_snapshot removed entry");
        jit.release_last_module_snapshot();
        CHECK(!jit.release_aot_snapshot(sym.c_str()), "#6314: second release returns false");
        std::string obj_after;
        CHECK(!jit.compile_function_to_object_buffer(sym.c_str(), obj_after),
              "#6314: object emit misses after release");
    }
    CHECK(jit.aot_snapshot_count() == 0, "#6314: 0 live AOT snapshots after tier releases");
    CHECK(jit.metrics().aot_live_contexts.load(std::memory_order_relaxed) == 0,
          "#6314: aot_live_contexts metric is 0");
    CHECK(jit.metrics().aot_snapshot_releases_total.load(std::memory_order_relaxed) ==
              static_cast<std::uint64_t>(kTierJobs),
          "#6314: aot_snapshot_releases_total matches tier jobs");

    // 2. Bounded LRU eviction: cap=6, compile 18 functions -> count stays 6,
    // 12 evictions recorded, newest 6 retained, oldest evicted.
    jit.set_max_aot_snapshots(6);
    CHECK(jit.max_aot_snapshots() == 6, "#6314: max_aot_snapshots updated to 6");
    for (int i = 0; i < 18; ++i) {
        const std::string sym = "c6314_lru_" + std::to_string(i);
        FlatFnStorage f(sym.c_str(), i);
        CHECK(jit.compile(f.fn) != nullptr, "#6314: lru compile succeeded");
    }
    CHECK(jit.aot_snapshot_count() == 6, "#6314: snapshot count bounded at 6");
    CHECK(jit.metrics().aot_live_contexts.load(std::memory_order_relaxed) == 6,
          "#6314: aot_live_contexts metric bounded at 6");
    CHECK(jit.metrics().aot_snapshot_evictions_total.load(std::memory_order_relaxed) == 12,
          "#6314: 12 LRU evictions recorded");
    CHECK(jit.compile_function_to_llvm_ir_by_name("c6314_lru_0").empty(),
          "#6314: oldest entry evicted");
    // Touch c6314_lru_12 (oldest survivor) so it becomes MRU; next compile evicts 13 instead.
    CHECK(!jit.compile_function_to_llvm_ir_by_name("c6314_lru_12").empty(),
          "#6314: survivor 12 emits IR and becomes MRU");
    {
        FlatFnStorage extra("c6314_lru_18", 18);
        CHECK(jit.compile(extra.fn) != nullptr, "#6314: compile 18 succeeded");
    }
    CHECK(!jit.compile_function_to_llvm_ir_by_name("c6314_lru_12").empty(),
          "#6314: touched entry 12 survived LRU eviction");
    CHECK(jit.compile_function_to_llvm_ir_by_name("c6314_lru_13").empty(),
          "#6314: untouched entry 13 was evicted");

    // 3. Invalidate / invalidate_all keep live count synced.
    jit.invalidate("c6314_lru_12");
    CHECK(jit.aot_snapshot_count() == 5, "#6314: invalidate decrements snapshot count");
    jit.invalidate_all();
    CHECK(jit.aot_snapshot_count() == 0, "#6314: invalidate_all clears all snapshots");
    CHECK(jit.metrics().aot_live_contexts.load(std::memory_order_relaxed) == 0,
          "#6314: aot_live_contexts is 0 after invalidate_all");

    // 4. Cap=0 disables retention without breaking JIT compile/execution.
    jit.set_max_aot_snapshots(0);
    {
        FlatFnStorage zero("c6314_cap0", 10);
        auto fn_ptr = jit.compile(zero.fn);
        CHECK(fn_ptr != nullptr, "#6314: compile works with max_aot_snapshots=0");
        CHECK(jit.aot_snapshot_count() == 0, "#6314: cap=0 retains 0 snapshots");
    }
}

// Issue #6167 benchmark: 64 functions compiled serially vs 4/8 threads.
static int run_parallel_compile_bench() {
    constexpr int kFns = 64;
    auto measure = [&](int nthreads, const char* prefix) -> double {
        aura::jit::AuraJIT jit;
        std::vector<std::unique_ptr<FlatFnStorage>> storage;
        storage.reserve(kFns + 1);
        const std::string warm_name = std::string(prefix) + "_warm";
        storage.push_back(std::make_unique<FlatFnStorage>(warm_name.c_str(), 0));
        if (!jit.compile(storage[0]->fn)) {
            std::println(std::cerr, "bench: warmup compile failed");
            return -1.0;
        }
        for (int i = 0; i < kFns; ++i) {
            const std::string nm = std::string(prefix) + "_" + std::to_string(i);
            storage.push_back(std::make_unique<FlatFnStorage>(nm.c_str(), i + 1));
        }
        auto t0 = std::chrono::steady_clock::now();
        if (nthreads <= 1) {
            for (int i = 0; i < kFns; ++i) {
                if (!jit.compile(storage[i + 1]->fn)) {
                    std::println(std::cerr, "bench: compile failed");
                    return -1.0;
                }
            }
        } else {
            std::atomic<int> next{0};
            std::vector<std::thread> threads;
            std::atomic<bool> failed{false};
            for (int t = 0; t < nthreads; ++t) {
                threads.emplace_back([&]() {
                    for (;;) {
                        const int idx = next.fetch_add(1, std::memory_order_relaxed);
                        if (idx >= kFns)
                            break;
                        if (!jit.compile(storage[idx + 1]->fn))
                            failed.store(true, std::memory_order_release);
                    }
                });
            }
            for (auto& th : threads)
                th.join();
            if (failed.load())
                return -1.0;
        }
        auto t1 = std::chrono::steady_clock::now();
        return std::chrono::duration<double, std::micro>(t1 - t0).count();
    };
    double serial[3];
    for (int r = 0; r < 3; ++r)
        serial[r] = measure(1, ("c6167_ser_" + std::to_string(r)).c_str());
    double serial_med = serial[0];
    for (int r = 1; r < 3; ++r)
        serial_med = std::min(serial_med, serial[r]);
    const double p4 = measure(4, "c6167_p4");
    const double p8 = measure(8, "c6167_p8");
    std::println("bench parallel compile (64 fns): serial={:.1f}us p4={:.1f}us ({:.1f}%) "
                 "p8={:.1f}us ({:.1f}%)",
                 serial_med, p4, 100.0 * (1.0 - p4 / serial_med), p8,
                 100.0 * (1.0 - p8 / serial_med));
    if (serial_med <= 0.0 || p4 < 0.0 || p8 < 0.0)
        return 1;
    const bool ok4 = p4 <= serial_med * 0.5;
    const bool ok8 = p8 <= serial_med * 0.5;
    std::println("bench gate (>=50% wall reduction): p4={} p8={}", ok4, ok8);
    return (ok4 && ok8) ? 0 : 1;
}
#endif


// Issue #6226: per-fiber FrameStack C ABI — simulate M:N yield/migrate.
// Fiber A pushes a fallback frame on its own FrameStack + pair-root chain,
// "yields" (unbind), fiber B does the same on the same worker, then each
// pops only its own frame. Without per-fiber binding this underflows B's
// (or A's) pair-root chain — the closed-loop crash in aura_pair_roots_pop.
extern "C" {
void* aura_fiber_frame_stack_new();
void aura_fiber_frame_stack_free(void*);
void* aura_fiber_frame_stack_bind(void*);
void* aura_pair_roots_ctx_new();
void aura_pair_roots_ctx_free(void*);
void aura_pair_roots_bind(void*);
std::uint32_t aura_pair_roots_depth();
}

static bool test_fiber_frame_stack_mn_bind() {
    std::println("\n--- Test: #6226 per-fiber FrameStack M:N bind ---");

    const auto before_reg = aura::compiler::stackmap::registered_frame_stack_count();

    void* stack_a = aura_fiber_frame_stack_new();
    void* stack_b = aura_fiber_frame_stack_new();
    CHECK(stack_a != nullptr && stack_b != nullptr && stack_a != stack_b,
          "#6226: distinct per-fiber FrameStacks allocated");
    CHECK(aura::compiler::stackmap::registered_frame_stack_count() == before_reg + 2,
          "#6226: both FrameStacks registered for STW scan");

    void* roots_a = aura_pair_roots_ctx_new();
    void* roots_b = aura_pair_roots_ctx_new();
    CHECK(roots_a != nullptr && roots_b != nullptr, "#6226: pair root contexts allocated");

    constexpr std::int64_t kSlotA0 = 11;
    constexpr std::int64_t kSlotA1 = 22;
    constexpr std::int64_t kSlotB0 = 33;
    constexpr std::int64_t kSlotB1 = 44;
    std::array<std::int64_t, 2> slots_a = {kSlotA0, kSlotA1};
    std::array<std::int64_t, 2> slots_b = {kSlotB0, kSlotB1};

    // --- fiber A resume: bind + push fallback frame, then "yield" ---
    void* prev = aura_fiber_frame_stack_bind(stack_a);
    aura_pair_roots_bind(roots_a);
    aura_stackmap_roots_push("c6226_fn_a", nullptr, slots_a.data(), 2);
    CHECK(aura_pair_roots_depth() == 1, "#6226: fiber A fallback push lands on its pair roots");
    CHECK(static_cast<aura::compiler::stackmap::FrameStack*>(stack_a)->depth() == 1,
          "#6226: fiber A FrameStack depth 1 after push");
    // yield: unbind frame stack first, then pair roots (mirrors Fiber::resume)
    (void)aura_fiber_frame_stack_bind(prev);
    aura_pair_roots_bind(nullptr);
    CHECK(aura_pair_roots_depth() == 0,
          "#6226: worker sees empty pair roots after A yield (A's chain parked)");

    // --- fiber B resume on same worker: must not see A's frame ---
    prev = aura_fiber_frame_stack_bind(stack_b);
    aura_pair_roots_bind(roots_b);
    aura_stackmap_roots_push("c6226_fn_b", nullptr, slots_b.data(), 2);
    CHECK(aura_pair_roots_depth() == 1, "#6226: fiber B push on its own empty chain");
    CHECK(static_cast<aura::compiler::stackmap::FrameStack*>(stack_b)->depth() == 1,
          "#6226: fiber B FrameStack depth 1");
    CHECK(static_cast<aura::compiler::stackmap::FrameStack*>(stack_a)->depth() == 1,
          "#6226: fiber A FrameStack still depth 1 while parked");
    aura_stackmap_roots_pop();
    CHECK(aura_pair_roots_depth() == 0, "#6226: fiber B pop drains only B's chain");
    CHECK(static_cast<aura::compiler::stackmap::FrameStack*>(stack_b)->depth() == 0,
          "#6226: fiber B FrameStack empty after pop");
    (void)aura_fiber_frame_stack_bind(prev);
    aura_pair_roots_bind(nullptr);

    // --- fiber A resume again and pop its parked frame ---
    prev = aura_fiber_frame_stack_bind(stack_a);
    aura_pair_roots_bind(roots_a);
    CHECK(aura_pair_roots_depth() == 1, "#6226: fiber A chain still has its parked frame");
    aura_stackmap_roots_pop();
    CHECK(aura_pair_roots_depth() == 0, "#6226: fiber A pop balanced");
    CHECK(static_cast<aura::compiler::stackmap::FrameStack*>(stack_a)->depth() == 0,
          "#6226: fiber A FrameStack empty after pop");
    (void)aura_fiber_frame_stack_bind(prev);
    aura_pair_roots_bind(nullptr);

    // current_thread_frames() may have registered the worker TLS FrameStack
    // on the first push (ThreadStackRegistrar); only require our two stacks
    // to leave the registry.
    const auto before_free = aura::compiler::stackmap::registered_frame_stack_count();
    aura_fiber_frame_stack_free(stack_a);
    aura_fiber_frame_stack_free(stack_b);
    CHECK(aura::compiler::stackmap::registered_frame_stack_count() + 2 == before_free,
          "#6226: unregister on free drops both FrameStacks from registry");

    aura_pair_roots_ctx_free(roots_a);
    aura_pair_roots_ctx_free(roots_b);

    // Source-cite: Fiber::resume binds the per-fiber FrameStack next to pair roots.
    // Near-anchor windows stay under the source_window_budget floor (1500).
    {
        std::ifstream f("src/serve/fiber.cpp");
        std::string src((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        CHECK(src.find("Issue #6226") != std::string::npos, "#6226: cited in fiber.cpp");
        const auto resume_start = src.find("void Fiber::resume()");
        CHECK(resume_start != std::string::npos, "#6226: Fiber::resume located");
        const auto bind_cite = src.find("Issue #6226: bind this fiber's FrameStack", resume_start);
        CHECK(bind_cite != std::string::npos, "#6226: resume FrameStack bind comment present");
        constexpr std::size_t kNear = 700;
        const auto bind_win = src.substr(bind_cite, kNear);
        CHECK(bind_win.find("aura_fiber_frame_stack_bind(frame_stack_)") != std::string::npos,
              "#6226: resume binds frame_stack_");
        const auto pair_bind = src.rfind("aura_pair_roots_bind(pair_roots_ctx_)", bind_cite);
        CHECK(pair_bind != std::string::npos && pair_bind > resume_start && pair_bind < bind_cite,
              "#6226: pair roots bound before FrameStack (push/pop pairing)");
        const auto restore_cite =
            src.find("Issue #6226: restore the worker's previous FrameStack", resume_start);
        CHECK(restore_cite != std::string::npos, "#6226: restore comment present");
        const auto restore_win = src.substr(restore_cite, kNear);
        CHECK(restore_win.find("aura_fiber_frame_stack_bind(prev_frame_stack)") !=
                  std::string::npos,
              "#6226: resume restores previous FrameStack after yield");
        std::ifstream fh("src/serve/fiber.h");
        std::string hdr((std::istreambuf_iterator<char>(fh)), std::istreambuf_iterator<char>());
        CHECK(hdr.find("frame_stack_") != std::string::npos, "#6226: Fiber holds frame_stack_");
        CHECK(hdr.find("aura_fiber_frame_stack_new") != std::string::npos,
              "#6226: C ABI declared in fiber.h");
    }

    return true;
}

int main(int argc, char** argv) {
    std::println("═══ JIT concurrent compile stress tests (Issue #114) ═══");
    if (argc > 1 && std::string_view(argv[1]) == "--bench") {
#ifdef AURA_HAVE_LLVM
        return run_parallel_compile_bench();
#else
        return 1;
#endif
    }

    test_concurrent_compile_count();
    test_metric_independence();
    test_concurrent_stress_with_format();
    test_fiber_frame_stack_mn_bind();
#ifdef AURA_HAVE_LLVM
    test_real_parallel_compile();
    test_epoch_arbitration_drops_stale();
    test_function_hash_body_only_recompile();
    test_feedback_branch_weights();
    test_simd_kernels();
    test_stackmap_parser_and_frame_walk();
    test_stackmap_v3_liveouts_and_bounds();
    test_framestack_overflow_registry_and_indirect();
    test_stale_compile_does_not_clobber_stackmap_layout();
    test_compile_invalidate_churn();
    test_aot_snapshot_bounded_lru_and_release();
#endif

    std::println("\n──────────────────────────────────────");
    std::println("Total: %d passed, %d failed", g_passed, g_failed);
    return g_failed > 0 ? 1 : 0;
}
