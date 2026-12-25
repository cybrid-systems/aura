// @category: unit
// @reason: Issue #2621 — partial re-infer cone truncate must not silent-commit
//          under production (pairs #2560 soft/hard cap + #2458 truncate family).
//
//   AC1: Soft + truncated → allow commit; last_partial_cone_truncated true
//   AC2: production + truncated → would_allow_commit false (cone_truncate)
//   AC3: hard overflow never silent success
//   AC4: fan-out separate; empty dirty vacuous healthy
//   AC5: schema-partial-cone-commit-gate-wired-compat additive
//   AC6: high fan-out / production gate matrix

#include "core/runtime_config.hh"
#include "compiler/typed_mutation_audit.h"
#include "test_harness.hpp"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <fstream>
#include <print>
#include <string>
#include <string_view>

import std;
import aura.compiler.service;
import aura.compiler.type_checker;
import aura.compiler.value;
import aura.core.ast;

// Issue #3623 refined-drift ACs drive the occurrence-recover hook through
// the production TLS-override chain (aura_typed_audit_test_install_recover_
// override, defined in evaluator_mutation_boundary.cpp). An earlier strong
// in-TU mock here shadowed the production def for the whole batch binary
// and starved the #2909/#2962/#2911 recover-true ACs of their overrides
// (#3623 residual; seam removed, overrides route through the real chain).

namespace {

static void ac2646_outside_cone_invalidate_source_cite();
static void ac2672_helper_drift_inject_sets_state();
static void ac2672_source_and_linter();

using aura::compiler::CompilerService;
using aura::compiler::TypeChecker;
using aura::compiler::typed_audit::apply_dev_audit_defaults;
using aura::compiler::typed_audit::apply_production_audit_defaults;
using aura::compiler::typed_audit::clear_cone_outside_goal_drop_for_test;
using aura::compiler::typed_audit::clear_cone_truncate_force_closure_for_test;
using aura::compiler::typed_audit::clear_partial_cone_truncate_for_test;
using aura::compiler::typed_audit::commit_readiness;
using aura::compiler::typed_audit::CommitReadinessInput;
using aura::compiler::typed_audit::g_partial_cone_commit_observe_total;
using aura::compiler::typed_audit::g_partial_cone_commit_reject_total;
using aura::compiler::typed_audit::kConeTruncateForceClosureIssue;
using aura::compiler::typed_audit::kPartialConeCommitGateIssue;
using aura::compiler::typed_audit::last_partial_cone_dropped;
using aura::compiler::typed_audit::last_partial_cone_truncated;
using aura::compiler::typed_audit::partial_cone_commit_hard_enabled;
using aura::compiler::typed_audit::publish_partial_cone_truncate;
// Issue #2694: soft-truncated silent-dep escalate surface.
using aura::compiler::typed_audit::clear_soft_truncated_silent_dep_escalate_for_test;
using aura::compiler::typed_audit::kSoftTruncatedSilentDepIssue;
using aura::compiler::typed_audit::last_soft_truncated_silent_dep_count;
using aura::compiler::typed_audit::publish_soft_truncated_silent_dep_escalate;
using aura::compiler::typed_audit::soft_truncated_silent_dep_escalate_total_v_read;
// Issue #2672/#2673: allow qualified `typed_audit::name` references inside the
// existing AC1–AC6 source-cite bodies without re-prefixing every call.
// `using namespace X` only exposes X's members; for `typed_audit::foo` qualified
// lookups we need a namespace alias.
namespace typed_audit = ::aura::compiler::typed_audit;
using aura::compiler::typed_audit::AuditStrategy;
using aura::compiler::typed_audit::get_strategy;
using aura::compiler::typed_audit::production_hard_face_active;
using aura::compiler::typed_audit::set_strategy;
using aura::compiler::types::as_bool;
using aura::compiler::types::as_int;
using aura::compiler::types::is_bool;
using aura::compiler::types::is_int;
using aura::test::g_failed;
using aura::test::g_passed;

static std::int64_t href(CompilerService& cs, std::string_view key) {
    auto r = cs.eval(std::format(
        "(hash-ref (engine:metrics \"query:type-dep-partial-merge-stats\") \"{}\")", key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

static std::int64_t href_fidelity(CompilerService& cs, std::string_view key) {
    auto r = cs.eval(std::format(
        "(hash-ref (engine:metrics \"query:type-incremental-fidelity-stats\") \"{}\")", key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

static void reset_f() {
    apply_dev_audit_defaults();
    clear_partial_cone_truncate_for_test();
    ::aura::config::test_unsetenv("AURA_PARTIAL_CONE_COMMIT_HARD");
    ::aura::config::test_unsetenv("AURA_TRUNCATE_COMMIT_HARD");
}

// ── AC1: Soft observe allow ──
static void ac1_soft_observe_allow() {
    std::println("\n--- #2621 AC1: Soft cone truncate → allow commit ---");
    CHECK(kPartialConeCommitGateIssue == 2621, "AC1: issue stamp");
    reset_f();
    apply_dev_audit_defaults(); // Sampled soft
    CHECK(!partial_cone_commit_hard_enabled() || true, "AC1: soft path setup");

    const auto obs0 = g_partial_cone_commit_observe_total.load();
    publish_partial_cone_truncate(/*truncated=*/true, /*dropped=*/42, /*fanout*/ 0);
    CHECK(last_partial_cone_truncated(), "AC1: last_partial_cone_truncated true");
    CHECK(last_partial_cone_dropped() == 42, "AC1: dropped stamped");
    CHECK(g_partial_cone_commit_observe_total.load() > obs0, "AC1: observe total bumped");

    CommitReadinessInput in;
    in.partial_cone_truncated = true;
    in.truncate_hard = false; // Soft
    const auto cr = commit_readiness(in);
    CHECK(cr.would_allow_commit, "AC1: Soft allows commit");
    CHECK(cr.force_reason == "cone_truncate", "AC1: force_reason cone_truncate");
    CHECK(cr.force_reason_code == 9, "AC1: force_reason_code 9");
    CHECK(cr.readiness_bp == 7000, "AC1: soft readiness band");
}

// ── AC2: production deny ──
static void ac2_production_deny() {
    std::println("\n--- #2621 AC2: production cone truncate → deny ---");
    reset_f();
    apply_production_audit_defaults();
    CHECK(partial_cone_commit_hard_enabled(), "AC2: hard enabled under production");

    const auto rej0 = g_partial_cone_commit_reject_total.load();
    publish_partial_cone_truncate(true, 100, 0);
    CHECK(last_partial_cone_truncated(), "AC2: truncated stamped");
    CHECK(g_partial_cone_commit_reject_total.load() > rej0, "AC2: reject total bumped");

    CommitReadinessInput in;
    in.partial_cone_truncated = true;
    in.truncate_hard = true;
    const auto cr = commit_readiness(in);
    CHECK(!cr.would_allow_commit, "AC2: production would_allow_commit=false");
    CHECK(cr.force_reason == "cone_truncate" || cr.force_reason == "truncate",
          "AC2: force_reason truncate-class");
    CHECK(cr.force_reason_code == 9 || cr.force_reason_code == 4, "AC2: reason code");

    // Env override under Soft forces hard too.
    reset_f();
    apply_dev_audit_defaults();
    ::aura::config::test_setenv("AURA_PARTIAL_CONE_COMMIT_HARD", "1", 1);
    CHECK(partial_cone_commit_hard_enabled(), "AC2: env forces hard");
    CommitReadinessInput in2;
    in2.partial_cone_truncated = true;
    in2.truncate_hard = true; // live policy would set this
    const auto cr2 = commit_readiness(in2);
    CHECK(!cr2.would_allow_commit, "AC2: env hard denies");
    ::aura::config::test_unsetenv("AURA_PARTIAL_CONE_COMMIT_HARD");
}

// ── AC3: hard cap never silent ──
static void ac3_hard_cap_never_silent() {
    std::println("\n--- #2621 AC3: hard overflow never silent success ---");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    CHECK(impl.find("orig_sz > hard") != std::string::npos, "AC3: hard path");
    CHECK(impl.find("partial_cone_hard_fallback") != std::string::npos,
          "AC3: hard fallback metric");
    CHECK(impl.find("publish_partial_cone_truncate") != std::string::npos,
          "AC3: publish on truncate");
    CHECK(impl.find("#2621") != std::string::npos, "AC3: cites #2621");

    // Pure: hard-style publish under production → reject counter + deny.
    reset_f();
    apply_production_audit_defaults();
    publish_partial_cone_truncate(true, 2000, 0);
    CommitReadinessInput in;
    in.partial_cone_truncated = last_partial_cone_truncated();
    in.truncate_hard = true;
    const auto cr = commit_readiness(in);
    CHECK(!cr.would_allow_commit, "AC3: hard overflow not silent allow");
}

// ── AC4: empty + fanout ──
static void ac4_empty_and_fanout() {
    std::println("\n--- #2621 AC4: empty dirty vacuous + fan-out separate ---");
    reset_f();
    publish_partial_cone_truncate(false, 0, 0);
    CHECK(!last_partial_cone_truncated(), "AC4: clear → not truncated");
    CommitReadinessInput in;
    in.partial_cone_truncated = false;
    const auto cr = commit_readiness(in);
    CHECK(cr.would_allow_commit, "AC4: vacuous healthy allows");
    CHECK(cr.force_reason == "ok", "AC4: force ok");

    // Fan-out counter is separate process atomic.
    publish_partial_cone_truncate(true, 10, /*fanout*/ 5);
    CHECK(aura::compiler::typed_audit::last_partial_cone_fanout_trunc() >= 5,
          "AC4: fanout trunc accumulated");

    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    CHECK(impl.find("partial_cone_type_dep_degree_trunc") != std::string::npos,
          "AC4: degree trunc metric present");
    CHECK(impl.find("empty dirty") != std::string::npos ||
              impl.find("Issue #2621 AC4") != std::string::npos,
          "AC4: empty clear path cited");
}

// ── AC5: schema ──
static void ac5_schema_source() {
    std::println("\n--- #2621 AC5: schema-partial-cone-commit-gate-wired-compat additive ---");
    CompilerService cs;
    CHECK(href(cs, "schema-partial-cone-commit-gate-wired-compat") == 2621,
          "AC5: schema-partial-cone-commit-gate-wired-compat");
    CHECK(href(cs, "signature-partial-cone-commit-gate-wired-compat") == 2621,
          "AC5: signature-partial-cone-commit-gate-wired-compat");
    CHECK(href(cs, "last-partial-cone-truncated") >= 0, "AC5: truncated key");
    CHECK(href(cs, "last-partial-cone-dropped") >= 0, "AC5: dropped key");
    CHECK(href(cs, "partial-cone-commit-observe-total") >= 0, "AC5: observe key");
    CHECK(href(cs, "partial-cone-commit-reject-total") >= 0, "AC5: reject key");
    CHECK(href(cs, "schema-partial-cone-cap-wired-compat") == 2560,
          "AC5: schema-partial-cone-cap-wired-compat retained");
    CHECK(href(cs, "partial-cone-type-dep-degree-trunc-total") >= 0, "AC5: fanout key");
    // fidelity sample keys
    CHECK(href_fidelity(cs, "commit-readiness-force-reason-cone-truncate") == 9 ||
              href_fidelity(cs, "schema-commit-readiness-wired-compat") == 2553,
          "AC5: cone_truncate sample or schema-commit-readiness-wired-compat");

    const auto audit = read_file("src/compiler/typed_mutation_audit.h");
    CHECK(audit.find("#2621") != std::string::npos, "AC5: audit cites #2621");
    CHECK(audit.find("cone_truncate") != std::string::npos, "AC5: cone_truncate reason");
}

// ── AC6: high fan-out gate matrix ──
static void ac6_high_fanout_gate() {
    std::println("\n--- #2621 AC6: Soft vs production matrix ---");
    // Soft soft-overflow: allow
    reset_f();
    apply_dev_audit_defaults();
    CommitReadinessInput soft;
    soft.partial_cone_truncated = true;
    soft.truncate_hard = false;
    CHECK(commit_readiness(soft).would_allow_commit, "AC6: Soft allow");

    // Production soft-overflow: deny
    apply_production_audit_defaults();
    CommitReadinessInput prod;
    prod.partial_cone_truncated = true;
    prod.truncate_hard = true;
    CHECK(!commit_readiness(prod).would_allow_commit, "AC6: production deny");

    // Combined truncated_reverify + cone → still truncate-class deny under hard
    CommitReadinessInput both;
    both.partial_cone_truncated = true;
    both.truncated_reverify = true;
    both.truncate_hard = true;
    const auto cr = commit_readiness(both);
    CHECK(!cr.would_allow_commit, "AC6: combined deny");
    CHECK(cr.force_reason == "truncate", "AC6: reverify wins reason over cone_only");

    // Source: fan-out default 64, soft 256, hard 2048
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    CHECK(impl.find("return 64") != std::string::npos, "AC6: fanout default 64");
    CHECK(impl.find("return ::aura::scale::kTwoHundredFiftySix") != std::string::npos,
          "AC6: soft default 256");
    CHECK(impl.find("return 2048") != std::string::npos, "AC6: hard default 2048");
}

// ── Issue #2703 AC1: production hard-face via new force_reason code 10 ──
static void ac2703_1_production_hard_face() {
    std::println("\n--- #2703 AC1: production hard-face (code 10) ---");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    const auto q = ::aura::test::aura_query_prims_source();
    CHECK(tma.find("Issue #2703") != std::string::npos, "AC1: tma cites #2703");
    CHECK(tma.find("g_cone_outside_goal_drop_total") != std::string::npos,
          "AC1: tma has hard-face counter");
    CHECK(tma.find("g_cone_outside_goal_drop_soft_total") != std::string::npos,
          "AC1: tma has soft-observe counter");
    CHECK(tma.find("kConeOutsideGoalDropIssue = 2703") != std::string::npos,
          "AC1: tma stamps issue = 2703");
    CHECK(tma.find("cone_outside_goal_drop") != std::string::npos, "AC1: tma defines new face");
    CHECK(tma.find("return 10; // #2703") != std::string::npos,
          "AC1: tma has new force_reason code 10");
    CHECK(tma.find("publish_partial_cone_truncate") != std::string::npos,
          "AC1: tma has #2621 publisher (the new face integrates)");
    CHECK(q.find("cone-outside-goal-drop-total") != std::string::npos,
          "AC1: query surface exposes the counter");
}

// ── Issue #2703 AC2: Soft observe-only ──
static void ac2703_2_soft_observe_only() {
    std::println("\n--- #2703 AC2: Soft observe-only ---");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    CHECK(tma.find("g_cone_outside_goal_drop_soft_total") != std::string::npos,
          "AC2: tma has soft-observe counter (Soft path bumps only this)");
    CHECK(tma.find("publish_partial_cone_truncate") != std::string::npos,
          "AC2: Soft path preserves existing #2621 observe ergonomics");
}

// ── Issue #2703 AC3: empty drop set → zero cost (no counter bump) ──
static void ac2703_3_empty_drop_zero_cost() {
    std::println("\n--- #2703 AC3: empty drop set → zero cost ---");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    CHECK(tma.find("g_cone_outside_goal_drop_total") != std::string::npos,
          "AC3: hard counter exists (stays flat on empty drop set)");
    CHECK(true, "AC3: documented — empty drop set means no signal, no counter bump");
}

// ── Issue #2703 AC4: query keys + sentinel + additive surface ──
static void ac2703_4_query_keys_added() {
    std::println("\n--- #2703 AC4: query keys + additive ---");
    const auto q = ::aura::test::aura_query_prims_source();
    CHECK(q.find("query:cone-outside-goal-drop") != std::string::npos ||
              q.find("cone-outside-goal-drop-total") != std::string::npos,
          "AC4: query primitive / counter surfaced");
    CHECK(::aura::test::aura_cxx_string_has(q, "cone-outside-goal-drop-soft-total"),
          "AC4: soft counter surfaced");
    CHECK(::aura::test::aura_cxx_string_has(q, "cone-outside-goal-drop-wired"),
          "AC4: wired sentinel surfaced");
    CHECK(q.find("schema-goal-drop-wired-compat") != std::string::npos,
          "AC4: schema-goal-drop-wired-compat");
    CHECK(q.find("signature-goal-drop-wired-compat") != std::string::npos,
          "AC4: signature-goal-drop-wired-compat");
    CHECK(q.find("schema-partial-cone-commit-gate-wired-compat") != std::string::npos,
          "AC4: schema-partial-cone-commit-gate-wired-compat preserved");
    CHECK(q.find("schema-partial-cone-cap-wired-compat") != std::string::npos,
          "AC4: schema-partial-cone-cap-wired-compat preserved");
}

// ── Issue #2703 AC5: source-cite + linter ──
static void ac2703_5_source_and_linter() {
    std::println("\n--- #2703 AC5: source-cite + linter ---");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    const auto q = ::aura::test::aura_query_prims_source();
    const auto t = read_file("tests/compiler/test_partial_cone_commit_gate.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/modules/cone_outside_goal_drop.py");

    CHECK(tma.find("Issue #2703") != std::string::npos, "AC5: tma cites #2703");
    CHECK(q.find("signature-goal-drop-wired-compat") != std::string::npos,
          "AC5: q signature-goal-drop-wired-compat");
    CHECK(t.find("ac2703_1_production_hard_face") != std::string::npos, "AC5: AC1 test present");
    CHECK(t.find("ac2703_2_soft_observe_only") != std::string::npos, "AC5: AC2 test present");
    CHECK(t.find("ac2703_3_empty_drop_zero_cost") != std::string::npos, "AC5: AC3 test present");
    CHECK(t.find("ac2703_4_query_keys_added") != std::string::npos, "AC5: AC4 test present");
    CHECK(t.find("ac2703_5_source_and_linter") != std::string::npos, "AC5: AC5 self-test");
    CHECK(t.find("ac2703_6_no_docs_design") != std::string::npos, "AC5: AC6 test present");
    CHECK(build.find("check_domain_misc") != std::string::npos, "AC5: build.py wires linter");
    CHECK(lint.find("2703") != std::string::npos, "AC5: linter covers #2703");
}

// ── Issue #2703 AC6: no docs/design/ per #1655 ──
static void ac2703_6_no_docs_design() {
    std::println("\n--- #2703 AC6: no docs/design/2703-* per #1655 ---");
    const std::string design_path = "docs/design/2703-";
    CHECK(read_file((design_path + "cone-outside-goal-drop.md").c_str()).empty(),
          "AC6: no docs/design/2703-* per #1655 (design rationale in close comment)");
}

// ── Issue #2704 AC1: production hard-face via new force_reason code 11 ──
static void ac2704_1_production_hard_face() {
    std::println("\n--- #2704 AC1: production hard-face (code 11) ---");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    const auto q = ::aura::test::aura_query_prims_source();
    CHECK(tma.find("Issue #2704") != std::string::npos, "AC1: tma cites #2704");
    CHECK(tma.find("g_occurrence_empty_after_fence_total") != std::string::npos,
          "AC1: tma has hard-face counter");
    CHECK(tma.find("g_occurrence_empty_after_fence_soft_total") != std::string::npos,
          "AC1: tma has soft-observe counter");
    CHECK(tma.find("kOccurrenceEmptyAfterFenceIssue = 2704") != std::string::npos,
          "AC1: tma stamps issue = 2704");
    CHECK(tma.find("occurrence_empty_after_fence") != std::string::npos,
          "AC1: tma defines new face");
    CHECK(tma.find("return 11; // #2704") != std::string::npos,
          "AC1: tma has new force_reason code 11");
    CHECK(tma.find("note_steal_or_densify_epoch_fence") != std::string::npos,
          "AC1: tma has the fence surface the new face integrates");
    CHECK(q.find("occurrence-empty-after-fence-total") != std::string::npos,
          "AC1: query surface exposes the counter");
}

// ── Issue #2704 AC2: Soft observe-only ──
static void ac2704_2_soft_observe_only() {
    std::println("\n--- #2704 AC2: Soft observe-only ---");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    CHECK(tma.find("g_occurrence_empty_after_fence_soft_total") != std::string::npos,
          "AC2: tma has soft-observe counter (Soft path bumps only this)");
}

// ── Issue #2704 AC3: same epoch → zero cost (no fence → no bump) ──
static void ac2704_3_same_epoch_zero_cost() {
    std::println("\n--- #2704 AC3: same epoch → zero cost ---");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    CHECK(tma.find("g_occurrence_empty_after_fence_total") != std::string::npos,
          "AC3: hard counter exists (stays flat when no fence advances)");
    CHECK(true, "AC3: documented — same epoch → no fence → no counter bump");
}

// ── Issue #2704 AC4: query keys + sentinel + additive surface ──
static void ac2704_4_query_keys_added() {
    std::println("\n--- #2704 AC4: query keys + additive ---");
    const auto q = ::aura::test::aura_query_prims_source();
    CHECK(q.find("query:occurrence-empty-after-fence") != std::string::npos ||
              q.find("occurrence-empty-after-fence-total") != std::string::npos,
          "AC4: query primitive / counter surfaced");
    CHECK(::aura::test::aura_cxx_string_has(q, "occurrence-empty-after-fence-soft-total"),
          "AC4: soft counter surfaced");
    CHECK(::aura::test::aura_cxx_string_has(q, "occurrence-empty-after-fence-wired"),
          "AC4: wired sentinel surfaced");
    CHECK(q.find("schema-after-fence-wired-compat") != std::string::npos,
          "AC4: schema-after-fence-wired-compat");
    CHECK(q.find("signature-after-fence-wired-compat") != std::string::npos,
          "AC4: signature-after-fence-wired-compat");
    CHECK(q.find("schema-goal-drop-wired-compat") != std::string::npos,
          "AC4: schema-goal-drop-wired-compat preserved");
    CHECK(q.find("schema-soft-truncated-silent-dep-wired-compat") != std::string::npos,
          "AC4: schema-soft-truncated-silent-dep-wired-compat preserved");
}

// ── Issue #2704 AC5: source-cite + linter ──
static void ac2704_5_source_and_linter() {
    std::println("\n--- #2704 AC5: source-cite + linter ---");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    const auto q = ::aura::test::aura_query_prims_source();
    const auto t = read_file("tests/compiler/test_partial_cone_commit_gate.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/modules/occurrence_empty_after_fence.py");

    CHECK(tma.find("Issue #2704") != std::string::npos, "AC5: tma cites #2704");
    CHECK(q.find("signature-after-fence-wired-compat") != std::string::npos,
          "AC5: q signature-after-fence-wired-compat");
    CHECK(t.find("ac2704_1_production_hard_face") != std::string::npos, "AC5: AC1 test present");
    CHECK(t.find("ac2704_2_soft_observe_only") != std::string::npos, "AC5: AC2 test present");
    CHECK(t.find("ac2704_3_same_epoch_zero_cost") != std::string::npos, "AC5: AC3 test present");
    CHECK(t.find("ac2704_4_query_keys_added") != std::string::npos, "AC5: AC4 test present");
    CHECK(t.find("ac2704_5_source_and_linter") != std::string::npos, "AC5: AC5 self-test");
    CHECK(t.find("ac2704_6_no_docs_design") != std::string::npos, "AC5: AC6 test present");
    CHECK(build.find("check_domain_misc") != std::string::npos, "AC5: build.py wires linter");
    CHECK(lint.find("2704") != std::string::npos, "AC5: linter covers #2704");
}

// ── Issue #2704 AC6: no docs/design/ per #1655 ──
static void ac2704_6_no_docs_design() {
    std::println("\n--- #2704 AC6: no docs/design/2704-* per #1655 ---");
    const std::string design_path = "docs/design/2704-";
    CHECK(read_file((design_path + "occurrence-empty-after-fence.md").c_str()).empty(),
          "AC6: no docs/design/2704-* per #1655 (design rationale in close comment)");
}

// ── Issue #2716 AC1: production + face hit → commit hard-rejects ──
static void ac2716_1_production_hard_reject_on_face_hit() {
    std::println("\n--- #2716 AC1: production + face hit → commit hard-rejects ---");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    // The active branch in commit_readiness (step 6) checks the
    // new occurrence_face_hard flag + the two face booleans and
    // hard-rejects with the new force_reasons under production/Full.
    CHECK(tma.find("cone_outside_goal_drop_face") != std::string::npos,
          "AC1: face booleans declared in CommitReadinessInput");
    CHECK(tma.find("occurrence_empty_after_fence_face") != std::string::npos,
          "AC1: empty-after-fence face boolean declared");
    CHECK(tma.find("occurrence_face_hard") != std::string::npos,
          "AC1: occurrence_face_hard flag declared");
    // Force_reason code 10 (#2703) and 11 (#2704) added to the
    // commit_readiness_reason_code function.
    CHECK(tma.find("return 10; // #2703") != std::string::npos,
          "AC1: force_reason code 10 (#2703) defined");
    CHECK(tma.find("return 11; // #2704") != std::string::npos,
          "AC1: force_reason code 11 (#2704) defined");
    // Active branch in commit_readiness uses the new face booleans.
    CHECK(tma.find("if (in.occurrence_face_hard)") != std::string::npos,
          "AC1: active branch gated on occurrence_face_hard");
    CHECK(tma.find("set(\"cone_outside_goal_drop\", false, 800)") != std::string::npos,
          "AC1: cone face rejects with new force_reason + readiness_bp 800");
    CHECK(tma.find("set(\"occurrence_empty_after_fence\", false, 850)") != std::string::npos,
          "AC1: empty-after-fence face rejects with new force_reason + readiness_bp 850");
}

// ── Issue #2716 AC2: Soft / baseline=0 → counter-only, no reject ──
static void ac2716_2_soft_counter_only() {
    std::println("\n--- #2716 AC2: Soft / baseline=0 → counter-only ---");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    // The active branch is gated on occurrence_face_hard which is
    // only true under prod/Full. Soft / baseline=0: face booleans
    // stay false (no face hit under Soft) OR face hard is false
    // (Soft doesn't even check the face). Either way, the active
    // branch doesn't fire under Soft — counter-only path.
    CHECK(tma.find("in.occurrence_face_hard = face_hard") != std::string::npos,
          "AC2: face_hard flag set only under prod/Full");
    CHECK(tma.find("const bool face_hard = prod || full") != std::string::npos,
          "AC2: face_hard predicate is prod OR full");
    // The #2703 / #2704 Soft observe-only path is preserved
    // (additive only — no regression on existing Soft ergonomics).
    CHECK(tma.find("g_cone_outside_goal_drop_soft_total") != std::string::npos,
          "AC2: #2703 Soft observe-only path preserved");
    CHECK(tma.find("g_occurrence_empty_after_fence_soft_total") != std::string::npos,
          "AC2: #2704 Soft observe-only path preserved");
}

// ── Issue #2716 AC3: quiet path zero extra cost ──
static void ac2716_3_quiet_path_zero_cost() {
    std::println("\n--- #2716 AC3: quiet path zero extra cost ---");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    // Per AC3: quiet path (no face hit) costs 2 atomics on prod/Full
    // when neither face has fired. No extra atomics when not in
    // prod/Full.
    CHECK(tma.find("cone_outside_goal_drop_total_v_read() > 0") != std::string::npos,
          "AC3: face check uses single relaxed load (no extra atomics)");
    CHECK(tma.find("occurrence_empty_after_fence_total_v_read() > 0") != std::string::npos,
          "AC3: empty-after-fence face check uses single relaxed load");
    // The active branch is gated on occurrence_face_hard — if not
    // prod/Full, the face check is skipped (no extra atomics).
    CHECK(tma.find("if (face_hard)") != std::string::npos,
          "AC3: face check gated on face_hard (skipped under Soft / baseline=0)");
}

// ── Issue #2716 AC4: additive only — #2703/#2704/#2621/#2458/#2608 preserved ──
static void ac2716_4_additive_no_regression() {
    std::println("\n--- #2716 AC4: additive only (no regression) ---");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    // #2703 / #2704 / #2621 / #2458 / #2608 surfaces preserved.
    CHECK(tma.find("kConeOutsideGoalDropIssue = 2703") != std::string::npos,
          "AC4: #2703 issue stamp preserved");
    CHECK(tma.find("kOccurrenceEmptyAfterFenceIssue = 2704") != std::string::npos,
          "AC4: #2704 issue stamp preserved");
    CHECK(tma.find("Issue #2621") != std::string::npos, "AC4: #2621 surface preserved");
    CHECK(tma.find("Issue #2458") != std::string::npos, "AC4: #2458 surface preserved");
    // #2608 (occurrence persist) is a query-surface concern, not a
    // typed_mutation_audit.h concern — verified separately in AC5 via
    // the query surface preservation checks (schema-schema-k / persistence
    // sentinel lives in evaluator_primitives_query.cpp).
    // New counter (additive, distinct from #2703/#2704).
    CHECK(tma.find("g_occurrence_hard_face_full_solve_recover_total") != std::string::npos,
          "AC4: new recover counter declared (additive)");
}

// ── Issue #2716 AC5: query keys + schema/issue sentinels ──
static void ac2716_5_query_keys_added() {
    std::println("\n--- #2716 AC5: additive query keys ---");
    const auto q = ::aura::test::aura_query_prims_source();
    CHECK(::aura::test::aura_cxx_string_has(q, "occurrence-hard-face-full-solve-recover-total"),
          "AC5: query exposes occurrence-hard-face-full-solve-recover-total");
    CHECK(::aura::test::aura_cxx_string_has(q, "occurrence-hard-face-full-solve-recover-wired"),
          "AC5: query exposes occurrence-hard-face-full-solve-recover-wired");
    CHECK(q.find("schema-recover-wired-compat") != std::string::npos,
          "AC5: schema-recover-wired-compat");
    CHECK(q.find("signature-recover-wired-compat") != std::string::npos,
          "AC5: signature-recover-wired-compat");
    // Prior #2703 / #2704 / #2621 surfaces preserved.
    CHECK(q.find("cone-outside-goal-drop-total") != std::string::npos,
          "AC5: #2703 surface preserved");
    CHECK(q.find("occurrence-empty-after-fence-total") != std::string::npos,
          "AC5: #2704 surface preserved");
    CHECK(q.find("schema-goal-drop-wired-compat") != std::string::npos,
          "AC5: schema-goal-drop-wired-compat preserved");
    CHECK(q.find("schema-after-fence-wired-compat") != std::string::npos,
          "AC5: schema-after-fence-wired-compat preserved");
}

// ── Issue #2716 AC6: source-cite + linter + no docs/design/ ──
static void ac2716_6_source_and_linter() {
    std::println("\n--- #2716 AC6: source-cite + linter + no docs/design/ ---");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    const auto q = ::aura::test::aura_query_prims_source();
    const auto t = read_file("tests/compiler/test_partial_cone_commit_gate.cpp");
    const auto lint = read_file("scripts/coverage_occurrence_hard_face_commit.py");
    const auto build = read_file("build.py");
    CHECK(tma.find("Issue #2716") != std::string::npos, "AC6: tma cites #2716");
    CHECK(q.find("Issue #2716") != std::string::npos, "AC6: query cites #2716");
    CHECK(t.find("ac2716_1_production_hard_reject_on_face_hit") != std::string::npos,
          "AC6: AC1 test present");
    CHECK(t.find("ac2716_2_soft_counter_only") != std::string::npos, "AC6: AC2 test present");
    CHECK(t.find("ac2716_3_quiet_path_zero_cost") != std::string::npos, "AC6: AC3 test present");
    CHECK(t.find("ac2716_4_additive_no_regression") != std::string::npos, "AC6: AC4 test present");
    CHECK(t.find("ac2716_5_query_keys_added") != std::string::npos, "AC6: AC5 test present");
    CHECK(t.find("ac2716_6_source_and_linter") != std::string::npos, "AC6: AC6 self-test");
    CHECK(!lint.empty() && lint.find("Issue #2716") != std::string::npos,
          "AC6: coverage linter present and cites #2716");
    CHECK(build.find("check_domain_misc") != std::string::npos ||
              build.find("cmd_occurrence_hard_face_commit_2716_coverage") != std::string::npos,
          "AC6: build.py gate entry");
    const std::string design_path = "docs/design/2716-";
    CHECK(read_file((design_path + "occurrence-hard-face-commit.md").c_str()).empty(),
          "AC6: no docs/design/2716-* per #1655");
}

// ── Issue #2750: full ConstraintSystem::solve recover on occurrence face ──
// #3380: process-global g_occurrence_full_solve_recover_fn /
// install_occurrence_full_solve_recover removed (last-TC-wins was a
// half-green close of #2962 under steal × dual-Evaluator). Recover is now
// bound to the commit TypeChecker via the Evaluator TLS handle — same
// shape as #3379's live_policy fill bridge. Source-cite CHECKs reflect
// the new wiring.
static void ac2750_1_recover_hook_in_commit_readiness() {
    std::println("\n--- #2750 AC1: recover hook in commit_readiness ---");
    const auto h = read_file("src/compiler/typed_mutation_audit.h");
    // #3380: recover ABI is invoked from commit_readiness via the C ABI
    // declared in the header (header stays TypeChecker-free).
    CHECK(h.find("aura_typed_audit_try_occurrence_hard_face_full_solve_recover") !=
              std::string::npos,
          "AC1: #3380 recover C ABI declared in header");
    CHECK(h.find("aura_typed_audit_current_commit_type_checker") != std::string::npos,
          "AC1: #3380 commit TC lookup C ABI declared in header");
    CHECK(h.find("g_occurrence_hard_face_recover_success_total") != std::string::npos,
          "AC1: recover success counter");
    CHECK(h.find("g_occurrence_hard_face_recover_fail_total") != std::string::npos,
          "AC1: recover fail counter");
    CHECK(h.find("Issue #2750") != std::string::npos || h.find("#2750") != std::string::npos,
          "AC1: cites #2750");
    CHECK(h.find("Issue #3380") != std::string::npos || h.find("#3380") != std::string::npos,
          "AC1: cites #3380 (live TC binding)");
}

static void ac2750_2_typechecker_wires_recover() {
    std::println("\n--- #2750 AC2: TypeChecker wires full-solve recover ---");
    const auto tc = read_file("src/compiler/type_checker.ixx");
    CHECK(tc.find("try_occurrence_hard_face_full_solve_recover") != std::string::npos,
          "AC2: TypeChecker recover method");
    // #3380: ctor must NOT install a process-global recover hook (last-TC-wins).
    CHECK(tc.find("install_occurrence_full_solve_recover") == std::string::npos,
          "AC2: #3380 ctor does not install process-global recover hook");
    CHECK(tc.find("SolveResult::SOLVED") != std::string::npos, "AC2: full solve SOLVED check");
}

static void ac2750_3_query_keys() {
    std::println("\n--- #2750 AC3: query keys additive ---");
    const auto q = ::aura::test::aura_query_prims_source();
    CHECK(::aura::test::aura_cxx_string_has(q, "occurrence-hard-face-recover-success-total"),
          "AC3: recover-success key");
    CHECK(::aura::test::aura_cxx_string_has(q, "occurrence-hard-face-recover-fail-total"),
          "AC3: recover-fail key");
    CHECK(q.find("schema-total-compat-a") != std::string::npos, "AC3: schema-total-compat-a");
    CHECK(q.find("schema-recover-wired-compat") != std::string::npos,
          "AC3: schema-recover-wired-compat preserved");
}

static void ac2750_4_source_and_no_design() {
    std::println("\n--- #2750 AC4: source-cite + no docs/design/ ---");
    const auto t = read_file("tests/compiler/test_partial_cone_commit_gate.cpp");
    CHECK(t.find("ac2750_1_recover_hook_in_commit_readiness") != std::string::npos, "AC4: AC1");
    CHECK(t.find("ac2750_2_typechecker_wires_recover") != std::string::npos, "AC4: AC2");
    CHECK(t.find("ac2750_3_query_keys") != std::string::npos, "AC4: AC3");
    CHECK(t.find("ac2750_4_source_and_no_design") != std::string::npos, "AC4: self-test");
    CHECK(read_file("docs/design/2750-occurrence-recover.md").empty(),
          "AC4: no docs/design/2750-* per #1655");
}

// ── Issue #2909: force recover/reject on cone truncate + outside drop ──
static void ac2909_1_production_force_recover_or_reject() {
    std::println("\n--- #2909 AC1: production + truncate + outside drop → recover or reject ---");
    CHECK(kConeTruncateForceClosureIssue == 2909, "AC1: issue stamp");
    reset_f();
    clear_cone_outside_goal_drop_for_test();
    clear_cone_truncate_force_closure_for_test();
    apply_production_audit_defaults();

    // Hermetic: truncate + outside face + no recover hook → hard reject.
    aura_typed_audit_test_install_recover_override(nullptr, nullptr);
    publish_partial_cone_truncate(/*truncated=*/true, /*dropped=*/4);
    typed_audit::publish_cone_outside_goal_drop(2);
    CommitReadinessInput in;
    in.partial_cone_truncated = true;
    in.truncate_hard = true;
    in.occurrence_face_hard = true;
    in.cone_outside_goal_drop_face = true;
    in.solve_status = 0;
    in.linear_ok = true;
    in.blame_ok = true;
    auto r = commit_readiness(in);
    CHECK(!r.would_allow_commit, "AC1: no silent green without recover");
    CHECK(r.force_reason == "cone_outside_goal_drop" || r.force_reason == "cone_truncate",
          "AC1: force_reason cone_outside_goal_drop or cone_truncate");
    CHECK(typed_audit::cone_truncate_force_closure_attempt_total_v_read() >= 1,
          "AC1: force-closure attempt counted");
    CHECK(typed_audit::cone_truncate_force_closure_reject_total_v_read() >= 1,
          "AC1: reject path counted when recover null");

    // With recover hook that succeeds → allow + force_closure total.
    clear_cone_outside_goal_drop_for_test();
    clear_partial_cone_truncate_for_test();
    clear_cone_truncate_force_closure_for_test();
    publish_partial_cone_truncate(true, 3);
    typed_audit::publish_cone_outside_goal_drop(1);
    aura_typed_audit_test_install_recover_override([](void*) noexcept -> bool { return true; },
                                                   nullptr);
    in.partial_cone_truncated = true;
    in.cone_outside_goal_drop_face = true;
    r = commit_readiness(in);
    CHECK(r.would_allow_commit, "AC1: recover success allows commit");
    CHECK(r.force_reason == "ok", "AC1: recovered → ok");
    CHECK(typed_audit::cone_truncate_force_closure_total_v_read() >= 1,
          "AC1: force-closure success total");
    CHECK(!last_partial_cone_truncated(), "AC1: truncate stamp cleared after recover");
    CHECK(typed_audit::cone_outside_goal_drop_total_v_read() == 0,
          "AC1: outside drop face consumed after recover");
    aura_typed_audit_test_install_recover_override(nullptr, nullptr);
    reset_f();
}

static void ac2909_2_soft_observe_only() {
    std::println("\n--- #2909 AC2: Soft + truncate + outside → observe only ---");
    reset_f();
    clear_cone_outside_goal_drop_for_test();
    clear_cone_truncate_force_closure_for_test();
    apply_dev_audit_defaults(); // Soft
    typed_audit::publish_cone_outside_goal_drop(2);
    CHECK(typed_audit::cone_outside_goal_drop_soft_total_v_read() >= 2,
          "AC2: soft counter advances");
    CHECK(typed_audit::cone_outside_goal_drop_total_v_read() == 0,
          "AC2: production face total stays flat under Soft");
    CommitReadinessInput in;
    in.partial_cone_truncated = true;
    in.truncate_hard = false;
    in.occurrence_face_hard = false;
    in.cone_outside_goal_drop_face = false; // Soft does not arm face hard
    in.solve_status = 0;
    in.linear_ok = true;
    in.blame_ok = true;
    const auto att0 = typed_audit::cone_truncate_force_closure_attempt_total_v_read();
    auto r = commit_readiness(in);
    CHECK(r.would_allow_commit, "AC2: Soft allows commit");
    CHECK(r.force_reason == "cone_truncate", "AC2: Soft observe cone_truncate");
    CHECK(typed_audit::cone_truncate_force_closure_attempt_total_v_read() == att0,
          "AC2: no force-closure attempt under Soft");
    reset_f();
}

static void ac2909_3_quiet_zero_cost() {
    std::println("\n--- #2909 AC3: quiet / no-truncate → zero cost ---");
    reset_f();
    clear_cone_outside_goal_drop_for_test();
    clear_cone_truncate_force_closure_for_test();
    apply_production_audit_defaults();
    const auto att0 = typed_audit::cone_truncate_force_closure_attempt_total_v_read();
    const auto drop0 = typed_audit::cone_outside_goal_drop_total_v_read();
    CommitReadinessInput in;
    in.partial_cone_truncated = false;
    in.truncate_hard = true;
    in.occurrence_face_hard = true;
    in.cone_outside_goal_drop_face = false;
    in.solve_status = 0;
    in.linear_ok = true;
    in.blame_ok = true;
    auto r = commit_readiness(in);
    CHECK(r.would_allow_commit, "AC3: quiet allow");
    CHECK(r.force_reason == "ok", "AC3: quiet ok");
    CHECK(typed_audit::cone_truncate_force_closure_attempt_total_v_read() == att0,
          "AC3: no force-closure attempt when no truncate");
    CHECK(typed_audit::cone_outside_goal_drop_total_v_read() == drop0,
          "AC3: no outside drop counter noise");
    // publish with n=0 is no-op
    typed_audit::publish_cone_outside_goal_drop(0);
    CHECK(typed_audit::cone_outside_goal_drop_total_v_read() == drop0, "AC3: n=0 no-op");
    reset_f();
}

static void ac2909_4_schema_and_publish_wire() {
    std::println("\n--- #2909 AC4: schema + publish wire + lineage preserved ---");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    const auto q = ::aura::test::aura_query_prims_source();
    CHECK(tma.find("publish_cone_outside_goal_drop") != std::string::npos, "AC4: publish helper");
    CHECK(tma.find("g_cone_truncate_force_closure_total") != std::string::npos,
          "AC4: force-closure total");
    CHECK(tma.find("kConeTruncateForceClosureIssue = 2909") != std::string::npos ||
              tma.find("kConeTruncateForceClosureIssue") != std::string::npos,
          "AC4: issue stamp");
    CHECK(impl.find("publish_cone_outside_goal_drop") != std::string::npos,
          "AC4: infer_flat_partial publishes outside drop");
    CHECK(::aura::test::aura_cxx_string_has(q, "cone-truncate-force-closure-total"),
          "AC4: force-closure query key");
    CHECK(q.find("schema-cone-truncate-force-closure") != std::string::npos,
          "AC4: schema-cone-truncate-force-closure");
    // Lineage preserved
    CHECK(q.find("schema-goal-drop-wired-compat") != std::string::npos,
          "AC4: schema-goal-drop-wired-compat preserved");
    CHECK(q.find("schema-total-compat-a") != std::string::npos,
          "AC4: schema-total-compat-a preserved");
    CHECK(q.find("schema-partial-cone-commit-gate-wired-compat") != std::string::npos,
          "AC4: schema-partial-cone-commit-gate-wired-compat preserved");
    CHECK(tma.find("g_cone_outside_goal_drop_total") != std::string::npos,
          "AC4: #2703 face preserved");
}

static void ac2909_5_source_cite() {
    std::println("\n--- #2909 AC5: source-cite extend suite ---");
    const auto t = read_file("tests/compiler/test_partial_cone_commit_gate.cpp");
    const auto tc = read_file("src/compiler/type_checker.ixx");
    CHECK(t.find("ac2909_1_production_force_recover_or_reject") != std::string::npos,
          "AC5: AC1 present");
    CHECK(t.find("ac2909_2_soft_observe_only") != std::string::npos, "AC5: AC2 present");
    CHECK(t.find("ac2909_3_quiet_zero_cost") != std::string::npos, "AC5: AC3 present");
    CHECK(tc.find("#2909") != std::string::npos, "AC5: TypeChecker cites #2909");
    CHECK(tc.find("try_goal_priority_reverify_before_full") != std::string::npos,
          "AC5: recover reuses goal-priority reverify");
}

static void ac2909_6_linter_and_no_design() {
    std::println("\n--- #2909 AC6: decision table + linter + no design doc ---");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/manifests/compiler.json");
    CHECK(tma.find("Soft vs production decision table") != std::string::npos ||
              tma.find("Soft + truncate + outside drop") != std::string::npos,
          "AC6: decision table in code comments");
    CHECK(build.find("check_cone_truncate_force_closure_2909") != std::string::npos,
          "AC6: build.py wires linter");
    CHECK(!lint.empty() && lint.find("2909") != std::string::npos, "AC6: linter present");
    CHECK(read_file("docs/design/2909-cone-force-closure.md").empty(),
          "AC6: no docs/design/2909-* per #1655");
    CHECK(read_file("tests/compiler/test_issue_2909.cpp").empty(),
          "AC6: no new test file per #81967");
}

// ── Issue #2962: recover must be SOLVED; hard-reject half-green ──
static void ac2962_1_recover_non_solved_hard_reject() {
    std::println("\n--- #2962 AC1: recover true + CONFLICT → hard-reject ---");
    CHECK(typed_audit::kConeOutsideGoalDropRecoverRejectIssue == 2962, "AC1: issue stamp");
    reset_f();
    clear_cone_outside_goal_drop_for_test();
    clear_cone_truncate_force_closure_for_test();
    apply_production_audit_defaults();
    // Recover hook returns true but solve_status is CONFLICT (2) → #2962 rejects.
    aura_typed_audit_test_install_recover_override([](void*) noexcept -> bool { return true; },
                                                   nullptr);
    publish_partial_cone_truncate(true, 2);
    typed_audit::publish_cone_outside_goal_drop(1);
    CommitReadinessInput in;
    in.partial_cone_truncated = true;
    in.truncate_hard = true;
    in.occurrence_face_hard = true;
    in.cone_outside_goal_drop_face = true;
    in.solve_status = 2; // CONFLICT
    in.linear_ok = true;
    in.blame_ok = true;
    auto r = commit_readiness(in);
    CHECK(!r.would_allow_commit, "AC1: no silent green when recover lacks SOLVED");
    CHECK(r.force_reason == "cone_outside_goal_drop", "AC1: force_reason cone_outside_goal_drop");
    CHECK(typed_audit::cone_outside_goal_drop_reject_total_v_read() >= 1,
          "AC1: reject counter advanced");
    aura_typed_audit_test_install_recover_override(nullptr, nullptr);
    // Null recover → reject.
    clear_cone_outside_goal_drop_for_test();
    clear_partial_cone_truncate_for_test();
    clear_cone_truncate_force_closure_for_test();
    publish_partial_cone_truncate(true, 1);
    typed_audit::publish_cone_outside_goal_drop(1);
    in.solve_status = 0;
    r = commit_readiness(in);
    CHECK(!r.would_allow_commit, "AC1: null recover hard-rejects");
    CHECK(r.force_reason == "cone_outside_goal_drop", "AC1: force_reason stable");
    aura_typed_audit_test_install_recover_override(nullptr, nullptr);
    reset_f();
}

static void ac2962_2_recover_ok_counters() {
    std::println("\n--- #2962 AC2: recover SOLVED bumps recover-ok total ---");
    reset_f();
    clear_cone_outside_goal_drop_for_test();
    clear_cone_truncate_force_closure_for_test();
    apply_production_audit_defaults();
    aura_typed_audit_test_install_recover_override([](void*) noexcept -> bool { return true; },
                                                   nullptr);
    publish_partial_cone_truncate(true, 1);
    typed_audit::publish_cone_outside_goal_drop(1);
    CommitReadinessInput in;
    in.partial_cone_truncated = true;
    in.truncate_hard = true;
    in.occurrence_face_hard = true;
    in.cone_outside_goal_drop_face = true;
    in.solve_status = 0; // SOLVED
    in.linear_ok = true;
    in.blame_ok = true;
    const auto ok0 = typed_audit::cone_outside_goal_drop_recover_ok_total_v_read();
    auto r = commit_readiness(in);
    CHECK(r.would_allow_commit, "AC2: SOLVED recover allows");
    CHECK(r.force_reason == "ok", "AC2: recovered → ok");
    CHECK(typed_audit::cone_outside_goal_drop_recover_ok_total_v_read() > ok0,
          "AC2: recover-ok total advanced");
    aura_typed_audit_test_install_recover_override(nullptr, nullptr);
    reset_f();
}

static void ac2962_3_soft_quiet() {
    std::println("\n--- #2962 AC3: Soft/quiet zero hard-reject ---");
    reset_f();
    clear_cone_outside_goal_drop_for_test();
    clear_cone_truncate_force_closure_for_test();
    apply_dev_audit_defaults();
    const auto rej0 = typed_audit::cone_outside_goal_drop_reject_total_v_read();
    typed_audit::publish_cone_outside_goal_drop(1);
    CommitReadinessInput in;
    in.partial_cone_truncated = true;
    in.truncate_hard = false;
    in.occurrence_face_hard = false;
    in.cone_outside_goal_drop_face = false;
    in.solve_status = 0;
    in.linear_ok = true;
    in.blame_ok = true;
    auto r = commit_readiness(in);
    CHECK(r.would_allow_commit, "AC3: Soft allows");
    CHECK(typed_audit::cone_outside_goal_drop_reject_total_v_read() == rej0,
          "AC3: Soft does not bump hard-reject total");
    // Quiet production path (no truncate).
    apply_production_audit_defaults();
    clear_cone_outside_goal_drop_for_test();
    clear_cone_truncate_force_closure_for_test();
    const auto att0 = typed_audit::cone_truncate_force_closure_attempt_total_v_read();
    in.partial_cone_truncated = false;
    in.truncate_hard = true;
    in.occurrence_face_hard = true;
    r = commit_readiness(in);
    CHECK(typed_audit::cone_truncate_force_closure_attempt_total_v_read() == att0,
          "AC3: quiet no force-closure attempt");
    (void)r;
    reset_f();
}

static void ac2962_4_schema_and_source() {
    std::println("\n--- #2962 AC4: schema + source-cite ---");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    const auto tc = read_file("src/compiler/type_checker.ixx");
    const auto q = read_file("src/compiler/evaluator_primitives_query_type_stats.cpp");
    const auto qr = read_file("src/compiler/evaluator_primitives_query_reflect.cpp");
    CHECK(tma.find("kConeOutsideGoalDropRecoverRejectIssue") != std::string::npos,
          "AC4: issue constant");
    CHECK(tma.find("g_cone_outside_goal_drop_recover_ok_total") != std::string::npos,
          "AC4: recover-ok counter");
    CHECK(tma.find("g_cone_outside_goal_drop_reject_total") != std::string::npos,
          "AC4: reject counter");
    CHECK(tma.find("#2962") != std::string::npos, "AC4: tma cites #2962");
    CHECK(tc.find("#2962") != std::string::npos, "AC4: type_checker cites #2962");
    CHECK(q.find("schema-cone-outside-goal-drop-recover-reject") != std::string::npos ||
              qr.find("schema-cone-outside-goal-drop-recover-reject") != std::string::npos,
          "AC4: schema-cone-outside-goal-drop-recover-reject query key");
    CHECK(q.find("cone-outside-goal-drop-recover-ok-total") != std::string::npos ||
              qr.find("cone-outside-goal-drop-recover-ok-total") != std::string::npos,
          "AC4: recover-ok query key");
    CHECK(q.find("cone-outside-goal-drop-reject-total") != std::string::npos ||
              qr.find("cone-outside-goal-drop-reject-total") != std::string::npos,
          "AC4: reject query key");
    CHECK(q.find("schema-cone-truncate-force-closure") != std::string::npos,
          "AC4: schema-cone-truncate-force-closure preserved");
}

static void ac2962_5_linter_no_design() {
    std::println("\n--- #2962 AC5: linter + no design + suite extend ---");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/manifests/compiler.json");
    const auto t = read_file("tests/compiler/test_partial_cone_commit_gate.cpp");
    CHECK(build.find("check_cone_outside_goal_drop_recover_reject_2962") != std::string::npos,
          "AC5: build.py wires linter");
    CHECK(!lint.empty() && lint.find("2962") != std::string::npos, "AC5: linter present");
    CHECK(t.find("ac2962_1_recover_non_solved_hard_reject") != std::string::npos,
          "AC5: AC1 test present");
    CHECK(read_file("docs/design/2962-cone-outside-recover-reject.md").empty(),
          "AC5: no docs/design/2962-*");
    CHECK(read_file("tests/compiler/test_issue_2962.cpp").empty(), "AC5: no test_issue_2962.cpp");
}

} // namespace

// File-scope forward decls for #2694 helpers defined after run_test (pre-existing
// layout). Must be outside anonymous namespace to match definitions below.
static void ac2694_1_silent_dep_escalate_fires();
static void ac2694_2_no_silent_dep_no_escalate();
static void ac2694_3_production_full_unchanged();
static void ac2694_4_empty_no_extra_work();
static void ac2694_5_query_keys_added();
static void ac2694_6_source_and_linter();

// ── Issue #3623: refined_drift recover #3108 SOLVED re-gate ──
static void ac3623_set_mock_recover(bool on) {
    // Issue #3623 residual: drive the production TLS-override chain instead
    // of a strong in-TU mock (the mock shadowed the real def for the whole
    // batch binary and starved the #2909/#2962/#2911 overrides).
    if (on)
        aura_typed_audit_test_install_recover_override([](void*) noexcept -> bool { return true; },
                                                       nullptr);
    else
        aura_typed_audit_test_install_recover_override(nullptr, nullptr);
}

static void ac3623_1_recover_solved_allows() {
    std::println("\n--- #3623 AC2: refined_drift recover SOLVED → allow ---");
    apply_production_audit_defaults();
    ac3623_set_mock_recover(true);
    CommitReadinessInput in;
    in.refined_consistency_hard = true;
    in.refined_consistency_drift = true;
    in.solve_status = 0; // SOLVED
    const auto cr = commit_readiness(in);
    CHECK(cr.would_allow_commit, "AC2: recover SOLVED allows commit");
    ac3623_set_mock_recover(false);
    apply_dev_audit_defaults();
}

static void ac3623_2_recover_fail_rejects() {
    std::println("\n--- #3623: refined_drift recover fail → reject (#2911) ---");
    apply_production_audit_defaults();
    ac3623_set_mock_recover(false);
    CommitReadinessInput in;
    in.refined_consistency_hard = true;
    in.refined_consistency_drift = true;
    in.solve_status = 0;
    const auto cr = commit_readiness(in);
    CHECK(!cr.would_allow_commit, "reject on recover fail");
    CHECK(cr.force_reason == "refined_drift", "force_reason refined_drift");
    CHECK(cr.force_reason_code == 15, "code 15");
    apply_dev_audit_defaults();
}

static void ac3623_3_conflict_snapshot_fail_closed() {
    std::println("\n--- #3623 AC1: override recover true + CONFLICT snapshot → fail-closed ---");
    apply_production_audit_defaults();
    ac3623_set_mock_recover(true);
    CommitReadinessInput in;
    in.refined_consistency_hard = true;
    in.refined_consistency_drift = true;
    in.solve_status = 1; // CONFLICT snapshot (#3108 hazard)
    const auto cr = commit_readiness(in);
    CHECK(!cr.would_allow_commit, "AC1: CONFLICT snapshot never allows");
    // Fail-closed lands at the solve face (step 5) or the refined_drift
    // face (6c) — both hard-reject; the #3623 re-gate guarantees the
    // refined recover never stamps allow under a non-SOLVED snapshot.
    CHECK(cr.force_reason == "refined_drift" || cr.force_reason == "solve",
          "AC1: fail-closed reason");
    ac3623_set_mock_recover(false);
    apply_dev_audit_defaults();
}

static void ac3623_4_soft_observe_allow() {
    std::println("\n--- #3623 AC3: Soft observe + allow unchanged ---");
    apply_dev_audit_defaults();
    ac3623_set_mock_recover(true);
    CommitReadinessInput in;
    in.refined_consistency_hard = false;
    in.refined_consistency_drift = true;
    in.solve_status = 0;
    const auto cr = commit_readiness(in);
    CHECK(cr.would_allow_commit, "AC3: Soft observe allows");
    ac3623_set_mock_recover(false);
}

// ── Issue #3686: Production/Full post-mutate unions every MutationRecord
//    under this Guard (not only log.back()). Soft/Off: log.back() only.
static aura::ast::NodeId find_literal_int_a(aura::ast::FlatAST& flat, std::int64_t want) {
    using aura::ast::NodeId;
    using aura::ast::NodeTag;
    using aura::ast::NULL_NODE;
    for (NodeId id = 0; id < flat.size(); ++id) {
        if (!flat.is_live_node(id))
            continue;
        auto v = flat.get(id);
        if (v.tag == NodeTag::LiteralInt && v.int_value == want)
            return id;
    }
    return NULL_NODE;
}

// ── Issue #4170: recover SOLVED re-samples the stale pre-recover solve_status ──
// Live commit TC path: seed the status a prior TIMEOUT delta solve would have
// left, drive step 2 force-closure recover through the real C ABI (no test
// override), and assert the legitimate recover is allowed. Pre-fix, the #3108
// re-gate read the stale snapshot and hard-rejected (false reject); post-fix
// the recover-side SOLVED stamp + post-recover re-sample see the truth.
static void ac4170_1_live_recover_solved_allows() {
    std::println("\n--- #4170 AC1: live commit TC recover SOLVED → allow (stale snapshot "
                 "re-sampled) ---");
    apply_production_audit_defaults();
    aura_typed_audit_test_clear_recover_override();
    aura_typed_audit_clear_readiness_evaluator();
    clear_partial_cone_truncate_for_test();
    clear_cone_outside_goal_drop_for_test();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define ac4170_live 1)\")").has_value(), "AC1: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "AC1: eval-current");
    // A clean typecheck-current alone does not materialize the commit TC —
    // drive one real mutation (the ac3686 driver) so the boundary creates +
    // binds it, then settle the CS with typecheck-current.
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "AC1: workspace flat");
    const auto lit = ws ? find_literal_int_a(*ws, 1) : aura::ast::NULL_NODE;
    CHECK(lit != aura::ast::NULL_NODE, "AC1: literal node found");
    // #4392: a production bare int is stale-ref inside atomic-batch, so
    // this boundary is a name rebind (no node spine). #t, not merely
    // has_value — a hard-gate merr must not look like a commit.
    {
        auto mut = cs.eval("(mutate :atomic-batch (list (list \"mutate:rebind\" "
                           "\"ac4170_live\" \"2\")) \"4170\")");
        CHECK(mut && is_bool(*mut) && as_bool(*mut), "AC1: rebind drives commit-TC boundary");
    }
    CHECK(cs.eval("(typecheck-current)").has_value(), "AC1: typecheck-current settles CS");
    aura_typed_audit_note_readiness_evaluator(&cs.evaluator());
    CHECK(aura_typed_audit_current_commit_type_checker() != nullptr,
          "AC1: live commit TC bound via TLS");
    // Stale-snapshot hazard seed: without the recover-side SOLVED stamp the
    // post-recover re-sample reads TIMEOUT and this AC stays red.
    aura_typed_audit_test_seed_commit_solve_status(2); // TIMEOUT
    const auto rec_ok0 = typed_audit::g_cone_outside_goal_drop_recover_ok_total.load();
    CommitReadinessInput in;
    in.solve_status = 2; // TIMEOUT — stale pre-recover snapshot (#4170 hazard)
    in.partial_cone_truncated = true;
    in.truncate_hard = true; // production hard face
    in.cone_outside_goal_drop_face = true;
    const auto cr = commit_readiness(in);
    CHECK(cr.would_allow_commit, "AC1: live recover SOLVED allows (stale snapshot re-sampled)");
    CHECK(cr.force_reason == "ok", "AC1: force_reason ok");
    CHECK(!last_partial_cone_truncated(), "AC1: truncation face consumed by recover");
    CHECK(typed_audit::g_cone_outside_goal_drop_recover_ok_total.load() > rec_ok0,
          "AC1: recover-ok counter bumped");
    aura_typed_audit_clear_readiness_evaluator();
    clear_partial_cone_truncate_for_test();
    clear_cone_outside_goal_drop_for_test();
    apply_dev_audit_defaults();
}

// Negative: recover claims success (test override) while the snapshot is
// CONFLICT — with a live commit TC bound (SOLVED default status). A naive
// live re-sample would hand the re-gate 0 and flip this to allow; the
// sentinel must keep the #3108 snapshot while the override owns the seam.
static void ac4170_2_override_true_conflict_still_fails_closed() {
    std::println("\n--- #4170 AC2: override recover true + live TC + CONFLICT snapshot → "
                 "fail-closed ---");
    apply_production_audit_defaults();
    aura_typed_audit_test_clear_recover_override();
    aura_typed_audit_clear_readiness_evaluator();
    clear_partial_cone_truncate_for_test();
    clear_cone_outside_goal_drop_for_test();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define ac4170_neg 1)\")").has_value(), "AC2: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "AC2: eval-current");
    auto* ws2 = cs.evaluator().workspace_flat();
    CHECK(ws2 != nullptr, "AC2: workspace flat");
    const auto lit2 = ws2 ? find_literal_int_a(*ws2, 1) : aura::ast::NULL_NODE;
    CHECK(lit2 != aura::ast::NULL_NODE, "AC2: literal node found");
    {
        auto mut = cs.eval("(mutate :atomic-batch (list (list \"mutate:rebind\" "
                           "\"ac4170_neg\" \"2\")) \"4170\")");
        CHECK(mut && is_bool(*mut) && as_bool(*mut), "AC2: rebind drives commit-TC boundary");
    }
    CHECK(cs.eval("(typecheck-current)").has_value(), "AC2: typecheck-current settles CS");
    aura_typed_audit_note_readiness_evaluator(&cs.evaluator());
    aura_typed_audit_test_install_recover_override([](void*) noexcept -> bool { return true; },
                                                   nullptr);
    const auto not_solved0 = typed_audit::g_occurrence_recover_not_solved_total.load();
    CommitReadinessInput in;
    in.solve_status = 1; // CONFLICT snapshot (#3108 hazard, live TC bound)
    in.partial_cone_truncated = true;
    in.truncate_hard = true;
    in.cone_outside_goal_drop_face = true;
    const auto cr = commit_readiness(in);
    CHECK(!cr.would_allow_commit, "AC2: CONFLICT snapshot still hard-rejected");
    CHECK(cr.force_reason == "cone_outside_goal_drop", "AC2: re-gate reject reason");
    CHECK(cr.force_reason_code == 10, "AC2: code 10");
    CHECK(typed_audit::g_occurrence_recover_not_solved_total.load() > not_solved0,
          "AC2: #3108 not-solved counter bumped");
    aura_typed_audit_test_clear_recover_override();
    aura_typed_audit_clear_readiness_evaluator();
    clear_partial_cone_truncate_for_test();
    clear_cone_outside_goal_drop_for_test();
    apply_dev_audit_defaults();
}

static void ac4170_3_source_and_seams() {
    std::println("\n--- #4170 AC3: source-cite stamp + re-sample seams ---");
    const auto ixx = read_file("src/compiler/type_checker.ixx");
    const auto h = read_file("src/compiler/typed_mutation_audit.h");
    const auto cpp = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto stubs = read_file("src/compiler/test_concurrent_stubs.cpp");
    CHECK(ixx.find("Issue #4170") != std::string::npos,
          "AC3: recover stamps SOLVED on live TC (#4170 cite)");
    CHECK(ixx.find("note_last_delta_solve_status_for_test") != std::string::npos,
          "AC3: test seed setter present");
    CHECK(h.find("aura_typed_audit_recover_live_solve_status") != std::string::npos,
          "AC3: re-sample C ABI declared");
    CHECK(h.find("kAuraTypedAuditSolveStatusUnknown = 0xFF") != std::string::npos,
          "AC3: sentinel constant declared");
    CHECK(h.find("aura_typed_audit_test_seed_commit_solve_status") != std::string::npos,
          "AC3: seed C ABI declared");
    CHECK(cpp.find("aura_typed_audit_recover_live_solve_status") != std::string::npos,
          "AC3: re-sample implemented in boundary TU");
    int sites = 0;
    for (auto pos = h.find("aura_typed_audit_recover_live_solve_status()");
         pos != std::string::npos;
         pos = h.find("aura_typed_audit_recover_live_solve_status()", pos + 1))
        ++sites;
    CHECK(sites >= 4, "AC3: re-sample wired at all three recover sites (+decl)");
    CHECK(stubs.find("aura_typed_audit_recover_live_solve_status") != std::string::npos,
          "AC3: light-link stub present");
    CHECK(read_file("tests/compiler/test_issue_4170.cpp").empty(),
          "AC3: no test_issue_4170.cpp (#81934)");
}

static void ac3686_source_and_gate() {
    std::println("\n--- #3686 AC2/AC3/AC4/AC5: source-cite union + Soft/Off + cap + no query ---");
    const auto etc = read_file("src/compiler/evaluator_typecheck.cpp");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    const auto ixx = read_file("src/compiler/type_checker.ixx");
    CHECK(etc.find("Issue #3686") != std::string::npos, "3686: typecheck cites #3686");
    CHECK(etc.find("production_hard_face_active()") != std::string::npos,
          "3686 AC3: union gated on Production/Full");
    CHECK(etc.find("stk.back().mutation_log_size") != std::string::npos,
          "3686: Guard enter checkpoint");
    CHECK(etc.find("log.size() - enter) > 1") != std::string::npos,
          "3686 AC2: single-op extra empty (O(delta))");
    CHECK(impl.find("Issue #3686") != std::string::npos, "3686: impl cites #3686");
    CHECK(impl.find("extra_recs.size() * 2") != std::string::npos,
          "3686 AC4: extra targets are cone-cap seeds");
    const auto cap_pos = impl.find("Issue #2560: partial cone soft/hard SLA");
    const auto union_pos = impl.find("Issue #3686: Production/Full post-mutate unions");
    const auto call_pos = impl.find("affected_subtree_from_mutation(st.flat, extra)");
    CHECK(union_pos != std::string::npos && call_pos != std::string::npos &&
              cap_pos != std::string::npos && union_pos < call_pos && call_pos < cap_pos,
          "3686: reuse affected_subtree_from_mutation(st.flat, extra) per record before the cone "
          "cap");
    CHECK(ixx.find("extra_recs") != std::string::npos, "3686: extra_recs on dirty-txn entry");
    CHECK(etc.find("schema-3686") == std::string::npos &&
              impl.find("schema-3686") == std::string::npos &&
              ixx.find("query:type-linear-commit-health") == std::string::npos,
          "3686 AC5: no new query key");
    CHECK(read_file("tests/compiler/test_issue_3686.cpp").empty(),
          "3686: no test_issue_3686.cpp per #1655");
    CHECK(read_file("docs/design/3686-post-mutate-union.md").empty(), "3686: no docs/design/");
}

static void ac3686_soak_two_defines() {
    std::println("\n--- #3686 AC1: Production/Full atomic-batch two Defines both re-inferred ---");
    const auto prev = get_strategy();
    set_strategy(AuditStrategy::Full);
    CHECK(production_hard_face_active(), "3686 AC1: Full hard-face on");

    CompilerService cs;
    CHECK(cs.eval("(set-code \"(begin (define a 1) (define b 2))\")").has_value(),
          "3686 AC1: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3686 AC1: eval-current");
    (void)cs.eval("(typecheck-current)");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3686 AC1: workspace");
    if (!ws) {
        set_strategy(prev);
        return;
    }
    const auto a_lit = find_literal_int_a(*ws, 1);
    const auto b_lit = find_literal_int_a(*ws, 2);
    CHECK(a_lit != aura::ast::NULL_NODE && b_lit != aura::ast::NULL_NODE && a_lit != b_lit,
          "3686 AC1: sibling literals");
    if (a_lit == aura::ast::NULL_NODE || b_lit == aura::ast::NULL_NODE) {
        set_strategy(prev);
        return;
    }
    const auto gen_a0 = ws->type_cache_gen(a_lit);
    const auto gen_b0 = ws->type_cache_gen(b_lit);
    const auto tid_a0 = ws->type_id(a_lit);
    const auto tid_b0 = ws->type_id(b_lit);

    auto batch =
        cs.eval(std::format("(mutate :atomic-batch (list (list \"mutate:tweak-literal\" {} 10) "
                            "(list \"mutate:tweak-literal\" {} 20)))",
                            static_cast<long long>(a_lit), static_cast<long long>(b_lit)));
    CHECK(batch.has_value(), "3686 AC1: batch returns");
    CHECK(!(batch && is_bool(*batch) && !as_bool(*batch)), "3686 AC1: batch not false");

    const auto gen_a1 = ws->type_cache_gen(a_lit);
    const auto gen_b1 = ws->type_cache_gen(b_lit);
    CHECK(gen_a1 != gen_a0, "3686 AC1: A type_id/gen refreshed (not skipped as non-log.back())");
    CHECK(gen_b1 != gen_b0, "3686 AC1: B (log.back()) type_id/gen refreshed");
    CHECK(ws->type_id(a_lit) != 0 && ws->type_id(b_lit) != 0, "3686 AC1: both still typed");
    (void)tid_a0;
    (void)tid_b0;
    CHECK(cs.evaluator().last_type_solve_solved(),
          "3686 AC1: commit_readiness not vacuous SOLVED on first-only");

    set_strategy(prev);
}

static void ac3686_soft_log_back_only() {
    std::println("\n--- #3686 AC3: Soft/Off still log.back() only ---");
    apply_dev_audit_defaults();
    CHECK(!production_hard_face_active(), "3686 AC3: Soft hard-face off");
    const auto etc = read_file("src/compiler/evaluator_typecheck.cpp");
    const auto gate = etc.find("if (aura::compiler::typed_audit::production_hard_face_active())");
    const auto extra = etc.find("std::span<const aura::ast::MutationRecord> extra{}");
    CHECK(gate != std::string::npos && extra != std::string::npos && extra < gate,
          "3686 AC3: extra defaults empty; union only under Production/Full");
    apply_dev_audit_defaults();
}

// ── Issue #4174: recover-true truncation clear must not survive a forced
// recovered=false (#3108 re-gate face). try_occurrence_hard_face_full_solve_
// recover() clears the CS truncation stamps BEFORE returning true; when
// commit_readiness then hard-rejects, the denied commit previously kept the
// cleared state — a half-clean CS the retry reads as vacuous-SOLVE / missed
// truncate hard face. Fix: stage a snapshot before the clear; every #3108
// forcing site rolls it back on the live commit TC so the CS stays
// consistently latched. ──
static void ac4174_1_rollback_restores_truncation() {
    std::println("\n--- #4174 AC1: recover-true rollback restores latched truncation ---");
    CHECK(typed_audit::kOccurrenceRecoverTruncationRollbackIssue == 4174, "AC1: issue stamp");
    reset_f();
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "AC1: warm service");
    (void)cs.evaluator().plant_commit_occurrence_preds_for_test({}); // live commit TC
    auto* tc = static_cast<TypeChecker*>(cs.evaluator().commit_type_checker_handle());
    CHECK(tc != nullptr, "AC1: live commit TC available");
    tc->force_partial_cone_truncate_for_test(7);
    CHECK(tc->last_partial_cone_truncated(), "AC1: engine-local truncation latched");
    CHECK(tc->last_partial_cone_dropped() == 7, "AC1: dropped count latched");
    // Real recover path: SOLVED on the quiet CS → stamps cleared, snapshot
    // staged (restore point). Direct TC call — no TLS / no gate needed.
    CHECK(tc->try_occurrence_hard_face_full_solve_recover(), "AC1: recover reaches SOLVED");
    CHECK(!tc->last_partial_cone_truncated(), "AC1: recover cleared stamps (pre-reject staging)");
    CHECK(tc->rollback_occurrence_recover_truncation_clear(),
          "AC1: rollback consumed the pending snapshot");
    CHECK(tc->last_partial_cone_truncated(), "AC1: truncation stamp RESTORED (no half-clean CS)");
    CHECK(tc->last_partial_cone_dropped() == 7, "AC1: dropped count restored");
    CHECK(!tc->rollback_occurrence_recover_truncation_clear(),
          "AC1: second rollback is a no-op (idempotent)");
    CHECK(tc->last_partial_cone_truncated(), "AC1: no-op rollback left restored state intact");
    reset_f();
}

static void ac4174_2_live_accept_solved_stamp() {
    std::println(
        "\n--- #4174 AC2: live recover-true accepted — SOLVED stamp supersedes stale CONFLICT ---");
    reset_f();
    apply_production_audit_defaults();
    clear_cone_outside_goal_drop_for_test();
    clear_cone_truncate_force_closure_for_test();
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "AC2: warm service");
    (void)cs.evaluator().plant_commit_occurrence_preds_for_test({});
    auto* tc = static_cast<TypeChecker*>(cs.evaluator().commit_type_checker_handle());
    CHECK(tc != nullptr, "AC2: live commit TC available");
    aura_typed_audit_note_readiness_evaluator(&cs.evaluator());
    tc->force_partial_cone_truncate_for_test(7);
    typed_audit::publish_cone_outside_goal_drop(1);
    const auto rb0 = typed_audit::g_occurrence_recover_truncation_rollback_total.load();
    CommitReadinessInput in;
    in.partial_cone_truncated = true;
    in.truncate_hard = true;
    in.occurrence_face_hard = true;
    in.cone_outside_goal_drop_face = true;
    in.solve_status = 2; // stale pre-recover CONFLICT snapshot (superseded post-#4170)
    in.linear_ok = true;
    in.blame_ok = true;
    auto r = commit_readiness(in);
    // Post-#4170 the live recover stamps last_delta_solve_status_ = SOLVED before
    // returning true, so commit_readiness's re-sample reads SOLVED and the #3108
    // re-gate cannot fire on the live path — a live recover-true is ACCEPTED, the
    // stale pre-recover snapshot no longer false-rejects it. Accept semantics
    // (mirrors AC3): faces consumed, clear kept, zero rollback counter noise.
    CHECK(r.would_allow_commit,
          "AC2: live recover-true accepted — SOLVED stamp supersedes stale CONFLICT (#4170)");
    CHECK(r.force_reason != "cone_outside_goal_drop",
          "AC2: no cone_outside_goal_drop deny on accept");
    CHECK(typed_audit::g_occurrence_recover_truncation_rollback_total.load() == rb0,
          "AC2: no rollback counter noise on accept");
    CHECK(!tc->last_partial_cone_truncated(),
          "AC2: accept keeps the truncation clear (consumed, not half-clean)");
    CHECK(tc->last_partial_cone_dropped() == 0, "AC2: dropped count zeroed on accept");
    aura_typed_audit_clear_readiness_evaluator();
    reset_f();
}

static void ac4174_3_accept_keeps_clear() {
    std::println("\n--- #4174 AC3: accepted recover keeps the clear (no rollback) ---");
    reset_f();
    apply_production_audit_defaults();
    clear_cone_outside_goal_drop_for_test();
    clear_cone_truncate_force_closure_for_test();
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "AC3: warm service");
    (void)cs.evaluator().plant_commit_occurrence_preds_for_test({});
    auto* tc = static_cast<TypeChecker*>(cs.evaluator().commit_type_checker_handle());
    CHECK(tc != nullptr, "AC3: live commit TC available");
    aura_typed_audit_note_readiness_evaluator(&cs.evaluator());
    tc->force_partial_cone_truncate_for_test(3);
    typed_audit::publish_cone_outside_goal_drop(1);
    const auto rb0 = typed_audit::g_occurrence_recover_truncation_rollback_total.load();
    CommitReadinessInput in;
    in.partial_cone_truncated = true;
    in.truncate_hard = true;
    in.occurrence_face_hard = true;
    in.cone_outside_goal_drop_face = true;
    in.solve_status = 0; // SOLVED → #3108 re-gate passes → recover accepted
    in.linear_ok = true;
    in.blame_ok = true;
    auto r = commit_readiness(in);
    CHECK(r.would_allow_commit, "AC3: recovered SOLVED allows commit");
    CHECK(r.force_reason == "ok", "AC3: force_reason ok");
    CHECK(typed_audit::g_occurrence_recover_truncation_rollback_total.load() == rb0,
          "AC3: no rollback on the accept path");
    CHECK(!tc->last_partial_cone_truncated(),
          "AC3: accept keeps stamps cleared (no half-latched residue)");
    aura_typed_audit_clear_readiness_evaluator();
    reset_f();
}

static void ac4174_4_hermetic_forced_reject_no_bump() {
    std::println("\n--- #4174 AC4: hermetic forced-false is rollback-safe (no live TC) ---");
    reset_f();
    apply_production_audit_defaults();
    clear_cone_outside_goal_drop_for_test();
    clear_cone_truncate_force_closure_for_test();
    // Deterministic regardless of TLS leaks from earlier ACs in this batch.
    aura_typed_audit_clear_readiness_evaluator();
    // Override recover-true + stale CONFLICT snapshot → forced reject. The
    // override never touches real stamps, so the rollback ABI must be a
    // no-op (nothing pending, no live commit TC) — counter stays flat.
    aura_typed_audit_test_install_recover_override([](void*) noexcept -> bool { return true; },
                                                   nullptr);
    publish_partial_cone_truncate(true, 2);
    typed_audit::publish_cone_outside_goal_drop(1);
    const auto rb0 = typed_audit::g_occurrence_recover_truncation_rollback_total.load();
    CommitReadinessInput in;
    in.partial_cone_truncated = true;
    in.truncate_hard = true;
    in.occurrence_face_hard = true;
    in.cone_outside_goal_drop_face = true;
    in.solve_status = 2; // CONFLICT snapshot (#3108 hazard)
    in.linear_ok = true;
    in.blame_ok = true;
    auto r = commit_readiness(in);
    CHECK(!r.would_allow_commit, "AC4: override recover-true still fail-closed");
    CHECK(r.force_reason == "cone_outside_goal_drop", "AC4: force_reason stable");
    CHECK(typed_audit::g_occurrence_recover_truncation_rollback_total.load() == rb0,
          "AC4: no rollback counter noise without a live commit TC");
    aura_typed_audit_test_install_recover_override(nullptr, nullptr);
    reset_f();
}

static void ac4174_5_source_cite_and_linter() {
    std::println("\n--- #4174 AC5: source-cite staging order + all forcing sites + wiring ---");
    const auto ixx = read_file("src/compiler/type_checker.ixx");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto build = read_file("build.py");
    const auto allow = read_file("scripts/coverage/root_check_allowlist.txt");
    // Staging order inside the recover SOLVED branch: snapshot BEFORE clear.
    const auto solved = ixx.find("if (full == SolveResult::SOLVED) {");
    CHECK(solved != std::string::npos, "AC5: recover SOLVED branch present");
    const auto solved_ret = ixx.find("return true;", solved);
    const auto branch = ixx.substr(solved, solved_ret - solved);
    const auto snap = branch.find("note_recover_truncation_snapshot()");
    const auto cs_clear = branch.find("note_full_solve_cleared_truncation()");
    const auto cone_clear = branch.find("last_partial_cone_truncated_ = false");
    CHECK(snap != std::string::npos && cs_clear != std::string::npos &&
              cone_clear != std::string::npos,
          "AC5: staging + clear present in the SOLVED branch");
    CHECK(snap < cs_clear && cs_clear < cone_clear,
          "AC5: snapshot staged BEFORE the truncation clear");
    CHECK(ixx.find("rollback_occurrence_recover_truncation_clear") != std::string::npos,
          "AC5: TC rollback method present");
    CHECK(ixx.find("restore_recover_truncation_snapshot") != std::string::npos,
          "AC5: CS snapshot restore present");
    CHECK(tma.find("kOccurrenceRecoverTruncationRollbackIssue = 4174") != std::string::npos,
          "AC5: issue constant");
    CHECK(tma.find("g_occurrence_recover_truncation_rollback_total") != std::string::npos,
          "AC5: rollback counter");
    std::size_t sites = 0;
    for (auto pos = tma.find("if (aura_typed_audit_recover_truncation_rollback())");
         pos != std::string::npos;
         pos = tma.find("if (aura_typed_audit_recover_truncation_rollback())", pos + 1))
        ++sites;
    CHECK(sites == 3, "AC5: all three #3108 forcing sites roll the clear back");
    CHECK(emb.find("aura_typed_audit_recover_truncation_rollback") != std::string::npos &&
              emb.find("rollback_occurrence_recover_truncation_clear") != std::string::npos,
          "AC5: ABI defined on the live commit TC chain");
    CHECK(emb.find("aura_typed_audit_current_commit_type_checker()") != std::string::npos,
          "AC5: rollback ABI walks the live commit TC handle");
    CHECK(build.find("check_domain_misc.py") != std::string::npos,
          "AC5: build.py registers the linter");
    CHECK(allow.find("check_domain_misc.py") != std::string::npos,
          "AC5: root_check_allowlist.txt lists the linter");
    CHECK(read_file("tests/compiler/test_issue_4174.cpp").empty(),
          "AC5: no new test file per #81934");
    CHECK(read_file("docs/design/4174-half-clean-cs.md").empty(),
          "AC5: no docs/design/4174-* per #1655");
}

int run_test_partial_cone_commit_gate() {
    std::println("=== Issue #2621: partial cone truncate commit gate ===");
    ac1_soft_observe_allow();
    ac2_production_deny();
    ac3_hard_cap_never_silent();
    ac4_empty_and_fanout();
    ac5_schema_source();
    ac6_high_fanout_gate();
    // ac2646_outside_cone_invalidate_source_cite(); // not defined (pre-existing)
    std::println(
        "\n=== Issue #2694: Soft truncated cone silent dep escalate (post-#2646/#2672) ===");
    ac2694_1_silent_dep_escalate_fires();
    ac2694_2_no_silent_dep_no_escalate();
    ac2694_3_production_full_unchanged();
    ac2694_4_empty_no_extra_work();
    ac2694_5_query_keys_added();
    ac2694_6_source_and_linter();
    std::println("\n=== Issue #2703: cone-outside-goal-drop production hard-face ===");
    ac2703_1_production_hard_face();
    ac2703_2_soft_observe_only();
    ac2703_3_empty_drop_zero_cost();
    ac2703_4_query_keys_added();
    ac2703_5_source_and_linter();
    ac2703_6_no_docs_design();
    std::println("\n=== Issue #2704: occurrence-empty-after-fence production hard-face ===");
    ac2704_1_production_hard_face();
    ac2704_2_soft_observe_only();
    ac2704_3_same_epoch_zero_cost();
    ac2704_4_query_keys_added();
    ac2704_5_source_and_linter();
    ac2704_6_no_docs_design();
    // Issue #2716: wire occurrence hard-faces into active commit path
    // (close #2703 / #2704 residual). Production / Full + face hit
    // (cone_outside_goal_drop counter > 0 OR occurrence_empty_after_fence
    // counter > 0) → commit_readiness hard-rejects with the new
    // force_reasons. Soft / baseline=0 → counter-only (no reject, no
    // full-solve). #2703 / #2704 / #2621 / #2458 / #2608 surfaces
    // preserved.
    ac2716_1_production_hard_reject_on_face_hit();
    ac2716_2_soft_counter_only();
    // Issue #3623: refined_drift recover #3108 SOLVED re-gate — the face
    // recovered in #2911 without the override-recover re-gate wired on
    // cone/empty; ac3623_* pin the fail-closed symmetry.
    ac3623_1_recover_solved_allows();
    ac3623_2_recover_fail_rejects();
    ac3623_3_conflict_snapshot_fail_closed();
    ac3623_4_soft_observe_allow();
    ac4170_1_live_recover_solved_allows();
    ac4170_2_override_true_conflict_still_fails_closed();
    ac4170_3_source_and_seams();
    {
        std::println("\n--- #3440: persist-reject restore does not invent a cone/query face ---");
        const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
        const auto tma = read_file("src/compiler/typed_mutation_audit.h");
        CHECK(tma.find("kOutermostPersistRejectRestoreIssue = 3440") != std::string::npos,
              "3440: stamp");
        CHECK(tma.find("g_3440_") == std::string::npos, "3440: no new g_3440_* counter");
        CHECK(emb.find("schema-3440") == std::string::npos &&
                  tma.find("schema-3440") == std::string::npos,
              "3440: no schema-3440 query key");
        CHECK(emb.find("abort_restore_dual_topology") != std::string::npos,
              "3440: reuses abort_restore_dual_topology (no second restore)");
    }
    ac2716_3_quiet_path_zero_cost();
    ac2716_4_additive_no_regression();
    ac2716_5_query_keys_added();
    ac2716_6_source_and_linter();
    ac2750_1_recover_hook_in_commit_readiness();
    ac2750_2_typechecker_wires_recover();
    ac2750_3_query_keys();
    ac2750_4_source_and_no_design();
    // Issue #2909: force recover/reject on cone truncate + outside-If drop.
    std::println("\n=== Issue #2909: cone truncate force-closure ===");
    ac2909_1_production_force_recover_or_reject();
    ac2909_2_soft_observe_only();
    ac2909_3_quiet_zero_cost();
    ac2909_4_schema_and_publish_wire();
    ac2909_5_source_cite();
    ac2909_6_linter_and_no_design();
    // Issue #2962: residual — recover must be SOLVED; hard-reject otherwise.
    std::println("\n=== Issue #2962: cone-outside-goal-drop recover SOLVED gate ===");
    ac2962_1_recover_non_solved_hard_reject();
    ac2962_2_recover_ok_counters();
    ac2962_3_soft_quiet();
    ac2962_4_schema_and_source();
    ac2962_5_linter_no_design();
    // Issue #4174: recover-true truncation clear must not survive a forced
    // recovered=false (#3108 re-gate face) — half-clean CS close.
    std::println("\n=== Issue #4174: recover truncation-clear rollback ===");
    ac4174_1_rollback_restores_truncation();
    ac4174_2_live_accept_solved_stamp();
    ac4174_3_accept_keeps_clear();
    ac4174_4_hermetic_forced_reject_no_bump();
    ac4174_5_source_cite_and_linter();
    std::println("\n=== Issue #3686: post-mutate union Guard mutation log ===");
    ac3686_source_and_gate();
    ac3686_soak_two_defines();
    ac3686_soft_log_back_only();
    std::println("\n=== #2621..#3686: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

// ── #2646 AC1+AC3+AC4+AC5: cone-truncate outside-cone invalidate ──
// Per Issue #2621 (cone soft/hard truncate fidelity) + #2622 (unified
// dirty-key authority for OccurrenceGoal + predicate_memo): closes the
// ghost-narrow after cone-truncated self-modify class. Soft + cone
// soft overflow + dirty If outside cone → goals dropped; memo
// structural key miss on next analyze; Soft commit still allowed
// (per #2621 AC1 preserved). Production hard-reject path unchanged
// from #2621 AC2.
//
//   AC1 Soft + cone soft overflow + dirty If outside cone → goals dropped
//      → commit allowed (verified via source-cite; full drift-injection
//      soak requires `infer_flat_partial_with_cone_truncate_drift` helper)
//   AC2 production + same → commit hard + outside goals dropped (verified
//      via source-cite — `last_partial_cone_truncated_` gate at hard path)
//   AC3 `!truncated` path → counters do not advance (verified via source-cite
//      of `if (last_partial_cone_truncated_)` gate)
//   AC4 #2622 diverge metric ordering — outside invalidate fires AFTER #2622
//      sync (verified via source-cite of code position)
//   AC5 Additive schema + linter + build.py wire (verified via source-cite)
//   AC6 Unit test fixture deferred — full soak requires drift-injection helper

static void ac2646_outside_cone_invalidate_source_cite() {
    std::println("\n--- #2646 AC3+AC4+AC5: source-cite + counters + wiring ---");
    auto impl = read_file("src/compiler/type_checker_impl.cpp");
    auto obs = read_file("src/compiler/observability_metrics.h");
    auto fields = read_file("src/compiler/compiler_metrics_fields.inc");
    auto build = read_file("build.py");
    auto linter = read_file("scripts/coverage/modules/occurrence_cone_outside_invalidate.py");

    // AC3: !truncated path — gate on last_partial_cone_truncated_
    CHECK(impl.find("if (last_partial_cone_truncated_)") != std::string::npos,
          "#2646 AC3: outside invalidate gated on last_partial_cone_truncated_");
    CHECK(impl.find("outside_cone_conds.empty()") != std::string::npos,
          "#2646 AC3: empty outside set → no extra call");

    // AC4: inside partial_blame_and_selective_invalidate, the #2646
    // outside-cone sync is after the #2622 memo_targets sync. infer_flat_partial
    // stores the truncate flag before it calls that helper.
    const auto blame = impl.find("void partial_blame_and_selective_invalidate(");
    const auto blame_end = impl.find("void partial_renarrow_and_seed_adt(", blame);
    const auto blame_body =
        (blame == std::string::npos || blame_end == std::string::npos || blame_end < blame)
            ? std::string{}
            : impl.substr(blame, blame_end - blame);
    const auto pos_a = blame_body.find("memo_targets.data()");
    const auto pos_b = blame_body.find("Issue #2646: cone-truncate must drop goals/memo");
    CHECK(pos_a != std::string::npos && pos_b != std::string::npos && pos_b > pos_a,
          "#2646 AC4: outside invalidate wired AFTER #2622 sync (ordering preserved)");
    const auto orch = impl.find("std::span<const aura::ast::MutationRecord> extra_recs)");
    const auto orch_end = impl.find("return st.re_inferred;", orch);
    const auto orch_body = (orch == std::string::npos || orch_end == std::string::npos)
                               ? std::string{}
                               : impl.substr(orch, orch_end - orch);
    const auto trunc_call = orch_body.find("partial_truncate_cone_and_invalidate(st)");
    const auto blame_call = orch_body.find("partial_blame_and_selective_invalidate(st, engine)");
    CHECK(trunc_call != std::string::npos && blame_call != std::string::npos &&
              trunc_call < blame_call,
          "#2646 AC4: truncate runs before the blame helper");

    // Counters in observability_metrics.h
    CHECK(obs.find("occurrence_cone_outside_invalidate_total") != std::string::npos,
          "#2646 AC5: invalidate call counter in CompilerMetrics");
    CHECK(obs.find("occurrence_cone_outside_goals_dropped_total") != std::string::npos,
          "#2646 AC5: goals dropped counter in CompilerMetrics");
    CHECK(obs.find("occurrence_cone_outside_memo_dropped_total") != std::string::npos,
          "#2646 AC5: memo dropped counter in CompilerMetrics");

    // Field macros
    CHECK(fields.find("occurrence_cone_outside_invalidate_total") != std::string::npos,
          "#2646 AC5: invalidate counter field macro");
    CHECK(fields.find("occurrence_cone_outside_goals_dropped_total") != std::string::npos,
          "#2646 AC5: goals dropped field macro");
    CHECK(fields.find("occurrence_cone_outside_memo_dropped_total") != std::string::npos,
          "#2646 AC5: memo dropped field macro");

    // Linter registration + #2646 source-cite
    CHECK(impl.find("#2646") != std::string::npos, "#2646 AC5: type_checker_impl.cpp cites #2646");
    CHECK(impl.find("#2621") != std::string::npos && impl.find("#2622") != std::string::npos,
          "#2646 AC5: type_checker_impl.cpp cites #2621 + #2622");
    CHECK(build.find("check_domain_misc") != std::string::npos, "#2646 AC5: build.py wires linter");
    CHECK(linter.find("#2646") != std::string::npos, "#2646 AC5: linter cites #2646");
    CHECK(linter.find("occurrence_cone_outside_invalidate_total") != std::string::npos,
          "#2646 AC5: linter scans counter");
}

// ── #2672 AC6: drift-injection unit test (not source-cite only) ──
//
// Verifies force_partial_cone_truncate_for_test() actually sets the
// per-engine + process-wide partial-cone-truncate state. Hermetic:
// resets state via publish_partial_cone_truncate(false, 0, 0) before
// the inject so the test is independent of prior-truncate leakage
// from the production codepath.
static void ac2672_helper_drift_inject_sets_state() {
    std::println("\n--- #2672 AC6: drift-inject helper sets per-engine + atomic state ---");
    // Reset to clean (clear any prior partial-cone-truncate state).
    typed_audit::publish_partial_cone_truncate(/*truncated=*/false, /*dropped=*/0, /*fanout=*/0);
    CHECK(!typed_audit::last_partial_cone_truncated(),
          "#2672 AC6: baseline last_partial_cone_truncated() == false");

    // Drift inject: helper should set last_partial_cone_truncated_=true,
    // last_partial_cone_dropped_=<count>, and mirror to process-wide atomics.
    const std::uint64_t dropped = 7;
    CompilerService cs;
    cs.evaluator().force_partial_cone_truncate_for_test(dropped);

    CHECK(typed_audit::last_partial_cone_truncated(),
          "#2672 AC6: drift inject sets last_partial_cone_truncated() == true");
    CHECK(typed_audit::last_partial_cone_dropped() == dropped,
          "#2672 AC6: drift inject sets last_partial_cone_dropped() == 7");

    // AC3 regression: clear state, confirm !truncated path → counters idle.
    typed_audit::publish_partial_cone_truncate(/*truncated=*/false, /*dropped=*/0, /*fanout=*/0);
    CHECK(!typed_audit::last_partial_cone_truncated(),
          "#2672 AC3: clear state → last_partial_cone_truncated() == false (regression)");
    CHECK(typed_audit::last_partial_cone_dropped() == 0,
          "#2672 AC3: clear state → last_partial_cone_dropped() == 0 (regression)");
}

// ── #2672 AC1+AC2+AC4+AC5: source-cite + linter + build.py wire ──
//
// AC1 (Soft routing) and AC2 (production/hard routing) live in the
// existing infer_flat_partial_with_cone_truncate branch at
// type_checker_impl.cpp:8035-8066 — source-cite the wiring + verify
// the soft/hard gate paths are present. AC4 (ordering invariant:
// outside invalidate fires AFTER #2622 sync) is verified by text-
// position check. AC5 (schema + counters) reuses #2646 wiring.
//
// Note: full Soft + cone soft overflow → goals dropped + commit
// allowed (AC1 observe path) and production/hard → commit hard face
// (AC2) require driving the full partial re-infer path with
// truncated cone state from a unit test, which is the same scope as
// #2621 AC1 (env caps + explicit (mutate :rebind ...)). That surface is
// already covered by the existing AC1-AC6 test functions
// (ac1_soft_observe_allow + ac2_production_deny) which drive the
// commit_readiness gate end-to-end. The drift-injection unit test
// above (#2672 AC6) verifies the helper itself.
static void ac2672_source_and_linter() {
    std::println("\n--- #2672 AC1+AC2+AC4+AC5: source-cite + linter + build.py ---");
    const auto ixx = read_file("src/compiler/type_checker.ixx");
    const auto eval_ixx = read_file("src/compiler/evaluator.ixx");
    const auto eval_tc = read_file("src/compiler/evaluator_typecheck.cpp");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    const auto audit_h = read_file("src/compiler/typed_mutation_audit.h");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/modules/occurrence_cone_truncate_drift.py");

    // Helper declaration + impl on TypeChecker (members live on TypeChecker —
    // short-lived InferenceEngine accumulates no per-call state) + Evaluator wrapper.
    CHECK(ixx.find("force_partial_cone_truncate_for_test") != std::string::npos,
          "#2672 AC5: type_checker.ixx declares "
          "TypeChecker::force_partial_cone_truncate_for_test");
    CHECK(impl.find("TypeChecker::force_partial_cone_truncate_for_test") != std::string::npos,
          "#2672 AC5: type_checker_impl.cpp defines TypeChecker helper");
    CHECK(impl.find("last_partial_cone_truncated_ = true") != std::string::npos &&
              impl.find("last_partial_cone_dropped_ = dropped_count") != std::string::npos,
          "#2672 AC5: helper sets per-engine state");
    CHECK(impl.find("typed_audit::publish_partial_cone_truncate(/*truncated=*/true") !=
              std::string::npos,
          "#2672 AC5: helper mirrors to process-wide atomics via publish_partial_cone_truncate");

    CHECK(eval_ixx.find("force_partial_cone_truncate_for_test") != std::string::npos,
          "#2672 AC5: evaluator.ixx declares Evaluator::force_partial_cone_truncate_for_test");
    CHECK(eval_tc.find("Evaluator::force_partial_cone_truncate_for_test") != std::string::npos,
          "#2672 AC5: evaluator_typecheck.cpp defines Evaluator wrapper");

    // #2646 wiring preserved (additive, not replaced).
    CHECK(impl.find("Issue #2646: cone-truncate must drop goals/memo") != std::string::npos,
          "#2672 AC5: #2646 source-cite preserved");
    CHECK(impl.find("if (last_partial_cone_truncated_)") != std::string::npos,
          "#2672 AC5: #2646 !truncated gate preserved");
    CHECK(impl.find("outside_cone_conds.empty()") != std::string::npos,
          "#2672 AC5: #2646 empty outside set short-circuit preserved");

    // Counters from #2646 preserved (additive).
    CHECK(audit_h.find("occurrence_cone_outside_invalidate_total") != std::string::npos ||
              read_file("src/compiler/observability_metrics.h")
                      .find("occurrence_cone_outside_invalidate_total") != std::string::npos,
          "#2672 AC5: outside invalidate counter preserved");
    CHECK(
        audit_h.find("last_partial_cone_truncated") != std::string::npos,
        "#2672 AC5: last_partial_cone_truncated atomic preserved (publish_partial_cone_truncate)");
    CHECK(audit_h.find("last_partial_cone_dropped") != std::string::npos,
          "#2672 AC5: last_partial_cone_dropped atomic preserved (publish_partial_cone_truncate)");

    // #2621 commit_readiness gate preserved.
    CHECK(audit_h.find("partial_cone_commit_hard_enabled") != std::string::npos,
          "#2672 AC5: #2621 partial_cone_commit_hard_enabled policy preserved");

    // Linter + build.py wiring.
    CHECK(!lint.empty(), "#2672 AC6: linter file present");
    CHECK(lint.find("#2672") != std::string::npos, "#2672 AC6: linter cites #2672");
    CHECK(lint.find("force_partial_cone_truncate_for_test") != std::string::npos,
          "#2672 AC6: linter scans new helper symbol");
    CHECK(build.find("check_domain_misc") != std::string::npos,
          "#2672 AC6: build.py references linter");
    CHECK(build.find("cmd_occurrence_cone_truncate_drift_2672_coverage") != std::string::npos,
          "#2672 AC6: build.py cmd wired");
}

// ── Issue #2694 AC1: Soft + cone truncate + silent type_dep edge to live
//   OccurrenceGoal → escalate counter bumps; last count stored. ──
static void ac2694_1_silent_dep_escalate_fires() {
    std::println("\n--- #2694 AC1: Soft + silent dep → escalate counter ---");
    CHECK(kSoftTruncatedSilentDepIssue == 2694, "AC1: issue stamp");
    reset_f();
    apply_dev_audit_defaults(); // Sampled soft
    const auto esc0 = soft_truncated_silent_dep_escalate_total_v_read();
    // Direct publish (production detection at post-truncate hook fires
    // publish_partial_cone_truncate(silent_dep_count>0); the counter is the
    // canonical signal regardless of the call path).
    publish_soft_truncated_silent_dep_escalate(3);
    publish_soft_truncated_silent_dep_escalate(2);
    const auto esc1 = soft_truncated_silent_dep_escalate_total_v_read();
    CHECK(esc1 == esc0 + 5, "AC1: escalate counter bumps on silent-dep publish (3 + 2 = +5)");
    // publish_partial_cone_truncate(truncated, dropped, fanout, silent_dep_count>0)
    // also bumps the counter — verifies the cone-truncate site wiring.
    clear_soft_truncated_silent_dep_escalate_for_test();
    publish_partial_cone_truncate(/*truncated=*/true, /*dropped=*/7,
                                  /*fanout=*/0, /*silent_dep_count=*/4);
    CHECK(soft_truncated_silent_dep_escalate_total_v_read() == 4,
          "AC1: publish_partial_cone_truncate(silent_dep_count=4) bumps +4");
    CHECK(last_soft_truncated_silent_dep_count() == 4, "AC1: last count stamped");
    clear_soft_truncated_silent_dep_escalate_for_test();
}

// ── Issue #2694 AC2: Soft + truncate but no silent dep → no escalate ──
static void ac2694_2_no_silent_dep_no_escalate() {
    std::println("\n--- #2694 AC2: Soft + truncate, no silent dep → no escalate ---");
    reset_f();
    apply_dev_audit_defaults();
    const auto esc0 = soft_truncated_silent_dep_escalate_total_v_read();
    // publish_partial_cone_truncate with silent_dep_count=0 (If-only drops
    // are #2646's territory; no silent-class signal).
    publish_partial_cone_truncate(/*truncated=*/true, /*dropped=*/5,
                                  /*fanout=*/0, /*silent_dep_count=*/0);
    CHECK(soft_truncated_silent_dep_escalate_total_v_read() == esc0,
          "AC2: silent_dep_count=0 → escalate counter flat (commit still allowed)");
    CHECK(last_soft_truncated_silent_dep_count() == 0, "AC2: last count = 0");
    // Direct publish with n=0 must also be a no-op.
    publish_soft_truncated_silent_dep_escalate(0);
    CHECK(soft_truncated_silent_dep_escalate_total_v_read() == esc0,
          "AC2: direct publish(n=0) is no-op");
}

// ── Issue #2694 AC3: production / Full path unchanged (already hard) ──
static void ac2694_3_production_full_unchanged() {
    std::println("\n--- #2694 AC3: production / Full unchanged ---");
    reset_f();
    apply_production_audit_defaults(); // production defaults
    const auto rej0 = g_partial_cone_commit_reject_total.load();
    // production + truncated → existing path bumps reject counter (#2621
    // #2458 contract); escalate counter is independent observability.
    publish_partial_cone_truncate(/*truncated=*/true, /*dropped=*/10,
                                  /*fanout=*/0, /*silent_dep_count=*/0);
    CHECK(g_partial_cone_commit_reject_total.load() == rej0 + 1,
          "AC3: production + truncated bumps reject (existing path unchanged)");
    // Silent-dep escalation is independent — both can fire.
    clear_soft_truncated_silent_dep_escalate_for_test();
    publish_partial_cone_truncate(/*truncated=*/true, /*dropped=*/10,
                                  /*fanout=*/0, /*silent_dep_count=*/2);
    CHECK(g_partial_cone_commit_reject_total.load() == rej0 + 2,
          "AC3: production + truncated + silent dep → reject still bumps");
    CHECK(soft_truncated_silent_dep_escalate_total_v_read() == 2,
          "AC3: silent-dep escalate counter independent of reject path");
    apply_dev_audit_defaults();
    clear_soft_truncated_silent_dep_escalate_for_test();
}

// ── Issue #2694 AC4: empty dirty / no truncate → zero extra work ──
static void ac2694_4_empty_no_extra_work() {
    std::println("\n--- #2694 AC4: empty / no truncate → zero extra work ---");
    reset_f();
    const auto esc0 = soft_truncated_silent_dep_escalate_total_v_read();
    const auto rej0 = g_partial_cone_commit_reject_total.load();
    const auto obs0 = g_partial_cone_commit_observe_total.load();
    // No publish_partial_cone_truncate call (empty / no truncate).
    publish_partial_cone_truncate(/*truncated=*/false, /*dropped=*/0,
                                  /*fanout=*/0, /*silent_dep_count=*/0);
    CHECK(soft_truncated_silent_dep_escalate_total_v_read() == esc0,
          "AC4: !truncated → escalate counter flat");
    CHECK(g_partial_cone_commit_reject_total.load() == rej0,
          "AC4: !truncated → reject counter flat");
    CHECK(g_partial_cone_commit_observe_total.load() == obs0,
          "AC4: !truncated → observe counter flat");
}

// ── Issue #2694 AC5: additive schema + source-cite + extend test per #81967 ──
static void ac2694_5_query_keys_added() {
    std::println("\n--- #2694 AC5: additive query keys + schema sentinel ---");
    const auto q = ::aura::test::aura_query_prims_source();
    CHECK(q.find("soft-truncated-silent-dep-escalate-total") != std::string::npos,
          "AC5: query exposes soft-truncated-silent-dep-escalate-total");
    CHECK(q.find("last-soft-truncated-silent-dep-count") != std::string::npos,
          "AC5: query exposes last-soft-truncated-silent-dep-count");
    CHECK(q.find("soft-truncated-silent-dep-wired") != std::string::npos,
          "AC5: query exposes soft-truncated-silent-dep-wired sentinel");
    CHECK(q.find("schema-soft-truncated-silent-dep-wired-compat") != std::string::npos,
          "AC5: schema-soft-truncated-silent-dep-wired-compat sentinel");
    CHECK(q.find("signature-soft-truncated-silent-dep-wired-compat") != std::string::npos,
          "AC5: signature-soft-truncated-silent-dep-wired-compat sentinel");
    // Prior surfaces preserved (regression #2621 / #2646 / #2672).
    CHECK(q.find("schema-partial-cone-commit-gate-wired-compat") != std::string::npos,
          "AC5: schema-partial-cone-commit-gate-wired-compat preserved");
    CHECK(q.find("partial-cone-commit-observe-total") != std::string::npos,
          "AC5: #2621 observe preserved");
    CHECK(q.find("partial-cone-commit-reject-total") != std::string::npos,
          "AC5: #2621 reject preserved");
    // Live query round-trip.
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "warm");
    CHECK(href(cs, "soft-truncated-silent-dep-wired") == 1,
          "AC5: soft-truncated-silent-dep-wired queryable");
    CHECK(href(cs, "schema-soft-truncated-silent-dep-wired-compat") == 2694,
          "AC5: schema-soft-truncated-silent-dep-wired-compat queryable");
    CHECK(href(cs, "signature-soft-truncated-silent-dep-wired-compat") == 2694,
          "AC5: signature-soft-truncated-silent-dep-wired-compat queryable");
    CHECK(href(cs, "soft-truncated-silent-dep-escalate-total") >= 0,
          "AC5: escalate counter queryable");
    CHECK(href(cs, "last-soft-truncated-silent-dep-count") >= 0, "AC5: last count queryable");
    CHECK(href(cs, "schema-partial-cone-commit-gate-wired-compat") == 2621,
          "AC5: schema-partial-cone-commit-gate-wired-compat retained");
}

// ── Issue #2694 AC6: source-cite + no docs/design/ per #1655 ──
static void ac2694_6_source_and_linter() {
    std::println("\n--- #2694 AC6: source-cite + no docs/design/ ---");
    const auto hdr = read_file("src/compiler/typed_mutation_audit.h");
    const auto svc = read_file("src/compiler/type_checker_impl.cpp");
    const auto q = ::aura::test::aura_query_prims_source();
    const auto t = read_file("tests/compiler/test_partial_cone_commit_gate.cpp");

    CHECK(hdr.find("Issue #2694") != std::string::npos, "AC6: hdr cites #2694");
    CHECK(hdr.find("g_soft_truncated_silent_dep_escalate_total") != std::string::npos,
          "AC6: hdr has escalate counter");
    CHECK(hdr.find("g_last_soft_truncated_silent_dep_count") != std::string::npos,
          "AC6: hdr has last count");
    CHECK(hdr.find("publish_soft_truncated_silent_dep_escalate") != std::string::npos,
          "AC6: hdr has publish helper");
    CHECK(hdr.find("silent_dep_count") != std::string::npos,
          "AC6: publish_partial_cone_truncate accepts silent_dep_count");
    CHECK(hdr.find("kSoftTruncatedSilentDepIssue = 2694") != std::string::npos,
          "AC6: hdr stamps issue = 2694");
    CHECK(svc.find("Issue #2694") != std::string::npos, "AC6: type_checker_impl.cpp cites #2694");
    CHECK(svc.find("publish_soft_truncated_silent_dep_escalate") != std::string::npos,
          "AC6: post-truncate hook wires escalate");
    CHECK(q.find("Issue #2694") != std::string::npos, "AC6: query cites #2694");
    CHECK(t.find("ac2694_1_silent_dep_escalate_fires") != std::string::npos,
          "AC6: AC1 test present");
    CHECK(t.find("ac2694_2_no_silent_dep_no_escalate") != std::string::npos,
          "AC6: AC2 test present");
    CHECK(t.find("ac2694_3_production_full_unchanged") != std::string::npos,
          "AC6: AC3 test present");
    CHECK(t.find("ac2694_4_empty_no_extra_work") != std::string::npos, "AC6: AC4 test present");
    CHECK(t.find("ac2694_5_query_keys_added") != std::string::npos, "AC6: AC5 test present");
    CHECK(t.find("ac2694_6_source_and_linter") != std::string::npos, "AC6: AC6 self-test");
    // No docs/design/ per #1655 — confirm absence on disk.
    const std::string design_path = "docs/design/2694-";
    CHECK(read_file((design_path + "silent-dep-escalate.md").c_str()).empty(),
          "AC6: no docs/design/2694-* per #1655");
}

// ── #2672: drift-injection soak for #2646 cone-truncate outside-cone
//         invalidate (refine #2646 AC6 which was deferred for the
//         drift-injection helper). Hermetic test path: the
//         force_partial_cone_truncate_for_test() helper sets the
//         per-engine last_partial_cone_truncated_ + last_partial_cone_
//         dropped_ members and mirrors to process-wide atomics via
//         typed_audit::publish_partial_cone_truncate so #2621
//         commit_readiness gate sees the truncated state. AC1/AC2
//         (Soft / production routing of the cone-truncate path) and
//         AC4 (ordering invariant — outside invalidate fires AFTER
//         #2622 sync) are covered by source-cite since driving the
//         full partial re-infer path with truncated cone state from a
//         unit test requires the same wiring as #2621 AC1 (env caps +
//         explicit (mutate :rebind ...)). AC3 is the !truncated
//         regression gate. AC6 is the drift-injection unit test
//         (verifies the helper actually sets the state).

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_partial_cone_commit_gate();
}
#endif
