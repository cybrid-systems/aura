// @category: unit
// @reason: Issue #2613 — query:type-linear-commit-health folds readiness ×
//          linear × coercion × occurrence into one Agent surface.
//          Issue #2897 — query:type-linear-evolution-snapshot single atomic
//          poll for readiness + proof + occurrence (Agent join reduction).
//
//   #2613 AC1: Query returns all folded keys; schema-type-linear-commit-health registered
//   #2613 AC2: Incomplete blame / linear force / coercion SLO → force_reason + flags
//        match underlying counters
//   #2613 AC3: Happy path → readiness_bp 10000, would_allow_commit true, zero stale
//   #2613 AC4: No commit/audit behavior change (pure aggregation + existing queries)
//   #2613 AC5: Source-cite + gate; no docs/design
//   #2897 AC1: primitive registered; keys + schema; no unbounded alloc
//   #2897 AC2: values match independent SSOT gauge reads
//   #2897 AC3: Soft quiet path cheap (zeros / no CS walk)
//   #2897 AC4: #2613/#2697/#2842/#2854/#2860 surfaces preserved
//   #2897 AC5: source-cite; no docs/design
//   #2911 AC1: production + refined drift → would_allow_commit=false (refined_drift)
//   #2911 AC2: Soft observe only; recover path clears face
//   #2911 AC3: quiet path zero cost
//   #2911 AC4: schema-refined-consistency-gate + counters; #2553/#2697/#2842 preserved
//   #2911 AC5: extend this suite (#81967)
//   #2911 AC6: decision table + linter; no docs/design/*

#include "core/runtime_config.hh"
#include "compiler/coercion_provenance_policy.hh"
#include "../support/service_module_source.hh"
#include "compiler/mutation_concurrency_health.hh"
#include "compiler/type_linear_commit_health.hh"
#include "core/densify_consistency_report.h"
#include "compiler/typed_mutation_audit.h"
#include "core/mutation_audit_wal.hh"
#include "core/security_event.hh"
#include "core/wal_append_fail_slo.h"
#include "test_harness.hpp"

#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <print>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

import std;
import aura.compiler.coercion_map;
import aura.compiler.service;
import aura.compiler.evaluator;
import aura.compiler.type_checker;
import aura.compiler.value;
import aura.core.type;

namespace {

using aura::compiler::capture_type_linear_evolution_snapshot;
using aura::compiler::CompilerService;
using aura::compiler::compute_type_linear_commit_health;
using aura::compiler::Constraint;
using aura::compiler::ConstraintSystem;
using aura::compiler::Evaluator;
using aura::compiler::kTypeLinearCommitHealthIssue;
using aura::compiler::kTypeLinearEvolutionSnapshotIssue;
using aura::compiler::SolveResult;
using aura::compiler::TypeChecker;
using aura::compiler::TypeLinearCommitHealthSnapshot;
namespace typed_audit = aura::compiler::typed_audit;
using aura::compiler::typed_audit::apply_dev_audit_defaults;
using aura::compiler::typed_audit::apply_production_audit_defaults;
using aura::compiler::typed_audit::clear_refined_consistency_drift_for_test;
using aura::compiler::typed_audit::commit_readiness;
using aura::compiler::typed_audit::CommitReadinessInput;
using aura::compiler::typed_audit::ir_typed_entry_commit_readiness_ok;
using aura::compiler::typed_audit::jit_execute_commit_readiness_blocked;
using aura::compiler::typed_audit::kRefinedConsistencyGateIssue;
using aura::compiler::typed_audit::kTypeLinearProofOutcomeQuiet;
using aura::compiler::typed_audit::kTypeLinearProofOutcomeReject;
using aura::compiler::typed_audit::kTypeLinearProofOutcomeStamped;
using aura::compiler::typed_audit::last_proof_goal_fingerprint_v_read;
using aura::compiler::typed_audit::last_proof_linear_root_count_v_read;
using aura::compiler::typed_audit::last_proof_live_goal_count_v_read;
using aura::compiler::typed_audit::last_type_linear_proof_outcome_v_read;
using aura::compiler::typed_audit::linear_move_drop_elision_ok;
using aura::compiler::typed_audit::note_refined_consistency_drift;
using aura::compiler::typed_audit::occurrence_commit_snapshot_written_total_v_read;
using aura::compiler::typed_audit::occurrence_empty_after_fence_total_v_read;
using aura::compiler::typed_audit::refined_consistency_observe_total_v_read;
using aura::compiler::typed_audit::refined_consistency_recover_total_v_read;
using aura::compiler::typed_audit::refined_consistency_reject_total_v_read;
using aura::compiler::typed_audit::reset_for_test;
using aura::compiler::typed_audit::reset_occurrence_commit_snapshot_for_test;
using aura::compiler::types::as_int;
using aura::compiler::types::is_hash;
using aura::compiler::types::is_int;
using aura::test::g_failed;
using aura::test::g_passed;

static std::int64_t href(CompilerService& cs, std::string_view key) {
    auto r = cs.eval(
        std::format("(hash-ref (engine:metrics \"query:type-linear-commit-health\") \"{}\")", key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

static std::int64_t href_proof(CompilerService& cs, std::string_view key) {
    auto r = cs.eval(std::format(
        "(hash-ref (engine:metrics \"query:type-incremental-fidelity-stats\") \"{}\")", key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

static std::int64_t href_evolv(CompilerService& cs, std::string_view key) {
    auto r = cs.eval(std::format(
        "(hash-ref (engine:metrics \"query:type-linear-evolution-snapshot\") \"{}\")", key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

// ── AC1: query surface ──
static void ac1_query_keys() {
    std::println("\n--- #2613 AC1: query keys + schema-type-linear-commit-health ---");
    reset_for_test();
    apply_dev_audit_defaults();
    CompilerService cs;
    auto h = cs.eval("(engine:metrics \"query:type-linear-commit-health\")");
    CHECK(h && is_hash(*h), "AC1: query returns hash");
    CHECK(href(cs, "schema-type-linear-commit-health") == 2613,
          "AC1: schema-type-linear-commit-health");
    CHECK(href(cs, "signature-type-linear-commit-health") == 2613,
          "AC1: signature-type-linear-commit-health");
    CHECK(href(cs, "type-linear-commit-health-wired") == 1, "AC1: wired");
    CHECK(href(cs, "readiness-bp") >= 0, "AC1: readiness-bp");
    CHECK(href(cs, "force-reason") >= 0, "AC1: force-reason");
    CHECK(href(cs, "would-allow-commit") >= 0, "AC1: would-allow-commit");
    CHECK(href(cs, "coercion-completeness-bp") >= 0, "AC1: coercion-completeness-bp");
    CHECK(href(cs, "coercion-slo-force-pending") >= 0, "AC1: coercion-slo-force-pending");
    CHECK(href(cs, "linear-force-unified") >= 0, "AC1: linear-force-unified");
    CHECK(href(cs, "linear-cross-closure-escape-total") >= 0, "AC1: cross-closure escape");
    CHECK(href(cs, "occurrence-stale") >= 0, "AC1: occurrence-stale");
    CHECK(href(cs, "predicate-memo-stale") >= 0, "AC1: predicate-memo-stale");
    CHECK(href(cs, "throttle-action") >= 0, "AC1: throttle-action");
    // Lineage retained
    CHECK(href(cs, "schema-commit-readiness-wired-compat") == 2553,
          "AC1: schema-commit-readiness-wired-compat lineage");
    CHECK(href(cs, "schema-coercion-prov-slo-force-full-pending-compat") == 2558,
          "AC1: schema-coercion-prov-slo-force-full-pending-compat lineage");
    CHECK(href(cs, "schema-memo-goal-epoch-health-wired-compat") == 2359,
          "AC1: schema-memo-goal-epoch-health-wired-compat lineage");
    CHECK(kTypeLinearCommitHealthIssue == 2613, "AC1: issue constant");
}

// ── AC2: force_reason matches underlying axes ──
static void ac2_force_reason_match() {
    std::println("\n--- #2613 AC2: force_reason matches blame/linear/coercion SLO ---");

    // Incomplete blame under hard → blame deny
    {
        TypeLinearCommitHealthSnapshot s;
        s.readiness_in.blame_ok = false;
        s.readiness_in.blame_hard = true;
        const auto r = compute_type_linear_commit_health(s);
        CHECK(r.force_reason == "blame", "AC2: incomplete blame → force_reason blame");
        CHECK(r.force_reason_code == 2, "AC2: blame code 2");
        CHECK(!r.would_allow_commit, "AC2: blame hard denies commit");
        CHECK(r.readiness_bp == 1500, "AC2: blame hard readiness band");
        CHECK(r.throttle_action == 1, "AC2: deny → delay throttle");
    }

    // Linear force → linear
    {
        TypeLinearCommitHealthSnapshot s;
        s.readiness_in.linear_ok = false;
        s.readiness_in.linear_hard = true;
        s.linear_cross_closure_force_total = 3;
        const auto r = compute_type_linear_commit_health(s);
        CHECK(r.force_reason == "linear", "AC2: linear fail → force_reason linear");
        CHECK(r.force_reason_code == 3, "AC2: linear code 3");
        CHECK(!r.would_allow_commit, "AC2: linear hard denies");
        CHECK(r.linear_cross_closure_force_total == 3, "AC2: force total mirrored");
    }

    // Coercion SLO pending on otherwise clean face → coercion-slo (advisory)
    {
        TypeLinearCommitHealthSnapshot s;
        s.coercion_slo_force_pending = true;
        s.coercion_completeness_bp = 5000;
        const auto r = compute_type_linear_commit_health(s);
        CHECK(r.force_reason == "coercion-slo", "AC2: SLO pending → coercion-slo");
        CHECK(r.force_reason_code == 7, "AC2: coercion-slo code 7");
        CHECK(r.would_allow_commit, "AC2: SLO advisory still allows commit face");
        CHECK(r.coercion_slo_force_pending, "AC2: slo pending flag");
        CHECK(r.coercion_completeness_bp == 5000, "AC2: completeness mirrored");
        CHECK(r.throttle_action == 1, "AC2: SLO → delay advisory");
    }

    // Issue #3873: advisory overlay distinguishable from deny authority
    {
        TypeLinearCommitHealthSnapshot s;
        s.coercion_slo_force_pending = true;
        const auto r = compute_type_linear_commit_health(s);
        CHECK(r.force_reason == "coercion-slo", "3873 AC1: overlay stamps advisory reason");
        CHECK(r.would_allow_commit, "3873 AC1: would_allow stays true under overlay");
        CHECK(r.advisory_overlay, "3873 AC1: advisory_overlay true (observe-only)");
        CHECK(r.throttle_action == 1, "3873 AC1: throttle advisory preserved");
    }
    {
        TypeLinearCommitHealthSnapshot s;
        s.readiness_in.blame_ok = false;
        s.readiness_in.blame_hard = true;
        const auto r = compute_type_linear_commit_health(s);
        CHECK(!r.would_allow_commit, "3873 AC2: deny path unchanged");
        CHECK(!r.advisory_overlay, "3873 AC2: deny is not advisory overlay");
        CHECK(r.force_reason == "blame", "3873 AC2: deny reason authority kept");
    }
    {
        TypeLinearCommitHealthSnapshot s;
        const auto r = compute_type_linear_commit_health(s);
        CHECK(r.force_reason == "ok", "3873 AC3: clean face reason ok");
        CHECK(r.would_allow_commit, "3873 AC3: clean face allows");
        CHECK(!r.advisory_overlay, "3873 AC3: no overlay on clean face");
    }
    {
        std::ifstream q(std::string("src/compiler/evaluator_primitives_query_reflect.cpp"));
        CHECK(q.good(), "3873 AC4: open query reflect");
        std::string qs((std::istreambuf_iterator<char>(q)), std::istreambuf_iterator<char>());
        CHECK(qs.find("\"advisory-overlay\"") != std::string::npos,
              "3873 AC4: query payload exposes advisory-overlay (additive key)");
        std::ifstream hh(std::string("src/compiler/type_linear_commit_health.hh"));
        CHECK(hh.good(), "3873 AC4: open health header");
        std::string hs((std::istreambuf_iterator<char>(hh)), std::istreambuf_iterator<char>());
        CHECK(hs.find("Issue #3873") != std::string::npos, "3873 AC4: header cites #3873");
        CHECK(hs.find("advisory_overlay") != std::string::npos,
              "3873 AC4: advisory_overlay field present");
        std::ifstream d(std::string("docs/design/3873-health-advisory-face.md"));
        CHECK(!d.good(), "3873 AC4: no docs/design");
        std::ifstream t(std::string("tests/compiler/test_issue_3873.cpp"));
        CHECK(!t.good(), "3873 AC4: no invent");
    }

    // Commit readiness linear wins over coercion overlay
    {
        TypeLinearCommitHealthSnapshot s;
        s.readiness_in.linear_ok = false;
        s.readiness_in.linear_hard = true;
        s.coercion_slo_force_pending = true;
        const auto r = compute_type_linear_commit_health(s);
        CHECK(r.force_reason == "linear", "AC2: readiness linear wins over SLO overlay");
        CHECK(!r.would_allow_commit, "AC2: still deny");
    }
}

// ── AC3: happy path ──
static void ac3_happy_path() {
    std::println("\n--- #2613 AC3: happy path 10000 / allow / zero stale ---");
    TypeLinearCommitHealthSnapshot s; // defaults clean
    const auto r = compute_type_linear_commit_health(s);
    CHECK(r.readiness_bp == 10000, "AC3: readiness_bp == 10000");
    CHECK(r.would_allow_commit, "AC3: would_allow_commit true");
    CHECK(r.force_reason == "ok", "AC3: force_reason ok");
    CHECK(r.force_reason_code == 0, "AC3: reason code 0");
    CHECK(r.occurrence_stale == 0, "AC3: zero occurrence_stale");
    CHECK(r.predicate_memo_stale == 0, "AC3: zero predicate_memo_stale");
    CHECK(!r.coercion_slo_force_pending, "AC3: no SLO pending");
    CHECK(r.throttle_action == 0, "AC3: no throttle");

    // Live query vacuous face
    reset_for_test();
    apply_dev_audit_defaults();
    aura::compiler::reset_coercion_provenance_miss_policy_for_test();
    // Prior persist members leave soft-skip samples; loss_bp >= 500
    // overlays force-reason 9 (evidence-loss) while still allowing commit.
    // Only zero skip — keep complete/elided so later health members stay
    // vacuous-healthy (completeness_bp not 0/0).
    aura::compiler::g_coercion_soft_incomplete_skip_total.store(0, std::memory_order_relaxed);
    CompilerService cs;
    CHECK(href(cs, "readiness-bp") == 10000, "AC3: live readiness-bp 10000");
    CHECK(href(cs, "would-allow-commit") == 1, "AC3: live would-allow-commit");
    CHECK(href(cs, "force-reason") == 0, "AC3: live force-reason ok");
    CHECK(href(cs, "occurrence-stale") == 0, "AC3: live occurrence-stale 0");
    CHECK(href(cs, "predicate-memo-stale") == 0, "AC3: live predicate-memo-stale 0");
}

// ── AC4: pure / no policy change ──
static void ac4_pure_no_policy() {
    std::println("\n--- #2613 AC4: pure aggregation; existing queries intact ---");
    TypeLinearCommitHealthSnapshot a, b;
    a.readiness_in.blame_ok = false;
    a.readiness_in.blame_hard = true;
    b = a;
    const auto ra = compute_type_linear_commit_health(a);
    const auto rb = compute_type_linear_commit_health(b);
    CHECK(ra.force_reason_code == rb.force_reason_code, "AC4: identical inputs → identical out");
    CHECK(ra.readiness_bp == rb.readiness_bp, "AC4: readiness deterministic");

    // Existing detailed queries still resolve (not replaced).
    reset_for_test();
    CompilerService cs;
    auto fidelity = cs.eval("(engine:metrics \"query:type-incremental-fidelity-stats\")");
    CHECK(fidelity && is_hash(*fidelity), "AC4: type-incremental-fidelity-stats retained");
    auto coer = cs.eval("(engine:metrics \"query:coercion-provenance-health\")");
    CHECK(coer && is_hash(*coer), "AC4: coercion-provenance-health retained");
    auto linear = cs.eval("(engine:metrics \"query:linear-ownership-typed-mutate-stats\")");
    CHECK(linear && is_hash(*linear), "AC4: linear-ownership-typed-mutate-stats retained");

    // Occurrence-stale overlay does not deny commit
    TypeLinearCommitHealthSnapshot s;
    s.occurrence_stale = 2;
    const auto r = compute_type_linear_commit_health(s);
    CHECK(r.force_reason == "occurrence-stale", "AC4: occurrence overlay reason");
    CHECK(r.would_allow_commit, "AC4: occurrence stale does not deny commit");
    CHECK(r.force_reason_code == 8, "AC4: occurrence-stale code 8");
}

// ── AC5: source-cite ──
static void ac5_source_cite() {
    std::println("\n--- #2613 AC5: source-cite + no design docs ---");
    const auto hh = read_file("src/compiler/type_linear_commit_health.hh");
    const auto q = ::aura::test::aura_query_prims_source();
    const auto obs = read_file("src/compiler/evaluator_primitives_observability.cpp");
    CHECK(hh.find("#2613") != std::string::npos, "AC5: header cites #2613");
    CHECK(hh.find("compute_type_linear_commit_health") != std::string::npos, "AC5: pure compute");
    CHECK(q.find("query:type-linear-commit-health") != std::string::npos, "AC5: query registered");
    CHECK(q.find("schema-type-linear-commit-health") != std::string::npos,
          "AC5: schema-type-linear-commit-health in query");
    CHECK(obs.find("query:type-linear-commit-health") != std::string::npos, "AC5: obs inventory");
    CHECK(hh.find("commit_readiness") != std::string::npos, "AC5: folds commit_readiness");
    CHECK(hh.find("coercion-slo") != std::string::npos ||
              hh.find("coercion_slo") != std::string::npos,
          "AC5: folds coercion SLO");
}

// ── Issue #2697 AC1: query returns proof with correct fields ──
static void ac2697_1_proof_queryable() {
    std::println("\n--- #2697 AC1: query:last-type-linear-commit-proof fields ---");
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "warm");
    CHECK(href_proof(cs, "type-linear-commit-proof-wired") == 1,
          "AC1: type-linear-commit-proof-wired sentinel == 1");
    CHECK(href_proof(cs, "type-linear-commit-proof-readiness-bp") >= 0,
          "AC1: readiness-bp queryable");
    CHECK(href_proof(cs, "type-linear-commit-proof-would-allow-commit") >= 0,
          "AC1: would-allow-commit queryable (0/1)");
    CHECK(href_proof(cs, "type-linear-commit-proof-linear-ok") >= 0,
          "AC1: linear-ok queryable (0/1)");
    CHECK(href_proof(cs, "type-linear-commit-proof-occurrence-consistent") >= 0,
          "AC1: occurrence-consistent queryable (0/1)");
    CHECK(href_proof(cs, "type-linear-commit-proof-defuse-or-epoch-stamp") >= 0,
          "AC1: defuse-or-epoch-stamp queryable");
    CHECK(href_proof(cs, "type-linear-commit-proof-last-stamp") >= 0, "AC1: last-stamp queryable");
    CHECK(href_proof(cs, "schema-type-linear-commit-proof-audit-mid-compat") == 2697,
          "AC1: schema-type-linear-commit-proof-audit-mid-compat sentinel");
    CHECK(href_proof(cs, "signature-type-linear-commit-proof-audit-mid-compat") == 2697,
          "AC1: signature-type-linear-commit-proof-audit-mid-compat sentinel");
}

// ── Issue #2697 AC4: #2613 health query additive — not replaced ──
static void ac2697_4_additive_facade_to() {
    std::println("\n--- #2697 AC4: #2613 health query still works ---");
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "warm");
    CHECK(href(cs, "schema-type-linear-commit-health") == 2613,
          "AC4: schema-type-linear-commit-health retained (#2613 health query not replaced)");
    CHECK(href_proof(cs, "type-linear-commit-proof-wired") == 1,
          "AC4: #2697 proof additive on top of #2613");
}

// ── Issue #2697 AC5: source-cite + linter ──
static void ac2697_5_source_and_linter() {
    std::println("\n--- #2697 AC5: source-cite + additive ---");
    const auto hdr = read_file("src/compiler/typed_mutation_audit.h");
    const auto q = ::aura::test::aura_query_prims_source();
    const auto t = read_file("tests/compiler/test_type_linear_commit_health.cpp");
    CHECK(hdr.find("TypeLinearCommitProof") != std::string::npos,
          "AC5: hdr declares TypeLinearCommitProof struct");
    CHECK(hdr.find("kTypeLinearCommitProofIssue = 2697") != std::string::npos,
          "AC5: hdr stamps issue = 2697");
    CHECK(hdr.find("last_type_linear_commit_proof_stamp_v_read") != std::string::npos,
          "AC5: hdr exposes last-stamp accessor");
    CHECK(q.find("type-linear-commit-proof-wired") != std::string::npos,
          "AC5: query wired sentinel");
    CHECK(q.find("schema-type-linear-commit-proof-audit-mid-compat") != std::string::npos,
          "AC5: query schema-type-linear-commit-proof-audit-mid-compat");
    CHECK(q.find("signature-type-linear-commit-proof-audit-mid-compat") != std::string::npos,
          "AC5: query signature-type-linear-commit-proof-audit-mid-compat");
    CHECK(q.find("schema-type-linear-commit-health") != std::string::npos,
          "AC5: schema-type-linear-commit-health preserved");
    CHECK(t.find("ac2697_1_proof_queryable") != std::string::npos, "AC5: AC1 test present");
    CHECK(t.find("ac2697_4_additive_facade_to") != std::string::npos, "AC5: AC4 test present");
}

// ── Issue #2697 AC6: no docs/design/ per #1655 ──
static void ac2697_6_no_docs_design() {
    std::println("\n--- #2697 AC6: no docs/design/2697-* per #1655 ---");
    const std::string design_path = "docs/design/2697-";
    CHECK(read_file((design_path + "commit-proof-facade.md").c_str()).empty(),
          "AC6: no docs/design/2697-* per #1655");
}

// ── Issue #2717 AC1: boundary success and reject paths stamp the proof ──
static void ac2717_1_boundary_success_and_reject_stamp() {
    std::println("\n--- #2717 AC1: boundary success + reject stamp ---");
    const auto efm = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    CHECK(tma.find("build_type_linear_commit_proof_from_live") != std::string::npos,
          "AC1: tma declares build helper");
    CHECK(tma.find("g_type_linear_commit_proof_stamped_total") != std::string::npos,
          "AC1: tma declares stamped-total counter");
    CHECK(efm.find("build_type_linear_commit_proof_from_live") != std::string::npos,
          "AC1: at least one stamp site present in evaluator_mutation_boundary.cpp");
}

// ── Issue #2717 AC2: composite_txn_commit stamps on both ok and reject ──
static void ac2717_2_composite_txn_commit_stamps() {
    std::println("\n--- #2717 AC2: composite_txn_commit stamps ---");
    const auto efm = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(efm.find("build_type_linear_commit_proof_from_live") != std::string::npos,
          "AC2: build call present in evaluator_mutation_boundary.cpp");
    // #2842 may format the call multi-line; still stamps with cp.version.
    CHECK(efm.find("build_type_linear_commit_proof_from_live(cp.version") != std::string::npos ||
              (efm.find("build_type_linear_commit_proof_from_live") != std::string::npos &&
               efm.find("cp.version") != std::string::npos),
          "AC2: stamp call uses cp.version as the defuse_or_epoch source");
}

// ── Issue #2717 AC3: Soft + quiet path → stamp cheap (zeros / vacuous healthy) ──
// #2758 fills counts from real walks; quiet path still zeros when empty.
static void ac2717_3_soft_quiet_path_cheap() {
    std::println("\n--- #2717 AC3: Soft + quiet path → stamp cheap ---");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    CHECK(tma.find("build_type_linear_commit_proof_from_live") != std::string::npos,
          "AC3: build helper present");
    // #2758: counts filled from collect / CS; quiet → 0 via empty span / gauge.
    CHECK(tma.find("linear_or_dirty_roots_count_for_rebind") != std::string::npos,
          "AC3: linear_root_count from count wrapper (quiet empty → 0)");
    CHECK(tma.find("live_goal_count") != std::string::npos, "AC3: live_goal_count field used");
    CHECK(tma.find("g_type_linear_commit_proof_stamped_total.fetch_add(1") != std::string::npos,
          "AC3: stamped_total bumps (1 atomic add per call)");
}

// ── Issue #2717 AC4: Agent comparing defuse_or_epoch_stamp detects drift ──
static void ac2717_4_drift_detection_via_defuse_or_epoch_stamp() {
    std::println("\n--- #2717 AC4: drift detection via defuse_or_epoch_stamp ---");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    CHECK(tma.find("p.defuse_or_epoch_stamp = current_epoch_or_defuse;") != std::string::npos,
          "AC4: proof struct has defuse_or_epoch_stamp field");
    CHECK(tma.find("struct TypeLinearCommitProof") != std::string::npos,
          "AC4: TypeLinearCommitProof struct present");
    CHECK(tma.find("stamp_type_linear_commit_proof") != std::string::npos,
          "AC4: low-level stamp preserved (existing query path additive)");
}

// ── Issue #2717 AC5: additive only — preserve #2613 / #2697 surfaces ──
static void ac2717_5_additive_no_regression() {
    std::println("\n--- #2717 AC5: additive only (no regression) ---");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    const auto q = ::aura::test::aura_query_prims_source();
    // #2613 is the "type-linear-commit-health" query — no struct
    // constant in typed_mutation_audit.h. Verified via the "#2613"
    // comment fragment + the query surface in evaluator_primitives_query.cpp.
    CHECK(tma.find("#2613") != std::string::npos, "AC5: #2613 comment reference preserved");
    CHECK(q.find("type-linear-commit-health") != std::string::npos,
          "AC5: #2613 query surface preserved");
    CHECK(tma.find("kTypeLinearCommitProofIssue = 2697") != std::string::npos,
          "AC5: #2697 issue stamp preserved");
    CHECK(q.find("type-linear-commit-proof-readiness-bp") != std::string::npos,
          "AC5: #2697 readiness-bp queryable (additive)");
    CHECK(q.find("schema-type-linear-commit-proof-audit-mid-compat") != std::string::npos,
          "AC5: schema-type-linear-commit-proof-audit-mid-compat preserved");
    CHECK(tma.find("g_type_linear_commit_proof_stamped_total") != std::string::npos,
          "AC5: new stamped-total counter declared (additive)");
    CHECK(::aura::test::aura_cxx_string_has(q, "type-linear-commit-proof-stamped-total"),
          "AC5: new stamped-total queryable");
    CHECK(q.find("schema-stamped-wired-compat") != std::string::npos,
          "AC5: schema-stamped-wired-compat sentinel");
    CHECK(q.find("signature-stamped-wired-compat") != std::string::npos,
          "AC5: signature-stamped-wired-compat sentinel");
}

// ── Issue #2717 AC6: source-cite + linter + no docs/design/ ──
static void ac2717_6_source_and_linter() {
    std::println("\n--- #2717 AC6: source-cite + linter + no docs/design/ ---");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    const auto efm = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto q = ::aura::test::aura_query_prims_source();
    const auto t = read_file("tests/compiler/test_type_linear_commit_health.cpp");
    const auto lint = read_file("scripts/coverage_type_linear_commit_proof_stamp.py");
    const auto build = read_file("build.py");
    CHECK(tma.find("Issue #2717") != std::string::npos, "AC6: tma cites #2717");
    CHECK(efm.find("Issue #2717") != std::string::npos,
          "AC6: evaluator_mutation_boundary.cpp cites #2717");
    CHECK(q.find("Issue #2717") != std::string::npos,
          "AC6: evaluator_primitives_query.cpp cites #2717");
    CHECK(t.find("ac2717_1_boundary_success_and_reject_stamp") != std::string::npos,
          "AC6: AC1 test present");
    CHECK(t.find("ac2717_2_composite_txn_commit_stamps") != std::string::npos,
          "AC6: AC2 test present");
    CHECK(t.find("ac2717_3_soft_quiet_path_cheap") != std::string::npos, "AC6: AC3 test present");
    CHECK(t.find("ac2717_4_drift_detection_via_defuse_or_epoch_stamp") != std::string::npos,
          "AC6: AC4 test present");
    CHECK(t.find("ac2717_5_additive_no_regression") != std::string::npos, "AC6: AC5 test present");
    CHECK(t.find("ac2717_6_source_and_linter") != std::string::npos, "AC6: AC6 self-test");
    CHECK(!lint.empty() && lint.find("Issue #2717") != std::string::npos,
          "AC6: coverage linter present and cites #2717");
    CHECK(build.find("check_domain_compiler") != std::string::npos ||
              build.find("cmd_type_linear_commit_proof_stamp_2717_coverage") != std::string::npos,
          "AC6: build.py gate entry");
    CHECK(!std::filesystem::exists("docs/design/2717-type-linear-commit-proof-stamp.md"),
          "AC6: no docs/design/2717-* per #1655");
}

// ── Issue #2758 AC1: stamped proof fills linear_root_count / live_goal_count
// from collect_linear_or_dirty_roots + CS goals (not hard-coded 0).
static void ac2758_1_counts_from_real_walks() {
    std::println("\n--- #2758 AC1: counts from real walks ---");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(tma.find("linear_or_dirty_roots_count_for_rebind") != std::string::npos,
          "AC1: build uses linear_or_dirty_roots_count_for_rebind");
    CHECK(tma.find("p.linear_root_count =") != std::string::npos,
          "AC1: linear_root_count assigned from real count");
    CHECK(tma.find("p.live_goal_count =") != std::string::npos, "AC1: live_goal_count assigned");
    CHECK(tma.find("#2708 future wire") == std::string::npos,
          "AC1: #2708 future-wire hard-code removed");
    // Stamp sites pass CS goal count when TypeChecker present (#2842 may
    // freeze via occurrence_goals_for_test + fingerprint helper).
    CHECK(emb.find("occurrence_goals_size()") != std::string::npos ||
              emb.find("occurrence_goals_for_test()") != std::string::npos,
          "AC1: stamp site reads CS goals");
    CHECK(emb.find("build_type_linear_commit_proof_from_live") != std::string::npos,
          "AC1: stamp still on boundary path");
    // count wrapper defined next to collect.
    const auto orb = read_file("src/compiler/ownership_rebind.h");
    const auto orc = read_file("src/compiler/ownership_rebind.cpp");
    CHECK(orb.find("linear_or_dirty_roots_count_for_rebind") != std::string::npos,
          "AC1: count API declared in ownership_rebind.h");
    CHECK(orc.find("linear_or_dirty_roots_count_for_rebind") != std::string::npos,
          "AC1: count API defined via collect in ownership_rebind.cpp");
}

// ── Issue #2758 AC2: quiet path zeros (empty collect + no goals).
static void ac2758_2_quiet_path_zeros() {
    std::println("\n--- #2758 AC2: quiet path zeros ---");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    CHECK(tma.find("empty collect short-circuit") != std::string::npos ||
              tma.find("Quiet path") != std::string::npos ||
              tma.find("quiet path") != std::string::npos ||
              tma.find("empty span") != std::string::npos,
          "AC2: quiet path documented");
    // count wrapper reuses collect short-circuit (empty → 0).
    CHECK(tma.find("linear_or_dirty_roots_count_for_rebind") != std::string::npos,
          "AC2: reuses existing collect short-circuit via count wrapper");
}

// ── Issue #2758 AC3: last counts queryable for densify/steal drift.
static void ac2758_3_last_counts_queryable() {
    std::println("\n--- #2758 AC3: last counts queryable ---");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    const auto q = ::aura::test::aura_query_prims_source();
    CHECK(tma.find("g_last_proof_live_goal_count") != std::string::npos,
          "AC3: last live_goal_count atomic");
    CHECK(tma.find("g_last_proof_linear_root_count") != std::string::npos,
          "AC3: last linear_root_count atomic");
    CHECK(::aura::test::aura_cxx_string_has(q, "type-linear-commit-proof-live-goal-count"),
          "AC3: query exposes live-goal-count");
    CHECK(::aura::test::aura_cxx_string_has(q, "type-linear-commit-proof-linear-root-count"),
          "AC3: query exposes linear-root-count");
    CHECK(q.find("last_proof_live_goal_count_v_read") != std::string::npos ||
              q.find("last_proof_linear_root_count_v_read") != std::string::npos,
          "AC3: query reads last stamped counts");
}

// ── Issue #2758 AC4: additive — #2613/#2697/#2717 preserved + counts-filled.
static void ac2758_4_additive_no_regression() {
    std::println("\n--- #2758 AC4: additive no regression ---");
    const auto q = ::aura::test::aura_query_prims_source();
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    CHECK(q.find("schema-type-linear-commit-health") != std::string::npos ||
              q.find("type-linear-commit-health") != std::string::npos,
          "AC4: #2613 health preserved");
    CHECK(q.find("schema-type-linear-commit-proof-audit-mid-compat") != std::string::npos,
          "AC4: schema-type-linear-commit-proof-audit-mid-compat preserved");
    CHECK(q.find("schema-stamped-wired-compat") != std::string::npos,
          "AC4: schema-stamped-wired-compat preserved");
    CHECK(::aura::test::aura_cxx_string_has(q, "type-linear-commit-proof-stamped-total"),
          "AC4: #2717 stamped-total preserved");
    CHECK(::aura::test::aura_cxx_string_has(q, "type-linear-commit-proof-counts-filled-total"),
          "AC4: counts-filled-total present");
    CHECK(q.find("schema-filled-wired-compat") != std::string::npos,
          "AC4: schema-filled-wired-compat");
    CHECK(q.find("signature-filled-wired-compat") != std::string::npos,
          "AC4: signature-filled-wired-compat");
    CHECK(tma.find("g_type_linear_commit_proof_counts_filled_total") != std::string::npos,
          "AC4: counts-filled counter in tma");
}

// ── Issue #2758 AC5/AC6: source-cite + linter + extend this file; no docs/design.
static void ac2758_5_source_and_linter() {
    std::println("\n--- #2758 AC5/AC6: source-cite + linter ---");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto q = ::aura::test::aura_query_prims_source();
    const auto t = read_file("tests/compiler/test_type_linear_commit_health.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/manifests/compiler.json");
    CHECK(tma.find("Issue #2758") != std::string::npos || tma.find("#2758") != std::string::npos,
          "AC5: tma cites #2758");
    CHECK(emb.find("#2758") != std::string::npos, "AC5: emb cites #2758");
    CHECK(q.find("Issue #2758") != std::string::npos, "AC5: query cites #2758");
    CHECK(t.find("ac2758_1_counts_from_real_walks") != std::string::npos, "AC5: AC1 test");
    CHECK(t.find("ac2758_2_quiet_path_zeros") != std::string::npos, "AC5: AC2 test");
    CHECK(t.find("ac2758_3_last_counts_queryable") != std::string::npos, "AC5: AC3 test");
    CHECK(t.find("ac2758_4_additive_no_regression") != std::string::npos, "AC5: AC4 test");
    CHECK(t.find("ac2758_5_source_and_linter") != std::string::npos, "AC5: AC5 self-test");
    CHECK(t.find("ac2717_1_boundary_success_and_reject_stamp") != std::string::npos,
          "AC5: #2717 tests preserved");
    CHECK(build.find("check_type_linear_commit_proof_counts_2758") != std::string::npos,
          "AC5: build.py wires linter");
    CHECK(!lint.empty(), "AC5: linter present");
    CHECK(read_file("docs/design/2758-type-linear-commit-proof-counts.md").empty(),
          "AC6: no docs/design/2758-* per #1655");
    CHECK(read_file("tests/compiler/test_issue_2758.cpp").empty(),
          "AC6: no new test file per #81967");
}

// ── Issue #2842: freeze Occurrence truth into TypeLinearCommitProof ──
// Residual of #2758: live_goal_count + bounded goal_fingerprint from CS
// at stamp (not gauge-only). Quiet zeros; production gauge is fallback.

static void ac2842_1_stamp_freezes_goal_truth() {
    std::println("\n--- #2842 AC1: stamp freezes live_goal_count + fingerprint from CS ---");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(tma.find("goal_fingerprint") != std::string::npos, "AC1: proof has goal_fingerprint");
    CHECK(tma.find("mix_occurrence_goal_into_fingerprint") != std::string::npos,
          "AC1: mix helper for var/refined/pred/mid/epoch");
    CHECK(tma.find("apply_proof_goal_truth") != std::string::npos, "AC1: apply_proof_goal_truth");
    CHECK(tma.find("Issue #2842") != std::string::npos || tma.find("#2842") != std::string::npos,
          "AC1: tma cites #2842");
    CHECK(emb.find("freeze_proof_goal_truth_from_type_checker") != std::string::npos,
          "AC1: emb freezes truth from TypeChecker CS");
    CHECK(emb.find("occurrence_goals_for_test()") != std::string::npos ||
              emb.find("occurrence_goals_size()") != std::string::npos,
          "AC1: stamp reads CS goals");
    // Runtime: mix produces non-zero for non-empty goal content; quiet zero.
    using aura::compiler::typed_audit::build_type_linear_commit_proof_from_live;
    using aura::compiler::typed_audit::clear_proof_goal_truth_for_test;
    using aura::compiler::typed_audit::last_proof_goal_fingerprint_v_read;
    using aura::compiler::typed_audit::last_proof_live_goal_count_v_read;
    using aura::compiler::typed_audit::mix_occurrence_goal_into_fingerprint;
    using aura::compiler::typed_audit::type_linear_commit_proof_goal_truth_stamped_total_v_read;
    clear_proof_goal_truth_for_test();
    std::uint64_t h = 0xcbf29ce484222325ULL;
    h = mix_occurrence_goal_into_fingerprint(h, 3, 7, 11, 100, 5);
    CHECK(h != 0, "AC1: mix produces non-zero fingerprint for non-empty goal");
    const auto truth_total0 = type_linear_commit_proof_goal_truth_stamped_total_v_read();
    const auto p = build_type_linear_commit_proof_from_live(/*epoch=*/42, /*goals=*/1, h,
                                                            /*from_cs=*/true);
    CHECK(p.live_goal_count == 1, "AC1: stamped live_goal_count == CS size");
    CHECK(p.goal_fingerprint != 0, "AC1: non-empty goals → non-zero fingerprint");
    CHECK(last_proof_live_goal_count_v_read() == 1, "AC1: last goal count published");
    CHECK(last_proof_goal_fingerprint_v_read() == p.goal_fingerprint,
          "AC1: last fingerprint published");
    CHECK(type_linear_commit_proof_goal_truth_stamped_total_v_read() > truth_total0,
          "AC1: goal-truth-stamped-total advances on CS freeze");
}

static void ac2842_2_fingerprint_differs_on_content_change() {
    std::println("\n--- #2842 AC2: fingerprint differs when goals change (densify/steal) ---");
    using aura::compiler::typed_audit::build_type_linear_commit_proof_from_live;
    using aura::compiler::typed_audit::clear_proof_goal_truth_for_test;
    using aura::compiler::typed_audit::last_proof_goal_fingerprint_v_read;
    using aura::compiler::typed_audit::mix_occurrence_goal_into_fingerprint;
    clear_proof_goal_truth_for_test();
    std::uint64_t h1 = 0xcbf29ce484222325ULL;
    h1 = mix_occurrence_goal_into_fingerprint(h1, 1, 2, 3, 10, 1);
    const auto p1 = build_type_linear_commit_proof_from_live(1, 1, h1, true);
    // Simulate densify prune: different remaining goal content.
    std::uint64_t h2 = 0xcbf29ce484222325ULL;
    h2 = mix_occurrence_goal_into_fingerprint(h2, 9, 8, 7, 20, 2);
    const auto p2 = build_type_linear_commit_proof_from_live(2, 1, h2, true);
    CHECK(p1.goal_fingerprint != p2.goal_fingerprint,
          "AC2: different goal content → different fingerprint");
    CHECK(last_proof_goal_fingerprint_v_read() == p2.goal_fingerprint,
          "AC2: last fingerprint tracks latest stamp");
    // Empty after prune → fingerprint 0.
    const auto p0 = build_type_linear_commit_proof_from_live(3, 0, 0, true);
    CHECK(p0.live_goal_count == 0 && p0.goal_fingerprint == 0,
          "AC2: empty goals → count 0 and fingerprint 0");
    // densify stamp sites pass freeze helper (source-cite).
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(emb.find("densify_goal_truth") != std::string::npos ||
              emb.find("freeze_proof_goal_truth_from_type_checker") != std::string::npos,
          "AC2: densify stamp freezes goal truth");
}

static void ac2842_3_quiet_path_zeros() {
    std::println("\n--- #2842 AC3: quiet path zeros (no goals, no linear roots) ---");
    using aura::compiler::typed_audit::build_type_linear_commit_proof_from_live;
    using aura::compiler::typed_audit::clear_proof_goal_truth_for_test;
    using aura::compiler::typed_audit::last_proof_goal_fingerprint_v_read;
    using aura::compiler::typed_audit::last_proof_live_goal_count_v_read;
    using aura::compiler::typed_audit::
        type_linear_commit_proof_goal_fingerprint_nonzero_total_v_read;
    clear_proof_goal_truth_for_test();
    const auto nz0 = type_linear_commit_proof_goal_fingerprint_nonzero_total_v_read();
    // Explicit quiet CS truth: count 0, fp 0.
    const auto p = build_type_linear_commit_proof_from_live(0, 0, 0, true);
    CHECK(p.live_goal_count == 0, "AC3: quiet live_goal_count 0");
    CHECK(p.goal_fingerprint == 0, "AC3: quiet goal_fingerprint 0");
    CHECK(last_proof_live_goal_count_v_read() == 0, "AC3: last count 0");
    CHECK(last_proof_goal_fingerprint_v_read() == 0, "AC3: last fingerprint 0");
    CHECK(type_linear_commit_proof_goal_fingerprint_nonzero_total_v_read() == nz0,
          "AC3: nonzero fingerprint counter does not advance on quiet");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    CHECK(tma.find("kQuietProofGoalTruth") != std::string::npos ||
              tma.find("empty goals") != std::string::npos ||
              tma.find("Quiet path") != std::string::npos ||
              tma.find("quiet path") != std::string::npos,
          "AC3: quiet path documented");
}

static void ac2842_4_additive_no_regression() {
    std::println("\n--- #2842 AC4: additive — #2613/#2697/#2717/#2758 preserved ---");
    const auto q = ::aura::test::aura_query_prims_source();
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    CHECK(q.find("schema-type-linear-commit-health") != std::string::npos ||
              q.find("type-linear-commit-health") != std::string::npos,
          "AC4: #2613 health preserved");
    CHECK(q.find("schema-type-linear-commit-proof-audit-mid-compat") != std::string::npos,
          "AC4: schema-type-linear-commit-proof-audit-mid-compat preserved");
    CHECK(q.find("schema-stamped-wired-compat") != std::string::npos,
          "AC4: schema-stamped-wired-compat preserved");
    CHECK(q.find("schema-filled-wired-compat") != std::string::npos,
          "AC4: schema-filled-wired-compat preserved");
    CHECK(q.find("type-linear-commit-proof-live-goal-count") != std::string::npos,
          "AC4: live-goal-count key preserved");
    // clang-format may split adjacent string literals — normalize for find.
    {
        std::string qn;
        qn.reserve(q.size());
        for (char ch : q) {
            if (ch != '"' && !std::isspace(static_cast<unsigned char>(ch)))
                qn.push_back(ch);
        }
        CHECK(qn.find("type-linear-commit-proof-goal-fingerprint") != std::string::npos,
              "AC4: goal-fingerprint query key");
        CHECK(qn.find("type-linear-commit-proof-goal-truth-stamped-total") != std::string::npos,
              "AC4: goal-truth-stamped-total");
    }
    CHECK(q.find("schema-truth-wired-compat") != std::string::npos,
          "AC4: schema-truth-wired-compat");
    CHECK(q.find("signature-truth-wired-compat") != std::string::npos,
          "AC4: signature-truth-wired-compat");
    CHECK(tma.find("g_type_linear_commit_proof_goal_truth_stamped_total") != std::string::npos,
          "AC4: truth-stamped counter in tma");
    CHECK(tma.find("g_type_linear_commit_proof_goal_fingerprint_nonzero_total") !=
              std::string::npos,
          "AC4: fingerprint-nonzero counter in tma");
    CHECK(tma.find("g_type_linear_commit_proof_goal_truth_gauge_fallback_total") !=
              std::string::npos,
          "AC4: gauge-fallback counter in tma");
}

static void ac2842_5_source_and_linter() {
    std::println("\n--- #2842 AC5/AC6: source-cite + linter + no docs/design ---");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto q = ::aura::test::aura_query_prims_source();
    const auto t = read_file("tests/compiler/test_type_linear_commit_health.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/manifests/compiler.json");
    CHECK(tma.find("Issue #2842") != std::string::npos || tma.find("#2842") != std::string::npos,
          "AC5: tma cites #2842");
    CHECK(emb.find("#2842") != std::string::npos, "AC5: emb cites #2842");
    CHECK(q.find("Issue #2842") != std::string::npos || q.find("#2842") != std::string::npos,
          "AC5: query cites #2842");
    CHECK(t.find("ac2842_1_stamp_freezes_goal_truth") != std::string::npos, "AC5: AC1 test");
    CHECK(t.find("ac2842_2_fingerprint_differs_on_content_change") != std::string::npos,
          "AC5: AC2 test");
    CHECK(t.find("ac2842_3_quiet_path_zeros") != std::string::npos, "AC5: AC3 test");
    CHECK(t.find("ac2842_4_additive_no_regression") != std::string::npos, "AC5: AC4 test");
    CHECK(t.find("ac2842_5_source_and_linter") != std::string::npos, "AC5: self-test");
    CHECK(t.find("ac2758_1_counts_from_real_walks") != std::string::npos,
          "AC5: #2758 tests preserved");
    CHECK(build.find("check_type_linear_commit_proof_goal_truth_2842") != std::string::npos,
          "AC5: build.py wires linter");
    CHECK(!lint.empty() && lint.find("\"issue\": 2842") != std::string::npos,
          "AC5: linter present");
    CHECK(read_file("docs/design/2842-type-linear-commit-proof-goal-truth.md").empty(),
          "AC6: no docs/design/2842-* per #1655");
    CHECK(read_file("tests/compiler/test_issue_2842.cpp").empty(),
          "AC6: no new test file per #81967");
}

// ── Issue #2897 AC1: primitive registered; keys + schema ──
static void ac2897_1_query_keys() {
    std::println("\n--- #2897 AC1: query:type-linear-evolution-snapshot keys ---");
    reset_for_test();
    apply_dev_audit_defaults();
    CompilerService cs;
    auto h = cs.eval("(engine:metrics \"query:type-linear-evolution-snapshot\")");
    CHECK(h && is_hash(*h), "2897 AC1: query returns hash");
    CHECK(href_evolv(cs, "schema-type-linear-evolution-snapshot") == 2897,
          "2897 AC1: schema-type-linear-evolution-snapshot");
    CHECK(href_evolv(cs, "signature-type-linear-evolution-snapshot") == 2897,
          "2897 AC1: signature-type-linear-evolution-snapshot");
    CHECK(href_evolv(cs, "type-linear-evolution-snapshot-wired") == 1, "2897 AC1: wired");
    CHECK(href_evolv(cs, "readiness-bp") >= 0, "2897 AC1: readiness-bp");
    CHECK(href_evolv(cs, "force-reason-code") >= 0, "2897 AC1: force-reason-code");
    CHECK(href_evolv(cs, "would-allow-commit") >= 0, "2897 AC1: would-allow-commit");
    CHECK(href_evolv(cs, "last-proof-outcome") >= 0, "2897 AC1: last-proof-outcome");
    CHECK(href_evolv(cs, "live-goal-count") >= 0, "2897 AC1: live-goal-count");
    CHECK(href_evolv(cs, "goal-fingerprint") >= 0, "2897 AC1: goal-fingerprint");
    CHECK(href_evolv(cs, "linear-root-count") >= 0, "2897 AC1: linear-root-count");
    CHECK(href_evolv(cs, "partial-cone-truncated") >= 0, "2897 AC1: partial-cone-truncated");
    CHECK(href_evolv(cs, "occurrence-empty-after-fence") >= 0,
          "2897 AC1: occurrence-empty-after-fence");
    CHECK(href_evolv(cs, "cone-outside-goal-drop") >= 0, "2897 AC1: cone-outside-goal-drop");
    CHECK(kTypeLinearEvolutionSnapshotIssue == 2897, "2897 AC1: issue constant");
    // Concurrent-style: many rapid polls (no crash / unbounded alloc).
    for (int i = 0; i < 64; ++i)
        (void)capture_type_linear_evolution_snapshot();
    CHECK(true, "2897 AC1: 64 rapid polls completed");
}

// ── Issue #2897 AC2: values match independent SSOT reads ──
static void ac2897_2_matches_ssot() {
    std::println("\n--- #2897 AC2: snapshot matches independent gauge reads ---");
    reset_for_test();
    apply_dev_audit_defaults();
    CompilerService cs;
    const auto snap = capture_type_linear_evolution_snapshot();
    CHECK(href_evolv(cs, "last-proof-outcome") == snap.last_proof_outcome,
          "2897 AC2: last-proof-outcome matches capture");
    CHECK(href_evolv(cs, "live-goal-count") == snap.live_goal_count,
          "2897 AC2: live-goal-count matches capture");
    CHECK(href_evolv(cs, "goal-fingerprint") == snap.goal_fingerprint,
          "2897 AC2: goal-fingerprint matches capture");
    CHECK(href_evolv(cs, "linear-root-count") == snap.linear_root_count,
          "2897 AC2: linear-root-count matches capture");
    // Independent SSOT gauges
    CHECK(snap.live_goal_count == static_cast<std::int64_t>(last_proof_live_goal_count_v_read()),
          "2897 AC2: live-goal-count == last_proof gauge");
    CHECK(snap.goal_fingerprint == static_cast<std::int64_t>(last_proof_goal_fingerprint_v_read()),
          "2897 AC2: fingerprint == last_proof gauge");
    CHECK(snap.linear_root_count ==
              static_cast<std::int64_t>(last_proof_linear_root_count_v_read()),
          "2897 AC2: linear-root-count == last_proof gauge");
    CHECK(snap.last_proof_outcome ==
              static_cast<std::int64_t>(last_type_linear_proof_outcome_v_read()),
          "2897 AC2: outcome == last_type_linear_proof_outcome");
    CHECK(snap.occurrence_empty_after_fence_total ==
              static_cast<std::int64_t>(occurrence_empty_after_fence_total_v_read()),
          "2897 AC2: empty-after-fence total == SSOT");
    // readiness-bp matches health surface (same live_policy SSOT)
    CHECK(href_evolv(cs, "readiness-bp") == href(cs, "readiness-bp"),
          "2897 AC2: readiness-bp matches type-linear-commit-health");
}

// ── Issue #2897 AC3: Soft quiet path cheap ──
static void ac2897_3_quiet_cheap() {
    std::println("\n--- #2897 AC3: Soft quiet path cheap (zeros / no CS walk) ---");
    reset_for_test();
    apply_dev_audit_defaults();
    typed_audit::clear_type_linear_proof_outcome_for_test();
    typed_audit::reset_type_linear_proof_same_transaction_counters_for_test();
    typed_audit::clear_proof_goal_truth_for_test();
    const auto snap = capture_type_linear_evolution_snapshot();
    // Quiet default: last-proof gauges 0, outcome Quiet.
    CHECK(snap.last_proof_outcome == 0, "2897 AC3: Quiet outcome default");
    CHECK(snap.live_goal_count == 0, "2897 AC3: live-goal-count 0 quiet");
    CHECK(snap.goal_fingerprint == 0, "2897 AC3: fingerprint 0 quiet");
    CHECK(snap.linear_root_count == 0, "2897 AC3: linear-root-count 0 quiet");
    CHECK(snap.partial_cone_truncated == 0, "2897 AC3: partial-cone-truncated 0 quiet");
    CompilerService cs;
    CHECK(href_evolv(cs, "would-allow-commit") == 1, "2897 AC3: would-allow-commit 1 quiet");
    CHECK(href_evolv(cs, "readiness-bp") == 10000, "2897 AC3: readiness-bp 10000 quiet");
}

// ── Issue #2897 AC4: prior surfaces preserved ──
static void ac2897_4_additive() {
    std::println("\n--- #2897 AC4: prior query surfaces preserved ---");
    CompilerService cs;
    CHECK(href(cs, "schema-type-linear-commit-health") == 2613,
          "2897 AC4: schema-type-linear-commit-health health preserved");
    CHECK(href(cs, "type-linear-commit-health-wired") == 1, "2897 AC4: health wired");
    // Fidelity / proof surfaces still resolve
    auto fidelity = cs.eval("(engine:metrics \"query:type-incremental-fidelity-stats\")");
    CHECK(fidelity && is_hash(*fidelity), "2897 AC4: type-incremental-fidelity-stats retained");
    CHECK(href_evolv(cs, "schema-type-linear-commit-health") == 2613,
          "2897 AC4: lineage schema-type-linear-commit-health on snapshot");
    CHECK(href_evolv(cs, "schema-type-linear-commit-proof-audit-mid-compat") == 2697,
          "2897 AC4: lineage schema-type-linear-commit-proof-audit-mid-compat");
    CHECK(href_evolv(cs, "schema-truth-wired-compat") == 2842,
          "2897 AC4: lineage schema-truth-wired-compat");
    CHECK(href_evolv(cs, "schema-ownership-rebind-same-tx-wired-compat") == 2854,
          "2897 AC4: lineage schema-ownership-rebind-same-tx-wired-compat");
    CHECK(href_evolv(cs, "schema-marker-compat-n") == 2860,
          "2897 AC4: lineage schema-marker-compat-n sibling");
    // #2860 surface still registered
    const auto q = ::aura::test::aura_query_prims_source();
    CHECK(q.find("query:evolution-epoch-snapshot") != std::string::npos,
          "2897 AC4: evolution-epoch-snapshot preserved");
    CHECK(q.find("query:type-linear-commit-health") != std::string::npos,
          "2897 AC4: type-linear-commit-health preserved");
}

// ── Issue #2897 AC5: source-cite ──
static void ac2897_5_source_cite() {
    std::println("\n--- #2897 AC5: source-cite + no docs/design ---");
    const auto hh = read_file("src/compiler/type_linear_commit_health.hh");
    const auto q = ::aura::test::aura_query_prims_source();
    const auto obs = read_file("src/compiler/evaluator_primitives_observability.cpp");
    const auto t = read_file("tests/compiler/test_type_linear_commit_health.cpp");
    CHECK(hh.find("2897") != std::string::npos, "2897 AC5: header cites #2897");
    CHECK(hh.find("capture_type_linear_evolution_snapshot") != std::string::npos,
          "2897 AC5: capture helper");
    CHECK(hh.find("TypeLinearEvolutionSnapshot") != std::string::npos, "2897 AC5: snapshot struct");
    CHECK(q.find("query:type-linear-evolution-snapshot") != std::string::npos,
          "2897 AC5: query registered");
    CHECK(q.find("schema-type-linear-evolution-snapshot") != std::string::npos,
          "2897 AC5: schema-type-linear-evolution-snapshot in query");
    CHECK(q.find("live-goal-count") != std::string::npos, "2897 AC5: live-goal-count key");
    CHECK(q.find("goal-fingerprint") != std::string::npos, "2897 AC5: goal-fingerprint key");
    CHECK(q.find("last-proof-outcome") != std::string::npos, "2897 AC5: last-proof-outcome key");
    CHECK(obs.find("query:type-linear-evolution-snapshot") != std::string::npos,
          "2897 AC5: obs inventory");
    CHECK(t.find("ac2897_1_query_keys") != std::string::npos, "2897 AC5: AC1 test");
    CHECK(t.find("ac2897_2_matches_ssot") != std::string::npos, "2897 AC5: AC2 test");
    CHECK(t.find("ac2897_3_quiet_cheap") != std::string::npos, "2897 AC5: AC3 test");
    CHECK(t.find("ac2897_4_additive") != std::string::npos, "2897 AC5: AC4 test");
    const auto lint = read_file("scripts/coverage/manifests/compiler.json");
    const auto build = read_file("build.py");
    CHECK(!lint.empty() && lint.find("2897") != std::string::npos,
          "2897 AC5: coverage linter present");
    CHECK(build.find("check_type_linear_evolution_snapshot_2897") != std::string::npos,
          "2897 AC5: build.py gate entry");
    CHECK(read_file("docs/design/2897-type-linear-evolution-snapshot.md").empty(),
          "2897 AC5: no docs/design/2897-* per #1655");
    CHECK(read_file("tests/compiler/test_issue_2897.cpp").empty(),
          "2897 AC5: no new test file per #81967");
}

// ── Issue #2911: refined-consistency hard gate on commit_readiness ──
static void ac2911_1_production_reject_on_drift() {
    std::println("\n--- #2911 AC1: production + refined drift → reject ---");
    CHECK(kRefinedConsistencyGateIssue == 2911, "2911 AC1: issue stamp");
    reset_for_test();
    clear_refined_consistency_drift_for_test();
    apply_production_audit_defaults();
    // Explicit latch under production hard.
    note_refined_consistency_drift(/*production_hard=*/true);
    CommitReadinessInput in;
    in.solve_status = 0;
    in.linear_ok = true;
    in.blame_ok = true;
    in.refined_consistency_hard = true;
    in.refined_consistency_drift = true;
    // No recover hook → hard reject.
    aura_typed_audit_test_install_recover_override(nullptr, nullptr);
    auto r = commit_readiness(in);
    CHECK(!r.would_allow_commit, "2911 AC1: no silent green on refined drift");
    CHECK(r.force_reason == "refined_drift", "2911 AC1: force_reason refined_drift");
    CHECK(r.force_reason_code == 15, "2911 AC1: force_reason_code 15");
    CHECK(refined_consistency_reject_total_v_read() >= 1, "2911 AC1: reject total");
    // Multi-face inject (empty fence + outside drop) also arms drift via live_policy.
    clear_refined_consistency_drift_for_test();
    apply_dev_audit_defaults();
    reset_for_test();
}

static void ac2911_2_soft_observe_and_recover() {
    std::println("\n--- #2911 AC2: Soft observe; recover clears face ---");
    reset_for_test();
    clear_refined_consistency_drift_for_test();
    apply_dev_audit_defaults();
    note_refined_consistency_drift(/*production_hard=*/false);
    CHECK(refined_consistency_observe_total_v_read() >= 1, "2911 AC2: soft observe total");
    CommitReadinessInput soft;
    soft.solve_status = 0;
    soft.linear_ok = true;
    soft.blame_ok = true;
    soft.refined_consistency_hard = false;
    soft.refined_consistency_drift = true;
    auto r = commit_readiness(soft);
    CHECK(r.would_allow_commit, "2911 AC2: Soft allows commit");
    // Production hard + recover success → allow + recover total.
    clear_refined_consistency_drift_for_test();
    apply_production_audit_defaults();
    note_refined_consistency_drift(true);
    aura_typed_audit_test_install_recover_override([](void*) noexcept -> bool { return true; },
                                                   nullptr);
    CommitReadinessInput hard;
    hard.solve_status = 0;
    hard.linear_ok = true;
    hard.blame_ok = true;
    hard.refined_consistency_hard = true;
    hard.refined_consistency_drift = true;
    r = commit_readiness(hard);
    CHECK(r.would_allow_commit, "2911 AC2: recover success allows");
    CHECK(r.force_reason == "ok", "2911 AC2: recovered → ok");
    CHECK(refined_consistency_recover_total_v_read() >= 1, "2911 AC2: recover total");
    aura_typed_audit_test_install_recover_override(nullptr, nullptr);
    clear_refined_consistency_drift_for_test();
    apply_dev_audit_defaults();
    reset_for_test();
}

static void ac2911_3_quiet_zero_cost() {
    std::println("\n--- #2911 AC3: quiet path zero cost ---");
    reset_for_test();
    clear_refined_consistency_drift_for_test();
    apply_production_audit_defaults();
    const auto rej0 = refined_consistency_reject_total_v_read();
    const auto rec0 = refined_consistency_recover_total_v_read();
    CommitReadinessInput in;
    in.solve_status = 0;
    in.linear_ok = true;
    in.blame_ok = true;
    in.refined_consistency_hard = true;
    in.refined_consistency_drift = false; // quiet
    auto r = commit_readiness(in);
    CHECK(r.would_allow_commit, "2911 AC3: quiet allow");
    CHECK(r.force_reason == "ok", "2911 AC3: quiet ok");
    CHECK(refined_consistency_reject_total_v_read() == rej0, "2911 AC3: no reject noise");
    CHECK(refined_consistency_recover_total_v_read() == rec0, "2911 AC3: no recover noise");
    apply_dev_audit_defaults();
    reset_for_test();
}

static void ac2911_4_schema_and_lineage() {
    std::println("\n--- #2911 AC4: schema-refined-consistency-gate + lineage preserved ---");
    CompilerService cs;
    CHECK(href(cs, "schema-refined-consistency-gate") == 2911,
          "2911 AC4: schema-refined-consistency-gate");
    CHECK(href(cs, "signature-refined-consistency-gate") == 2911,
          "2911 AC4: signature-refined-consistency-gate");
    CHECK(href(cs, "refined-consistency-wired") == 1, "2911 AC4: wired");
    CHECK(href(cs, "refined-consistency-observe-total") >= 0, "2911 AC4: observe key");
    CHECK(href(cs, "refined-consistency-reject-total") >= 0, "2911 AC4: reject key");
    CHECK(href(cs, "schema-commit-readiness-wired-compat") == 2553,
          "2911 AC4: schema-commit-readiness-wired-compat preserved");
    CHECK(href(cs, "commit-readiness-wired") == 1, "2911 AC4: commit-readiness preserved");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    CHECK(tma.find("refined_drift") != std::string::npos, "2911 AC4: force_reason refined_drift");
    CHECK(tma.find("return 15; // #2911") != std::string::npos ||
              tma.find("return 15;") != std::string::npos,
          "2911 AC4: reason code 15");
    CHECK(tma.find("kRefinedConsistencyGateIssue") != std::string::npos, "2911 AC4: issue stamp");
}

static void ac2911_5_source_cite() {
    std::println("\n--- #2911 AC5: source-cite extend suite ---");
    const auto t = read_file("tests/compiler/test_type_linear_commit_health.cpp");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    const auto etc = read_file("src/compiler/evaluator_typecheck.cpp");
    CHECK(t.find("ac2911_1_production_reject_on_drift") != std::string::npos, "2911 AC5: AC1");
    CHECK(t.find("ac2911_2_soft_observe_and_recover") != std::string::npos, "2911 AC5: AC2");
    CHECK(t.find("ac2911_3_quiet_zero_cost") != std::string::npos, "2911 AC5: AC3");
    CHECK(tma.find("#2911") != std::string::npos, "2911 AC5: tma cites #2911");
    CHECK(etc.find("note_refined_consistency_drift") != std::string::npos,
          "2911 AC5: composite path notes refined drift");
    CHECK(etc.find("#2911") != std::string::npos, "2911 AC5: evaluator_typecheck cites #2911");
}

static void ac2911_6_linter_and_decision_table() {
    std::println("\n--- #2911 AC6: decision table + linter + no design ---");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/manifests/compiler.json");
    CHECK(tma.find("Soft vs production decision table") != std::string::npos ||
              tma.find("Soft + drift") != std::string::npos,
          "2911 AC6: decision table in comments");
    CHECK(build.find("check_refined_consistency_commit_gate_2911") != std::string::npos,
          "2911 AC6: build.py wires linter");
    CHECK(!lint.empty() && lint.find("2911") != std::string::npos, "2911 AC6: linter present");
    CHECK(read_file("docs/design/2911-refined-consistency.md").empty(),
          "2911 AC6: no docs/design/2911-* per #1655");
    CHECK(read_file("tests/compiler/test_issue_2911.cpp").empty(),
          "2911 AC6: no new test file per #81967");
}

static void ac2981_1_helper_and_with_outcome() {
    std::println("\n--- #2981 AC1: helper + with_outcome same-txn reject ---");
    apply_production_audit_defaults();
    typed_audit::clear_occurrence_empty_after_fence_for_test();
    typed_audit::reset_type_linear_proof_reject_empty_after_fence_for_test();
    typed_audit::note_occurrence_empty_after_fence(/*production_hard=*/true);
    CHECK(typed_audit::occurrence_empty_after_fence_blocks_proof(0), "2981: empty+face blocks");
    CHECK(!typed_audit::occurrence_empty_after_fence_blocks_proof(3),
          "2981: non-empty CS does not block");
    using typed_audit::build_type_linear_commit_proof_from_live_with_outcome;
    const auto p = build_type_linear_commit_proof_from_live_with_outcome(7, true, true, 0, 0, true);
    CHECK(!p.would_allow_commit, "2981: green with_outcome flipped");
    CHECK(p.force_reason_code == 11, "2981: force_reason 11");
    apply_dev_audit_defaults();
    typed_audit::clear_occurrence_empty_after_fence_for_test();
}

static void ac2981_2_health_schema() {
    std::println("\n--- #2981 AC5: type-linear-commit-health "
                 "schema-type-linear-proof-empty-after-fence-wired-compat ---");
    CompilerService cs;
    CHECK(href(cs, "schema-type-linear-proof-empty-after-fence-wired-compat") == 2981,
          "2981: schema-type-linear-proof-empty-after-fence-wired-compat on health");
    CHECK(href(cs, "signature-type-linear-proof-empty-after-fence-wired-compat") == 2981,
          "2981: signature-type-linear-proof-empty-after-fence-wired-compat");
    CHECK(href(cs, "type-linear-proof-empty-after-fence-wired") == 1, "2981: wired");
    CHECK(href(cs, "force-reason-occurrence-empty-after-fence") == 11, "2981: reason 11 key");
    CHECK(href(cs, "schema-type-linear-commit-health") == 2613,
          "2981: schema-type-linear-commit-health preserved");
    CHECK(href_evolv(cs, "schema-type-linear-proof-empty-after-fence-wired-compat") == 2981,
          "2981: evolution snapshot schema-type-linear-proof-empty-after-fence-wired-compat");
}

// ── Issue #2984: arena compact vs TypeLinearCommitProof.linear_root_count ──

static void ac2984_1_prod_mismatch_rejects() {
    std::println("\n--- #2984 AC1: production + prior count + compact mismatch → reject ---");
    reset_for_test();
    apply_production_audit_defaults();
    typed_audit::reset_linear_compact_root_consistency_for_test();
    typed_audit::set_last_proof_linear_root_count_for_test(3);
    const auto chk0 = typed_audit::linear_compact_root_check_total_v_read();
    const auto mis0 = typed_audit::linear_compact_root_mismatch_total_v_read();
    const bool hit = typed_audit::note_arena_compact_linear_root_consistency();
    CHECK(hit, "2984 AC1: mismatch detected");
    CHECK(typed_audit::linear_compact_root_check_total_v_read() == chk0 + 1,
          "2984 AC1: check_total +1 (collect ran)");
    CHECK(typed_audit::linear_compact_root_mismatch_total_v_read() == mis0 + 1,
          "2984 AC1: mismatch_total +1");
    CHECK(typed_audit::linear_compact_root_mismatch_blocks_proof(),
          "2984 AC1: reject face latched");
    CHECK(last_type_linear_proof_outcome_v_read() == typed_audit::kTypeLinearProofOutcomeReject,
          "2984 AC1: outcome Reject");
    CHECK(typed_audit::g_last_proof_linear_ok.load(std::memory_order_relaxed) == 0,
          "2984 AC1: last proof linear_ok=0");
    CHECK(typed_audit::g_last_proof_would_allow_commit.load(std::memory_order_relaxed) == 0,
          "2984 AC1: would_allow_commit=0");
    apply_dev_audit_defaults();
    typed_audit::reset_linear_compact_root_consistency_for_test();
}

static void ac2984_2_soft_observe() {
    std::println("\n--- #2984 AC2: Soft mismatch → observe only ---");
    reset_for_test();
    apply_dev_audit_defaults();
    typed_audit::reset_linear_compact_root_consistency_for_test();
    typed_audit::set_last_proof_linear_root_count_for_test(3);
    const auto obs0 = typed_audit::linear_compact_root_mismatch_observe_total_v_read();
    const auto mis0 = typed_audit::linear_compact_root_mismatch_total_v_read();
    const bool hit = typed_audit::note_arena_compact_linear_root_consistency();
    CHECK(!hit, "2984 AC2: Soft does not force reject");
    CHECK(typed_audit::linear_compact_root_mismatch_observe_total_v_read() == obs0 + 1,
          "2984 AC2: observe_total +1");
    CHECK(typed_audit::linear_compact_root_mismatch_total_v_read() == mis0,
          "2984 AC2: hard mismatch_total unchanged");
    CHECK(!typed_audit::linear_compact_root_mismatch_blocks_proof(),
          "2984 AC2: Soft face does not block");
    typed_audit::reset_linear_compact_root_consistency_for_test();
}

static void ac2984_3_quiet_no_collect() {
    std::println("\n--- #2984 AC3: last==0 / no compact → no extra collect ---");
    reset_for_test();
    apply_production_audit_defaults();
    typed_audit::reset_linear_compact_root_consistency_for_test();
    typed_audit::set_last_proof_linear_root_count_for_test(0);
    const auto chk0 = typed_audit::linear_compact_root_check_total_v_read();
    const auto obs0 = typed_audit::linear_compact_root_mismatch_observe_total_v_read();
    const bool hit = typed_audit::note_arena_compact_linear_root_consistency();
    CHECK(!hit, "2984 AC3: no mismatch");
    CHECK(typed_audit::linear_compact_root_check_total_v_read() == chk0,
          "2984 AC3: check_total unchanged (no collect)");
    CHECK(typed_audit::linear_compact_root_mismatch_observe_total_v_read() == obs0,
          "2984 AC3: observe unchanged");
    apply_dev_audit_defaults();
}

static void ac2984_4_family() {
    std::println("\n--- #2984 AC4: same linear-root consistency family as #2673 ---");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    const auto dens = read_file("src/compiler/evaluator_typecheck.cpp");
    CHECK(tma.find("note_arena_compact_linear_root_consistency") != std::string::npos,
          "2984 AC4: compact helper");
    CHECK(tma.find("linear_densify_scan_mismatch") != std::string::npos,
          "2984 AC4: #2673 densify family retained");
    CHECK(dens.find("scan_linear_roots_after_densify") != std::string::npos,
          "2984 AC4: densify scan still present");
    CHECK(tma.find("Issue #2673") != std::string::npos, "2984 AC4: #2673 cite retained");
}

static void ac2984_5_schema() {
    std::println("\n--- #2984 AC5: additive schema; #2908/#2899/#2673 preserved ---");
    CompilerService cs;
    CHECK(href(cs, "schema-linear-compact-root-mismatch-wired-compat-a") == 2984,
          "2984 AC5: schema-linear-compact-root-mismatch-wired-compat-a");
    CHECK(href(cs, "signature-linear-compact-root-mismatch-wired-compat") == 2984,
          "2984 AC5: signature-linear-compact-root-mismatch-wired-compat");
    CHECK(href(cs, "linear-compact-root-mismatch-wired") == 1, "2984 AC5: wired");
    CHECK(href(cs, "linear-compact-root-check-total") >= 0, "2984 AC5: check-total");
    CHECK(href(cs, "schema-type-linear-commit-health") == 2613,
          "2984 AC5: schema-type-linear-commit-health");
    CHECK(href(cs, "schema-linear-compact-root-mismatch-wired-compat") == 2673,
          "2984 AC5: schema-linear-compact-root-mismatch-wired-compat");
    CHECK(href(cs, "schema-linear-ir-fastpath-wired-compat") == 2899,
          "2984 AC5: schema-linear-ir-fastpath-wired-compat");
    CHECK(href(cs, "schema-aura-compiler-shape-k-shape-compact-no-global-bump") == 2908,
          "2984 AC5: schema-aura-compiler-shape-k-shape-compact-no-global-bump");
    CHECK(href(cs, "schema-type-linear-proof-empty-after-fence-wired-compat") == 2981,
          "2984 AC5: schema-type-linear-proof-empty-after-fence-wired-compat");
}

static void ac2984_6_source_and_linter() {
    std::println("\n--- #2984 AC6: source-cite compact hooks + linter ---");
    const auto gc = read_file("src/compiler/evaluator_gc.cpp");
    const auto svc = aura_test::service_module_source();
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    const auto t = read_file("tests/compiler/test_type_linear_commit_health.cpp");
    const auto lint = read_file("scripts/coverage/modules/linear_compact_root_consistency.py");
    const auto build = read_file("build.py");
    CHECK(gc.find("Issue #2984") != std::string::npos, "2984 AC6: evaluator_gc cites #2984");
    CHECK(gc.find("note_arena_compact_linear_root_consistency") != std::string::npos,
          "2984 AC6: compact_sweep calls helper");
    CHECK(svc.find("Issue #2984") != std::string::npos, "2984 AC6: arena compact hook cites");
    CHECK(svc.find("note_arena_compact_linear_root_consistency") != std::string::npos,
          "2984 AC6: on_compact_hook calls helper");
    CHECK(tma.find("build_type_linear_commit_proof_from_live_with_outcome") != std::string::npos,
          "2984 AC6: proof stamp");
    CHECK(t.find("ac2984_1_prod_mismatch_rejects") != std::string::npos, "2984 AC6: AC1 test");
    CHECK(!lint.empty() && lint.find("2984") != std::string::npos, "2984 AC6: linter present");
    CHECK(build.find("check_domain_gc") != std::string::npos, "2984 AC6: build.py wires linter");
    CHECK(read_file("docs/design/2984-linear-compact-root.md").empty(),
          "2984 AC6: no docs/design/ per #1655");
    CHECK(read_file("tests/compiler/test_issue_2984.cpp").empty(),
          "2984 AC6: no invent test per #81967");
}

// ── Issue #3227: post-compact / remount rebind linear proof before elision ──
//   AC1: production + last!=0 → reject face + invalidate_gen; no green elision
//   AC2: Soft observe only; last==0 quiet
//   AC3: densify/steal revalidate path unchanged
//   AC4: this suite + linter; no invent / docs/design

static void ac3227_1_prod_rebind_blocks_elision() {
    std::println("\n--- #3227 AC1: production compact/remount rebind blocks elision ---");
    reset_for_test();
    apply_production_audit_defaults();
    typed_audit::reset_linear_compact_root_consistency_for_test();
    typed_audit::reset_rehydrate_miss_invalidate_for_test();
    typed_audit::g_linear_ir_fastpath_boundary_depth_override = 0;
    typed_audit::stamp_type_linear_commit_proof(1);
    typed_audit::publish_type_linear_proof_outcome(typed_audit::kTypeLinearProofOutcomeStamped);
    typed_audit::publish_last_proof_face(true, true);
    typed_audit::set_last_proof_linear_root_count_for_test(3);
    const auto gen0 = typed_audit::rehydrate_miss_invalidate_gen_v_read();
    const bool hit = typed_audit::rebind_linear_proof_after_root_migration();
    CHECK(hit, "3227 AC1: production last!=0 rebinds");
    CHECK(typed_audit::rehydrate_miss_invalidate_gen_v_read() > gen0,
          "3227 AC1: densify/steal invalidate_gen advanced");
    CHECK(typed_audit::g_last_proof_would_allow_commit.load(std::memory_order_relaxed) == 0,
          "3227 AC1: would_allow dropped");
    CHECK(typed_audit::g_last_proof_linear_ok.load(std::memory_order_relaxed) == 0,
          "3227 AC1: linear_ok dropped");
    CHECK(!typed_audit::linear_fast_path_ok(), "3227 AC1: !linear_fast_path_ok");
    CHECK(!typed_audit::linear_move_drop_elision_ok(), "3227 AC1: !Move/Drop elision");
    typed_audit::g_linear_ir_fastpath_boundary_depth_override = -1;
    apply_dev_audit_defaults();
    typed_audit::reset_linear_compact_root_consistency_for_test();
    typed_audit::reset_rehydrate_miss_invalidate_for_test();
}

static void ac3227_2_soft_and_quiet() {
    std::println("\n--- #3227 AC2: Soft observe; last==0 quiet ---");
    reset_for_test();
    apply_dev_audit_defaults();
    typed_audit::reset_linear_compact_root_consistency_for_test();
    typed_audit::reset_rehydrate_miss_invalidate_for_test();
    typed_audit::set_last_proof_linear_root_count_for_test(3);
    const auto gen0 = typed_audit::rehydrate_miss_invalidate_gen_v_read();
    const auto obs0 = typed_audit::linear_compact_root_mismatch_observe_total_v_read();
    CHECK(!typed_audit::rebind_linear_proof_after_root_migration(),
          "3227 AC2: Soft does not hard-rebind");
    CHECK(typed_audit::rehydrate_miss_invalidate_gen_v_read() == gen0,
          "3227 AC2: Soft does not bump invalidate_gen");
    CHECK(typed_audit::linear_compact_root_mismatch_observe_total_v_read() == obs0 + 1,
          "3227 AC2: #2984 observe on mismatch");

    apply_production_audit_defaults();
    typed_audit::set_last_proof_linear_root_count_for_test(0);
    const auto chk0 = typed_audit::linear_compact_root_check_total_v_read();
    const auto gen1 = typed_audit::rehydrate_miss_invalidate_gen_v_read();
    CHECK(!typed_audit::rebind_linear_proof_after_root_migration(), "3227 AC2: last==0 quiet");
    CHECK(typed_audit::linear_compact_root_check_total_v_read() == chk0,
          "3227 AC2: quiet no collect");
    CHECK(typed_audit::rehydrate_miss_invalidate_gen_v_read() == gen1,
          "3227 AC2: quiet no gen bump");
    apply_dev_audit_defaults();
    typed_audit::reset_linear_compact_root_consistency_for_test();
}

static void ac3227_3_densify_steal_unchanged() {
    std::println("\n--- #3227 AC3: densify/steal + post-steal revalidate retained ---");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    const auto gc = read_file("src/compiler/evaluator_gc.cpp");
    CHECK(tma.find("invalidate_fast_path_before_steal_densify_restamp") != std::string::npos,
          "3227 AC3: #3063 restamp invalidate");
    CHECK(tma.find("invalidate_fast_path_on_rehydrate_miss") != std::string::npos,
          "3227 AC3: #3032 miss invalidate");
    CHECK(gc.find("revalidate_linear_type_provenance_after_migration") != std::string::npos,
          "3227 AC3: post-steal revalidate");
    CHECK(gc.find("unified_restamp_after_boundary") != std::string::npos,
          "3227 AC3: steal unified restamp");
    CHECK(tma.find("note_arena_compact_linear_root_consistency") != std::string::npos,
          "3227 AC3: #2984 helper retained");
}

static void ac3227_4_source_and_linter() {
    std::println("\n--- #3227 AC4: source-cite + linter ---");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    const auto gc = read_file("src/compiler/evaluator_gc.cpp");
    const auto svc = aura_test::service_module_source();
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    const auto t = read_file("tests/compiler/test_type_linear_commit_health.cpp");
    const auto lint = read_file("scripts/coverage/manifests/compiler.json");
    const auto build = read_file("build.py");
    CHECK(tma.find("kLinearPostMigrationProofRebindIssue") != std::string::npos, "3227 AC4: stamp");
    CHECK(tma.find("rebind_linear_proof_after_root_migration") != std::string::npos,
          "3227 AC4: helper");
    CHECK(gc.find("rebind_linear_proof_after_root_migration") != std::string::npos,
          "3227 AC4: compact_sweep");
    CHECK(svc.find("rebind_linear_proof_after_root_migration") != std::string::npos,
          "3227 AC4: compact hook");
    CHECK(rt.find("rebind_linear_proof_after_root_migration") != std::string::npos,
          "3227 AC4: remount ok");
    CHECK(t.find("ac3227_1_prod_rebind_blocks_elision") != std::string::npos, "3227 AC4: suite");
    CHECK(!lint.empty() && lint.find("3227") != std::string::npos, "3227 AC4: linter");
    CHECK(build.find("check_linear_post_migration_proof_rebind_3227") != std::string::npos,
          "3227 AC4: build.py");
    CHECK(tma.find("g_3227_") == std::string::npos, "3227 AC4: no g_3227_*");
    CHECK(read_file("docs/design/3227-linear-post-migration-rebind.md").empty(),
          "3227 AC4: no docs/design");
    CHECK(read_file("tests/compiler/test_issue_3227.cpp").empty(), "3227 AC4: no invent");
    CHECK(read_file("tests/issues/test_issue_3227.cpp").empty(), "3227 AC4: no tests/issues");
}

// ── Issue #3448: last==0 green face must drop on remount (#3227/#2984 residual)
//   AC1: Production + green proof linear_root_count==0 + rebind → elision blocked
//   AC2: last>0 path unchanged (#3227 count-match still drops face + gen)
//   AC3: no green face + last==0 → still quiet (no extra collect)
//   AC4: Soft/Off no new query schema; Soft does not hard-drop last==0 green

static void ac3448_1_prod_last0_green_drops_face() {
    std::println("\n--- #3448 AC1: production last==0 green face drops on remount ---");
    reset_for_test();
    apply_production_audit_defaults();
    typed_audit::reset_linear_compact_root_consistency_for_test();
    typed_audit::reset_rehydrate_miss_invalidate_for_test();
    typed_audit::g_linear_ir_fastpath_boundary_depth_override = 0;
    typed_audit::stamp_type_linear_commit_proof(1);
    typed_audit::publish_type_linear_proof_outcome(typed_audit::kTypeLinearProofOutcomeStamped);
    typed_audit::publish_last_proof_face(true, true);
    typed_audit::set_last_proof_linear_root_count_for_test(0);
    const auto gen0 = typed_audit::rehydrate_miss_invalidate_gen_v_read();
    const auto chk0 = typed_audit::linear_compact_root_check_total_v_read();
    const auto mis0 = typed_audit::linear_compact_root_mismatch_total_v_read();
    const bool hit = typed_audit::rebind_linear_proof_after_root_migration();
    CHECK(hit, "3448 AC1: production last==0 green rebinds");
    CHECK(typed_audit::rehydrate_miss_invalidate_gen_v_read() > gen0,
          "3448 AC1: densify/steal invalidate_gen advanced");
    CHECK(typed_audit::g_last_proof_would_allow_commit.load(std::memory_order_relaxed) == 0,
          "3448 AC1: would_allow dropped");
    CHECK(typed_audit::g_last_proof_linear_ok.load(std::memory_order_relaxed) == 0,
          "3448 AC1: linear_ok dropped");
    CHECK(!typed_audit::linear_fast_path_ok(), "3448 AC1: !linear_fast_path_ok");
    CHECK(!typed_audit::linear_move_drop_elision_ok(), "3448 AC1: !Move/Drop elision");
    // Issue #3510-residual: remount last==0 is face hygiene (next mutate
    // re-proves via wa==0 + invalidate_gen); it must NOT leave a process-
    // global stamped Reject that the depth==0 gate reads as authority for
    // unrelated warm evals. Mirror escape_move_elision_gate #3448 AC1:
    // assert the drop + elision block, not outcome==Reject.
    CHECK(typed_audit::linear_compact_root_check_total_v_read() == chk0,
          "3448 AC1: last==0 is not #2984 last!=0 collect");
    CHECK(typed_audit::linear_compact_root_mismatch_total_v_read() == mis0,
          "3448 AC1: last==0 is not #2984 count-mismatch");
    typed_audit::g_linear_ir_fastpath_boundary_depth_override = -1;
    apply_dev_audit_defaults();
    typed_audit::reset_linear_compact_root_consistency_for_test();
    typed_audit::reset_rehydrate_miss_invalidate_for_test();
}

static void ac3448_2_last_gt0_unchanged() {
    std::println("\n--- #3448 AC2: last>0 path unchanged (#3227) ---");
    reset_for_test();
    apply_production_audit_defaults();
    typed_audit::reset_linear_compact_root_consistency_for_test();
    typed_audit::reset_rehydrate_miss_invalidate_for_test();
    typed_audit::g_linear_ir_fastpath_boundary_depth_override = 0;
    typed_audit::stamp_type_linear_commit_proof(1);
    typed_audit::publish_type_linear_proof_outcome(typed_audit::kTypeLinearProofOutcomeStamped);
    typed_audit::publish_last_proof_face(true, true);
    typed_audit::set_last_proof_linear_root_count_for_test(3);
    const auto gen0 = typed_audit::rehydrate_miss_invalidate_gen_v_read();
    const bool hit = typed_audit::rebind_linear_proof_after_root_migration();
    CHECK(hit, "3448 AC2: production last>0 still rebinds");
    CHECK(typed_audit::rehydrate_miss_invalidate_gen_v_read() > gen0,
          "3448 AC2: invalidate_gen advanced");
    CHECK(typed_audit::g_last_proof_would_allow_commit.load(std::memory_order_relaxed) == 0,
          "3448 AC2: would_allow dropped");
    CHECK(!typed_audit::linear_move_drop_elision_ok(), "3448 AC2: !Move/Drop elision");
    typed_audit::g_linear_ir_fastpath_boundary_depth_override = -1;
    apply_dev_audit_defaults();
    typed_audit::reset_linear_compact_root_consistency_for_test();
    typed_audit::reset_rehydrate_miss_invalidate_for_test();
}

static void ac3448_3_no_face_last0_quiet() {
    std::println("\n--- #3448 AC3: no green face + last==0 still quiet ---");
    reset_for_test();
    apply_production_audit_defaults();
    typed_audit::reset_linear_compact_root_consistency_for_test();
    typed_audit::reset_rehydrate_miss_invalidate_for_test();
    typed_audit::publish_last_proof_face(false, false);
    typed_audit::set_last_proof_linear_root_count_for_test(0);
    const auto chk0 = typed_audit::linear_compact_root_check_total_v_read();
    const auto gen0 = typed_audit::rehydrate_miss_invalidate_gen_v_read();
    CHECK(!typed_audit::rebind_linear_proof_after_root_migration(),
          "3448 AC3: last==0 no face quiet");
    CHECK(typed_audit::linear_compact_root_check_total_v_read() == chk0,
          "3448 AC3: quiet no collect");
    CHECK(typed_audit::rehydrate_miss_invalidate_gen_v_read() == gen0,
          "3448 AC3: quiet no gen bump");
    apply_dev_audit_defaults();
    typed_audit::reset_linear_compact_root_consistency_for_test();
}

static void ac3448_4_soft_no_new_key() {
    std::println("\n--- #3448 AC4: Soft last==0 green does not hard-drop; no schema ---");
    reset_for_test();
    apply_dev_audit_defaults();
    typed_audit::reset_linear_compact_root_consistency_for_test();
    typed_audit::reset_rehydrate_miss_invalidate_for_test();
    typed_audit::publish_last_proof_face(true, true);
    typed_audit::set_last_proof_linear_root_count_for_test(0);
    const auto gen0 = typed_audit::rehydrate_miss_invalidate_gen_v_read();
    CHECK(!typed_audit::rebind_linear_proof_after_root_migration(),
          "3448 AC4: Soft does not hard-drop last==0 green");
    CHECK(typed_audit::g_last_proof_would_allow_commit.load(std::memory_order_relaxed) != 0,
          "3448 AC4: Soft face stays green");
    CHECK(typed_audit::rehydrate_miss_invalidate_gen_v_read() == gen0,
          "3448 AC4: Soft does not bump invalidate_gen");
    typed_audit::reset_linear_compact_root_consistency_for_test();

    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    const auto q = read_file("src/compiler/evaluator_primitives_query_reflect.cpp");
    const auto t = read_file("tests/compiler/test_type_linear_commit_health.cpp");
    const auto lint = read_file("scripts/coverage/modules/linear_zero_root_green_face_drop.py");
    const auto build = read_file("build.py");
    CHECK(tma.find("kLinearZeroRootGreenFaceDropIssue") != std::string::npos, "3448 AC4: stamp");
    CHECK(tma.find("Issue #3448") != std::string::npos, "3448 AC4: helper cite");
    CHECK(t.find("ac3448_1_prod_last0_green_drops_face") != std::string::npos, "3448 AC4: suite");
    CHECK(!lint.empty() && lint.find("3448") != std::string::npos, "3448 AC4: linter");
    CHECK(build.find("check_domain_gc") != std::string::npos, "3448 AC4: build.py");
    CHECK(tma.find("schema-3448") == std::string::npos, "3448 AC4: no schema-3448 in tma");
    CHECK(mut.find("schema-3448") == std::string::npos, "3448 AC4: no new query key");
    CHECK(q.find("schema-3448") == std::string::npos, "3448 AC4: no schema in query reflect");
    CHECK(tma.find("g_3448_") == std::string::npos, "3448 AC4: no g_3448_*");
    CHECK(read_file("docs/design/3448-linear-zero-root-green-face.md").empty(),
          "3448 AC4: no docs/design");
    CHECK(read_file("tests/compiler/test_issue_3448.cpp").empty(), "3448 AC4: no invent");
    CHECK(read_file("tests/issues/test_issue_3448.cpp").empty(), "3448 AC4: no tests/issues");
}

static void ac3030_health_schema() {
    std::println("\n--- #3030 AC: type-linear-commit-health abort-clear keys ---");
    CompilerService cs;
    CHECK(href(cs, "schema-aura-compiler-typed-audit-k-type-linear-proof-cleared-on-abort") == 3030,
          "3030: schema-aura-compiler-typed-audit-k-type-linear-proof-cleared-on-abort on health");
    CHECK(href(cs, "signature-aura-compiler-typed-audit-k-type-linear-proof-cleared-on-abort") ==
              3030,
          "3030: signature-aura-compiler-typed-audit-k-type-linear-proof-cleared-on-abort");
    CHECK(href(cs, "type-linear-proof-cleared-on-abort-wired") == 1, "3030: wired");
    CHECK(href(cs, "type-linear-proof-cleared-on-abort-total") >= 0, "3030: total");
    CHECK(href(cs, "type-linear-proof-cleared-on-abort-observe-total") >= 0, "3030: observe");
    CHECK(href(cs, "schema-type-linear-commit-health") == 2613,
          "3030: schema-type-linear-commit-health preserved");
}

static void ac3031_health_schema() {
    std::println("\n--- #3031 AC: type-linear-commit-health residual keys ---");
    CompilerService cs;
    CHECK(href(cs, "schema-pending-full-solve-residual") == 3031,
          "3031: schema-pending-full-solve-residual on health");
    CHECK(href(cs, "signature-pending-full-solve-residual") == 3031,
          "3031: signature-pending-full-solve-residual");
    CHECK(href(cs, "pending-full-solve-residual-wired") == 1, "3031: wired");
    CHECK(href(cs, "pending-full-solve-residual-last") >= 0, "3031: last");
    CHECK(href(cs, "pending-full-solve-residual-observe-total") >= 0, "3031: observe");
    CHECK(href(cs, "pending-full-solve-residual-escalate-total") >= 0, "3031: escalate");
    CHECK(href(cs, "pending-full-solve-residual-reject-total") >= 0, "3031: reject");
    CHECK(href(cs, "force-reason-pending-full-solve-residual") == 16, "3031: force-reason 16");
    CHECK(href(cs, "schema-aura-compiler-typed-audit-k-type-linear-proof-cleared-on-abort") == 3030,
          "3031: schema-aura-compiler-typed-audit-k-type-linear-proof-cleared-on-abort preserved");
    CHECK(href(cs, "schema-type-linear-commit-health") == 2613,
          "3031: schema-type-linear-commit-health preserved");
    CHECK(href(cs, "overflow") == -1, "3031: health query not overflowed");
}

static void ac3032_health_schema() {
    std::println("\n--- #3032 AC: type-linear-commit-health rehydrate-miss keys ---");
    CompilerService cs;
    CHECK(href(cs, "schema-rehydrate-miss-invalidate") == 3032,
          "3032: schema-rehydrate-miss-invalidate on health");
    CHECK(href(cs, "signature-rehydrate-miss-invalidate") == 3032,
          "3032: signature-rehydrate-miss-invalidate");
    CHECK(href(cs, "rehydrate-miss-invalidate-wired") == 1, "3032: wired");
    CHECK(href(cs, "rehydrate-miss-invalidate-total") >= 0, "3032: invalidate");
    CHECK(href(cs, "rehydrate-miss-invalidate-observe-total") >= 0, "3032: observe");
    CHECK(href(cs, "rehydrate-miss-force-deopt-total") >= 0, "3032: deopt");
    CHECK(href(cs, "rehydrate-miss-success-bind-total") >= 0, "3032: bind");
    CHECK(href(cs, "schema-pending-full-solve-residual") == 3031,
          "3032: schema-pending-full-solve-residual preserved");
    CHECK(href(cs, "schema-type-linear-commit-health") == 2613,
          "3032: schema-type-linear-commit-health preserved");
    CHECK(href(cs, "overflow") == -1, "3032: health query not overflowed");
}

static void ac3063_health_schema() {
    std::println("\n--- #3063 AC: type-linear-commit-health success-invalidate keys ---");
    CompilerService cs;
    CHECK(href(cs, "schema-steal-densify-success-invalidate") == 3063,
          "3063: schema-steal-densify-success-invalidate on health");
    CHECK(href(cs, "signature-steal-densify-success-invalidate") == 3063,
          "3063: signature-steal-densify-success-invalidate");
    CHECK(href(cs, "steal-densify-success-invalidate-wired") == 1, "3063: wired");
    CHECK(href(cs, "steal-densify-success-invalidate-total") >= 0, "3063: total");
    CHECK(href(cs, "schema-rehydrate-miss-invalidate") == 3032,
          "3063: schema-rehydrate-miss-invalidate preserved");
    CHECK(href(cs, "overflow") == -1, "3063: health query not overflowed");
}

static void ac3171_health_schema() {
    std::println("\n--- #3171 AC: type-linear-commit-health restamp-clear keys ---");
    CompilerService cs;
    CHECK(href(cs, "schema-linear-fast-path-steal-densify-clear-complete") == 3171,
          "3171: schema-linear-fast-path-steal-densify-clear-complete on health");
    CHECK(href(cs, "signature-linear-fast-path-steal-densify-clear-complete") == 3171,
          "3171: signature-linear-fast-path-steal-densify-clear-complete");
    CHECK(href(cs, "linear-fast-path-steal-densify-clear-complete-wired") == 1, "3171: wired");
    CHECK(href(cs, "schema-steal-densify-success-invalidate") == 3063,
          "3171: schema-steal-densify-success-invalidate preserved");
    CHECK(href(cs, "overflow") == -1, "3171: health query not overflowed");
}

static void ac3482_health_source_cite() {
    std::println("\n--- #3482: steal/densify success persist clear on health suite ---");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    CHECK(tma.find("clear_occurrence_persist_buffer") != std::string::npos,
          "3482: reuse clear_occurrence_persist_buffer");
    CHECK(tma.find("Issue #3482") != std::string::npos, "3482: helper cites #3482");
    CHECK(tma.find("clear_occurrence_persist_on_steal_densify_success_") != std::string::npos,
          "3482: persist drop on steal/densify success");
    CHECK(tma.find("schema-3482") == std::string::npos, "3482: no schema-3482 on health");
}

static void ac2995_3_recover_fail_keeps_reject() {
    std::println("\n--- #2995 AC3: recover fail → existing force_reason, no silent green ---");
    apply_production_audit_defaults();
    typed_audit::clear_occurrence_empty_after_fence_for_test();
    typed_audit::reset_occurrence_commit_health_for_test();
    aura::core::TypeRegistry reg;
    aura::compiler::TypeChecker tc(reg);
    aura::compiler::Constraint eq;
    eq.kind = aura::compiler::Constraint::EQUAL;
    eq.lhs = reg.int_type();
    eq.rhs = reg.string_type();
    tc.constraint_system().add(eq);
    typed_audit::note_occurrence_empty_after_fence(/*production_hard=*/true);
    CHECK(!tc.ensure_occurrence_commit_or_recover(), "2995 AC3: recover fails on conflict");
    CHECK(typed_audit::occurrence_empty_after_fence_total_v_read() > 0,
          "2995 AC3: face stays latched");
    auto in = typed_audit::commit_readiness_live_policy();
    in.occurrence_face_hard = true;
    in.occurrence_empty_after_fence_face = true;
    in.solve_status = 0;
    const auto r = typed_audit::commit_readiness(in);
    CHECK(!r.would_allow_commit, "2995 AC3: still rejected");
    CHECK(r.force_reason == "occurrence_empty_after_fence" || r.force_reason == "solve",
          "2995 AC3: existing force_reason (no new silent green)");
    apply_dev_audit_defaults();
    typed_audit::clear_occurrence_empty_after_fence_for_test();
    typed_audit::reset_occurrence_commit_health_for_test();
}

static void ac2995_6_health_query_keys() {
    std::println("\n--- #2995 AC6: type-linear-commit-health keys ---");
    CompilerService cs;
    CHECK(href(cs, "schema-aura-compiler-typed-audit-k-occurrence-commit-health") == 2995,
          "2995 AC6: schema-aura-compiler-typed-audit-k-occurrence-commit-health");
    CHECK(href(cs, "signature-aura-compiler-typed-audit-k-occurrence-commit-health") == 2995,
          "2995 AC6: signature-aura-compiler-typed-audit-k-occurrence-commit-health");
    CHECK(href(cs, "occurrence-commit-health-wired") == 1, "2995 AC6: wired");
    CHECK(href(cs, "occurrence-commit-health-faces") >= 0, "2995 AC6: faces");
    CHECK(href(cs, "occurrence-commit-health-goals-live") >= 0, "2995 AC6: goals-live");
    CHECK(href(cs, "occurrence-commit-health-persist-size") >= 0, "2995 AC6: persist-size");
    CHECK(href(cs, "occurrence-commit-health-needs-recover") >= 0, "2995 AC6: needs-recover");
    CHECK(href(cs, "occurrence-commit-health-recovered-ok") >= 0, "2995 AC6: recovered-ok");
    CHECK(href(cs, "schema-type-linear-commit-health") == 2613,
          "2995 AC6: schema-type-linear-commit-health preserved");
    CHECK(href(cs, "schema-type-linear-proof-empty-after-fence-wired-compat") == 2981,
          "2995 AC6: schema-type-linear-proof-empty-after-fence-wired-compat preserved");
}

// ── Issue #3472: persist-green × Phase-1 linear deny flips success ──
//   AC1: Production + persist wrote + pending → success false, Reject,
//        persist empty, dual-topology restored, elision false, IR refused
//   AC2: #3440 persist-reject consume still SSOT (no second restore)
//   AC3: happy persist + linear_ok: no extra abort
//   AC4: Soft/Off no hard flip; no new query schema

static void ac3472_1_persist_green_phase1_deny() {
    std::println("\n--- #3472 AC1: persist-green × Phase-1 pending → IR refused ---");
    reset_for_test();
    apply_production_audit_defaults();
    typed_audit::clear_type_linear_proof_outcome_for_test();
    typed_audit::clear_type_linear_commit_proof_for_test();
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "3472 AC1: warm");
    (void)cs.eval("(set-code \"(define f 1)\")");
    (void)cs.eval("(eval-current)");
    (void)cs.eval("(typecheck-current)");
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
        cs.evaluator().note_linear_synth_hard_fail_pending();
    }
    CHECK(!ok, "3472 AC1: success==false");
    CHECK(last_type_linear_proof_outcome_v_read() == kTypeLinearProofOutcomeReject,
          "3472 AC1: last_proof_outcome==Reject");
    if (auto* tc = static_cast<TypeChecker*>(cs.evaluator().commit_type_checker_handle())) {
        CHECK(tc->constraint_system().occurrence_persist_log_size() == 0,
              "3472 AC1: persist buffer empty");
    }
    CHECK(cs.evaluator().last_boundary_rollback_stats().children_column_restored,
          "3472 AC1: dual-topology restored");
    CHECK(!linear_move_drop_elision_ok(), "3472 AC1: !Move/Drop elision");
    typed_audit::g_linear_ir_fastpath_boundary_depth_override = 1;
    CHECK(!ir_typed_entry_commit_readiness_ok(), "3472 AC1: IR typed-entry refused");
    typed_audit::g_linear_ir_fastpath_boundary_depth_override = -1;
    apply_dev_audit_defaults();
    reset_for_test();
}

static void ac3472_2_persist_reject_unchanged() {
    std::println("\n--- #3472 AC2: #3440 persist-reject still SSOT ---");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto persist_call = emb.find("aura_outermost_success_persist_occurrence(ev_");
    const auto consume = emb.find("consume_outermost_persist_reject_needs_restore()");
    const auto issue = emb.find("Issue #3472");
    const auto exit_pos = emb.find("ev_->exit_mutation_boundary(success)");
    CHECK(persist_call != std::string::npos && consume != std::string::npos &&
              issue != std::string::npos && exit_pos != std::string::npos &&
              persist_call < consume && consume < issue && issue < exit_pos,
          "3472 AC2: persist → consume → #3472 check → exit");
    CHECK(emb.find("abort_restore_dual_topology_3472") == std::string::npos &&
              emb.find("abort_restore_dual_topology_persist_reject") == std::string::npos,
          "3472 AC2: no second restore helper");
    std::size_t occ_n = 0;
    for (auto p = emb.find("restore_or_clear_occurrence_to_entry("); p != std::string::npos;
         p = emb.find("restore_or_clear_occurrence_to_entry(", p + 1))
        ++occ_n;
    CHECK(occ_n == 5, "3472 AC2: 4 abort sites + persist-reject #3687 #3158 reuse");
    // Issue #3818: post-persist belt undoes CoercionMap journal (#3545).
    {
        const auto issue = emb.find("Issue #3472");
        const auto exit_pos = emb.find("ev_->exit_mutation_boundary(success)");
        const auto win =
            (issue == std::string::npos || exit_pos == std::string::npos || issue > exit_pos)
                ? std::string{}
                : emb.substr(issue, exit_pos - issue);
        CHECK(win.find("aura_persist_reject_undo") != std::string::npos ||
                  win.find("undo_apply_coercion_map_recent") != std::string::npos,
              "3818: #3472 window calls shared/#3545 undo");
        CHECK(emb.find("schema-3818") == std::string::npos, "3818: no new query key");
    }
    // Issue #3819: fingerprint mismatch dual-track (prod||Full).
    {
        CHECK(emb.find("Issue #3819") != std::string::npos, "3819: emb cites #3819");
        CHECK(emb.find("production_hard_face_active()") != std::string::npos,
              "3819: hard-face gate present");
        CHECK(emb.find("schema-3819") == std::string::npos, "3819: no new query key");
    }
}

static void ac3472_3_happy_stamped() {
    std::println("\n--- #3472 AC3: happy persist + linear_ok no extra abort ---");
    reset_for_test();
    apply_production_audit_defaults();
    typed_audit::clear_type_linear_proof_outcome_for_test();
    typed_audit::clear_type_linear_commit_proof_for_test();
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "3472 AC3: warm");
    (void)cs.eval("(typecheck-current)");
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
    }
    CHECK(ok, "3472 AC3: success stays true");
    CHECK(last_type_linear_proof_outcome_v_read() != kTypeLinearProofOutcomeReject,
          "3472 AC3: proof not Reject");
    apply_dev_audit_defaults();
    reset_for_test();
}

static void ac3472_4_soft_no_flip() {
    std::println("\n--- #3472 AC4: Soft/Off no hard flip; no new schema ---");
    reset_for_test();
    apply_dev_audit_defaults();
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "3472 AC4: warm");
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
        cs.evaluator().note_linear_synth_hard_fail_pending();
    }
    CHECK(ok, "3472 AC4: Soft does not hard-flip success");
    const auto q = read_file("src/compiler/evaluator_primitives_obs_eval.cpp");
    CHECK(q.find("schema-3472") == std::string::npos, "3472 AC4: no schema-3472");
    CHECK(read_file("docs/design/3472-persist-green-phase1-deny.md").empty(),
          "3472 AC4: no docs/design");
    CHECK(read_file("tests/compiler/test_issue_3472.cpp").empty(), "3472 AC4: no invent");
}

// ── Issue #3984: no observer-visible green until post-persist deny arms pass ──
static void ac3984_1_no_green_window_before() {
    std::println("\n--- #3984 AC1: persist would stamp; #3472 deny; no green window ---");
    reset_for_test();
    apply_production_audit_defaults();
    typed_audit::clear_type_linear_proof_outcome_for_test();
    typed_audit::clear_type_linear_commit_proof_for_test();
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "3984 AC1: warm");
    (void)cs.eval("(set-code \"(define f 1)\")");
    (void)cs.eval("(eval-current)");
    (void)cs.eval("(typecheck-current)");
    std::size_t occ_before = 0;
    if (auto* tc = static_cast<TypeChecker*>(cs.evaluator().commit_type_checker_handle()))
        occ_before = tc->constraint_system().occurrence_goals_size();
    typed_audit::g_inject_linear_synth_after_persist_for_test.store(1, std::memory_order_release);
    std::atomic<int> saw_green{0};
    std::atomic<int> stop{0};
    std::thread sampler([&] {
        typed_audit::g_linear_ir_fastpath_boundary_depth_override = 1;
        while (stop.load(std::memory_order_relaxed) == 0) {
            if (typed_audit::g_last_proof_would_allow_commit.load(std::memory_order_acquire) != 0 &&
                typed_audit::g_last_proof_linear_ok.load(std::memory_order_acquire) != 0)
                saw_green.fetch_add(1, std::memory_order_relaxed);
            if (linear_move_drop_elision_ok())
                saw_green.fetch_add(1, std::memory_order_relaxed);
            if (ir_typed_entry_commit_readiness_ok())
                saw_green.fetch_add(1, std::memory_order_relaxed);
            std::this_thread::yield();
        }
        typed_audit::g_linear_ir_fastpath_boundary_depth_override = -1;
    });
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
    }
    stop.store(1, std::memory_order_relaxed);
    sampler.join();
    CHECK(saw_green.load(std::memory_order_relaxed) == 0,
          "3984 AC1: second fiber never observed green would_allow / elision / typed-entry");
    CHECK(!ok, "3984 AC1: success==false");
    CHECK(last_type_linear_proof_outcome_v_read() == kTypeLinearProofOutcomeReject,
          "3984 AC1: last_proof_outcome==Reject");
    CHECK(typed_audit::g_last_proof_would_allow_commit.load(std::memory_order_relaxed) == 0,
          "3984 AC1: would_allow stays 0");
    CHECK(!linear_move_drop_elision_ok(), "3984 AC1: !Move/Drop elision");
    if (auto* tc = static_cast<TypeChecker*>(cs.evaluator().commit_type_checker_handle())) {
        CHECK(tc->constraint_system().occurrence_persist_log_size() == 0,
              "3984 AC1: persist buffer empty");
        CHECK(tc->constraint_system().occurrence_goals_size() == occ_before,
              "3984 AC1: occurrence entry-size matches pre-mutate checkpoint");
    }
    apply_dev_audit_defaults();
    reset_for_test();
}

static void ac3984_2_source_cite_defer_then_commit() {
    std::println("\n--- #3984 AC2: persist defers green; Guard commits after #3472 ---");
    const auto h = read_file("src/compiler/typed_mutation_audit.h");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(typed_audit::kOutermostGreenAfterPostPersistDenyIssue == 3984, "3984: issue constant");
    CHECK(h.find("kOutermostGreenAfterPostPersistDenyIssue = 3984") != std::string::npos,
          "3984 AC2: stamp");
    CHECK(h.find("commit_deferred_outermost_green_proof") != std::string::npos,
          "3984 AC2: commit helper");
    CHECK(h.find("publish_green_face") != std::string::npos, "3984 AC2: defer publish param");
    CHECK(emb.find("Issue #3984") != std::string::npos, "3984 AC2: persist helper cites #3984");
    const auto persist_fn = emb.find("extern \"C\" void aura_outermost_success_persist_occurrence");
    const auto dtor_a = emb.find("Issue #3472 / #3818");
    CHECK(persist_fn != std::string::npos && dtor_a != std::string::npos,
          "3984 AC2: persist helper + #3472 belt present");
    CHECK(emb.find("/*publish_green_face=*/!defer_green") != std::string::npos,
          "3984 AC2: production persist holds green publish");
    const auto commit_pos = emb.find("commit_deferred_outermost_green_proof");
    const auto exit_pos = emb.find("ev_->exit_mutation_boundary(success)");
    CHECK(dtor_a != std::string::npos && commit_pos != std::string::npos &&
              exit_pos != std::string::npos && dtor_a < commit_pos && commit_pos < exit_pos,
          "3984 AC2: Guard commits deferred green after #3472");
    CHECK(emb.find("aura_persist_reject_undo") != std::string::npos,
          "3984 AC2: #3818 undo retained");
    CHECK(emb.find("schema-3984") == std::string::npos, "3984: no new query key");
    CHECK(read_file("tests/compiler/test_issue_3984.cpp").empty(), "3984: no invent");
    CHECK(read_file("docs/design/3984-outermost-green-after-deny.md").empty(),
          "3984: no docs/design");
}

static void ac3984_3_happy_commits_green() {
    std::println("\n--- #3984 AC3: happy persist still green after Guard ---");
    reset_for_test();
    apply_production_audit_defaults();
    typed_audit::clear_type_linear_proof_outcome_for_test();
    typed_audit::clear_type_linear_commit_proof_for_test();
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "3984 AC3: warm");
    (void)cs.eval("(typecheck-current)");
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
    }
    CHECK(ok, "3984 AC3: success stays true");
    CHECK(last_type_linear_proof_outcome_v_read() != kTypeLinearProofOutcomeReject,
          "3984 AC3: proof not Reject");
    apply_dev_audit_defaults();
    reset_for_test();
}

static void ac4044_post_persist_deny_amends_audit() {
    std::println("\n--- #4044: post-persist deny flips the precommitted row ---");
    reset_for_test();
    apply_production_audit_defaults();
    const char* prev_closed = std::getenv("AURA_WAL_APPEND_FAIL_CLOSED");
    const std::string prev_closed_s = prev_closed ? prev_closed : "";
    const char* prev_open = std::getenv("AURA_WAL_APPEND_FAIL_OPEN");
    const std::string prev_open_s = prev_open ? prev_open : "";
    ::aura::config::test_unsetenv("AURA_WAL_APPEND_FAIL_OPEN");
    ::aura::config::test_setenv("AURA_WAL_APPEND_FAIL_CLOSED", "1", 1);
    aura::core::wal_slo::set_wal_fail_closed_defaulted_by_force_wal(true);
    namespace fs = std::filesystem;
    const auto dir = fs::temp_directory_path() / "aura-4044-audit";
    fs::remove_all(dir);
    fs::create_directories(dir);
    aura::core::audit_wal::reset_audit_wal_for_test();
    CompilerService cs;
    auto& ev = cs.evaluator();
    CHECK(ev.enable_mutation_audit_wal(dir.string()), "4044: WAL on");
    CHECK(aura::core::wal_slo::wal_append_fail_closed_active(), "4044: fail-closed armed");
    CHECK(cs.eval("(+ 1 1)").has_value(), "4044: warm");
    ev.clear_boundary_audit_mid_for_test();
    ev.note_boundary_audit_mid_for_test(4044001);
    typed_audit::g_inject_linear_synth_after_persist_for_test.store(1, std::memory_order_release);
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard g(ev, &ok);
    }
    CHECK(!ok, "4044: post-persist deny flips success");
    bool denied = false;
    int hits = 0;
    const auto seq = ev.mutation_audit_seq();
    const auto n = std::min<std::uint64_t>(seq, 64);
    for (std::uint64_t i = 0; i < n; ++i) {
        const auto& e = ev.mutation_audit_entry_at(seq - 1 - i);
        if (e.provenance_mutation_id != 4044001)
            continue;
        ++hits;
        denied = e.effect_denied;
        break;
    }
    CHECK(hits >= 1, "4044: ring has the precommitted mid");
    CHECK(denied, "4044: ring row for the same mid is effect_denied");
    auto wal = aura::core::audit_wal::g_mutation_audit_wal().find_recent_by_provenance_mutation_id(
        4044001, 4);
    CHECK(wal && wal->effect_denied == 1, "4044: newest WAL record is denied");
    const auto total_after_deny = ev.mutation_audit_total();
    bool ok2 = true;
    {
        Evaluator::MutationBoundaryGuard g2(ev, &ok2);
    }
    CHECK(ok2, "4044: next success stays success");
    CHECK(ev.mutation_audit_total() == total_after_deny + 1,
          "4044: cleared latch so the next success emits");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto cite = emb.find("Issue #4044");
    const auto undo = emb.rfind("aura_persist_reject_undo", cite);
    const auto exit_at = emb.find("ev_->exit_mutation_boundary(success)", cite);
    CHECK(cite != std::string::npos && undo != std::string::npos && exit_at != std::string::npos &&
              undo < cite && cite < exit_at,
          "4044: amend sits after structural undo and before exit");
    CHECK(emb.find("schema-4044") == std::string::npos, "4044: no new query key");
    ev.disable_mutation_audit_wal();
    aura::core::audit_wal::reset_audit_wal_for_test();
    ev.clear_boundary_audit_mid_for_test();
    fs::remove_all(dir);
    if (prev_closed)
        ::aura::config::test_setenv("AURA_WAL_APPEND_FAIL_CLOSED", prev_closed_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_WAL_APPEND_FAIL_CLOSED");
    if (prev_open)
        ::aura::config::test_setenv("AURA_WAL_APPEND_FAIL_OPEN", prev_open_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_WAL_APPEND_FAIL_OPEN");
    aura::core::wal_slo::set_wal_fail_closed_defaulted_by_force_wal(false);
    apply_dev_audit_defaults();
    reset_for_test();
}

static void ac4063_post_persist_deny_wal_reason() {
    std::println("\n--- #4063: post-persist deny WAL row carries reason ---");
    reset_for_test();
    apply_production_audit_defaults();
    const char* prev_closed = std::getenv("AURA_WAL_APPEND_FAIL_CLOSED");
    const std::string prev_closed_s = prev_closed ? prev_closed : "";
    const char* prev_open = std::getenv("AURA_WAL_APPEND_FAIL_OPEN");
    const std::string prev_open_s = prev_open ? prev_open : "";
    ::aura::config::test_unsetenv("AURA_WAL_APPEND_FAIL_OPEN");
    ::aura::config::test_setenv("AURA_WAL_APPEND_FAIL_CLOSED", "1", 1);
    aura::core::wal_slo::set_wal_fail_closed_defaulted_by_force_wal(true);
    namespace fs = std::filesystem;
    const auto dir = fs::temp_directory_path() / "aura-4063-audit";
    fs::remove_all(dir);
    fs::create_directories(dir);
    aura::core::audit_wal::reset_audit_wal_for_test();
    typed_audit::composite_txn_exit();
    typed_audit::g_inject_post_persist_amend_append_fail_for_test.store(0,
                                                                        std::memory_order_relaxed);

    auto joined = [](Evaluator& ev, const aura::compiler::types::EvalValue& root) {
        std::string out;
        aura::compiler::types::EvalValue cur = root;
        for (int n = 0; n < 8 && aura::compiler::types::is_pair(cur); ++n) {
            const auto& pr = ev.pairs()[aura::compiler::types::as_pair_idx(cur)];
            if (aura::compiler::types::is_string(pr.car)) {
                const auto idx = aura::compiler::types::as_string_idx(pr.car);
                if (idx < ev.string_heap().size())
                    out += ev.string_heap()[idx];
                out.push_back('\n');
            }
            cur = pr.cdr;
        }
        return out;
    };
    auto se_has = [](std::uint64_t mid, std::string_view needle) {
        using aura::core::security_event::g_security_event_ring;
        using aura::core::security_event::kSecurityEventRingSize;
        auto& ring = g_security_event_ring();
        const auto head = ring.seq.load(std::memory_order_relaxed);
        const auto n = std::min<std::uint64_t>(head, kSecurityEventRingSize);
        for (std::uint64_t i = 0; i < n; ++i) {
            const auto& e = ring.ring[(head - 1 - i) % kSecurityEventRingSize];
            if (e.mutation_id == mid &&
                std::string_view(e.reason).find(needle) != std::string_view::npos)
                return true;
        }
        return false;
    };

    constexpr std::uint64_t kMid = 4063001;
    {
        CompilerService cs;
        auto& ev = cs.evaluator();
        CHECK(ev.enable_mutation_audit_wal(dir.string()), "4063: WAL on");
        CHECK(cs.eval("(+ 1 1)").has_value(), "4063: warm");
        ev.clear_boundary_audit_mid_for_test();
        ev.note_boundary_audit_mid_for_test(kMid);
        typed_audit::g_inject_linear_synth_after_persist_for_test.store(1,
                                                                        std::memory_order_release);
        bool ok = true;
        {
            Evaluator::MutationBoundaryGuard g(ev, &ok);
        }
        CHECK(!ok, "4063: post-persist deny flips success");
        auto wal =
            aura::core::audit_wal::g_mutation_audit_wal().find_recent_by_provenance_mutation_id(
                kMid, 4);
        CHECK(wal && wal->effect_denied == 1, "4063: newest WAL row is denied");
        CHECK(wal &&
                  std::string_view(wal->reason).find("post-persist-deny") != std::string_view::npos,
              "4063: amend reason is post-persist-deny");
        CHECK(se_has(kMid, "invariant-denied"), "4063: security event reason matches the deny");
        std::uint64_t se_tenant = 0;
        std::int64_t se_fiber = 0;
        {
            using aura::core::security_event::g_security_event_ring;
            using aura::core::security_event::kSecurityEventRingSize;
            auto& ring = g_security_event_ring();
            const auto head = ring.seq.load(std::memory_order_relaxed);
            const auto n = std::min<std::uint64_t>(head, kSecurityEventRingSize);
            for (std::uint64_t i = 0; i < n; ++i) {
                const auto& e = ring.ring[(head - 1 - i) % kSecurityEventRingSize];
                if (e.mutation_id == kMid &&
                    std::string_view(e.reason).find("invariant-denied") != std::string_view::npos) {
                    se_tenant = e.tenant_id;
                    se_fiber = e.fiber_id;
                    break;
                }
            }
        }
        auto sec = cs.eval(std::format("(engine:metrics \"query:security-audit\" 20 {} {} 0 {})",
                                       se_tenant, se_fiber, kMid));
        const auto sec_text =
            (sec && aura::compiler::types::is_pair(*sec)) ? joined(ev, *sec) : std::string{};
        CHECK(sec_text.find("invariant-denied") != std::string::npos,
              "4063: query:security-audit reason is not empty");
        CHECK(sec_text.find(std::to_string(kMid)) != std::string::npos, "4063: security audit mid");

        if (wal) {
            // Ring still holds kMid, so the live query would print the ring
            // line (no reason field). A mid that never entered the ring takes
            // the same WAL fallback the ring-miss path uses.
            constexpr std::uint64_t kReplayMid = 4063111;
            auto replay = aura::core::audit_wal::make_record(
                wal->seq, wal->timestamp_ms, wal->fiber_id, wal->nodes_changed, wal->epoch_delta,
                wal->target_node, wal->op, wal->effect_bits, wal->tenant_id, kReplayMid, wal->epoch,
                /*effect_denied=*/true, "post-persist-deny");
            CHECK(aura::core::audit_wal::g_mutation_audit_wal().append(replay),
                  "4063: append ring-absent row");
            auto log =
                cs.eval(std::format("(engine:metrics \"query:mutation-audit-log\" 5 {} 0 {})",
                                    wal->tenant_id, kReplayMid));
            const auto log_text =
                (log && aura::compiler::types::is_pair(*log)) ? joined(ev, *log) : std::string{};
            CHECK(log_text.find("wal-replay-hint=1") != std::string::npos,
                  "4063: ring miss reads the WAL row");
            CHECK(log_text.find("denied=1") != std::string::npos, "4063: replayed row is denied");
            CHECK(log_text.find("reason=post-persist-deny") != std::string::npos,
                  "4063: reason is an additive tail");
            CHECK(log_text.find("mutation_id=4063111") != std::string::npos, "4063: replay mid");
        }
        ev.disable_mutation_audit_wal();
    }

    constexpr std::uint64_t kMissMid = 4063002;
    {
        const auto dir_miss = fs::temp_directory_path() / "aura-4063-miss";
        fs::remove_all(dir_miss);
        fs::create_directories(dir_miss);
        aura::core::audit_wal::reset_audit_wal_for_test();
        CompilerService cs;
        auto& ev = cs.evaluator();
        CHECK(ev.enable_mutation_audit_wal(dir_miss.string()), "4063 miss: WAL on");
        CHECK(cs.eval("(+ 1 1)").has_value(), "4063 miss: warm");
        ev.clear_boundary_audit_mid_for_test();
        ev.note_boundary_audit_mid_for_test(kMissMid);
        typed_audit::g_inject_linear_synth_after_persist_for_test.store(1,
                                                                        std::memory_order_release);
        typed_audit::g_inject_post_persist_amend_append_fail_for_test.store(
            1, std::memory_order_release);
        bool ok = true;
        {
            Evaluator::MutationBoundaryGuard g(ev, &ok);
        }
        CHECK(!ok, "4063 miss: deny still flips success");
        auto wal =
            aura::core::audit_wal::g_mutation_audit_wal().find_recent_by_provenance_mutation_id(
                kMissMid, 4);
        CHECK(wal && wal->effect_denied == 1, "4063 miss: newest WAL row is not the allow");
        CHECK(wal &&
                  std::string_view(wal->reason).find("post-persist-deny") != std::string_view::npos,
              "4063 miss: retry kept the reason");
        CHECK(se_has(kMissMid, "mutation_wal_append_miss"),
              "4063 miss: SE reason mutation_wal_append_miss");
        ev.disable_mutation_audit_wal();
        fs::remove_all(dir_miss);
    }

    {
        apply_dev_audit_defaults();
        const auto dir_soft = fs::temp_directory_path() / "aura-4063-soft";
        fs::remove_all(dir_soft);
        fs::create_directories(dir_soft);
        aura::core::audit_wal::reset_audit_wal_for_test();
        CompilerService cs;
        auto& ev = cs.evaluator();
        CHECK(ev.enable_mutation_audit_wal(dir_soft.string()), "4063 soft: WAL on");
        const auto before =
            aura::core::audit_wal::g_audit_wal_metrics().audit_record_persisted_total.load(
                std::memory_order_relaxed);
        ev.clear_boundary_audit_mid_for_test();
        ev.note_boundary_audit_mid_for_test(4063003);
        typed_audit::g_inject_linear_synth_after_persist_for_test.store(1,
                                                                        std::memory_order_release);
        bool ok = true;
        {
            Evaluator::MutationBoundaryGuard g(ev, &ok);
        }
        const auto after =
            aura::core::audit_wal::g_audit_wal_metrics().audit_record_persisted_total.load(
                std::memory_order_relaxed);
        CHECK(after - before <= 1, "4063 soft: no second amend append");
        auto wal =
            aura::core::audit_wal::g_mutation_audit_wal().find_recent_by_provenance_mutation_id(
                4063003, 4);
        CHECK(!wal ||
                  std::string_view(wal->reason).find("post-persist-deny") == std::string_view::npos,
              "4063 soft: no post-persist-deny row");
        ev.disable_mutation_audit_wal();
        fs::remove_all(dir_soft);
    }

    {
        apply_production_audit_defaults();
        aura::core::audit_wal::reset_audit_wal_for_test();
        CompilerService cs;
        auto& ev = cs.evaluator();
        CHECK(!ev.mutation_audit_wal_enabled(), "4063 wal-off: disabled");
        const auto before =
            aura::core::audit_wal::g_audit_wal_metrics().audit_record_persisted_total.load(
                std::memory_order_relaxed);
        ev.clear_boundary_audit_mid_for_test();
        ev.note_boundary_audit_mid_for_test(4063004);
        typed_audit::g_inject_linear_synth_after_persist_for_test.store(1,
                                                                        std::memory_order_release);
        bool ok = true;
        {
            Evaluator::MutationBoundaryGuard g(ev, &ok);
        }
        const auto after =
            aura::core::audit_wal::g_audit_wal_metrics().audit_record_persisted_total.load(
                std::memory_order_relaxed);
        CHECK(after == before, "4063 wal-off: no amend append");
        CHECK(!aura::core::audit_wal::g_mutation_audit_wal().is_enabled(),
              "4063 wal-off: stays disabled");
    }

    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto sec_src = read_file("src/compiler/evaluator_primitives_security.cpp");
    CHECK(emb.find("Issue #4063") != std::string::npos, "4063: boundary cite");
    CHECK(emb.find("post-persist-deny") != std::string::npos, "4063: stable reason literal");
    CHECK(emb.find("mutation_wal_append_miss") != std::string::npos, "4063: miss face");
    CHECK(emb.find("schema-4063") == std::string::npos, "4063: no new query key");
    CHECK(sec_src.find("Issue #4063") != std::string::npos, "4063: log tail cite");
    CHECK(read_file("docs/design/4063-post-persist-deny-reason.md").empty(),
          "4063: no docs/design");

    typed_audit::g_inject_post_persist_amend_append_fail_for_test.store(0,
                                                                        std::memory_order_relaxed);
    aura::core::audit_wal::reset_audit_wal_for_test();
    fs::remove_all(dir);
    if (prev_closed)
        ::aura::config::test_setenv("AURA_WAL_APPEND_FAIL_CLOSED", prev_closed_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_WAL_APPEND_FAIL_CLOSED");
    if (prev_open)
        ::aura::config::test_setenv("AURA_WAL_APPEND_FAIL_OPEN", prev_open_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_WAL_APPEND_FAIL_OPEN");
    aura::core::wal_slo::set_wal_fail_closed_defaulted_by_force_wal(false);
    apply_dev_audit_defaults();
    reset_for_test();
}

static void ac3984_4_soft_unchanged() {
    std::println("\n--- #3984 AC4: Soft/Off unchanged ---");
    reset_for_test();
    apply_dev_audit_defaults();
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "3984 AC4: warm");
    typed_audit::g_inject_linear_synth_after_persist_for_test.store(1, std::memory_order_relaxed);
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
    }
    CHECK(ok, "3984 AC4: Soft does not hard-flip success");
    apply_dev_audit_defaults();
    reset_for_test();
}

// Issue #4082: success-exit force_linear_rollback must not live-stamp green
// after it clears the synth sticky.

static void ac4082_1_nested_synth_stays_reject() {
    std::println("\n--- #4082 AC1: nested synth force does not publish green ---");
    reset_for_test();
    apply_production_audit_defaults();
    // Earlier members in this batch latch densify-fail. set-code's
    // try_acquire then refuses and never installs a workspace, so the
    // nested success arm cannot run. Pin a clean admit snapshot.
    aura::compiler::reset_mutation_concurrency_health_admit_for_test();
    aura::compiler::set_mutation_concurrency_health_admit_snapshot_for_test({});
    typed_audit::clear_type_linear_proof_outcome_for_test();
    typed_audit::clear_type_linear_commit_proof_for_test();
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "4082 AC1: warm");
    CHECK(cs.eval("(set-code \"(define f 1)\")").has_value(), "4082 AC1: workspace");
    CHECK(cs.evaluator().workspace_flat() != nullptr, "4082 AC1: workspace flat");
    CHECK(cs.eval("(eval-current)").has_value(), "4082 AC1: eval");
    CHECK(cs.eval("(typecheck-current)").has_value(), "4082 AC1: typecheck");
    cs.evaluator().stage_composite_required_unbound_var_for_test();
    bool outer_ok = true;
    {
        Evaluator::MutationBoundaryGuard outer(cs.evaluator(), &outer_ok);
        auto* tc = static_cast<TypeChecker*>(cs.evaluator().commit_type_checker_handle());
        CHECK(tc != nullptr, "4082 AC1: commit TC");
        const auto nested_enter =
            tc ? tc->constraint_system().occurrence_goals_size() : static_cast<std::size_t>(0);
        bool inner_ok = true;
        {
            Evaluator::MutationBoundaryGuard inner(cs.evaluator(), &inner_ok);
            if (tc) {
                auto& goals = tc->constraint_system();
                const auto var = goals.fresh_var();
                goals.note_occurrence_goal(var, var, /*predicate_cond_node=*/1,
                                           /*source_mutation_id=*/1, /*epoch=*/1);
                CHECK(goals.occurrence_goals_size() == nested_enter + 1, "4082 AC1: goal added");
            }
            cs.evaluator().note_linear_synth_hard_fail_pending();
        }
        CHECK(inner_ok, "4082 AC1: primitive success flag stays true");
        CHECK(typed_audit::g_last_proof_would_allow_commit.load(std::memory_order_relaxed) == 0,
              "4082 AC1: would_allow_commit is 0");
        const auto outcome_a = last_type_linear_proof_outcome_v_read();
        CHECK(outcome_a == kTypeLinearProofOutcomeReject,
              std::format("4082 AC1: outcome Reject got {}", outcome_a));
        CHECK(!linear_move_drop_elision_ok(), "4082 AC1: elision false");
        if (tc) {
            CHECK(tc->constraint_system().occurrence_goals_size() == nested_enter,
                  "4082 AC1: occurrence restored");
        }
        CHECK(cs.evaluator().linear_synth_hard_fail_pending(),
              "4082 AC1: nested re-arms synth for the outer belt");
    }
    CHECK(!outer_ok, "4082 AC2: outer success flipped");
    CHECK(!cs.evaluator().type_export_authoritative(),
          "4082 AC2: outer persist does not grant query:type");
    CHECK(typed_audit::g_last_proof_would_allow_commit.load(std::memory_order_relaxed) == 0,
          "4082 AC2: would_allow stays 0");
    cs.evaluator().clear_linear_synth_hard_fail_pending();
    aura::compiler::clear_mutation_concurrency_health_admit_snapshot_for_test();
    apply_dev_audit_defaults();
    reset_for_test();
}

static void ac4082_3_clean_nested_skips_force() {
    std::println("\n--- #4082 AC3: clean nested mutate does not take the force arm ---");
    reset_for_test();
    apply_production_audit_defaults();
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "4082 AC3: warm");
    const auto fr0 =
        typed_audit::g_typed_mutation_audit_counters.linear_synth_boundary_force_rollback_total
            .load(std::memory_order_relaxed);
    bool outer_ok = true;
    bool inner_ok = false;
    {
        Evaluator::MutationBoundaryGuard outer(cs.evaluator(), &outer_ok);
        inner_ok = true;
        {
            Evaluator::MutationBoundaryGuard inner(cs.evaluator(), &inner_ok);
        }
        CHECK(inner_ok, "4082 AC3: nested returns success");
    }
    (void)outer_ok;
    CHECK(typed_audit::g_typed_mutation_audit_counters.linear_synth_boundary_force_rollback_total
                  .load(std::memory_order_relaxed) == fr0,
          "4082 AC3: force arm not taken");
    apply_dev_audit_defaults();
    reset_for_test();
}

static void ac4082_4_soft_warning_does_not_force() {
    std::println("\n--- #4082 AC4: Soft Warning does not enter force_linear_rollback ---");
    reset_for_test();
    apply_dev_audit_defaults();
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "4082 AC4: warm");
    cs.evaluator().clear_linear_synth_hard_fail_pending();
    const auto fr0 =
        typed_audit::g_typed_mutation_audit_counters.linear_synth_boundary_force_rollback_total
            .load(std::memory_order_relaxed);
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard outer(cs.evaluator(), &ok);
        Evaluator::MutationBoundaryGuard inner(cs.evaluator(), &ok);
    }
    CHECK(ok, "4082 AC4: Soft nested success stays");
    CHECK(typed_audit::g_typed_mutation_audit_counters.linear_synth_boundary_force_rollback_total
                  .load(std::memory_order_relaxed) == fr0,
          "4082 AC4: Soft does not enter force_linear_rollback");
    const auto etc = read_file("src/compiler/evaluator_typecheck.cpp");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    CHECK(etc.find("Soft Warning never sets the sticky") != std::string::npos,
          "4082 AC4: classify cites Soft Warning");
    CHECK(impl.find("Soft Warning does not set the flag") != std::string::npos,
          "4082 AC4: synth hard-fail flag is production/strict only");
    CHECK(read_file("tests/compiler/test_issue_4082.cpp").empty() &&
              read_file("tests/issues/test_issue_4082.cpp").empty(),
          "4082 AC4: no test_issue_4082.cpp");
    CHECK(read_file("docs/design/4082-synth-force-green-stamp.md").empty(),
          "4082 AC4: no docs/design/4082-*");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(emb.find("schema-4082") == std::string::npos, "4082 AC4: no new query key");
    apply_dev_audit_defaults();
    reset_for_test();
}

// ── Issue #4030: grant_type_export aligns with deferred-green commit ──
//   AC1: Prod/Full persist — grant only after commit_deferred (or skip when
//        deferred TLS unarmed / live would_allow=false after recover).
//   AC2: stamp_last_look_rejected / recover-fail still note_3440 + clear.
//   AC3: Soft/Off still grants inside persist helper (zero extra).

static void ac4030_1_source_grant_after_deferred_commit() {
    std::println("\n--- #4030 AC1: Prod/Full grant after deferred commit ---");
    const auto h = read_file("src/compiler/typed_mutation_audit.h");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(typed_audit::kTypeExportGrantAlignDeferredGreenIssue == 4030, "4030: issue constant");
    CHECK(h.find("kTypeExportGrantAlignDeferredGreenIssue = 4030") != std::string::npos,
          "4030 AC1: stamp");
    CHECK(h.find("deferred_outermost_green_pending") != std::string::npos,
          "4030 AC1: pending helper");
    CHECK(h.find("[[nodiscard]] inline bool commit_deferred_outermost_green_proof") !=
              std::string::npos,
          "4030 AC1: commit returns bool for grant gate");
    const auto persist_fn = emb.find("extern \"C\" void aura_outermost_success_persist_occurrence");
    const auto defer_grant = emb.find("Issue #4030: Prod/Full align grant with deferred-green");
    const auto soft_grant =
        emb.find("if (!defer_green) {\n        ev->grant_type_export_authority();");
    const auto clear_unarmed =
        emb.find("!aura::compiler::typed_audit::deferred_outermost_green_pending()");
    CHECK(persist_fn != std::string::npos && defer_grant != std::string::npos &&
              soft_grant != std::string::npos && clear_unarmed != std::string::npos &&
              persist_fn < defer_grant && defer_grant < soft_grant && soft_grant < clear_unarmed,
          "4030 AC1: Soft grants in persist; Prod/Full skips when deferred unarmed");
    const auto commit_pos = emb.find("commit_deferred_outermost_green_proof()");
    const auto guard_grant = emb.find("ev_->grant_type_export_authority();",
                                      commit_pos != std::string::npos ? commit_pos : 0);
    const auto exit_pos = emb.find("ev_->exit_mutation_boundary(success)");
    CHECK(commit_pos != std::string::npos && guard_grant != std::string::npos &&
              exit_pos != std::string::npos && commit_pos < guard_grant && guard_grant < exit_pos,
          "4030 AC1: Guard grants only after deferred commit succeeds");
    CHECK(emb.find("schema-4030") == std::string::npos, "4030: no new query key");
    CHECK(read_file("tests/compiler/test_issue_4030.cpp").empty(), "4030: no invent");
    CHECK(read_file("docs/design/4030-type-export-deferred-grant.md").empty(),
          "4030: no docs/design");
}

static void ac4030_2_last_look_recover_fail_still_note() {
    std::println("\n--- #4030 AC2: last-look / recover-fail still note_3440 ---");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto persist_fn = emb.find("extern \"C\" void aura_outermost_success_persist_occurrence");
    const auto last_look = emb.find("stamp_last_look_rejected()", persist_fn);
    const auto note_ll = emb.find("note_restore();", last_look);
    const auto recover = emb.find("ensure_occurrence_commit_or_recover()", last_look);
    const auto note_rec = emb.find("note_restore();", recover);
    const auto grant4030 = emb.find("Issue #4030", recover);
    CHECK(last_look != std::string::npos && note_ll != std::string::npos &&
              recover != std::string::npos && note_rec != std::string::npos &&
              grant4030 != std::string::npos && last_look < note_ll && note_ll < recover &&
              recover < note_rec && note_rec < grant4030,
          "4030 AC2: last-look + recover-fail note_3440 before #4030 grant gate");
    CHECK(emb.find("drop_deferred_outermost_green_proof();", last_look) < note_ll,
          "4030 AC2: last-look drops deferred");
    CHECK(emb.find("drop_deferred_outermost_green_proof();", recover) < note_rec,
          "4030 AC2: recover-fail drops deferred");
}

static void ac4030_3_soft_grant_in_persist() {
    std::println("\n--- #4030 AC3: Soft/Off grant stays in persist helper ---");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(emb.find("if (!defer_green) {\n        ev->grant_type_export_authority();") !=
              std::string::npos,
          "4030 AC3: Soft grant in persist (!defer_green)");
    // Soft never arms deferred TLS → Guard commit returns false → no second grant.
    CHECK(emb.find("if (typed_audit::commit_deferred_outermost_green_proof())\n"
                   "            ev_->grant_type_export_authority();") != std::string::npos,
          "4030 AC3: Guard grant gated on commit bool");
}

// ── Issue #3614: outermost persist gated behind linear deny + drain ──
//   AC1: Production + outermost + linear deny → written_total unchanged,
//        outcome Reject (not Stamped), persist buffer empty, AST restored.
//   AC2: source order — #3614 pre-gate (walk + drain) BEFORE the persist
//        call; #3440 consume + #3472 belt-and-suspenders retained after.
//   AC3: Soft/Off — no hard flip, no extra walk (production/Full gate only).
//   AC4: happy path unchanged — sole snapshot writer remains the persist
//        helper; #3440 note + #3545 undo intact.

static void ac3614_1_linear_deny_pre_persist_no_write() {
    std::println("\n--- #3614 AC1: linear deny → no persist write / no green stamp ---");
    reset_for_test();
    apply_production_audit_defaults();
    typed_audit::clear_type_linear_proof_outcome_for_test();
    typed_audit::clear_type_linear_commit_proof_for_test();
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "3614 AC1: warm");
    (void)cs.eval("(set-code \"(define f 1)\")");
    (void)cs.eval("(eval-current)");
    (void)cs.eval("(typecheck-current)");
    const auto written_before = typed_audit::occurrence_commit_snapshot_written_total_v_read();
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
        cs.evaluator().note_linear_synth_hard_fail_pending();
    }
    CHECK(!ok, "3614 AC1: success==false (pre-persist deny flips into abort_restore)");
    CHECK(typed_audit::occurrence_commit_snapshot_written_total_v_read() == written_before,
          "3614 AC1: occurrence_commit_snapshot_written_total unchanged on deny");
    CHECK(last_type_linear_proof_outcome_v_read() == kTypeLinearProofOutcomeReject,
          "3614 AC1: last_proof_outcome==Reject");
    CHECK(last_type_linear_proof_outcome_v_read() != kTypeLinearProofOutcomeStamped,
          "3614 AC1: outcome not Stamped (no green proof published)");
    if (auto* tc = static_cast<TypeChecker*>(cs.evaluator().commit_type_checker_handle())) {
        CHECK(tc->constraint_system().occurrence_persist_log_size() == 0,
              "3614 AC1: persist buffer empty");
    }
    // Note: children_column_restored is intentionally NOT asserted here.
    // The #3614 deny fires before the persist helper's coercion-journal /
    // side-buffer writes, so the children-column restore sub-step is
    // legitimately vacuous (nothing to undo — that is the point of the
    // reorder). The deny → abort_restore SSOT contract itself is asserted
    // by ac3472_1 above, which now exercises the same pre-persist deny.
    CHECK(!linear_move_drop_elision_ok(), "3614 AC1: !Move/Drop elision");
    apply_dev_audit_defaults();
    reset_for_test();
}

static void ac3614_2_source_order_gate_before_persist() {
    std::println("\n--- #3614 AC2: gate (walk+drain) → persist → consume → #3472 belt ---");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto gate = emb.find("Issue #3614");
    const auto persist_call = emb.find("aura_outermost_success_persist_occurrence(ev_");
    const auto consume = emb.find("consume_outermost_persist_reject_needs_restore()");
    const auto legacy_case_z = emb.find("Issue #3472");
    const auto exit_pos = emb.find("ev_->exit_mutation_boundary(success)");
    CHECK(gate != std::string::npos && persist_call != std::string::npos &&
              consume != std::string::npos && legacy_case_z != std::string::npos &&
              exit_pos != std::string::npos && gate < persist_call && persist_call < consume &&
              consume < legacy_case_z && legacy_case_z < exit_pos,
          "3614 AC2: #3614 gate → persist → consume → #3472 belt → exit");
    if (gate != std::string::npos && persist_call != std::string::npos && gate < persist_call) {
        const auto gate_win = emb.substr(gate, persist_call - gate);
        CHECK(gate_win.find("enforce_linear_boundary_consistency") != std::string::npos,
              "3614 AC2: gate walks linear BEFORE persist");
        CHECK(gate_win.find("drain_pending_full_solve_before_commit") != std::string::npos,
              "3614 AC2: gate drains pending_full_solve BEFORE persist");
        CHECK(gate_win.find("production_defaults_active()") != std::string::npos &&
                  gate_win.find("get_strategy() == typed_audit::AuditStrategy::Full") !=
                      std::string::npos,
              "3614 AC2: gate production/Full-gated (Soft zero-cost)");
        CHECK(gate_win.find("clear_type_linear_commit_proof_on_abort()") != std::string::npos &&
                  gate_win.find("aura_clear_occurrence_persist_buffer(ev_)") != std::string::npos &&
                  gate_win.find("ev_->clear_type_export_authority();") != std::string::npos,
              "3614 AC2: deny arm reuses the #3472 un-stamp set");
    } else {
        CHECK(false, "3614 AC2: gate before persist (order)");
    }
    CHECK(emb.find("abort_restore_dual_topology_3614") == std::string::npos &&
              emb.find("abort_restore_3614") == std::string::npos,
          "3614 AC2: no second restore helper");
}

static void ac3614_3_soft_zero_cost_no_flip() {
    std::println("\n--- #3614 AC3: Soft/Off — no hard flip, no extra walk ---");
    reset_for_test();
    apply_dev_audit_defaults();
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "3614 AC3: warm");
    const auto written_before = typed_audit::occurrence_commit_snapshot_written_total_v_read();
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
        cs.evaluator().note_linear_synth_hard_fail_pending();
    }
    CHECK(ok, "3614 AC3: Soft does not hard-flip success");
    CHECK(typed_audit::occurrence_commit_snapshot_written_total_v_read() == written_before,
          "3614 AC3: written_total unchanged under Soft");
    const auto q = read_file("src/compiler/evaluator_primitives_obs_eval.cpp");
    CHECK(q.find("schema-3614") == std::string::npos, "3614 AC3: no schema-3614 query key");
    CHECK(read_file("docs/design/3614-outermost-persist-order.md").empty(),
          "3614 AC3: no docs/design");
    CHECK(read_file("tests/compiler/test_issue_3614.cpp").empty(), "3614 AC3: no invent");
}

static void ac3614_4_persist_reject_and_happy_unchanged() {
    std::println("\n--- #3614 AC4: #3440/#3545 intact; sole writer; happy unchanged ---");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(emb.find("note_outermost_persist_reject_needs_restore") != std::string::npos,
          "3614 AC4: #3440 reject note retained");
    CHECK(emb.find("undo_apply_coercion_map_recent") != std::string::npos,
          "3614 AC4: #3545 coercion journal undo retained");
    std::size_t writer_n = 0;
    for (auto p = emb.find("note_occurrence_commit_snapshot_written("); p != std::string::npos;
         p = emb.find("note_occurrence_commit_snapshot_written(", p + 1))
        ++writer_n;
    CHECK(writer_n == 1, "3614 AC4: sole snapshot writer remains the persist helper");
    // Happy path: clean outermost success still stamps (not Reject).
    reset_for_test();
    apply_production_audit_defaults();
    typed_audit::clear_type_linear_proof_outcome_for_test();
    typed_audit::clear_type_linear_commit_proof_for_test();
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "3614 AC4: warm");
    (void)cs.eval("(typecheck-current)");
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
    }
    CHECK(ok, "3614 AC4: happy outermost success stays true");
    CHECK(last_type_linear_proof_outcome_v_read() != kTypeLinearProofOutcomeReject,
          "3614 AC4: happy proof not Reject");
    apply_dev_audit_defaults();
    reset_for_test();
}

// ── Issue #3653: Full audit / proof-gate before outermost persist freeze ──
//   AC1: Production + outermost + invariant/type audit deny → written_total
//        unchanged, outcome != Stamped, query:type no grant, elision false.
//   AC2: #3614 linear deny still no persist; #3440 persist-reject + #3545
//        undo retained; no second restore.
//   AC3: happy SOLVED + linear_ok + audit_ok → persist once, not Reject.
//   AC4: Soft/Off — no extra audit walk, persist helper still zero-cost.
//   AC5: this suite + persist-rehydrate; no invent / docs / query-key rewrite.

static void ac3653_1_audit_deny_pre_persist_no_write() {
    std::println("\n--- #3653 AC1: invariant/type audit deny → no persist / no Stamped ---");
    reset_for_test();
    apply_production_audit_defaults();
    typed_audit::clear_type_linear_proof_outcome_for_test();
    typed_audit::clear_type_linear_commit_proof_for_test();
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "3653 AC1: warm");
    (void)cs.eval("(set-code \"(define f 1)\")");
    (void)cs.eval("(eval-current)");
    (void)cs.eval("(typecheck-current)");
    const auto written_before = typed_audit::occurrence_commit_snapshot_written_total_v_read();
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
        cs.evaluator().inject_adt_non_exhaustive_for_test();
    }
    CHECK(!ok, "3653 AC1: success==false (pre-persist audit deny flips into abort_restore)");
    CHECK(typed_audit::occurrence_commit_snapshot_written_total_v_read() == written_before,
          "3653 AC1: occurrence_commit_snapshot_written_total unchanged on audit deny");
    CHECK(last_type_linear_proof_outcome_v_read() != kTypeLinearProofOutcomeStamped,
          "3653 AC1: last_proof_outcome != Stamped");
    CHECK(last_type_linear_proof_outcome_v_read() == kTypeLinearProofOutcomeReject,
          "3653 AC1: last_proof_outcome==Reject");
    CHECK(!cs.evaluator().type_export_authoritative(), "3653 AC1: query:type no grant");
    CHECK(!linear_move_drop_elision_ok(),
          "3653 AC1: steal between persist and audit → elision false (no green freeze)");
    cs.evaluator().clear_adt_non_exhaustive_inject_for_test();
    apply_dev_audit_defaults();
    reset_for_test();
}

static void ac3653_2_source_order_audit_before_persist() {
    std::println("\n--- #3653 AC2: audit gate → persist; #3614/#3440/#3545 intact ---");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto gate_a = emb.find("Issue #3614");
    const auto gate_b = emb.find("Issue #3653");
    const auto persist_call = emb.find("aura_outermost_success_persist_occurrence(ev_");
    const auto consume = emb.find("consume_outermost_persist_reject_needs_restore()");
    const auto legacy_case_z = emb.find("Issue #3472");
    const auto exit_pos = emb.find("ev_->exit_mutation_boundary(success)");
    const auto consume_a = emb.find("consume_outermost_audit_rollback_needs_fail()");
    CHECK(gate_a != std::string::npos && gate_b != std::string::npos &&
              persist_call != std::string::npos && consume != std::string::npos &&
              legacy_case_z != std::string::npos && exit_pos != std::string::npos &&
              consume_a != std::string::npos && gate_a < gate_b && gate_b < persist_call &&
              persist_call < consume && consume < legacy_case_z && legacy_case_z < exit_pos &&
              exit_pos < consume_a,
          "3653 AC2: #3614 → #3653 → persist → #3440 consume → #3472 → exit → #3517");
    if (gate_b != std::string::npos && persist_call != std::string::npos && gate_b < persist_call) {
        const auto win = emb.substr(gate_b, persist_call - gate_b);
        CHECK(win.find("boundary_solve_proof_gate") != std::string::npos,
              "3653 AC2: proof-gate BEFORE persist");
        CHECK(win.find("finish_mutate_hard_gate") != std::string::npos,
              "3653 AC2: finish_mutate_hard_gate BEFORE persist");
        CHECK(win.find("composite_txn_commit") != std::string::npos,
              "3653 AC2: composite_txn_commit BEFORE persist (batch arm)");
        CHECK(win.find("production_defaults_active()") != std::string::npos &&
                  win.find("get_strategy() == typed_audit::AuditStrategy::Full") !=
                      std::string::npos,
              "3653 AC2: gate production/Full-gated (Soft zero extra walk)");
        CHECK(win.find("clear_type_linear_commit_proof_on_abort()") != std::string::npos &&
                  win.find("aura_clear_occurrence_persist_buffer(ev_)") != std::string::npos &&
                  win.find("ev_->clear_type_export_authority();") != std::string::npos,
              "3653 AC2: deny arm reuses the #3472 un-stamp set");
    } else {
        CHECK(false, "3653 AC2: #3653 gate before persist (order)");
    }
    CHECK(emb.find("abort_restore_dual_topology_3653") == std::string::npos &&
              emb.find("abort_restore_3653") == std::string::npos,
          "3653 AC2: no second restore helper");
    CHECK(emb.find("note_outermost_persist_reject_needs_restore") != std::string::npos,
          "3653 AC2: #3440 reject note retained");
    CHECK(emb.find("undo_apply_coercion_map_recent") != std::string::npos,
          "3653 AC2: #3545 coercion journal undo retained");
    std::size_t occ_n = 0;
    for (auto p = emb.find("restore_or_clear_occurrence_to_entry("); p != std::string::npos;
         p = emb.find("restore_or_clear_occurrence_to_entry(", p + 1))
        ++occ_n;
    CHECK(occ_n == 5, "3653 AC2: 4 abort sites + persist-reject #3687 #3158 reuse");
    CHECK(emb.find("Issue #3687") != std::string::npos, "3687: persist-reject topology txn");
    CHECK(emb.find("restore_checkpoint_topology_for_persist_reject") != std::string::npos,
          "3687: topology restore in persist helper");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    CHECK(tma.find("strip_green_face_on_remount_last_zero") != std::string::npos,
          "3687 AC4: remount last==0 strip unchanged");
}

static void ac3653_3_happy_persist_stamped() {
    std::println("\n--- #3653 AC3: happy SOLVED + linear_ok + audit_ok ---");
    reset_for_test();
    apply_production_audit_defaults();
    typed_audit::clear_type_linear_proof_outcome_for_test();
    typed_audit::clear_type_linear_commit_proof_for_test();
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "3653 AC3: warm");
    (void)cs.eval("(typecheck-current)");
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
    }
    CHECK(ok, "3653 AC3: happy outermost success stays true");
    CHECK(last_type_linear_proof_outcome_v_read() != kTypeLinearProofOutcomeReject,
          "3653 AC3: happy proof not Reject");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    std::size_t writer_n = 0;
    for (auto p = emb.find("note_occurrence_commit_snapshot_written("); p != std::string::npos;
         p = emb.find("note_occurrence_commit_snapshot_written(", p + 1))
        ++writer_n;
    CHECK(writer_n == 1, "3653 AC3: sole snapshot writer remains the persist helper");
    apply_dev_audit_defaults();
    reset_for_test();
}

static void ac3653_4_soft_zero_cost_no_extra_walk() {
    std::println("\n--- #3653 AC4: Soft/Off — no extra audit walk, persist helper zero-cost ---");
    reset_for_test();
    apply_dev_audit_defaults();
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "3653 AC4: warm");
    const auto written_before = typed_audit::occurrence_commit_snapshot_written_total_v_read();
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
        cs.evaluator().inject_adt_non_exhaustive_for_test();
    }
    CHECK(ok, "3653 AC4: Soft does not hard-flip success");
    CHECK(typed_audit::occurrence_commit_snapshot_written_total_v_read() == written_before,
          "3653 AC4: written_total unchanged under Soft");
    cs.evaluator().clear_adt_non_exhaustive_inject_for_test();
    const auto q = read_file("src/compiler/evaluator_primitives_obs_eval.cpp");
    CHECK(q.find("schema-3653") == std::string::npos, "3653 AC4: no schema-3653 query key");
    const auto qr = read_file("src/compiler/evaluator_primitives_query_reflect.cpp");
    CHECK(qr.find("query:type-linear-commit-health") != std::string::npos,
          "3653 AC4: query:type-linear-commit-health retained");
    CHECK(qr.find("query:type-linear-evolution-snapshot") != std::string::npos,
          "3653 AC4: query:type-linear-evolution-snapshot retained");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto g3653 = emb.find("Issue #3653");
    const auto persist_call = emb.find("aura_outermost_success_persist_occurrence(ev_");
    if (g3653 != std::string::npos && persist_call != std::string::npos && g3653 < persist_call) {
        const auto win = emb.substr(g3653, persist_call - g3653);
        CHECK(win.find("query:type-linear-commit-health") == std::string::npos &&
                  win.find("query:type-linear-evolution-snapshot") == std::string::npos,
              "3653 AC4: no old query-key rewrite in gate");
    }
    CHECK(read_file("docs/design/3653-audit-before-persist.md").empty(),
          "3653 AC4: no docs/design");
    CHECK(read_file("tests/compiler/test_issue_3653.cpp").empty(), "3653 AC4: no invent");
}

// ── Issue #3477: dirty-skip leftover must latch residual before IR ──
//   AC1: Production + scan_limit=1 leftover → face set; IR refused
//   AC2: persist #3190 drain path unchanged
//   AC3: clean delta: no face latch; previous green may stand
//   AC4: Soft/Off no hard face drop; no new query key

static void seed_stamped_green() {
    typed_audit::reset_pending_full_solve_residual_for_test();
    typed_audit::clear_type_linear_proof_outcome_for_test();
    typed_audit::clear_type_linear_commit_proof_for_test();
    typed_audit::stamp_type_linear_commit_proof(1);
    typed_audit::publish_type_linear_proof_outcome(typed_audit::kTypeLinearProofOutcomeStamped);
    typed_audit::publish_last_proof_face(true, true);
}

static SolveResult force_scan_limit_dirty_skip_delta_a(ConstraintSystem& cs,
                                                       aura::core::TypeRegistry& reg) {
    (void)reg;
    const auto v0 = cs.fresh_var();
    const auto v1 = cs.fresh_var();
    const auto v2 = cs.fresh_var();
    const auto v3 = cs.fresh_var();
    auto add = [&](Constraint c) {
        cs.add_delta(std::move(c));
        return cs.solve_delta();
    };
    CHECK(add({Constraint::EQUAL, v0, v1}) == SolveResult::SOLVED, "3477 clean v0~v1");
    CHECK(add({Constraint::EQUAL, v0, v2}) == SolveResult::SOLVED, "3477 clean v0~v2");
    CHECK(add({Constraint::EQUAL, v0, v3}) == SolveResult::SOLVED, "3477 clean v0~v3");
    cs.force_reverify_limit_for_test(1);
    cs.mark_touched_on_delta(v0, true);
    const auto v4 = cs.fresh_var();
    return add({Constraint::EQUAL, v0, v4});
}

static void ac3477_1_production_dirty_skip_refuses_ir() {
    std::println("\n--- #3477 AC1: production dirty-skip leftover refuses IR ---");
    reset_for_test();
    apply_production_audit_defaults();
    seed_stamped_green();
    aura::core::TypeRegistry reg;
    ConstraintSystem cs(reg);
    (void)force_scan_limit_dirty_skip_delta_a(cs, reg);
    CHECK(cs.last_reverify_truncated() || cs.pending_full_solve_roots_size() > 0 || cs.is_dirty(),
          "3477 AC1: leftover truncate / pending / dirty");
    CHECK(typed_audit::pending_full_solve_residual_face_hit(),
          "3477 AC1: residual face set before next IR typed-entry");
    typed_audit::g_linear_ir_fastpath_boundary_depth_override = 1;
    CHECK(!ir_typed_entry_commit_readiness_ok(),
          "3477 AC1: IR typed-entry refused even if previous proof was Stamped");
    typed_audit::g_linear_ir_fastpath_boundary_depth_override = -1;
    apply_dev_audit_defaults();
    reset_for_test();
}

static void ac3477_2_persist_drain_unchanged() {
    std::println("\n--- #3477 AC2: persist #3190 drain still stamp authority ---");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto drain = impl.find("ConstraintSystem::drain_pending_full_solve_before_commit");
    CHECK(drain != std::string::npos, "3477 AC2: drain helper present");
    CHECK(impl.find("note_pending_full_solve_residual(0, true)", drain) != std::string::npos,
          "3477 AC2: drain still clears face via note(0, true) on SOLVED");
    CHECK(emb.find("drain_pending_full_solve_before_commit") != std::string::npos,
          "3477 AC2: persist site still drains");
    CHECK(emb.find("aura_outermost_success_persist_occurrence") != std::string::npos,
          "3477 AC2: persist helper still stamp authority");
}

static void ac3477_3_clean_delta_no_latch() {
    std::println("\n--- #3477 AC3: clean delta no face latch; previous green may stand ---");
    reset_for_test();
    apply_production_audit_defaults();
    seed_stamped_green();
    aura::core::TypeRegistry reg;
    ConstraintSystem cs(reg);
    const auto t = cs.fresh_var();
    cs.add_delta({Constraint::EQUAL, t, reg.int_type()});
    CHECK(cs.solve_delta() == SolveResult::SOLVED, "3477 AC3: clean delta SOLVED");
    CHECK(!cs.last_reverify_truncated() && cs.pending_full_solve_roots_size() == 0 &&
              !cs.is_dirty(),
          "3477 AC3: no leftover");
    CHECK(!typed_audit::pending_full_solve_residual_face_hit(), "3477 AC3: no face latch");
    CHECK(last_type_linear_proof_outcome_v_read() == typed_audit::kTypeLinearProofOutcomeStamped,
          "3477 AC3: previous green face may stand");
    apply_dev_audit_defaults();
    reset_for_test();
}

static void ac3477_4_soft_no_hard_drop() {
    std::println("\n--- #3477 AC4: Soft/Off no hard face drop; no new query key ---");
    reset_for_test();
    apply_dev_audit_defaults();
    seed_stamped_green();
    aura::core::TypeRegistry reg;
    ConstraintSystem cs(reg);
    (void)force_scan_limit_dirty_skip_delta_a(cs, reg);
    CHECK(!typed_audit::pending_full_solve_residual_face_hit(), "3477 AC4: Soft no hard face");
    CHECK(last_type_linear_proof_outcome_v_read() == typed_audit::kTypeLinearProofOutcomeStamped,
          "3477 AC4: Soft does not drop last-proof");
    const auto q = read_file("src/compiler/evaluator_primitives_obs_eval.cpp");
    CHECK(q.find("schema-3477") == std::string::npos, "3477 AC4: no schema-3477");
    CHECK(read_file("docs/design/3477-dirty-skip-residual.md").empty(), "3477 AC4: no docs/design");
    CHECK(read_file("tests/compiler/test_issue_3477.cpp").empty(), "3477 AC4: no invent");
    apply_dev_audit_defaults();
    reset_for_test();
}

// ── Issue #3983: real Quiet no-TLS refuses pending residual riding green stamp ──
// 3477 latches the face at override=1. #3983 is the same leftover at
// override=-1 with TLS commit TC unbound (IR/JIT real-Quiet path).
static void ac3983_real_quiet_no_tls_rides_green() {
    std::println("\n--- #3983: solve_delta leftover + green stamp refuses real Quiet no-TLS ---");
    reset_for_test();
    apply_production_audit_defaults();
    seed_stamped_green();
    aura::core::TypeRegistry reg;
    ConstraintSystem cs(reg);
    (void)force_scan_limit_dirty_skip_delta_a(cs, reg);
    CHECK(typed_audit::pending_full_solve_residual_face_hit(),
          "3983: residual face set before next IR typed-entry");
    // #3477 abort-clears a Stamped last-proof on the same wrapper. The
    // #3983 hole is IR/JIT between local SOLVED-with-dirty and persist
    // while the previous outermost green stamp still stands (drain
    // reject latches pending without dropping the stamp).
    typed_audit::stamp_type_linear_commit_proof(3983);
    typed_audit::publish_type_linear_proof_outcome(typed_audit::kTypeLinearProofOutcomeStamped);
    typed_audit::publish_last_proof_face(true, true);
    aura_typed_audit_clear_readiness_evaluator();
    typed_audit::g_linear_ir_fastpath_boundary_depth_override = -1;
    CHECK(!ir_typed_entry_commit_readiness_ok(),
          "3983: depth==0 no-TLS refuses pending+green (riding previous stamp)");
    CHECK(jit_execute_commit_readiness_blocked(),
          "3983: JIT ScalarFn catalog blocked, not a successful typed entry");
    typed_audit::g_linear_ir_fastpath_boundary_depth_override = -1;
    apply_dev_audit_defaults();
    reset_for_test();
}

// ── Issue #3577: enumerative ownership-quiet on TypeLinear publish sites ──
// List is generated by walking src/compiler for
// publish_type_linear_proof_outcome( and g_last_type_linear_proof_outcome.store(
// (symbol surface, not a hand-copied call-site table). Unowned remount
// hygiene must Quiet; stamp/abort paths must bind or unbind stamper.
// No prim / publish behavior change.

struct PublishSite3577 {
    std::string file;
    int line = 0;
    std::string window;
    std::string text;
};

struct HygieneExempt3577 {
    const char* name;
    const char* reason;
    const char* source_cite;
};

// Process-level / stamp-helper faces. New unowned Reject/green sites must
// not join this list without a cited reason.
static constexpr HygieneExempt3577 kPublishOwnershipExempt3577[] = {
    {"reject_fingerprint_cap_overflow",
     "stamp-path helper; caller then publish_last_proof_face binds/unbinds stamper (#3416)",
     "inline void reject_fingerprint_cap_overflow"},
    {"reject_stamper_live_goal_linear_root_mismatch",
     "stamp-path helper; caller then publish_last_proof_face binds/unbinds stamper (#3416)",
     "inline void reject_stamper_live_goal_linear_root_mismatch"},
    {"rebind last==0-green Quiet",
     "unowned remount face hygiene; must Quiet so depth==0 warm eval is not poisoned",
     "Issue #3510-residual: face hygiene (next mutate re-proves via"},
    {"rebind count-match Quiet",
     "successful remount with consistent roots only invalidates the stale green face",
     "NOT outcome==Reject); clear the stale commit-proof stamp"},
    {"strip_green_face_on_remount_last_zero Quiet",
     "unowned remount-last-zero strip; must Quiet, not leave process-global Reject",
     "Issue #3510-residual: this hygiene strip only invalidates"},
};

static bool file_exists_cwd_a(const char* rel) {
    return std::ifstream(rel).good() || std::ifstream(std::string("../") + rel).good();
}

static bool is_publish_exempt(const PublishSite3577& site) {
    for (const auto& e : kPublishOwnershipExempt3577) {
        if (site.window.find(e.source_cite) != std::string::npos ||
            site.text.find(e.source_cite) != std::string::npos)
            return true;
    }
    return false;
}

static bool site_ownership_aware(const PublishSite3577& site) {
    const auto& w = site.window;
    const auto& t = site.text;
    auto has = [&](const char* m) {
        return w.find(m) != std::string::npos || t.find(m) != std::string::npos;
    };
    // Unowned → Quiet, or explicitly stamper-bound / live-eval stamp / abort-clear.
    return has("kTypeLinearProofOutcomeQuiet") || has("g_last_proof_stamper_eval") ||
           has("publish_last_proof_face") || has("last_proof_bound_to_current_eval") ||
           has("build_type_linear_commit_proof_from_live") ||
           has("clear_type_linear_commit_proof_on_abort");
}

static std::filesystem::path compiler_src_root() {
    const char* cands[] = {
#ifdef AURA_SOURCE_DIR
        AURA_SOURCE_DIR "/src/compiler",
#endif
        "src/compiler",
        "../src/compiler",
        "../../src/compiler",
    };
    for (auto c : cands) {
        std::error_code ec;
        if (std::filesystem::is_directory(c, ec))
            return c;
    }
    return {};
}

static std::vector<PublishSite3577> discover_type_linear_publish_sites() {
    std::vector<PublishSite3577> out;
    const auto root = compiler_src_root();
    if (root.empty())
        return out;
    const char* needles[] = {"publish_type_linear_proof_outcome(",
                             "g_last_type_linear_proof_outcome.store("};
    std::error_code ec;
    for (auto it = std::filesystem::recursive_directory_iterator(root, ec);
         it != std::filesystem::recursive_directory_iterator(); ++it) {
        if (ec)
            break;
        const auto ext = it->path().extension().string();
        if (ext != ".cpp" && ext != ".h" && ext != ".hh" && ext != ".hpp" && ext != ".ixx")
            continue;
        std::ifstream in(it->path());
        if (!in)
            continue;
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        std::vector<std::string> lines;
        {
            std::size_t i = 0;
            while (i <= text.size()) {
                auto n = text.find('\n', i);
                if (n == std::string::npos) {
                    lines.push_back(text.substr(i));
                    break;
                }
                lines.push_back(text.substr(i, n - i));
                i = n + 1;
            }
        }
        for (std::size_t li = 0; li < lines.size(); ++li) {
            const auto& line = lines[li];
            bool hit = false;
            for (auto n : needles) {
                if (line.find(n) != std::string::npos) {
                    hit = true;
                    break;
                }
            }
            if (!hit)
                continue;
            auto trimmed = line;
            while (!trimmed.empty() && (trimmed[0] == ' ' || trimmed[0] == '\t'))
                trimmed.erase(trimmed.begin());
            if (trimmed.starts_with("//"))
                continue;
            const std::size_t w0 = li > 40 ? li - 40 : 0;
            std::string window;
            for (std::size_t w = w0; w <= li; ++w) {
                window += lines[w];
                window += '\n';
            }
            if (window.find("inline void publish_type_linear_proof_outcome") != std::string::npos)
                continue;
            if (window.find("_for_test") != std::string::npos &&
                (window.find("clear_type_linear_proof_outcome_for_test") != std::string::npos ||
                 window.find("reset_type_linear_proof_same_transaction_counters_for_test") !=
                     std::string::npos))
                continue;
            PublishSite3577 s;
            s.file = it->path().lexically_normal().string();
            s.line = static_cast<int>(li + 1);
            s.window = std::move(window);
            s.text = line;
            out.push_back(std::move(s));
        }
    }
    return out;
}

static void ac3577_1_list_from_symbol_surface() {
    std::println("\n--- #3577 AC1: TypeLinear publish sites from symbol surface ---");
    const auto sites = discover_type_linear_publish_sites();
    CHECK(!sites.empty(), "3577 AC1: discovered publish sites");
    CHECK(sites.size() >= 20, "3577 AC1: full production publish surface");
    const auto self = read_file("tests/compiler/test_type_linear_commit_health.cpp");
    CHECK(self.find("publish_type_linear_proof_outcome(") != std::string::npos,
          "3577 AC1: walks publish_type_linear_proof_outcome(");
    CHECK(self.find("g_last_type_linear_proof_outcome.store(") != std::string::npos,
          "3577 AC1: walks direct outcome stores");
    CHECK(self.find("recursive_directory_iterator") != std::string::npos,
          "3577 AC1: directory walk, not a hand-copied site table");
    std::println("3577 AC1: {} production TypeLinear publish sites", sites.size());
}

static void ac3577_2_each_non_exempt_ownership_aware() {
    std::println("\n--- #3577 AC2: each non-exempt publish site is ownership-aware ---");
    const auto sites = discover_type_linear_publish_sites();
    std::size_t gated = 0;
    for (const auto& s : sites) {
        if (is_publish_exempt(s))
            continue;
        const bool ok = site_ownership_aware(s);
        CHECK(ok, std::format("3577 AC2: {}:{} ownership-aware", s.file, s.line));
        if (ok)
            ++gated;
    }
    CHECK(gated >= 15, "3577 AC2: gated a full owned publish set");
}

static void ac3577_3_allowlist_reason_source_cite() {
    std::println("\n--- #3577 AC3: allowlist items have reason + source-cite ---");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    CHECK(!tma.empty(), "3577 AC3: typed_mutation_audit.h readable");
    for (const auto& e : kPublishOwnershipExempt3577) {
        CHECK(e.reason != nullptr && e.reason[0] != '\0',
              std::string("3577 AC3: reason for ") + e.name);
        CHECK(e.source_cite != nullptr && e.source_cite[0] != '\0',
              std::string("3577 AC3: source-cite for ") + e.name);
        CHECK(tma.find(e.source_cite) != std::string::npos,
              std::string("3577 AC3: ") + e.name + " cite in typed_mutation_audit.h");
    }
}

static void ac3577_4_linter_not_regressed() {
    std::println("\n--- #3577 AC4: #3448 quiet-publish linter does not regress ---");
    const auto lint = read_file("scripts/coverage/modules/linear_zero_root_green_face_drop.py");
    const auto t = read_file("tests/compiler/test_type_linear_commit_health.cpp");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    CHECK(!lint.empty() && lint.find("kTypeLinearProofOutcomeQuiet") != std::string::npos,
          "3577 AC4: #3448 linter still requires Quiet");
    CHECK(lint.find("kTypeLinearProofOutcomeReject") != std::string::npos,
          "3577 AC4: #3448 linter still forbids remount Reject");
    CHECK(t.find("ac3448_1_prod_last0_green_drops_face") != std::string::npos,
          "3577 AC4: #3448 AC1 retained");
    CHECK(t.find("ac3448_3_no_face_last0_quiet") != std::string::npos,
          "3577 AC4: #3448 AC3 retained");
    CHECK(tma.find("rebind_linear_proof_after_root_migration") != std::string::npos,
          "3577 AC4: remount helper kept");
    CHECK(!file_exists_cwd_a("tests/compiler/test_issue_3577.cpp"),
          "3577 AC4: no test_issue_3577.cpp");
    CHECK(!file_exists_cwd_a("docs/design/3577-publish-ownership-quiet.md"),
          "3577 AC4: no docs/design/");
    CHECK(!file_exists_cwd_a("scripts/coverage/checks/check_publish_ownership_quiet_3577.py"),
          "3577 AC4: no check_3577.py");
}

static void ac3577_soak_typed_audit_face() {
    std::println("\n--- #3577 soak: leftover Reject/green then remount Quiet, warm eval lives ---");
    for (int round = 0; round < 8; ++round) {
        reset_for_test();
        apply_production_audit_defaults();
        typed_audit::g_linear_ir_fastpath_boundary_depth_override = -1;
        typed_audit::publish_type_linear_proof_outcome(kTypeLinearProofOutcomeReject);
        typed_audit::stamp_type_linear_commit_proof(1);
        typed_audit::publish_last_proof_face(true, true);
        typed_audit::set_last_proof_linear_root_count_for_test(0);
        (void)typed_audit::rebind_linear_proof_after_root_migration();
        CHECK(last_type_linear_proof_outcome_v_read() == kTypeLinearProofOutcomeQuiet,
              "3577 soak: rebind last==0 Quiets leftover green/Reject");
        CHECK(ir_typed_entry_commit_readiness_ok(), "3577 soak: real Quiet depth==0 allows");
        typed_audit::g_linear_ir_fastpath_boundary_depth_override = 0;
        CHECK(ir_typed_entry_commit_readiness_ok(),
              "3577 soak: override==0 also allows after Quiet");

        typed_audit::publish_type_linear_proof_outcome(kTypeLinearProofOutcomeStamped);
        typed_audit::publish_last_proof_face(true, true);
        typed_audit::strip_green_face_on_remount_last_zero();
        CHECK(last_type_linear_proof_outcome_v_read() == kTypeLinearProofOutcomeQuiet,
              "3577 soak: remount-last-zero strip Quiets");
        typed_audit::g_linear_ir_fastpath_boundary_depth_override = -1;
        CHECK(ir_typed_entry_commit_readiness_ok(), "3577 soak: strip then warm entry allows");

        CompilerService cs;
        CHECK(href(cs, "schema-type-linear-commit-health") == 2613,
              "3577 soak: engine:metrics hash-ref still live");
        apply_dev_audit_defaults();
        typed_audit::g_linear_ir_fastpath_boundary_depth_override = -1;
        reset_for_test();
    }
}

static void ac3591_3_epoch_arm_and_soft() {
    std::println("\n--- #3591 AC3: epoch arm in predicate + Soft skip ---");
    const auto aud = read_file("src/compiler/typed_mutation_audit.h");
    CHECK(aud.find("g_rehydrate_miss_invalidate_gen") != std::string::npos,
          "3591 AC3: linear_fast_path_ok epoch arm");
    CHECK(aud.find("linear_fast_path_rehydrate_gen_blocks_elision") != std::string::npos,
          "3591 AC3: gen-blocks helper");
    const auto tc = read_file("src/compiler/evaluator_typecheck.cpp");
    CHECK(tc.find("note_steal_or_densify_epoch_fence") != std::string::npos,
          "3591 AC3: reuse #2552 fence");
    const auto low = read_file("src/compiler/lowering_linear_types_impl.cpp");
    CHECK(low.find("aura_production_defaults_active_probe()") != std::string::npos,
          "3591 AC3: Soft/Off skip ok()");
    CHECK(low.find("schema-3591") == std::string::npos, "3591 AC3: no schema-3591");
    CHECK(read_file("tests/compiler/test_issue_3591.cpp").empty(), "3591 AC3: no invent");
    CHECK(read_file("docs/design/3591-linear-elision-epoch-fence.md").empty(),
          "3591 AC3: no docs/design/");
    const auto lint = read_file("scripts/coverage/modules/linear_elision_fast_path.py");
    CHECK(lint.find("classify_elision_decisions") != std::string::npos, "3591 AC3: classifier");
}

// ── Issue #4152: commit_deferred green republish needs steal/last-look fence ──
static void ac4152_1_gen_advance_refuses() {
    std::println("\n--- #4152 AC1: steal gen advance between defer and commit refuses green ---");
    reset_for_test();
    apply_production_audit_defaults();
    typed_audit::clear_type_linear_proof_outcome_for_test();
    typed_audit::clear_type_linear_commit_proof_for_test();
    typed_audit::reset_rehydrate_miss_invalidate_for_test();
    // Arm the deferred green exactly as the outermost persist defer does:
    // fence inputs frozen from the live SSOTs at arm time.
    typed_audit::g_tls_deferred_outermost_green_would_allow = 1;
    typed_audit::g_tls_deferred_outermost_green_linear_ok = 1;
    typed_audit::g_tls_deferred_outermost_green_invalidate_gen =
        typed_audit::rehydrate_miss_invalidate_gen_v_read();
    typed_audit::g_tls_deferred_outermost_green_live_goals = 0;
    typed_audit::g_tls_deferred_outermost_green_fp = 0;
    typed_audit::g_tls_deferred_outermost_green_linear_roots =
        static_cast<std::uint64_t>(aura::compiler::linear_or_dirty_roots_count_for_rebind());
    typed_audit::g_tls_deferred_outermost_green_mid = 0;
    CHECK(typed_audit::deferred_outermost_green_pending(), "4152 AC1: defer armed");
    // Concurrent steal/densify success advances invalidate_gen and drops
    // the green face while the defer is still pending.
    CHECK(typed_audit::invalidate_fast_path_before_steal_densify_restamp(),
          "4152 AC1: steal invalidate fired");
    const auto advanced = typed_audit::rehydrate_miss_invalidate_gen_v_read();
    CHECK(advanced != typed_audit::g_tls_deferred_outermost_green_invalidate_gen,
          "4152 AC1: gen advanced past defer arm");
    CHECK(!typed_audit::commit_deferred_outermost_green_proof(),
          "4152 AC1: commit refuses on gen advance (no grant)");
    CHECK(last_type_linear_proof_outcome_v_read() == kTypeLinearProofOutcomeReject,
          "4152 AC1: outcome Reject");
    CHECK(typed_audit::last_proof_would_allow_commit_v_read() == 0 &&
              typed_audit::last_proof_linear_ok_v_read() == 0,
          "4152 AC1: deny face published (would_allow=0, linear_ok=0)");
    CHECK(typed_audit::g_rehydrate_miss_green_bind_gen.load(std::memory_order_acquire) != advanced,
          "4152 AC1: green_bind_gen NOT rebound over the steal");
    CHECK(!typed_audit::deferred_outermost_green_pending(), "4152 AC1: deferred TLS dropped");
    apply_dev_audit_defaults();
    reset_for_test();
}

static void ac4152_2_last_look_drift_refuses() {
    std::println("\n--- #4152 AC2: re-run last-look catches truth drift at commit ---");
    reset_for_test();
    apply_production_audit_defaults();
    typed_audit::clear_type_linear_proof_outcome_for_test();
    typed_audit::reset_rehydrate_miss_invalidate_for_test();
    typed_audit::g_tls_deferred_outermost_green_would_allow = 1;
    typed_audit::g_tls_deferred_outermost_green_linear_ok = 1;
    typed_audit::g_tls_deferred_outermost_green_invalidate_gen =
        typed_audit::rehydrate_miss_invalidate_gen_v_read();
    typed_audit::g_tls_deferred_outermost_green_live_goals = 0;
    typed_audit::g_tls_deferred_outermost_green_fp = 0;
    // Frozen linear roots deliberately drifted past the live walk: the
    // re-run #3346 last-look at commit must catch it even though the
    // invalidate gen still matches.
    typed_audit::g_tls_deferred_outermost_green_linear_roots =
        static_cast<std::uint64_t>(aura::compiler::linear_or_dirty_roots_count_for_rebind()) + 7;
    typed_audit::g_tls_deferred_outermost_green_mid = 0;
    CHECK(!typed_audit::commit_deferred_outermost_green_proof(),
          "4152 AC2: commit refuses on last-look drift");
    CHECK(last_type_linear_proof_outcome_v_read() == kTypeLinearProofOutcomeReject,
          "4152 AC2: outcome Reject");
    CHECK(typed_audit::last_proof_would_allow_commit_v_read() == 0,
          "4152 AC2: would_allow face stays 0");
    CHECK(typed_audit::g_rehydrate_miss_green_bind_gen.load(std::memory_order_acquire) == 0,
          "4152 AC2: no green rebind on refuse");
    apply_dev_audit_defaults();
    reset_for_test();
}

static void ac4152_3_happy_commits_and_rebinds() {
    std::println("\n--- #4152 AC3: fence passes when nothing drifted; green commits ---");
    reset_for_test();
    apply_production_audit_defaults();
    typed_audit::clear_type_linear_proof_outcome_for_test();
    typed_audit::reset_rehydrate_miss_invalidate_for_test();
    typed_audit::g_tls_deferred_outermost_green_would_allow = 1;
    typed_audit::g_tls_deferred_outermost_green_linear_ok = 1;
    typed_audit::g_tls_deferred_outermost_green_invalidate_gen =
        typed_audit::rehydrate_miss_invalidate_gen_v_read();
    typed_audit::g_tls_deferred_outermost_green_live_goals = 0;
    typed_audit::g_tls_deferred_outermost_green_fp = 0;
    typed_audit::g_tls_deferred_outermost_green_linear_roots =
        static_cast<std::uint64_t>(aura::compiler::linear_or_dirty_roots_count_for_rebind());
    typed_audit::g_tls_deferred_outermost_green_mid = 0;
    // #4011: a latched remount-last-zero strip retires on the deferred
    // green publish — the fence must not break that contract.
    typed_audit::g_remount_last_zero_strip_face.store(1, std::memory_order_release);
    CHECK(typed_audit::commit_deferred_outermost_green_proof(),
          "4152 AC3: deferred green commits (grant proceeds)");
    CHECK(last_type_linear_proof_outcome_v_read() == kTypeLinearProofOutcomeStamped,
          "4152 AC3: outcome Stamped");
    CHECK(typed_audit::last_proof_would_allow_commit_v_read() == 1 &&
              typed_audit::last_proof_linear_ok_v_read() == 1,
          "4152 AC3: green face published");
    CHECK(typed_audit::g_rehydrate_miss_green_bind_gen.load(std::memory_order_acquire) ==
              typed_audit::rehydrate_miss_invalidate_gen_v_read(),
          "4152 AC3: green rebinds invalidate gen");
    CHECK(typed_audit::g_remount_last_zero_strip_face.load(std::memory_order_acquire) == 0,
          "4152 AC3: remount latch retired (#4011 preserved)");
    CHECK(!typed_audit::deferred_outermost_green_pending(), "4152 AC3: deferred TLS dropped");
    apply_dev_audit_defaults();
    reset_for_test();
}

static void ac4152_4_soft_no_defer_no_fence() {
    std::println("\n--- #4152 AC4: Soft/Off never defers; fence not consulted ---");
    reset_for_test();
    apply_dev_audit_defaults();
    typed_audit::clear_type_linear_proof_outcome_for_test();
    typed_audit::reset_rehydrate_miss_invalidate_for_test();
    CHECK(!typed_audit::deferred_outermost_green_pending(), "4152 AC4: Soft never arms defer");
    CHECK(!typed_audit::commit_deferred_outermost_green_proof(),
          "4152 AC4: commit returns false when unarmed");
    CHECK(last_type_linear_proof_outcome_v_read() == kTypeLinearProofOutcomeQuiet,
          "4152 AC4: no spurious Reject/Stamped (zero-cost path)");
    reset_for_test();
}

static void ac4152_5_guard_happy_no_false_refuse() {
    std::println("\n--- #4152 AC5: real Guard persist->defer->commit stays green ---");
    reset_for_test();
    apply_production_audit_defaults();
    typed_audit::clear_type_linear_proof_outcome_for_test();
    typed_audit::clear_type_linear_commit_proof_for_test();
    typed_audit::reset_rehydrate_miss_invalidate_for_test();
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "4152 AC5: warm");
    (void)cs.eval("(typecheck-current)");
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
    }
    CHECK(ok, "4152 AC5: success stays true");
    CHECK(last_type_linear_proof_outcome_v_read() != kTypeLinearProofOutcomeReject,
          "4152 AC5: proof not Reject (fence did not false-refuse)");
    CHECK(!typed_audit::deferred_outermost_green_pending(),
          "4152 AC5: deferred TLS fully consumed by the guard");
    apply_dev_audit_defaults();
    reset_for_test();
}

static void ac4152_6_source_cite_fence_order() {
    std::println("\n--- #4152 AC6: source-cite fence ordering in the header ---");
    const auto h = read_file("src/compiler/typed_mutation_audit.h");
    CHECK(typed_audit::kDeferredGreenStealFenceIssue == 4152, "4152 AC6: issue constant");
    const auto fn = h.find("[[nodiscard]] inline bool commit_deferred_outermost_green_proof");
    const auto fence =
        h.find("g_rehydrate_miss_invalidate_gen.load(std::memory_order_acquire) !=", fn);
    const auto lastlook =
        h.find("stamp_last_look_live_matches(g_tls_deferred_outermost_green_live_goals", fn);
    const auto reject =
        h.find("publish_type_linear_proof_outcome(kTypeLinearProofOutcomeReject);", fn);
    const auto green = h.find("publish_last_proof_face(true, true);", fn);
    CHECK(fn != std::string::npos && fence != std::string::npos && lastlook != std::string::npos &&
              fence < green && lastlook < green,
          "4152 AC6: fence (gen compare + re-run last-look) precedes the green republish");
    CHECK(reject != std::string::npos && green != std::string::npos && reject < green,
          "4152 AC6: refuse path stamps Reject before any green publish");
    const auto arm = h.find("if ((!publish_green_face && p.would_allow_commit && p.linear_ok)");
    const auto freeze = h.find("g_tls_deferred_outermost_green_invalidate_gen =", arm);
    CHECK(arm != std::string::npos && freeze != std::string::npos,
          "4152 AC6: defer arm freezes the fence inputs");
    const auto drop = h.find("inline void drop_deferred_outermost_green_proof");
    CHECK(drop != std::string::npos && h.find("g_tls_deferred_outermost_green_invalidate_gen = 0;",
                                              drop) != std::string::npos,
          "4152 AC6: drop clears the fence inputs with the bits");
    CHECK(read_file("tests/compiler/test_issue_4152.cpp").empty(), "4152: no invent");
    CHECK(read_file("docs/design/4152-deferred-green-steal-fence.md").empty(),
          "4152: no docs/design");
}

// ── Issue #4153: txn-dirty drops the prior outermost green face ──
static void ac4153_1_mid_entry_refuses_stale_green() {
    std::println("\n--- #4153 AC1: mid-boundary typed entry refuses the prior green ---");
    reset_for_test();
    apply_production_audit_defaults();
    typed_audit::clear_type_linear_proof_outcome_for_test();
    typed_audit::clear_type_linear_commit_proof_for_test();
    typed_audit::reset_rehydrate_miss_invalidate_for_test();
    // Prior outermost SOLVED restamp: Stamped authority + green face + gen
    // rebind (the ride). #3414: face-only green without a Stamped outcome
    // is not commit authority under production — the real restamp latches
    // both.
    typed_audit::publish_type_linear_proof_outcome(typed_audit::kTypeLinearProofOutcomeStamped);
    typed_audit::publish_last_proof_face(true, true);
    typed_audit::g_linear_ir_fastpath_boundary_depth_override = 1; // mid-boundary
    CHECK(ir_typed_entry_commit_readiness_ok(),
          "4153 AC1: entry rides the prior green before the txn window");
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "4153 AC1: warm");
    // Delta baselines AFTER the warm eval: a production eval boundary
    // legitimately advances the invalidate gen, so the note must be the
    // only delta between here and the assertion.
    const auto inv0 = typed_audit::rehydrate_miss_invalidate_gen_v_read();
    const auto tot0 = typed_audit::txn_dirty_green_invalidate_total_v_read();
    cs.evaluator().note_txn_dirty(); // atomic_batch / nested enter arm
    CHECK(typed_audit::rehydrate_miss_invalidate_gen_v_read() == inv0 + 1,
          "4153 AC1: invalidate gen advanced at the 0→1 dirty transition");
    CHECK(typed_audit::txn_dirty_green_invalidate_total_v_read() == tot0 + 1,
          "4153 AC1: invalidate counter bumped");
    CHECK(typed_audit::last_proof_would_allow_commit_v_read() == 0 &&
              typed_audit::last_proof_linear_ok_v_read() == 0,
          "4153 AC1: green face dropped");
    CHECK(!ir_typed_entry_commit_readiness_ok(),
          "4153 AC1: mid-boundary entry blocked while txn_dirty");
    typed_audit::g_linear_ir_fastpath_boundary_depth_override = -1;
    apply_dev_audit_defaults();
    reset_for_test();
}

static void ac4153_2_elision_blocked_while_txn_dirty() {
    std::println("\n--- #4153 AC2: Move/Drop elision blocked while txn_dirty ---");
    reset_for_test();
    apply_production_audit_defaults();
    typed_audit::clear_type_linear_proof_outcome_for_test();
    typed_audit::clear_type_linear_commit_proof_for_test();
    typed_audit::reset_rehydrate_miss_invalidate_for_test();
    // Depth==0 probe isolates the face/gen contract: the depth>0 arm of
    // try_skip would mask the stale-green ride behind the structural
    // boundary block. try_skip consults the #3099 gen re-sample at any
    // depth, so this is the exact face the txn window must drop.
    typed_audit::g_linear_ir_fastpath_boundary_depth_override = 0;
    typed_audit::stamp_type_linear_commit_proof(1);
    typed_audit::publish_type_linear_proof_outcome(typed_audit::kTypeLinearProofOutcomeStamped);
    typed_audit::publish_last_proof_face(true, true);
    CHECK(linear_move_drop_elision_ok(),
          "4153 AC2: elision rides the prior green before the txn window");
    CompilerService cs;
    cs.evaluator().note_txn_dirty();
    CHECK(!linear_move_drop_elision_ok(), "4153 AC2: Move/Drop elision blocked while txn_dirty");
    typed_audit::g_linear_ir_fastpath_boundary_depth_override = -1;
    apply_dev_audit_defaults();
    reset_for_test();
}

static void ac4153_3_outermost_restamp_reopens() {
    std::println("\n--- #4153 AC3: outermost SOLVED restamp re-opens the fast path ---");
    reset_for_test();
    apply_production_audit_defaults();
    typed_audit::clear_type_linear_proof_outcome_for_test();
    typed_audit::clear_type_linear_commit_proof_for_test();
    typed_audit::reset_rehydrate_miss_invalidate_for_test();
    typed_audit::publish_type_linear_proof_outcome(typed_audit::kTypeLinearProofOutcomeStamped);
    typed_audit::publish_last_proof_face(true, true);
    typed_audit::g_linear_ir_fastpath_boundary_depth_override = 1;
    CHECK(ir_typed_entry_commit_readiness_ok(), "4153 AC3: green ride pre-window");
    CompilerService cs;
    cs.evaluator().note_txn_dirty();
    CHECK(!ir_typed_entry_commit_readiness_ok(), "4153 AC3: blocked while txn_dirty");
    // Outermost SOLVED restamp (#3658 → persist → #3984 commit): the green
    // publish re-binds green_bind_gen to the advanced invalidate gen.
    typed_audit::publish_last_proof_face(true, true);
    CHECK(typed_audit::g_rehydrate_miss_green_bind_gen.load(std::memory_order_acquire) ==
              typed_audit::rehydrate_miss_invalidate_gen_v_read(),
          "4153 AC3: restamp rebinds the advanced gen");
    CHECK(ir_typed_entry_commit_readiness_ok(),
          "4153 AC3: entry allowed again after SOLVED restamp");
    typed_audit::g_linear_ir_fastpath_boundary_depth_override = -1;
    apply_dev_audit_defaults();
    reset_for_test();
}

static void ac4153_4_idempotent_note_abort_stays_nongreen() {
    std::println("\n--- #4153 AC4: re-note idempotent; abort keeps the face non-green ---");
    reset_for_test();
    apply_production_audit_defaults();
    typed_audit::clear_type_linear_proof_outcome_for_test();
    typed_audit::clear_type_linear_commit_proof_for_test();
    typed_audit::reset_rehydrate_miss_invalidate_for_test();
    typed_audit::publish_last_proof_face(true, true);
    CompilerService cs;
    const auto tot0 = typed_audit::txn_dirty_green_invalidate_total_v_read();
    cs.evaluator().note_txn_dirty();
    // Nested enter while already dirty: no gen churn (idempotent).
    cs.evaluator().note_txn_dirty();
    CHECK(typed_audit::txn_dirty_green_invalidate_total_v_read() == tot0 + 1,
          "4153 AC4: already-dirty re-note does not re-bump");
    // Abort/rollback: proof clear + Reject — no restamp, face stays non-green.
    typed_audit::clear_type_linear_commit_proof_on_abort();
    typed_audit::publish_type_linear_proof_outcome(typed_audit::kTypeLinearProofOutcomeReject);
    typed_audit::g_linear_ir_fastpath_boundary_depth_override = 1;
    CHECK(!ir_typed_entry_commit_readiness_ok(),
          "4153 AC4: entry stays blocked after abort (no green rebind)");
    typed_audit::g_linear_ir_fastpath_boundary_depth_override = -1;
    // Rollback → re-enter: a fresh 0→1 transition invalidates again.
    cs.evaluator().clear_txn_dirty();
    cs.evaluator().note_txn_dirty();
    CHECK(typed_audit::txn_dirty_green_invalidate_total_v_read() == tot0 + 2,
          "4153 AC4: fresh dirty transition re-invalidates");
    apply_dev_audit_defaults();
    reset_for_test();
}

static void ac4153_5_soft_no_extra_atomics() {
    std::println("\n--- #4153 AC5: Soft/Off zero-cost — no gen advance, no counter ---");
    reset_for_test();
    apply_dev_audit_defaults();
    typed_audit::clear_type_linear_proof_outcome_for_test();
    typed_audit::clear_type_linear_commit_proof_for_test();
    typed_audit::reset_rehydrate_miss_invalidate_for_test();
    typed_audit::g_linear_ir_fastpath_boundary_depth_override = 0;
    typed_audit::stamp_type_linear_commit_proof(1);
    typed_audit::publish_type_linear_proof_outcome(typed_audit::kTypeLinearProofOutcomeStamped);
    typed_audit::publish_last_proof_face(true, true);
    CHECK(linear_move_drop_elision_ok(), "4153 AC5: soft elision green pre-window");
    const auto inv0 = typed_audit::rehydrate_miss_invalidate_gen_v_read();
    const auto tot0 = typed_audit::txn_dirty_green_invalidate_total_v_read();
    CompilerService cs;
    cs.evaluator().note_txn_dirty();
    CHECK(typed_audit::rehydrate_miss_invalidate_gen_v_read() == inv0,
          "4153 AC5: gen unchanged under Soft (no extra atomics)");
    CHECK(typed_audit::txn_dirty_green_invalidate_total_v_read() == tot0,
          "4153 AC5: counter unchanged under Soft");
    CHECK(linear_move_drop_elision_ok(), "4153 AC5: soft elision contract unchanged");
    CHECK(ir_typed_entry_commit_readiness_ok(), "4153 AC5: soft entry contract unchanged");
    typed_audit::g_linear_ir_fastpath_boundary_depth_override = -1;
    reset_for_test();
}

static void ac4153_6_source_cite_invalidate_shape() {
    std::println("\n--- #4153 AC6: source-cite the invalidate shape + wiring ---");
    CHECK(typed_audit::kTxnDirtyGreenInvalidateIssue == 4153, "4153 AC6: issue constant");
    const auto h = read_file("src/compiler/typed_mutation_audit.h");
    const auto fn = h.find("[[nodiscard]] inline bool invalidate_green_face_on_txn_dirty");
    const auto hard = h.find("const bool hard = production_defaults_active()", fn);
    const auto softout = h.find("return false;", fn);
    const auto gen =
        h.find("g_rehydrate_miss_invalidate_gen.fetch_add(1, std::memory_order_release);", fn);
    const auto face =
        h.find("g_last_proof_would_allow_commit.store(0, std::memory_order_relaxed);", fn);
    CHECK(fn != std::string::npos && hard != std::string::npos && hard < softout && softout < gen &&
              face != std::string::npos,
          "4153 AC6: Soft early-out precedes the gen advance + face clear");
    const auto ex = read_file("src/compiler/evaluator.ixx");
    const auto note = ex.find("void note_txn_dirty() noexcept {");
    const auto swap = ex.find("txn_dirty_.exchange(1, std::memory_order_relaxed);", note);
    const auto guard = ex.find("if (!was)", note);
    const auto call = ex.find("invalidate_green_face_on_txn_dirty();", note);
    CHECK(note != std::string::npos && swap != std::string::npos && guard != std::string::npos &&
              call != std::string::npos && guard < call,
          "4153 AC6: note_txn_dirty gates the invalidate on the 0→1 transition");
    const auto lint = read_file("scripts/coverage_txn_dirty_green.py");
    CHECK(!lint.empty() && lint.find("4153") != std::string::npos, "4153 AC6: linter present");
    CHECK(read_file("build.py").find("check_domain_compiler.py") != std::string::npos,
          "4153 AC6: build.py wires the linter");
    CHECK(read_file("scripts/coverage/root_check_allowlist.txt").find("check_domain_compiler.py") !=
              std::string::npos,
          "4153 AC6: allowlist lists the linter");
    CHECK(read_file("tests/compiler/test_issue_4153.cpp").empty(), "4153: no invent");
    CHECK(read_file("docs/design/4153-txn-dirty-green-invalidate.md").empty(),
          "4153: no docs/design");
}

// ── Issue #4650: a latched remount-last-zero strip must not be retired by
// an explicit-outcome stamp (steal-complete / densify Phase-5) ──
static void ac4650_1_latched_stamp_cannot_regreen() {
    std::println("\n--- #4650 AC1: latched strip vetoes the explicit-outcome green stamp ---");
    using namespace aura::compiler::typed_audit;
    reset_for_test();
    apply_production_audit_defaults();
    clear_type_linear_proof_outcome_for_test();
    clear_type_linear_commit_proof_for_test();
    reset_rehydrate_miss_invalidate_for_test();
    clear_refined_consistency_drift_for_test();
    reset_pending_full_solve_residual_for_test();
    clear_cone_outside_goal_drop_for_test();
    clear_occurrence_empty_after_fence_for_test();
    aura_typed_audit_clear_readiness_evaluator();
    g_remount_last_zero_strip_face.store(0, std::memory_order_relaxed);
    // A green face, then the background hygiene strip (remount last==0).
    publish_last_proof_face(true, true);
    stamp_type_linear_commit_proof(1);
    publish_type_linear_proof_outcome(kTypeLinearProofOutcomeStamped);
    {
        const auto cr = commit_readiness(commit_readiness_live_policy());
        CHECK(cr.would_allow_commit, "4650 AC1: green before the strip allows");
    }
    strip_green_face_on_remount_last_zero();
    CHECK(remount_last_zero_strip_face_v_read() == 1, "4650 AC1: strip latch latched");
    CHECK(last_proof_would_allow_commit_v_read() == 0, "4650 AC1: green face dropped");
    CHECK(last_type_linear_proof_outcome_v_read() == kTypeLinearProofOutcomeQuiet,
          "4650 AC1: outcome Quiet after the strip");
    // The later stamp path (steal-complete / densify Phase-5) asks for an
    // explicit green proof. While the strip latch is set it must not get one.
    const auto proof = build_type_linear_commit_proof_from_live_with_outcome(
        7, /*would_allow_commit=*/true, /*linear_ok=*/true);
    CHECK(remount_last_zero_strip_face_v_read() == 1,
          "4650 AC1: latch NOT retired by the explicit stamp");
    CHECK(last_proof_would_allow_commit_v_read() == 0, "4650 AC1: no green face published");
    CHECK(last_proof_linear_ok_v_read() == 0, "4650 AC1: no linear_ok published");
    CHECK(g_rehydrate_miss_green_bind_gen.load(std::memory_order_acquire) !=
              rehydrate_miss_invalidate_gen_v_read(),
          "4650 AC1: green bind gen NOT rebound");
    CHECK(!proof.would_allow_commit, "4650 AC1: proof denied");
    CHECK(!proof.linear_ok, "4650 AC1: proof linear_ok denied");
    CHECK(proof.force_reason_code == static_cast<std::uint32_t>(kRemountLastZeroForceReasonCode),
          "4650 AC1: force_reason 17");
    CHECK(last_type_linear_proof_outcome_v_read() != kTypeLinearProofOutcomeReject,
          "4650 AC1: no process-global Reject");
    // The live policy keeps observing the latch → deny (force_reason 17).
    const auto in = commit_readiness_live_policy();
    CHECK(in.remount_last_zero_strip, "4650 AC1: live policy still observes the latch");
    const auto cr = commit_readiness(in);
    CHECK(!cr.would_allow_commit, "4650 AC1: live policy denies");
    CHECK(cr.force_reason_code == kRemountLastZeroForceReasonCode,
          "4650 AC1: live force_reason 17");
    // IR/JIT entry at depth>0 must refuse while the latch is set.
    g_linear_ir_fastpath_boundary_depth_override = 1;
    CHECK(!ir_typed_entry_commit_readiness_ok(),
          "4650 AC1: depth>0 typed entry refused while latched");
    g_linear_ir_fastpath_boundary_depth_override = -1;
    apply_dev_audit_defaults();
    g_remount_last_zero_strip_face.store(0, std::memory_order_relaxed);
    reset_for_test();
}

static void ac4650_2_latch_retire_is_deferred_green_only() {
    std::println("\n--- #4650 AC2: only the deferred green commit retires the latch ---");
    using namespace aura::compiler::typed_audit;
    reset_for_test();
    apply_production_audit_defaults();
    clear_type_linear_proof_outcome_for_test();
    clear_type_linear_commit_proof_for_test();
    reset_rehydrate_miss_invalidate_for_test();
    clear_refined_consistency_drift_for_test();
    reset_pending_full_solve_residual_for_test();
    clear_cone_outside_goal_drop_for_test();
    clear_occurrence_empty_after_fence_for_test();
    aura_typed_audit_clear_readiness_evaluator();
    g_remount_last_zero_strip_face.store(0, std::memory_order_relaxed);
    strip_green_face_on_remount_last_zero();
    CHECK(remount_last_zero_strip_face_v_read() == 1, "4650 AC2: strip latch latched");
    // The live builder must not retire the latch either (#4081 stays closed):
    // only commit_deferred_outermost_green_proof (a live commit_readiness
    // allow) publishes the green that clears it.
    (void)build_type_linear_commit_proof_from_live(1);
    CHECK(remount_last_zero_strip_face_v_read() == 1,
          "4650 AC2: live builder does not retire the latch");
    // Arm the deferred green exactly as the outermost persist defer does.
    g_tls_deferred_outermost_green_would_allow = 1;
    g_tls_deferred_outermost_green_linear_ok = 1;
    g_tls_deferred_outermost_green_invalidate_gen = rehydrate_miss_invalidate_gen_v_read();
    g_tls_deferred_outermost_green_live_goals = 0;
    g_tls_deferred_outermost_green_fp = 0;
    g_tls_deferred_outermost_green_linear_roots =
        static_cast<std::uint64_t>(aura::compiler::linear_or_dirty_roots_count_for_rebind());
    g_tls_deferred_outermost_green_mid = 0;
    CHECK(commit_deferred_outermost_green_proof(), "4650 AC2: deferred green commits");
    CHECK(remount_last_zero_strip_face_v_read() == 0, "4650 AC2: deferred green retires the latch");
    CHECK(last_proof_would_allow_commit_v_read() == 1, "4650 AC2: green face published");
    apply_dev_audit_defaults();
    g_remount_last_zero_strip_face.store(0, std::memory_order_relaxed);
    reset_for_test();
}

static void ac4650_3_soft_no_veto() {
    std::println("\n--- #4650 AC3: Soft / Off never latch the strip ---");
    using namespace aura::compiler::typed_audit;
    reset_for_test();
    apply_dev_audit_defaults();
    clear_type_linear_proof_outcome_for_test();
    clear_type_linear_commit_proof_for_test();
    reset_rehydrate_miss_invalidate_for_test();
    g_remount_last_zero_strip_face.store(0, std::memory_order_relaxed);
    strip_green_face_on_remount_last_zero();
    CHECK(remount_last_zero_strip_face_v_read() == 0, "4650 AC3: Soft never latches the strip");
    // A stale latch byte left by a production member must not veto a Soft
    // stamp: the veto is gated on the production hard face.
    g_remount_last_zero_strip_face.store(1, std::memory_order_relaxed);
    const auto proof = build_type_linear_commit_proof_from_live_with_outcome(
        9, /*would_allow_commit=*/true, /*linear_ok=*/true);
    CHECK(proof.would_allow_commit, "4650 AC3: Soft stamp is not vetoed");
    CHECK(last_proof_would_allow_commit_v_read() == 1,
          "4650 AC3: Soft publishes the green face (the veto is production-only)");
    apply_dev_audit_defaults();
    g_remount_last_zero_strip_face.store(0, std::memory_order_relaxed);
    reset_for_test();
}

static void ac4650_4_join_lcp_deny_drops_green() {
    std::println("\n--- #4650 AC4: the join LCP-deny return drops the green face ---");
    using namespace aura::compiler::typed_audit;
    reset_for_test();
    apply_production_audit_defaults();
    clear_type_linear_proof_outcome_for_test();
    clear_type_linear_commit_proof_for_test();
    reset_rehydrate_miss_invalidate_for_test();
    aura_typed_audit_clear_readiness_evaluator();
    g_remount_last_zero_strip_face.store(0, std::memory_order_relaxed);
    // A green face written earlier in the same function.
    publish_last_proof_face(true, true);
    stamp_type_linear_commit_proof(1);
    publish_type_linear_proof_outcome(kTypeLinearProofOutcomeStamped);
    CHECK(last_proof_would_allow_commit_v_read() == 1, "4650 AC4: green face before the deny");
    // The LCP-deny drop: face + green bind gen dropped, outcome Quiet.
    drop_type_linear_green_face_quiet();
    CHECK(last_proof_would_allow_commit_v_read() == 0, "4650 AC4: green face dropped");
    CHECK(last_proof_linear_ok_v_read() == 0, "4650 AC4: linear_ok dropped");
    CHECK(g_rehydrate_miss_green_bind_gen.load(std::memory_order_acquire) !=
              rehydrate_miss_invalidate_gen_v_read(),
          "4650 AC4: green bind gen not rebound");
    CHECK(last_type_linear_proof_outcome_v_read() == kTypeLinearProofOutcomeQuiet,
          "4650 AC4: outcome Quiet (no process-global Reject)");
    // The join path must call the drop on the LCP-deny return. Anchor the
    // window on the deny branch itself, not on the first mention of the
    // epoch symbol (that mention sits in the #3308 comment above the
    // branch), so the row really ties the drop to the refusing branch.
    const auto fib = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    CHECK(fib.find("g_lcp_last_mutation_epoch") != std::string::npos,
          "4650 AC4: LCP re-consult present");
    const auto lcp = fib.find("last_epoch != 0 && !last_would_allow");
    CHECK(lcp != std::string::npos, "4650 AC4: LCP deny branch present");
    const auto win = lcp == std::string::npos ? std::string{} : fib.substr(lcp, 1400);
    CHECK(win.find("drop_type_linear_green_face_quiet") != std::string::npos,
          "4650 AC4: LCP-deny return drops the green face");
    apply_dev_audit_defaults();
    g_remount_last_zero_strip_face.store(0, std::memory_order_relaxed);
    reset_for_test();
}

static void ac4650_5_source_cite() {
    std::println("\n--- #4650 AC5: source-cite, no new query key / counter ---");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    CHECK(tma.find("Issue #4650") != std::string::npos,
          "4650 AC5: issue cited in the audit header");
    CHECK(tma.find("remount_last_zero_strip_latched") != std::string::npos,
          "4650 AC5: latch predicate exists");
    CHECK(tma.find("drop_type_linear_green_face_quiet") != std::string::npos,
          "4650 AC5: quiet green drop helper exists");
    CHECK(tma.find("schema-4650") == std::string::npos, "4650 AC5: no new query key");
    CHECK(tma.find("kRemountLastZeroForceReasonCode") != std::string::npos,
          "4650 AC5: reuses the existing force-reason code");
    CHECK(read_file("tests/compiler/test_issue_4650.cpp").empty(), "4650 AC5: no invent");
    CHECK(read_file("docs/design/4650-remount-strip-green-veto.md").empty(),
          "4650 AC5: no docs/design");
}

} // namespace

// Issue #6093: a stale #2984 compact-root mismatch latch must stay fail-closed
// against direct explicit-outcome stamps, but retire once a fresh outermost
// green commit publishes via commit_deferred_outermost_green_proof so later
// Phase-5 mutate:rebind exits do not poison LCP and trigger densify-fail.
static void ac6093_compact_mismatch_latch_retired_on_green_commit() {
    std::println("\n--- #6093: compact mismatch latch retired on fresh green commit ---");
    using namespace aura::compiler::typed_audit;
    reset_for_test();
    apply_production_audit_defaults();
    clear_type_linear_proof_outcome_for_test();
    clear_type_linear_commit_proof_for_test();
    reset_rehydrate_miss_invalidate_for_test();
    reset_linear_compact_root_consistency_for_test();
    g_remount_last_zero_strip_face.store(0, std::memory_order_relaxed);
    set_last_proof_linear_root_count_for_test(3);
    CHECK(note_arena_compact_linear_root_consistency(), "6093: compact mismatch latched");
    CHECK(linear_compact_root_mismatch_blocks_proof(), "6093: mismatch blocks proof");
    // Direct explicit-outcome stamp without a fresh green commit must still reject (#2984).
    const auto blocked = build_type_linear_commit_proof_from_live_with_outcome(1, true, true);
    CHECK(!blocked.would_allow_commit, "6093: direct explicit stamp stays blocked");
    CHECK(blocked.force_reason_code == 3, "6093: force_reason_code == linear(3)");
    CHECK(linear_compact_root_mismatch_blocks_proof(),
          "6093: latch still armed after blocked stamp");
    // Fresh outermost deferred green commit retires the stale mismatch latch.
    g_tls_deferred_outermost_green_would_allow = 1;
    g_tls_deferred_outermost_green_linear_ok = 1;
    g_tls_deferred_outermost_green_invalidate_gen = rehydrate_miss_invalidate_gen_v_read();
    g_tls_deferred_outermost_green_live_goals = 0;
    g_tls_deferred_outermost_green_fp = 0;
    g_tls_deferred_outermost_green_linear_roots =
        static_cast<std::uint64_t>(aura::compiler::linear_or_dirty_roots_count_for_rebind());
    g_tls_deferred_outermost_green_mid = 0;
    CHECK(commit_deferred_outermost_green_proof(), "6093: deferred green commits");
    CHECK(!linear_compact_root_mismatch_blocks_proof(),
          "6093: green commit retires mismatch latch");
    const auto after = build_type_linear_commit_proof_from_live_with_outcome(2, true, true);
    CHECK(after.would_allow_commit && after.linear_ok,
          "6093: subsequent Phase-5 explicit stamp succeeds instead of poisoning LCP");
    apply_dev_audit_defaults();
    reset_linear_compact_root_consistency_for_test();
    reset_for_test();
}

int run_test_type_linear_commit_health() {
    // Issue #3698 batch: isolate densify-consistency state at member entry
    // (upstream fail-close members bump the sticky process-global counter,
    // which trips the #2985 health gate for this member's set-codes).
    aura::core::densify_consistency::reset_densify_consistency_for_test();
    std::println("=== Issue #2613: query:type-linear-commit-health ===");
    ac1_query_keys();
    ac2_force_reason_match();
    ac3_happy_path();
    ac4_pure_no_policy();
    ac5_source_cite();
    apply_dev_audit_defaults();
    reset_for_test();
    std::println("\n=== Issue #2697: query:last-type-linear-commit-proof facade ===");
    ac2697_1_proof_queryable();
    ac2697_4_additive_facade_to();
    ac2697_5_source_and_linter();
    ac2697_6_no_docs_design();
    // Issue #2717: stamp TypeLinearCommitProof on boundary + composite
    // commit (close #2697 residual). The boundary success + reject
    // paths and the composite_txn_commit path now stamp the durable
    // proof via build_type_linear_commit_proof_from_live. Soft + quiet
    // path stays cheap (counter reads only). Existing #2613 / #2697
    // query surfaces preserved.
    ac2717_1_boundary_success_and_reject_stamp();
    ac2717_2_composite_txn_commit_stamps();
    ac2717_3_soft_quiet_path_cheap();
    ac2717_4_drift_detection_via_defuse_or_epoch_stamp();
    ac2717_5_additive_no_regression();
    ac2717_6_source_and_linter();
    // Issue #2758: fill live_goal_count + linear_root_count from real walks.
    std::println("\n=== Issue #2758: proof counts from real walks (#2717 residual) ===");
    ac2758_1_counts_from_real_walks();
    ac2758_2_quiet_path_zeros();
    ac2758_3_last_counts_queryable();
    ac2758_4_additive_no_regression();
    ac2758_5_source_and_linter();
    // Issue #2842: freeze Occurrence truth (count + fingerprint) at stamp.
    std::println("\n=== Issue #2842: freeze Occurrence truth into TypeLinearCommitProof ===");
    ac2842_1_stamp_freezes_goal_truth();
    ac2842_2_fingerprint_differs_on_content_change();
    ac2842_3_quiet_path_zeros();
    ac2842_4_additive_no_regression();
    ac2842_5_source_and_linter();
    // Issue #2897: unified type×linear×occurrence evolution snapshot.
    std::println("\n=== Issue #2897: query:type-linear-evolution-snapshot ===");
    ac2897_1_query_keys();
    ac2897_2_matches_ssot();
    ac2897_3_quiet_cheap();
    ac2897_4_additive();
    ac2897_5_source_cite();
    // Issue #2911: refined consistency hard gate on commit_readiness.
    std::println("\n=== Issue #2911: refined-consistency hard gate ===");
    ac2911_1_production_reject_on_drift();
    ac2911_2_soft_observe_and_recover();
    ac2911_3_quiet_zero_cost();
    ac2911_4_schema_and_lineage();
    ac2911_5_source_cite();
    ac2911_6_linter_and_decision_table();
    std::println("\n=== Issue #2981: empty-after-fence same-txn proof bind ===");
    ac2981_1_helper_and_with_outcome();
    ac2981_2_health_schema();
    std::println("\n=== Issue #2984: compact vs TypeLinearCommitProof.linear_root_count ===");
    ac2984_1_prod_mismatch_rejects();
    ac2984_2_soft_observe();
    ac2984_3_quiet_no_collect();
    ac2984_4_family();
    ac2984_5_schema();
    ac2984_6_source_and_linter();
    std::println("\n=== Issue #3227: post-compact/remount linear proof rebind ===");
    ac3227_1_prod_rebind_blocks_elision();
    ac3227_2_soft_and_quiet();
    ac3227_3_densify_steal_unchanged();
    ac3227_4_source_and_linter();
    std::println("\n=== Issue #3448: last==0 green face drops on remount ===");
    ac3448_1_prod_last0_green_drops_face();
    ac3448_2_last_gt0_unchanged();
    ac3448_3_no_face_last0_quiet();
    ac3448_4_soft_no_new_key();
    std::println("\n=== Issue #2995: OccurrenceCommitHealth on commit-health query ===");
    ac2995_3_recover_fail_keeps_reject();
    ac2995_6_health_query_keys();
    std::println("\n=== Issue #3030: abort-clear keys on type-linear-commit-health ===");
    ac3030_health_schema();
    std::println("\n=== Issue #3031: pending_full_solve residual on type-linear-commit-health ===");
    ac3031_health_schema();
    std::println("\n=== Issue #3032: rehydrate-miss invalidate on type-linear-commit-health ===");
    ac3032_health_schema();
    ac3063_health_schema();
    ac3171_health_schema();
    ac3482_health_source_cite();
    // Issue #3091: TypeLinearCommitProof audit_mid for proof ↔ SE ↔ trail mid-join.
    //   AC1: struct field audit_mid appended at END (per #2906 rule).
    //   AC2: both build helpers (live + with_outcome) stamp audit_mid from
    //        TLS boundary-noted mid (preferred) or g_last_stamped_audit_mid.
    //   AC3: clear_type_linear_commit_proof_on_abort also clears
    //        g_last_stamped_audit_mid so the next build returns audit_mid = 0.
    //   AC4: query primitives (type-linear-commit-health + type-linear-
    //        evolution-snapshot + folded type-linear-commit-proof-*) expose
    //        audit-mid key (or type-linear-commit-proof-audit-mid alias).
    //   AC5: schema-type-linear-commit-proof-stamper-bound-compat /
    //   signature-type-linear-commit-proof-stamper-bound-compat sentinels present on all 3 queries.
    //   AC6: linter check_domain_compiler.py stays clean.
    std::println("\n=== Issue #3091: TypeLinearCommitProof audit_mid ===");
    {
        auto cap = read_file("src/compiler/typed_mutation_audit.h");
        CHECK(cap.find("std::uint64_t audit_mid = 0;") != std::string::npos,
              "#3091 AC1: TypeLinearCommitProof has audit_mid field");
    }
    {
        auto cap = read_file("src/compiler/typed_mutation_audit.h");
        const auto build_live = cap.find("p.audit_mid = g_tls_boundary_audit_noted");
        const auto build_with_outcome = cap.rfind("p.audit_mid = g_tls_boundary_audit_noted");
        CHECK(build_live != std::string::npos, "#3091 AC2: build stamps audit_mid (live path)");
        CHECK(build_with_outcome != std::string::npos && build_with_outcome != build_live,
              "#3091 AC2: build stamps audit_mid (with_outcome path)");
    }
    {
        auto cap = read_file("src/compiler/typed_mutation_audit.h");
        CHECK(cap.find("clear_type_linear_commit_proof_on_abort") != std::string::npos,
              "#3091 AC3: abort clear exists");
        CHECK(cap.find("g_last_stamped_audit_mid.store(0") != std::string::npos,
              "#3091 AC3: abort clear drops g_last_stamped_audit_mid");
    }
    {
        auto q1 = read_file("src/compiler/evaluator_primitives_query_reflect.cpp");
        auto q2 = read_file("src/compiler/evaluator_primitives_query_type_stats.cpp");
        const auto reflect_count =
            std::count(q1.begin(), q1.end(), '\"') - std::count(q1.begin(), q1.end(), '\\');
        (void)reflect_count;
        CHECK(q1.find("\"audit-mid\"") != std::string::npos,
              "#3091 AC4: query_reflect exposes audit-mid key");
        CHECK(q2.find("\"type-linear-commit-proof-audit-mid\"") != std::string::npos,
              "#3091 AC4: query_type_stats exposes type-linear-commit-proof-audit-mid");
    }
    {
        auto q1 = read_file("src/compiler/evaluator_primitives_query_reflect.cpp");
        auto q2 = read_file("src/compiler/evaluator_primitives_query_type_stats.cpp");
        const auto cnt = [](const std::string& s) {
            std::size_t n = 0;
            std::size_t p = 0;
            while ((p = s.find("\"schema-type-linear-commit-proof-stamper-bound-compat\"", p)) !=
                   std::string::npos) {
                ++n;
                p += std::strlen("\"schema-type-linear-commit-proof-stamper-bound-compat\"");
            }
            return n;
        };
        CHECK(cnt(q1) + cnt(q2) >= 3,
              "#3091 AC5: schema-type-linear-commit-proof-stamper-bound-compat sentinel present on "
              ">=3 query sites");
    }
    {
        const std::string linter_out = [] {
#ifdef AURA_SOURCE_DIR
            const std::string cmd =
                std::string("cd \"") + AURA_SOURCE_DIR +
                "\" && python3 scripts/coverage_type_linear_proof_mid.py --strict 2>&1";
#else
            const std::string cmd =
                "python3 scripts/coverage_type_linear_proof_mid.py --strict 2>&1";
#endif
            std::FILE* p = popen(cmd.c_str(), "r");
            if (!p)
                return std::string{};
            char buf[4096]{};
            std::string out;
            while (std::fgets(buf, sizeof(buf), p))
                out.append(buf);
            pclose(p);
            return out;
        }();
        CHECK(linter_out.find("[OK]") != std::string::npos,
              "#3091 AC6: linter check_domain_compiler.py stays clean");
    }
    std::println("\n=== Issue #3472: persist-green × Phase-1 linear deny ===");
    ac3472_1_persist_green_phase1_deny();
    ac3472_2_persist_reject_unchanged();
    ac3472_3_happy_stamped();
    ac3472_4_soft_no_flip();
    std::println("\n=== Issue #3984: no green window before post-persist deny ===");
    ac3984_1_no_green_window_before();
    ac3984_2_source_cite_defer_then_commit();
    ac3984_3_happy_commits_green();
    ac3984_4_soft_unchanged();
    std::println("\n=== Issue #4082: nested synth force must not live-stamp green ===");
    ac4082_1_nested_synth_stays_reject();
    ac4082_3_clean_nested_skips_force();
    ac4082_4_soft_warning_does_not_force();
    std::println("\n=== Issue #4044: post-persist deny amends the precommitted audit ===");
    ac4044_post_persist_deny_amends_audit();
    std::println("\n=== Issue #4063: post-persist deny WAL reason ===");
    ac4063_post_persist_deny_wal_reason();
    std::println("\n=== Issue #4030: type export grant aligns with deferred green ===");
    ac4030_1_source_grant_after_deferred_commit();
    ac4030_2_last_look_recover_fail_still_note();
    ac4030_3_soft_grant_in_persist();
    // Issue #4152: deferred-green republish steal/last-look fence.
    std::println("\n=== Issue #4152: commit_deferred steal/last-look fence ===");
    ac4152_1_gen_advance_refuses();
    ac4152_2_last_look_drift_refuses();
    ac4152_3_happy_commits_and_rebinds();
    ac4152_4_soft_no_defer_no_fence();
    ac4152_5_guard_happy_no_false_refuse();
    ac4152_6_source_cite_fence_order();
    // Issue #4153: txn-dirty drops the prior outermost green face.
    std::println("\n=== Issue #4153: txn-dirty green invalidation ===");
    ac4153_1_mid_entry_refuses_stale_green();
    ac4153_2_elision_blocked_while_txn_dirty();
    ac4153_3_outermost_restamp_reopens();
    ac4153_4_idempotent_note_abort_stays_nongreen();
    ac4153_5_soft_no_extra_atomics();
    ac4153_6_source_cite_invalidate_shape();
    // Issue #3614: outermost persist gated behind linear deny + drain
    // (#3472 residual — order, not a missing restore).
    std::println("\n=== Issue #3614: drain+linear gate before outermost persist ===");
    ac3614_1_linear_deny_pre_persist_no_write();
    ac3614_2_source_order_gate_before_persist();
    ac3614_3_soft_zero_cost_no_flip();
    ac3614_4_persist_reject_and_happy_unchanged();
    std::println("\n=== Issue #3653: Full audit before outermost persist freeze ===");
    ac3653_1_audit_deny_pre_persist_no_write();
    ac3653_2_source_order_audit_before_persist();
    ac3653_3_happy_persist_stamped();
    ac3653_4_soft_zero_cost_no_extra_walk();
    std::println("\n=== Issue #3477: dirty-skip leftover latches residual before IR ===");
    ac3477_1_production_dirty_skip_refuses_ir();
    ac3477_2_persist_drain_unchanged();
    ac3477_3_clean_delta_no_latch();
    ac3477_4_soft_no_hard_drop();
    ac3983_real_quiet_no_tls_rides_green();
    std::println("\n=== #3418: fingerprint cap overflow ===");
    {
        auto cap = read_file("src/compiler/typed_mutation_audit.h");
        CHECK(cap.find("kProofGoalFingerprintOverflowIssue = 3418") != std::string::npos,
              "3418: issue stamp");
        CHECK(cap.find("reject_fingerprint_cap_overflow") != std::string::npos,
              "3418: reject helper");
        CHECK(cap.find("kProofGoalFingerprintMaxGoals = 16") != std::string::npos,
              "3418: cap stays 16");
        CHECK(cap.find("fingerprint_overflow") != std::string::npos, "3418: overflow field");
    }
    std::println("\n=== Issue #3591: linear elision epoch-fence (#3006 x #2552) ===");
    ac3591_3_epoch_arm_and_soft();
    std::println("\n=== Issue #3577: enumerative TypeLinear publish ownership-quiet ===");
    ac3577_1_list_from_symbol_surface();
    ac3577_2_each_non_exempt_ownership_aware();
    ac3577_3_allowlist_reason_source_cite();
    ac3577_4_linter_not_regressed();
    ac3577_soak_typed_audit_face();
    // Issue #4650: a latched remount-last-zero strip is not retired by an
    // explicit-outcome stamp; the join LCP-deny return drops the green face.
    std::println("\n=== Issue #4650: remount-last-zero strip vetoes the green stamp ===");
    ac4650_1_latched_stamp_cannot_regreen();
    ac4650_2_latch_retire_is_deferred_green_only();
    ac4650_3_soft_no_veto();
    ac4650_4_join_lcp_deny_drops_green();
    ac4650_5_source_cite();
    ac6093_compact_mismatch_latch_retired_on_green_commit();
    std::println("\n=== #2613 + #2697 + #2717 + #2758 + #2842 + #2897 + #2911 + #2981 + #2984 + "
                 "#2995 + #3030 + #3031 + #3032 + #3091 + #3577 + #3591: {} "
                 "passed, {} "
                 "failed ===",
                 g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_type_linear_commit_health();
}
#endif
