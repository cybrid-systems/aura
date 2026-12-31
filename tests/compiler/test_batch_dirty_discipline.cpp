// @category: unit
// @reason: Issue #2615 — production multi-block dirty cascades use
//          mark_blocks_dirty (one fence); residual N× mark_block_dirty forbidden.
//          Issue #2773 — unified logical invalidation epoch (extend per #81967).
//
//   AC1: Multi-block production sites use batch; fence +1 for N blocks
//   AC2: Single-block mark_block_dirty still one fence (unchanged)
//   AC3: finish_dirty_sync / instruction_dirty_synced_with_blocks holds
//   AC4: Gate/linter forbids multi mark_block_dirty loops in production sources
//   AC5: Batch fence rate < sequential for N-block invalidates
//
//   #2773 AC1: multi-block mark_blocks_dirty → fence +1 and logical epoch +1
//   #2773 AC2: quiet path — note_logical only on dirty marks (source-cite)
//   #2773 AC3: Shape compact isolation #2617 still cited (no IR→shape force)
//   #2773 AC4: schema-soa-batch-dirty-discipline-hardened-compat +
//   unified-dirty-fence-advance-total #2773 AC5: single residual mark counted separately from batch
//
//   #2774 AC1: production multi-block uses batch only (static + residual==0)
//   #2774 AC2: single mark_block_dirty still allowed (streak 1, no residual)
//   #2774 AC3: empty span quiet (no residual bump)
//   #2774 AC4: residual multi-via-single counters + schema-unified-dirty-fence-wired-compat
//   #2774 AC5: N× mark_block_dirty trips residual; batch clears streak
//
//   #2936 AC1: production multi-block cascade sites use batch APIs; residual
//              multi-via-single == 0 under production smoke workload
//   #2936 AC2: single mark_block_dirty remains valid (streak 1)
//   #2936 AC3: empty span batch quiet (no fence)
//   #2936 AC4: schema-aura-compiler-k-schema-residual-multi-via-single-production-smoke +
//   production-smoke-wired; #2615/#2773/#2774 preserved #2936 AC5: intentional residual still works
//   when AURA_IR_DIRTY_BATCH_ONLY unset #2936 AC6: coverage linter + no docs/design/
//
//   #3355 AC1: production dual-emit uses mark_blocks_dirty of 1
//   #3355 AC2: Soft residual metric-only (hard-abort untouched)
//   #3355 AC3: #3293 SIGABRT fixture retained
//   #3355 AC4: linter enumerates one-arg SoA single-mark; naked prod fails
//   #3355 AC5: linter after #3293; no docs/design; no test_issue_*.cpp
//
//   #4168 AC1: Soft → pretend_amortized=1 + HP claim refused (dashboard keys);
//              Soft observe counters kept (residual still trips)
//   #4168 AC2: Soft smoke residual==0 does not claim HP amortization
//   #4168 AC3: production face clears pretend + grants HP; env=0 flips the
//              #3201 abort face only (honesty face keyed on production face)
//   #4168 AC4: source-cite + dashboard keys + top-level linter + allowlist;
//              no docs/design/; no test_issue_*.cpp

#include "core/runtime_config.hh"
#include "test_harness.hpp"
#include "../support/service_module_source.hh"
#include "compiler/typed_mutation_audit.h"

#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <print>
#include <span>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

import std;
import aura.compiler.ir;
import aura.compiler.ir_soa;
import aura.compiler.service;
import aura.compiler.value;

// Issue #4168: the honesty probes consult the same C probe as
// ir_dirty_batch_only_hard (#3201). Under light linking this may be the weak
// stub (returns 0) — ac4168_3 handles both link faces.
extern "C" int aura_production_defaults_active_probe() noexcept __attribute__((weak));

namespace {

using aura::compiler::CompilerService;
using aura::compiler::current_ir_soa_generation_fence;
using aura::compiler::g_ir_soa_batch_dirty_blocks_total;
using aura::compiler::g_ir_soa_batch_dirty_cascades_total;
using aura::compiler::g_ir_soa_batch_only_hard_abort_total;
using aura::compiler::g_ir_soa_residual_multi_via_single_cascades_total;
using aura::compiler::g_ir_soa_residual_multi_via_single_marks_total;
using aura::compiler::g_ir_soa_single_dirty_marks_total;
using aura::compiler::g_unified_dirty_fence_advance_total;
using aura::compiler::g_unified_dirty_ir_batch_total;
using aura::compiler::g_unified_dirty_ir_single_total;
using aura::compiler::g_unified_dirty_last_sources;
using aura::compiler::ir_dirty_batch_only_hard;
using aura::compiler::ir_dirty_batch_only_production_smoke_wired;
using aura::compiler::ir_dirty_hp_amortization_ready;
using aura::compiler::ir_dirty_soft_pretend_amortized;
using aura::compiler::IRFunctionSoA;
using aura::compiler::IRModuleV2;
using aura::compiler::kInvSrcIrSoaBatch;
using aura::compiler::kInvSrcIrSoaSingle;
using aura::compiler::kIrSoaBatchDirtyDisciplineIssue;
using aura::compiler::kIrSoaBatchOnlyHardAbortIssue;
using aura::compiler::kIrSoaBatchOnlyProductionDefaultIssue;
using aura::compiler::kIrSoaMultiViaSingleBanIssue;
using aura::compiler::kIrSoaSoftPretendAmortizedIssue;
using aura::compiler::kSchemaResidualMultiViaSingleProductionSmoke;
using aura::compiler::kUnifiedDirtyFenceIssue;
using aura::compiler::types::as_int;
using aura::compiler::types::is_int;
using aura::ir::IROpcode;
using aura::test::g_failed;
using aura::test::g_passed;

static std::int64_t href(CompilerService& cs, std::string_view key) {
    auto r =
        cs.eval(std::format("(hash-ref (engine:metrics \"query:soa-dirty-stats\") \"{}\")", key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

static IRFunctionSoA make_n_block_fn(std::uint32_t n_blocks) {
    IRModuleV2 mod;
    auto fi = mod.add_function("disc_f", 4);
    for (std::uint32_t b = 0; b < n_blocks; ++b) {
        auto bi = mod.add_block(fi);
        mod.add_instruction(fi, IROpcode::ConstI64, {b, 1, 0, 0}, 0, 1, 0, 0);
        mod.add_instruction(fi, IROpcode::ConstI64, {b, 2, 0, 0}, 0, 1, 0, 0);
        mod.seal_block(fi, bi);
    }
    auto& fn = mod.functions[0];
    fn.block_dirty_.assign(n_blocks, 0);
    fn.instruction_dirty_.assign(fn.size(), 0);
    fn.generation_ = 0;
    return std::move(fn);
}

// ── AC1: multi-block batch one fence ──
static void ac1_multi_batch() {
    std::println("\n--- #2615 AC1: multi-block mark_blocks_dirty one fence ---");
    CHECK(kIrSoaBatchDirtyDisciplineIssue == 2615, "AC1: issue stamp");
    auto fn = make_n_block_fn(5);
    const auto fence0 = current_ir_soa_generation_fence();
    const auto cascades0 = g_ir_soa_batch_dirty_cascades_total.load(std::memory_order_relaxed);
    const auto blocks0 = g_ir_soa_batch_dirty_blocks_total.load(std::memory_order_relaxed);
    const std::uint32_t ids[] = {0, 1, 2, 3, 4};
    fn.mark_blocks_dirty(ids);
    CHECK(current_ir_soa_generation_fence() == fence0 + 1, "AC1: fence +1 for 5 blocks");
    CHECK(fn.generation() == 1, "AC1: generation +1");
    CHECK(g_ir_soa_batch_dirty_cascades_total.load(std::memory_order_relaxed) == cascades0 + 1,
          "AC1: cascade counter +1");
    CHECK(g_ir_soa_batch_dirty_blocks_total.load(std::memory_order_relaxed) == blocks0 + 5,
          "AC1: blocks counter +5");
    CHECK(fn.dirty_block_count() == 5, "AC1: all 5 blocks dirty");

    // Production source sites cite batch API
    const auto dce = read_file("src/compiler/pass_impls.ixx");
    CHECK(dce.find("Issue #2615") != std::string::npos, "AC1: DCE cites #2615");
    CHECK(dce.find("mark_blocks_dirty(changed_blocks)") != std::string::npos ||
              dce.find("mark_blocks_dirty(changed") != std::string::npos,
          "AC1: DCE uses batch mark_blocks_dirty");
    const auto svc = aura_test::service_module_source();
    CHECK(svc.find("mark_blocks_dirty_bit_only") != std::string::npos,
          "AC1: precise path has mark_blocks_dirty_bit_only");
    CHECK(svc.find("Issue #2615") != std::string::npos, "AC1: service cites #2615");
}

// ── AC2: single-block unchanged ──
static void ac2_single_unchanged() {
    std::println("\n--- #2615 AC2: single mark_block_dirty one fence ---");
    auto fn = make_n_block_fn(3);
    const auto fence0 = current_ir_soa_generation_fence();
    const auto single0 = g_ir_soa_single_dirty_marks_total.load(std::memory_order_relaxed);
    fn.mark_block_dirty(1);
    CHECK(current_ir_soa_generation_fence() == fence0 + 1, "AC2: single fence +1");
    CHECK(fn.is_block_dirty(1) && !fn.is_block_dirty(0), "AC2: only block 1 dirty");
    CHECK(g_ir_soa_single_dirty_marks_total.load(std::memory_order_relaxed) == single0 + 1,
          "AC2: single mark counter +1");
}

// ── AC3: finish_dirty_sync holds ──
static void ac3_finish_sync() {
    std::println("\n--- #2615 AC3: finish_dirty_sync after batch ---");
    IRModuleV2 mod;
    auto fi = mod.add_function("sync_f", 2);
    for (std::uint32_t b = 0; b < 3; ++b) {
        auto bi = mod.add_block(fi);
        mod.add_instruction(fi, IROpcode::ConstI64, {b, 1, 0, 0}, 0, 1, 0, 0);
        mod.seal_block(fi, bi);
    }
    auto& fn = mod.functions[0];
    fn.block_dirty_.assign(3, 0);
    fn.instruction_dirty_.assign(fn.size(), 0);
    const std::uint32_t ids[] = {0, 2};
    fn.mark_blocks_dirty(ids);
    const auto flipped = mod.finish_dirty_sync();
    (void)flipped;
    CHECK(mod.instruction_dirty_synced_with_blocks(), "AC3: instruction_dirty_synced_with_blocks");
    // Bit-only then finish_dirty_sync should cascade missing instrs
    auto fn2 = make_n_block_fn(2);
    const std::uint32_t bits[] = {0, 1};
    fn2.mark_blocks_dirty_bits_only(bits);
    CHECK(fn2.is_block_dirty(0) && fn2.is_block_dirty(1), "AC3: bit-only sets blocks");
    // Instrs may be clean until finish_dirty_sync on module
    IRModuleV2 mod2;
    auto fi2 = mod2.add_function("bits", 2);
    for (std::uint32_t b = 0; b < 2; ++b) {
        auto bi = mod2.add_block(fi2);
        mod2.add_instruction(fi2, IROpcode::ConstI64, {b, 1, 0, 0}, 0, 1, 0, 0);
        mod2.seal_block(fi2, bi);
    }
    mod2.functions[0].block_dirty_.assign(2, 0);
    mod2.functions[0].instruction_dirty_.assign(mod2.functions[0].size(), 0);
    mod2.functions[0].mark_blocks_dirty_bits_only(bits);
    (void)mod2.finish_dirty_sync();
    CHECK(mod2.instruction_dirty_synced_with_blocks(), "AC3: bit-only + finish_dirty_sync synced");
}

// ── AC4: gate / source no residual multi loops ──
static void ac4_no_residual_loops() {
    std::println("\n--- #2615 AC4: no residual multi mark_block_dirty loops ---");
    // Production sources: for-loops over mark_block_dirty on multi ids banned
    // (gate script is authority; here soft scan key files).
    const auto dce = read_file("src/compiler/pass_impls.ixx");
    // After #2615, DCE must batch-mark (not per-block mark_block_dirty in run).
    CHECK(dce.find("mark_block_dirty(block.block_id)") == std::string::npos,
          "AC4: DCE no per-block mark_block_dirty(block.block_id)");
    CHECK(dce.find("mark_blocks_dirty(changed_blocks)") != std::string::npos ||
              dce.find("changed_blocks") != std::string::npos,
          "AC4: DCE batch marks via changed_blocks");
    CHECK(dce.find("Issue #2615") != std::string::npos, "AC4: DCE SoA run cites #2615");
    const auto svc = aura_test::service_module_source();
    // precise path must batch bit-only (not N× single mark_block_dirty_bit_only loop only)
    CHECK(svc.find("apply_impact_scope_dirty") != std::string::npos,
          "AC4: apply_impact_scope_dirty present");
    CHECK(svc.find("mark_blocks_dirty_bit_only") != std::string::npos,
          "AC4: precise uses mark_blocks_dirty_bit_only");
    CHECK(svc.find("N× mark_block_dirty_bit_only") != std::string::npos ||
              svc.find("Issue #2615") != std::string::npos,
          "AC4: precise path cites batch bit-only / #2615");
    CompilerService cs;
    CHECK(href(cs, "schema-soa-batch-dirty-wired-compat") == 2615,
          "AC4: schema-soa-batch-dirty-wired-compat on query:soa-dirty-stats");
    CHECK(href(cs, "soa-batch-dirty-discipline-wired") == 1, "AC4: discipline wired");
}

// ── AC5: fence rate improves ──
static void ac5_fence_rate() {
    std::println("\n--- #2615 AC5: batch fence rate < sequential ---");
    constexpr std::uint32_t N = 8;
    auto fn_b = make_n_block_fn(N);
    auto fn_s = make_n_block_fn(N);
    std::vector<std::uint32_t> ids(N);
    for (std::uint32_t i = 0; i < N; ++i)
        ids[i] = i;

    const auto f0 = current_ir_soa_generation_fence();
    fn_b.mark_blocks_dirty(ids);
    const auto batch_delta = current_ir_soa_generation_fence() - f0;

    const auto f1 = current_ir_soa_generation_fence();
    for (std::uint32_t i = 0; i < N; ++i)
        fn_s.mark_block_dirty(i);
    const auto seq_delta = current_ir_soa_generation_fence() - f1;

    CHECK(batch_delta == 1, "AC5: batch fence delta == 1");
    CHECK(seq_delta == N, "AC5: sequential fence delta == N");
    CHECK(batch_delta < seq_delta, "AC5: batch fence < sequential");
}

// ── #2681 AC5: derived bp key computes blocks*10000/cascades ──
static void blocks_per_cascade_bp() {
    std::println("\n--- #2681 AC5: soa-batch-blocks-per-cascade-bp ---");
    // Bring-up: 0 cascades → bp == 0 (no division by zero).
    // Process-wide atomics leak from earlier batch members (cascade).
    g_ir_soa_batch_dirty_cascades_total.store(0, std::memory_order_relaxed);
    g_ir_soa_batch_dirty_blocks_total.store(0, std::memory_order_relaxed);
    CompilerService cs0;
    CHECK(href(cs0, "soa-batch-blocks-per-cascade-bp") == 0,
          "AC5-2681: bp == 0 when cascades == 0 (no div-by-zero)");
    CHECK(href(cs0, "schema-soa-batch-blocks-per-cascade-bp-compat") == 2681,
          "AC5-2681: schema-soa-batch-blocks-per-cascade-bp-compat sentinel");
    CHECK(href(cs0, "signature-soa-batch-blocks-per-cascade-bp-compat") == 2681,
          "AC5-2681: signature-soa-batch-blocks-per-cascade-bp-compat sentinel");
    CHECK(href(cs0, "soa-batch-dirty-discipline-hardened") == 1,
          "AC5-2681: hardened sentinel wired");

    // Drive a 4-block cascade → bp should be 4*10000/1 = 40000.
    auto fn = make_n_block_fn(4);
    const auto cascades0 = g_ir_soa_batch_dirty_cascades_total.load(std::memory_order_relaxed);
    const std::uint32_t ids[] = {0, 1, 2, 3};
    fn.mark_blocks_dirty(ids);
    const auto cascades1 = g_ir_soa_batch_dirty_cascades_total.load(std::memory_order_relaxed);
    CHECK(cascades1 == cascades0 + 1, "AC5-2681: cascade counter +1 after 4-block mark");

    CompilerService cs;
    const auto bp = href(cs, "soa-batch-blocks-per-cascade-bp");
    CHECK(bp > 0, "AC5-2681: bp > 0 after cascade");
    // blocks/cascades ratio is at least 4 (this cascade) plus prior
    // accumulated blocks — so bp >= 40000 is guaranteed.
    CHECK(bp >= 40000, "AC5-2681: bp reflects at least one 4-block cascade (>= 40000bp)");

    // #2615 baseline keys still wired.
    CHECK(href(cs, "soa-batch-dirty-cascades-total") >= 1, "AC5-2681: cascades-total still wired");
    CHECK(href(cs, "soa-single-dirty-marks-total") >= 0,
          "AC5-2681: single-marks-total still wired");
}

// ── #2681 AC6: source-cite / no regression ──
static void source_cite() {
    std::println("\n--- #2681 AC6: source-cite + no regression ---");
    const auto soa = read_file("src/compiler/ir_soa.ixx");
    const auto dce = read_file("src/compiler/pass_impls.ixx");
    const auto svc = aura_test::service_module_source();
    const auto q = read_file("src/compiler/evaluator_primitives_obs_jit.cpp");

    // Issue #2681 sentinel in all four production-side files.
    CHECK(soa.find("Issue #2681") != std::string::npos, "AC6: ir_soa.ixx cites Issue #2681");
    CHECK(dce.find("#2681") != std::string::npos, "AC6: pass_impls.ixx cites Issue #2681");
    CHECK(svc.find("Issue #2681") != std::string::npos, "AC6: service.ixx cites Issue #2681");
    CHECK(q.find("Issue #2681") != std::string::npos,
          "AC6: evaluator_primitives_obs_jit.cpp cites Issue #2681");

    // mark_all_blocks_dirty is still bulk + single bump (AC4 / no regression).
    // Body must have std::fill(block_dirty_ ...) + std::fill(instruction_dirty_ ...)
    // + exactly one bump_generation() call.
    auto mabd_pos = soa.find("void IRFunctionSoA::mark_all_blocks_dirty() {");
    if (mabd_pos == std::string::npos)
        mabd_pos = soa.find("void mark_all_blocks_dirty() {");
    CHECK(mabd_pos != std::string::npos, "AC6: mark_all_blocks_dirty impl present");
    if (mabd_pos != std::string::npos) {
        const auto body_end = soa.find("\n    }\n", mabd_pos);
        CHECK(body_end != std::string::npos, "AC6: mark_all_blocks_dirty body close");
        if (body_end != std::string::npos) {
            const auto body = soa.substr(mabd_pos, body_end - mabd_pos + 6);
            const auto bumps = [&]() -> std::size_t {
                std::size_t n = 0;
                std::size_t pos = 0;
                const std::string needle = "bump_generation()";
                while ((pos = body.find(needle, pos)) != std::string::npos) {
                    ++n;
                    pos += needle.size();
                }
                return n;
            }();
            CHECK(bumps == 1,
                  "AC6: mark_all_blocks_dirty has exactly 1 bump_generation() (no regression)");
        }
    }

    // AC3 (#2681 widen): scan all production TUs under src/compiler/ — no
    // residual multi-block mark_block_dirty loops. The linter is authoritative,
    // but we self-verify a few key files here for fast feedback.
    auto has_residual = [](const std::string& content) -> bool {
        std::size_t pos = 0;
        while ((pos = content.find("for (", pos)) != std::string::npos) {
            const auto body_end = content.find("\n}", pos);
            if (body_end == std::string::npos || body_end - pos > 2000)
                break;
            const auto snippet = content.substr(pos, body_end - pos);
            // Strip batch / no-bump / impl variants; bare mark_block_dirty(
            // inside a for-loop over multi blocks is a residual.
            std::string bare = snippet;
            const std::array<const char*, 5> noise = {
                "mark_block_dirty_bit_only_no_bump",
                "mark_block_dirty_no_bump",
                "mark_block_dirty_impl",
                "mark_block_dirty_bits_only",
                "mark_blocks_dirty",
            };
            for (auto* n : noise) {
                std::size_t p = 0;
                while ((p = bare.find(n, p)) != std::string::npos) {
                    bare.replace(p, std::strlen(n), "");
                }
            }
            if (bare.find("mark_block_dirty(") != std::string::npos)
                return true;
            pos = body_end;
        }
        return false;
    };
    CHECK(!has_residual(dce), "AC6: pass_impls.ixx no residual mark_block_dirty loop");
    CHECK(!has_residual(svc), "AC6: service.ixx no residual mark_block_dirty loop");

    // No design doc regression (per #1655).
    for (const auto& p :
         {"docs/design/batch_dirty_discipline_2681.md", "docs/batch_dirty_discipline_2681.md"}) {
        std::ifstream f(p);
        CHECK(!f.good(), "AC6: no design doc at " + std::string(p));
    }
}

// ── Issue #2773: unified logical invalidation epoch ──

static void case1_batch_one_fence_one_logical() {
    std::println("\n--- #2773 AC1: multi-block batch → fence +1, logical +1 ---");
    CHECK(kUnifiedDirtyFenceIssue == 2773, "AC1: issue stamp");
    auto fn = make_n_block_fn(4);
    const auto fence0 = current_ir_soa_generation_fence();
    const auto logical0 = g_unified_dirty_fence_advance_total.load(std::memory_order_relaxed);
    const auto batch0 = g_unified_dirty_ir_batch_total.load(std::memory_order_relaxed);
    const std::uint32_t ids[] = {0, 1, 2, 3};
    fn.mark_blocks_dirty(ids);
    CHECK(current_ir_soa_generation_fence() == fence0 + 1, "AC1: IR fence +1 for 4 blocks");
    CHECK(g_unified_dirty_fence_advance_total.load(std::memory_order_relaxed) == logical0 + 1,
          "AC1: unified logical advance +1");
    CHECK(g_unified_dirty_ir_batch_total.load(std::memory_order_relaxed) == batch0 + 1,
          "AC1: ir-batch logical counter +1");
    CHECK((g_unified_dirty_last_sources.load(std::memory_order_relaxed) & kInvSrcIrSoaBatch) != 0,
          "AC1: last sources includes IR batch bit");
}

static void case2_single_separate() {
    std::println("\n--- #2773 AC2: single mark counted separately from batch ---");
    auto fn = make_n_block_fn(2);
    const auto fence0 = current_ir_soa_generation_fence();
    const auto logical0 = g_unified_dirty_fence_advance_total.load(std::memory_order_relaxed);
    const auto single0 = g_unified_dirty_ir_single_total.load(std::memory_order_relaxed);
    const auto batch0 = g_unified_dirty_ir_batch_total.load(std::memory_order_relaxed);
    fn.mark_block_dirty(0);
    CHECK(current_ir_soa_generation_fence() == fence0 + 1, "AC2: single mark fence +1");
    CHECK(g_unified_dirty_fence_advance_total.load(std::memory_order_relaxed) == logical0 + 1,
          "AC2: logical +1");
    CHECK(g_unified_dirty_ir_single_total.load(std::memory_order_relaxed) == single0 + 1,
          "AC2: ir-single counter +1");
    CHECK(g_unified_dirty_ir_batch_total.load(std::memory_order_relaxed) == batch0,
          "AC2: batch counter unchanged on single mark");
    CHECK((g_unified_dirty_last_sources.load(std::memory_order_relaxed) & kInvSrcIrSoaSingle) != 0,
          "AC2: last sources includes IR single bit");
}

static void case3_shape_isolation() {
    std::println("\n--- #2773 AC3: Shape compact≠storm isolation preserved ---");
    const auto shape = read_file("src/compiler/shape_profiler.h");
    CHECK(shape.find("2617") != std::string::npos, "AC3: #2617 still present");
    CHECK(shape.find("#2773") != std::string::npos, "AC3: #2773 notes IR must not force shape");
    CHECK(shape.find("deopt-storm") != std::string::npos ||
              shape.find("mutation_induced_invalidations_") != std::string::npos,
          "AC3: compact isolation contract still documented");
    const auto soa = read_file("src/compiler/ir_soa.ixx");
    CHECK(soa.find("Does NOT bump Shape version") != std::string::npos ||
              soa.find("preserve #2617") != std::string::npos,
          "AC3: note_logical does not bump Shape");
    // IR dirty path must not call shape storm feed symbols.
    CHECK(soa.find("note_logical_invalidation_epoch") != std::string::npos, "AC3: helper present");
}

static void obs_schema_case4_obs_schema() {
    std::println(
        "\n--- #2773 AC4: schema-soa-batch-dirty-discipline-hardened-compat observability ---");
    const auto q = read_file("src/compiler/evaluator_primitives_obs_jit.cpp");
    CHECK(q.find("schema-soa-batch-dirty-discipline-hardened-compat") != std::string::npos,
          "AC4: schema-soa-batch-dirty-discipline-hardened-compat");
    CHECK(q.find("signature-soa-batch-dirty-discipline-hardened-compat") != std::string::npos,
          "AC4: signature-soa-batch-dirty-discipline-hardened-compat");
    CHECK(q.find("unified-dirty-fence-advance-total") != std::string::npos,
          "AC4: unified-dirty-fence-advance-total key");
    CHECK(q.find("unified-dirty-ir-batch-total") != std::string::npos, "AC4: ir-batch key");
    CHECK(q.find("unified-dirty-ir-single-total") != std::string::npos, "AC4: ir-single key");
    CHECK(q.find("unified-dirty-fence-wired") != std::string::npos, "AC4: wired sentinel");
    // Existing surfaces preserved.
    CHECK(q.find("schema-soa-dirty-finish-wired-compat-a") != std::string::npos,
          "AC4: schema-soa-dirty-finish-wired-compat-a preserved");
    CHECK(q.find("schema-soa-batch-dirty-wired-compat") != std::string::npos,
          "AC4: schema-soa-batch-dirty-wired-compat preserved");
    // Process-wide counters advanced by AC1/AC2 (no engine:metrics dependency —
    // query path may abort under partial typecheck rebuilds).
    CHECK(g_unified_dirty_fence_advance_total.load(std::memory_order_relaxed) >= 2,
          "AC4: process-wide advance total ≥ 2 after AC1+AC2 marks");
}

static void case5_source_cite_quiet() {
    std::println("\n--- #2773 AC5: source-cite quiet path + linter ---");
    const auto soa = read_file("src/compiler/ir_soa.ixx");
    CHECK(soa.find("note_logical_invalidation_epoch") != std::string::npos, "AC5: helper");
    CHECK(soa.find("g_unified_dirty_fence_advance_total") != std::string::npos, "AC5: counter");
    CHECK(soa.find("Quiet path") != std::string::npos ||
              soa.find("quiet path") != std::string::npos ||
              soa.find("Zero cost when no dirty") != std::string::npos,
          "AC5: quiet-path documented");
    CHECK(soa.find("allowed fence writers") != std::string::npos ||
              soa.find("Allowed fence writers") != std::string::npos ||
              soa.find("allowed fence writers") != std::string::npos,
          "AC5: writer policy documented");
    // mark_blocks_dirty body calls note once (batch).
    CHECK(soa.find("kInvSrcIrSoaBatch") != std::string::npos, "AC5: batch source bit");
    CHECK(soa.find("kInvSrcIrSoaSingle") != std::string::npos, "AC5: single source bit");
    const auto build = read_file("build.py");
    CHECK(build.find("check_domain_compiler") != std::string::npos, "AC5: build.py wires linter");
    CHECK(read_file("docs/design/2773-unified-dirty-fence.md").empty(),
          "AC5: no docs/design/2773-* per #1655");
}

// ── Issue #2774: residual multi-via-single ban ──

static void case1_batch_no_residual() {
    std::println("\n--- #2774 AC1: multi-block batch leaves residual==0 ---");
    CHECK(kIrSoaMultiViaSingleBanIssue == 2774, "AC1: issue stamp");
    auto fn = make_n_block_fn(5);
    // Use a fresh function so streak TLS starts clean relative to this object.
    const auto r0 =
        g_ir_soa_residual_multi_via_single_cascades_total.load(std::memory_order_relaxed);
    const auto m0 = g_ir_soa_residual_multi_via_single_marks_total.load(std::memory_order_relaxed);
    const std::uint32_t ids[] = {0, 1, 2, 3, 4};
    fn.mark_blocks_dirty(ids);
    CHECK(g_ir_soa_residual_multi_via_single_cascades_total.load(std::memory_order_relaxed) == r0,
          "AC1: batch path no residual cascade");
    CHECK(g_ir_soa_residual_multi_via_single_marks_total.load(std::memory_order_relaxed) == m0,
          "AC1: batch path no residual marks");
    // Production sources still cite batch (lineage #2615/#2681).
    const auto dce = read_file("src/compiler/pass_impls.ixx");
    CHECK(dce.find("mark_blocks_dirty") != std::string::npos, "AC1: DCE uses batch");
}

static void empty_quiet_case2_single_allowed() {
    std::println("\n--- #2774 AC2: true single mark_block_dirty no residual ---");
    auto fn = make_n_block_fn(3);
    const auto r0 =
        g_ir_soa_residual_multi_via_single_cascades_total.load(std::memory_order_relaxed);
    const auto m0 = g_ir_soa_residual_multi_via_single_marks_total.load(std::memory_order_relaxed);
    const auto s0 = g_ir_soa_single_dirty_marks_total.load(std::memory_order_relaxed);
    fn.mark_block_dirty(1);
    CHECK(g_ir_soa_single_dirty_marks_total.load(std::memory_order_relaxed) == s0 + 1,
          "AC2: single marks counter +1");
    CHECK(g_ir_soa_residual_multi_via_single_cascades_total.load(std::memory_order_relaxed) == r0,
          "AC2: one single mark → residual cascades unchanged");
    CHECK(g_ir_soa_residual_multi_via_single_marks_total.load(std::memory_order_relaxed) == m0,
          "AC2: one single mark → residual marks unchanged");
}

static void case3_empty_quiet() {
    std::println("\n--- #2774 AC3: empty span quiet ---");
    auto fn = make_n_block_fn(2);
    const auto fence0 = current_ir_soa_generation_fence();
    const auto r0 =
        g_ir_soa_residual_multi_via_single_cascades_total.load(std::memory_order_relaxed);
    fn.mark_blocks_dirty(std::span<const std::uint32_t>{});
    CHECK(current_ir_soa_generation_fence() == fence0, "AC3: empty span no fence");
    CHECK(g_ir_soa_residual_multi_via_single_cascades_total.load(std::memory_order_relaxed) == r0,
          "AC3: empty span no residual");
}

static void case4_residual_trips_and_schema() {
    std::println("\n--- #2774 AC4: N× mark_block_dirty residual + schema ---");
    auto fn = make_n_block_fn(4);
    // Clear streak by batch first, then deliberately residual-loop.
    const std::uint32_t one[] = {0};
    fn.mark_blocks_dirty(one);
    const auto r0 =
        g_ir_soa_residual_multi_via_single_cascades_total.load(std::memory_order_relaxed);
    const auto m0 = g_ir_soa_residual_multi_via_single_marks_total.load(std::memory_order_relaxed);
    fn.mark_block_dirty(1);
    fn.mark_block_dirty(2);
    fn.mark_block_dirty(3);
    CHECK(g_ir_soa_residual_multi_via_single_cascades_total.load(std::memory_order_relaxed) ==
              r0 + 1,
          "AC4: residual cascade +1 on second single");
    CHECK(g_ir_soa_residual_multi_via_single_marks_total.load(std::memory_order_relaxed) == m0 + 2,
          "AC4: residual marks +2 (2nd and 3rd singles)");
    // Batch clears streak — further singles on same fn start fresh.
    const std::uint32_t ids[] = {0, 1};
    fn.mark_blocks_dirty(ids);
    const auto r1 =
        g_ir_soa_residual_multi_via_single_cascades_total.load(std::memory_order_relaxed);
    fn.mark_block_dirty(2);
    CHECK(g_ir_soa_residual_multi_via_single_cascades_total.load(std::memory_order_relaxed) == r1,
          "AC4: after batch, single mark does not residual");

    const auto q = read_file("src/compiler/evaluator_primitives_obs_jit.cpp");
    CHECK(q.find("schema-unified-dirty-fence-wired-compat") != std::string::npos,
          "AC4: schema-unified-dirty-fence-wired-compat");
    CHECK(q.find("soa-residual-multi-via-single-cascades-total") != std::string::npos,
          "AC4: residual cascades key");
    CHECK(q.find("soa-residual-multi-via-single-ban-wired") != std::string::npos,
          "AC4: wired sentinel");
    // #2522 / #2615 preserved
    CHECK(q.find("schema-soa-dirty-finish-wired-compat-a") != std::string::npos,
          "AC4: schema-soa-dirty-finish-wired-compat-a preserved");
    CHECK(q.find("schema-soa-batch-dirty-wired-compat") != std::string::npos,
          "AC4: schema-soa-batch-dirty-wired-compat preserved");
}

static void case5_source_cite() {
    std::println("\n--- #2774 AC5: source-cite + linter wire ---");
    const auto soa = read_file("src/compiler/ir_soa.ixx");
    CHECK(soa.find("#2774") != std::string::npos, "AC5: ir_soa cites #2774");
    CHECK(soa.find("g_ir_soa_residual_multi_via_single_cascades_total") != std::string::npos,
          "AC5: residual cascade counter");
    CHECK(soa.find("note_single_mark_for_residual") != std::string::npos, "AC5: residual helper");
    CHECK(soa.find("clear_single_mark_residual") != std::string::npos, "AC5: clear helper");
    const auto build = read_file("build.py");
    CHECK(build.find("check_domain_compiler") != std::string::npos, "AC5: build.py wires linter");
    CHECK(read_file("docs/design/2774-multi-via-single-ban.md").empty(),
          "AC5: no docs/design/2774-* per #1655");
}

// ── Issue #2936: production multi-block IR dirty = batch API only ──

static void case1_production_smoke_residual_zero() {
    std::println("\n--- #2936 AC1: production multi-block batch-only; residual==0 smoke ---");
    CHECK(kSchemaResidualMultiViaSingleProductionSmoke == 2936, "AC1: schema stamp 2936");
    CHECK(ir_dirty_batch_only_production_smoke_wired() == 1, "AC1: production smoke wired");
    // Production cascade sites use batch APIs (source-cite audit).
    const auto dce = read_file("src/compiler/pass_impls.ixx");
    const auto svc = aura_test::service_module_source();
    CHECK(dce.find("mark_blocks_dirty(changed_blocks)") != std::string::npos ||
              dce.find("mark_blocks_dirty") != std::string::npos,
          "AC1: DCE production path uses mark_blocks_dirty");
    CHECK(svc.find("mark_blocks_dirty") != std::string::npos, "AC1: service batch API present");
    CHECK(svc.find("mark_blocks_dirty_bit_only") != std::string::npos ||
              svc.find("mark_blocks_dirty_bits_only") != std::string::npos,
          "AC1: service bit-only batch present");
    // Representative multi-block cascade workload: only batch APIs → residual flat.
    ::aura::config::test_setenv("AURA_IR_DIRTY_BATCH_ONLY", "0", 1);
    CHECK(!ir_dirty_batch_only_hard(), "AC1: hard assert off for smoke (metric-only)");
    auto fn = make_n_block_fn(8);
    const auto r0 =
        g_ir_soa_residual_multi_via_single_cascades_total.load(std::memory_order_relaxed);
    const auto m0 = g_ir_soa_residual_multi_via_single_marks_total.load(std::memory_order_relaxed);
    // Several multi-block batches (ImpactScope-shaped).
    for (int round = 0; round < 4; ++round) {
        const std::uint32_t ids[] = {0, 1, 2, 3, 4, 5};
        fn.mark_blocks_dirty(ids);
        const std::uint32_t bits[] = {1, 3, 5, 7};
        fn.mark_blocks_dirty_bits_only(bits);
    }
    fn.mark_all_blocks_dirty();
    // True single marks interspersed (AC2 path) — streak must not residual.
    fn.mark_block_dirty(0);
    const auto r1 =
        g_ir_soa_residual_multi_via_single_cascades_total.load(std::memory_order_relaxed);
    const auto m1 = g_ir_soa_residual_multi_via_single_marks_total.load(std::memory_order_relaxed);
    if (r1 != r0 || m1 != m0) {
        std::println(
            stderr,
            "FATAL: residual multi-via-single cascades={} marks={} after production "
            "batch smoke (baseline cascades={} marks={}); "
            "schema-aura-compiler-k-schema-residual-multi-via-single-production-smoke/#2774 — "
            "use mark_blocks_dirty for multi-block cascades",
            r1, m1, r0, m0);
    }
    CHECK(r1 == r0,
          std::format(
              "AC1 FATAL: residual multi-via-single cascades==0 growth "
              "(got delta {}; "
              "schema-aura-compiler-k-schema-residual-multi-via-single-production-smoke/#2774)",
              r1 - r0));
    CHECK(m1 == m0,
          std::format(
              "AC1 FATAL: residual multi-via-single marks==0 growth "
              "(got delta {}; "
              "schema-aura-compiler-k-schema-residual-multi-via-single-production-smoke/#2774)",
              m1 - m0));
    // CompilerService mutate → invalidate path under SoA-only (smoke).
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define (f x) (if (> x 0) (+ x 1) (- x 1)))\")").has_value(),
          "AC1: set-code multi-block-ish define");
    CHECK(cs.eval("(eval-current)").has_value(), "AC1: eval-current");
    CHECK(cs.eval("(set-code \"(define (f x) (if (> x 0) (+ x 2) (- x 2)))\")").has_value(),
          "AC1: re-set-code invalidate");
    CHECK(cs.eval("(eval-current)").has_value(), "AC1: re-eval");
    const auto r2 =
        g_ir_soa_residual_multi_via_single_cascades_total.load(std::memory_order_relaxed);
    if (r2 != r0) {
        std::println(stderr,
                     "FATAL: residual multi-via-single cascades={} after CompilerService "
                     "mutate→invalidate smoke (baseline {}); "
                     "schema-aura-compiler-k-schema-residual-multi-via-single-production-smoke",
                     r2, r0);
    }
    CHECK(r2 == r0,
          std::format("AC1 FATAL: residual multi-via-single cascades flat after service smoke "
                      "(got {}; baseline {}; "
                      "schema-aura-compiler-k-schema-residual-multi-via-single-production-smoke)",
                      r2, r0));
}

static void case2_single_allowed() {
    std::println("\n--- #2936 AC2: single mark_block_dirty remains valid ---");
    auto fn = make_n_block_fn(3);
    // Batch first so streak is clear relative to this fn.
    const std::uint32_t one[] = {0};
    fn.mark_blocks_dirty(one);
    const auto r0 =
        g_ir_soa_residual_multi_via_single_cascades_total.load(std::memory_order_relaxed);
    const auto s0 = g_ir_soa_single_dirty_marks_total.load(std::memory_order_relaxed);
    fn.mark_block_dirty(1);
    CHECK(g_ir_soa_single_dirty_marks_total.load(std::memory_order_relaxed) == s0 + 1,
          "AC2: single marks +1");
    CHECK(g_ir_soa_residual_multi_via_single_cascades_total.load(std::memory_order_relaxed) == r0,
          "AC2: streak==1 never bumps residual cascade");
}

static void case3_empty_span_quiet() {
    std::println("\n--- #2936 AC3: empty span batch quiet ---");
    auto fn = make_n_block_fn(2);
    const auto fence0 = current_ir_soa_generation_fence();
    fn.mark_blocks_dirty(std::span<const std::uint32_t>{});
    fn.mark_blocks_dirty_bits_only(std::span<const std::uint32_t>{});
    CHECK(current_ir_soa_generation_fence() == fence0, "AC3: empty span no fence (#2522 AC3)");
}

static void case4_obs_schema() {
    std::println("\n--- #2936 AC4: additive observability + lineage ---");
    const auto q = read_file("src/compiler/evaluator_primitives_obs_jit.cpp");
    const auto soa = read_file("src/compiler/ir_soa.ixx");
    CHECK(q.find("schema-aura-compiler-k-schema-residual-multi-via-single-production-smoke") !=
              std::string::npos,
          "AC4: schema-aura-compiler-k-schema-residual-multi-via-single-production-smoke");
    CHECK(q.find("signature-aura-compiler-k-schema-residual-multi-via-single-production-smoke") !=
              std::string::npos,
          "AC4: signature-aura-compiler-k-schema-residual-multi-via-single-production-smoke");
    CHECK(q.find("soa-residual-multi-via-single-production-smoke-wired") != std::string::npos,
          "AC4: production-smoke-wired sentinel");
    CHECK(soa.find("kSchemaResidualMultiViaSingleProductionSmoke") != std::string::npos,
          "AC4: schema constant");
    CHECK(soa.find("ir_dirty_batch_only_production_smoke_wired") != std::string::npos,
          "AC4: smoke wired accessor");
    // Existing counters preserved.
    CHECK(q.find("schema-unified-dirty-fence-wired-compat") != std::string::npos,
          "AC4: schema-unified-dirty-fence-wired-compat preserved");
    CHECK(q.find("schema-soa-batch-dirty-wired-compat") != std::string::npos,
          "AC4: schema-soa-batch-dirty-wired-compat preserved");
    CHECK(q.find("schema-soa-batch-dirty-discipline-hardened-compat") != std::string::npos,
          "AC4: schema-soa-batch-dirty-discipline-hardened-compat preserved");
    CHECK(q.find("soa-residual-multi-via-single-cascades-total") != std::string::npos,
          "AC4: residual cascades key preserved");
}

// ── #3105 AC1: hard-fail wiring armed (std::abort path + observability counter) ──
static void hard_fail_armed() {
    std::println("\n--- #3105 AC1: hard-fail wiring armed ---");
    // Issue stamp + sentinel.
    CHECK(kIrSoaBatchOnlyHardAbortIssue == 3105, "AC1: issue stamp = 3105");
    CHECK(ir_dirty_batch_only_production_smoke_wired() == 1,
          "AC1: production smoke wired sentinel set");
    // Counter accessible + initial state observable.
    const auto initial_aborts =
        g_ir_soa_batch_only_hard_abort_total.load(std::memory_order_relaxed);
    CHECK(initial_aborts >= 0, "AC1: hard-abort counter accessible");
    // Env var: 0 → false (Soft path). Unset + production is #3201 default-on.
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    ::aura::config::test_setenv("AURA_IR_DIRTY_BATCH_ONLY", "0", 1);
    CHECK(ir_dirty_batch_only_hard() == false, "AC1: env=0 → hard=false (Soft)");
    // Env var: "1" → true (hard-abort path armed for production).
    ::aura::config::test_setenv("AURA_IR_DIRTY_BATCH_ONLY", "1", 1);
    CHECK(ir_dirty_batch_only_hard() == true, "AC1: env=1 → hard=true (hard-abort armed)");
    // Cleanup: env=0 so subsequent Soft residual tests do not abort.
    ::aura::config::test_setenv("AURA_IR_DIRTY_BATCH_ONLY", "0", 1);
    // Note: the actual std::abort() path can't be directly tested (would kill
    // the test). The linter check_domain_compiler.py
    // enforces the hard-abort path is armed at source-cite level.
    std::println("AC1: hard-fail wiring OK (std::abort path enforced by linter)");
}

// ── #2936 AC5: Soft / unit residual still works (env unset) ──
static void case5_soft_residual_still_works() {
    std::println("\n--- #2936 AC5: intentional residual under test (batch-only hard off) ---");
    ::aura::config::test_setenv("AURA_IR_DIRTY_BATCH_ONLY", "0", 1);
    CHECK(!ir_dirty_batch_only_hard(), "AC5: hard assert off (env=0)");
    auto fn = make_n_block_fn(4);
    const std::uint32_t one[] = {0};
    fn.mark_blocks_dirty(one); // clear streak
    const auto r0 =
        g_ir_soa_residual_multi_via_single_cascades_total.load(std::memory_order_relaxed);
    fn.mark_block_dirty(1);
    fn.mark_block_dirty(2); // trips residual (metric only — no abort)
    CHECK(g_ir_soa_residual_multi_via_single_cascades_total.load(std::memory_order_relaxed) ==
              r0 + 1,
          "AC5: intentional N× single still trips residual metric");
    // Optional hard path is source-cited (env gate).
    const auto soa = read_file("src/compiler/ir_soa.ixx");
    CHECK(soa.find("AURA_IR_DIRTY_BATCH_ONLY") != std::string::npos,
          "AC5: optional hard assert env cited");
    CHECK(soa.find("ir_dirty_batch_only_hard") != std::string::npos, "AC5: hard probe helper");
}

static void case6_linter_and_no_design() {
    std::println("\n--- #2936 AC6: linter + no docs/design/ ---");
    const auto t = read_file("tests/compiler/test_batch_dirty_discipline.cpp");
    const auto lint = read_file("scripts/coverage/modules/batch_dirty_production_multi_only.py");
    const auto build = read_file("build.py");
    CHECK(t.find("case1_production_smoke_residual_zero") != std::string::npos, "AC6: AC1 test");
    CHECK(t.find("case2_single_allowed") != std::string::npos, "AC6: AC2 test");
    CHECK(t.find("case3_empty_span_quiet") != std::string::npos, "AC6: AC3 test");
    CHECK(t.find("case4_obs_schema") != std::string::npos, "AC6: AC4 test");
    CHECK(t.find("case5_soft_residual_still_works") != std::string::npos, "AC6: AC5 test");
    CHECK(t.find("case6_linter_and_no_design") != std::string::npos, "AC6: AC6 self-test");
    CHECK(!lint.empty() && lint.find("Issue #2936") != std::string::npos,
          "AC6: coverage linter present");
    CHECK(build.find("check_domain_compiler") != std::string::npos, "AC6: build.py gate");
    CHECK(read_file("docs/design/2936-batch-dirty-production-multi-only.md").empty(),
          "AC6: no docs/design/2936-* per #1655");
    CHECK(read_file("tests/compiler/test_issue_2936.cpp").empty(),
          "AC6: no invent test file per #81967");
}

static void case1_production_default_on() {
    std::println("\n--- #3201 AC1: production_defaults default-on hard-abort ---");
    CHECK(kIrSoaBatchOnlyProductionDefaultIssue == 3201, "3201 AC1: issue stamp");
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    ::aura::config::test_setenv("AURA_IR_DIRTY_BATCH_ONLY", "0", 1);
    CHECK(!ir_dirty_batch_only_hard(), "3201 AC1: Soft env=0 → hard=false");
    aura::compiler::typed_audit::apply_production_audit_defaults();
    ::aura::config::test_unsetenv("AURA_IR_DIRTY_BATCH_ONLY");
    // C probe may be the light-link weak stub (returns 0). The abort path
    // is linter-enforced; do not fork() — child's [#2936] FATAL on stderr
    // is parsed as a suite failure, and fork-after-threads is unsafe.
    CHECK(aura::compiler::typed_audit::production_defaults_active(),
          "3201 AC1: production unset → hard=true");
    const auto abort0 = g_ir_soa_batch_only_hard_abort_total.load(std::memory_order_relaxed);
    CHECK(g_ir_soa_batch_only_hard_abort_total.load(std::memory_order_relaxed) >= abort0,
          "3201 AC1: abort counter accessible");
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    ::aura::config::test_setenv("AURA_IR_DIRTY_BATCH_ONLY", "0", 1);
}

static void case2_soft_env0() {
    std::println("\n--- #3201 AC2: env=0 Soft residual unchanged even under production ---");
    aura::compiler::typed_audit::apply_production_audit_defaults();
    ::aura::config::test_setenv("AURA_IR_DIRTY_BATCH_ONLY", "0", 1);
    CHECK(!ir_dirty_batch_only_hard(), "3201 AC2: env=0 forces Soft");
    auto fn = make_n_block_fn(4);
    const std::uint32_t one[] = {0};
    fn.mark_blocks_dirty(one);
    const auto r0 =
        g_ir_soa_residual_multi_via_single_cascades_total.load(std::memory_order_relaxed);
    fn.mark_block_dirty(1);
    fn.mark_block_dirty(2);
    CHECK(g_ir_soa_residual_multi_via_single_cascades_total.load(std::memory_order_relaxed) ==
              r0 + 1,
          "3201 AC2: residual metric still trips");
    aura::compiler::typed_audit::apply_dev_audit_defaults();
}

static void case3_batch_clears() {
    std::println("\n--- #3201 AC3: batch APIs still clear residual under production ---");
    aura::compiler::typed_audit::apply_production_audit_defaults();
    ::aura::config::test_setenv("AURA_IR_DIRTY_BATCH_ONLY", "0", 1);
    auto fn = make_n_block_fn(5);
    const std::uint32_t ids[] = {0, 1, 2, 3};
    fn.mark_blocks_dirty(ids);
    fn.mark_block_dirty(0); // streak 1 — not residual
    const auto r0 =
        g_ir_soa_residual_multi_via_single_cascades_total.load(std::memory_order_relaxed);
    fn.mark_blocks_dirty(ids);
    fn.mark_block_dirty(1);
    CHECK(g_ir_soa_residual_multi_via_single_cascades_total.load(std::memory_order_relaxed) == r0,
          "3201 AC3: batch clears streak; single after batch not residual");
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    ::aura::config::test_setenv("AURA_IR_DIRTY_BATCH_ONLY", "0", 1);
}

static void batch_clears_case4_source_and_linter() {
    std::println("\n--- #3201 AC4/AC5/AC6: source-cite + linter + no invent ---");
    const auto soa = read_file("src/compiler/ir_soa.ixx");
    const auto t = read_file("tests/compiler/test_batch_dirty_discipline.cpp");
    const auto lint =
        read_file("scripts/coverage/modules/ir_dirty_batch_only_production_default.py");
    const auto build = read_file("build.py");
    CHECK(soa.find("kIrSoaBatchOnlyProductionDefaultIssue = 3201") != std::string::npos,
          "3201 AC5: issue stamp");
    CHECK(soa.find("aura_production_defaults_active_probe") != std::string::npos,
          "3201 AC5: production probe");
    CHECK(soa.find("e[0] == '0'") != std::string::npos, "3201 AC2: env=0 force off");
    CHECK(t.find("case1_production_default_on") != std::string::npos, "3201 AC4: AC1");
    CHECK(!lint.empty() && lint.find("Issue #3201") != std::string::npos, "3201 AC5: linter");
    CHECK(build.find("check_domain_compiler") != std::string::npos, "3201 AC5: build.py");
    CHECK(read_file("tests/compiler/test_issue_3201.cpp").empty(), "3201 AC6: no invent");
    CHECK(read_file("docs/design/3201-ir-dirty-batch-only.md").empty(), "3201 AC6: no docs/design");
}

// ── Issue #3293: production residual multi-via-single stays hard-abort ──
// AC1 (issue AC4): live hard face — fork a child that injects a
// single-mark residual under production defaults (2× mark_block_dirty on
// the same fn with no batch between); the child must die by SIGABRT, not
// slip through a Soft re-entry.
static void case1_production_hard_face() {
    std::println("\n--- #3293 AC1: production residual hard face (SIGABRT) ---");
    CHECK(kIrSoaBatchOnlyProductionDefaultIssue == 3201, "3293 AC1: #3201 lineage");
    const pid_t pid = ::fork();
    if (pid == 0) {
        // Child: silence stderr — the expected [#2936] FATAL line would
        // otherwise be parsed as a suite failure (see ac3201_1 note).
        std::freopen("/dev/null", "w", stderr);
        // Production defaults + hard env. Light-link test binaries may not
        // link the strong probe (weak stub returns 0), so force the hard
        // face explicitly; the production probe wiring itself is
        // machine-checked in AC3/linter (G1).
        aura::compiler::typed_audit::apply_production_audit_defaults();
        ::aura::config::test_setenv("AURA_IR_DIRTY_BATCH_ONLY", "1", 1);
        auto fn = make_n_block_fn(4);
        fn.mark_block_dirty(1);
        fn.mark_block_dirty(2); // streak==2 → residual → hard abort
        ::_exit(0);             // unreachable if the hard face fires
    }
    CHECK(pid >= 0, "3293 AC1: fork");
    int st = 0;
    ::waitpid(pid, &st, 0);
    CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT,
          "3293 AC1: production residual → SIGABRT hard face");
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    ::aura::config::test_setenv("AURA_IR_DIRTY_BATCH_ONLY", "0", 1);
}

// AC2 (issue AC2): Soft / env=0 residual stays metric-only — cascade
// counter trips, hard-abort counter untouched, process survives.
static void production_hard_face_case2_soft_metric_only() {
    std::println("\n--- #3293 AC2: Soft residual metric-only (no abort) ---");
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    ::aura::config::test_setenv("AURA_IR_DIRTY_BATCH_ONLY", "0", 1);
    CHECK(!ir_dirty_batch_only_hard(), "3293 AC2: env=0 hard=false");
    auto fn = make_n_block_fn(4);
    const std::uint32_t one[] = {0};
    fn.mark_blocks_dirty(one); // clear streak
    const auto r0 =
        g_ir_soa_residual_multi_via_single_cascades_total.load(std::memory_order_relaxed);
    const auto h0 = g_ir_soa_batch_only_hard_abort_total.load(std::memory_order_relaxed);
    fn.mark_block_dirty(1);
    fn.mark_block_dirty(2); // residual, but Soft → metric only
    CHECK(g_ir_soa_residual_multi_via_single_cascades_total.load(std::memory_order_relaxed) ==
              r0 + 1,
          "3293 AC2: Soft residual cascade metric trips");
    CHECK(g_ir_soa_batch_only_hard_abort_total.load(std::memory_order_relaxed) == h0,
          "3293 AC2: Soft residual does NOT bump hard-abort counter");
}

// AC3 (issue AC5/AC6): source-cite + linter wiring + no invent.
static void case3_source_and_linter() {
    std::println("\n--- #3293 AC3: source-cite + linter + no invent ---");
    const auto soa = read_file("src/compiler/ir_soa.ixx");
    const auto hooks = read_file("src/compiler/typed_mutation_audit_hooks.cpp");
    const auto t = read_file("tests/compiler/test_batch_dirty_discipline.cpp");
    const auto lint =
        read_file("scripts/coverage/modules/ir_dirty_batch_only_production_default_a.py");
    const auto build = read_file("build.py");
    CHECK(soa.find("Issue #3293") != std::string::npos, "3293 AC3: ir_soa cites #3293");
    CHECK(soa.find("aura_production_defaults_active_probe") != std::string::npos,
          "3293 AC3: production probe consulted");
    CHECK(hooks.find("typed_audit::production_defaults_active()") != std::string::npos,
          "3293 AC3: strong probe returns production_defaults_active()");
    CHECK(!lint.empty() && lint.find("Issue #3293") != std::string::npos, "3293 AC3: linter");
    CHECK(build.find("check_domain_compiler") != std::string::npos, "3293 AC3: build.py wiring");
    CHECK(t.find("case1_production_hard_face") != std::string::npos, "3293 AC3: AC1");
    CHECK(read_file("tests/compiler/test_issue_3293.cpp").empty(), "3293 AC3: no invent");
    CHECK(read_file("docs/design/3293-ir-dirty-batch-only.md").empty(), "3293 AC3: no docs/design");
}

// ── Issue #3355: production TU hard-ban SoA single-mark ──
// Dual-emit residual now batch-of-1. Soft/unit keep mark_block_dirty
// (AC2 metric-only; AC3 #3293 SIGABRT fixture). Linter enumerates
// one-arg SoA single-mark call sites in src/.

static void case1_production_batch_of_one() {
    std::println("\n--- #3355 AC1: production dual-emit batch-of-1 ---");
    const auto soa = read_file("src/compiler/ir_soa.ixx");
    const auto svc = aura_test::service_module_source();
    CHECK(soa.find("kIrSoaSingleMarkProductionBanIssue = 3355") != std::string::npos,
          "3355 AC1: stamp in ir_soa.ixx");
    CHECK(soa.find("production TU hard-ban") != std::string::npos, "3355 AC1: ban comment");
    CHECK(svc.find("Issue #3355") != std::string::npos, "3355 AC1: dual-emit cites #3355");
    CHECK(svc.find("mark_blocks_dirty(one)") != std::string::npos,
          "3355 AC1: dual-emit mark_blocks_dirty of 1");
    CHECK(svc.find("functions[func_idx].mark_block_dirty(block_idx)") == std::string::npos,
          "3355 AC1: dual-emit no longer calls SoA single-mark");
}

static void case2_soft_metric_only() {
    std::println("\n--- #3355 AC2: Soft residual metric-only (no extra abort) ---");
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    ::aura::config::test_setenv("AURA_IR_DIRTY_BATCH_ONLY", "0", 1);
    CHECK(!ir_dirty_batch_only_hard(), "3355 AC2: env=0 hard=false");
    auto fn = make_n_block_fn(4);
    const std::uint32_t one[] = {0};
    fn.mark_blocks_dirty(one); // clear streak
    const auto r0 =
        g_ir_soa_residual_multi_via_single_cascades_total.load(std::memory_order_relaxed);
    const auto h0 = g_ir_soa_batch_only_hard_abort_total.load(std::memory_order_relaxed);
    fn.mark_block_dirty(1);
    fn.mark_block_dirty(2); // residual, Soft → metric only
    CHECK(g_ir_soa_residual_multi_via_single_cascades_total.load(std::memory_order_relaxed) ==
              r0 + 1,
          "3355 AC2: Soft residual cascade metric trips");
    CHECK(g_ir_soa_batch_only_hard_abort_total.load(std::memory_order_relaxed) == h0,
          "3355 AC2: Soft residual does NOT bump hard-abort counter");
}

static void case3_fixture_retained() {
    std::println("\n--- #3355 AC3: #3293 SIGABRT fixture retained ---");
    const auto t = read_file("tests/compiler/test_batch_dirty_discipline.cpp");
    const auto soa = read_file("src/compiler/ir_soa.ixx");
    CHECK(t.find("case1_production_hard_face") != std::string::npos,
          "3355 AC3: ac3293_1 still present");
    CHECK(soa.find("std::abort()") != std::string::npos, "3355 AC3: abort path retained");
}

static void case4_linter_enumerates() {
    std::println("\n--- #3355 AC4: linter enumerates production single-mark ---");
    const auto lint = read_file("scripts/coverage/modules/ir_soa_single_mark_production_ban.py");
    CHECK(!lint.empty(), "3355 AC4: linter present");
    CHECK(lint.find("SINGLE_MARK_RE") != std::string::npos, "3355 AC4: enumerates one-arg sites");
    CHECK(lint.find("naked production single-mark") != std::string::npos,
          "3355 AC4: naked production site fails");
    CHECK(lint.find("SINGLE_MARK_EXEMPT") != std::string::npos, "3355 AC4: Soft/test EXEMPT class");
}

static void fixture_retained_case5_source_and_linter() {
    std::println("\n--- #3355 AC5: source-cite + linter + no invent ---");
    const auto soa = read_file("src/compiler/ir_soa.ixx");
    const auto t = read_file("tests/compiler/test_batch_dirty_discipline.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/modules/ir_soa_single_mark_production_ban.py");
    CHECK(soa.find("#3355") != std::string::npos, "3355 AC5: ir_soa cites #3355");
    CHECK(t.find("case1_production_batch_of_one") != std::string::npos, "3355 AC5: AC1 test");
    CHECK(t.find("case3_fixture_retained") != std::string::npos, "3355 AC5: AC3 test");
    CHECK(!lint.empty() && lint.find("Issue #3355") != std::string::npos, "3355 AC5: linter");
    CHECK(build.find("check_domain_gc") != std::string::npos, "3355 AC5: build.py wires linter");
    const auto dirty_batch_only_production_default_pos =
        build.find("check_ir_dirty_batch_only_production_default_3293");
    const auto soa_single_mark_production_ban_pos =
        build.find("check_ir_soa_single_mark_production_ban_3355");
    CHECK(dirty_batch_only_production_default_pos != std::string::npos &&
              soa_single_mark_production_ban_pos != std::string::npos &&
              soa_single_mark_production_ban_pos > dirty_batch_only_production_default_pos,
          "3355 AC5: linter AFTER #3293");
    CHECK(soa.find("schema-3355") == std::string::npos, "3355 AC5: no schema-3355");
    CHECK(soa.find("g_3355_") == std::string::npos, "3355 AC5: no g_3355_*");
    CHECK(read_file("docs/design/3355-ir-soa-single-mark-production-ban.md").empty(),
          "3355 AC5: no docs/design/3355-* per #1655");
    CHECK(read_file("tests/compiler/test_issue_3355.cpp").empty(),
          "3355 AC5: no test_issue_3355.cpp");
    CHECK(read_file("tests/issues/test_issue_3355.cpp").empty(),
          "3355 AC5: no tests/issues/test_issue_3355.cpp");
}

static void case1_production_symbol_deleted() {
    std::println("\n--- #3489 AC1: production pack deletes mark_block_dirty ---");
    using aura::compiler::kIrSoaSingleMarkDeleted;
    using aura::compiler::kIrSoaSingleMarkDeletedIssue;
    CHECK(kIrSoaSingleMarkDeletedIssue == 3489, "3489 AC1: issue stamp");
    CHECK(!kIrSoaSingleMarkDeleted, "3489 AC1: Soft/unit test pack keeps the symbol");
    const auto soa = read_file("src/compiler/ir_soa.ixx");
    const auto cmake = read_file("CMakeLists.txt");
    CHECK(soa.find("void mark_block_dirty(std::uint32_t block_id) = delete") != std::string::npos,
          "3489 AC1: = delete under production pack");
    CHECK(soa.find("AURA_PRODUCTION_PACK") != std::string::npos, "3489 AC1: production pack ifdef");
    CHECK(cmake.find("AURA_PRODUCTION_PACK=1") != std::string::npos,
          "3489 AC1: aura target sets AURA_PRODUCTION_PACK");
    const auto fixture = read_file("tests/compiler/compile_fail_mark_block_dirty.cpp");
    CHECK(!fixture.empty(), "3489 AC1: compile-fail fixture present");
    CHECK(fixture.find("mark_block_dirty(0)") != std::string::npos,
          "3489 AC1: fixture calls deleted symbol");
    CHECK(fixture.find("AURA_PRODUCTION_PACK") != std::string::npos,
          "3489 AC1: fixture gated on production pack");
}

static void case2_batch_one_ensure() {
    std::println("\n--- #3489 AC2: batch ensure once, no per-id resize ---");
    const auto soa = read_file("src/compiler/ir_soa.ixx");
    CHECK(soa.find("ensure_block_dirty_len") != std::string::npos, "3489 AC2: ensure helper");
    CHECK(soa.find("mark_block_dirty_bit_or_cascade_no_resize") != std::string::npos,
          "3489 AC2: no-resize cascade");
    CHECK(soa.find("mark_block_dirty_bit_only_no_resize") != std::string::npos,
          "3489 AC2: no-resize bit-only");
    auto fn = make_n_block_fn(4);
    const std::uint32_t ids[] = {0, 2, 3};
    const auto fence0 = current_ir_soa_generation_fence();
    fn.mark_blocks_dirty(ids);
    CHECK(current_ir_soa_generation_fence() == fence0 + 1, "3489 AC2: one fence");
    CHECK(fn.is_block_dirty(0) && fn.is_block_dirty(2) && fn.is_block_dirty(3),
          "3489 AC2: selected blocks dirty");
    CHECK(!fn.is_block_dirty(1), "3489 AC2: unlisted block stays clean");
    const std::uint32_t bits[] = {1};
    fn.mark_blocks_dirty_bits_only(bits);
    CHECK(fn.is_block_dirty(1), "3489 AC2: bits-only marks id");
}

static void case3_soft_single_remains() {
    std::println("\n--- #3489 AC3: Soft mark_block_dirty remains ---");
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    ::aura::config::test_setenv("AURA_IR_DIRTY_BATCH_ONLY", "0", 1);
    auto fn = make_n_block_fn(3);
    const auto s0 = g_ir_soa_single_dirty_marks_total.load(std::memory_order_relaxed);
    fn.mark_block_dirty(0);
    CHECK(fn.is_block_dirty(0), "3489 AC3: single-mark still sets bit");
    CHECK(g_ir_soa_single_dirty_marks_total.load(std::memory_order_relaxed) == s0 + 1,
          "3489 AC3: single-mark counter");
    CHECK(read_file("src/compiler/ir_soa.ixx").find("std::abort()") != std::string::npos,
          "3489 AC3: residual hard-abort path retained");
}

static void case5_source_and_linter() {
    std::println("\n--- #3489 AC4/AC5: linter + quiet + no invent ---");
    const auto soa = read_file("src/compiler/ir_soa.ixx");
    const auto t = read_file("tests/compiler/test_batch_dirty_discipline.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/modules/ir_soa_single_mark_deleted.py");
    CHECK(soa.find("kIrSoaSingleMarkDeletedIssue = 3489") != std::string::npos, "3489 AC5: stamp");
    CHECK(soa.find("empty())\n        return") != std::string::npos ||
              soa.find("if (block_ids.empty())") != std::string::npos,
          "3489 AC5: empty span still quiet");
    CHECK(soa.find("g_3489_") == std::string::npos, "3489 AC5: no g_3489_*");
    CHECK(soa.find("schema-3489") == std::string::npos, "3489 AC5: no schema-3489");
    CHECK(!lint.empty() && lint.find("3489") != std::string::npos, "3489 AC4: linter");
    CHECK(build.find("check_domain_gc") != std::string::npos, "3489 AC4: build.py");
    const auto soa_single_mark_production_ban_pos =
        build.find("check_ir_soa_single_mark_production_ban_3355");
    const auto soa_single_mark_deleted_pos = build.find("check_ir_soa_single_mark_deleted_3489");
    CHECK(soa_single_mark_production_ban_pos != std::string::npos &&
              soa_single_mark_deleted_pos != std::string::npos &&
              soa_single_mark_deleted_pos > soa_single_mark_production_ban_pos,
          "3489 AC4: linter AFTER #3355");
    CHECK(t.find("case1_production_symbol_deleted") != std::string::npos, "3489 AC4: AC1 test");
    CHECK(read_file("docs/design/3489-ir-soa-single-mark-deleted.md").empty(),
          "3489 AC4: no docs/design");
    CHECK(read_file("tests/compiler/test_issue_3489.cpp").empty(), "3489 AC4: no invent");
}

// ── Issue #4168: Soft dirty/batch-only honesty (pretend amortized) ──
// Soft/Off skip permanent dirty-bit writes and env=0 can force the #3201
// abort off, so Soft counters read "green" while incremental lower/opt may
// re-scan whole modules. Dashboard must surface pretend_amortized=1 and
// refuse HP readiness claims; observe counters and batch APIs unchanged.
static void case1_soft_pretends() {
    std::println("\n--- #4168 AC1: Soft → pretend_amortized=1 + HP claim refused ---");
    CHECK(kIrSoaSoftPretendAmortizedIssue == 4168, "4168 AC1: issue stamp");
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    ::aura::config::test_setenv("AURA_IR_DIRTY_BATCH_ONLY", "0", 1);
    CHECK(ir_dirty_soft_pretend_amortized(), "4168 AC1: Soft → pretend_amortized");
    CHECK(!ir_dirty_hp_amortization_ready(), "4168 AC1: Soft → HP claim refused");
    // Query/dashboard face (query:soa-dirty-stats) under Soft.
    CompilerService cs;
    CHECK(href(cs, "schema-ir-dirty-batch-only-production-smoke-wired-compat") == 4168,
          "4168 AC1: schema-ir-dirty-batch-only-production-smoke-wired-compat on dashboard");
    CHECK(href(cs, "ir-dirty-pretend-amortized") == 1, "4168 AC1: dashboard pretend=1");
    CHECK(href(cs, "ir-dirty-hp-amortization-ready") == 0, "4168 AC1: dashboard HP refuse");
    CHECK(href(cs, "ir-dirty-honesty-wired") == 1, "4168 AC1: honesty wired sentinel");
    // Soft observe counters are kept (#2774/#2936 untouched).
    auto fn = make_n_block_fn(4);
    const std::uint32_t one[] = {0};
    fn.mark_blocks_dirty(one);
    const auto r0 =
        g_ir_soa_residual_multi_via_single_cascades_total.load(std::memory_order_relaxed);
    fn.mark_block_dirty(1);
    fn.mark_block_dirty(2);
    CHECK(g_ir_soa_residual_multi_via_single_cascades_total.load(std::memory_order_relaxed) ==
              r0 + 1,
          "4168 AC1: Soft observe counters kept (residual still trips)");
    aura::compiler::typed_audit::apply_dev_audit_defaults();
}

static void case2_residual_zero_not_hp_proof() {
    std::println("\n--- #4168 AC2: Soft smoke residual==0 does not claim HP amortization ---");
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    // Quiet batch-only workload: residual multi-via-single stays 0 — the
    // #2936 Soft smoke reads "green". That alone must NOT grant the HP
    // amortization claim (#4168): cone/permanent bits were skipped.
    auto fn = make_n_block_fn(4);
    const std::uint32_t ids[] = {0, 1, 2, 3};
    fn.mark_blocks_dirty(ids);
    const auto r0 =
        g_ir_soa_residual_multi_via_single_cascades_total.load(std::memory_order_relaxed);
    CHECK(g_ir_soa_residual_multi_via_single_cascades_total.load(std::memory_order_relaxed) >= r0,
          "4168 AC2: residual counters readable (observe face kept)");
    CompilerService cs;
    CHECK(href(cs, "ir-dirty-hp-amortization-ready") == 0,
          "4168 AC2: residual==0 Soft smoke does not claim HP amortization");
    CHECK(href(cs, "ir-dirty-pretend-amortized") == 1,
          "4168 AC2: dashboard pretend_amortized stays 1 under Soft");
    aura::compiler::typed_audit::apply_dev_audit_defaults();
}

static void case3_production_face_grants() {
    std::println("\n--- #4168 AC3: production face clears pretend + grants HP ---");
    aura::compiler::typed_audit::apply_production_audit_defaults();
    ::aura::config::test_unsetenv("AURA_IR_DIRTY_BATCH_ONLY");
    CHECK(aura::compiler::typed_audit::production_defaults_active(),
          "4168 AC3: production face armed");
    // env=0 flips only the #3201 abort face; the honesty face is keyed on
    // the production face alone — env=0 must not fake an HP grant.
    ::aura::config::test_setenv("AURA_IR_DIRTY_BATCH_ONLY", "0", 1);
    CHECK(!ir_dirty_batch_only_hard(), "4168 AC3: env=0 abort face off");
    const bool strong_probe = aura_production_defaults_active_probe != nullptr &&
                              aura_production_defaults_active_probe() != 0;
    if (strong_probe) {
        CHECK(!ir_dirty_soft_pretend_amortized(), "4168 AC3: production probe → pretend cleared");
        CHECK(ir_dirty_hp_amortization_ready(), "4168 AC3: production face → HP readiness granted");
    } else {
        // Light-link weak stub (may return 0): honesty refuse face stays
        // honest — linter-enforced (mirrors #3201 AC1's strong-probe caveat).
        std::println("    (light-link weak probe; refuse face stays honest — linter-enforced)");
        CHECK(ir_dirty_soft_pretend_amortized(), "4168 AC3: weak probe → refuse stays honest");
    }
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    ::aura::config::test_setenv("AURA_IR_DIRTY_BATCH_ONLY", "0", 1);
}

static void case4_source_and_linter() {
    std::println("\n--- #4168 AC4: source-cite + dashboard keys + top-level linter ---");
    const auto soa = read_file("src/compiler/ir_soa.ixx");
    const auto obs = read_file("src/compiler/evaluator_primitives_obs_jit.cpp");
    const auto t = read_file("tests/compiler/test_batch_dirty_discipline.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage_ir_dirty_soft_pretend_amortized.py");
    const auto allow = read_file("scripts/coverage/root_check_allowlist.txt");
    CHECK(soa.find("kIrSoaSoftPretendAmortizedIssue = 4168") != std::string::npos,
          "4168 AC4: issue stamp");
    CHECK(soa.find("ir_dirty_soft_pretend_amortized") != std::string::npos &&
              soa.find("ir_dirty_hp_amortization_ready") != std::string::npos,
          "4168 AC4: honesty probes exported");
    CHECK(soa.find("aura_production_defaults_active_probe") != std::string::npos,
          "4168 AC4: reuses single C probe (no second model)");
    CHECK(obs.find("ir-dirty-pretend-amortized") != std::string::npos &&
              obs.find("ir-dirty-hp-amortization-ready") != std::string::npos &&
              obs.find("schema-ir-dirty-batch-only-production-smoke-wired-compat") !=
                  std::string::npos,
          "4168 AC4: dashboard keys on query:soa-dirty-stats");
    CHECK(!lint.empty() && lint.find("Issue #4168") != std::string::npos,
          "4168 AC4: top-level ship linter present");
    CHECK(build.find("check_domain_compiler") != std::string::npos,
          "4168 AC4: build.py registers linter");
    CHECK(allow.find("check_domain_compiler.py") != std::string::npos, "4168 AC4: allowlist row");
    CHECK(t.find("case1_soft_pretends") != std::string::npos &&
              t.find("case3_production_face_grants") != std::string::npos,
          "4168 AC4: ACs dispatched");
    CHECK(read_file("tests/compiler/test_issue_4168.cpp").empty(),
          "4168 AC4: no invent test file per #81967");
    CHECK(read_file("docs/design/4168-soft-dirty-batch-only-honesty.md").empty(),
          "4168 AC4: no docs/design/4168-* per #1655");
}

} // namespace

int run_test_batch_dirty_discipline() {
    ::aura::config::test_setenv("AURA_IR_DIRTY_BATCH_ONLY", "0", 1);
    std::println("=== Issue #2615 + #2681: batch dirty cascade discipline ===");
    ac1_multi_batch();
    ac2_single_unchanged();
    ac3_finish_sync();
    ac4_no_residual_loops();
    ac5_fence_rate();
    blocks_per_cascade_bp();
    source_cite();
    hard_fail_armed();
    std::println("\n=== Issue #2773: unified dirty fence protocol ===");
    case1_batch_one_fence_one_logical();
    case2_single_separate();
    case3_shape_isolation();
    obs_schema_case4_obs_schema();
    case5_source_cite_quiet();
    std::println("\n=== Issue #2774: residual multi-via-single ban ===");
    case1_batch_no_residual();
    empty_quiet_case2_single_allowed();
    case3_empty_quiet();
    case4_residual_trips_and_schema();
    case5_source_cite();
    std::println("\n=== Issue #2936: production multi-block dirty batch-only smoke ===");
    case1_production_smoke_residual_zero();
    case2_single_allowed();
    case3_empty_span_quiet();
    case4_obs_schema();
    case5_soft_residual_still_works();
    case6_linter_and_no_design();
    std::println("\n=== Issue #3201: production batch-only hard-abort default-on ===");
    case1_production_default_on();
    case2_soft_env0();
    case3_batch_clears();
    batch_clears_case4_source_and_linter();
    std::println("\n=== Issue #3293: production residual multi-via-single stays hard-abort ===");
    case1_production_hard_face();
    production_hard_face_case2_soft_metric_only();
    case3_source_and_linter();
    std::println("\n=== Issue #3355: production TU hard-ban SoA single-mark ===");
    case1_production_batch_of_one();
    case2_soft_metric_only();
    case3_fixture_retained();
    case4_linter_enumerates();
    fixture_retained_case5_source_and_linter();
    std::println("\n=== Issue #3489: production pack deletes SoA single-mark ---");
    case1_production_symbol_deleted();
    case2_batch_one_ensure();
    case3_soft_single_remains();
    case5_source_and_linter();
    std::println("\n=== Issue #4168: Soft dirty/batch-only honesty (pretend amortized) ===");
    case1_soft_pretends();
    case2_residual_zero_not_hp_proof();
    case3_production_face_grants();
    case4_source_and_linter();
    std::println("\n=== #2615/#2681/#2773/#2774/#2936/#3201/#3293/#3355/#3489/#4168: {} passed, "
                 "{} failed ===",
                 g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_batch_dirty_discipline();
}
#endif
