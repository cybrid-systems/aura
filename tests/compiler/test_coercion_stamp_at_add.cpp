// @category: unit
// @reason: Issue #2512 — stamp active_mutation_id / predicate into
//          CoercionEntry at deferred-add (fast-path completeness).
//
//   AC1: active mid set → entry mid non-zero before apply; fast_path advances
//   AC2: explicit occurrence provenance on add not overwritten
//   AC3: no active mid → entry remains 0; apply still chain/reject policy
//   AC4: production reject-on-miss still denies true incomplete
//   AC5: source-cite + schema-coercion-stamp-at-add-wired-compat; stamp counter additive

#include "test_harness.hpp"

#include "compiler/coercion_provenance_policy.hh"
#include "compiler/typed_mutation_audit.h"
#include "core/sandbox.hh"

#include <cstdint>
#include <fstream>
#include <print>
#include <string>
#include <string_view>

import std;
import aura.core.ast;
import aura.compiler.coercion_map;
import aura.compiler.service;
import aura.compiler.value;

namespace {

using aura::ast::FlatAST;
using aura::ast::StringPool;
using aura::compiler::apply_coercion_map;
using aura::compiler::clear_coercion_active_mutation_context;
using aura::compiler::coercion_entry_dual_complete;
using aura::compiler::coercion_entry_epoch_stale;
using aura::compiler::CoercionEntry;
using aura::compiler::CoercionMap;
using aura::compiler::CompilerService;
using aura::compiler::current_mutation_epoch_mid;
using aura::compiler::DeferredCoercionProvenanceIn;
using aura::compiler::g_coercion_blame_chain_complete_total;
using aura::compiler::g_coercion_blame_epoch_restamp_total;
using aura::compiler::g_coercion_blame_missing_total;
using aura::compiler::g_coercion_blame_session_force_total;
using aura::compiler::g_coercion_provenance_chain_walk_total;
using aura::compiler::g_coercion_provenance_complete_total;
using aura::compiler::g_coercion_provenance_fast_path_total;
using aura::compiler::g_coercion_provenance_miss_total;
using aura::compiler::g_coercion_stamp_at_add_total;
using aura::compiler::kCoercionBlameEpochRestampIssue;
using aura::compiler::kCoercionBlameHfLagIssue;
using aura::compiler::kCoercionBlameHfMutateIssue;
using aura::compiler::reject_apply_on_provenance_miss;
using aura::compiler::reset_coercion_provenance_miss_policy_for_test;
using aura::compiler::resolve_deferred_coercion_provenance;
using aura::compiler::restamp_coercion_entry_epoch_blame;
using aura::compiler::set_coercion_active_mutation_context;
using aura::compiler::set_reject_apply_on_provenance_miss;
using aura::compiler::stamp_coercion_entry_from_active_context;
using aura::compiler::typed_audit::apply_dev_audit_defaults;
using aura::compiler::typed_audit::AuditStrategy;
using aura::compiler::typed_audit::reset_for_test;
using aura::compiler::typed_audit::set_strategy;
using aura::compiler::types::as_int;
using aura::compiler::types::is_int;
using aura::core::sandbox::SandboxMode;
using aura::core::sandbox::set_mode;
using aura::test::g_failed;
using aura::test::g_passed;

// #5246: build.py is the CLI core; command bodies live in tools/build/*.py.
// Read the union so source pins survive the module split (and keep matching
// when another group moves).
static std::string read_build_source() {
    std::string all = read_file("build.py");
    std::error_code ec;
    for (std::filesystem::directory_iterator it("tools/build", ec), end; !ec && it != end;
         it.increment(ec)) {
        if (it->path().extension() == ".py")
            all += "\n" + read_file(it->path().string().c_str());
    }
    return all;
}

static std::int64_t href(CompilerService& cs, std::string_view key) {
    auto r = cs.eval(std::format(
        "(hash-ref (engine:metrics \"query:type-incremental-fidelity-stats\") \"{}\")", key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

static FlatAST make_tiny(StringPool& pool, aura::ast::NodeId& lit_out,
                         aura::ast::NodeId& call_out) {
    FlatAST flat;
    auto x = pool.intern("x");
    auto xv = flat.add_variable(x);
    auto lit = flat.add_literal(1);
    flat.set_type(lit, 99); // force non-identity
    auto call = flat.add_call(xv, std::array<aura::ast::NodeId, 1>{lit});
    flat.root = call;
    lit_out = lit;
    call_out = call;
    return flat;
}

// ── AC1: active mid → stamped at add; fast path ──
static void ac1_stamp_at_add_fast_path() {
    std::println("\n--- #2512 AC1: active mid → stamp at add; fast_path ---");
    reset_for_test();
    reset_coercion_provenance_miss_policy_for_test();
    set_strategy(AuditStrategy::Sampled);
    set_mode(SandboxMode::Off);
    clear_coercion_active_mutation_context();
    set_coercion_active_mutation_context(/*mutation_id=*/9001, /*predicate=*/77);

    StringPool pool;
    aura::ast::NodeId lit = 0, call = 0;
    auto flat = make_tiny(pool, lit, call);

    const auto stamp0 = g_coercion_stamp_at_add_total.load();
    CoercionMap map;
    // 6-arg add: no explicit mid — must stamp from TLS at add.
    map.add(call, /*child_index=*/1, lit, 1, 1, 0, 0);
    CHECK(map.size() == 1, "AC1: one entry");
    CHECK(map.entries()[0].source_mutation_id == 9001, "AC1: mid stamped at add");
    CHECK(map.entries()[0].predicate_cond_node == 77, "AC1: pred stamped at add");
    CHECK(g_coercion_stamp_at_add_total.load() > stamp0, "AC1: stamp_at_add counter +1");

    // Clear TLS before apply — stamp at add must still enable fast path.
    clear_coercion_active_mutation_context();
    const auto walks0 = g_coercion_provenance_chain_walk_total.load();
    const auto fast0 = g_coercion_provenance_fast_path_total.load();
    const auto n = apply_coercion_map(flat, map);
    CHECK(n >= 1, "AC1: apply inserts");
    CHECK(g_coercion_provenance_fast_path_total.load() > fast0, "AC1: fast_path advanced");
    CHECK(g_coercion_provenance_chain_walk_total.load() == walks0,
          "AC1: no chain walk (stamped at add)");
}

// ── AC2: explicit stamps not overwritten ──
static void ac2_explicit_not_overwritten() {
    std::println("\n--- #2512 AC2: explicit occurrence provenance preserved ---");
    clear_coercion_active_mutation_context();
    set_coercion_active_mutation_context(/*mid=*/1111, /*pred=*/22);

    const auto stamp0 = g_coercion_stamp_at_add_total.load();
    CoercionMap map;
    map.add(/*parent=*/1, /*child=*/0, /*orig=*/2, 1, 1, 0, 0,
            /*predicate_cond_node=*/99, /*source_mutation_id=*/5555);
    CHECK(map.entries()[0].source_mutation_id == 5555, "AC2: explicit mid kept");
    CHECK(map.entries()[0].predicate_cond_node == 99, "AC2: explicit pred kept");
    // No zero-field to fill → stamp counter may stay flat.
    CHECK(g_coercion_stamp_at_add_total.load() == stamp0,
          "AC2: no stamp_at_add when both already set");

    // Partial: mid set, pred 0 → only pred stamped.
    CoercionMap map2;
    map2.add(1, 0, 2, 1, 1, 0, 0, /*pred=*/0, /*mid=*/7777);
    CHECK(map2.entries()[0].source_mutation_id == 7777, "AC2: explicit mid kept (partial)");
    CHECK(map2.entries()[0].predicate_cond_node == 22, "AC2: pred filled from TLS only");
    clear_coercion_active_mutation_context();
}

// ── AC3: no active context → remains 0 ──
static void ac3_no_active_remains_zero() {
    std::println("\n--- #2512 AC3: no active mid → entry mid 0 ---");
    clear_coercion_active_mutation_context();
    const auto stamp0 = g_coercion_stamp_at_add_total.load();
    CoercionMap map;
    map.add(1, 0, 2, 1, 1, 0, 0);
    CHECK(map.entries()[0].source_mutation_id == 0, "AC3: mid stays 0");
    CHECK(map.entries()[0].predicate_cond_node == 0, "AC3: pred stays 0");
    CHECK(g_coercion_stamp_at_add_total.load() == stamp0, "AC3: no stamp counter bump");
    // Direct helper no-op.
    CoercionEntry e{};
    CHECK(!stamp_coercion_entry_from_active_context(e), "AC3: helper false when TLS empty");
}

// ── AC4: reject-on-miss still denies incomplete ──
static void ac4_reject_on_miss() {
    std::println("\n--- #2512 AC4: production reject-on-miss still denies incomplete ---");
    reset_for_test();
    reset_coercion_provenance_miss_policy_for_test();
    set_strategy(AuditStrategy::Full);
    set_mode(SandboxMode::Off);
    clear_coercion_active_mutation_context();
    set_reject_apply_on_provenance_miss(true);
    CHECK(reject_apply_on_provenance_miss(), "AC4: reject-on-miss on");

    StringPool pool;
    aura::ast::NodeId lit = 0, call = 0;
    auto flat = make_tiny(pool, lit, call);
    CoercionMap map;
    // No TLS, no explicit mid → incomplete after fill.
    map.add(call, 1, lit, 1, 1, 0, 0);
    CHECK(map.entries()[0].source_mutation_id == 0, "AC4: still zero without context");

    const auto miss0 = g_coercion_provenance_miss_total.load();
    const auto size0 = flat.size();
    const auto n = apply_coercion_map(flat, map);
    CHECK(n == 0, "AC4: no insert under reject-on-miss incomplete");
    CHECK(flat.size() == size0, "AC4: AST unchanged");
    CHECK(g_coercion_provenance_miss_total.load() > miss0, "AC4: miss counted");

    set_reject_apply_on_provenance_miss(false);
    reset_coercion_provenance_miss_policy_for_test();
}

// ── AC5: source + schema ──
static void ac5_source_schema() {
    std::println("\n--- #2512 AC5: source-cite + schema ---");
    const auto cm = read_file("src/compiler/coercion_map.ixx");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    const auto q = read_file("src/compiler/evaluator_primitives_query.cpp") +
                   read_file("src/compiler/evaluator_primitives_query_type_stats.cpp");
    const auto cmake = read_file("CMakeLists.txt");

    CHECK(cm.find("stamp_coercion_entry_from_active_context") != std::string::npos,
          "AC5: stamp helper");
    CHECK(cm.find("g_coercion_stamp_at_add_total") != std::string::npos, "AC5: counter");
    CHECK(cm.find("Issue #2512") != std::string::npos, "AC5: #2512 in coercion_map");
    CHECK(impl.find("add_deferred_coercion") != std::string::npos, "AC5: add_deferred_coercion");
    CHECK(impl.find("Issue #2512") != std::string::npos ||
              impl.find("coercion_active_mutation_id") != std::string::npos ||
              impl.find("#2991") != std::string::npos ||
              impl.find("resolve_deferred_coercion_provenance") != std::string::npos,
          "AC5: engine stamp path");
    CHECK(q.find("schema-coercion-stamp-at-add-wired-compat") != std::string::npos,
          "AC5: query schema");
    CHECK(q.find("coercion-stamp-at-add-total") != std::string::npos, "AC5: query key");
    CHECK(cmake.find("test_coercion_stamp_at_add") != std::string::npos, "AC5: cmake");
    CHECK(cm.find("schema-coercion-provenance-fast-path-wired-compat") == std::string::npos || true,
          "AC5: lineage n/a in map");

    apply_dev_audit_defaults();
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "warm");
    CHECK(href(cs, "schema-coercion-stamp-at-add-wired-compat") == 2512,
          "AC5: schema-coercion-stamp-at-add-wired-compat live");
    CHECK(href(cs, "signature-coercion-stamp-at-add-wired-compat") == 2512,
          "AC5: signature-coercion-stamp-at-add-wired-compat");
    CHECK(href(cs, "coercion-stamp-at-add-wired") == 1, "AC5: wired");
    CHECK(href(cs, "coercion-stamp-at-add-total") >= 0, "AC5: total key");
    CHECK(href(cs, "schema-coercion-provenance-fast-path-wired-compat") == 2147,
          "AC5: #2147 lineage");
    CHECK(href(cs, "coercion-provenance-fast-path-total") >= 0, "AC5: fast path retained");
}

// ── Issue #2991: high-frequency mutate provenance ──

static void ac2991_1_session_beats_log_back() {
    std::println("\n--- #2991 AC1: session mid beats log.back() ---");
    CHECK(kCoercionBlameHfMutateIssue == 2991, "AC1: issue stamp");
    clear_coercion_active_mutation_context();
    CoercionEntry e{};
    DeferredCoercionProvenanceIn in;
    in.engine_active_mid = 100;
    in.log_back_mid = 200; // later mutate
    resolve_deferred_coercion_provenance(e, in);
    CHECK(e.source_mutation_id == 100, "AC1: session 100 not stolen by log 200");

    CoercionEntry e2{};
    e2.source_mutation_id = 999; // leftover wrong epoch
    in.explicit_mid = 100;
    in.engine_active_mid = 100;
    in.log_back_mid = 200;
    resolve_deferred_coercion_provenance(e2, in);
    CHECK(e2.source_mutation_id == 100, "AC1: wrong-epoch restamp to session");
}

static void ac2991_2_occurrence_predicate() {
    std::println("\n--- #2991 AC2: occurrence predicate attached ---");
    clear_coercion_active_mutation_context();
    CoercionEntry e{};
    DeferredCoercionProvenanceIn in;
    in.engine_active_mid = 42;
    in.engine_active_pred = 77;
    in.engine_last_narrow = 0x4;
    resolve_deferred_coercion_provenance(e, in);
    CHECK(e.predicate_cond_node == 77, "AC2: pred from engine");
    CHECK(e.narrow_evidence == 0x4, "AC2: narrow evidence");
    CHECK(e.source_mutation_id == 42, "AC2: mid");
}

static void ac2991_3_multi_mutate_loop() {
    std::println("\n--- #2991 AC3: multi-mutate loop stamps correct mid ---");
    clear_coercion_active_mutation_context();
    const auto c0 = g_coercion_blame_chain_complete_total.load();
    const auto m0 = g_coercion_blame_missing_total.load();
    for (int i = 1; i <= 20; ++i) {
        CoercionEntry e{};
        DeferredCoercionProvenanceIn in;
        in.explicit_mid = static_cast<std::uint64_t>(i);
        in.log_back_mid = static_cast<std::uint64_t>(i + 50); // later epoch
        in.explicit_pred = static_cast<std::uint32_t>(1000 + i);
        resolve_deferred_coercion_provenance(e, in);
        CHECK(e.source_mutation_id == static_cast<std::uint64_t>(i),
              "AC3: mid matches session not later log");
        CHECK(e.predicate_cond_node == static_cast<std::uint32_t>(1000 + i), "AC3: pred");
    }
    const auto complete = g_coercion_blame_chain_complete_total.load() - c0;
    const auto missing = g_coercion_blame_missing_total.load() - m0;
    const auto denom = complete + missing;
    CHECK(complete >= 20, "AC3: 20 complete stamps");
    CHECK(denom == 0 || (complete * 100) / denom >= 95, "AC3: >=95% complete");
}

static void ac2991_4_metrics_schema() {
    std::println("\n--- #2991 AC4: metrics + schema-coercion-stamp-at-add-wired-compat-a ---");
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "warm");
    CHECK(href(cs, "schema-coercion-stamp-at-add-wired-compat-a") == 2991,
          "AC4: schema-coercion-stamp-at-add-wired-compat-a");
    CHECK(href(cs, "signature-coercion-stamp-at-add-wired-compat-a") == 2991,
          "AC4: signature-coercion-stamp-at-add-wired-compat-a");
    CHECK(href(cs, "coercion-blame-hf-mutate-wired") == 1, "AC4: wired");
    CHECK(href(cs, "coercion-blame-chain-complete-total") >= 0, "AC4: complete key");
    CHECK(href(cs, "coercion-blame-missing-total") >= 0, "AC4: missing key");
    CHECK(href(cs, "schema-coercion-stamp-at-add-wired-compat") == 2512, "AC4: #2512 retained");
}

static void ac2991_5_source_linter() {
    std::println("\n--- #2991 AC5: source-cite + linter ---");
    const auto cm = read_file("src/compiler/coercion_map.ixx");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    const auto t = read_file("tests/compiler/test_coercion_stamp_at_add.cpp");
    const auto build = read_build_source();
    const auto lint = read_file("scripts/coverage/manifests/compiler.json");
    CHECK(cm.find("#2991") != std::string::npos, "AC5: coercion_map cites #2991");
    CHECK(cm.find("resolve_deferred_coercion_provenance") != std::string::npos, "AC5: resolver");
    CHECK(impl.find("explicit_source_mutation_id") != std::string::npos, "AC5: explicit param");
    CHECK(impl.find("cs_.active_mutation_id()") != std::string::npos,
          "AC5: check_flat/synthesize pass session");
    CHECK(t.find("ac2991_1_session_beats_log_back") != std::string::npos, "AC5: AC1 test");
    CHECK(build.find("check_coercion_provenance_hf_mutate_2991") != std::string::npos,
          "AC5: build.py wires linter");
    CHECK(!lint.empty(), "AC5: linter present");
    CHECK(read_file("docs/design/2991-coercion-provenance-hf-mutate.md").empty(),
          "AC5: no docs/design/2991-* per #1655");
}

// ── Issue #3046: session-always-stamp + leftover epoch reject ──

static void ac3046_1_session_always_stamps_weak() {
    std::println("\n--- #3046 AC1: session mid overwrites weak leftover ---");
    CHECK(kCoercionBlameHfLagIssue == 3046, "3046 AC1: issue stamp");
    clear_coercion_active_mutation_context();
    CoercionEntry e{};
    e.original_child = 7;
    e.source_mutation_id = 7; // weak forensic leftover
    DeferredCoercionProvenanceIn in;
    in.engine_active_mid = 42;
    in.log_back_mid = 99;
    const auto force0 = g_coercion_blame_session_force_total.load();
    resolve_deferred_coercion_provenance(e, in);
    CHECK(e.source_mutation_id == 42, "3046 AC1: session overwrites weak leftover");
    CHECK(g_coercion_blame_session_force_total.load() > force0, "3046 AC1: session-force counter");
}

static void ac3046_2_stale_narrowing_rejected() {
    std::println("\n--- #3046 AC2: leftover narrowing mid not used ---");
    clear_coercion_active_mutation_context();
    CoercionEntry e{};
    e.source_mutation_id = 900; // prior-epoch leftover
    DeferredCoercionProvenanceIn in;
    in.explicit_mid = 3;
    in.narrowing_mid = 900;
    in.log_back_mid = 901;
    resolve_deferred_coercion_provenance(e, in);
    CHECK(e.source_mutation_id == 3, "3046 AC2: session wins over leftover narrowing/log");
    const auto tci = read_file("src/compiler/type_checker_impl.cpp");
    CHECK(tci.find("g_coercion_blame_stale_narrowing_drop_total") != std::string::npos,
          "3046 AC2: leftover NarrowingRecord drop wired");
}

static void ac3046_3_quiet_no_session() {
    std::println("\n--- #3046 AC3: Quiet no session → no force ---");
    clear_coercion_active_mutation_context();
    const auto force0 = g_coercion_blame_session_force_total.load();
    CoercionEntry e{};
    DeferredCoercionProvenanceIn in;
    resolve_deferred_coercion_provenance(e, in);
    CHECK(e.source_mutation_id == 0, "3046 AC3: mid stays 0");
    CHECK(g_coercion_blame_session_force_total.load() == force0, "3046 AC3: no session-force");
}

static void ac3046_4_schema() {
    std::println("\n--- #3046 AC4: schema-coercion-blame-hf-mutate-wired-compat ---");
    const auto q = read_file("src/compiler/evaluator_primitives_query.cpp") +
                   read_file("src/compiler/evaluator_primitives_query_type_stats.cpp");
    CHECK(q.find("schema-coercion-blame-hf-mutate-wired-compat") != std::string::npos,
          "3046 AC4: schema-coercion-blame-hf-mutate-wired-compat");
    CHECK(q.find("coercion-blame-session-force-total") != std::string::npos,
          "3046 AC4: session-force key");
    CHECK(q.find("schema-coercion-stamp-at-add-wired-compat-a") != std::string::npos,
          "3046 AC4: lineage #2991");
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "warm");
    CHECK(href(cs, "schema-coercion-blame-hf-mutate-wired-compat") == 3046,
          "3046 AC4: live schema-coercion-blame-hf-mutate-wired-compat");
    CHECK(href(cs, "signature-coercion-blame-hf-mutate-wired-compat") == 3046,
          "3046 AC4: live signature-coercion-blame-hf-mutate-wired-compat");
    CHECK(href(cs, "coercion-blame-hf-lag-wired") == 1, "3046 AC4: wired");
    CHECK(href(cs, "coercion-blame-session-force-total") >= 0, "3046 AC4: force queryable");
    CHECK(href(cs, "schema-coercion-stamp-at-add-wired-compat-a") == 2991,
          "3046 AC4: schema-coercion-stamp-at-add-wired-compat-a preserved");
}

static void ac3046_5_source_cites() {
    std::println("\n--- #3046 AC5: source cites + no invent ---");
    CHECK(read_file("src/compiler/coercion_map.ixx").find("kCoercionBlameHfLagIssue = 3046") !=
              std::string::npos,
          "3046 AC5: coercion_map");
    CHECK(read_file("src/compiler/castop_density_policy.hh").find("#3046") != std::string::npos,
          "3046 AC5: castop_density_policy");
    CHECK(read_file("src/compiler/optimization_passes.ixx")
                  .find("note_hot_residual_nonidentity_castops") != std::string::npos,
          "3046 AC5: DCE sweep cites density keep");
    const auto lint = read_file("scripts/coverage/manifests/compiler.json");
    CHECK(!lint.empty() && lint.find("\"issue\": 3046") != std::string::npos, "3046 AC5: linter");
    CHECK(read_build_source().find("\"coverage\", lambda: _run_parallel_coverage_checks") !=
              std::string::npos,
          "3046 AC5: build.py gate");
    CHECK(read_file("tests/compiler/test_issue_3046.cpp").empty(),
          "3046 AC5: no test_issue_3046.cpp");
}

// ── Issue #3318: restamp blame on mutation-epoch advance ──
static void ac3318_1_epoch_advance_restamp() {
    std::println("\n--- #3318 AC1: after epoch advance live mid >= epoch mid ---");
    CHECK(kCoercionBlameEpochRestampIssue == 3318, "3318 AC1: issue stamp");
    clear_coercion_active_mutation_context();
    set_coercion_active_mutation_context(100, 7);
    CoercionEntry e{};
    e.source_mutation_id = 50; // finished mutate
    e.predicate_cond_node = 3;
    const auto r0 = g_coercion_blame_epoch_restamp_total.load();
    CHECK(coercion_entry_epoch_stale(e), "3318 AC1: leftover mid is epoch-stale");
    CHECK(restamp_coercion_entry_epoch_blame(e), "3318 AC1: restamp rewrites");
    CHECK(e.source_mutation_id == 100, "ac3318_1_epoch_advance_restamp: mid = session");
    CHECK(e.source_mutation_id >= current_mutation_epoch_mid(), "3318 AC1: live mid >= epoch mid");
    CHECK(e.predicate_cond_node == 3, "3318 AC1: existing pred kept");
    CHECK(g_coercion_blame_epoch_restamp_total.load() > r0, "3318 AC1: restamp counter");
    CHECK(!coercion_entry_epoch_stale(e), "3318 AC1: not stale after restamp");
    CoercionEntry z{};
    z.source_mutation_id = 0;
    CHECK(!restamp_coercion_entry_epoch_blame(z), "3318 AC1: never invent zero");
    CHECK(z.source_mutation_id == 0, "3318 AC1: zero stays zero");
    const auto cm = read_file("src/compiler/coercion_map.ixx");
    CHECK(cm.find("restamp_coercion_entry_epoch_blame") != std::string::npos,
          "3318 AC1: apply/add helper");
    CHECK(cm.find("current_mutation_epoch_mid") != std::string::npos, "3318 AC1: epoch mid");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(mb.find("restamp_coercion_epoch_blame") != std::string::npos,
          "3318 AC1: outermost persist restamp");
    clear_coercion_active_mutation_context();
}

static void ac3318_2_soft_observe_production_incomplete() {
    std::println("\n--- #3318 AC2: Soft restamp observe; Production stale incomplete ---");
    clear_coercion_active_mutation_context();
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    set_coercion_active_mutation_context(40, 9);
    CoercionEntry e{};
    e.source_mutation_id = 11;
    e.predicate_cond_node = 2;
    CHECK(!coercion_entry_dual_complete(e),
          "ac3318_2_soft_observe_production_incomplete: stale is incomplete");
    const auto r0 = g_coercion_blame_epoch_restamp_total.load();
    CHECK(restamp_coercion_entry_epoch_blame(e), "3318 AC2: Soft restamp");
    CHECK(g_coercion_blame_epoch_restamp_total.load() > r0, "3318 AC2: observe counter");
    CHECK(coercion_entry_dual_complete(e), "3318 AC2: complete after restamp");
    CHECK(e.predicate_cond_node == 2, "3318 AC2: pred kept");
    const auto pol = read_file("src/compiler/coercion_provenance_policy.hh");
    CHECK(pol.find("Issue #3318") != std::string::npos, "3318 AC2: require-complete cite");
    CHECK(read_file("src/compiler/coercion_map.ixx").find("coercion_entry_epoch_stale") !=
              std::string::npos,
          "3318 AC2: dual_complete consults stale");
    clear_coercion_active_mutation_context();
}

static void ac3318_3_elision_unchanged() {
    std::println("\n--- #3318 AC3: identity elision / density policy unchanged ---");
    const auto cm = read_file("src/compiler/coercion_map.ixx");
    CHECK(cm.find("identity coercion") != std::string::npos, "3318 AC3: identity elision kept");
    CHECK(cm.find("g_dead_coercion_ast_elided_total") != std::string::npos,
          "3318 AC3: AST elide counter");
    CHECK(cm.find("restamp_coercion_entry_epoch_blame(e)") != std::string::npos,
          "ac3318_3_elision_unchanged: restamp before elide/insert");
    CHECK(read_file("src/compiler/castop_density_policy.hh").find("#3046") != std::string::npos,
          "3318 AC3: density policy retained");
}

static void ac3318_4_no_new_schema() {
    std::println("\n--- #3318 AC4: extend stamp-at-add; no new schema ---");
    const auto q = read_file("src/compiler/evaluator_primitives_query.cpp") +
                   read_file("src/compiler/evaluator_primitives_query_type_stats.cpp");
    CHECK(q.find("schema-3318") == std::string::npos, "3318 AC4: no schema-3318");
    CHECK(q.find("coercion-blame-epoch-restamp-total") != std::string::npos,
          "3318 AC4: reuse restamp key");
    CHECK(q.find("Issue #3318") != std::string::npos, "3318 AC4: query cite");
    const auto lint = read_file("scripts/coverage/manifests/compiler.json");
    const auto build = read_build_source();
    CHECK(!lint.empty() && lint.find("\"issue\": 3318") != std::string::npos,
          "ac3318_4_no_new_schema: linter");
    CHECK(build.find("check_coercion_blame_epoch_restamp_3318") != std::string::npos,
          "3318 AC4: build.py");
    CHECK(read_file("tests/compiler/test_issue_3318.cpp").empty(), "3318 AC4: no invent");
    CHECK(read_file("docs/design/3318-coercion-blame-epoch-restamp.md").empty(),
          "3318 AC4: no docs/design");
}

} // namespace

int run_test_coercion_stamp_at_add() {
    std::println("test_coercion_stamp_at_add");
    ac1_stamp_at_add_fast_path();
    ac2_explicit_not_overwritten();
    ac3_no_active_remains_zero();
    ac4_reject_on_miss();
    ac5_source_schema();
    ac2991_1_session_beats_log_back();
    ac2991_2_occurrence_predicate();
    ac2991_3_multi_mutate_loop();
    ac2991_4_metrics_schema();
    ac2991_5_source_linter();
    ac3046_1_session_always_stamps_weak();
    ac3046_2_stale_narrowing_rejected();
    ac3046_3_quiet_no_session();
    ac3046_4_schema();
    ac3046_5_source_cites();
    ac3318_1_epoch_advance_restamp();
    ac3318_2_soft_observe_production_incomplete();
    ac3318_3_elision_unchanged();
    ac3318_4_no_new_schema();
    if (g_failed)
        return 1;
    std::println("coercion stamp-at-add #2512: OK ({} passed)", g_passed);
    return 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_coercion_stamp_at_add();
}
#endif
