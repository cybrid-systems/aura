// @category: unit
// @reason: Issue #6169 — Copy-and-Patch Tier-1 baseline JIT: compile
// latency, scalar/control-flow semantics, interpreter speedup, backedge
// tier-state/safepoint check, overflow/type fallback and call counters.

#include "test_harness.hpp"

#include "compiler/tier1_stencil.hh"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <limits>
#include <numeric>
#include <vector>

namespace {

using aura::jit::FlatBlock;
using aura::jit::FlatFunction;
using aura::jit::FlatInstruction;

// Per-thread CPU time in milliseconds (CLOCK_THREAD_CPUTIME_ID). The speedup
// AC compares two sub-10 ms single-thread runs; wall clock also counts the
// time the OS deschedules this thread while sibling issue-farm tests saturate
// the runner, so one preemption inside the ~0.5 ms Tier-1 window read as a
// 0.4x "speedup". Thread CPU time still counts every instruction, page fault
// and icache miss this thread executes.
double thread_cpu_ms() noexcept {
    std::timespec ts{};
    ::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return static_cast<double>(ts.tv_sec) * 1e3 + static_cast<double>(ts.tv_nsec) / 1e6;
}

FlatInstruction inst_of(std::uint32_t opcode, std::uint32_t op0 = 0, std::uint32_t op1 = 0,
                        std::uint32_t op2 = 0, std::uint32_t op3 = 0) {
    FlatInstruction inst{};
    inst.opcode = opcode;
    inst.ops[0] = op0;
    inst.ops[1] = op1;
    inst.ops[2] = op2;
    inst.ops[3] = op3;
    return inst;
}

// Builds sum_loop(n): acc += i for i in [0, n); returns acc.
struct LoopProgram {
    std::vector<FlatInstruction> block0;
    std::vector<FlatInstruction> block1;
    std::vector<FlatInstruction> block2;
    std::vector<FlatInstruction> block3;
    std::vector<FlatBlock> blocks;
    FlatFunction fn{};

    explicit LoopProgram(const char* name) {
        // test-data opcodes: 4=Arg 1=ConstI64 10=Lt 17=Branch 5=Add 18=Jump 20=Return
        block0 = {inst_of(4, 0, 0), inst_of(1, 1, 0, 0), inst_of(1, 2, 0, 0), inst_of(1, 3, 1, 0),
                  inst_of(18, 1)};
        block1 = {inst_of(10, 4, 1, 0), inst_of(17, 4, 2, 3)};
        block2 = {inst_of(5, 2, 2, 1), inst_of(5, 1, 1, 3), inst_of(18, 1)};
        block3 = {inst_of(20, 2)};
        blocks = {FlatBlock{0, block0.data(), static_cast<std::uint32_t>(block0.size())},
                  FlatBlock{1, block1.data(), static_cast<std::uint32_t>(block1.size())},
                  FlatBlock{2, block2.data(), static_cast<std::uint32_t>(block2.size())},
                  FlatBlock{3, block3.data(), static_cast<std::uint32_t>(block3.size())}};
        fn.name = name;
        fn.entry_block = 0;
        fn.local_count = 5;
        fn.arg_count = 1;
        fn.blocks = blocks.data();
        fn.num_blocks = static_cast<std::uint32_t>(blocks.size());
    }
};

struct SimpleProgram {
    std::vector<FlatInstruction> insts;
    FlatBlock block{};
    FlatFunction fn{};

    SimpleProgram(const char* name, std::vector<FlatInstruction> instructions,
                  std::uint32_t local_count, std::uint32_t arg_count) {
        insts = std::move(instructions);
        block.id = 0;
        block.instructions = insts.data();
        block.num_instructions = static_cast<std::uint32_t>(insts.size());
        fn.name = name;
        fn.entry_block = 0;
        fn.local_count = local_count;
        fn.arg_count = arg_count;
        fn.blocks = &block;
        fn.num_blocks = 1;
    }
};

std::int64_t interp_flat(const FlatFunction& flat_fn, const std::array<std::int64_t, 8>& args) {
    std::vector<std::int64_t> locals(flat_fn.local_count, 0);
    std::vector<std::int64_t> block_pos(flat_fn.num_blocks, 0);
    for (std::uint32_t idx = 0; idx < flat_fn.num_blocks; ++idx)
        block_pos[idx] = idx;
    auto find_block = [&](std::uint32_t id) -> std::int64_t {
        for (std::uint32_t idx = 0; idx < flat_fn.num_blocks; ++idx)
            if (flat_fn.blocks[idx].id == id)
                return static_cast<std::int64_t>(idx);
        return -1;
    };
    std::int64_t block_idx = find_block(flat_fn.entry_block);
    std::uint32_t pc = 0;
    for (;;) {
        const auto& block = flat_fn.blocks[static_cast<std::size_t>(block_idx)];
        const auto& inst = block.instructions[pc];
        const std::uint32_t dst = inst.ops[0];
        const std::uint32_t lhs = inst.ops[1];
        const std::uint32_t rhs = inst.ops[2];
        switch (inst.opcode) {
            case 0:
                ++pc;
                break;
            case 1: {
                const std::uint64_t raw = static_cast<std::uint64_t>(inst.ops[1]) |
                                          (static_cast<std::uint64_t>(inst.ops[2]) << 32U);
                locals[dst] = static_cast<std::int64_t>(
                    static_cast<std::uint64_t>(static_cast<std::int64_t>(raw)) << 1U);
                ++pc;
                break;
            }
            case 32:
                locals[dst] = inst.ops[1] != 0 ? 7 : 3;
                ++pc;
                break;
            case 3:
                locals[dst] = locals[lhs];
                ++pc;
                break;
            case 4:
                locals[dst] = args[lhs];
                ++pc;
                break;
            case 5:
                locals[dst] = locals[lhs] + locals[rhs];
                ++pc;
                break;
            case 6:
                locals[dst] = locals[lhs] - locals[rhs];
                ++pc;
                break;
            case 7:
                locals[dst] = (locals[lhs] >> 1) * locals[rhs];
                ++pc;
                break;
            case 9:
                locals[dst] = locals[lhs] == locals[rhs] ? 7 : 3;
                ++pc;
                break;
            case 10:
                locals[dst] = locals[lhs] < locals[rhs] ? 7 : 3;
                ++pc;
                break;
            case 11:
                locals[dst] = locals[lhs] > locals[rhs] ? 7 : 3;
                ++pc;
                break;
            case 12:
                locals[dst] = locals[lhs] <= locals[rhs] ? 7 : 3;
                ++pc;
                break;
            case 13:
                locals[dst] = locals[lhs] >= locals[rhs] ? 7 : 3;
                ++pc;
                break;
            case 16:
                locals[dst] = locals[lhs] == 3 ? 7 : 3;
                ++pc;
                break;
            case 17:
                block_idx = locals[dst] != 3 ? find_block(inst.ops[1]) : find_block(inst.ops[2]);
                pc = 0;
                break;
            case 18:
                block_idx = find_block(inst.ops[0]);
                pc = 0;
                break;
            case 20:
                return locals[dst];
            case 38:
                locals[dst] = (static_cast<std::uint64_t>(locals[lhs]) & 0x3fU) == 0x21U ? 7 : 3;
                ++pc;
                break;
            default:
                return 0;
        }
    }
}

bool run_semantics_and_fallback() {
    std::println("\n--- #6169 AC: semantics + fallback ---");
    aura::jit::tier1::reset_stats_for_test();
    SimpleProgram add_prog(
        "tier1_add", {inst_of(4, 0, 0), inst_of(1, 1, 7, 0), inst_of(5, 2, 0, 1), inst_of(20, 2)},
        3, 1);
    const auto add = aura::jit::tier1::compile(add_prog.fn);
    CHECK(add.fn != nullptr, "compile add scalar function");
    if (add.fn != nullptr) {
        for (std::int64_t value : {0, 1, -5, 1000}) {
            std::array<std::int64_t, 8> args{};
            args[0] = value << 1;
            std::array<std::int64_t, 8> locals{};
            locals[0] = args[0];
            aura::jit::tier1::begin_call(nullptr);
            const auto got = add.fn(locals.data(), 1);
            const bool fallback = aura::jit::tier1::end_call();
            CHECK(!fallback && got == ((value + 7) << 1),
                  std::format("add stub matches interpreter for {}", value));
        }
    }
    // Non-fixnum arg -> prologue guard signals fallback.
    if (add.fn != nullptr) {
        std::array<std::int64_t, 8> locals{};
        locals[0] = 7; // bool tag (odd)
        aura::jit::tier1::begin_call(nullptr);
        (void)add.fn(locals.data(), 1);
        CHECK(aura::jit::tier1::end_call(), "non-fixnum arg triggers fallback");
    }
    // Overflow -> fallback.
    constexpr std::int64_t kMaxFixnum = std::numeric_limits<std::int64_t>::max() / 2;
    SimpleProgram ovf_prog("tier1_ovf",
                           {inst_of(4, 0, 0),
                            inst_of(1, 1, static_cast<std::uint32_t>(kMaxFixnum),
                                    static_cast<std::uint32_t>(kMaxFixnum >> 32U)),
                            inst_of(5, 2, 0, 0), inst_of(5, 2, 2, 1), inst_of(20, 2)},
                           3, 1);
    const auto ovf = aura::jit::tier1::compile(ovf_prog.fn);
    CHECK(ovf.fn != nullptr, "compile overflow probe");
    if (ovf.fn != nullptr) {
        std::array<std::int64_t, 8> locals{};
        locals[0] = (kMaxFixnum - 1) << 1;
        aura::jit::tier1::begin_call(nullptr);
        (void)ovf.fn(locals.data(), 1);
        CHECK(aura::jit::tier1::end_call(), "fixnum overflow triggers fallback");
    }
    // Loop semantics + backedge state/safepoint check.
    LoopProgram loop("tier1_sum");
    const auto compiled_loop = aura::jit::tier1::compile(loop.fn);
    CHECK(compiled_loop.fn != nullptr, "compile loop function");
    if (compiled_loop.fn != nullptr) {
        std::array<std::int64_t, 8> args{};
        args[0] = 100 << 1; // n = 100
        std::array<std::int64_t, 8> locals{};
        locals[0] = args[0];
        aura::jit::tier1::begin_call(nullptr);
        const auto got = compiled_loop.fn(locals.data(), 1);
        const bool fallback = aura::jit::tier1::end_call();
        CHECK(!fallback && got == 4950 * 2, "loop sum matches interpreter");
        CHECK(got == interp_flat(loop.fn, args), "loop matches reference interpreter");
        std::atomic<int> state{2};
        locals[0] = 1000 << 1;
        aura::jit::tier1::begin_call(&state);
        const auto ok_val = compiled_loop.fn(locals.data(), 1);
        CHECK(!aura::jit::tier1::end_call() && ok_val == 499500 * 2,
              "Live tier state loop completes");
        state.store(3, std::memory_order_release);
        locals[0] = 100000 << 1;
        aura::jit::tier1::begin_call(&state);
        (void)compiled_loop.fn(locals.data(), 1);
        CHECK(aura::jit::tier1::end_call(), "invalidated tier state aborts at backedge poll");
    }
    // Unsupported opcode refuses cleanly.
    SimpleProgram unsupported("tier1_call", {inst_of(19, 0, 0, 0, 0), inst_of(20, 0)}, 1, 0);
    CHECK(aura::jit::tier1::compile(unsupported.fn).fn == nullptr, "unsupported opcode refused");
    const auto stats = aura::jit::tier1::stats();
    CHECK(stats.compiled >= 3, "compiled counter bumped");
    CHECK(stats.calls >= 8, "built-in call counter bumped");
    CHECK(stats.code_bytes > 0, "code bytes tracked");
    return true;
}

bool run_compile_latency() {
    std::println("\n--- #6169 AC: Tier-1 compile latency (<=0.3ms / P99<=1ms) ---");
    constexpr int kSamples = 200;
    std::vector<double> micros;
    micros.reserve(kSamples);
    int compiled_count = 0;
    for (int idx = 0; idx < kSamples; ++idx) {
        const std::string name = "tier1_lat_" + std::to_string(idx);
        SimpleProgram prog(name.c_str(),
                           {inst_of(4, 0, 0), inst_of(1, 1, static_cast<std::uint32_t>(idx + 1), 0),
                            inst_of(5, 2, 0, 1), inst_of(6, 3, 2, 1), inst_of(20, 3)},
                           4, 1);
        const auto started = std::chrono::steady_clock::now();
        const auto result = aura::jit::tier1::compile(prog.fn);
        const auto finished = std::chrono::steady_clock::now();
        micros.push_back(std::chrono::duration<double, std::micro>(finished - started).count());
        if (result.fn != nullptr)
            ++compiled_count;
    }
    CHECK(compiled_count == kSamples, "all latency probes compiled");
    std::sort(micros.begin(), micros.end());
    const double average =
        std::accumulate(micros.begin(), micros.end(), 0.0) / static_cast<double>(micros.size());
    const auto p99_idx = static_cast<std::size_t>(micros.size() * 99U / 100U);
    const double p99 = micros[std::min(p99_idx, micros.size() - 1U)];
    std::println("  tier1 compile latency: avg={:.1f}us p99={:.1f}us max={:.1f}us", average, p99,
                 micros.back());
    CHECK(average <= 300.0, "average Tier-1 compile <= 0.3ms");
    CHECK(p99 <= 1000.0, "P99 Tier-1 compile <= 1ms");
    return true;
}

bool run_interpreter_speedup() {
    std::println("\n--- #6169 AC: Tier-1 vs interpreter speedup (>=3x) ---");
    LoopProgram loop("tier1_speed");
    const auto compiled = aura::jit::tier1::compile(loop.fn);
    CHECK(compiled.fn != nullptr, "speedup loop compiled");
    if (compiled.fn == nullptr)
        return false;
    constexpr std::int64_t kN = 300000;
    std::array<std::int64_t, 8> args{};
    args[0] = kN << 1;
    std::array<std::int64_t, 8> locals{};
    locals[0] = args[0];
    const auto expected = (kN * (kN - 1) / 2) * 2;

    double stencil_wall_ms = 0.0;
    double interp_wall_ms = 0.0;
    auto wall_ms = [](std::chrono::steady_clock::time_point a,
                      std::chrono::steady_clock::time_point b) -> double {
        return std::chrono::duration<double, std::milli>(b - a).count();
    };
    auto measure_stencil = [&]() -> double {
        locals.fill(0);
        locals[0] = args[0];
        const auto wall_started = std::chrono::steady_clock::now();
        const double started = thread_cpu_ms();
        aura::jit::tier1::begin_call(nullptr);
        const auto got = compiled.fn(locals.data(), 1);
        const bool fallback = aura::jit::tier1::end_call();
        const double finished = thread_cpu_ms();
        stencil_wall_ms += wall_ms(wall_started, std::chrono::steady_clock::now());
        CHECK(!fallback && got == expected, "speedup stencil result");
        return finished - started;
    };
    auto measure_interp = [&]() -> double {
        const auto wall_started = std::chrono::steady_clock::now();
        const double started = thread_cpu_ms();
        const auto got = interp_flat(loop.fn, args);
        const double finished = thread_cpu_ms();
        interp_wall_ms += wall_ms(wall_started, std::chrono::steady_clock::now());
        CHECK(got == expected, "speedup interpreter result");
        return finished - started;
    };
    // Min of interleaved reps in thread CPU time, the same estimator
    // test_pmr_alloc_fiber_safe uses for its relative budget: both sides get
    // the same warm caches and neither absorbs a sibling test's preemption.
    constexpr int kReps = 5;
    double stencil_ms = std::numeric_limits<double>::infinity();
    double interp_ms = std::numeric_limits<double>::infinity();
    for (int rep = 0; rep < kReps; ++rep) {
        stencil_ms = std::min(stencil_ms, measure_stencil());
        interp_ms = std::min(interp_ms, measure_interp());
    }
    const double speedup = stencil_ms > 0.0 ? interp_ms / stencil_ms : 0.0;
    std::println("  loop N={}: tier1={:.3f}ms interpreter={:.3f}ms speedup={:.2f}x (thread CPU, "
                 "min of {}); wall total tier1={:.3f}ms interpreter={:.3f}ms",
                 kN, stencil_ms, interp_ms, speedup, kReps, stencil_wall_ms, interp_wall_ms);
    CHECK(speedup >= 3.0, "Tier-1 is >=3x faster than interpreter");
    return true;
}


bool run_arena_release_and_deferred_unmap() {
    std::println("\n--- #6233 AC: Tier-1 ExecCodeArena release, bounded VMAs & deferred unmap ---");
    const auto before = aura::jit::tier1::stats();
    constexpr int kRounds = 64;
    for (int i = 0; i < kRounds; ++i) {
        const std::string name = "tier1_rel_" + std::to_string(i);
        SimpleProgram prog(name.c_str(),
                           {inst_of(4, 0, 0), inst_of(1, 1, static_cast<std::uint32_t>(i + 1), 0),
                            inst_of(5, 2, 0, 1), inst_of(20, 2)},
                           3, 1);
        const auto res = aura::jit::tier1::compile(prog.fn);
        CHECK(res.fn != nullptr, "#6233: stencil compiled");
        if (res.fn != nullptr) {
            std::array<std::int64_t, 4> locals{};
            locals[0] = 10 << 1;
            aura::jit::tier1::begin_call(nullptr);
            const auto got = res.fn(locals.data(), 1);
            const bool fb = aura::jit::tier1::end_call();
            CHECK(!fb && got == ((10 + i + 1) << 1), "#6233: freshly emitted stencil executed");
            aura::jit::tier1::release(res.fn);
        }
    }
    const auto after = aura::jit::tier1::stats();
    CHECK(after.live_mappings == before.live_mappings,
          "#6233: live_mappings bounded after release (no VMA leak)");
    CHECK(after.unmapped_mappings >= before.unmapped_mappings + kRounds,
          "#6233: released Tier-1 mappings munmapped");

    // Deferred unmap while a Tier-1 frame is active: must stay retired until end_call().
    SimpleProgram deferred_prog("tier1_deferred", {inst_of(4, 0, 0), inst_of(20, 0)}, 1, 1);
    const auto def_res = aura::jit::tier1::compile(deferred_prog.fn);
    CHECK(def_res.fn != nullptr, "#6233: deferred test stencil compiled");
    if (def_res.fn != nullptr) {
        const auto unmap_before = aura::jit::tier1::stats().unmapped_mappings;
        aura::jit::tier1::begin_call(nullptr);
        aura::jit::tier1::release(def_res.fn);
        const auto during = aura::jit::tier1::stats();
        CHECK(during.retired_mappings >= 1 && during.unmapped_mappings == unmap_before,
              "#6233: active Tier-1 call defers munmap until quiescent");
        std::array<std::int64_t, 2> locals{};
        locals[0] = 42 << 1;
        const auto got = def_res.fn(locals.data(), 1);
        const bool fb = aura::jit::tier1::end_call();
        CHECK(!fb && got == (42 << 1), "#6233: active Tier-1 call finished safely before unmap");
        const auto drained = aura::jit::tier1::stats();
        CHECK(drained.retired_mappings == 0 && drained.unmapped_mappings > unmap_before,
              "#6233: deferred mapping unmapped once end_call() drained active calls");
    }
    return true;
}

} // namespace

int main() {
    std::println("═══ Tier-1 Copy-and-Patch stencil tests (#6169) ═══");
    run_semantics_and_fallback();
    run_compile_latency();
    run_interpreter_speedup();
    run_arena_release_and_deferred_unmap();
    std::println("\n──────────────────────────────────────");
    std::println("Total: {}/{} passed", aura::test::g_passed,
                 aura::test::g_passed + aura::test::g_failed);
    return aura::test::g_failed == 0 ? 0 : 1;
}
