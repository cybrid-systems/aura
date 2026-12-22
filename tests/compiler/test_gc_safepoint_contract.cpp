// @category: unit
// @reason: Issue #6140 - JIT return-root handle replaces cycle grace, AOT-C
// cell writes run the host barrier hook, and test/sanitizer builds default to
// Hard lock-order audit.
#include "compiler/lock_order_audit.h"
#include "test_harness.hpp"
#include <atomic>
#include <cstdint>
#include <fstream>
#include <print>
#include <string>
import std;
import aura.compiler.service;
import aura.compiler.value;
extern "C" void aura_jit_ret_root_set(std::int64_t v);
extern "C" void aura_jit_ret_root_clear();
extern "C" void aura_pair_roots_scan(void (*cb)(std::int64_t, void*), void* ud);
namespace {
using aura::compiler::lock_order::apply_production_lock_order_default;
using aura::compiler::lock_order::force_audit_mode_for_test;
using aura::compiler::lock_order::g_lock_order_mode;
using aura::compiler::lock_order::kLockOrderHardDefaultBuild;
using aura::compiler::lock_order::lock_order_mode;
using aura::test::g_failed;
using aura::test::g_passed;
std::string read_file(const char* path) {
    for (const auto& p :
         {std::string(path), std::string("../") + path, std::string("../../") + path}) {
        std::ifstream in(p);
        if (!in)
            continue;
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }
    return {};
}
void scan_collect(std::int64_t v, void* ud) {
    static_cast<std::vector<std::int64_t>*>(ud)->push_back(v);
}
} // namespace
int main() {
    std::println("=== Issue #6140: GC safepoint / AOT write barrier / lock audit ===");
    // 1. Test builds are compiled with AURA_TEST_BUILD -> hard lock audit.
    CHECK(kLockOrderHardDefaultBuild, "6140 AC3: test build sets hard-audit default");
    g_lock_order_mode.store(0, std::memory_order_release);
    CHECK(lock_order_mode() == 3, "6140 AC3: lazy mode default is Hard in test build");
    force_audit_mode_for_test(0);
    apply_production_lock_order_default(/*sandbox_off=*/true);
    CHECK(lock_order_mode() == 3, "6140 AC3: sandbox=off stays Hard in test build");
    CHECK(aura::compiler::lock_order::lock_order_canary_enabled(), "6140 AC3: Hard canary armed");
    force_audit_mode_for_test(1);
    // 2. Return-root handle is scanned before/after the frame-root pop window.
    aura_jit_ret_root_clear();
    aura_jit_ret_root_set(0x1234567);
    std::vector<std::int64_t> seen;
    aura_pair_roots_scan(&scan_collect, &seen);
    bool found = false;
    for (const auto v : seen)
        if (v == 0x1234567)
            found = true;
    CHECK(found, "6140 AC1: JIT return-root handle is visible to pair/string scan");
    aura_jit_ret_root_clear();
    seen.clear();
    aura_pair_roots_scan(&scan_collect, &seen);
    found = false;
    for (const auto v : seen)
        if (v == 0x1234567)
            found = true;
    CHECK(!found, "6140 AC1: cleared return-root handle is no longer scanned");
    // 3. Source contracts: no one-cycle sweep grace; return root emitted;
    // AOT-C cell/vector/closure writes call the host barrier hook.
    const auto jit = read_file("src/compiler/aura_jit.cpp");
    CHECK(jit.find("aura_jit_ret_root_set") != std::string::npos,
          "6140 AC1: JIT epilogue emits return-root publication");
    CHECK(jit.find("flat_function_has_gc_point") != std::string::npos,
          "6140 AC1: lowering validates GC-triggering point contract");
    CHECK(jit.find("AURA_HOT_CONTRACT(root_n >= fn.local_count)") != std::string::npos,
          "6140 AC1: root slot count hot contract present");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    CHECK(rt.find("g_string_sweep_prev_mint_limit") == std::string::npos,
          "6140 AC1: JIT string sweep no longer keeps a cycle grace watermark");
    CHECK(rt.find("sweep_limit = window.mint_limit") != std::string::npos,
          "6140 AC1: sweep uses the current cycle mint limit directly");
    const auto ssot = read_file("src/compiler/runtime_ssot.cpp");
    CHECK(ssot.find("return_root") != std::string::npos,
          "6140 AC1: PairRootCtx carries the return-root handle");
    const auto aot = read_file("lib/rt/obj.c");
    CHECK(aot.find("aura_rt_set_write_barrier") != std::string::npos,
          "6140 AC2: AOT-C runtime exposes write-barrier hook");
    CHECK(aot.find("aura_rt_write_barrier(g_cells[idx], val)") != std::string::npos,
          "6140 AC2: aura_rt_cell_set calls the barrier hook");
    CHECK(aot.find("aura_rt_write_barrier(g_vecs[vid].item[idx], val)") != std::string::npos,
          "6140 AC2: aura_rt_vec_set calls the barrier hook");
    CHECK(aot.find("aura_rt_write_barrier(g_clos[idx].env[env_idx], val)") != std::string::npos,
          "6140 AC2: aura_rt_closure_capture calls the barrier hook");
    const auto audit = read_file("src/compiler/lock_order_audit.h");
    CHECK(audit.find("AURA_LOCK_ORDER_HARD_BUILD") != std::string::npos,
          "6140 AC3: lock audit declares hard-default build macro");
    std::println("test_gc_safepoint_contract_6140: {}/{} passed", g_passed, g_passed + g_failed);
    return g_failed == 0 ? 0 : 1;
}
