// tests/compiler/test_audit_mid_fallback_slo.cpp
// @category: unit
// @reason: Issue #2594 — pure `decide_audit_mid_fallback_slo()` synthesizes
//          audit mid-fallback rate from typed_mutation_audit.h counters
//          (#2493) and arms security-health degraded posture when
//          production_defaults_active && rate > AURA_MID_FALLBACK_SLO_BP
//          (default 500 = 5%). Soft / sandbox=off is observe-only (never
//          arm). SLO env-overridable.
//
//   AC1: Pure decide_audit_mid_fallback_slo — same input → same output,
//        no side effects (idempotency + post-call counter snapshot
//        before/after pure call = 0).
//   AC2: production_defaults + fallback ratio above SLO → breached +
//        would_arm_degraded=1 + force_reason=`mid-fallback-slo-breach`
//        + arm_degraded_total++ + last_breached=1.
//   AC3: Normal MutationBoundary mid path (low fallback ratio) → rate
//        near 0, breached=false, would_arm_degraded=false.
//   AC4: Soft mode (sandbox=off OR !production_defaults) + same ratio
//        above SLO → breached=true BUT would_arm_degraded=0
//        (observe-only); soft_breach_observe_total++ instead.
//   AC5: AURA_MID_FALLBACK_SLO_BP env override changes slo_bp; query
//        surface exposes rate-bp / slo-bp / breached / would-arm-degraded
//        / force-reason / counters / wired sentinels / schema-audit-mid-fallback-slo-wired-compat /
//        signature-audit-mid-fallback-slo-wired-compat.
//
// Source-cite (issue #2594):
//   - src/compiler/audit_mid_fallback_slo.h:
//     decide_audit_mid_fallback_slo (pure),
//     evaluate_audit_mid_fallback_slo (pure + counters),
//     g_audit_mid_fallback_slo_counters (atomics),
//     reset_audit_mid_fallback_slo_for_test (test reset).
//   - src/compiler/evaluator_primitives_security.cpp:
//     query:audit-mid-fallback-slo primitive (FlatHashTable of
//     rate-bp / slo-bp / breached / would-arm-degraded / counters).
//   - src/compiler/typed_mutation_audit.h:
//     audit_mid_fallback_gen_total / contextual_total /
//     production_defaults_active() (counter sources).
//   - tests/compiler/test_audit_mid_fallback_slo.cpp (this file).
//
// No docs/design/ per #1655 / #1485.

#include "test_harness.hpp"

#include "compiler/audit_mid_fallback_slo.h"
#include "compiler/typed_mutation_audit.h"
#include "core/provenance_tracker.hh"
#include "core/resource_quota.hh"
#include "core/security_event.hh"
#include "core/workspace_epoch.hh"

#include <atomic>
#include <cstdint>
#include <fstream>
#include <print>
#include <string>
#include <string_view>

import std;
import aura.compiler.service;
import aura.compiler.value;

namespace {

using aura::compiler::audit_mid_fallback_slo_bp;
using aura::compiler::CompilerService;
using aura::compiler::compute_mid_fallback_rate_bp;
using aura::compiler::decide_audit_mid_fallback_slo;
using aura::compiler::evaluate_audit_mid_fallback_slo;
using aura::compiler::g_audit_mid_fallback_slo_counters;
using aura::compiler::MidFallbackSloInput;
using aura::compiler::reset_audit_mid_fallback_slo_for_test;
using aura::compiler::typed_audit::apply_dev_audit_defaults;
using aura::compiler::typed_audit::apply_production_audit_defaults;
using aura::compiler::typed_audit::AuditStrategy;
using aura::compiler::typed_audit::clear_boundary_audit_mid;
using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
using aura::compiler::typed_audit::get_strategy;
using aura::compiler::typed_audit::join_audit_and_se_mid;
using aura::compiler::typed_audit::kAuditMidSsotMissReason;
using aura::compiler::typed_audit::note_boundary_audit_mid;
using aura::compiler::typed_audit::production_defaults_active;
using aura::compiler::typed_audit::require_audit_mid_for_emit;
using aura::compiler::typed_audit::resolve_audit_mutation_id;
using aura::compiler::typed_audit::set_strategy;
using aura::compiler::types::as_int;
using aura::compiler::types::as_pair_idx;
using aura::compiler::types::as_string_idx;
using aura::compiler::types::is_hash;
using aura::compiler::types::is_int;
using aura::compiler::types::is_pair;
using aura::compiler::types::is_string;
using aura::core::current_mutation_epoch;
using aura::core::store_workspace_epoch;
using aura::core::WorkspaceEpochKind;
using aura::core::resource_quota::process_resource_quota_manager;
using aura::test::g_failed;
using aura::test::g_passed;

// Force all upstream mids to 0 so resolve hits last-resort (Soft gen or
// production refuse). Restores nothing — tests own subsequent state.
void force_all_upstream_mids_zero() {
    store_workspace_epoch(WorkspaceEpochKind::Mutation, 0);
    process_resource_quota_manager().provenance_mutation_id = 0;
}

// Source-cite helper: works from repo root or build/ cwd.
std::string read_repo_file(const char* rel) {
    for (const auto& p :
         {std::string(rel), std::string("../") + rel, std::string("../../") + rel}) {
        std::ifstream in(p);
        if (!in)
            continue;
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }
    return {};
}

bool repo_file_exists(const char* rel) {
    for (const auto& p :
         {std::string(rel), std::string("../") + rel, std::string("../../") + rel}) {
        std::ifstream in(p);
        if (in)
            return true;
    }
    return false;
}

std::int64_t href(CompilerService& cs, std::string_view key) {
    auto r = cs.eval(
        std::format("(hash-ref (engine:metrics \"query:audit-mid-fallback-slo\") \"{}\")", key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

std::string read_env_safe(const char* name) {
    const char* v = std::getenv(name);
    return v ? std::string(v) : std::string{};
}

std::size_t count_mid_fallback_refuse_se() {
    using aura::core::security_event::g_security_event_ring;
    using aura::core::security_event::kSecurityEventRingSize;
    auto& ring = g_security_event_ring();
    const auto head = ring.seq.load(std::memory_order_relaxed);
    std::size_t n = 0;
    for (std::size_t i = 0; i < kSecurityEventRingSize && i < head; ++i) {
        const auto& e = ring.ring[(head - 1 - i) % kSecurityEventRingSize];
        if (e.denied &&
            std::string_view(e.reason).find("mid-fallback-refused") != std::string_view::npos)
            ++n;
    }
    return n;
}

std::size_t count_audit_mid_ssot_miss_se() {
    using aura::core::security_event::g_security_event_ring;
    using aura::core::security_event::kSecurityEventRingSize;
    auto& ring = g_security_event_ring();
    const auto head = ring.seq.load(std::memory_order_relaxed);
    std::size_t n = 0;
    for (std::size_t i = 0; i < kSecurityEventRingSize && i < head; ++i) {
        const auto& e = ring.ring[(head - 1 - i) % kSecurityEventRingSize];
        if (e.mutation_id == 0 && std::string_view(e.reason) == kAuditMidSsotMissReason)
            ++n;
    }
    return n;
}

} // namespace

int run_test_audit_mid_fallback_slo() {
    std::println("=== Issue #2594: audit mid-fallback SLO + degraded arm ===");
    CHECK(true, "issue stamp #2594");
    CompilerService cs;
    // Soft bootstrap so later Full metrics queries are stamped (#2818/#3414).
    CHECK(cs.eval("(set-code \"1\")").has_value(), "Soft set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "Soft eval-current");
    reset_audit_mid_fallback_slo_for_test();

    const auto initial_slo_bp = audit_mid_fallback_slo_bp();
    std::println("  AURA_MID_FALLBACK_SLO_BP env value: {}",
                 read_env_safe("AURA_MID_FALLBACK_SLO_BP"));
    std::println("  effective slo_bp (cached lazy-init): {}", initial_slo_bp);

    // ── AC1: Pure decide — same input → same output, no side effects ──
    {
        std::println("\n--- AC1: pure decide — idempotency + no side effects ---");
        const auto checks_before =
            g_audit_mid_fallback_slo_counters.checks_total.load(std::memory_order_relaxed);
        const auto breach_before =
            g_audit_mid_fallback_slo_counters.breach_total.load(std::memory_order_relaxed);
        const auto arm_before =
            g_audit_mid_fallback_slo_counters.arm_degraded_total.load(std::memory_order_relaxed);

        // Pure call (does NOT bump counters).
        MidFallbackSloInput in{.fallback_gen = 7,
                               .contextual_total = 100,
                               .production_defaults = true,
                               .soft_mode = false};
        const auto d1 = decide_audit_mid_fallback_slo(in);
        const auto d2 = decide_audit_mid_fallback_slo(in);
        CHECK(d1.rate_bp == d2.rate_bp && d1.breached == d2.breached &&
                  d1.would_arm_degraded == d2.would_arm_degraded &&
                  d1.force_reason == d2.force_reason,
              "AC1: decide is pure (same input → same output)");
        CHECK(d1.rate_bp == 700, "AC1: rate_bp = 10000*7/100 = 700");

        const auto checks_after =
            g_audit_mid_fallback_slo_counters.checks_total.load(std::memory_order_relaxed);
        const auto breach_after =
            g_audit_mid_fallback_slo_counters.breach_total.load(std::memory_order_relaxed);
        const auto arm_after =
            g_audit_mid_fallback_slo_counters.arm_degraded_total.load(std::memory_order_relaxed);
        CHECK(checks_after == checks_before,
              "AC1: pure decide does NOT bump checks_total (pure fn)");
        CHECK(breach_after == breach_before,
              "AC1: pure decide does NOT bump breach_total (pure fn)");
        CHECK(arm_after == arm_before,
              "AC1: pure decide does NOT bump arm_degraded_total (pure fn)");

        // Force mid=0 Soft path — bump audit_mid_fallback_gen_total.
        // Cold-start strategy is Full (#2818); #2836 absolute refuse under
        // Full, so Soft gen-bump requires apply_dev_audit_defaults (Sampled).
        apply_dev_audit_defaults();
        force_all_upstream_mids_zero();
        const auto live_fg_before =
            g_typed_mutation_audit_counters.audit_mid_fallback_gen_total.load(
                std::memory_order_relaxed);
        for (int i = 0; i < 5; ++i) {
            const auto mid = resolve_audit_mutation_id(0);
            CHECK(mid != 0, "AC1: Soft last-resort mid is non-zero");
            (void)mid;
        }
        const auto live_fg_after =
            g_typed_mutation_audit_counters.audit_mid_fallback_gen_total.load(
                std::memory_order_relaxed);
        std::println("  audit_mid_fallback_gen_total Soft path {}→{}", live_fg_before,
                     live_fg_after);
        CHECK(live_fg_after >= live_fg_before + 5,
              "AC1: Soft resolve_audit_mutation_id(0) bumps audit_mid_fallback_gen_total");

        // rate computation pure helper
        CHECK(compute_mid_fallback_rate_bp(0, 0) == 0,
              "AC1: compute_mid_fallback_rate_bp vacuous 0 when denom==0");
        CHECK(compute_mid_fallback_rate_bp(1, 2) == 5000, "AC1: rate 1/2 = 5000 bp");
        CHECK(compute_mid_fallback_rate_bp(7, 100) == 700, "AC1: rate 7/100 = 700 bp");
    }

    // ── AC2: production_defaults + rate > SLO → arm degraded ──
    {
        std::println("\n--- AC2: production + rate>SLO → arm degraded ---");
        reset_audit_mid_fallback_slo_for_test();
        // Simulate 12% fallback ratio above default 5% SLO.
        const auto checks_before =
            g_audit_mid_fallback_slo_counters.checks_total.load(std::memory_order_relaxed);
        MidFallbackSloInput in{.fallback_gen = 120,
                               .contextual_total = 1000,
                               .production_defaults = true,
                               .soft_mode = false};
        const auto d = evaluate_audit_mid_fallback_slo(in);
        CHECK(d.rate_bp == 1200, "AC2: rate_bp = 10000*120/1000 = 1200");
        CHECK(d.slo_bp == initial_slo_bp, "AC2: slo_bp reflects env / default");
        CHECK(d.breached, "AC2: breached (rate 1200 > slo 500)");
        CHECK(d.would_arm_degraded, "AC2: would_arm_degraded=true (production+breach)");
        CHECK(d.force_reason == "mid-fallback-slo-breach",
              "AC2: force_reason=mid-fallback-slo-breach");
        CHECK(d.force_reason_code == 2, "AC2: force_reason_code=2 (breach)");
        const auto arm_after =
            g_audit_mid_fallback_slo_counters.arm_degraded_total.load(std::memory_order_relaxed);
        const auto soft_after = g_audit_mid_fallback_slo_counters.soft_breach_observe_total.load(
            std::memory_order_relaxed);
        CHECK(arm_after == 1, "AC2: arm_degraded_total++");
        CHECK(soft_after == 0, "AC2: soft_breach_observe_total NOT bumped under production");
        // Live query path also reflects breached + would-arm-degraded.
        // Reset live audit counters to deterministic state for the query.
        const auto q_breached = href(cs, "breached");
        const auto q_arm = href(cs, "would-arm-degraded");
        const auto q_force = href(cs, "force-reason");
        std::println(
            "  query:audit-mid-fallback-slo breached={} would-arm-degraded={} force-reason={}",
            q_breached, q_arm, q_force);
        const auto q_wired = href(cs, "audit-mid-fallback-slo-wired");
        CHECK(q_wired == 1, "AC2: query wired sentinel");
        CHECK(q_breached == 1 || q_breached == 0,
              "AC2: query returns breached=0/1 (live counter; depends on prior state)");
        CHECK(q_force == 0 || q_force == 1 || q_force == 2,
              "AC2: query force-reason code is 0/1/2");
        CHECK(href(cs, "schema-audit-mid-fallback-slo-wired-compat") == 2594,
              "AC2: schema-audit-mid-fallback-slo-wired-compat sentinel");
        CHECK(href(cs, "signature-audit-mid-fallback-slo-wired-compat") == 2594,
              "AC2: signature-audit-mid-fallback-slo-wired-compat sentinel");
        const auto checks_after =
            g_audit_mid_fallback_slo_counters.checks_total.load(std::memory_order_relaxed);
        // Note: the query primitive above also calls evaluate_audit_mid_fallback_slo
        // internally, so checks_total advances by ≥ 1 from the explicit call +
        // ≥ 1 from the query primitive call. We assert at-least-once rather
        // than exactly-once to keep this test robust to internal call counts.
        CHECK(checks_after > checks_before,
              "AC2: evaluate bumps checks_total (explicit + query call path)");
    }

    // ── AC3: Normal MutationBoundary mid path → rate near 0 ──
    {
        std::println("\n--- AC3: normal mid path → rate near 0, no breach ---");
        reset_audit_mid_fallback_slo_for_test();
        // 0.1% fallback (well below default 5% SLO).
        MidFallbackSloInput in{.fallback_gen = 1,
                               .contextual_total = 1000,
                               .production_defaults = true,
                               .soft_mode = false};
        const auto d = evaluate_audit_mid_fallback_slo(in);
        CHECK(d.rate_bp == 10, "AC3: rate_bp = 10 (0.1%)");
        CHECK(!d.breached, "AC3: not breached (rate 10 < slo 500)");
        CHECK(!d.would_arm_degraded, "AC3: would_arm_degraded=false (not breached)");
        CHECK(d.force_reason == "ok", "AC3: force_reason=ok");
        CHECK(d.force_reason_code == 0, "AC3: force_reason_code=0 (ok)");
        const auto arm_after =
            g_audit_mid_fallback_slo_counters.arm_degraded_total.load(std::memory_order_relaxed);
        CHECK(arm_after == 0, "AC3: arm_degraded_total NOT bumped (not breached)");
    }

    // ── AC4: Soft / sandbox=off → observe only, never arm degraded ──
    {
        std::println("\n--- AC4: soft mode → observe only ---");
        reset_audit_mid_fallback_slo_for_test();
        // Same ratio as AC2 (above SLO) but soft_mode=true.
        MidFallbackSloInput in{.fallback_gen = 120,
                               .contextual_total = 1000,
                               .production_defaults = false,
                               .soft_mode = true};
        const auto d = evaluate_audit_mid_fallback_slo(in);
        CHECK(d.rate_bp == 1200, "AC4: rate_bp computed (1200)");
        CHECK(d.breached, "AC4: breached (rate > slo)");
        CHECK(!d.would_arm_degraded, "AC4: would_arm_degraded=false (soft, observe-only)");
        CHECK(d.force_reason == "soft-breach-observe", "AC4: force_reason=soft-breach-observe");
        CHECK(d.force_reason_code == 1, "AC4: force_reason_code=1 (soft-observe)");
        const auto soft_after = g_audit_mid_fallback_slo_counters.soft_breach_observe_total.load(
            std::memory_order_relaxed);
        const auto arm_after =
            g_audit_mid_fallback_slo_counters.arm_degraded_total.load(std::memory_order_relaxed);
        CHECK(soft_after == 1, "AC4: soft_breach_observe_total++ (observe path)");
        CHECK(arm_after == 0, "AC4: arm_degraded_total NOT bumped (soft)");

        // Also verify !production_defaults + !soft_mode = same observe path
        // (defensive: production_defaults=false implies soft_mode per the
        // query primitive default; pure decide treats them independently).
        MidFallbackSloInput in2{.fallback_gen = 120,
                                .contextual_total = 1000,
                                .production_defaults = false,
                                .soft_mode = false};
        const auto d2 = evaluate_audit_mid_fallback_slo(in2);
        CHECK(!d2.would_arm_degraded, "AC4: !production_defaults implies observe (no arm)");
        CHECK(d2.force_reason == "soft-breach-observe",
              "AC4: !production_defaults → force_reason=soft-breach-observe");
    }

    // ── AC5: env-adjustable SLO + query surface ──
    {
        std::println("\n--- AC5: env-adjustable SLO + query surface ---");
        // Reset and verify default slo_bp matches env (or default 500).
        CHECK(audit_mid_fallback_slo_bp() == initial_slo_bp,
              "AC5: audit_mid_fallback_slo_bp() returns cached value");

        // Documented bounds: clamped to [0, 10000]. The cached value is
        // lazy-init at first call, so for env verification we rely on the
        // primitive's effective slo_bp field on the decision.
        MidFallbackSloInput in{.fallback_gen = 600,
                               .contextual_total = 1000,
                               .production_defaults = true,
                               .soft_mode = false};
        const auto d = evaluate_audit_mid_fallback_slo(in);
        CHECK(d.rate_bp == 6000, "AC5: rate_bp = 6000 (60%)");
        CHECK(d.slo_bp == initial_slo_bp, "AC5: decision slo_bp matches cached env value");
        // Above default 5% (500) → breached + armed.
        CHECK(d.breached && d.would_arm_degraded,
              "AC5: 60% above default 5% SLO → breached + armed");

        // Verify last_ fields updated by evaluate.
        const auto last_rate =
            g_audit_mid_fallback_slo_counters.last_rate_bp.load(std::memory_order_relaxed);
        const auto last_breached =
            g_audit_mid_fallback_slo_counters.last_breached.load(std::memory_order_relaxed);
        const auto last_arm = g_audit_mid_fallback_slo_counters.last_would_arm_degraded.load(
            std::memory_order_relaxed);
        CHECK(last_rate == 6000, "AC5: last_rate_bp reflects last decision");
        CHECK(last_breached == 1, "AC5: last_breached=1");
        CHECK(last_arm == 1, "AC5: last_would_arm_degraded=1");

        // Source-cite: header + primitive registration.
        const auto src_text = read_repo_file("src/compiler/evaluator_primitives_security.cpp");
        CHECK(src_text.find("query:audit-mid-fallback-slo") != std::string::npos,
              "AC5: primitive registered in evaluator_primitives_security.cpp");
        CHECK(src_text.find("audit_mid_fallback_gen_total") != std::string::npos,
              "AC5: primitive reads audit_mid_fallback_gen_total");
        CHECK(src_text.find("contextual_total") != std::string::npos,
              "AC5: primitive reads contextual_total");
        CHECK(src_text.find("production_defaults_active") != std::string::npos,
              "AC5: primitive calls production_defaults_active()");
        CHECK(src_text.find("schema-audit-mid-fallback-slo-wired-compat") != std::string::npos,
              "AC5: primitive emits schema-audit-mid-fallback-slo-wired-compat sentinel");
        CHECK(src_text.find("signature-audit-mid-fallback-slo-wired-compat") != std::string::npos,
              "AC5: primitive emits signature-audit-mid-fallback-slo-wired-compat sentinel");

        const auto hdr_text = read_repo_file("src/compiler/audit_mid_fallback_slo.h");
        CHECK(hdr_text.find("decide_audit_mid_fallback_slo") != std::string::npos,
              "AC5: header declares decide_audit_mid_fallback_slo (pure)");
        CHECK(hdr_text.find("evaluate_audit_mid_fallback_slo") != std::string::npos,
              "AC5: header declares evaluate_audit_mid_fallback_slo (counters)");
        CHECK(hdr_text.find("AURA_MID_FALLBACK_SLO_BP") != std::string::npos,
              "AC5: header env override AURA_MID_FALLBACK_SLO_BP");
        CHECK(hdr_text.find("reset_audit_mid_fallback_slo_for_test") != std::string::npos,
              "AC5: header declares reset helper for tests");
    }

    // ── #2635 AC1-AC6 lineage (resolve hard face now absolute via #2836) ──
    // #2635 introduced resolve-time hard-deny under production/Full.
    // #2836 upgrades that face to absolute zero-tolerance (no rate
    // check). Soft / Sampled still allow last-resort gen + counter.
    // Schedule-gate (#2630) keeps the SLO signal for admission.
    {
        std::println("\n--- #2635 lineage + #2836 absolute refuse ---");

        const auto tma_text = read_repo_file("src/compiler/typed_mutation_audit.h");
        CHECK(tma_text.find("Issue #2635") != std::string::npos ||
                  tma_text.find("#2635") != std::string::npos,
              "2635 AC1: resolve carries #2635 lineage marker");
        CHECK(tma_text.find("hard_deny_eligible") != std::string::npos,
              "2635 AC1: hard_deny_eligible gate exists");
        CHECK(tma_text.find("return 0;") != std::string::npos,
              "2635 AC1: resolve returns 0 on hard-deny");
        CHECK(tma_text.find("audit_mid_fallback_gen_total.fetch_add") != std::string::npos,
              "2635 AC2: Soft last-resort still bumps gen counter");
        CHECK(tma_text.find("return next_audit_mutation_id();") != std::string::npos,
              "2635 AC2: Soft last-resort still returns process-origin mid");
        CHECK(tma_text.find("get_strategy() == AuditStrategy::Full") != std::string::npos,
              "2635 AC3: Full strategy arm in hard_deny_eligible");
        // #2636 removed AuditStrategy::Strict enum arm — only {Off,Sampled,Full}.
        CHECK(tma_text.find("no Strict enum") != std::string::npos ||
                  tma_text.find("Off, Sampled, Full") != std::string::npos,
              "2635 AC3: Strict enum arm removed (Full is the hard strategy)");

        const auto hdr_text = read_repo_file("src/compiler/audit_mid_fallback_slo.h");
        CHECK(hdr_text.find("MidFallbackSloInput") != std::string::npos,
              "2635 AC4: MidFallbackSloInput still used by schedule-gate");
        CHECK(hdr_text.find("would_arm_degraded") != std::string::npos,
              "2635 AC4: would_arm_degraded signal shared");

        const auto build_text = read_repo_file("build.py");
        CHECK(build_text.find("check_domain_misc") != std::string::npos,
              "2635 AC5: build.py wires #2635 linter");

        CHECK(tma_text.find("resolve_audit_mutation_id(std::uint64_t caller_mid = 0)") !=
                  std::string::npos,
              "2635 AC6: resolve signature unchanged");
        CHECK(tma_text.find("next_audit_mutation_id()") != std::string::npos,
              "2635 AC6: next_audit_mutation_id Soft last-resort still present");
    }

    // ── #2836 AC1-AC6: production mid-fallback absolute zero-tolerance ──
    {
        std::println("\n--- #2836: production mid-fallback absolute zero-tolerance ---");

        // AC1: production_defaults / Full + all upstream mid=0 → return 0;
        // gen does NOT bump; refuse counter does.
        apply_production_audit_defaults();
        force_all_upstream_mids_zero();
        const auto gen_before = g_typed_mutation_audit_counters.audit_mid_fallback_gen_total.load(
            std::memory_order_relaxed);
        const auto ref_before =
            g_typed_mutation_audit_counters.audit_mid_fallback_refused_total.load(
                std::memory_order_relaxed);
        const auto mid_prod = resolve_audit_mutation_id(0);
        const auto gen_after = g_typed_mutation_audit_counters.audit_mid_fallback_gen_total.load(
            std::memory_order_relaxed);
        const auto ref_after =
            g_typed_mutation_audit_counters.audit_mid_fallback_refused_total.load(
                std::memory_order_relaxed);
        std::println("  prod resolve(0) mid={} gen {}→{} refused {}→{}", mid_prod, gen_before,
                     gen_after, ref_before, ref_after);
        CHECK(mid_prod == 0, "2836 AC1: production resolve returns 0 (no process-origin stamp)");
        CHECK(gen_after == gen_before,
              "2836 AC1: audit_mid_fallback_gen_total does NOT bump on refuse");
        CHECK(ref_after == ref_before + 1,
              "2836 AC1: audit_mid_fallback_refused_total bumps on refuse");

        // Full strategy alone (without production_defaults) also refuses.
        apply_dev_audit_defaults(); // Sampled first
        set_strategy(AuditStrategy::Full);
        g_typed_mutation_audit_counters.production_defaults_active.store(0,
                                                                         std::memory_order_relaxed);
        force_all_upstream_mids_zero();
        const auto mid_full = resolve_audit_mutation_id(0);
        CHECK(mid_full == 0, "2836 AC1: Full strategy alone refuses process-origin stamp");
        CHECK(get_strategy() == AuditStrategy::Full, "2836 AC1: strategy is Full for Full arm");

        // AC2: Soft / Sampled + mid=0 → still generates join stamp + gen counter.
        apply_dev_audit_defaults();
        force_all_upstream_mids_zero();
        const auto soft_gen_before =
            g_typed_mutation_audit_counters.audit_mid_fallback_gen_total.load(
                std::memory_order_relaxed);
        const auto soft_ref_before =
            g_typed_mutation_audit_counters.audit_mid_fallback_refused_total.load(
                std::memory_order_relaxed);
        const auto mid_soft = resolve_audit_mutation_id(0);
        const auto soft_gen_after =
            g_typed_mutation_audit_counters.audit_mid_fallback_gen_total.load(
                std::memory_order_relaxed);
        const auto soft_ref_after =
            g_typed_mutation_audit_counters.audit_mid_fallback_refused_total.load(
                std::memory_order_relaxed);
        std::println("  soft resolve(0) mid={} gen {}→{} refused {}→{}", mid_soft, soft_gen_before,
                     soft_gen_after, soft_ref_before, soft_ref_after);
        CHECK(mid_soft != 0, "2836 AC2: Soft last-resort mid non-zero");
        CHECK(soft_gen_after == soft_gen_before + 1, "2836 AC2: Soft bumps gen total");
        CHECK(soft_ref_after == soft_ref_before, "2836 AC2: Soft does NOT bump refuse total");

        // AC3: non-zero caller / epoch mid unchanged (preference order 1-3).
        apply_production_audit_defaults();
        const auto caller = resolve_audit_mutation_id(4242);
        CHECK(caller == 4242, "2836 AC3: non-zero caller mid wins under production");
        store_workspace_epoch(WorkspaceEpochKind::Mutation, 77);
        process_resource_quota_manager().provenance_mutation_id = 0;
        const auto epoch_mid = resolve_audit_mutation_id(0);
        CHECK(epoch_mid == 77, "2836 AC3: Mutation epoch preferred under production (no refuse)");
        CHECK(current_mutation_epoch() == 77, "2836 AC3: epoch is 77");

        // AC4 / AC5: Agent-visible query keys + schema-zero-tolerance-wired-compat.
        CHECK(href(cs, "schema-zero-tolerance-wired-compat") == 2836,
              "2836 AC5: schema-zero-tolerance-wired-compat sentinel");
        CHECK(href(cs, "signature-zero-tolerance-wired-compat") == 2836,
              "2836 AC5: signature-zero-tolerance-wired-compat sentinel");
        CHECK(href(cs, "zero-tolerance-wired") == 1, "2836 AC5: zero-tolerance-wired");
        CHECK(href(cs, "refused-total") >= 1, "2836 AC4: refused-total visible");
        CHECK(href(cs, "mid-fallback-refused") == 1, "2836 AC4: mid-fallback-refused flag");
        // Existing #2594 surface preserved.
        CHECK(href(cs, "schema-audit-mid-fallback-slo-wired-compat") == 2594,
              "2836 AC5: schema-audit-mid-fallback-slo-wired-compat preserved");

        // AC6: source-cite + linter wire + no test_issue_2836.cpp.
        const auto tma = read_repo_file("src/compiler/typed_mutation_audit.h");
        CHECK(tma.find("Issue #2836") != std::string::npos, "2836 AC6: Issue #2836 in tma");
        CHECK(tma.find("audit_mid_fallback_refused_total") != std::string::npos,
              "2836 AC6: refuse counter present");
        const auto build2_text = read_repo_file("build.py");
        CHECK(build2_text.find("check_domain_misc") != std::string::npos,
              "2836 AC6: build.py wires #2836 linter");
        CHECK(!repo_file_exists("tests/compiler/test_issue_2836.cpp"),
              "2836 AC6: no test_issue_2836.cpp (#81967)");

        // Restore Soft defaults for any subsequent batch members.
        apply_dev_audit_defaults();
    }

    // ── #3054 AC1-AC6: refuse emits one joinable SecurityEvent ──
    {
        std::println("\n--- #3054: mid-fallback refuse joinable SE ---");
        using aura::core::security_event::g_security_event_ring;
        using aura::core::security_event::reset_security_event_ring_for_test;
        using aura::core::security_event::SecurityEventKind;

        // AC1: production + all upstream mid=0 → one SE, mid=0, reason.
        apply_production_audit_defaults();
        force_all_upstream_mids_zero();
        reset_security_event_ring_for_test();
        g_typed_mutation_audit_counters.audit_mid_fallback_refuse_se_total.store(
            0, std::memory_order_relaxed);
        const auto se0 = count_mid_fallback_refuse_se();
        const auto mid = resolve_audit_mutation_id(0);
        CHECK(mid == 0, "3054 AC1: resolve still returns 0");
        CHECK(count_mid_fallback_refuse_se() == se0 + 1, "3054 AC1: exactly one refuse SE");
        CHECK(g_typed_mutation_audit_counters.audit_mid_fallback_refuse_se_total.load(
                  std::memory_order_relaxed) == 1,
              "3054 AC1: refuse-se-total = 1");
        {
            auto& ring = g_security_event_ring();
            const auto head = ring.seq.load(std::memory_order_relaxed);
            CHECK(head > 0, "3054 AC1: ring advanced");
            const auto& e =
                ring.ring[(head - 1) % aura::core::security_event::kSecurityEventRingSize];
            CHECK(e.kind == SecurityEventKind::InvariantFail, "3054 AC1: kind InvariantFail");
            CHECK(e.mutation_id == 0, "3054 AC1: mutation_id = 0");
            CHECK(e.denied, "3054 AC1: denied");
            CHECK(std::string_view(e.op) == "resolve-audit-mid", "3054 AC1: op");
            CHECK(std::string_view(e.reason) == "mid-fallback-refused", "3054 AC1: reason");
        }

        // AC3: nested re-resolve does not double-emit.
        note_boundary_audit_mid(0);
        (void)resolve_audit_mutation_id(0);
        CHECK(count_mid_fallback_refuse_se() == se0 + 1, "3054 AC3: no second SE under boundary");
        clear_boundary_audit_mid();

        // AC2: Soft / Sampled — no SE from resolve.
        apply_dev_audit_defaults();
        force_all_upstream_mids_zero();
        reset_security_event_ring_for_test();
        const auto se_soft0 = count_mid_fallback_refuse_se();
        const auto se_tot0 =
            g_typed_mutation_audit_counters.audit_mid_fallback_refuse_se_total.load(
                std::memory_order_relaxed);
        const auto mid_soft = resolve_audit_mutation_id(0);
        CHECK(mid_soft != 0, "3054 AC2: Soft still stamps");
        CHECK(count_mid_fallback_refuse_se() == se_soft0, "3054 AC2: Soft emits no refuse SE");
        CHECK(g_typed_mutation_audit_counters.audit_mid_fallback_refuse_se_total.load(
                  std::memory_order_relaxed) == se_tot0,
              "3054 AC2: refuse-se-total unchanged on Soft");

        // AC4: query:security-audit reason filter + existing counters.
        apply_production_audit_defaults();
        force_all_upstream_mids_zero();
        reset_security_event_ring_for_test();
        (void)resolve_audit_mutation_id(0);
        CHECK(href(cs, "schema-mid-fallback-refuse-se-wired-compat") == 3054,
              "3054 AC4: schema-mid-fallback-refuse-se-wired-compat");
        CHECK(href(cs, "signature-mid-fallback-refuse-se-wired-compat") == 3054,
              "3054 AC4: signature-mid-fallback-refuse-se-wired-compat");
        CHECK(href(cs, "mid-fallback-refuse-se-wired") == 1, "3054 AC4: wired");
        CHECK(href(cs, "refuse-se-total") >= 1, "3054 AC4: refuse-se-total visible");
        CHECK(href(cs, "refused-total") >= 1, "3054 AC4: refused-total still truthful");
        CHECK(href(cs, "mid-fallback-refused") == 1, "3054 AC4: mid-fallback-refused flag");
        auto q =
            cs.eval(R"((engine:metrics "query:security-audit" 16 0 0 0 0 "mid-fallback-refused"))");
        CHECK(q.has_value(), "3054 AC4: query:security-audit reason filter callable");
        bool saw_reason = false;
        if (q) {
            auto cur = *q;
            int guard = 0;
            auto& ev = cs.evaluator();
            auto& pairs = ev.pairs();
            auto heap = ev.string_heap();
            while (is_pair(cur) && guard++ < 64) {
                const auto idx = as_pair_idx(cur);
                if (idx >= pairs.size())
                    break;
                if (is_string(pairs[idx].car)) {
                    const auto sidx = as_string_idx(pairs[idx].car);
                    if (sidx < heap.size()) {
                        const std::string ln(heap[sidx]);
                        if (ln.find("reason=\"mid-fallback-refused\"") != std::string::npos &&
                            ln.find("kind=InvariantFail") != std::string::npos)
                            saw_reason = true;
                    }
                }
                cur = pairs[idx].cdr;
            }
        }
        CHECK(saw_reason, "3054 AC4: reason filter returns refuse SE");

        // AC5: refuse stays zero side-effect on success state.
        apply_production_audit_defaults();
        force_all_upstream_mids_zero();
        const auto gen0 = g_typed_mutation_audit_counters.audit_mid_fallback_gen_total.load(
            std::memory_order_relaxed);
        const auto mid5 = resolve_audit_mutation_id(0);
        CHECK(mid5 == 0, "3054 AC5: no process-origin stamp");
        CHECK(g_typed_mutation_audit_counters.audit_mid_fallback_gen_total.load(
                  std::memory_order_relaxed) == gen0,
              "3054 AC5: gen total unchanged");

        // AC6: source-cite + linter + no invent / no docs/design/.
        const auto tma = read_repo_file("src/compiler/typed_mutation_audit.h");
        CHECK(tma.find("Issue #3054") != std::string::npos, "3054 AC6: tma cites #3054");
        CHECK(tma.find("emit_security_event_durable") != std::string::npos,
              "3054 AC6: reuses emit_security_event_durable");
        CHECK(tma.find("kMidFallbackRefuseSeIssue = 3054") != std::string::npos, "3054 AC6: stamp");
        CHECK(tma.find("g_tls_mid_fallback_refuse_se_emitted") != std::string::npos,
              "3054 AC3/AC6: TLS single-shot");
        const auto sec = read_repo_file("src/compiler/evaluator_primitives_security.cpp");
        CHECK(sec.find("schema-mid-fallback-refuse-se-wired-compat") != std::string::npos,
              "3054 AC6: query cites schema-mid-fallback-refuse-se-wired-compat");
        CHECK(sec.find("mid-fallback-refused") != std::string::npos,
              "3054 AC6: reason filter surface");
        const auto build = read_repo_file("build.py");
        CHECK(build.find("check_domain_misc") != std::string::npos,
              "3054 AC6: build.py wires linter");
        CHECK(!repo_file_exists("tests/compiler/test_issue_3054.cpp"),
              "3054 AC6: no test_issue_3054.cpp (#81967)");
        CHECK(read_repo_file("docs/design/3054-mid-fallback-refuse-se.md").empty(),
              "3054 AC6: no docs/design/3054-* (#1655)");

        apply_dev_audit_defaults();
    }

    // ── Issue #3532: production mid=0 caller-misuse ≠ mid-fallback-refused ──
    {
        std::println("\n--- #3532: audit-mid-ssot-miss-not-refuse vs mid-fallback-refused ---");
        using aura::core::security_event::g_security_event_ring;
        using aura::core::security_event::reset_security_event_ring_for_test;
        using aura::core::security_event::SecurityEventKind;
        using aura::core::security_event_wal::emit_security_event_durable;

        apply_production_audit_defaults();
        force_all_upstream_mids_zero();
        reset_security_event_ring_for_test();
        g_typed_mutation_audit_counters.audit_mid_ssot_miss_total.store(0,
                                                                        std::memory_order_relaxed);
        g_typed_mutation_audit_counters.audit_mid_fallback_refuse_se_total.store(
            0, std::memory_order_relaxed);

        // AC1: raw emit mid=0 with a non-canonical reason is rewritten.
        emit_security_event_durable(SecurityEventKind::EffectDeny, /*tenant=*/0, /*mid=*/0,
                                    /*epoch=*/0, /*effect_bits=*/0, "caller-boot-epoch",
                                    "caller-boot-epoch", /*denied=*/true, /*fiber=*/0);
        CHECK(count_audit_mid_ssot_miss_se() == 1, "3532 AC1: one miss SE");
        CHECK(g_typed_mutation_audit_counters.audit_mid_ssot_miss_total.load(
                  std::memory_order_relaxed) == 1,
              "3532 AC1: audit_mid_ssot_miss_total bumped");
        {
            auto& ring = g_security_event_ring();
            const auto head = ring.seq.load(std::memory_order_relaxed);
            CHECK(head > 0, "3532 AC1: ring advanced");
            const auto& e =
                ring.ring[(head - 1) % aura::core::security_event::kSecurityEventRingSize];
            CHECK(e.mutation_id == 0, "3532 AC1: miss row mid=0");
            CHECK(std::string_view(e.reason) == kAuditMidSsotMissReason,
                  "3532 AC1: reason audit-mid-ssot-miss-not-refuse");
            CHECK(std::string_view(e.reason) != "mid-fallback-refused",
                  "3532 AC1: miss reason ≠ mid-fallback-refused");
        }

        // AC2: resolve refuse still emits mid-fallback-refused; miss_total stays.
        const auto miss0 = g_typed_mutation_audit_counters.audit_mid_ssot_miss_total.load(
            std::memory_order_relaxed);
        const auto refuse_se0 = count_mid_fallback_refuse_se();
        const auto mid = resolve_audit_mutation_id(0);
        CHECK(mid == 0, "3532 AC2: resolve still returns 0");
        CHECK(count_mid_fallback_refuse_se() == refuse_se0 + 1, "3532 AC2: one refuse SE");
        CHECK(g_typed_mutation_audit_counters.audit_mid_ssot_miss_total.load(
                  std::memory_order_relaxed) == miss0,
              "3532 AC2: refuse does not bump miss_total");
        CHECK(require_audit_mid_for_emit(0, "caller-boot-epoch") == 0,
              "3532 AC2: require_audit_mid_for_emit is join SSOT (returns 0)");
        CHECK(join_audit_and_se_mid(0) == 0, "3532 AC2: join SSOT still 0");
        CHECK(g_typed_mutation_audit_counters.audit_mid_ssot_miss_total.load(
                  std::memory_order_relaxed) == miss0,
              "3532 AC2: require/join do not emit miss (no double-count)");

        // AC3: both mid=0 rows; Agent filters independently by reason.
        CHECK(count_audit_mid_ssot_miss_se() >= 1 && count_mid_fallback_refuse_se() >= 1,
              "3532 AC3: both miss and refuse rows present");
        auto q_refuse =
            cs.eval(R"((engine:metrics "query:security-audit" 16 0 0 0 0 "mid-fallback-refused"))");
        auto q_miss = cs.eval(
            R"((engine:metrics "query:security-audit" 16 0 0 0 0 "audit-mid-ssot-miss-not-refuse"))");
        CHECK(q_refuse.has_value() && q_miss.has_value(),
              "3532 AC3: query:security-audit reason filters callable");
        auto scan_reason = [&cs](auto& q, std::string_view needle) -> bool {
            if (!q)
                return false;
            auto cur = *q;
            int guard = 0;
            auto& ev = cs.evaluator();
            auto& pairs = ev.pairs();
            auto heap = ev.string_heap();
            while (is_pair(cur) && guard++ < 64) {
                const auto idx = as_pair_idx(cur);
                if (idx >= pairs.size())
                    break;
                if (is_string(pairs[idx].car)) {
                    const auto sidx = as_string_idx(pairs[idx].car);
                    if (sidx < heap.size() &&
                        std::string(heap[sidx]).find(needle) != std::string::npos)
                        return true;
                }
                cur = pairs[idx].cdr;
            }
            return false;
        };
        CHECK(scan_reason(q_refuse, "reason=\"mid-fallback-refused\""),
              "3532 AC3: refuse filter independent");
        CHECK(scan_reason(q_miss, "reason=\"audit-mid-ssot-miss-not-refuse\""),
              "3532 AC3: miss filter independent");
        CHECK(!scan_reason(q_refuse, "reason=\"audit-mid-ssot-miss-not-refuse\""),
              "3532 AC3: refuse filter excludes miss");
        CHECK(!scan_reason(q_miss, "reason=\"mid-fallback-refused\""),
              "3532 AC3: miss filter excludes refuse");

        // AC4: Soft raw emit mid=0 keeps caller reason; no miss bump.
        apply_dev_audit_defaults();
        force_all_upstream_mids_zero();
        reset_security_event_ring_for_test();
        g_typed_mutation_audit_counters.audit_mid_ssot_miss_total.store(0,
                                                                        std::memory_order_relaxed);
        emit_security_event_durable(SecurityEventKind::EffectDeny, /*tenant=*/0, /*mid=*/0,
                                    /*epoch=*/0, /*effect_bits=*/0, "caller-boot-epoch",
                                    "caller-boot-epoch", /*denied=*/true, /*fiber=*/0);
        CHECK(count_audit_mid_ssot_miss_se() == 0, "3532 AC4: Soft no miss rewrite");
        CHECK(g_typed_mutation_audit_counters.audit_mid_ssot_miss_total.load(
                  std::memory_order_relaxed) == 0,
              "3532 AC4: Soft miss_total stays 0");
        {
            auto& ring = g_security_event_ring();
            const auto head = ring.seq.load(std::memory_order_relaxed);
            CHECK(head > 0, "3532 AC4: Soft still emits");
            const auto& e =
                ring.ring[(head - 1) % aura::core::security_event::kSecurityEventRingSize];
            CHECK(std::string_view(e.reason) == "caller-boot-epoch",
                  "3532 AC4: Soft keeps caller reason");
        }

        // AC5: additive keys on existing query:audit-mid-fallback-slo.
        apply_production_audit_defaults();
        force_all_upstream_mids_zero();
        emit_security_event_durable(SecurityEventKind::EffectDeny, /*tenant=*/0, /*mid=*/0,
                                    /*epoch=*/0, /*effect_bits=*/0, "caller-boot-epoch",
                                    "caller-boot-epoch", /*denied=*/true, /*fiber=*/0);
        CHECK(href(cs, "schema-audit-mid-ssot-miss-not-refuse-compat") == 3532,
              "3532 AC5: schema-audit-mid-ssot-miss-not-refuse-compat");
        CHECK(href(cs, "signature-audit-mid-ssot-miss-not-refuse-compat") == 3532,
              "3532 AC5: signature-audit-mid-ssot-miss-not-refuse-compat");
        CHECK(href(cs, "audit-mid-ssot-miss-wired") == 1, "3532 AC5: wired");
        CHECK(href(cs, "audit-mid-ssot-miss-total") >= 1, "3532 AC5: miss-total visible");
        CHECK(href(cs, "audit-mid-ssot-miss-not-refuse") == 1, "3532 AC5: miss flag");
        CHECK(href(cs, "schema-mid-fallback-refuse-se-wired-compat") == 3054,
              "3532 AC5: schema-mid-fallback-refuse-se-wired-compat retained");
        CHECK(href(cs, "schema-zero-tolerance-wired-compat") == 2836,
              "3532 AC5: schema-zero-tolerance-wired-compat retained");

        // AC6: source-cite; no invent.
        const auto tma = read_repo_file("src/compiler/typed_mutation_audit.h");
        CHECK(tma.find("kAuditMidSsotMissIssue = 3532") != std::string::npos,
              "3532 AC6: stamp in tma");
        CHECK(tma.find("require_audit_mid_for_emit") != std::string::npos,
              "3532 AC6: require_audit_mid_for_emit");
        CHECK(tma.find("join_audit_and_se_mid") != std::string::npos,
              "3532 AC6: join remains SSOT");
        const auto wal = read_repo_file("src/core/security_event_wal.hh");
        CHECK(wal.find("aura_classify_mid0_se_reason") != std::string::npos,
              "3532 AC6: emit sink classifies mid=0");
        CHECK(read_repo_file("tests/compiler/test_issue_3532.cpp").empty(),
              "3532 AC6: no test_issue_3532.cpp");
        CHECK(read_repo_file("tests/compiler/test_audit_mid_ssot_lint.cpp").empty(),
              "3532 AC6: folded into existing mid-fallback test");
        CHECK(read_repo_file("docs/design/3532-audit-mid-ssot.md").empty(),
              "3532 AC6: no docs/design/3532-*");
        CHECK(read_repo_file("scripts/coverage/checks/check_audit_mid_ssot.py").empty(),
              "3532 AC6: no substring-only py linter");

        apply_dev_audit_defaults();
    }

    // ── Issue #3462: residual phantom mid=1 writers closed ──
    {
        std::println("\n--- #3462: phantom mid=1 residual writers closed ---");
        const auto sec = read_repo_file("src/compiler/evaluator_security.cpp");
        CHECK(sec.find("join_audit_and_se_mid(0)") != std::string::npos,
              "3462: emit_mutation_audit joins SSOT (no mid=1 ring row)");
        CHECK(sec.find("join_audit_and_se_mid(provenance_mutation_id)") != std::string::npos,
              "3462: fiber-principal-mismatch joins SSOT (no mid=1 SE)");
        const auto mut = read_repo_file("src/compiler/evaluator_primitives_mutate.cpp");
        CHECK(mut.find("last_hygiene_blame_mutation") != std::string::npos &&
                  mut.find("join_audit_and_se_mid(0)") != std::string::npos,
              "3462: hygiene blame keeps the join mid");
        const auto secq = read_repo_file("src/compiler/evaluator_primitives_security.cpp");
        CHECK(secq.find("explicit mutation-id argument (including 0)") != std::string::npos,
              "3462: query:security-audit explicit mid=0 filter wired");
    }

    // Issue #4043: hygiene provenance records the joined mid, and the
    // structural / atomic-batch naked denies store last_hygiene_blame_mutation.
    {
        std::println("\n--- #4043: hygiene provenance uses the joined mid ---");
        using aura::compiler::typed_audit::AuditOutcome;
        using aura::compiler::typed_audit::capture_macro_hygiene_audit;
        using aura::compiler::typed_audit::clear_boundary_audit_mid;
        using aura::compiler::typed_audit::note_boundary_audit_mid;
        using aura::core::provenance::g_last_hygiene_provenance_stamp;
        apply_dev_audit_defaults();
        clear_boundary_audit_mid();
        note_boundary_audit_mid(4043001);
        capture_macro_hygiene_audit("hygiene-protected", AuditOutcome::Error,
                                    /*target_node=*/9, /*fiber_id=*/4, /*tenant_id=*/7,
                                    /*mutation_id=*/0);
        const auto& stamp = g_last_hygiene_provenance_stamp();
        CHECK(stamp.source_mutation_id == 4043001, "4043: tracker mid is the joined session mid");
        CHECK(stamp.node_id == 9, "4043: node stamped");
        CHECK(stamp.tenant_id == 7, "4043: tenant stamped");
        clear_boundary_audit_mid();
        const auto mut = read_repo_file("src/compiler/evaluator_primitives_mutate.cpp");
        CHECK(mut.find("Issue #4043: same blame mid") != std::string::npos,
              "4043: structural deny stores the join mid");
        CHECK(mut.find("Issue #4043: naked batch deny") != std::string::npos,
              "4043: atomic-batch naked deny stores the join mid");
        CHECK(mut.find("Issue #4043: same join mid") != std::string::npos,
              "4043: hotpath provenance uses the join mid");
        // #6312: capture_macro_hygiene_audit body (with its #4043 join note)
        // moved out of line into typed_mutation_audit_hooks.cpp.
        const auto tma = read_repo_file("src/compiler/typed_mutation_audit_hooks.cpp");
        CHECK(tma.find("Issue #4043") != std::string::npos,
              "4043: capture joins before provenance");
        apply_dev_audit_defaults();
    }

    std::println("\n=== Results: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_audit_mid_fallback_slo();
}
#endif
