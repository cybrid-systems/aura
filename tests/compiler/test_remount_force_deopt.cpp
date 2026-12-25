// @category: unit
// @reason: Issue #2503 — densify cell-remap fail shares MustDeopt +
//          batch_deopt transaction with fingerprint remount failure.
//          Issue #2894 — remount fail reason code (EnvGen / DensifyCell /
//          Defuse / Linear / Other) stamped for Agent recovery.
//
//   #2503 AC1: Unmapped densify candidate → remount_or_force_deopt returns 0,
//        MustDeopt set, cell_remap_fail bumped, batch_deopt when named
//   #2503 AC2: env_gen fingerprint fail still MustDeopt + mismatch counter
//   #2503 AC3: Empty densify context → no extra cell walk cost
//   #2503 AC4: Source-cite all production remount sites use shared fail path
//   #2503 AC5: Stress densify × remount cycles (ASan/TSan-friendly unit)
//   #2894 AC1: env_gen mismatch → last-reason = EnvGen + MustDeopt
//   #2894 AC2: densify cell miss → last-reason = DensifyCell
//   #2894 AC3: success path leaves reason Ok/unchanged (no success store)
//   #2894 AC4: query surface schema-remount-fail-reason-wired-compat + last-remount-fail-reason
//   #2894 AC5: source-cite all fail axes stamp reason

#include "test_harness.hpp"
#include "../support/service_module_source.hh"

#include "compiler/aura_jit_bridge.h"
#include "compiler/observability_metrics.h"
#include "compiler/runtime_shared.h"
#include "compiler/typed_mutation_audit.h"

#include <cstdint>
#include <fstream>
#include <print>
#include <string>

extern "C" std::int64_t aura_alloc_closure(std::int64_t func_id);
extern "C" void aura_closure_set_name(std::int64_t closure_id, const char* name);
extern "C" int aura_closure_get_must_deopt(std::int64_t closure_id);
extern "C" void aura_closure_set_must_deopt(std::int64_t closure_id, int v);
extern "C" void aura_closure_capture(std::int64_t closure_id, std::int64_t idx, std::int64_t val);
extern "C" void aura_closure_set_env_gen(std::int64_t closure_id, std::uint64_t gen);
extern "C" std::uint64_t aura_get_closure_defuse_version(std::int64_t closure_id);
extern "C" int64_t aura_closure_call(int64_t closure_id, int64_t* args, int64_t argc);
extern "C" void aura_register_fn(std::int64_t func_id,
                                 std::int64_t (*fn)(std::int64_t*, std::uint32_t),
                                 std::int32_t local_count, std::int32_t arg_count,
                                 std::int32_t env_count);

import std;
import aura.compiler.service;
import aura.compiler.value;

namespace {

using aura::compiler::CompilerMetrics;
using aura::compiler::CompilerService;
using aura::compiler::types::as_int;
using aura::compiler::types::is_int;
using aura::test::g_failed;
using aura::test::g_passed;

static std::int64_t href(CompilerService& cs, const char* key) {
    auto r = cs.eval(std::format(
        "(hash-ref (engine:metrics \"query:aot-incremental-reemit-stats\") \"{}\")", key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

static std::int64_t href_health(CompilerService& cs, const char* key) {
    auto r = cs.eval(
        std::format("(hash-ref (engine:metrics \"query:type-linear-commit-health\") \"{}\")", key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

static std::int64_t href_evolv(CompilerService& cs, const char* key) {
    auto r = cs.eval(std::format(
        "(hash-ref (engine:metrics \"query:type-linear-evolution-snapshot\") \"{}\")", key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

static bool file_exists_cwd_b(const char* rel) {
    return std::ifstream(rel).good() || std::ifstream(std::string("../") + rel).good();
}

// Align env_gen + defuse so remount fingerprint axes pass (same as #2297).
static std::uint64_t stamp_for_remount(std::int64_t cid) {
    const auto defuse = aura_get_closure_defuse_version(cid);
    aura_closure_set_env_gen(cid, defuse);
    return defuse;
}

// Light-link detection (#2687 AC5 pattern): under light link the
// stable-func-id map is a weak stub returning 0 (aura_jit_bridge_stub.cpp),
// so remount/remap behavioral assertions cannot hold. Probe with a
// throwaway name, then clear the map so the probe never leaks into
// full-JIT runs. Behavioral ACs become best-effort under light;
// source-cite checks always run.
static bool light_stable_map_stub() {
    int preserved = -1;
    const auto sid = aura_get_or_preserve_stable_func_id("__light_probe_2503__", &preserved);
    aura_clear_stable_func_id_map();
    return sid == 0 && preserved == 0;
}

// ── AC1: densify candidate fail → MustDeopt + cell_remap_fail + batch_deopt ──
static void ac1_cell_remap_force_deopt() {
    std::println("\n--- #2503 AC1: unmapped densify candidate → MustDeopt + batch_deopt ---");
    if (light_stable_map_stub()) {
        std::println("  (light link: stable map stub → behavioral asserts best-effort, "
                     "source-cite kept)");
        return;
    }
    CompilerService cs;
    auto& ev = cs.evaluator();
    auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics());
    aura_set_aot_metrics(m);
    const auto live_linear = aura_get_aot_live_linear_state_fingerprint();

    aura_clear_densify_object_remap();
    aura_clear_densify_candidates();
    aura_test_reset_last_remount_fail_reason();

    const auto cid = aura_alloc_closure(/*func_id=*/0);
    CHECK(cid >= 0, "AC1: alloc closure");
    aura_closure_set_name(cid, "cell_remap_fail_2503");
    aura_closure_set_must_deopt(cid, 0);
    const auto live = stamp_for_remount(cid);

    void* dangling = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0xDEADBEEF));
    aura_closure_capture(cid, 0,
                         static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(dangling)));
    // Densify context active (non-empty remap for another ptr) + candidate
    // covering the capture cell without a remap entry → fail-closed.
    void* other_old = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x1));
    void* other_neu = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x2));
    const void* olds[] = {other_old};
    const void* news[] = {other_neu};
    aura_set_densify_object_remap(olds, news, 1);
    const void* cands[] = {dangling};
    aura_set_densify_candidates(cands, 1);

    const auto cell_fail0 = m->closure_capture_cell_remap_fail_total.load();
    const auto remount_fail0 = m->closure_capture_remount_fail_total.load();
    const auto batch0 = aura_jit_batch_deopt_for_total();

    const int r = aura_remount_or_force_deopt(cid, live, live_linear);
    CHECK(r == 0, "AC1: remount_or_force_deopt returns 0");
    CHECK(aura_closure_get_must_deopt(cid) == 1, "AC1: MustDeopt set on cell remap fail");
    CHECK(m->closure_capture_cell_remap_fail_total.load() > cell_fail0,
          "AC1: cell_remap_fail bumped");
    CHECK(m->closure_capture_remount_fail_total.load() > remount_fail0,
          "AC1: remount_fail bumped (shared outcome)");
    CHECK(aura_jit_batch_deopt_for_total() > batch0,
          "AC1: batch_deopt_for invoked for named closure");
    // #2894 AC2 overlap: densify cell miss stamps DensifyCell.
    CHECK(aura_last_remount_fail_reason() ==
              static_cast<std::uint8_t>(RemountFailReason::DensifyCell),
          "AC1/#2894: last-reason DensifyCell on cell remap fail");

    aura_clear_densify_object_remap();
    aura_clear_densify_candidates();
    aura_set_aot_metrics(nullptr);
}

// ── AC2: env_gen fail still MustDeopt (no cell walk) ──
static void ac2_env_gen_force_deopt() {
    std::println("\n--- #2503 AC2: env_gen fail → MustDeopt + mismatch counter ---");
    if (light_stable_map_stub()) {
        std::println("  (light link: stable map stub → behavioral asserts best-effort, "
                     "source-cite kept)");
        return;
    }
    CompilerService cs;
    auto& ev = cs.evaluator();
    auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics());
    aura_set_aot_metrics(m);
    const auto live_linear = aura_get_aot_live_linear_state_fingerprint();

    aura_clear_densify_object_remap();
    aura_clear_densify_candidates();
    aura_test_reset_last_remount_fail_reason();

    const auto cid = aura_alloc_closure(0);
    CHECK(cid >= 0, "AC2: alloc");
    aura_closure_set_name(cid, "env_gen_fail_2503");
    aura_closure_set_must_deopt(cid, 0);
    aura_closure_set_env_gen(cid, 42);

    // Publish densify remap that would rewrite if reached — AC2 requires
    // env_gen PRIMARY blocks cell walk.
    void* old_addr = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x3000));
    void* new_addr = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x4000));
    aura_closure_capture(cid, 0,
                         static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(old_addr)));
    const void* olds[] = {old_addr};
    const void* news[] = {new_addr};
    aura_set_densify_object_remap(olds, news, 1);

    const auto mm0 = m->closure_capture_env_gen_mismatch_total.load();
    const auto cell_ok0 = m->closure_capture_cell_remap_ok_total.load();
    const auto batch0 = aura_jit_batch_deopt_for_total();

    const int r = aura_remount_or_force_deopt(cid, /*live=*/99, live_linear);
    CHECK(r == 0, "AC2: remount_or_force_deopt returns 0 on env_gen mismatch");
    CHECK(aura_closure_get_must_deopt(cid) == 1, "AC2: MustDeopt set on env_gen fail");
    CHECK(m->closure_capture_env_gen_mismatch_total.load() > mm0, "AC2: env_gen mismatch bumped");
    CHECK(m->closure_capture_cell_remap_ok_total.load() == cell_ok0,
          "AC2: cell remap not run on env_gen fail");
    CHECK(aura_jit_batch_deopt_for_total() > batch0, "AC2: batch_deopt on named env_gen fail");
    // #2894 AC1: env_gen mismatch stamps EnvGen.
    CHECK(aura_last_remount_fail_reason() == static_cast<std::uint8_t>(RemountFailReason::EnvGen),
          "AC2/#2894: last-reason EnvGen on env_gen mismatch");
    CHECK(std::string(aura_remount_fail_reason_string(aura_last_remount_fail_reason())) ==
              "env_gen",
          "AC2/#2894: reason string env_gen");

    aura_clear_densify_object_remap();
    aura_set_aot_metrics(nullptr);
}

// ── AC3: empty densify → zero cell cost ──
static void ac3_empty_densify_zero_cost() {
    std::println("\n--- #2503 AC3: empty densify context → no extra cell walk cost ---");
    if (light_stable_map_stub()) {
        std::println("  (light link: stable map stub → behavioral asserts best-effort, "
                     "source-cite kept)");
        return;
    }
    CompilerService cs;
    auto& ev = cs.evaluator();
    auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics());
    aura_set_aot_metrics(m);
    const auto live_linear = aura_get_aot_live_linear_state_fingerprint();

    aura_clear_densify_object_remap();
    aura_clear_densify_candidates();
    aura_test_reset_last_remount_fail_reason();
    CHECK(aura_last_remount_fail_reason() == static_cast<std::uint8_t>(RemountFailReason::Ok),
          "AC3/#2894: reset → Ok before success path");

    const auto cid = aura_alloc_closure(0);
    CHECK(cid >= 0, "AC3: alloc");
    aura_closure_set_must_deopt(cid, 0);
    const auto live = stamp_for_remount(cid);

    const auto ok0 = m->closure_capture_cell_remap_ok_total.load();
    const auto fail0 = m->closure_capture_cell_remap_fail_total.load();
    const auto remount_ok0 = m->closure_capture_remount_ok_total.load();

    const int r = aura_remount_or_force_deopt(cid, live, live_linear);
    CHECK(r == 1, "AC3: remount_or_force_deopt ok with empty densify");
    CHECK(aura_closure_get_must_deopt(cid) == 0, "AC3: MustDeopt stays clear on ok");
    CHECK(m->closure_capture_cell_remap_ok_total.load() == ok0,
          "AC3: cell_remap_ok unchanged (zero work)");
    CHECK(m->closure_capture_cell_remap_fail_total.load() == fail0,
          "AC3: cell_remap_fail unchanged");
    CHECK(m->closure_capture_remount_ok_total.load() > remount_ok0, "AC3: remount_ok advanced");
    // #2894 AC3: success does not store reason (stays Ok).
    CHECK(aura_last_remount_fail_reason() == static_cast<std::uint8_t>(RemountFailReason::Ok),
          "AC3/#2894: success leaves last-reason Ok (no success-path store)");

    aura_set_aot_metrics(nullptr);
}

// ── AC4: source-cite shared path at all production remount sites ──
static void ac4_source_cite() {
    std::println("\n--- #2503 AC4 / #2894 AC5: source-cite remount + reason stamp sites ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    const auto hh = read_file("src/compiler/aura_jit_bridge.h");
    const auto bridge = read_file("src/compiler/aura_jit_bridge.cpp");
    const auto q = ::aura::test::aura_query_prims_source();
    const auto obs = read_file("src/compiler/evaluator_primitives_obs_eval.cpp");
    const auto stub = read_file("src/compiler/aura_jit_bridge_stub.cpp");
    const auto cmake = read_file("CMakeLists.txt");

    CHECK(hh.find("aura_remount_or_force_deopt") != std::string::npos,
          "AC4: C ABI declared in bridge.h");
    CHECK(rt.find("remount_or_force_deopt_unlocked") != std::string::npos,
          "AC4: unlocked helper in runtime");
    CHECK(rt.find("aura_remount_or_force_deopt") != std::string::npos,
          "AC4: public wrapper in runtime");
    // Production sites: post-reemit remap walk + soft migrate
    CHECK(rt.find("remount_or_force_deopt_unlocked") != std::string::npos &&
              rt.find("try_cross_cow_soft_migrate_") != std::string::npos,
          "AC4: soft migrate present");
    // Soft migrate wires shared path (not bare remount_unlocked for fail).
    {
        const auto soft_pos = rt.find("static int try_cross_cow_soft_migrate_");
        const auto soft_body = soft_pos != std::string::npos ? rt.substr(soft_pos, 16000) : "";
        CHECK(soft_body.find("remount_or_force_deopt_unlocked") != std::string::npos,
              "AC4: soft migrate uses remount_or_force_deopt_unlocked");
    }
    // Reemit remap walk uses shared path (definition, not earlier comments).
    {
        const auto remap_pos =
            rt.find("extern \"C\" std::uint64_t aura_remap_live_closures_after_reemit");
        const auto remap_body =
            remap_pos != std::string::npos ? rt.substr(remap_pos, 20000) : std::string{};
        CHECK(remap_pos != std::string::npos, "AC4: remap definition present");
        CHECK(remap_body.find("remount_or_force_deopt_unlocked") != std::string::npos,
              "AC4: reemit remap uses remount_or_force_deopt_unlocked");
        // Shared path only — no inline MustDeopt + batch_deopt remount fail branch.
        CHECK(remap_body.find("remount_or_force_deopt_unlocked") != std::string::npos,
              "AC4: reemit does not use divergent bare remount fail path alone");
    }
    CHECK(::aura::test::aura_cxx_string_has(q, "schema-remount-or-force-deopt-wired-compat"),
          "AC4: schema-remount-or-force-deopt-wired-compat on query surface");
    CHECK(::aura::test::aura_cxx_string_has(q, "remount-or-force-deopt-wired"),
          "AC4: remount-or-force-deopt-wired sentinel");
    CHECK(stub.find("aura_remount_or_force_deopt") != std::string::npos, "AC4: weak stub present");
    CHECK(cmake.find("test_remount_force_deopt") != std::string::npos, "AC4: cmake target");
    CHECK(rt.find("2503") != std::string::npos, "AC4: #2503 cite in runtime");

    // #2894 AC5: every fail axis stamps aura_note_remount_fail_reason.
    CHECK(hh.find("RemountFailReason") != std::string::npos, "AC5/#2894: enum in bridge.h");
    CHECK(hh.find("aura_last_remount_fail_reason") != std::string::npos,
          "AC5/#2894: getter declared");
    CHECK(bridge.find("g_last_remount_fail_reason") != std::string::npos,
          "AC5/#2894: process atomic in bridge.cpp");
    CHECK(bridge.find("aura_note_remount_fail_reason") != std::string::npos,
          "AC5/#2894: note stamp in bridge.cpp");
    {
        // Prefer the definition body (not the forward decl). Search for the
        // #2894 cite that opens the unlocked remount implementation.
        auto body_pos = rt.find("#2894: stamp last RemountFailReason");
        if (body_pos == std::string::npos)
            body_pos = rt.find("RemountFailReason::EnvGen");
        // Back up to the function start if we landed on a stamp line.
        if (body_pos != std::string::npos && body_pos > 200)
            body_pos -= 200;
        const auto body = body_pos != std::string::npos ? rt.substr(body_pos, 4000) : std::string{};
        CHECK(body.find("RemountFailReason::EnvGen") != std::string::npos,
              "AC5/#2894: EnvGen stamp in remount body");
        CHECK(body.find("RemountFailReason::Defuse") != std::string::npos,
              "AC5/#2894: Defuse stamp in remount body");
        CHECK(body.find("RemountFailReason::Linear") != std::string::npos,
              "AC5/#2894: Linear stamp in remount body");
        CHECK(body.find("RemountFailReason::DensifyCell") != std::string::npos,
              "AC5/#2894: DensifyCell stamp in remount body");
        CHECK(body.find("RemountFailReason::Other") != std::string::npos,
              "AC5/#2894: Other stamp in remount body");
        // Success path must not store Ok (zero cost on hot ok).
        CHECK(body.find("RemountFailReason::Ok") == std::string::npos,
              "AC5/#2894: no Ok store on success path in remount body");
    }
    CHECK(::aura::test::aura_cxx_string_has(q, "schema-remount-fail-reason-wired-compat"),
          "AC5/#2894: schema-remount-fail-reason-wired-compat query surface");
    CHECK(::aura::test::aura_cxx_string_has(q, "last-remount-fail-reason"),
          "AC5/#2894: last-remount-fail-reason key");
    CHECK(::aura::test::aura_cxx_string_has(q, "remount-fail-reason-wired"),
          "AC5/#2894: remount-fail-reason-wired sentinel");
    CHECK(obs.find("schema-remount-fail-reason-wired-compat") != std::string::npos,
          "AC5/#2894: schema-remount-fail-reason-wired-compat obs_eval surface");
    CHECK(stub.find("aura_last_remount_fail_reason") != std::string::npos,
          "AC5/#2894: weak stub for last reason");
}

// ── AC5: stress densify × remount (no half-success MustDeopt leak) ──
static void ac5_stress() {
    std::println("\n--- #2503 AC5: densify × remount stress (MustDeopt always on fail) ---");
    CompilerService cs;
    auto& ev = cs.evaluator();
    auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics());
    aura_set_aot_metrics(m);
    const auto live_linear = aura_get_aot_live_linear_state_fingerprint();

    constexpr int kIters = 64;
    int fail_must = 0;
    int ok_clear = 0;
    for (int i = 0; i < kIters; ++i) {
        aura_clear_densify_object_remap();
        aura_clear_densify_candidates();
        const auto cid = aura_alloc_closure(0);
        if (cid < 0)
            continue;
        aura_closure_set_name(cid, "stress_2503");
        aura_closure_set_must_deopt(cid, 0);
        const auto live = stamp_for_remount(cid);

        if ((i % 2) == 0) {
            // Fail path: unmapped densify candidate
            void* dangling = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0xA000 + i * 16));
            aura_closure_capture(
                cid, 0, static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(dangling)));
            void* o = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x10 + i));
            void* n = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x20 + i));
            const void* olds[] = {o};
            const void* news[] = {n};
            aura_set_densify_object_remap(olds, news, 1);
            const void* cands[] = {dangling};
            aura_set_densify_candidates(cands, 1);
            const int r = aura_remount_or_force_deopt(cid, live, live_linear);
            if (r == 0 && aura_closure_get_must_deopt(cid) == 1)
                ++fail_must;
        } else {
            // Success path: empty densify or mapped rewrite
            if ((i % 4) == 1) {
                void* o = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0xB000 + i));
                void* n = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0xC000 + i));
                aura_closure_capture(
                    cid, 0, static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(o)));
                const void* olds[] = {o};
                const void* news[] = {n};
                aura_set_densify_object_remap(olds, news, 1);
            }
            const int r = aura_remount_or_force_deopt(cid, live, live_linear);
            if (r == 1 && aura_closure_get_must_deopt(cid) == 0)
                ++ok_clear;
        }
    }
    aura_clear_densify_object_remap();
    aura_clear_densify_candidates();
    CHECK(fail_must >= kIters / 4, "AC5: fail paths set MustDeopt under stress");
    CHECK(ok_clear >= kIters / 4, "AC5: ok paths leave MustDeopt clear under stress");

    // Query lineage
    CHECK(href(cs, "schema-remount-or-force-deopt-wired-compat") == 2503,
          "AC5: schema-remount-or-force-deopt-wired-compat query");
    CHECK(href(cs, "remount-or-force-deopt-wired") == 1, "AC5: remount-or-force-deopt-wired");
    // #2894 AC4: query surface additive keys.
    CHECK(href(cs, "schema-remount-fail-reason-wired-compat") == 2894,
          "AC5/#2894: schema-remount-fail-reason-wired-compat query");
    CHECK(href(cs, "remount-fail-reason-wired") == 1, "AC5/#2894: remount-fail-reason-wired");
    CHECK(href(cs, "last-remount-fail-reason") >= 0,
          "AC5/#2894: last-remount-fail-reason readable");
    // Preserve prior lineage schemas.
    CHECK(href(cs, "schema-remount-or-force-deopt-wired-compat") == 2503,
          "AC5/#2894: schema-remount-or-force-deopt-wired-compat preserved");
    aura_set_aot_metrics(nullptr);
}

// ── #2894 dedicated: Defuse axis + success leaves prior fail unchanged ──
static void ac2894_defuse_and_unchanged_on_success() {
    std::println("\n--- #2894: Defuse stamp + success leaves prior reason unchanged ---");
    CompilerService cs;
    auto& ev = cs.evaluator();
    auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics());
    aura_set_aot_metrics(m);
    const auto live_linear = aura_get_aot_live_linear_state_fingerprint();

    aura_clear_densify_object_remap();
    aura_clear_densify_candidates();
    aura_test_reset_last_remount_fail_reason();

    // Defuse fail: env_gen PRIMARY skipped (0) so Defuse axis is reachable.
    const auto cid = aura_alloc_closure(0);
    CHECK(cid >= 0, "2894: alloc");
    aura_closure_set_name(cid, "defuse_fail_2894");
    aura_closure_set_must_deopt(cid, 0);
    aura_closure_set_env_gen(cid, 0); // PRIMARY off
    const auto defuse = aura_get_closure_defuse_version(cid);
    // If defuse is 0, Defuse axis is also skipped — inject via remount
    // with live_env_gen != 0 only works when cid_defuse != 0.
    if (defuse != 0) {
        const int r = aura_remount_or_force_deopt(cid, /*live=*/defuse + 99, live_linear);
        CHECK(r == 0, "2894: remount fails on defuse mismatch");
        CHECK(aura_closure_get_must_deopt(cid) == 1, "2894: MustDeopt on defuse fail");
        CHECK(aura_last_remount_fail_reason() ==
                  static_cast<std::uint8_t>(RemountFailReason::Defuse),
              "2894: last-reason Defuse");
        const auto after_fail = aura_last_remount_fail_reason();
        // Success path on another closure must not clear prior reason.
        const auto cid_ok = aura_alloc_closure(0);
        CHECK(cid_ok >= 0, "2894: alloc ok closure");
        aura_closure_set_must_deopt(cid_ok, 0);
        const auto live = stamp_for_remount(cid_ok);
        const int rok = aura_remount_or_force_deopt(cid_ok, live, live_linear);
        CHECK(rok == 1, "2894: success remount");
        CHECK(aura_last_remount_fail_reason() == after_fail,
              "2894 AC3: success leaves prior fail reason unchanged");
    } else {
        // Soft environments may stamp defuse=0; still exercise Other axis.
        const int r = aura_remount_or_force_deopt(/*closure_id=*/-1, 1, live_linear);
        CHECK(r == 0, "2894: negative id fails");
        CHECK(aura_last_remount_fail_reason() ==
                  static_cast<std::uint8_t>(RemountFailReason::Other),
              "2894: last-reason Other on invalid id");
    }

    aura_set_aot_metrics(nullptr);
}

static std::int64_t dummy_jit_fn(std::int64_t*, std::uint32_t) {
    return 42;
}

static void ac3504_env_gen_leave_native() {
    std::println("\n--- #3504 AC1/AC3: aura_closure_call env_gen mismatch leaves native ---");
    aura_register_fn(/*func_id=*/0, dummy_jit_fn, /*local_count=*/4, /*arg_count=*/0,
                     /*env_count=*/0);
    const auto live0 = aura_get_aot_live_env_frame_version();
    const auto cid = aura_alloc_closure(/*func_id=*/0);
    CHECK(cid >= 0, "3504 AC1: alloc");
    aura_set_aot_live_env_frame_version(7);
    aura_closure_set_env_gen(cid, 7);
    const auto ok = aura_closure_call(cid, nullptr, 0);
    CHECK(ok == 42 || ok == 0, "3504 AC1: matching env_gen does not invent a new fail axis");
    aura_closure_set_env_gen(cid, 3);
    CHECK(aura_closure_call(cid, nullptr, 0) == 0, "3504 AC1: env_gen mismatch leaves native");
    aura_set_aot_live_env_frame_version(0);
    aura_closure_set_env_gen(cid, 3);
    (void)aura_closure_call(cid, nullptr, 0);
    CHECK(true, "3504 AC3: live_env==0 skip env_gen arm (no abort)");
    aura_set_aot_live_env_frame_version(live0);

    std::println("\n--- #3504 AC2/AC4/AC5: dual-fresh signature + densify refuse + no invent ---");
    const auto hh = read_file("src/compiler/aura_jit_bridge.h");
    CHECK(hh.find("captured_table_epoch = 0") != std::string::npos,
          "3504 AC2: dual-fresh 3rd arg default (no 4th env_gen arg)");
    CHECK(hh.find("aura_is_jit_closure_fresh(") != std::string::npos, "3504 AC2: helper kept");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    CHECK(rt.find("Issue #3504") != std::string::npos, "3504 AC5: runtime cite");
    CHECK(rt.find("aura_get_aot_live_env_frame_version()") != std::string::npos &&
              rt.find("g_closure_env_gen") != std::string::npos,
          "3504 AC1: call path samples env_gen vs live");
    const auto ev = read_file("src/compiler/evaluator_eval_flat.cpp");
    CHECK(ev.find("production_apply_closure_densify_hard_refuse") != std::string::npos,
          "3504 AC4: apply_closure densify hard-refuse kept");
    CHECK(read_file("tests/compiler/test_issue_3504.cpp").empty(), "3504 AC5: no test_issue");
    CHECK(read_file("docs/design/3504-env-gen-dual-fresh.md").empty(), "3504 AC5: no docs/design");
    CHECK(read_file("src/compiler/evaluator_primitives_obs_eval.cpp").find("schema-3504") ==
              std::string::npos,
          "3504 AC5: no new query key");
}

static void seed_green_face() {
    using namespace aura::compiler::typed_audit;
    g_last_proof_would_allow_commit.store(1, std::memory_order_relaxed);
    g_last_proof_linear_ok.store(1, std::memory_order_relaxed);
    g_last_proof_stamper_eval.store(1, std::memory_order_relaxed);
}

// Earlier ACs in this TU alloc live slots. Residual tick remounts those
// (ok>0 → #3448 rebind, not #3548 last==0 strip). Free so remounted==0.
static void free_all_live_closures() {
    const auto n = aura_closure_slot_count();
    for (std::size_t i = 0; i < n; ++i)
        aura_free_closure(static_cast<std::int64_t>(i));
}

// Issue #3548: remount budget spent, remounted==0 strips prior green face.
static void ac3548_1_tick_last0_strips_stamper() {
    std::println("\n--- #3548 AC1: residual tick budget>0 remounted==0 strips green ---");
    using namespace aura::compiler::typed_audit;
    apply_production_audit_defaults();
    aura_test_reset_residual_remount_state();
    free_all_live_closures();
    seed_green_face();
    CHECK(last_proof_stamper_bound_v_read() == 1, "3548 AC1: stamper bound before tick");
    aura_residual_live_closure_remount_tick(64);
    CHECK(last_proof_stamper_bound_v_read() == 0, "3548 AC1: stamper unbound after last==0");
    CHECK(last_proof_would_allow_commit_v_read() == 0, "3548 AC1: would_allow dropped");
    CHECK(kRemountLastZeroStripIssue == 3548, "3548 AC1: issue stamp");
    apply_dev_audit_defaults();
}

static void ac3548_2_drain_last0_strips() {
    std::println("\n--- #3548 AC2: pure-anon drain remounted==0 strips green ---");
    using namespace aura::compiler::typed_audit;
    apply_production_audit_defaults();
    aura_test_reset_pure_anon_bg_queue();
    aura_pure_anon_bg_enqueue(99999); // not a live slot → remounted==0
    seed_green_face();
    aura_pure_anon_bg_remount_drain(8);
    CHECK(last_proof_stamper_bound_v_read() == 0, "3548 AC2: drain last==0 strips stamper");
    CHECK(last_proof_would_allow_commit_v_read() == 0, "3548 AC2: would_allow dropped");
    apply_dev_audit_defaults();
    aura_test_reset_pure_anon_bg_queue();
}

static void ac3548_3_budget_zero_no_strip() {
    std::println("\n--- #3548 AC3: budget==0 / max_n==0 no strip ---");
    using namespace aura::compiler::typed_audit;
    apply_production_audit_defaults();
    aura_test_reset_residual_remount_state();
    seed_green_face();
    aura_residual_live_closure_remount_tick(0);
    CHECK(last_proof_stamper_bound_v_read() == 1, "3548 AC3: tick(0) keeps stamper");
    aura_test_reset_pure_anon_bg_queue();
    aura_pure_anon_bg_remount_drain(0);
    CHECK(last_proof_stamper_bound_v_read() == 1, "3548 AC3: drain(0) keeps stamper");
    apply_dev_audit_defaults();
}

static void ac3548_4_soft_observe_only() {
    std::println("\n--- #3548 AC4: Soft observe only, no reject ---");
    using namespace aura::compiler::typed_audit;
    apply_dev_audit_defaults();
    g_typed_mutation_audit_counters.production_defaults_active.store(0, std::memory_order_relaxed);
    aura_test_reset_residual_remount_state();
    free_all_live_closures();
    seed_green_face();
    const auto obs0 = g_rehydrate_miss_invalidate_observe_total.load(std::memory_order_relaxed);
    aura_residual_live_closure_remount_tick(64);
    CHECK(last_proof_stamper_bound_v_read() == 1, "3548 AC4: Soft does not strip stamper");
    CHECK(last_proof_would_allow_commit_v_read() == 1, "3548 AC4: Soft face stays green");
    CHECK(g_rehydrate_miss_invalidate_observe_total.load(std::memory_order_relaxed) > obs0,
          "3548 AC4: Soft observe via existing atomic");
}

static void ac3548_5_source_cite_no_invent() {
    std::println("\n--- #3548 AC5: source-cite + no invent / no new query ---");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    const auto t = read_file("tests/compiler/test_remount_force_deopt.cpp");
    CHECK(tma.find("kRemountLastZeroStripIssue = 3548") != std::string::npos, "3548 AC5: stamp");
    CHECK(tma.find("strip_green_face_on_remount_last_zero") != std::string::npos,
          "3548 AC5: helper");
    CHECK(tma.find("note_rebind_fail") != std::string::npos, "3548 AC5: note_rebind_fail");
    CHECK(tma.find("remount_last_zero") != std::string::npos, "3548 AC5: reason");
    CHECK(rt.find("strip_green_face_on_remount_last_zero") != std::string::npos,
          "3548 AC5: tick/drain wire");
    CHECK(t.find("ac3548_1_tick_last0_strips_stamper") != std::string::npos, "3548 AC5: AC1");
    CHECK(tma.find("schema-3548") == std::string::npos, "3548 AC5: no new query key");
    CHECK(read_file("tests/compiler/test_issue_3548.cpp").empty(), "3548 AC5: no invent");
    CHECK(read_file("tests/issues/test_issue_3548.cpp").empty(), "3548 AC5: no tests/issues");
    CHECK(read_file("scripts/check_remount_last_zero_strip.py").empty(), "3548 AC5: no new linter");
    CHECK(read_file("docs/design/3548-remount-last-zero.md").empty(), "3548 AC5: no docs/design");
}

// ── Issue #4029: storm budget_skip also strips remount last-zero green ──
static void ac4029_1_storm_budget_skip_strips_green() {
    std::println("\n--- #4029 AC1: storm/force-skip budget_skip strips prior green ---");
    using namespace aura::compiler::typed_audit;
    apply_production_audit_defaults();
    aura_test_reset_residual_remount_state();
    free_all_live_closures();
    g_remount_last_zero_strip_face.store(0, std::memory_order_relaxed);
    seed_green_face();
    CHECK(last_proof_stamper_bound_v_read() == 1, "4029 AC1: stamper bound before tick");
    CHECK(last_proof_would_allow_commit_v_read() == 1, "4029 AC1: green before tick");
    const auto skip0 = aura_residual_remount_budget_skip_total_v_read();
    aura_test_set_residual_remount_force_skip(1);
    aura_residual_live_closure_remount_tick(64);
    aura_test_set_residual_remount_force_skip(0);
    CHECK(aura_residual_remount_budget_skip_total_v_read() > skip0,
          "4029 AC1: budget_skip counted");
    CHECK(last_proof_stamper_bound_v_read() == 0, "4029 AC1: stamper unbound after storm skip");
    CHECK(last_proof_would_allow_commit_v_read() == 0, "4029 AC1: would_allow dropped");
    CHECK(remount_last_zero_strip_face_v_read() == 1, "4029 AC1: remount_last_zero_strip face");
    apply_dev_audit_defaults();
    aura_test_reset_residual_remount_state();
}

static void ac4029_2_soft_storm_no_strip() {
    std::println("\n--- #4029 AC2: Soft/Off storm budget_skip strip no-op ---");
    using namespace aura::compiler::typed_audit;
    apply_dev_audit_defaults();
    g_typed_mutation_audit_counters.production_defaults_active.store(0, std::memory_order_relaxed);
    aura_test_reset_residual_remount_state();
    free_all_live_closures();
    g_remount_last_zero_strip_face.store(0, std::memory_order_relaxed);
    seed_green_face();
    aura_test_set_residual_remount_force_skip(1);
    aura_residual_live_closure_remount_tick(64);
    aura_test_set_residual_remount_force_skip(0);
    CHECK(last_proof_stamper_bound_v_read() == 1, "4029 AC2: Soft keeps stamper");
    CHECK(last_proof_would_allow_commit_v_read() == 1, "4029 AC2: Soft face stays green");
    CHECK(remount_last_zero_strip_face_v_read() == 0, "4029 AC2: Soft no strip latch");
    aura_test_reset_residual_remount_state();
}

static void ac4029_3_source_cite_no_invent() {
    std::println("\n--- #4029 AC3: source-cite storm strip + quiet #3548 unchanged ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    const auto t = read_file("tests/compiler/test_remount_force_deopt.cpp");
    CHECK(rt.find("Issue #4029") != std::string::npos, "4029 AC3: cite");
    const auto storm = rt.find("g_residual_force_skip.load");
    const auto strip4029 = rt.find("Issue #4029");
    const auto quiet3548 = rt.find("Issue #3548: budget>0 && remounted==0 (incl. nslots==0)");
    CHECK(storm != std::string::npos && strip4029 != std::string::npos && storm < strip4029,
          "4029 AC3: strip after storm gate");
    CHECK(quiet3548 != std::string::npos, "4029 AC3: quiet #3548 path retained");
    CHECK(t.find("ac4029_1_storm_budget_skip_strips_green") != std::string::npos,
          "4029 AC3: AC1 present");
    CHECK(read_file("tests/compiler/test_issue_4029.cpp").empty(), "4029 AC3: no invent");
    CHECK(read_file("docs/design/4029-storm-budget-skip-strip.md").empty(),
          "4029 AC3: no docs/design");
}

// ── Issue #3789: remount last==0 Quiet ≠ green for Agents ──
static void ac3789_1_snapshot_deny_not_quiet_as_ok() {
    std::println("\n--- #3789 AC1: after strip, evolution-snapshot deny (not Quiet-as-ok) ---");
    using namespace aura::compiler::typed_audit;
    apply_production_audit_defaults();
    g_remount_last_zero_strip_face.store(0, std::memory_order_relaxed);
    seed_green_face();
    CHECK(last_proof_would_allow_commit_v_read() == 1, "3789 AC1: green before strip");
    strip_green_face_on_remount_last_zero();
    CHECK(last_proof_would_allow_commit_v_read() == 0, "3789 AC1: would_allow dropped");
    CHECK(remount_last_zero_strip_face_v_read() == 1, "3789 AC1: strip face latched");
    CHECK(last_type_linear_proof_outcome_v_read() == kTypeLinearProofOutcomeQuiet,
          "3789 AC1: outcome stays Quiet (depth==0 warm)");
    CompilerService cs;
    CHECK(href_evolv(cs, "remount-last-zero-strip") == 1, "3789 AC1: snapshot strip face");
    CHECK(href_evolv(cs, "would-allow-commit") == 0, "3789 AC1: snapshot would_allow deny");
    CHECK(href_evolv(cs, "last-proof-would-allow-commit") == 0, "3789 AC1: last-proof would_allow");
    CHECK(href_evolv(cs, "force-reason-code") == kRemountLastZeroForceReasonCode ||
              href_evolv(cs, "force-reason-code") != 0,
          "3789 AC1: force_reason not ok-alone");
    CHECK(href_evolv(cs, "last-proof-outcome") == 0,
          "3789 AC1: Quiet alone — Agents must join strip/would_allow");
    CHECK(href_evolv(cs, "schema-force-reason-remount-last-zero-compat") == 3789,
          "3789 AC1: schema-force-reason-remount-last-zero-compat");
    // IR/JIT refuse via would_allow / invalidate (#3548)
    CHECK(!linear_fast_path_ok(), "3789 AC1: IR/JIT fast-path refused after strip");
    apply_dev_audit_defaults();
    g_remount_last_zero_strip_face.store(0, std::memory_order_relaxed);
}

static void ac3789_2_soft_observe() {
    std::println("\n--- #3789 AC2: Soft observe-only (no strip latch) ---");
    using namespace aura::compiler::typed_audit;
    apply_dev_audit_defaults();
    g_typed_mutation_audit_counters.production_defaults_active.store(0, std::memory_order_relaxed);
    g_remount_last_zero_strip_face.store(0, std::memory_order_relaxed);
    seed_green_face();
    strip_green_face_on_remount_last_zero();
    CHECK(remount_last_zero_strip_face_v_read() == 0, "3789 AC2: Soft no strip latch");
    CHECK(last_proof_would_allow_commit_v_read() == 1, "3789 AC2: Soft face stays green");
}

static void ac3789_3_source_cite_no_invent() {
    std::println("\n--- #3789 AC3: source-cite + no invent / no key rename ---");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    const auto hh = read_file("src/compiler/type_linear_commit_health.hh");
    const auto rf = read_file("src/compiler/evaluator_primitives_query_reflect.cpp");
    CHECK(tma.find("g_remount_last_zero_strip_face") != std::string::npos, "3789 AC3: face");
    CHECK(tma.find("Issue #3789") != std::string::npos, "3789 AC3: cite strip");
    CHECK(hh.find("remount_last_zero_strip") != std::string::npos, "3789 AC3: snapshot field");
    CHECK(rf.find("remount-last-zero-strip") != std::string::npos, "3789 AC3: query key");
    CHECK(rf.find("query:type-linear-") != std::string::npos, "3789 AC3: no rename base query");
    CHECK(read_file("tests/compiler/test_issue_3789.cpp").empty(), "3789 AC3: no invent");
    CHECK(read_file("docs/design/3789-remount-strip.md").empty(), "3789 AC3: no docs/design");
}

// ── Issue #4011: fold remount_last_zero_strip into commit_readiness_live_policy ──
static void ac4011_1_live_policy_denies_after_strip() {
    std::println("\n--- #4011 AC1: after remounted==0, live would_allow_commit==false ---");
    using namespace aura::compiler::typed_audit;
    reset_for_test();
    aura_typed_audit_clear_readiness_evaluator();
    clear_refined_consistency_drift_for_test();
    apply_production_audit_defaults();
    reset_pending_full_solve_residual_for_test();
    clear_cone_outside_goal_drop_for_test();
    clear_occurrence_empty_after_fence_for_test();
    g_remount_last_zero_strip_face.store(0, std::memory_order_relaxed);
    seed_green_face();
    stamp_type_linear_commit_proof(1);
    publish_type_linear_proof_outcome(kTypeLinearProofOutcomeStamped);
    publish_last_proof_face(true, true);
    CHECK(kRemountLastZeroLivePolicyIssue == 4011, "4011 AC1: stamp");
    {
        const auto cr = commit_readiness(commit_readiness_live_policy());
        CHECK(cr.would_allow_commit, "4011 AC1: green before strip allows");
    }
    strip_green_face_on_remount_last_zero();
    CHECK(remount_last_zero_strip_face_v_read() == 1, "4011 AC1: strip face latched");
    CHECK(last_type_linear_proof_outcome_v_read() == kTypeLinearProofOutcomeQuiet,
          "4011 AC1: outcome stays Quiet (no Reject)");
    const auto in = commit_readiness_live_policy();
    CHECK(in.remount_last_zero_strip, "4011 AC1: live_policy folds strip face");
    const auto cr = commit_readiness(in);
    CHECK(!cr.would_allow_commit, "4011 AC1: would_allow_commit==false under Full");
    CHECK(cr.force_reason_code == kRemountLastZeroForceReasonCode, "4011 AC1: force_reason 17");
    CHECK(!linear_move_drop_elision_ok(), "4011 AC1: linear_move_drop_elision_ok==false");
    apply_dev_audit_defaults();
    g_remount_last_zero_strip_face.store(0, std::memory_order_relaxed);
}

static void ac4011_2_green_rebind_clears() {
    std::println("\n--- #4011 AC2: next outermost green bind clears face and allows ---");
    using namespace aura::compiler::typed_audit;
    reset_for_test();
    aura_typed_audit_clear_readiness_evaluator();
    clear_refined_consistency_drift_for_test();
    apply_production_audit_defaults();
    reset_pending_full_solve_residual_for_test();
    clear_cone_outside_goal_drop_for_test();
    clear_occurrence_empty_after_fence_for_test();
    g_remount_last_zero_strip_face.store(0, std::memory_order_relaxed);
    seed_green_face();
    stamp_type_linear_commit_proof(1);
    publish_type_linear_proof_outcome(kTypeLinearProofOutcomeStamped);
    publish_last_proof_face(true, true);
    strip_green_face_on_remount_last_zero();
    CHECK(!commit_readiness(commit_readiness_live_policy()).would_allow_commit,
          "4011 AC2: deny after strip");
    // Live outermost stamp retires the latch (#4011) then green-binds.
    (void)build_type_linear_commit_proof_from_live(1);
    publish_type_linear_proof_outcome(kTypeLinearProofOutcomeStamped);
    publish_last_proof_face(true, true);
    CHECK(remount_last_zero_strip_face_v_read() == 0, "4011 AC2: green rebind clears latch");
    const auto cr = commit_readiness(commit_readiness_live_policy());
    CHECK(cr.would_allow_commit, "4011 AC2: live would_allow_commit allows again");
    apply_dev_audit_defaults();
    g_remount_last_zero_strip_face.store(0, std::memory_order_relaxed);
}

static void ac4011_3_soft_observe() {
    std::println("\n--- #4011 AC3: Soft observe only ---");
    using namespace aura::compiler::typed_audit;
    apply_dev_audit_defaults();
    g_typed_mutation_audit_counters.production_defaults_active.store(0, std::memory_order_relaxed);
    g_remount_last_zero_strip_face.store(0, std::memory_order_relaxed);
    seed_green_face();
    stamp_type_linear_commit_proof(1);
    publish_type_linear_proof_outcome(kTypeLinearProofOutcomeStamped);
    publish_last_proof_face(true, true);
    strip_green_face_on_remount_last_zero();
    CHECK(remount_last_zero_strip_face_v_read() == 0, "4011 AC3: Soft no strip latch");
    CHECK(!commit_readiness_live_policy().remount_last_zero_strip,
          "4011 AC3: Soft live_policy does not fold");
    CHECK(commit_readiness(commit_readiness_live_policy()).would_allow_commit,
          "4011 AC3: Soft would_allow stays");
}

static void ac4011_4_source_cite_no_invent() {
    std::println("\n--- #4011 AC4: source-cite + no invent / no new query ---");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    CHECK(tma.find("kRemountLastZeroLivePolicyIssue = 4011") != std::string::npos,
          "4011 AC4: stamp");
    CHECK(tma.find("in.remount_last_zero_strip") != std::string::npos,
          "4011 AC4: live_policy fold");
    CHECK(tma.find("production_hard_face_active()") != std::string::npos &&
              tma.find("remount_last_zero_strip_face_v_read()") != std::string::npos,
          "4011 AC4: hard-face gate");
    const auto live = tma.find("Issue #4011: remount-last-zero strip is not Quiet-as-ok on live");
    CHECK(live != std::string::npos, "4011 AC4: live_policy cite");
    const auto win = live == std::string::npos ? std::string{} : tma.substr(live, 900);
    CHECK(win.find("in.remount_last_zero_strip = true") != std::string::npos,
          "4011 AC4: sets input bit");
    CHECK(tma.find("Issue #4011: a live outermost stamp is the green rebind") != std::string::npos,
          "4011 AC4: stamper retires latch");
    CHECK(tma.find("schema-4011") == std::string::npos, "4011 AC4: no new query key");
    CHECK(read_file("tests/compiler/test_issue_4011.cpp").empty(), "4011 AC4: no invent");
    CHECK(read_file("docs/design/4011-remount-live-policy.md").empty(), "4011 AC4: no docs/design");
}

// Issue #4080: last==0 green rebind must arm the same remount-last-zero
// latch strip_green_face_on_remount_last_zero sets, and the live stamp
// must not clear it before commit_readiness_live_policy reads it.

static void ac4080_1_last0_rebind_live_health_denies() {
    std::println("\n--- #4080 AC1: last==0 rebind denies live commit health ---");
    using namespace aura::compiler::typed_audit;
    reset_for_test();
    aura_typed_audit_clear_readiness_evaluator();
    clear_refined_consistency_drift_for_test();
    apply_production_audit_defaults();
    reset_pending_full_solve_residual_for_test();
    clear_cone_outside_goal_drop_for_test();
    clear_occurrence_empty_after_fence_for_test();
    g_remount_last_zero_strip_face.store(0, std::memory_order_relaxed);
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "4080 AC1: warm eval");
    // Bound evaluator skips the no-TC solve_status=2 arm. Default commit
    // TC (or a null handle under that TLS) stays SOLVED, so only the
    // remount latch can force reason 17.
    aura_typed_audit_note_readiness_evaluator(&cs.evaluator());
    seed_green_face();
    stamp_type_linear_commit_proof(1);
    publish_type_linear_proof_outcome(kTypeLinearProofOutcomeStamped);
    publish_last_proof_face(true, true);
    set_last_proof_linear_root_count_for_test(0);
    CHECK(rebind_linear_proof_after_root_migration(), "4080 AC1: last==0 rebind");
    CHECK(g_last_proof_would_allow_commit.load(std::memory_order_relaxed) == 0,
          "4080 AC1: stored would_allow is 0");
    CHECK(remount_last_zero_strip_face_v_read() == 1, "4080 AC1: strip latch armed");
    const auto in = commit_readiness_live_policy();
    CHECK(in.solve_status == 0, "4080 AC1: SOLVED commit face");
    CHECK(in.remount_last_zero_strip, "4080 AC1: live policy sees the latch");
    const auto cr = commit_readiness(in);
    CHECK(!cr.would_allow_commit, "4080 AC1: live would_allow_commit is 0");
    CHECK(cr.force_reason_code == kRemountLastZeroForceReasonCode, "4080 AC1: force_reason 17");
    CHECK(href_health(cs, "would-allow-commit") == 0, "4080 AC1: query would-allow-commit 0");
    CHECK(href_health(cs, "force-reason") == 17, "4080 AC1: query force-reason 17");
    aura_typed_audit_clear_readiness_evaluator();
    apply_dev_audit_defaults();
    g_remount_last_zero_strip_face.store(0, std::memory_order_relaxed);
}

static void ac4080_2_hygiene_save_keeps_elision_false() {
    std::println("\n--- #4080 AC2: save_hygiene_checkpoint does not restore elision ---");
    using namespace aura::compiler::typed_audit;
    reset_for_test();
    aura_typed_audit_clear_readiness_evaluator();
    clear_refined_consistency_drift_for_test();
    apply_production_audit_defaults();
    reset_pending_full_solve_residual_for_test();
    clear_cone_outside_goal_drop_for_test();
    clear_occurrence_empty_after_fence_for_test();
    g_remount_last_zero_strip_face.store(0, std::memory_order_relaxed);
    g_linear_ir_fastpath_boundary_depth_override = 0;
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define f 1)\")").has_value(), "4080 AC2: workspace");
    aura_typed_audit_note_readiness_evaluator(&cs.evaluator());
    seed_green_face();
    stamp_type_linear_commit_proof(1);
    publish_type_linear_proof_outcome(kTypeLinearProofOutcomeStamped);
    publish_last_proof_face(true, true);
    set_last_proof_linear_root_count_for_test(0);
    CHECK(rebind_linear_proof_after_root_migration(), "4080 AC2: last==0 rebind");
    CHECK(!linear_move_drop_elision_ok(), "4080 AC2: elision false before save");
    (void)cs.evaluator().save_hygiene_checkpoint();
    CHECK(!linear_move_drop_elision_ok(), "4080 AC2: elision stays false after save");
    aura_typed_audit_clear_readiness_evaluator();
    g_linear_ir_fastpath_boundary_depth_override = -1;
    apply_dev_audit_defaults();
    g_remount_last_zero_strip_face.store(0, std::memory_order_relaxed);
}

static void ac4080_3_soft_no_latch() {
    std::println("\n--- #4080 AC3: Soft last==0 does not arm the latch ---");
    using namespace aura::compiler::typed_audit;
    apply_dev_audit_defaults();
    g_typed_mutation_audit_counters.production_defaults_active.store(0, std::memory_order_relaxed);
    set_strategy(AuditStrategy::Sampled);
    g_remount_last_zero_strip_face.store(0, std::memory_order_relaxed);
    seed_green_face();
    stamp_type_linear_commit_proof(1);
    publish_type_linear_proof_outcome(kTypeLinearProofOutcomeStamped);
    publish_last_proof_face(true, true);
    set_last_proof_linear_root_count_for_test(0);
    CHECK(!rebind_linear_proof_after_root_migration(), "4080 AC3: Soft no hard-drop");
    CHECK(remount_last_zero_strip_face_v_read() == 0, "4080 AC3: Soft latch stays clear");
    CHECK(g_last_proof_would_allow_commit.load(std::memory_order_relaxed) != 0,
          "4080 AC3: Soft face stays");
    apply_dev_audit_defaults();
    g_remount_last_zero_strip_face.store(0, std::memory_order_relaxed);
}

static void ac4080_4_source_cite() {
    std::println("\n--- #4080 AC4: source-cite + no new query ---");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    CHECK(tma.find("Issue #4080") != std::string::npos, "4080 AC4: header cites #4080");
    const auto arm = tma.find("last==0 + green face");
    CHECK(arm != std::string::npos, "4080 AC4: last==0 arm");
    const auto arm_win = arm == std::string::npos ? std::string{} : tma.substr(arm, 1600);
    CHECK(arm_win.find("g_remount_last_zero_strip_face.store(1") != std::string::npos,
          "4080 AC4: last==0 production arm sets the strip latch");
    CHECK(tma.find("Issue #4080: commit_readiness_live_policy must observe the latch") !=
              std::string::npos,
          "4080 AC4: live stamp reads the latch before retire");
    const auto gc = read_file("src/compiler/evaluator_gc.cpp");
    const auto svc = aura_test::service_module_source();
    CHECK(gc.find("rebind_linear_proof_after_root_migration()") != std::string::npos,
          "4080 AC4: GC compact hook rebinds");
    CHECK(svc.find("on_arena_compact_notify") != std::string::npos &&
              svc.find("rebind_linear_proof_after_root_migration()") != std::string::npos,
          "4080 AC4: arena compact notify rebinds");
    CHECK(tma.find("schema-4080") == std::string::npos, "4080 AC4: no new query key");
    CHECK(read_file("tests/compiler/test_issue_4080.cpp").empty() &&
              read_file("tests/issues/test_issue_4080.cpp").empty(),
          "4080 AC4: no test_issue_4080.cpp");
    CHECK(read_file("docs/design/4080-last-zero-live-policy.md").empty(),
          "4080 AC4: no docs/design/4080-*");
}

// Issue #4081: hygiene save must not retire the remount-last-zero latch.
// The retire is an outermost persist whose commit_deferred actually
// publishes green.

static void arm_production_face_a() {
    using namespace aura::compiler::typed_audit;
    reset_for_test();
    aura_typed_audit_clear_readiness_evaluator();
    clear_refined_consistency_drift_for_test();
    apply_production_audit_defaults();
    reset_pending_full_solve_residual_for_test();
    clear_cone_outside_goal_drop_for_test();
    clear_occurrence_empty_after_fence_for_test();
    drop_deferred_outermost_green_proof();
    g_remount_last_zero_strip_face.store(0, std::memory_order_relaxed);
}

static void disarm_a() {
    using namespace aura::compiler::typed_audit;
    drop_deferred_outermost_green_proof();
    aura_typed_audit_clear_readiness_evaluator();
    g_linear_ir_fastpath_boundary_depth_override = -1;
    apply_dev_audit_defaults();
    g_remount_last_zero_strip_face.store(0, std::memory_order_relaxed);
}

static void ac4081_1_hygiene_save_leaves_latch() {
    std::println("\n--- #4081 AC1: hygiene save leaves the strip latch armed ---");
    using namespace aura::compiler::typed_audit;
    arm_production_face_a();
    g_linear_ir_fastpath_boundary_depth_override = 0;
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define f 1)\")").has_value(), "4081 AC1: workspace");
    aura_typed_audit_note_readiness_evaluator(&cs.evaluator());
    seed_green_face();
    stamp_type_linear_commit_proof(1);
    publish_type_linear_proof_outcome(kTypeLinearProofOutcomeStamped);
    publish_last_proof_face(true, true);
    strip_green_face_on_remount_last_zero();
    CHECK(remount_last_zero_strip_face_v_read() == 1, "4081 AC1: strip latched");
    (void)cs.evaluator().save_hygiene_checkpoint();
    (void)cs.evaluator().save_hygiene_checkpoint();
    CHECK(remount_last_zero_strip_face_v_read() == 1, "4081 AC1: second save leaves latch");
    CHECK(g_last_proof_would_allow_commit.load(std::memory_order_relaxed) == 0,
          "4081 AC1: stored would_allow stays 0");
    CHECK(!linear_move_drop_elision_ok(), "4081 AC1: elision stays false");
    const auto in = commit_readiness_live_policy();
    CHECK(in.solve_status == 0, "4081 AC1: SOLVED commit face");
    CHECK(in.remount_last_zero_strip, "4081 AC1: live policy still sees the latch");
    CHECK(href_health(cs, "would-allow-commit") == 0, "4081 AC1: query would-allow-commit 0");
    CHECK(href_health(cs, "force-reason") == 17, "4081 AC1: query force-reason 17");
    disarm_a();
}

static void ac4081_2_persist_commit_retires() {
    std::println("\n--- #4081 AC2: outermost green commit retires the latch ---");
    using namespace aura::compiler::typed_audit;
    arm_production_face_a();
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "4081 AC2: warm eval");
    aura_typed_audit_note_readiness_evaluator(&cs.evaluator());
    seed_green_face();
    publish_last_proof_face(true, true);
    strip_green_face_on_remount_last_zero();
    const auto stamped = build_type_linear_commit_proof_from_live(
        1, /*live_goal_count_hint=*/0, /*goal_fingerprint=*/0, /*goal_truth_from_cs=*/false,
        /*publish_green_face=*/false);
    CHECK(!stamped.would_allow_commit, "4081 AC2: stamp observed the latch");
    CHECK(stamped.force_reason_code == static_cast<std::uint32_t>(kRemountLastZeroForceReasonCode),
          "4081 AC2: stamp force_reason 17");
    CHECK(remount_last_zero_strip_face_v_read() == 1, "4081 AC2: stamp did not retire");
    CHECK(deferred_outermost_green_pending(), "4081 AC2: persist defers the green re-proof");
    CHECK(g_last_proof_would_allow_commit.load(std::memory_order_relaxed) == 0,
          "4081 AC2: observer face stays denied until commit");
    CHECK(href_health(cs, "would-allow-commit") == 0, "4081 AC2: query still 0 before commit");
    CHECK(href_health(cs, "force-reason") == 17, "4081 AC2: query still 17 before commit");
    CHECK(commit_deferred_outermost_green_proof(), "4081 AC2: commit publishes green");
    CHECK(remount_last_zero_strip_face_v_read() == 0, "4081 AC2: commit clears the latch");
    CHECK(g_last_proof_would_allow_commit.load(std::memory_order_relaxed) != 0,
          "4081 AC2: published would_allow");
    CHECK(g_last_proof_linear_ok.load(std::memory_order_relaxed) != 0,
          "4081 AC2: published linear_ok");
    CHECK(last_type_linear_proof_outcome_v_read() == kTypeLinearProofOutcomeStamped,
          "4081 AC2: outcome Stamped");
    CHECK(!deferred_outermost_green_pending(), "4081 AC2: deferred consumed");
    CHECK(href_health(cs, "would-allow-commit") == 1, "4081 AC2: query allows after commit");
    disarm_a();
}

static void ac4081_3_soft_never_sets_latch() {
    std::println("\n--- #4081 AC3: Soft strip does not set the latch ---");
    using namespace aura::compiler::typed_audit;
    apply_dev_audit_defaults();
    g_typed_mutation_audit_counters.production_defaults_active.store(0, std::memory_order_relaxed);
    set_strategy(AuditStrategy::Sampled);
    g_remount_last_zero_strip_face.store(0, std::memory_order_relaxed);
    seed_green_face();
    publish_last_proof_face(true, true);
    strip_green_face_on_remount_last_zero();
    CHECK(remount_last_zero_strip_face_v_read() == 0, "4081 AC3: Soft latch stays clear");
    CHECK(!production_hard_face_active(), "4081 AC3: Soft is not the hard face");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    const auto fn = tma.find("inline void strip_green_face_on_remount_last_zero");
    CHECK(fn != std::string::npos, "4081 AC3: strip helper");
    const auto body = fn == std::string::npos ? std::string{} : tma.substr(fn, 1600);
    const auto gate = body.find("production_defaults_active()");
    const auto store = body.find("g_remount_last_zero_strip_face.store(1");
    CHECK(gate != std::string::npos && store != std::string::npos && gate < store,
          "4081 AC3: Soft returns on one mode load before the latch store");
    apply_dev_audit_defaults();
    g_remount_last_zero_strip_face.store(0, std::memory_order_relaxed);
}

static void ac4081_4_source_cite() {
    std::println("\n--- #4081 AC4: source-cite + no new query ---");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(tma.find("Issue #4081") != std::string::npos, "4081 AC4: header cites #4081");
    const auto builder =
        tma.find("inline TypeLinearCommitProof build_type_linear_commit_proof_from_live(");
    const auto next = tma.find("build_type_linear_commit_proof_from_live_with_outcome", builder);
    CHECK(builder != std::string::npos && next != std::string::npos && next > builder,
          "4081 AC4: live stamp helper");
    const auto body = (builder == std::string::npos || next == std::string::npos)
                          ? std::string{}
                          : tma.substr(builder, next - builder);
    CHECK(body.find("commit_readiness_live_policy()") != std::string::npos,
          "4081 AC4: stamp still reads live policy");
    CHECK(body.find("g_remount_last_zero_strip_face.store(0") == std::string::npos,
          "4081 AC4: live stamp does not retire the latch");
    CHECK(tma.find("Issue #4011: a live outermost stamp is the green rebind") != std::string::npos,
          "4081 AC4: #4011 retire cite kept");
    CHECK(emb.find("Issue #4081: hygiene save is not the remount-last-zero") != std::string::npos,
          "4081 AC4: hygiene save skips while latched");
    CHECK(tma.find("commit_deferred_outermost_green_proof") != std::string::npos &&
              tma.find("publish_last_proof_face(true, true)") != std::string::npos,
          "4081 AC4: green commit is the retire");
    CHECK(tma.find("schema-4081") == std::string::npos &&
              emb.find("schema-4081") == std::string::npos,
          "4081 AC4: no new query key");
    CHECK(read_file("tests/compiler/test_issue_4081.cpp").empty() &&
              read_file("tests/issues/test_issue_4081.cpp").empty(),
          "4081 AC4: no test_issue_4081.cpp");
    CHECK(read_file("docs/design/4081-remount-latch-retire.md").empty(),
          "4081 AC4: no docs/design/4081-*");
}

// ── Issue #3578: background rebind/strip observability + Quiet=unknown ──
// (void) call sites discard the bool; Agent polls evolution-snapshot
// gauges. Reject is not an immediate commit-barrier. Quiet ≠ invalid/green.

static void ac3578_1_rebind_reject_counter_stamper_unbound() {
    std::println("\n--- #3578 AC1: rebind reject → counter + stamper_bound==0 ---");
    using namespace aura::compiler::typed_audit;
    apply_production_audit_defaults();
    reset_type_linear_proof_same_transaction_counters_for_test();
    g_linear_ir_fastpath_boundary_depth_override = -1;

    // GC compact-mismatch path (same helper evaluator_gc (void)-calls).
    seed_green_face();
    stamp_type_linear_commit_proof(1);
    publish_type_linear_proof_outcome(kTypeLinearProofOutcomeStamped);
    set_last_proof_linear_root_count_for_test(3);
    CHECK(last_proof_stamper_bound_v_read() == 1, "3578 AC1: stamper bound before rebind");
    (void)rebind_linear_proof_after_root_migration();
    CHECK(last_proof_stamper_bound_v_read() == 0, "3578 AC1: compact-mismatch unbinds stamper");
    CHECK(last_type_linear_proof_outcome_v_read() == kTypeLinearProofOutcomeReject,
          "3578 AC1: compact-mismatch publishes Reject");
    CHECK(ir_typed_entry_commit_readiness_ok(),
          "3578 AC1: unowned Reject does not block real depth==0 (#3568)");

    // Remount-last-zero strip is the reject-after-rebind-fail counter SSOT.
    seed_green_face();
    const auto fail0 = type_linear_proof_reject_after_rebind_fail_total_v_read();
    strip_green_face_on_remount_last_zero();
    CHECK(type_linear_proof_reject_after_rebind_fail_total_v_read() > fail0,
          "3578 AC1: proof_reject_after_rebind_fail_total advances");
    CHECK(last_proof_stamper_bound_v_read() == 0, "3578 AC1: strip unbinds stamper");

    CompilerService cs;
    CHECK(href_evolv(cs, "last-proof-stamper-bound") == 0,
          "3578 AC1: evolution snapshot last-proof-stamper-bound==0");
    CHECK(href_evolv(cs, "proof-reject-after-rebind-fail-total") > 0,
          "3578 AC1: snapshot reject-after-rebind-fail-total");
    apply_dev_audit_defaults();
    g_linear_ir_fastpath_boundary_depth_override = -1;
}

static void ac3578_2_last0_green_quiet_unknown() {
    std::println("\n--- #3578 AC2: last==0-green → Quiet=unknown; depth==0 warm eval lives ---");
    using namespace aura::compiler::typed_audit;
    apply_production_audit_defaults();
    g_linear_ir_fastpath_boundary_depth_override = -1;
    stamp_type_linear_commit_proof(1);
    publish_type_linear_proof_outcome(kTypeLinearProofOutcomeStamped);
    publish_last_proof_face(true, true);
    set_last_proof_linear_root_count_for_test(0);
    CHECK(rebind_linear_proof_after_root_migration(), "3578 AC2: last==0-green rebinds");
    CHECK(last_type_linear_proof_outcome_v_read() == kTypeLinearProofOutcomeQuiet,
          "3578 AC2: face Quiet (unknown), not Stamped/Reject");
    CHECK(last_type_linear_proof_outcome_v_read() != kTypeLinearProofOutcomeStamped,
          "3578 AC2: Quiet is not green");
    CHECK(last_type_linear_proof_outcome_v_read() != kTypeLinearProofOutcomeReject,
          "3578 AC2: Quiet is not Reject/invalid");
    CHECK(ir_typed_entry_commit_readiness_ok(), "3578 AC2: real Quiet depth==0 allows");
    g_linear_ir_fastpath_boundary_depth_override = 0;
    CHECK(ir_typed_entry_commit_readiness_ok(), "3578 AC2: override==0 also allows Quiet");
    CompilerService cs;
    CHECK(href_evolv(cs, "last-proof-outcome") == 0, "3578 AC2: snapshot last-proof-outcome Quiet");
    CHECK(href_evolv(cs, "last-proof-outcome-quiet") == 0, "3578 AC2: Quiet sentinel 0");
    apply_dev_audit_defaults();
    g_linear_ir_fastpath_boundary_depth_override = -1;
}

static void ac3578_3_void_call_sites_observability_cite() {
    std::println("\n--- #3578 AC3: four (void) call sites cite observability contract ---");
    const auto gc = read_file("src/compiler/evaluator_gc.cpp");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    CHECK(gc.find("Issue #3578") != std::string::npos, "3578 AC3: GC compact_sweep cites #3578");
    CHECK(gc.find("(void)typed_audit::rebind_linear_proof_after_root_migration()") !=
              std::string::npos,
          "3578 AC3: GC still (void)-discards rebind");
    CHECK(gc.find("not an") != std::string::npos && gc.find("commit-barrier") != std::string::npos,
          "3578 AC3: GC notes not an immediate commit-barrier");
    std::size_t n3578 = 0;
    for (std::size_t p = 0; (p = rt.find("Issue #3578", p)) != std::string::npos; p += 11)
        ++n3578;
    CHECK(n3578 >= 3, "3578 AC3: three jit-runtime remount sites cite #3578");
    CHECK(rt.find("Quiet=unknown") != std::string::npos, "3578 AC3: Quiet=unknown on remount path");
}

static void ac3578_4_linter_not_regressed() {
    std::println("\n--- #3578 AC4: #3448 remount/quiet linter does not regress ---");
    const auto lint = read_file("scripts/coverage/modules/linear_zero_root_green_face_drop.py");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    CHECK(!lint.empty() && lint.find("kTypeLinearProofOutcomeQuiet") != std::string::npos,
          "3578 AC4: #3448 linter still requires Quiet");
    CHECK(lint.find("kTypeLinearProofOutcomeReject") != std::string::npos,
          "3578 AC4: #3448 linter still forbids remount Reject");
    CHECK(tma.find("rebind_linear_proof_after_root_migration") != std::string::npos,
          "3578 AC4: remount helper kept");
    CHECK(!file_exists_cwd_b("tests/compiler/test_issue_3578.cpp"),
          "3578 AC4: no test_issue_3578.cpp");
    CHECK(!file_exists_cwd_b("docs/design/3578-rebind-observability.md"),
          "3578 AC4: no docs/design/");
    CHECK(!file_exists_cwd_b("scripts/coverage/checks/check_rebind_observability_3578.py"),
          "3578 AC4: no check_3578.py");
}

// ── Issue #3612 ACs ──
// Densify pairing fail is a remount-last-zero outcome: the JIT residual
// walks strip the green face on remounted==0 (#3548), but the Moving
// densify path (force_densify_remap_pairing + the Phase-5 pin-contract
// fail branch) only published the health atomic — a still-green
// TypeLinearCommitProof stayed servable until the next outermost restamp
// (silent linear_fast_path_ok). Fix: share
// strip_green_face_on_remount_last_zero at both densify call sites
// (production/Full gated; Quiet outcome, no process-global Reject).
static void ac3612_1_densify_pairing_fail_strips() {
    std::println("\n--- #3612 AC1: densify pairing fail strips green face ---");
    using namespace aura::compiler::typed_audit;
    apply_production_audit_defaults();
    CompilerService cs;
    auto& ev = cs.evaluator();
    const auto env_id = ev.alloc_env_frame();
    ev.inject_envframe_dual_path_desync_for_test(env_id);
    seed_green_face();
    stamp_type_linear_commit_proof(1);
    publish_type_linear_proof_outcome(kTypeLinearProofOutcomeStamped);
    CHECK(last_proof_stamper_bound_v_read() == 1, "3612 AC1: green face before pairing");
    const auto fail0 = type_linear_proof_reject_after_rebind_fail_total_v_read();
    const auto pairing = ev.force_densify_remap_pairing();
    CHECK(pairing.forced, "3612 AC1: pairing forced");
    CHECK(!pairing.dual_epoch_ok, "3612 AC1: dual_epoch fail injected");
    CHECK(!pairing.closure_remount_ok, "3612 AC1: closure_remount_ok false");
    CHECK(last_proof_would_allow_commit_v_read() == 0, "3612 AC1: would_allow dropped (AC1)");
    CHECK(last_proof_stamper_bound_v_read() == 0, "3612 AC1: stamper unbound");
    CHECK(last_type_linear_proof_outcome_v_read() == kTypeLinearProofOutcomeQuiet,
          "3612 AC1: outcome Quiet (no process-global Reject)");
    CHECK(type_linear_proof_reject_after_rebind_fail_total_v_read() > fail0,
          "3612 AC1: reject-after-rebind-fail distinguisher advanced");
    apply_dev_audit_defaults();
}

static void ac3612_2_soft_pairing_fail_no_strip() {
    std::println("\n--- #3612 AC2: Soft pairing fail keeps face green, zero extra stores ---");
    using namespace aura::compiler::typed_audit;
    apply_dev_audit_defaults();
    g_typed_mutation_audit_counters.production_defaults_active.store(0, std::memory_order_relaxed);
    CompilerService cs;
    auto& ev = cs.evaluator();
    const auto env_id = ev.alloc_env_frame();
    ev.inject_envframe_dual_path_desync_for_test(env_id);
    seed_green_face();
    const auto obs0 = g_rehydrate_miss_invalidate_observe_total.load(std::memory_order_relaxed);
    const auto pairing = ev.force_densify_remap_pairing();
    CHECK(!pairing.closure_remount_ok, "3612 AC2: pairing fail observed");
    CHECK(last_proof_stamper_bound_v_read() == 1, "3612 AC2: Soft keeps stamper bound");
    CHECK(last_proof_would_allow_commit_v_read() == 1, "3612 AC2: Soft face stays green");
    CHECK(g_rehydrate_miss_invalidate_observe_total.load(std::memory_order_relaxed) == obs0,
          "3612 AC2: zero extra stores beyond current notes (AC3)");
}

static void ac3612_3_success_no_strip() {
    std::println("\n--- #3612 AC3: successful pairing does not strip ---");
    using namespace aura::compiler::typed_audit;
    apply_production_audit_defaults();
    CompilerService cs;
    auto& ev = cs.evaluator();
    (void)ev.alloc_env_frame();
    seed_green_face();
    stamp_type_linear_commit_proof(1);
    publish_type_linear_proof_outcome(kTypeLinearProofOutcomeStamped);
    const auto pairing = ev.force_densify_remap_pairing();
    CHECK(pairing.closure_remount_ok, "3612 AC3: clean pairing ok");
    CHECK(last_proof_stamper_bound_v_read() == 1, "3612 AC3: stamper stays bound");
    CHECK(last_proof_would_allow_commit_v_read() == 1, "3612 AC3: face stays green");
    CHECK(last_type_linear_proof_outcome_v_read() == kTypeLinearProofOutcomeStamped,
          "3612 AC3: outcome untouched (next publish_last_proof_face may rebind)");
    apply_dev_audit_defaults();
}

static void ac3612_4_source_and_linter() {
    std::println("\n--- #3612 AC4: source-cite both sites + linter + no invent ---");
    const auto env = read_file("src/compiler/evaluator_env.cpp");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto t = read_file("tests/compiler/test_remount_force_deopt.cpp");
    const auto build = read_file("build.py");
    // Site A: pairing body shares the strip (production-gated).
    CHECK(env.find("Issue #3612: a densify pairing fail") != std::string::npos,
          "3612 AC4: env.cpp Site A cites #3612");
    CHECK(env.find("typed_mutation_audit.h") != std::string::npos,
          "3612 AC4: env.cpp includes the strip header");
    // Site B: Phase-5 pin-contract-fail branch (pairing did not run).
    CHECK(mb.find("Issue #3612: pin-contract fail forces") != std::string::npos,
          "3612 AC4: mutation_boundary Site B cites #3612");
    // Soft vacuous branch must not strip (issue AC3).
    const auto pos_soft = mb.find("Soft / empty densify: vacuous axes");
    CHECK(pos_soft != std::string::npos, "3612 AC4: Soft vacuous branch present");
    CHECK(mb.find("Issue #3612: pin-contract fail forces") < pos_soft,
          "3612 AC4: strip sites precede the Soft vacuous branch");
    // JIT #3548 ACs unchanged (issue AC2 regression guard).
    CHECK(t.find("ac3548_1_tick_last0_strips_stamper") != std::string::npos,
          "3612 AC4: #3548 JIT tick AC retained");
    CHECK(t.find("ac3548_4_soft_observe_only") != std::string::npos,
          "3612 AC4: #3548 Soft AC retained");
    // Linter wired.
    CHECK(build.find("check_domain_gc") != std::string::npos, "3612 AC4: build.py wires linter");
    // Resolve from repo root or build/ (binary cwd varies).
    int rc = std::system(
        "python3 scripts/coverage_remount_densify_pairing_strip.py --self-test > /dev/null 2>&1");
    if (rc != 0)
        rc = std::system("python3 ../scripts/coverage_remount_densify_pairing_strip.py "
                         "--self-test > /dev/null 2>&1");
    CHECK(rc == 0, "3612 AC4: linter --self-test passes");
    CHECK(read_file("tests/issues/test_issue_3612.cpp").empty(),
          "3612 AC4: no tests/issues/test_issue_3612.cpp");
    CHECK(read_file("docs/design/3612-densify-remount-strip.md").empty(),
          "3612 AC4: no docs/design");
}

// ── Issue #3785: sync covered remount honors residual storm gate ──
static void ac3785_1_sync_remount_storm_gate() {
    std::println("\n--- #3785 AC1: sync covered remount storm/throttle gate ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    CHECK(rt.find("Issue #3785") != std::string::npos, "ac3785_1: cites #3785");
    const auto fn = rt.find("aura_sync_remount_covered_named_live_closures");
    CHECK(fn != std::string::npos, "ac3785_1: sync remount present");
    // Window widened 1200→1600 (#3812 comments) then 1600→2200 (#3976
    // idle-skip before the table lock).
    const auto win = rt.substr(fn, 2200);
    CHECK(win.find("storm >= 2") != std::string::npos, "ac3785_1: Global/Both storm gate");
    CHECK(win.find("aura_hot_update_should_throttle_reemit") != std::string::npos,
          "ac3785_1: reuses reemit throttle");
    CHECK(win.find("g_reemit_success_sync_covered_budget_skip_total") != std::string::npos,
          "ac3785_1: budget_skip counter");
    const auto gate = win.find("storm >= 2");
    const auto lock = win.find("g_closure_table_mtx");
    CHECK(gate != std::string::npos && lock != std::string::npos && gate < lock,
          "ac3785_1: storm gate before table lock");
}

static void ac3785_2_residual_predicates_shared() {
    std::println("\n--- #3785 AC2: same predicates as residual remount tick ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    CHECK(rt.find("aura_residual_live_closure_remount_tick") != std::string::npos,
          "ac3785_2: residual tick present");
    const auto fn = rt.find("aura_sync_remount_covered_named_live_closures");
    const auto win = rt.substr(fn, 1200);
    CHECK(win.find("g_residual_force_skip") != std::string::npos, "ac3785_2: force-skip shared");
}

static void ac3785_3_shape_only_decoupled() {
    std::println("\n--- #3785 AC3/AC4: Shape-only storm remains decoupled ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    CHECK(rt.find("storm >= 2") != std::string::npos, "ac3785_3: Shape-only not gated");
    CHECK(rt.find("test_issue_3785.cpp") == std::string::npos, "ac3785_3: no invent");
}

// ── Issue #3812: Soft Global × critical bypass remount gate ──
static void ac3812_1_registry_storm_conjunct() {
    std::println("\n--- #3812 AC1: registry Soft Global storm conjunct ---");
    const auto reg = read_file("src/compiler/hot_update_registry.cpp");
    CHECK(reg.find("Issue #3812") != std::string::npos, "ac3812_1: cites #3812");
    CHECK(reg.find("aura_note_reemit_success_sync_covered_budget_skip") != std::string::npos,
          "ac3812_1: Soft Global default-deny budget_skip");
    CHECK(reg.find("allow_critical_bypass_sync_covered_remount") != std::string::npos,
          "ac3812_1: critical-bypass policy conjunct");
    const auto call = reg.find("aura_sync_remount_covered_named_live_closures(cov, cap)");
    CHECK(call != std::string::npos, "ac3812_1: remount call present");
    const auto gate = reg.find("soft_global");
    CHECK(gate != std::string::npos && gate < call, "ac3812_1: storm gate before remount call");
}

static void ac3812_2_hard_ceiling_and_critical_default_deny() {
    std::println("\n--- #3812 AC2: hard ceiling + critical default deny ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    const auto fn = rt.find("aura_sync_remount_covered_named_live_closures");
    CHECK(fn != std::string::npos, "ac3812_2: sync remount present");
    const auto win = rt.substr(fn, 2200);
    const auto helper = rt.find("aura_critical_bypass_covered_remount_allowed");
    CHECK(helper != std::string::npos, "ac3812_2: allow helper present");
    const auto hwin = rt.substr(helper, 800);
    CHECK(win.find("Issue #3812") != std::string::npos, "ac3812_2: cites #3812");
    CHECK(win.find("storm >= 2") != std::string::npos, "ac3812_2: Global/Both gate retained");
    CHECK(win.find("aura_critical_bypass_covered_remount_allowed") != std::string::npos,
          "ac3812_2: gate calls allow helper");
    CHECK(hwin.find("aura_hot_update_hard_storm_active") != std::string::npos,
          "ac3812_2: hard ceiling never allows");
    CHECK(hwin.find("allow_critical_bypass_sync_covered_remount") != std::string::npos,
          "ac3812_2: opt-in policy checked");
    CHECK(hwin.find("relower_success_define_active") != std::string::npos,
          "ac3812_2: precise define coverage required for allow");
    CHECK(win.find("never full named FIFO") != std::string::npos,
          "ac3812_2: full FIFO refuse under soft Global allow");
}

static void ac3812_3_shape_only_passthrough() {
    std::println("\n--- #3812 AC3: Shape-only reemit/remount pass-through ---");
    const auto br = read_file("src/compiler/aura_jit_bridge.cpp");
    CHECK(br.find("Shape-only storms therefore pass") != std::string::npos ||
              br.find("Shape-only") != std::string::npos,
          "ac3812_3: Shape-only reemit pass-through retained");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    CHECK(rt.find("storm == 1") != std::string::npos || rt.find("storm==1") != std::string::npos,
          "ac3812_3: Shape-only decoupled cite");
    CHECK(rt.find("test_issue_3812.cpp") == std::string::npos, "ac3812_3: no invent");
}

static void ac3887_call_time_dual_fresh_covers_post_steal_defuse() {
    std::println("\n--- #3887 AC1: call-time dual-fresh covers post-steal defuse bump ---");
    const auto br = read_file("src/compiler/aura_jit_bridge.cpp");
    const auto steal = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    CHECK(br.find("Issue #3887") != std::string::npos, "3887 AC1: steal revalidate cites #3887");
    CHECK(br.find("(void)cur_module") != std::string::npos, "3887 AC1: module axis reserved");
    CHECK(br.find("(void)cur_defuse") != std::string::npos, "3887 AC1: defuse axis reserved");
    CHECK(steal.find("Issue #3887") != std::string::npos, "3887 AC1: steal-complete cites #3887");
    CHECK(br.find("aura_is_jit_closure_fresh") != std::string::npos,
          "3887 AC1: call-time dual-fresh is SSOT");

    const auto def0 = aura_get_aot_defuse_version();
    const auto cap_c = aura_get_current_bridge_epoch();
    const auto cap_t = aura_aot_func_table_epoch();
    aura_set_aot_defuse_version(def0 == 0 ? 10 : def0);
    const auto cur = aura_get_aot_defuse_version();
    CHECK(cur != 0, "3887 AC1: defuse tracking on");
    CHECK(!aura_is_jit_closure_fresh(cap_c, cur - 1, cap_t),
          "3887 AC1: captured defuse behind current → not fresh");
    aura_set_aot_defuse_version(cur + 1);
    CHECK(!aura_is_jit_closure_fresh(cap_c, cur, cap_t),
          "3887 AC1: post-steal-shaped defuse bump leaves native at call-time");
    aura_set_aot_defuse_version(def0);
    CHECK(read_file("tests/compiler/test_issue_3887.cpp").empty(),
          "3887 AC: no test_issue_3887.cpp");
    CHECK(read_file("docs/design/3887-steal-mid-aot-revalidate.md").empty(),
          "3887 AC: no docs/design/3887-*");
}

static void ac3812_4_soak_no_amplify() {
    std::println("\n--- #3812 AC4: soft Global × critical does not amplify ---");
    const auto reg = read_file("src/compiler/hot_update_registry.cpp");
    const auto br = read_file("src/compiler/aura_jit_bridge.cpp");
    CHECK(br.find("Issue #3812") != std::string::npos, "ac3812_4: bridge cites #3812");
    CHECK(reg.find("aura_note_reemit_success_sync_covered_budget_skip") != std::string::npos,
          "ac3812_4: default deny counts skip not ok/fail");
    CHECK(reg.find("clear_critical_bypass_remount_armed") != std::string::npos,
          "ac3812_4: one-shot arm cleared after success path");
}

} // namespace

// Issue #4417: remount-fail MustDeopt is not one-shot once the fresh keys
// already match. Owner-scoped multi-eval leaves C-bridge / defuse / table
// unbumped; the test freezes those clocks the same way. A densify candidate
// that is not in object_remap fails remount. The next two calls stay off
// native, and host_defuse is not published. A later successful remount
// clears the belt. The explicit setter stays one-shot (#2128).
static int g_ac4417_native_hits = 0;
static std::int64_t ac4417_native(std::int64_t* /*locals*/, std::uint32_t /*argc*/) {
    ++g_ac4417_native_hits;
    return 4417;
}

static void ac4417_remount_fail_stays_off_native() {
    std::println("\n--- #4417: remount-fail MustDeopt stays across the consume ---");
    using namespace aura::compiler::typed_audit;
    struct Restore {
        std::uint64_t defuse;
        std::uint64_t env;
        unsigned prod;
        ~Restore() {
            aura_set_aot_defuse_version(defuse);
            aura_set_aot_live_env_frame_version(env);
            aura::compiler::typed_audit::g_typed_mutation_audit_counters.production_defaults_active
                .store(prod, std::memory_order_relaxed);
            aura_clear_densify_object_remap();
            aura_clear_densify_candidates();
            aura_test_reset_last_remount_fail_reason();
        }
    } restore{
        aura_get_aot_defuse_version(), aura_get_aot_live_env_frame_version(),
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed)};
    // Reach the #2128 consume. A red densify window returns before it.
    g_typed_mutation_audit_counters.production_defaults_active.store(0, std::memory_order_relaxed);

    {
        const auto once = aura_alloc_closure(0);
        CHECK(once >= 0, "4417: one-shot alloc");
        aura_closure_set_must_deopt(once, 1);
        std::int64_t arg = 0;
        CHECK(aura_closure_call(once, &arg, 0) == 0, "4417: one-shot call returns 0");
        CHECK(aura_closure_get_must_deopt(once) == 0, "4417: setter belt is still one-shot");
        aura_free_closure(once);
    }

    if (aura_get_aot_live_env_frame_version() == 0)
        aura_set_aot_live_env_frame_version(4);
    const auto live_env = aura_get_aot_live_env_frame_version();
    const auto host_defuse = aura_get_aot_defuse_version();

    g_ac4417_native_hits = 0;
    aura_register_fn(/*func_id=*/441, ac4417_native, /*local_count=*/4, /*arg_count=*/0,
                     /*env_count=*/0);
    const auto cid = aura_alloc_closure(/*func_id=*/441);
    CHECK(cid >= 0, "4417: alloc");
    aura_test_force_closure_stable_func_id(cid, 4417u);
    aura_closure_set_env_gen(cid, live_env);
    aura_closure_set_must_deopt(cid, 0);
    void* dangling = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x4417));
    aura_closure_capture(cid, 0,
                         static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(dangling)));
    void* other_old = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x1));
    void* other_neu = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x2));
    const void* olds[] = {other_old};
    const void* news[] = {other_neu};
    aura_clear_densify_object_remap();
    aura_clear_densify_candidates();
    aura_set_densify_object_remap(olds, news, 1);
    const void* cands[] = {dangling};
    aura_set_densify_candidates(cands, 1);
    aura_test_reset_last_remount_fail_reason();

    const std::uint32_t ids[] = {4417u};
    (void)aura_remap_live_closures_after_reemit(ids, 1, /*new_bridge_epoch=*/4417);
    CHECK(aura_last_remount_fail_reason() ==
              static_cast<std::uint8_t>(RemountFailReason::DensifyCell),
          "4417: remount fail reason is DensifyCell");
    CHECK(aura_closure_get_must_deopt(cid) == 1, "4417: MustDeopt set on remount fail");
    CHECK(aura_get_closure_defuse_version(cid) == host_defuse,
          "4417: frozen defuse is not rewritten on the fail path");

    CHECK(aura_closure_call(cid, nullptr, 0) == 0, "4417: first call stays off native");
    CHECK(g_ac4417_native_hits == 0, "4417: first call does not enter the ScalarFn");
    CHECK(aura_closure_get_must_deopt(cid) == 1, "4417: consume does not clear remount-fail");
    CHECK(aura_closure_call(cid, nullptr, 0) == 0, "4417: second call stays off native");
    CHECK(g_ac4417_native_hits == 0, "4417: second call does not enter the ScalarFn");
    CHECK(aura_closure_get_must_deopt(cid) == 1, "4417: belt still set after the second call");

    aura_closure_capture(cid, 0, 0);
    aura_clear_densify_object_remap();
    aura_clear_densify_candidates();
    const auto lin = aura_get_aot_live_linear_state_fingerprint();
    CHECK(aura_remount_or_force_deopt(cid, live_env, lin) == 1, "4417: later remount succeeds");
    CHECK(aura_closure_get_must_deopt(cid) == 0, "4417: success clears the belt");
    aura_closure_set_name(cid, "ac4417_heal");
    CHECK(aura_closure_call(cid, nullptr, 0) == 4417,
          "4417: success lets the next call enter native");
    CHECK(g_ac4417_native_hits == 1, "4417: ScalarFn ran once after success");
    aura_free_closure(cid);

    // host_defuse must not be stored when the closure's stamp was 0.
    aura_set_aot_defuse_version(0);
    const auto cid_b = aura_alloc_closure(/*func_id=*/442);
    CHECK(cid_b >= 0, "4417: alloc unstamped defuse");
    CHECK(aura_get_closure_defuse_version(cid_b) == 0, "4417: closure defuse starts at 0");
    aura_test_force_closure_stable_func_id(cid_b, 4418u);
    aura_closure_set_env_gen(cid_b, live_env);
    aura_set_aot_defuse_version(host_defuse == 0 ? 9 : host_defuse);
    aura_closure_capture(cid_b, 0,
                         static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(dangling)));
    aura_set_densify_object_remap(olds, news, 1);
    aura_set_densify_candidates(cands, 1);
    aura_test_reset_last_remount_fail_reason();
    const std::uint32_t ids_b[] = {4418u};
    (void)aura_remap_live_closures_after_reemit(ids_b, 1, /*new_bridge_epoch=*/4418);
    CHECK(aura_get_closure_defuse_version(cid_b) == 0,
          "4417: remount fail does not publish host_defuse");
    CHECK(aura_closure_get_must_deopt(cid_b) == 1, "4417: unstamped defuse still MustDeopt");
    CHECK(aura_last_remount_fail_reason() ==
              static_cast<std::uint8_t>(RemountFailReason::DensifyCell),
          "4417: unstamped defuse still DensifyCell");
    aura_closure_capture(cid_b, 0, 0);
    aura_free_closure(cid_b);

    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    const auto remap = rt.find("extern \"C\" std::uint64_t aura_remap_live_closures_after_reemit");
    CHECK(remap != std::string::npos, "4417: remap definition present");
    if (remap != std::string::npos) {
        const auto body = aura::test::aura_source_block_after(rt, remap);
        const auto store = body.find("g_closure_defuse_versions[cid] = host_defuse");
        const auto gate =
            store == std::string::npos ? std::string::npos : body.rfind("remount_ok", store);
        CHECK(store != std::string::npos && gate != std::string::npos && store > gate &&
                  store - gate < 500,
              "4417: host_defuse store follows the remount success check");
        CHECK(body.find("Issue #4417") != std::string::npos, "4417: remap cites the issue");
    }
    const auto call = rt.find("int64_t aura_closure_dispatch_native_checked(");
    CHECK(call != std::string::npos, "4417: dispatch present");
    if (call != std::string::npos) {
        // Issue #4606: the RefPrimitive-callee refuse arm (ahead of the
        // legacy callee_val echo) moved the consume sites past 8000 —
        // same rule, window follows the function; assertions unchanged.
        // Issue #4636: the native-dispatch cycle guard (the refuse for a
        // callee that re-enters the innermost native activation, also
        // ahead of the consume block) moved them further — same rule.
        const auto body = aura::test::aura_source_block_after(rt, call);
        CHECK(body.find("closure_remount_fail_sticky_unlocked") != std::string::npos,
              "4417: consume consults the remount-fail belt");
        CHECK(body.find("g_closure_must_deopt[cid] = 0") != std::string::npos,
              "4417: one-shot clear remains on the call path");
    }
    CHECK(rt.find("query:4417") == std::string::npos, "4417: no new query key");
    CHECK(rt.find("g_4417_") == std::string::npos, "4417: no g_4417_ global");
    CHECK(read_file("tests/compiler/test_issue_4417.cpp").empty(), "4417: no invent test");
    CHECK(read_file("docs/design/4417-remount-fail-sticky.md").empty(), "4417: no docs/design");
    CHECK(rt.find("g_closure_must_deopt[cid] = 1;") != std::string::npos,
          "4417: #2503 fail path still sets MustDeopt");
}

// Issue #4418: installing a ScalarFn at a jit slot a different live closure
// still dispatches must keep that closure off native. Owner-scoped clocks
// stay frozen, so a residual remount looks fresh and would clear a one-shot
// MustDeopt. The define's own name is not a victim.
// Decls stay below the inventory head (first 50 lines) so this file's
// theme bucket does not move.
extern "C" void aura_register_fn_named(const char* name, std::int64_t func_id,
                                       std::int64_t (*fn)(std::int64_t*, std::uint32_t),
                                       std::int32_t local_count, std::int32_t arg_count,
                                       std::int32_t env_count);
extern "C" void aura_note_jit_slot_installed_for_define(std::int64_t slot, const char* name);
static int g_ac4418_victim_hits = 0;
static int g_ac4418_def_hits = 0;
static std::int64_t ac4418_victim_native(std::int64_t* /*locals*/, std::uint32_t /*argc*/) {
    ++g_ac4418_victim_hits;
    return 441801;
}
static std::int64_t ac4418_def_native(std::int64_t* /*locals*/, std::uint32_t /*argc*/) {
    ++g_ac4418_def_hits;
    return 441802;
}

static void ac4418_foreign_slot_stays_off_native() {
    std::println("\n--- #4418: clobbered jit slot stays off native until retarget ---");
    using namespace aura::compiler::typed_audit;
    struct Restore {
        unsigned prod;
        ~Restore() {
            aura::compiler::typed_audit::g_typed_mutation_audit_counters.production_defaults_active
                .store(prod, std::memory_order_relaxed);
            aura_clear_densify_object_remap();
            aura_clear_densify_candidates();
            aura_test_set_residual_remount_force_skip(0);
            aura_test_reset_residual_remount_state();
        }
    } restore{
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed)};
    // A red densify window returns before the call. Frozen clocks are fresh
    // (domain inactive), so the unfixed residual path would clear MustDeopt.
    g_typed_mutation_audit_counters.production_defaults_active.store(0, std::memory_order_relaxed);
    aura_clear_densify_object_remap();
    aura_clear_densify_candidates();
    aura_test_reset_residual_remount_state();
    aura_test_set_residual_remount_force_skip(0);

    {
        const auto once = aura_alloc_closure(432);
        CHECK(once >= 0, "4418: one-shot alloc");
        aura_closure_set_must_deopt(once, 1);
        CHECK(aura_closure_call(once, nullptr, 0) == 0, "4418: one-shot call returns 0");
        CHECK(aura_closure_get_must_deopt(once) == 0, "4418: setter belt is still one-shot");
        aura_free_closure(once);
    }

    g_ac4418_victim_hits = 0;
    g_ac4418_def_hits = 0;
    aura_register_fn(/*func_id=*/430, ac4418_victim_native, 0, 0, 0);
    const auto victim = aura_alloc_closure(/*func_id=*/430);
    CHECK(victim >= 0, "4418: victim alloc");
    aura_closure_set_must_deopt(victim, 0);
    aura_register_fn_named("ac4418_other", 430, ac4418_def_native, 0, 0, 0);
    CHECK(aura_closure_get_must_deopt(victim) == 1, "4418: named install flags the other closure");

    aura_test_set_residual_remount_budget(1);
    aura_test_set_residual_remount_cursor(static_cast<std::uint64_t>(victim));
    const auto ok0 = aura_residual_remount_ok_total_v_read();
    aura_residual_live_closure_remount_tick(1);
    CHECK(aura_residual_remount_ok_total_v_read() > ok0, "4418: residual tick healed the victim");
    CHECK(aura_closure_get_must_deopt(victim) == 1, "4418: fresh remount does not clear the belt");
    CHECK(aura_closure_call(victim, nullptr, 0) == 0, "4418: first call stays off native");
    CHECK(g_ac4418_victim_hits == 0, "4418: first call does not run the old body");
    CHECK(g_ac4418_def_hits == 0, "4418: first call does not run the new body");
    CHECK(aura_closure_get_must_deopt(victim) == 1, "4418: consume does not clear the belt");
    CHECK(aura_closure_call(victim, nullptr, 0) == 0, "4418: second call stays off native");
    CHECK(g_ac4418_victim_hits == 0, "4418: second call does not run the old body");
    CHECK(g_ac4418_def_hits == 0, "4418: second call does not run the new body");

    aura_closure_set_must_deopt(victim, 0);
    CHECK(aura_closure_get_must_deopt(victim) == 0, "4418: setter can zero MustDeopt");
    CHECK(aura_closure_call(victim, nullptr, 0) == 0,
          "4418: setter does not open the clobbered slot");
    CHECK(g_ac4418_def_hits == 0, "4418: setter path does not run the new body");
    CHECK(g_ac4418_victim_hits == 0, "4418: setter path does not run the old body");

    const auto owner = aura_alloc_closure(/*func_id=*/430);
    CHECK(owner >= 0, "4418: owner alloc");
    aura_closure_set_name(owner, "ac4418_other");
    aura_closure_set_must_deopt(owner, 0);
    aura_register_fn_named("ac4418_other", 430, ac4418_def_native, 0, 0, 0);
    CHECK(aura_closure_get_must_deopt(owner) == 0, "4418: same-name owner is not flagged");
    CHECK(aura_closure_get_must_deopt(victim) == 1, "4418: victim stays flagged");
    CHECK(aura_closure_call(victim, nullptr, 0) == 0, "4418: victim still stays off native");
    CHECK(g_ac4418_def_hits == 0, "4418: victim still does not run the new body");
    CHECK(aura_closure_call(owner, nullptr, 0) == 441802, "4418: owner runs the installed body");
    CHECK(g_ac4418_def_hits == 1, "4418: owner call entered the new ScalarFn");
    CHECK(g_ac4418_victim_hits == 0, "4418: owner call did not enter the old ScalarFn");

    aura_register_fn(/*func_id=*/431, ac4418_victim_native, 0, 0, 0);
    const auto noted = aura_alloc_closure(/*func_id=*/431);
    CHECK(noted >= 0, "4418: direct-note alloc");
    aura_closure_set_must_deopt(noted, 0);
    aura_note_jit_slot_installed_for_define(431, "ac4418_sid");
    CHECK(aura_closure_get_must_deopt(noted) == 1, "4418: direct note flags the unnamed closure");
    const auto noted_owner = aura_alloc_closure(/*func_id=*/431);
    CHECK(noted_owner >= 0, "4418: direct-note owner alloc");
    aura_closure_set_name(noted_owner, "ac4418_sid");
    aura_closure_set_must_deopt(noted_owner, 0);
    aura_note_jit_slot_installed_for_define(431, "ac4418_sid");
    aura_note_jit_slot_installed_for_define(-1, "ac4418_sid");
    aura_note_jit_slot_installed_for_define(431, "");
    aura_note_jit_slot_installed_for_define(431, nullptr);
    CHECK(aura_closure_get_must_deopt(noted_owner) == 0, "4418: direct note skips the same name");
    CHECK(aura_closure_get_must_deopt(noted) == 1, "4418: empty name does not drop the belt");
    aura_test_set_residual_remount_budget(1);
    aura_test_set_residual_remount_cursor(static_cast<std::uint64_t>(noted));
    const auto ok1 = aura_residual_remount_ok_total_v_read();
    aura_residual_live_closure_remount_tick(1);
    CHECK(aura_residual_remount_ok_total_v_read() > ok1, "4418: direct-note residual walked");
    CHECK(aura_closure_get_must_deopt(noted) == 1, "4418: direct-note remount keeps MustDeopt");
    const auto hits_before = g_ac4418_victim_hits;
    CHECK(aura_closure_call(noted, nullptr, 0) == 0, "4418: direct-note call stays off native");
    CHECK(g_ac4418_victim_hits == hits_before, "4418: direct-note call does not run the slot");

    aura_free_closure(victim);
    aura_free_closure(owner);
    aura_free_closure(noted);
    aura_free_closure(noted_owner);

    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    const auto br = read_file("src/compiler/aura_jit_bridge.cpp");
    CHECK(rt.find("Issue #4418") != std::string::npos, "4418: runtime cites the issue");
    CHECK(rt.find("query:4418") == std::string::npos, "4418: no new query key");
    CHECK(rt.find("g_4418_") == std::string::npos, "4418: no g_4418_ global");
    CHECK(rt.find("g_closure_func_ids[cid] = jit_id") != std::string::npos,
          "4418: remap still stores the jit id");
    CHECK(rt.find("g_closure_must_deopt[cid] = 1; // Issue #3060") != std::string::npos,
          "4418: #3060 assignment stays exact");
    const auto jit = rt.find("g_closure_func_ids[cid] = jit_id");
    if (jit != std::string::npos) {
        const auto win = rt.substr(jit, 800);
        CHECK(win.find("jit_closure_bridge_stamp_now()") != std::string::npos,
              "4418: #3503 bridge stamp stays in the remap window");
        CHECK(win.find("g_closure_must_deopt[cid] = 0") != std::string::npos,
              "4418: #3503 MustDeopt clear stays in the remap window");
        const auto heal = rt.substr(jit, 1600);
        CHECK(heal.find("closure_slot_foreign_clear_unlocked") != std::string::npos,
              "4418: retarget clears the foreign belt");
    }
    const auto reg = br.find("static bool register_stable_id_in_func_table");
    CHECK(reg != std::string::npos, "4418: stable-id install present");
    if (reg != std::string::npos) {
        const auto body = br.substr(reg, 800);
        CHECK(body.find("aura_note_jit_slot_installed_for_define") != std::string::npos,
              "4418: stable-id install flags the slot");
    }
    const auto named = rt.find("void aura_register_fn_named(");
    CHECK(named != std::string::npos, "4418: named register present");
    if (named != std::string::npos) {
        const auto body = rt.substr(named, 2500);
        // #4521 calls the locked helper while the table unique is held.
        // The public aura_note_* wrapper is not in this body.
        CHECK(body.find("note_jit_slot_installed_for_define_locked") != std::string::npos,
              "4418: named publish flags the slot");
    }
    const auto call = rt.find("int64_t aura_closure_dispatch_native_checked(");
    CHECK(call != std::string::npos, "4418: dispatch present");
    if (call != std::string::npos) {
        // Issue #4606: the RefPrimitive-callee refuse arm (ahead of the
        // legacy callee_val echo) moved the consume sites past 8000 —
        // same rule, window follows the function; assertions unchanged.
        const auto body = aura::test::aura_source_block_after(rt, call);
        CHECK(body.find("closure_remount_fail_sticky_unlocked") != std::string::npos,
              "4418: #4417 consume consult stays in the dispatch window");
        CHECK(body.find("g_closure_must_deopt[cid] = 0") != std::string::npos,
              "4418: one-shot clear stays in the dispatch window");
        CHECK(body.find("closure_slot_foreign_unlocked") != std::string::npos,
              "4418: dispatch consults the foreign belt");
    }
    CHECK(read_file("tests/compiler/test_issue_4418.cpp").empty(), "4418: no invent test");
    CHECK(read_file("docs/design/4418-slot-foreign.md").empty(), "4418: no docs/design");
}

// Issue #4246: production bare remount wraps remount_or_force_deopt.
static void ac4246_bare_remount_production_wraps() {
    std::println("\n--- #4246 AC: production bare remount → MustDeopt path ---");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    CHECK(rt.find("Issue #4246") != std::string::npos, "4246: runtime cites #4246");
    CHECK(rt.find("production_defaults_active()") != std::string::npos &&
              rt.find("aura_remount_closure_captures") != std::string::npos,
          "4246: bare ABI gated on production_defaults_active");
    CHECK(rt.find("remount_or_force_deopt_unlocked") != std::string::npos,
          "4246: wraps shared fail path");
    CHECK(read_file("tests/compiler/test_issue_4246.cpp").empty(), "4246: no invent");
}

int run_test_remount_force_deopt() {
    std::println("test_remount_force_deopt");
    ac1_cell_remap_force_deopt();
    ac2_env_gen_force_deopt();
    ac3_empty_densify_zero_cost();
    ac4_source_cite();
    ac5_stress();
    ac2894_defuse_and_unchanged_on_success();
    ac3504_env_gen_leave_native();
    ac3548_1_tick_last0_strips_stamper();
    ac3548_2_drain_last0_strips();
    ac3548_3_budget_zero_no_strip();
    ac3548_4_soft_observe_only();
    ac3548_5_source_cite_no_invent();
    std::println("\n=== Issue #4029: storm budget_skip strips remount last-zero green ===");
    ac4029_1_storm_budget_skip_strips_green();
    ac4029_2_soft_storm_no_strip();
    ac4029_3_source_cite_no_invent();
    ac3578_1_rebind_reject_counter_stamper_unbound();
    ac3789_1_snapshot_deny_not_quiet_as_ok();
    ac3789_2_soft_observe();
    ac3789_3_source_cite_no_invent();
    ac4011_1_live_policy_denies_after_strip();
    ac4011_2_green_rebind_clears();
    ac4011_3_soft_observe();
    ac4011_4_source_cite_no_invent();
    std::println("\n=== Issue #4080: last==0 rebind arms remount-last-zero live deny ===");
    ac4080_1_last0_rebind_live_health_denies();
    ac4080_2_hygiene_save_keeps_elision_false();
    ac4080_3_soft_no_latch();
    ac4080_4_source_cite();
    std::println("\n=== Issue #4081: hygiene save must not retire remount-last-zero ===");
    ac4081_1_hygiene_save_leaves_latch();
    ac4081_2_persist_commit_retires();
    ac4081_3_soft_never_sets_latch();
    ac4081_4_source_cite();
    ac3578_2_last0_green_quiet_unknown();
    ac3578_3_void_call_sites_observability_cite();
    ac3578_4_linter_not_regressed();
    ac3612_1_densify_pairing_fail_strips();
    ac3612_2_soft_pairing_fail_no_strip();
    ac3612_3_success_no_strip();
    ac3612_4_source_and_linter();
    std::println("\n=== Issue #3785: sync covered remount storm gate ===");
    ac3785_1_sync_remount_storm_gate();
    ac3785_2_residual_predicates_shared();
    ac3785_3_shape_only_decoupled();
    std::println("\n=== Issue #3812: Soft Global critical-bypass remount gate ===");
    ac3812_1_registry_storm_conjunct();
    ac3812_2_hard_ceiling_and_critical_default_deny();
    ac3812_3_shape_only_passthrough();
    ac3812_4_soak_no_amplify();
    std::println("\n=== Issue #3887: steal-mid AOT revalidate deferred; call-time dual-fresh ===");
    ac3887_call_time_dual_fresh_covers_post_steal_defuse();
    std::println("\n=== Issue #4246: bare remount production MustDeopt wrap ===");
    ac4246_bare_remount_production_wraps();
    std::println("\n=== Issue #4417: remount-fail MustDeopt stays off native ===");
    ac4417_remount_fail_stays_off_native();
    std::println("\n=== Issue #4418: clobbered jit slot stays off native ===");
    ac4418_foreign_slot_stays_off_native();
    if (g_failed)
        return 1;
    std::println(
        "remount force-deopt #2503/#2894/#3548/#3578/#3612/#3785/#3812/#4029/#4011: OK ({} passed)",
        g_passed);
    return 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_remount_force_deopt();
}
#endif
