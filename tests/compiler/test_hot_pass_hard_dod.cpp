// @category: unit
// @reason: Issue #2434 — Harden PureWrapPass + HotPassDodCompliant for all
//          production pipeline stages; eliminate soft unmarked Legacy skips.
//          Issue #3042 — drop residual std::function dirty predicates from
//          PureWrap production stages (column-view / fn-pointer preds).
//          Issue #3234 — Tarjan compute_sccs local recursive struct (zero
//          type-erasure on the pass surface).
//
//   AC1: All production pack stages HotPassDodCompliant (or explicit Legacy)
//   AC2: Production pack note_pass_soa_enforcement → concept_rejection delta 0
//   AC3: Pure Wrap stages still advance pure_wrap_total
//   AC4: static_assert pack holds; dirty short-circuit intact
//   AC5: schema-pass-pipeline-concept-rejection-total-compat + source-cite + inventory
//   #3042 AC1–AC5: no std::function dirty members/setters; inlineable preds;
//                  dod + short-circuit +
//                  schema-pass-pipeline-production-pack-inventory-wired-compat +
//                  concept_rejection==0
//   #3234 AC1–AC4: grep-clean pass_impls; InlinePass still runs; same Tarjan
//                  body; source-cite / no invent
//   #3870 AC1–AC4: production purity declared, not inferred — DirtyAware alone
//                  rejected from the fold; explicit kPureWrap admits; Soft
//                  run_pipeline unchanged; source-cite + linter wired

#include "test_harness.hpp"
#include "../support/service_module_source.hh"

#include <cstdint>
#include <fstream>
#include <print>
#include <string>
#include <type_traits>
#include <vector>

import std;
import aura.compiler.pass_manager;
import aura.compiler.service;
import aura.compiler.value;
import aura.compiler.ir;

namespace {

using aura::compiler::ArityWrap;
using aura::compiler::BlockDirtyPred;
using aura::compiler::check_pipeline_dod_compliance;
using aura::compiler::CompilerService;
using aura::compiler::ComputeKindWrap;
using aura::compiler::ConstantFoldingWrap;
using aura::compiler::DCEPass;
using aura::compiler::DeadCoercionEliminationPass;
using aura::compiler::DefineDirtyMaskView;
using aura::compiler::HotPassDodCompliant;
using aura::compiler::InlinePass;
using aura::compiler::InstructionDirtyPred;
using aura::compiler::kPassPurityGateIssue;
using aura::compiler::kPassSccNoStdFunctionIssue;
using aura::compiler::kProductionDirtySoaNoPredIssue;
using aura::compiler::kPureWrapNoStdFunctionDirtyIssue;
using aura::compiler::LinearOwnershipPass;
using aura::compiler::MonomorphizePass;
using aura::compiler::note_pass_soa_enforcement;
using aura::compiler::ProductionPipelinePass;
using aura::compiler::PureWrapPass;
using aura::compiler::run_incremental_dirty_pipeline;
using aura::compiler::run_pipeline;
using aura::compiler::run_production_pipeline;
using aura::compiler::ShapeWrap;
using aura::compiler::SoAViewAwarePass;
using aura::compiler::TCOPass;
using aura::compiler::TypePropagationPass;
using aura::compiler::TypeSpecializationWrap;
using aura::compiler::types::as_int;
using aura::compiler::types::is_int;
using aura::ir::IRModule;
using aura::ir::IROpcode;
using aura::test::g_failed;
using aura::test::g_passed;

static std::int64_t href(CompilerService& cs, std::string_view q, std::string_view key) {
    auto r = cs.eval(std::format("(hash-ref (engine:metrics \"{}\") \"{}\")", q, key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

static IRModule make_mod(std::size_t n_blocks) {
    IRModule mod;
    aura::ir::IRFunction fn;
    fn.name = "f2434";
    fn.local_count = 4;
    for (std::size_t i = 0; i < n_blocks; ++i) {
        aura::ir::BasicBlock b;
        b.id = static_cast<std::uint32_t>(i);
        b.instructions.push_back(aura::ir::IRInstruction{
            .opcode = IROpcode::ConstI64,
            .operands = {0, static_cast<std::uint32_t>(i + 1), 0, 0},
        });
        b.instructions.push_back(aura::ir::IRInstruction{
            .opcode = IROpcode::Add,
            .operands = {1, 0, 0, 0},
        });
        fn.blocks.push_back(std::move(b));
    }
    mod.functions.push_back(std::move(fn));
    return mod;
}

} // namespace

// Issue #3870: the residual admit shape — DirtyAware + SoA, no purity
// declaration — and its explicitly marked twin. Namespace scope: local
// classes cannot carry static data members (kPureWrap).
struct DirtyAwareNoMarkerStub {
    void run(aura::ir::IRModule&) {}
    bool has_error() const { return false; }
    std::string_view name() const { return "dirty-no-marker"; }
    bool uses_soa_view() const { return true; }
    bool is_block_dirty(std::uint32_t) const { return true; }
};

struct MarkedPureWrapStub {
    void run(aura::ir::IRModule&) {}
    bool has_error() const { return false; }
    std::string_view name() const { return "marked-pure-wrap"; }
    bool uses_soa_view() const { return true; }
    bool is_block_dirty(std::uint32_t) const { return true; }
    static constexpr bool kPureWrap = true;
};

struct SoftImpurePass {
    void run(aura::ir::IRModule&) {}
    bool has_error() const { return false; }
};

int run_test_hot_pass_hard_dod() {
    std::println("=== Issue #2434: hard HotPassDodCompliant for all production stages ===");

    // ── AC1: pack stages HotPass + PureWrap ────────────────────────
    {
        std::println("\n--- #2434 AC1: production stages HotPassDodCompliant ---");
        static_assert(HotPassDodCompliant<TypeSpecializationWrap>);
        static_assert(HotPassDodCompliant<TypePropagationPass>);
        static_assert(HotPassDodCompliant<ComputeKindWrap>);
        static_assert(HotPassDodCompliant<ArityWrap>);
        static_assert(HotPassDodCompliant<ConstantFoldingWrap>);
        static_assert(HotPassDodCompliant<DeadCoercionEliminationPass>);
        static_assert(HotPassDodCompliant<ShapeWrap>);
        static_assert(HotPassDodCompliant<DCEPass>);
        static_assert(HotPassDodCompliant<LinearOwnershipPass>);
        static_assert(HotPassDodCompliant<InlinePass>);
        static_assert(HotPassDodCompliant<TCOPass>);
        static_assert(HotPassDodCompliant<MonomorphizePass>);
        static_assert(PureWrapPass<DCEPass>);
        static_assert(PureWrapPass<InlinePass>);
        static_assert(PureWrapPass<TCOPass>);
        static_assert(PureWrapPass<MonomorphizePass>);
        static_assert(PureWrapPass<LinearOwnershipPass>);
        check_pipeline_dod_compliance<TypeSpecializationWrap, TypePropagationPass, ComputeKindWrap,
                                      ArityWrap, ConstantFoldingWrap,
                                      DeadCoercionEliminationPass>();
        check_pipeline_dod_compliance<DCEPass, LinearOwnershipPass, InlinePass, TCOPass,
                                      MonomorphizePass>();
        CHECK(true, "AC1: production packs accepted at registration");
        CHECK(DCEPass::kPureWrap && InlinePass::kPureWrap && TCOPass::kPureWrap, "AC1: kPureWrap");
        // #2524: inventory + static_assert live in pass_pipeline_core (facade re-exports).
        auto pm = read_file("src/compiler/pass_manager.ixx") +
                  read_file("src/compiler/pass_pipeline_core.ixx") +
                  read_file("src/compiler/pass_impls.ixx");
        CHECK(pm.find("check_production_pipeline_packs") != std::string::npos,
              "AC1: production pack inventory");
        CHECK(pm.find("Pipeline stage must be HotPassDodCompliant") != std::string::npos,
              "AC1: hard static_assert for all stages");
    }

    // ── AC2: concept_rejection stays 0 for production pack note ────
    {
        std::println("\n--- #2434 AC2: concept_rejection delta 0 on production pack ---");
        const auto rej0 =
            aura::compiler::pass_pipeline_concept_rejection_total.load(std::memory_order_relaxed);
        const auto pure0 =
            aura::compiler::pass_pipeline_pure_wrap_total.load(std::memory_order_relaxed);
        TypeSpecializationWrap ts;
        TypePropagationPass tp;
        ComputeKindWrap ck;
        ArityWrap ar;
        ConstantFoldingWrap cf;
        DeadCoercionEliminationPass dce;
        note_pass_soa_enforcement(ts);
        note_pass_soa_enforcement(tp);
        note_pass_soa_enforcement(ck);
        note_pass_soa_enforcement(ar);
        note_pass_soa_enforcement(cf);
        note_pass_soa_enforcement(dce);
        DCEPass dce_classic;
        InlinePass inl;
        TCOPass tco;
        MonomorphizePass mono;
        LinearOwnershipPass lo;
        note_pass_soa_enforcement(dce_classic);
        note_pass_soa_enforcement(inl);
        note_pass_soa_enforcement(tco);
        note_pass_soa_enforcement(mono);
        note_pass_soa_enforcement(lo);
        const auto rej1 =
            aura::compiler::pass_pipeline_concept_rejection_total.load(std::memory_order_relaxed);
        const auto pure1 =
            aura::compiler::pass_pipeline_pure_wrap_total.load(std::memory_order_relaxed);
        CHECK(rej1 == rej0, "AC2: concept_rejection delta 0 under production stages");
        CHECK(pure1 > pure0, "AC2/AC3: pure_wrap advanced for PureWrap stages");
    }

    // ── AC3: pure wrap still recorded via run_pipeline ─────────────
    {
        std::println("\n--- #2434 AC3: run_pipeline pure_wrap + no rejection ---");
        auto mod = make_mod(2);
        ConstantFoldingWrap cf;
        ComputeKindWrap ck;
        DCEPass dce;
        const auto pure0 =
            aura::compiler::pass_pipeline_pure_wrap_total.load(std::memory_order_relaxed);
        const auto rej0 =
            aura::compiler::pass_pipeline_concept_rejection_total.load(std::memory_order_relaxed);
        CHECK(run_pipeline(mod, cf, ck, dce), "AC3: run_pipeline fold ok");
        CHECK(aura::compiler::pass_pipeline_pure_wrap_total.load(std::memory_order_relaxed) > pure0,
              "AC3: pure_wrap total advanced");
        CHECK(aura::compiler::pass_pipeline_concept_rejection_total.load(
                  std::memory_order_relaxed) == rej0,
              "AC3: no concept rejection on pure pack");
    }

    // ── AC4: dirty short-circuit still works ───────────────────────
    {
        std::println("\n--- #2434 AC4: dirty short-circuit intact ---");
        auto mod = make_mod(6);
        std::vector<std::vector<std::uint8_t>> clean(1, std::vector<std::uint8_t>(6, 0));
        DefineDirtyMaskView clean_view;
        clean_view.block_dirty_per_func = &clean;
        const auto sc0 =
            aura::compiler::pipeline_dirty_short_circuit_total.load(std::memory_order_relaxed);
        ConstantFoldingWrap cf;
        CHECK(run_incremental_dirty_pipeline(mod, cf, &clean_view), "AC4: clean mask skip");
        CHECK(aura::compiler::pipeline_dirty_short_circuit_total.load(std::memory_order_relaxed) >
                  sc0,
              "AC4: short-circuit advanced");
        check_pipeline_dod_compliance<ConstantFoldingWrap, TypePropagationPass, ShapeWrap>();
        CHECK(true, "AC4: static_assert pack holds");
    }

    // ── AC5: schema-pass-pipeline-concept-rejection-total-compat + source-cite
    // ─────────────────────────────
    {
        std::println("\n--- #2434 AC5: schema + source-cite ---");
        // #2524: hard-dod metric + issue cite live in pass_pipeline_core.
        auto pm = read_file("src/compiler/pass_manager.ixx") +
                  read_file("src/compiler/pass_pipeline_core.ixx") +
                  read_file("src/compiler/pass_impls.ixx");
        auto cc = read_file("src/core/concept_constraints.ixx");
        auto q = read_file("src/compiler/evaluator_primitives_obs_eval.cpp");
        CHECK(pm.find("Issue #2434") != std::string::npos, "AC5: #2434 in pass_manager");
        CHECK(cc.find("Issue #2434") != std::string::npos, "AC5: #2434 in concept_constraints");
        CHECK(q.find("schema-pass-pipeline-concept-rejection-total-compat") != std::string::npos,
              "AC5: schema-pass-pipeline-concept-rejection-total-compat query key");
        CHECK(pm.find("pass_pipeline_hard_dod_wired") != std::string::npos,
              "AC5: hard_dod_wired metric");

        CompilerService cs;
        CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
        CHECK(cs.eval("(eval-current)").has_value(), "eval");
        CHECK(href(cs, "query:soa-view-enforcement-stats",
                   "schema-pass-pipeline-concept-rejection-total-compat") == 2434,
              "AC5: schema-pass-pipeline-concept-rejection-total-compat runtime");
        CHECK(href(cs, "query:soa-view-enforcement-stats", "pass-pipeline-hard-dod-wired") == 1,
              "AC5: hard-dod wired");
        CHECK(href(cs, "query:soa-view-enforcement-stats",
                   "pass-pipeline-production-pack-inventory-wired") == 1,
              "AC5: pack inventory wired");
        // After real eval pipeline, rejection should not explode (may be 0).
        const auto rej =
            href(cs, "query:soa-view-enforcement-stats", "pass-pipeline-concept-rejection-total");
        CHECK(rej >= 0, "AC5: rejection total readable");
    }

    // ── #3042: residual std::function dirty predicates gone ────────
    {
        std::println("\n--- #3042 AC1/AC2: no std::function dirty predicates ---");
        CHECK(kPureWrapNoStdFunctionDirtyIssue == 3042, "3042 AC1: issue constant");
        static_assert(std::is_trivially_copyable_v<BlockDirtyPred>);
        static_assert(std::is_trivially_copyable_v<InstructionDirtyPred>);
        CHECK(true, "3042 AC2: BlockDirtyPred / InstructionDirtyPred trivially copyable");
        auto pm = read_file("src/compiler/pass_manager.ixx") +
                  read_file("src/compiler/pass_pipeline_core.ixx") +
                  read_file("src/compiler/pass_impls.ixx") +
                  read_file("src/compiler/optimization_passes.ixx") +
                  aura_test::service_module_source();
        CHECK(pm.find("set_block_dirty_fn(std::function") == std::string::npos,
              "3042 AC1: no std::function block dirty setter");
        CHECK(pm.find("set_instruction_dirty_fn(std::function") == std::string::npos,
              "3042 AC1: no std::function instruction dirty setter");
        CHECK(pm.find("std::function<bool(std::uint32_t)> block_dirty") == std::string::npos,
              "3042 AC1: no std::function block_dirty member");
        CHECK(pm.find("struct BlockDirtyPred") != std::string::npos, "3042 AC2: BlockDirtyPred");
        CHECK(pm.find("struct InstructionDirtyPred") != std::string::npos,
              "3042 AC2: InstructionDirtyPred");

        std::println("\n--- #3042 AC3/AC5: dod + schema + rejection ---");
        check_pipeline_dod_compliance<ConstantFoldingWrap, TypePropagationPass, ComputeKindWrap,
                                      ShapeWrap, DeadCoercionEliminationPass>();
        CHECK(true, "3042 AC3: check_pipeline_dod_compliance still green");
        auto q = read_file("src/compiler/evaluator_primitives_obs_eval.cpp");
        CHECK(q.find("schema-pass-pipeline-production-pack-inventory-wired-compat") !=
                  std::string::npos,
              "3042 AC5: schema-pass-pipeline-production-pack-inventory-wired-compat query key");
        const auto rej0 =
            aura::compiler::pass_pipeline_concept_rejection_total.load(std::memory_order_relaxed);
        CompilerService cs;
        CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "3042 set-code");
        CHECK(cs.eval("(eval-current)").has_value(), "3042 eval");
        CHECK(href(cs, "query:soa-view-enforcement-stats",
                   "schema-pass-pipeline-production-pack-inventory-wired-compat") == 3042,
              "3042 AC5: schema-pass-pipeline-production-pack-inventory-wired-compat runtime");
        CHECK(href(cs, "query:soa-view-enforcement-stats",
                   "pure-wrap-no-std-function-dirty-wired") == 1,
              "3042 AC5: no-std-function dirty wired");
        CHECK(aura::compiler::pass_pipeline_concept_rejection_total.load(
                  std::memory_order_relaxed) == rej0,
              "3042 AC5: pass_pipeline_concept_rejection_total delta 0");
        auto mod = make_mod(4);
        ConstantFoldingWrap cf_prod;
        ComputeKindWrap ck_prod;
        DCEPass dce_prod;
        const auto rej1 =
            aura::compiler::pass_pipeline_concept_rejection_total.load(std::memory_order_relaxed);
        CHECK(run_pipeline(mod, cf_prod, ck_prod, dce_prod), "3042 AC5: production pack");
        CHECK(aura::compiler::pass_pipeline_concept_rejection_total.load(
                  std::memory_order_relaxed) == rej1,
              "3042 AC5: concept_rejection == 0 under production pack");

        std::println("\n--- #3042 AC4: dirty short-circuit + test setter ---");
        ConstantFoldingWrap cf;
        cf.set_block_dirty_fn([](std::uint32_t) { return false; });
        CHECK(!cf.is_block_dirty(0), "3042 AC4: test-only fn pointer setter (all clean)");
        cf.set_block_dirty_fn([](std::uint32_t bi) { return bi == 0; });
        CHECK(cf.is_block_dirty(0) && !cf.is_block_dirty(1), "3042 AC4: block-0 dirty only");
        auto mod6 = make_mod(6);
        std::vector<std::vector<std::uint8_t>> clean(1, std::vector<std::uint8_t>(6, 0));
        DefineDirtyMaskView clean_view;
        clean_view.block_dirty_per_func = &clean;
        const auto sc0 =
            aura::compiler::pipeline_dirty_short_circuit_total.load(std::memory_order_relaxed);
        ConstantFoldingWrap cf2;
        CHECK(run_incremental_dirty_pipeline(mod6, cf2, &clean_view), "3042 AC4: clean mask skip");
        CHECK(aura::compiler::pipeline_dirty_short_circuit_total.load(std::memory_order_relaxed) >
                  sc0,
              "3042 AC4: short-circuit advanced");
    }

    // ── #3234: Tarjan compute_sccs — no type-erased callable ──────
    {
        std::println("\n--- #3234 AC1: pass_impls has zero std::function ---");
        CHECK(kPassSccNoStdFunctionIssue == 3234, "3234 AC1: issue constant");
        auto impls = read_file("src/compiler/pass_impls.ixx");
        CHECK(!impls.empty(), "3234 AC1: read pass_impls.ixx");
        CHECK(impls.find("std::function") == std::string::npos, "3234 AC1: no std::function");
        CHECK(impls.find("#include <functional>") == std::string::npos,
              "3234 AC1: no <functional>");
        CHECK(impls.find("struct StrongConnect") != std::string::npos, "3234 AC1: StrongConnect");
        CHECK(impls.find("(*this)(w)") != std::string::npos, "3234 AC1: recurse via operator()");

        std::println("\n--- #3234 AC2: InlinePass / SCC-dependent run still green ---");
        auto mod = make_mod(2);
        InlinePass inliner;
        inliner.run(mod);
        CHECK(mod.functions.size() == 1, "3234 AC2: module intact");
        CHECK(impls.find("compute_sccs") != std::string::npos, "3234 AC2: compute_sccs");
        CHECK(impls.find("scc_id_of_fid_") != std::string::npos, "3234 AC2: scc map");

        std::println("\n--- #3234 AC3: same Tarjan body / reverse-topo ids ---");
        CHECK(impls.find("lowlink") != std::string::npos, "3234 AC3: lowlink");
        CHECK(impls.find("on_stack") != std::string::npos, "3234 AC3: on_stack");
        CHECK(impls.find("numbered in reverse topological order") != std::string::npos,
              "3234 AC3: reverse-topo");
        InlinePass inliner2;
        inliner2.run(mod);
        CHECK(mod.functions.size() == 1, "3234 AC3: second run still green");

        std::println("\n--- #3234 AC4: source-cite; no invent ---");
        const auto build = read_file("build.py");
        CHECK(impls.find("Issue #3234") != std::string::npos, "3234 AC4: pass_impls cite");
        CHECK(build.find("check_pass_scc_no_std_function_3234") != std::string::npos,
              "3234 AC4: build.py");
        CHECK(read_file("docs/design/3234-pass-scc.md").empty(), "3234 AC4: no docs/design");
        CHECK(read_file("tests/compiler/test_issue_3234.cpp").empty(), "3234 AC4: no invent");
    }

    // ── #3315: production DirtySoAEntry / columnar mask, no pred setter ──
    {
        std::println("\n--- #3315 AC1: production dirty path is DirtySoAEntry / columnar ---");
        CHECK(kProductionDirtySoaNoPredIssue == 3315, "3315 AC1: issue constant");
        auto core = read_file("src/compiler/pass_pipeline_core.ixx");
        auto impls = read_file("src/compiler/pass_impls.ixx");
        CHECK(core.find("Issue #3315") != std::string::npos, "3315 AC1: pipeline cite");
        CHECK(core.find("kDirtySoaColumnarEntry") != std::string::npos,
              "3315 AC1: skip setter when 2-arg");
        CHECK(impls.find(
                  "run_on_dirty_blocks_only(aura::ir::IRFunction& func, BlockDirtyPred pred") !=
                  std::string::npos,
              "3315 AC1: 2-arg DirtySoAEntry");
        CHECK(impls.find("zero set_block_dirty_pred") != std::string::npos,
              "3315 AC1: production pack never sets pred");
        const auto pack = impls.find("run_production_soa_dirty_hot_pack");
        CHECK(pack != std::string::npos, "3315 AC1: production pack");
        const auto pack_end = impls.find("\nexport ", pack + 1);
        const auto body = impls.substr(pack, pack_end > pack ? pack_end - pack : 1200);
        CHECK(body.find("set_block_dirty_pred") == std::string::npos,
              "3315 AC1: pack body has no set_block_dirty_pred");
        CHECK(core.find("set_block_dirty_pred([") == std::string::npos &&
                  impls.find("set_block_dirty_pred([") == std::string::npos,
              "3315 AC1: no capturing lambda");
        CompilerService hot_pass_dod_service;
        CHECK(hot_pass_dod_service.eval("(+ 1 2)").has_value(), "3315 eval ok");
        CHECK(href(hot_pass_dod_service, "query:soa-view-enforcement-stats",
                   "schema-pure-wrap-no-std-function-dirty-wired-compat") == 3315,
              "3315 AC1: schema-pure-wrap-no-std-function-dirty-wired-compat");
        CHECK(href(hot_pass_dod_service, "query:soa-view-enforcement-stats",
                   "signature-pure-wrap-no-std-function-dirty-wired-compat") == 3315,
              "3315 AC1: signature-pure-wrap-no-std-function-dirty-wired-compat");
        CHECK(href(hot_pass_dod_service, "query:soa-view-enforcement-stats",
                   "production-dirty-soa-entry-no-pred-wired") == 1,
              "3315 AC1: wired");

        std::println("\n--- #3315 AC2: clean blocks skipped under partial mask ---");
        auto mod = make_mod(2);
        std::vector<std::vector<std::uint8_t>> mask(1, std::vector<std::uint8_t>{1, 0});
        DefineDirtyMaskView view;
        view.block_dirty_per_func = &mask;
        const auto skip0 =
            aura::compiler::dirty_only_blocks_skipped_total.load(std::memory_order_relaxed);
        const auto rej0 =
            aura::compiler::pass_pipeline_concept_rejection_total.load(std::memory_order_relaxed);
        ConstantFoldingWrap cf;
        CHECK(run_incremental_dirty_pipeline(mod, cf, &view), "3315 AC2: partial mask ok");
        CHECK(aura::compiler::dirty_only_blocks_skipped_total.load(std::memory_order_relaxed) >
                  skip0,
              "3315 AC2: clean block skipped");
        CHECK(aura::compiler::pass_pipeline_concept_rejection_total.load(
                  std::memory_order_relaxed) == rej0,
              "3315 AC2: concept_rejection unchanged");

        std::println("\n--- #3315 AC3: Soft / no-mask setter remains ---");
        CHECK(impls.find("set_block_dirty_fn(bool (*fn)(std::uint32_t))") != std::string::npos,
              "3315 AC3: test setter remains");
        auto mod2 = make_mod(2);
        ConstantFoldingWrap cf2;
        CHECK(run_incremental_dirty_pipeline(mod2, cf2, nullptr), "3315 AC3: no-mask ok");

        std::println("\n--- #3315 AC4: linter + no invent / docs ---");
        auto build = read_file("build.py");
        CHECK(build.find("check_domain_compiler") != std::string::npos,
              "3315 AC4: build.py wires linter");
        CHECK(read_file("tests/compiler/test_issue_3315.cpp").empty(), "3315 AC4: no invent");
        CHECK(read_file("docs/design/3315-production-dirty-soa-no-pred.md").empty(),
              "3315 AC4: no docs/design");
        CHECK(core.find("g_3315_") == std::string::npos, "3315 AC4: no g_3315_*");
    }

    // ── #3329: production pipeline concept-rejects impure Pass ──
    {
        std::println("\n--- #3329 AC1: impure Pass fails ProductionPipelinePass ---");
        CHECK(kPassPurityGateIssue == 3329, "3329 AC1: issue constant");
        struct ImpureWorkspaceWrite {
            void run(aura::ir::IRModule&) {}
            bool has_error() const { return false; }
        };
        static_assert(!ProductionPipelinePass<ImpureWorkspaceWrite>);
        CHECK(!static_cast<bool>(ProductionPipelinePass<ImpureWorkspaceWrite>),
              "3329 AC1: impure stub rejected");
        static_assert(ProductionPipelinePass<ConstantFoldingWrap>);
        static_assert(ProductionPipelinePass<TypePropagationPass>);
        static_assert(ProductionPipelinePass<ComputeKindWrap>);
        static_assert(ProductionPipelinePass<ArityWrap>);
        CHECK(true, "3329 AC1: production stages accepted");

        std::println("\n--- #3329 AC2: Soft/unit run_pipeline still admits Pass ---");
        auto mod = make_mod(2);
        ConstantFoldingWrap cf;
        ComputeKindWrap ck;
        CHECK(run_pipeline(mod, cf, ck), "3329 AC2: run_pipeline unconstrained for unit");

        std::println("\n--- #3329 AC3: production fold + dirty metrics ---");
        auto mod2 = make_mod(2);
        ConstantFoldingWrap cf2;
        ComputeKindWrap ck2;
        DCEPass dce2;
        const auto rej0 =
            aura::compiler::pass_pipeline_concept_rejection_total.load(std::memory_order_relaxed);
        CHECK(run_production_pipeline(mod2, cf2, ck2, dce2), "3329 AC3: production pipeline ok");
        CHECK(aura::compiler::pass_pipeline_concept_rejection_total.load(
                  std::memory_order_relaxed) == rej0,
              "3329 AC3: concept_rejection unchanged");

        std::println("\n--- #3329 AC4/AC5: source-cite + zero extra atomics ---");
        auto core = read_file("src/compiler/pass_pipeline_core.ixx");
        auto cc = read_file("src/core/concept_constraints.ixx");
        auto svc = aura_test::service_module_source();
        auto opt = read_file("src/compiler/optimization_passes.ixx");
        auto build = read_file("build.py");
        CHECK(cc.find("ProductionPipelinePass") != std::string::npos, "3329 AC4: concept");
        CHECK(cc.find("DirtyPropagatorAwarePass") != std::string::npos, "3329 AC4: dirty-aware");
        CHECK(core.find("run_production_pipeline") != std::string::npos, "3329 AC4: entry");
        CHECK(core.find("check_production_pipeline_purity") != std::string::npos,
              "3329 AC4: consteval");
        CHECK(svc.find("run_production_pipeline") != std::string::npos, "3329 AC4: service");
        CHECK(opt.find("run_production_pipeline") != std::string::npos, "3329 AC4: default pack");
        CHECK(core.find("no extra atomics") != std::string::npos, "3329 AC5: zero extra");
        CHECK(build.find("check_domain_misc") != std::string::npos, "3329 AC4: build.py");
        CHECK(read_file("tests/compiler/test_issue_3329.cpp").empty(), "3329 AC4: no invent");
        CHECK(read_file("docs/design/3329-pass-purity.md").empty(), "3329 AC4: no docs/design");
        CHECK(cc.find("g_3329_") == std::string::npos, "3329 AC5: no g_3329_*");
    }

    // ── #3870: production purity is declared, not inferred ──
    {
        std::println("\n--- #3870 AC1: DirtyAware alone cannot enter the production fold ---");
        CHECK(aura::compiler::kProductionPurityDeclaredIssue == 3870, "3870 AC1: issue constant");
        static_assert(aura::compiler::DirtyAwarePass<DirtyAwareNoMarkerStub>);
        static_assert(!PureWrapPass<DirtyAwareNoMarkerStub>);
        static_assert(!ProductionPipelinePass<DirtyAwareNoMarkerStub>);
        CHECK(static_cast<bool>(aura::compiler::DirtyAwarePass<DirtyAwareNoMarkerStub>),
              "3870 AC1: stub is DirtyAware (the residual admit shape)");
        CHECK(!static_cast<bool>(ProductionPipelinePass<DirtyAwareNoMarkerStub>),
              "3870 AC1: unmarked DirtyAware stub rejected");

        std::println("\n--- #3870 AC2: explicit kPureWrap marker admits the fold ---");
        static_assert(ProductionPipelinePass<MarkedPureWrapStub>);
        CHECK(static_cast<bool>(ProductionPipelinePass<MarkedPureWrapStub>),
              "3870 AC2: explicit kPureWrap author marker admits");
        CHECK(static_cast<bool>(PureWrapPass<ConstantFoldingWrap>),
              "3870 AC2: real pack stage declares purity");

        std::println("\n--- #3870 AC3: production fold runs; Soft admits unchanged ---");
        auto mod3 = make_mod(2);
        ConstantFoldingWrap cf3;
        ComputeKindWrap ck3;
        DCEPass dce3;
        CHECK(run_production_pipeline(mod3, cf3, ck3, dce3), "3870 AC3: production fold ok");
        // Soft face unchanged by #3870: the impure stub remains a valid Pass
        // (Soft admit); run_pipeline itself stays Pass + DOD (#2434, untouched).
        static_assert(aura::compiler::Pass<SoftImpurePass>);
        CHECK(static_cast<bool>(aura::compiler::Pass<SoftImpurePass>),
              "3870 AC3: Soft Pass admit unchanged");

        std::println("\n--- #3870 AC4: concept source-cite + linter wired ---");
        auto println_read_file_cc = read_file("src/core/concept_constraints.ixx");
        auto println_read_file_core = read_file("src/compiler/pass_pipeline_core.ixx");
        auto println_read_file_build = read_file("build.py");
        CHECK(println_read_file_cc.find("concept ProductionPipelinePass") != std::string::npos,
              "3870 AC4: concept");
        CHECK(println_read_file_cc.find("PureWrapPass<P>") != std::string::npos,
              "3870 AC4: declared-purity requires PureWrapPass");
        CHECK(println_read_file_cc.find("DirtyAwareNoPurityMarkerStub") != std::string::npos,
              "3870 AC4: negative stub pin");
        CHECK(println_read_file_cc.find(
                  "!ProductionPipelinePass<pass_purity_detail::DirtyAwareNoPurityMarkerStub>") !=
                  std::string::npos,
              "3870 AC4: negative static_assert");
        CHECK(println_read_file_core.find("purity declared") != std::string::npos,
              "3870 AC4: entry gate message updated");
        CHECK(println_read_file_build.find("check_domain_compiler") != std::string::npos,
              "3870 AC4: build.py wires linter");
        CHECK(read_file("tests/compiler/test_issue_3870.cpp").empty(), "3870 AC4: no invent");
        CHECK(read_file("docs/design/3870-pass-purity-declared.md").empty(),
              "3870 AC4: no docs/design");
        CHECK(println_read_file_cc.find("g_3870_") == std::string::npos, "3870 AC4: no g_3870_*");
    }

    // ── #4007: production named factory is V2 PureWrap pack ──
    {
        std::println("\n--- #4007 AC1: named factory is V2 PureWrap pack ---");
        auto opt = read_file("src/compiler/optimization_passes.ixx");
        auto core = read_file("src/compiler/pass_pipeline_core.ixx");
        auto svc = aura_test::service_module_source();
        auto impls = read_file("src/compiler/pass_impls.ixx");
        CHECK(opt.find("kProductionSoaFactoryIssue = 4007") != std::string::npos,
              "4007 AC1: stamp");
        CHECK(opt.find("run_default_optimization_pipeline(::aura::compiler::IRModuleV2&") !=
                  std::string::npos,
              "4007 AC1: V2 factory overload");
        CHECK(opt.find("run_production_soa_pure_wrap_pack") != std::string::npos,
              "4007 AC1: factory calls PureWrap pack");
        CHECK(opt.find("#if defined(AURA_PRODUCTION_PACK)") != std::string::npos,
              "4007 AC1: pack ifdef");
        const auto pack = opt.find("#if defined(AURA_PRODUCTION_PACK)");
        const auto pack_end = opt.find("#else", pack == std::string::npos ? 0 : pack);
        const auto pwin = (pack != std::string::npos && pack_end > pack)
                              ? opt.substr(pack, pack_end - pack)
                              : std::string{};
        CHECK(pwin.find("= delete") != std::string::npos, "4007 AC1: pack deletes AoS factory");
        CHECK(pwin.find("kDefaultOptPipelineAosDeleted = true") != std::string::npos,
              "4007 AC1: pack deleted flag");
        CHECK(core.find("Issue #4007") != std::string::npos,
              "4007 AC1: PureWrap pack cites factory");
        CHECK(impls.find("Issue #4007") != std::string::npos, "4007 AC1: dirty-hot cites factory");

        std::println("\n--- #4007 AC2: first-eval residual + incremental consume ---");
        CHECK(svc.find("Issue #4007") != std::string::npos, "4007 AC2: service residual cited");
        CHECK(svc.find("run_production_pipeline") != std::string::npos,
              "4007 AC2: first-eval still AoS production pipeline");
        CHECK(svc.find("run_production_soa_dirty_hot_pack") != std::string::npos,
              "4007 AC2: incremental still dirty-hot pack");
        CHECK(opt.find("run_production_pipeline") != std::string::npos,
              "4007 AC2: Soft alias still #3329 production pipeline");

        std::println("\n--- #4007 AC3: no new query key / invent ---");
        CHECK(opt.find("schema-4007") == std::string::npos, "4007 AC3: no schema-4007");
        CHECK(svc.find("schema-4007") == std::string::npos, "4007 AC3: no service schema key");
        CHECK(read_file("tests/compiler/test_issue_4007.cpp").empty(), "4007 AC3: no invent");
        CHECK(read_file("docs/design/4007-soa-factory.md").empty(), "4007 AC3: no docs/design");
    }

    std::println(
        "\n=== #2434/#3042/#3234/#3315/#3329/#3870/#4007 results: {} passed, {} failed ===",
        g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_hot_pass_hard_dod();
}
#endif
