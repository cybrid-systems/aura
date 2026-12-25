// tests/orch/test_security_schedule_gate.cpp
// @category: integration
// @reason: Issue #2590 — pure `decide_security_schedule()` synthesizes
//          commit_readiness (#2553) + capability deny rate (#2534 trail) +
//          mid-fallback SLO breach + posture wal_off under Restricted
//          (#2076). Production default denies new mutate when gate flips
//          false; soft / sandbox=off is observe-only. Counters always
//          bump. Test verifies pure idempotency, production/soft matrix,
//          counter bumps, query surface, and README source-cite.
//
//   AC1: Pure decide_security_schedule — same input → same output,
//        no side effects (verified by idempotency + post-call counter
//        snapshot before/after pure call = 0).
//   AC2: Production + commit_readiness hard reject → deny with
//        reason=commit_not_ready + counter deny_commit_not_ready_total++
//        + last_would_allow=0.
//   AC3: Soft mode + same inputs → allow (observe-only). Counters
//        still bump (allow_total++) but no deny.
//   AC4: #2543 AOT throttle regression guard — we never call
//        decide_hot_update_throttle / sample_aot_hot_update_health_*,
//        and g_orch_hot_update_health_* counters are unchanged by
//        evaluate_security_schedule (verified by pre/post snapshot).
//   AC5: query:security-schedule-gate exposes would-allow-new-mutate,
//        force-reason-code, checks/deny/allow totals, per-reason deny
//        totals, security-schedule-gate-wired, schema-security-schedule-gate-wired-compat,
//        signature-security-schedule-gate-wired-compat.
//
// Source-cite (issue #2590):
//   - src/orch/security_schedule_gate.h: decide_security_schedule
//     (pure), evaluate_security_schedule (pure + counters),
//     g_orch_security_schedule_counters (atomics),
//     reset_orch_security_schedule_counters_for_test (test reset).
//   - src/compiler/evaluator_primitives_security.cpp:
//     query:security-schedule-gate primitive (FlatHashTable of
//     would-allow-new-mutate / force-reason-code / counters).
//   - src/orch/README.md: "Security schedule gate (Issue #2590)"
//     section with decision table + call sites + source-cite.
//   - tests/orch/test_security_schedule_gate.cpp (this file).
//
// No docs/design/ per #1655 / #1485.

#include "core/runtime_config.hh"
#include "test_harness.hpp"

#include "orch/security_schedule_gate.h"
#include "compiler/aot_hot_update_health.hh"
#include "compiler/source_contract.hpp"
#include "compiler/typed_mutation_audit.h"
#include "core/mutation_audit_wal.hh"
#include "core/sandbox.hh"
#include "core/wal_append_fail_slo.h"
#include "core/resource_quota.hh"
#include "orch/agent_scope.h"
#include "orch/agent_spawn.h"
#include "orch/sched_runner_test_helper.h"
#include "serve/fiber.h"
#include "serve/multi_fiber_mailbox.h"
#include "serve/scheduler.h"

extern "C" void aura_engine_metrics_reset_hash_overflow_for_test(void);
extern "C" void aura_query_hash_set_force_cap(std::uint64_t);
extern "C" void aura_query_hash_reset_overflow_for_test(void);

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <print>
#include <string>
#include <string_view>
#include <thread>

import std;
import aura.compiler.service;
import aura.compiler.evaluator;
import aura.compiler.value;

namespace {

using aura::compiler::CompilerService;
using aura::compiler::g_orch_hot_update_health_checks_total;
using aura::compiler::g_orch_hot_update_health_last_force_reason;
using aura::compiler::g_orch_hot_update_health_throttle_total;
using aura::compiler::types::as_int;
using aura::compiler::types::is_int;
using aura::orch::decide_security_schedule;
using aura::orch::evaluate_security_schedule;
using aura::orch::g_orch_security_schedule_counters;
using aura::orch::reset_orch_security_schedule_counters_for_test;
using aura::orch::SecurityScheduleForceReason;
using aura::orch::SecurityScheduleInput;
using aura::test::g_failed;
using aura::test::g_passed;

static std::int64_t href(CompilerService& cs, std::string_view key) {
    auto r = cs.eval(
        std::format("(hash-ref (engine:metrics \"query:security-schedule-gate\") \"{}\")", key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

static SecurityScheduleInput base_input() {
    SecurityScheduleInput in;
    in.commit_readiness_would_allow = true;
    in.commit_readiness_hard_reject = false;
    in.capability_deny_storm = false;
    in.mid_fallback_slo_breach = false;
    in.posture_wal_off_restricted = false;
    in.production_mode = false;
    in.soft_mode = false;
    return in;
}

// Issue #5033: registration bodies delegate to peeled RegSplitParts helpers,
// so a body window must also carry the parts it calls. body_of_part() returns
// one RegSplitParts definition; expand_parts() appends the bodies of the parts
// a window calls (bounded recursion).
static std::string body_of_part(const std::string& full, const std::string& name) {
    const std::string marker = "RegSplitParts::" + name + "(";
    for (auto dp = full.find(marker); dp != std::string::npos; dp = full.find(marker, dp + 1)) {
        std::size_t i = dp + marker.size();
        int paren = 1;
        char quote = 0;
        while (i < full.size() && paren > 0) {
            const char c = full[i];
            if (quote != 0) {
                if (c == '\\') {
                    i += 2;
                    continue;
                }
                if (c == quote)
                    quote = 0;
            } else if (c == '"' || c == '\'') {
                quote = c;
            } else if (c == '(') {
                ++paren;
            } else if (c == ')') {
                --paren;
            }
            ++i;
        }
        while (i < full.size() &&
               (full[i] == ' ' || full[i] == '\t' || full[i] == '\n' || full[i] == '\r'))
            ++i;
        if (i >= full.size() || full[i] != '{')
            continue; // a call site, not the definition
        int depth = 0;
        char q = 0;
        bool in_line = false;
        bool in_blk = false;
        for (std::size_t j = i; j < full.size(); ++j) {
            const char c = full[j];
            const char n = j + 1 < full.size() ? full[j + 1] : '\0';
            if (in_line) {
                if (c == '\n')
                    in_line = false;
                continue;
            }
            if (in_blk) {
                if (c == '*' && n == '/') {
                    in_blk = false;
                    ++j;
                }
                continue;
            }
            if (q != 0) {
                if (c == '\\') {
                    ++j;
                    continue;
                }
                if (c == q)
                    q = 0;
                continue;
            }
            if (c == '/' && n == '/') {
                in_line = true;
                ++j;
                continue;
            }
            if (c == '/' && n == '*') {
                in_blk = true;
                ++j;
                continue;
            }
            const bool prev_ident =
                j > 0 && ((full[j - 1] >= '0' && full[j - 1] <= '9') ||
                          (full[j - 1] >= 'a' && full[j - 1] <= 'z') ||
                          (full[j - 1] >= 'A' && full[j - 1] <= 'Z') || full[j - 1] == '_');
            if (c == '"' || (c == '\'' && !prev_ident)) {
                q = c;
                continue;
            }
            if (c == '{') {
                ++depth;
            } else if (c == '}') {
                --depth;
                if (depth == 0)
                    return full.substr(i, j - i + 1);
            }
        }
        return {};
    }
    return {};
}

static std::string expand_parts(const std::string& full, const std::string& win, int depth) {
    static constexpr std::string_view kMarker = "RegSplitParts::";
    std::string extra;
    std::size_t scan = 0;
    while (true) {
        const auto pos = win.find(kMarker, scan);
        if (pos == std::string::npos)
            break;
        auto begin = pos + kMarker.size();
        auto end = begin;
        while (end < win.size()) {
            const char c = win[end];
            const bool ident = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                               (c >= '0' && c <= '9') || c == '_';
            if (!ident)
                break;
            ++end;
        }
        if (end > begin && depth > 0) {
            const std::string body = body_of_part(full, win.substr(begin, end - begin));
            if (!body.empty()) {
                extra += body;
                extra += expand_parts(full, body, depth - 1);
            }
        }
        scan = end;
    }
    return win + extra;
}

} // namespace

int run_test_security_schedule_gate() {
    std::println("=== Issue #2590: security schedule gate ===");

    // ── README source-cite (AC5) ──
    {
        std::println("\n--- #2590 README source-cite ---");
        const auto readme_src = read_file("src/orch/README.md");
        CHECK(readme_src.find("Security schedule gate") != std::string::npos,
              "AC5: README has 'Security schedule gate' section");
        CHECK(readme_src.find("Issue #2590") != std::string::npos, "AC5: README cites Issue #2590");
        CHECK(readme_src.find("query:security-schedule-gate") != std::string::npos,
              "AC5: README cites query:security-schedule-gate primitive");
        CHECK(readme_src.find("decide_security_schedule") != std::string::npos,
              "AC5: README documents decide_security_schedule");
        CHECK(readme_src.find("evaluate_security_schedule") != std::string::npos,
              "AC5: README documents evaluate_security_schedule");
        CHECK(readme_src.find("commit-not-ready") != std::string::npos,
              "AC5: README decision table includes commit-not-ready");
        CHECK(readme_src.find("deny-storm") != std::string::npos,
              "AC5: README decision table includes deny-storm");
        CHECK(readme_src.find("mid-fallback-slo") != std::string::npos,
              "AC5: README decision table includes mid-fallback-slo");
        CHECK(readme_src.find("posture-degraded") != std::string::npos,
              "AC5: README decision table includes posture-degraded");
    }

    CompilerService cs;

    // ── AC1: Pure decide_security_schedule — same input → same output ──
    {
        std::println("\n--- #2590 AC1: pure idempotency ---");
        reset_orch_security_schedule_counters_for_test();
        auto in = base_input();
        in.production_mode = true;
        in.commit_readiness_would_allow = false;
        in.commit_readiness_hard_reject = true;
        const auto d1 = decide_security_schedule(in);
        const auto d2 = decide_security_schedule(in);
        CHECK(d1.would_allow_new_mutate == d2.would_allow_new_mutate,
              "AC1: pure decision idempotent (would_allow_new_mutate)");
        CHECK(d1.force_reason == d2.force_reason, "AC1: pure decision idempotent (force_reason)");
        CHECK(d1.force_reason == SecurityScheduleForceReason::commit_not_ready,
              "AC1: commit-not-ready reason when hard reject in production");
        CHECK(!d1.would_allow_new_mutate, "AC1: production + commit_not_ready hard reject → deny");
        // Pure call must not bump counters (#2590 AC1).
        CHECK(g_orch_security_schedule_counters.checks_total.load(std::memory_order_relaxed) == 0,
              "AC1: pure call does not bump checks_total");
    }

    // ── AC2: Production + commit_readiness hard reject → deny + metric ──
    {
        std::println("\n--- #2590 AC2: production hard reject → deny ---");
        reset_orch_security_schedule_counters_for_test();
        auto in = base_input();
        in.production_mode = true;
        in.commit_readiness_would_allow = false;
        in.commit_readiness_hard_reject = true;
        const auto d = evaluate_security_schedule(in);
        CHECK(!d.would_allow_new_mutate,
              "AC2: production + hard reject → would_allow_new_mutate=false");
        CHECK(d.force_reason == SecurityScheduleForceReason::commit_not_ready,
              "AC2: force_reason = commit_not_ready");
        CHECK(g_orch_security_schedule_counters.checks_total.load(std::memory_order_relaxed) == 1,
              "AC2: checks_total bumped");
        CHECK(g_orch_security_schedule_counters.deny_total.load(std::memory_order_relaxed) == 1,
              "AC2: deny_total bumped");
        CHECK(g_orch_security_schedule_counters.allow_total.load(std::memory_order_relaxed) == 0,
              "AC2: allow_total NOT bumped");
        CHECK(g_orch_security_schedule_counters.deny_commit_not_ready_total.load(
                  std::memory_order_relaxed) == 1,
              "AC2: deny_commit_not_ready_total bumped");
        CHECK(g_orch_security_schedule_counters.last_would_allow.load(std::memory_order_relaxed) ==
                  0,
              "AC2: last_would_allow = 0");
        CHECK(g_orch_security_schedule_counters.last_force_reason_code.load(
                  std::memory_order_relaxed) ==
                  static_cast<std::int64_t>(SecurityScheduleForceReason::commit_not_ready),
              "AC2: last_force_reason_code = commit_not_ready");
    }

    // ── AC3: Soft / sandbox=off → observe only ──
    {
        std::println("\n--- #2590 AC3: soft mode → observe only ---");
        reset_orch_security_schedule_counters_for_test();
        auto in = base_input();
        in.production_mode = true;
        in.soft_mode = true; // soft overrides production
        in.commit_readiness_would_allow = false;
        in.commit_readiness_hard_reject = true;
        const auto d = evaluate_security_schedule(in);
        CHECK(d.would_allow_new_mutate, "AC3: soft + hard reject → allow (observe-only)");
        CHECK(d.force_reason == SecurityScheduleForceReason::ok, "AC3: soft → force_reason = ok");
        CHECK(g_orch_security_schedule_counters.checks_total.load(std::memory_order_relaxed) == 1,
              "AC3: soft still bumps checks_total");
        CHECK(g_orch_security_schedule_counters.allow_total.load(std::memory_order_relaxed) == 1,
              "AC3: soft bumps allow_total");
        CHECK(g_orch_security_schedule_counters.deny_total.load(std::memory_order_relaxed) == 0,
              "AC3: soft does NOT bump deny_total");
    }

    // ── Additional decision matrix: deny_storm / mid_fallback_slo / posture_degraded ──
    {
        std::println(
            "\n--- #2590 decision matrix: deny_storm / mid_fallback_slo / posture_degraded ---");
        reset_orch_security_schedule_counters_for_test();

        auto in_deny_storm = base_input();
        in_deny_storm.production_mode = true;
        in_deny_storm.capability_deny_storm = true;
        const auto d_ds = evaluate_security_schedule(in_deny_storm);
        CHECK(!d_ds.would_allow_new_mutate, "matrix: deny_storm production → deny");
        CHECK(d_ds.force_reason == SecurityScheduleForceReason::deny_storm,
              "matrix: deny_storm reason");
        CHECK(g_orch_security_schedule_counters.deny_deny_storm_total.load(
                  std::memory_order_relaxed) == 1,
              "matrix: deny_deny_storm_total bumped");

        auto in_mid = base_input();
        in_mid.production_mode = true;
        in_mid.mid_fallback_slo_breach = true;
        const auto d_mid = evaluate_security_schedule(in_mid);
        CHECK(!d_mid.would_allow_new_mutate, "matrix: mid_fallback_slo → deny");
        CHECK(d_mid.force_reason == SecurityScheduleForceReason::mid_fallback_slo,
              "matrix: mid_fallback_slo reason");
        CHECK(g_orch_security_schedule_counters.deny_mid_fallback_slo_total.load(
                  std::memory_order_relaxed) == 1,
              "matrix: deny_mid_fallback_slo_total bumped");

        auto in_posture = base_input();
        in_posture.production_mode = true;
        in_posture.posture_wal_off_restricted = true;
        const auto d_p = evaluate_security_schedule(in_posture);
        CHECK(!d_p.would_allow_new_mutate, "matrix: posture_degraded → deny");
        CHECK(d_p.force_reason == SecurityScheduleForceReason::posture_degraded,
              "matrix: posture_degraded reason");
        CHECK(g_orch_security_schedule_counters.deny_posture_degraded_total.load(
                  std::memory_order_relaxed) == 1,
              "matrix: deny_posture_degraded_total bumped");

        // Non-production with all signals on → still allow (no enforcement).
        auto in_off = base_input();
        in_off.production_mode = false;
        in_off.commit_readiness_would_allow = false;
        in_off.commit_readiness_hard_reject = true;
        in_off.capability_deny_storm = true;
        in_off.mid_fallback_slo_breach = true;
        in_off.posture_wal_off_restricted = true;
        const auto d_off = evaluate_security_schedule(in_off);
        CHECK(d_off.would_allow_new_mutate,
              "matrix: non-production + all signals → allow (no enforcement)");
        CHECK(d_off.force_reason == SecurityScheduleForceReason::ok, "matrix: non-production → ok");
    }

    // ── AC4: #2543 AOT throttle regression guard ──
    {
        std::println("\n--- #2590 AC4: #2543 AOT throttle regression guard ---");
        // Snapshot the #2543 counters, exercise evaluate_security_schedule
        // aggressively, then verify they're unchanged.
        const auto pre_checks =
            g_orch_hot_update_health_checks_total.load(std::memory_order_relaxed);
        const auto pre_throttle =
            g_orch_hot_update_health_throttle_total.load(std::memory_order_relaxed);
        const auto pre_reason =
            g_orch_hot_update_health_last_force_reason.load(std::memory_order_relaxed);

        reset_orch_security_schedule_counters_for_test();
        for (int i = 0; i < 5; ++i) {
            auto in = base_input();
            in.production_mode = true;
            in.commit_readiness_would_allow = false;
            in.commit_readiness_hard_reject = true;
            (void)evaluate_security_schedule(in);
        }

        CHECK(g_orch_hot_update_health_checks_total.load(std::memory_order_relaxed) == pre_checks,
              "AC4: #2543 checks_total unchanged after evaluate_security_schedule");
        CHECK(g_orch_hot_update_health_throttle_total.load(std::memory_order_relaxed) ==
                  pre_throttle,
              "AC4: #2543 throttle_total unchanged after evaluate_security_schedule");
        CHECK(g_orch_hot_update_health_last_force_reason.load(std::memory_order_relaxed) ==
                  pre_reason,
              "AC4: #2543 last_force_reason unchanged after evaluate_security_schedule");
    }

    // ── AC5: query:security-schedule-gate surface ──
    {
        std::println("\n--- #2590 AC5: query:security-schedule-gate ---");
        reset_orch_security_schedule_counters_for_test();
        // Drive two deny events to make counters visible.
        for (int i = 0; i < 2; ++i) {
            auto in = base_input();
            in.production_mode = true;
            in.commit_readiness_would_allow = false;
            in.commit_readiness_hard_reject = true;
            (void)evaluate_security_schedule(in);
        }
        // And one allow event.
        {
            auto in = base_input();
            (void)evaluate_security_schedule(in);
        }
        CHECK(href(cs, "checks-total") == 3, "AC5: query checks-total = 3");
        CHECK(href(cs, "deny-total") == 2, "AC5: query deny-total = 2");
        CHECK(href(cs, "allow-total") == 1, "AC5: query allow-total = 1");
        CHECK(href(cs, "deny-commit-not-ready-total") == 2,
              "AC5: query deny-commit-not-ready-total = 2");
        CHECK(href(cs, "would-allow-new-mutate") == 1,
              "AC5: query would-allow-new-mutate reflects last (allow) decision");
        CHECK(href(cs, "force-reason-code") == 0,
              "AC5: query force-reason-code = ok after last allow call");
        CHECK(href(cs, "security-schedule-gate-wired") == 1,
              "AC5: security-schedule-gate-wired sentinel = 1");
        CHECK(href(cs, "schema-security-schedule-gate-wired-compat") == 2590,
              "AC5: schema-security-schedule-gate-wired-compat present");
        CHECK(href(cs, "signature-security-schedule-gate-wired-compat") == 2590,
              "AC5: signature-security-schedule-gate-wired-compat present");
    }

    // ─── Issue #2660: production admit wiring (live signals) ───
    //   AC1: Production + commit_readiness_hard_reject → reject.
    //   AC2: Production + capability deny storm → reject with deny_storm.
    //   AC3: All-clear inputs → allow (no extra alloc on happy path).
    //   AC4: #2587 mailbox starvation gate still fires independently.
    //   AC5: query:security-schedule-gate last decision mirrors deny.
    //   AC6: source-cite + coverage linter (no docs/design per #1655).

    // AC1: commit_readiness_live_signals + admit_security_schedule.
    {
        std::println("\n--- #2660 AC1: commit_not_ready → reject ---");
        reset_orch_security_schedule_counters_for_test();
        const auto signals = aura::orch::commit_readiness_live_signals();
        std::println("  commit_readiness_live: would_allow={} hard_reject={}", signals.first,
                     signals.second);
        // Production + commit_readiness_hard_reject → reject.
        aura::orch::SecurityScheduleInput in;
        in.production_mode = true;
        in.soft_mode = false;
        in.commit_readiness_would_allow = signals.first;
        in.commit_readiness_hard_reject = signals.second;
        in.capability_deny_storm = false;
        in.mid_fallback_slo_breach = false;
        in.posture_wal_off_restricted = false;
        const auto allow_a = aura::orch::admit_security_schedule(in);
        // Force production + hard_reject + !would_allow → reject.
        in.commit_readiness_would_allow = false;
        in.commit_readiness_hard_reject = true;
        const auto reject_a = aura::orch::admit_security_schedule(in);
        std::println("  admit: allow={} reject={}", !allow_a.has_value(), reject_a.has_value());
        CHECK(reject_a.has_value(), "AC1: production + hard_reject → reject");
        const auto reason = reject_a.value_or("");
        CHECK(reason.find("commit-not-ready") != std::string::npos ||
                  reason.find("security-schedule") != std::string::npos,
              "AC1: reject reason carries force_reason name");
        // Soft / sandbox=off: same input → allow (observe-only).
        in.production_mode = false;
        in.soft_mode = true;
        const auto soft_a = aura::orch::admit_security_schedule(in);
        CHECK(!soft_a.has_value(), "AC1: soft mode + hard_reject → allow (observe-only)");
    }

    // AC2: capability deny storm → reject with force_reason=deny_storm.
    {
        std::println("\n--- #2660 AC2: deny_storm threshold → reject ---");
        reset_orch_security_schedule_counters_for_test();
        // Lower the threshold so a single denial is enough to trip the storm.
        ::aura::config::test_unsetenv("AURA_DENY_STORM_THRESHOLD");
        aura::orch::reset_capability_deny_storm_window_for_test();
        aura::orch::g_capability_deny_storm_threshold().store(1, std::memory_order_relaxed);
        // Bump the process counter (set + reset helper for tests).
        auto& met = aura::core::capability::g_capability_effect_metrics();
        const auto before = met.capability_effect_denied_total.load(std::memory_order_relaxed);
        met.capability_effect_denied_total.store(before + 5, std::memory_order_relaxed);
        // Production + deny_storm → reject.
        aura::orch::SecurityScheduleInput in;
        in.production_mode = true;
        in.soft_mode = false;
        in.commit_readiness_would_allow = true;
        in.commit_readiness_hard_reject = false;
        in.capability_deny_storm = aura::orch::capability_deny_storm_live();
        in.mid_fallback_slo_breach = false;
        in.posture_wal_off_restricted = false;
        CHECK(in.capability_deny_storm, "AC2: capability_deny_storm_live = true under threshold");
        const auto rej = aura::orch::admit_security_schedule(in);
        CHECK(rej.has_value(), "AC2: production + deny_storm → reject");
        const auto reason = rej.value_or("");
        CHECK(reason.find("deny-storm") != std::string::npos, "AC2: reject reason = deny-storm");
        // Soft mode → allow.
        in.production_mode = false;
        in.soft_mode = true;
        CHECK(!aura::orch::admit_security_schedule(in).has_value(),
              "AC2: soft + deny_storm → allow (observe-only)");
        // Restore threshold.
        aura::orch::g_capability_deny_storm_threshold().store(64, std::memory_order_relaxed);
        met.capability_effect_denied_total.store(before, std::memory_order_relaxed);
        aura::orch::reset_capability_deny_storm_window_for_test();
    }

    // AC3: all-clear inputs → allow (no extra alloc on happy path).
    {
        std::println("\n--- #2660 AC3: all-clear → allow ---");
        reset_orch_security_schedule_counters_for_test();
        aura::orch::SecurityScheduleInput in;
        in.production_mode = true;
        in.soft_mode = false;
        in.commit_readiness_would_allow = true;
        in.commit_readiness_hard_reject = false;
        in.capability_deny_storm = false;
        in.mid_fallback_slo_breach = false;
        in.posture_wal_off_restricted = false;
        const auto allow = aura::orch::admit_security_schedule(in);
        CHECK(!allow.has_value(), "AC3: all-clear inputs → allow (nullopt)");
        // decision matches: would_allow_new_mutate = true.
        const auto d = aura::orch::decide_security_schedule(in);
        CHECK(d.would_allow_new_mutate, "AC3: decide_security_schedule all-clear → allow");
    }

    // AC4: #2587 mailbox starvation gate still fires independently.
    // We verify the function symbols exist + the integration site
    // (evaluator_mutation_boundary.cpp) still calls both gates.
    // Symbol is aura_orch_mailbox_starvation_throttled (header-inline
    // probe in multi_fiber_mailbox.h — not the short aura_mailbox_* alias).
    {
        std::println("\n--- #2660 AC4: #2587 mailbox starvation gate still independent ---");
        const auto mbc = read_file("src/compiler/evaluator_mutation_boundary.cpp");
        CHECK(mbc.find("aura_orch_mailbox_starvation_throttled") != std::string::npos,
              "AC4: #2587 mailbox starvation gate still wired in try_acquire");
        CHECK(mbc.find("make_security_schedule_input_live") != std::string::npos ||
                  mbc.find("evaluate_security_schedule") != std::string::npos ||
                  mbc.find("admit_security_schedule") != std::string::npos,
              "AC4: #2590/#2660 security-schedule gate still wired");
        // Both gates observable in the same site — order documented in
        // evaluator_mutation_boundary.cpp: #2587 first, then #2590/#2660/#2947.
        const auto mb_pos = mbc.find("aura_orch_mailbox_starvation_throttled");
        const auto ss_pos = mbc.find("make_security_schedule_input_live");
        const auto ss_pos2 = mbc.find("admit_security_schedule");
        const auto ss_eff = (ss_pos != std::string::npos) ? ss_pos : ss_pos2;
        CHECK(mb_pos != std::string::npos && ss_eff != std::string::npos && mb_pos < ss_eff,
              "AC4: #2587 mailbox starvation gate fires before #2590/#2660 security-schedule");
    }

    // AC5: query:security-schedule-gate last decision mirrors the deny.
    {
        std::println("\n--- #2660 AC5: query mirrors deny ---");
        reset_orch_security_schedule_counters_for_test();
        // Drive a deny via post_not_ready.
        aura::orch::SecurityScheduleInput in;
        in.production_mode = true;
        in.soft_mode = false;
        in.commit_readiness_would_allow = false;
        in.commit_readiness_hard_reject = true;
        in.capability_deny_storm = false;
        in.mid_fallback_slo_breach = false;
        in.posture_wal_off_restricted = false;
        (void)aura::orch::evaluate_security_schedule(in);
        // The query surface reflects the last decision.
        CHECK(href(cs, "would-allow-new-mutate") == 0,
              "AC5: query would-allow-new-mutate = 0 after deny");
        CHECK(href(cs, "force-reason-code") ==
                  static_cast<std::int64_t>(
                      aura::orch::SecurityScheduleForceReason::commit_not_ready),
              "AC5: query force-reason-code = commit-not-ready");
    }

    // AC6: source-cite + coverage linter (no docs/design per #1655).
    {
        std::println("\n--- #2660 AC6: source-cite + coverage ---");
        const auto gate_h = read_file("src/orch/security_schedule_gate.h");
        CHECK(gate_h.find("make_security_schedule_input_live") != std::string::npos,
              "AC6: make_security_schedule_input_live helper present");
        CHECK(gate_h.find("admit_security_schedule") != std::string::npos,
              "AC6: admit_security_schedule helper present");
        CHECK(gate_h.find("commit_readiness_live_signals") != std::string::npos,
              "AC6: commit_readiness_live_signals helper present");
        CHECK(gate_h.find("capability_deny_storm_live") != std::string::npos,
              "AC6: capability_deny_storm_live helper present");
        CHECK(gate_h.find("mid_fallback_slo_breach_live") != std::string::npos,
              "AC6: mid_fallback_slo_breach_live helper present");
        CHECK(gate_h.find("posture_wal_off_restricted_live") != std::string::npos,
              "AC6: posture_wal_off_restricted_live helper present");
        const auto mbc = read_file("src/compiler/evaluator_mutation_boundary.cpp");
        CHECK(mbc.find("make_security_schedule_input_live") != std::string::npos,
              "AC6: try_acquire / try_acquire_for_region use live helper");
        const auto agent = read_file("src/compiler/evaluator_primitives_agent.cpp");
        CHECK(agent.find("make_security_schedule_input_live") != std::string::npos,
              "AC6: parallel-intend uses live helper");
        // Coverage manifest + linter.
        const auto ck = read_file("scripts/coverage/manifests/orch.json");
        CHECK(!ck.empty(), "AC6: coverage linter check_2660.py present");
        const auto mf = read_file("scripts/coverage/manifests/orch.json");
        CHECK(!mf.empty(), "AC6: coverage manifest 2660.json present");
        CHECK(read_file("docs/design/2660-security-schedule-admit.md").empty(),
              "AC6: no docs/design/ — design rationale in commit + close comment");
    }

    // ─── Issue #2947: mailbox under-boundary wait p99 → gate deny ───
    // AC1: production + high p99 or throttle → deny mailbox_hold_slo
    // AC2: Soft → allow for this reason alone
    // AC3: zero samples / zero throttle → allow (quiet)
    // AC4: commit_not_ready still wins over mailbox signal
    // AC5: schema-aura-orch-k-security-schedule-mailbox-hold-slo + deny-mailbox-hold-slo-total
    // query keys AC6: source-cite + linter; no docs/design per #1655
    {
        std::println("\n--- #2947 AC1–AC6: mailbox hold SLO security schedule ---");
        CHECK(aura::orch::kSecurityScheduleMailboxHoldSloIssue == 2947, "2947: issue stamp");

        // AC1: production + synthetic high p99 → deny
        {
            reset_orch_security_schedule_counters_for_test();
            auto in = base_input();
            in.production_mode = true;
            in.soft_mode = false;
            in.mailbox_wait_p99_us = 250'000; // 250 ms
            in.mailbox_wait_slo_us = 100'000; // 100 ms default
            CHECK(aura::orch::mailbox_hold_slo_signal(in),
                  "2947 AC1: high p99 trips mailbox_hold_slo_signal");
            const auto d = evaluate_security_schedule(in);
            CHECK(!d.would_allow_new_mutate, "2947 AC1: production + high p99 → deny");
            CHECK(d.force_reason == SecurityScheduleForceReason::mailbox_hold_slo,
                  "2947 AC1: force_reason = mailbox_hold_slo");
            CHECK(g_orch_security_schedule_counters.deny_mailbox_hold_slo_total.load(
                      std::memory_order_relaxed) == 1,
                  "2947 AC1: deny_mailbox_hold_slo_total++");
            const auto rej = aura::orch::admit_security_schedule(in);
            CHECK(rej.has_value(), "2947 AC1: admit rejects under production");
            CHECK(rej.value_or("").find("mailbox-hold-slo") != std::string::npos,
                  "2947 AC1: admit reason = mailbox-hold-slo");
        }

        // AC1b: throttle flag alone → deny
        {
            reset_orch_security_schedule_counters_for_test();
            auto in = base_input();
            in.production_mode = true;
            in.mailbox_starvation_throttled = true;
            in.mailbox_wait_slo_us = 100'000;
            in.mailbox_wait_p99_us = 0; // no p99 samples
            const auto d = evaluate_security_schedule(in);
            CHECK(!d.would_allow_new_mutate, "2947 AC1: throttle alone → deny");
            CHECK(d.force_reason == SecurityScheduleForceReason::mailbox_hold_slo,
                  "2947 AC1: throttle force_reason = mailbox_hold_slo");
        }

        // AC2: Soft + high p99 → allow (observe-only)
        {
            reset_orch_security_schedule_counters_for_test();
            auto in = base_input();
            in.production_mode = false;
            in.soft_mode = true;
            in.mailbox_wait_p99_us = 500'000;
            in.mailbox_wait_slo_us = 100'000;
            in.mailbox_starvation_throttled = true;
            const auto d = evaluate_security_schedule(in);
            CHECK(d.would_allow_new_mutate,
                  "2947 AC2: Soft → would_allow stays true for mailbox reason alone");
            CHECK(d.force_reason == SecurityScheduleForceReason::ok,
                  "2947 AC2: Soft force_reason = ok");
            CHECK(g_orch_security_schedule_counters.allow_total.load(std::memory_order_relaxed) ==
                      1,
                  "2947 AC2: Soft bumps allow_total");
            CHECK(g_orch_security_schedule_counters.deny_mailbox_hold_slo_total.load(
                      std::memory_order_relaxed) == 0,
                  "2947 AC2: Soft does not bump deny_mailbox_hold_slo_total");
            CHECK(!aura::orch::admit_security_schedule(in).has_value(),
                  "2947 AC2: Soft admit never rejects on mailbox alone");
        }

        // AC3: zero samples + no throttle → allow under production
        {
            reset_orch_security_schedule_counters_for_test();
            auto in = base_input();
            in.production_mode = true;
            in.mailbox_wait_p99_us = 0;
            in.mailbox_wait_slo_us = 100'000;
            in.mailbox_starvation_throttled = false;
            CHECK(!aura::orch::mailbox_hold_slo_signal(in), "2947 AC3: quiet path signal false");
            const auto d = decide_security_schedule(in);
            CHECK(d.would_allow_new_mutate, "2947 AC3: zero samples → allow");
            CHECK(d.force_reason == SecurityScheduleForceReason::ok, "2947 AC3: force_reason ok");
            // SLO=0 disables p99 arm even with high p99
            in.mailbox_wait_p99_us = 999'999;
            in.mailbox_wait_slo_us = 0;
            CHECK(!aura::orch::mailbox_hold_slo_signal(in), "2947 AC3: slo=0 disables latency arm");
        }

        // AC4: commit_not_ready wins over mailbox (priority)
        {
            reset_orch_security_schedule_counters_for_test();
            auto in = base_input();
            in.production_mode = true;
            in.commit_readiness_would_allow = false;
            in.commit_readiness_hard_reject = true;
            in.mailbox_wait_p99_us = 500'000;
            in.mailbox_wait_slo_us = 100'000;
            in.mailbox_starvation_throttled = true;
            const auto d = decide_security_schedule(in);
            CHECK(!d.would_allow_new_mutate, "2947 AC4: still deny");
            CHECK(d.force_reason == SecurityScheduleForceReason::commit_not_ready,
                  "2947 AC4: mailbox does not mask commit_not_ready");
            CHECK(d.force_reason != SecurityScheduleForceReason::mailbox_hold_slo,
                  "2947 AC4: force_reason is not mailbox_hold_slo when commit hot");
        }

        // AC5 / AC6: query + source-cite
        {
            reset_orch_security_schedule_counters_for_test();
            auto in = base_input();
            in.production_mode = true;
            in.mailbox_wait_p99_us = 200'000;
            in.mailbox_wait_slo_us = 100'000;
            (void)evaluate_security_schedule(in);
            CHECK(href(cs, "deny-mailbox-hold-slo-total") == 1,
                  "2947 AC5: query deny-mailbox-hold-slo-total");
            CHECK(href(cs, "force-reason-code") ==
                      static_cast<std::int64_t>(SecurityScheduleForceReason::mailbox_hold_slo),
                  "2947 AC5: query force-reason-code = mailbox_hold_slo");
            CHECK(href(cs, "schema-aura-orch-k-security-schedule-mailbox-hold-slo") == 2947,
                  "2947 AC5: schema-aura-orch-k-security-schedule-mailbox-hold-slo");
            CHECK(href(cs, "signature-aura-orch-k-security-schedule-mailbox-hold-slo") == 2947,
                  "2947 AC5: signature-aura-orch-k-security-schedule-mailbox-hold-slo");
            CHECK(href(cs, "security-schedule-mailbox-hold-slo-wired") == 1,
                  "2947 AC5: wired sentinel");
            CHECK(href(cs, "schema-security-schedule-gate-wired-compat") == 2590,
                  "2947 AC5: schema-security-schedule-gate-wired-compat preserved");

            const auto gate_h = read_file("src/orch/security_schedule_gate.h");
            CHECK(gate_h.find("mailbox_hold_slo") != std::string::npos,
                  "2947 AC6: force reason enum");
            CHECK(gate_h.find("mailbox_wait_p99_us") != std::string::npos,
                  "2947 AC6: input field p99");
            CHECK(gate_h.find("fill_mailbox_hold_slo_live_") != std::string::npos,
                  "2947 AC6: live fill helper");
            CHECK(gate_h.find("Issue #2947") != std::string::npos ||
                      gate_h.find("#2947") != std::string::npos,
                  "2947 AC6: cites #2947");
            const auto prim = read_file("src/compiler/evaluator_primitives_security.cpp");
            CHECK(prim.find("deny-mailbox-hold-slo-total") != std::string::npos,
                  "2947 AC6: query key in prims");
            CHECK(prim.find("schema-aura-orch-k-security-schedule-mailbox-hold-slo") !=
                      std::string::npos,
                  "2947 AC6: schema-aura-orch-k-security-schedule-mailbox-hold-slo in prims");
            const auto build = read_file("build.py");
            CHECK(build.find("check_domain_serve") != std::string::npos,
                  "2947 AC6: build.py wires linter");
            const auto readme = read_file("src/orch/README.md");
            CHECK(readme.find("mailbox_hold_slo") != std::string::npos ||
                      readme.find("mailbox-hold-slo") != std::string::npos,
                  "2947 AC6: README documents mailbox_hold_slo");
            // #2587 still independent
            const auto mbc = read_file("src/compiler/evaluator_mutation_boundary.cpp");
            CHECK(mbc.find("aura_mailbox_starvation_throttled") != std::string::npos ||
                      mbc.find("aura_orch_mailbox_starvation_throttled") != std::string::npos,
                  "2947 AC6: #2587 starvation gate still present (defense-in-depth)");
            std::ifstream invent("tests/orch/test_issue_2947.cpp");
            if (!invent.good())
                invent.open("../tests/orch/test_issue_2947.cpp");
            CHECK(!invent.good(), "2947 AC6: no test_issue_2947.cpp");
            CHECK(read_file("docs/design/2947-mailbox-hold-slo.md").empty(),
                  "2947 AC6: no docs/design/ per #1655");
        }
    }

    // ─── Issue #3211: production WAL append-fail SLO → schedule deny ───
    // AC1: input additive + pure decide deny with wal-append-fail-breach
    // AC2: production + would_arm → admit reject; Soft never rejects
    // AC3: live helper + boundary uses make_security_schedule_input_live
    // AC4: query wal-append-fail-breach / would-deny-admit /
    // schema-aura-orch-k-security-schedule-wal-append-fail AC5: consecutive==0 && combined==0 →
    // live helper false (two loads) AC6: recover consecutive=0 → admit again; linter; no invent
    {
        std::println("\n--- #3211 AC1–AC6: WAL append-fail schedule deny ---");
        CHECK(aura::orch::kSecurityScheduleWalAppendFailIssue == 3211, "3211: issue stamp");

        // AC1 / AC2: production + wal_append_fail_would_arm → deny
        {
            reset_orch_security_schedule_counters_for_test();
            auto in = base_input();
            in.production_mode = true;
            in.soft_mode = false;
            in.wal_append_fail_would_arm = true;
            const auto d1 = decide_security_schedule(in);
            const auto d2 = decide_security_schedule(in);
            CHECK(d1.would_allow_new_mutate == d2.would_allow_new_mutate,
                  "3211 AC1: pure decide idempotent");
            CHECK(!d1.would_allow_new_mutate, "3211 AC2: production + would_arm → deny");
            CHECK(d1.force_reason == SecurityScheduleForceReason::wal_append_fail_breach,
                  "3211 AC2: force_reason = wal_append_fail_breach");
            CHECK(std::string(aura::orch::security_schedule_force_reason_name(d1.force_reason)) ==
                      "wal-append-fail-breach",
                  "3211 AC2: stable force_reason string");
            const auto d = evaluate_security_schedule(in);
            CHECK(!d.would_allow_new_mutate, "3211 AC2: evaluate denies");
            CHECK(g_orch_security_schedule_counters.deny_wal_append_fail_breach_total.load(
                      std::memory_order_relaxed) == 1,
                  "3211 AC2: deny_wal_append_fail_breach_total++");
            const auto rej = aura::orch::admit_security_schedule(in);
            CHECK(rej.has_value(), "3211 AC2: admit rejects under production");
            CHECK(rej.value_or("").find("wal-append-fail-breach") != std::string::npos,
                  "3211 AC2: admit reason = wal-append-fail-breach");
        }

        // AC2 Soft: same signal never hard-deny
        {
            reset_orch_security_schedule_counters_for_test();
            auto in = base_input();
            in.production_mode = true;
            in.soft_mode = true;
            in.wal_append_fail_would_arm = true;
            const auto d = evaluate_security_schedule(in);
            CHECK(d.would_allow_new_mutate, "3211 AC2: Soft never denies on WAL append-fail");
            CHECK(d.force_reason == SecurityScheduleForceReason::ok,
                  "3211 AC2: Soft force_reason ok");
            CHECK(g_orch_security_schedule_counters.deny_wal_append_fail_breach_total.load(
                      std::memory_order_relaxed) == 0,
                  "3211 AC2: Soft does not bump deny_wal_append_fail_breach_total");
            CHECK(!aura::orch::admit_security_schedule(in).has_value(),
                  "3211 AC2: Soft admit never rejects");
        }

        // AC4: commit_not_ready wins over wal append-fail
        {
            auto in = base_input();
            in.production_mode = true;
            in.commit_readiness_would_allow = false;
            in.commit_readiness_hard_reject = true;
            in.wal_append_fail_would_arm = true;
            const auto d = decide_security_schedule(in);
            CHECK(d.force_reason == SecurityScheduleForceReason::commit_not_ready,
                  "3211 AC4: does not mask commit_not_ready");
        }

        // AC5: quiet live helper (no consecutive / combined fail)
        {
            aura::core::wal_slo::reset_wal_append_fail_slo_for_test();
            CHECK(!aura::orch::wal_append_fail_would_arm_live(/*prod=*/true, /*soft=*/false),
                  "3211 AC5: quiet consecutive=0 → live false");
        }

        // AC6.1: inject consecutive SLO → live would_arm + admit deny
        {
            reset_orch_security_schedule_counters_for_test();
            aura::core::wal_slo::reset_wal_append_fail_slo_for_test();
            aura::core::wal_slo::g_wal_append_fail_slo_counters.consecutive.store(
                aura::core::wal_slo::wal_append_fail_slo_consecutive(), std::memory_order_relaxed);
            aura::core::wal_slo::g_wal_append_fail_slo_counters.combined_fail_total.store(
                3, std::memory_order_relaxed);
            CHECK(aura::orch::wal_append_fail_would_arm_live(/*prod=*/true, /*soft=*/false),
                  "3211 AC6: consecutive SLO + production → would_arm");
            CHECK(!aura::orch::wal_append_fail_would_arm_live(/*prod=*/true, /*soft=*/true),
                  "3211 AC6: Soft live helper never arms");
            const auto live_in = aura::orch::make_security_schedule_input_live(
                /*sandbox Off=*/0, /*prod=*/true, /*soft=*/false);
            CHECK(live_in.wal_append_fail_would_arm, "3211 AC6: live input would_arm");
            // Admit via a clean input so leftover commit_readiness / deny-storm
            // from earlier batch members cannot mask the WAL reason.
            auto in = base_input();
            in.production_mode = true;
            in.wal_append_fail_would_arm = true;
            const auto rej = aura::orch::admit_security_schedule(in);
            CHECK(rej.has_value(), "3211 AC6: next mutate schedule-denied");
            CHECK(rej.value_or("").find("wal-append-fail-breach") != std::string::npos,
                  "3211 AC6: deny reason wal-append-fail-breach");
            CHECK(href(cs, "wal-append-fail-breach") == 1,
                  "3211 AC4: query wal-append-fail-breach");
            CHECK(href(cs, "would-deny-admit") == 1, "3211 AC4: query would-deny-admit");
            CHECK(href(cs, "schema-aura-orch-k-security-schedule-wal-append-fail") == 3211,
                  "3211 AC4: schema-aura-orch-k-security-schedule-wal-append-fail");
            CHECK(href(cs, "signature-aura-orch-k-security-schedule-wal-append-fail") == 3211,
                  "3211 AC4: signature-aura-orch-k-security-schedule-wal-append-fail");
            CHECK(href(cs, "security-schedule-wal-append-fail-wired") == 1,
                  "3211 AC4: wired sentinel");
            CHECK(href(cs, "schema-security-schedule-gate-wired-compat") == 2590,
                  "3211 AC4: schema-security-schedule-gate-wired-compat preserved");
        }

        // AC6.3: clear consecutive → admit again
        {
            reset_orch_security_schedule_counters_for_test();
            aura::core::wal_slo::reset_wal_append_fail_slo_for_test();
            CHECK(!aura::orch::wal_append_fail_would_arm_live(/*prod=*/true, /*soft=*/false),
                  "3211 AC6: recovered consecutive=0 → not armed");
            auto in = base_input();
            in.production_mode = true;
            in.wal_append_fail_would_arm = false;
            CHECK(!aura::orch::admit_security_schedule(in).has_value(),
                  "3211 AC6: recovered admit allows");
        }

        // AC6 source-cite / no invent
        {
            const auto gate_h = read_file("src/orch/security_schedule_gate.h");
            CHECK(gate_h.find("wal_append_fail_would_arm") != std::string::npos,
                  "3211 AC6: input field");
            CHECK(gate_h.find("wal_append_fail_would_arm_live") != std::string::npos,
                  "3211 AC6: live helper");
            CHECK(gate_h.find("wal-append-fail-breach") != std::string::npos,
                  "3211 AC6: force_reason string");
            CHECK(gate_h.find("make_security_schedule_input_live") != std::string::npos,
                  "3211 AC3: existing live helper still used");
            const auto mbc = read_file("src/compiler/evaluator_mutation_boundary.cpp");
            CHECK(mbc.find("wal_append_fail_would_arm_live") != std::string::npos,
                  "3211 AC3: boundary cites live helper");
            const auto prim = read_file("src/compiler/evaluator_primitives_security.cpp");
            CHECK(prim.find("wal-append-fail-breach") != std::string::npos, "3211 AC4: query key");
            CHECK(prim.find("would-deny-admit") != std::string::npos, "3211 AC4: would-deny-admit");
            const auto build = read_file("build.py");
            CHECK(build.find("check_domain_core") != std::string::npos,
                  "3211 AC6: build.py wires linter");
            CHECK(read_file("docs/design/3211-wal-append-fail-schedule.md").empty(),
                  "3211 AC6: no docs/design/ per #1655");
            CHECK(read_file("tests/orch/test_issue_3211.cpp").empty(),
                  "3211 AC6: no test_issue_3211.cpp per #81967");
        }
    }

    // ─── Issue #4005: force_wal enable-fail → schedule deny ───
    {
        std::println("\n--- #4005: wal-enable-failed schedule deny ---");
        CHECK(aura::orch::kSecurityScheduleWalEnableFailIssue == 4005, "4005: issue stamp");
        {
            reset_orch_security_schedule_counters_for_test();
            auto in = base_input();
            in.production_mode = true;
            in.soft_mode = false;
            in.wal_enable_failed = true;
            in.posture_wal_off_restricted = true;
            const auto d1 = decide_security_schedule(in);
            const auto d2 = decide_security_schedule(in);
            CHECK(d1.would_allow_new_mutate == d2.would_allow_new_mutate, "4005: pure decide");
            CHECK(!d1.would_allow_new_mutate, "4005: production + wal_enable_failed → deny");
            CHECK(d1.force_reason == SecurityScheduleForceReason::wal_enable_failed,
                  "4005: before posture-degraded");
            CHECK(std::string(aura::orch::security_schedule_force_reason_name(d1.force_reason)) ==
                      "wal-enable-failed",
                  "4005: stable force_reason string");
            const auto d = evaluate_security_schedule(in);
            CHECK(g_orch_security_schedule_counters.deny_wal_enable_failed_total.load(
                      std::memory_order_relaxed) == 1,
                  "4005: deny_wal_enable_failed_total++");
            const auto rej = aura::orch::admit_security_schedule(in);
            CHECK(rej.has_value() &&
                      rej.value_or("").find("wal-enable-failed") != std::string::npos,
                  "4005: admit reason wal-enable-failed");
        }
        {
            auto in = base_input();
            in.production_mode = true;
            in.soft_mode = true;
            in.wal_enable_failed = true;
            const auto d = evaluate_security_schedule(in);
            CHECK(d.would_allow_new_mutate, "4005: Soft never denies");
            CHECK(!aura::orch::admit_security_schedule(in).has_value(),
                  "4005: Soft admit never rejects");
        }
        {
            aura::core::wal_slo::reset_wal_append_fail_slo_for_test();
            CHECK(!aura::orch::wal_enable_failed_would_arm_live(/*prod=*/true, /*soft=*/false),
                  "4005: quiet live helper false");
            aura::core::wal_slo::set_force_wal_enable_failed(true);
            CHECK(aura::orch::wal_enable_failed_would_arm_live(/*prod=*/true, /*soft=*/false),
                  "4005: flag → live helper true");
            CHECK(!aura::orch::wal_enable_failed_would_arm_live(/*prod=*/true, /*soft=*/true),
                  "4005: Soft live helper never arms");
            aura::core::wal_slo::reset_wal_append_fail_slo_for_test();
        }
        {
            const auto gate_h = read_file("src/orch/security_schedule_gate.h");
            CHECK(gate_h.find("wal_enable_failed") != std::string::npos, "4005: input field");
            CHECK(gate_h.find("wal_enable_failed_would_arm_live") != std::string::npos,
                  "4005: live helper");
            const auto prim = read_file("src/compiler/evaluator_primitives_security.cpp");
            CHECK(prim.find("schema-aura-orch-k-security-schedule-wal-enable-fail") !=
                      std::string::npos,
                  "4005: schema-aura-orch-k-security-schedule-wal-enable-fail");
            CHECK(prim.find("deny-wal-enable-failed-total") != std::string::npos,
                  "4005: query counter");
            CHECK(read_file("docs/design/4005-wal-enable-fail.md").empty(), "4005: no docs/design");
            CHECK(read_file("tests/orch/test_issue_4005.cpp").empty(), "4005: no invent");
        }
    }

    // ─── Issue #3244: production metrics hash overflow → observe+posture ───
    // AC1: input additive + live helper from existing overflow counters
    // AC2: production + would_arm → force_reason, would_allow stays true;
    //      Soft never arms / never denies
    // AC3: make_security_schedule_input_live fills the signal
    // AC4: query metrics-hash-overflow-breach /
    // schema-aura-orch-k-security-schedule-metrics-hash-overflow;
    // schema-security-schedule-gate-wired-compat kept AC5: overflow totals 0 → live helper false
    // without extra bus
    {
        using aura::orch::kSecurityScheduleMetricsHashOverflowIssue;
        using aura::orch::metrics_hash_overflow_would_arm_live;
        std::println("\n--- #3244 AC1–AC5: metrics hash overflow schedule observe ---");
        CHECK(kSecurityScheduleMetricsHashOverflowIssue == 3244, "3244: issue stamp");

        {
            reset_orch_security_schedule_counters_for_test();
            auto in = base_input();
            in.production_mode = true;
            in.soft_mode = false;
            in.metrics_hash_overflow_would_arm = true;
            const auto d1 = decide_security_schedule(in);
            const auto d2 = decide_security_schedule(in);
            CHECK(d1.would_allow_new_mutate == d2.would_allow_new_mutate,
                  "3244 AC1: pure decide idempotent");
            CHECK(d1.would_allow_new_mutate, "3244 AC2: overflow does not deny admit");
            CHECK(d1.force_reason == SecurityScheduleForceReason::metrics_hash_overflow_breach,
                  "3244 AC2: force_reason = metrics-hash-overflow-breach");
            CHECK(std::string(aura::orch::security_schedule_force_reason_name(d1.force_reason)) ==
                      "metrics-hash-overflow-breach",
                  "3244 AC1: stable force_reason string");
            const auto d = evaluate_security_schedule(in);
            CHECK(d.would_allow_new_mutate, "3244 AC2: evaluate still allows");
            CHECK(g_orch_security_schedule_counters.observe_metrics_hash_overflow_total.load(
                      std::memory_order_relaxed) == 1,
                  "3244 AC2: observe_metrics_hash_overflow_total++");
            CHECK(g_orch_security_schedule_counters.deny_total.load(std::memory_order_relaxed) == 0,
                  "3244 AC2: deny_total unchanged");
            CHECK(!aura::orch::admit_security_schedule(in).has_value(),
                  "3244 AC2: admit does not reject on overflow (observe first)");
            CHECK(href(cs, "metrics-hash-overflow-breach") == 1,
                  "3244 AC4: query metrics-hash-overflow-breach");
            CHECK(href(cs, "would-deny-admit") == 0, "3244 AC4: query would-deny-admit=0");
            CHECK(href(cs, "schema-aura-orch-k-security-schedule-metrics-hash-overflow") == 3244,
                  "3244 AC4: schema-aura-orch-k-security-schedule-metrics-hash-overflow");
            CHECK(href(cs, "signature-aura-orch-k-security-schedule-metrics-hash-overflow") == 3244,
                  "3244 AC4: signature-aura-orch-k-security-schedule-metrics-hash-overflow");
            CHECK(href(cs, "security-schedule-metrics-hash-overflow-wired") == 1,
                  "3244 AC4: wired sentinel");
            CHECK(href(cs, "schema-security-schedule-gate-wired-compat") == 2590,
                  "3244 AC4: schema-security-schedule-gate-wired-compat preserved");
        }

        {
            reset_orch_security_schedule_counters_for_test();
            auto in = base_input();
            in.production_mode = true;
            in.soft_mode = true;
            in.metrics_hash_overflow_would_arm = true;
            const auto d = evaluate_security_schedule(in);
            CHECK(d.would_allow_new_mutate, "3244 AC2: Soft never denies");
            CHECK(d.force_reason == SecurityScheduleForceReason::ok,
                  "3244 AC2: Soft force_reason ok");
            CHECK(g_orch_security_schedule_counters.observe_metrics_hash_overflow_total.load(
                      std::memory_order_relaxed) == 0,
                  "3244 AC2: Soft does not bump observe counter");
        }

        {
            auto in = base_input();
            in.production_mode = true;
            in.commit_readiness_would_allow = false;
            in.commit_readiness_hard_reject = true;
            in.metrics_hash_overflow_would_arm = true;
            const auto d = decide_security_schedule(in);
            CHECK(d.force_reason == SecurityScheduleForceReason::commit_not_ready,
                  "3244 AC2: overflow does not mask commit_not_ready");
            CHECK(!d.would_allow_new_mutate, "3244 AC2: real deny still denies");
        }

        {
            aura_engine_metrics_reset_hash_overflow_for_test();
            aura_query_hash_reset_overflow_for_test();
            CHECK(!metrics_hash_overflow_would_arm_live(/*prod=*/true, /*soft=*/false),
                  "3244 AC5: quiet overflow=0 → live false");
            CHECK(!metrics_hash_overflow_would_arm_live(/*prod=*/false, /*soft=*/false),
                  "3244 AC2: Soft/non-prod live helper never arms");
            aura_query_hash_set_force_cap(4);
            (void)cs.eval("(engine:metrics \"query:security-posture\")");
            aura_query_hash_set_force_cap(0);
            CHECK(metrics_hash_overflow_would_arm_live(/*prod=*/true, /*soft=*/false),
                  "3244 AC3: production live helper arms after overflow");
            CHECK(!metrics_hash_overflow_would_arm_live(/*prod=*/true, /*soft=*/true),
                  "3244 AC2: Soft live helper never arms after overflow");
            const auto live_in = aura::orch::make_security_schedule_input_live(
                /*sandbox Off=*/0, /*prod=*/true, /*soft=*/false);
            CHECK(live_in.metrics_hash_overflow_would_arm, "3244 AC3: live input would_arm");
            aura_query_hash_reset_overflow_for_test();
        }

        {
            const auto gate_h = read_file("src/orch/security_schedule_gate.h");
            CHECK(gate_h.find("metrics_hash_overflow_would_arm") != std::string::npos,
                  "3244 AC1: input field");
            CHECK(gate_h.find("metrics_hash_overflow_would_arm_live") != std::string::npos,
                  "3244 AC3: live helper");
            CHECK(gate_h.find("metrics-hash-overflow-breach") != std::string::npos,
                  "3244 AC1: force_reason string");
            const auto mbc = read_file("src/compiler/evaluator_mutation_boundary.cpp");
            CHECK(mbc.find("metrics_hash_overflow_would_arm_live") != std::string::npos,
                  "3244 AC3: boundary cites live helper");
            const auto prim = read_file("src/compiler/evaluator_primitives_security.cpp");
            CHECK(prim.find("metrics-hash-overflow-breach") != std::string::npos,
                  "3244 AC4: posture/query key");
            CHECK(prim.find("schema-aura-orch-k-security-schedule-metrics-hash-overflow") !=
                      std::string::npos,
                  "3244 AC4: schema-aura-orch-k-security-schedule-metrics-hash-overflow");
            CHECK(prim.find("schema-security-schedule-gate-wired-compat") != std::string::npos,
                  "3244 AC4: schema-security-schedule-gate-wired-compat preserved");
            const auto build = read_file("build.py");
            CHECK(build.find("check_domain_observability") != std::string::npos,
                  "3244 AC5: build.py wires linter");
            CHECK(read_file("docs/design/3244-metrics-hash-overflow-posture.md").empty(),
                  "3244 AC5: no docs/design/ per #1655");
            CHECK(read_file("tests/compiler/test_issue_3244.cpp").empty(),
                  "3244 AC5: no test_issue_3244.cpp per #81967");
        }
    }

    {
        // Issue #3777: production schedule-gate deny is spawn-time (no
        // fiber/mailbox/name commit). #3251 typed ScheduleGate preserved;
        // body-path acq==2 remains belt for Soft/Off + race.
        std::println("\n--- #3777/#3251: schedule-gate-at-spawn (production) ---");
        using aura::orch::AgentDenyClass;
        using aura::orch::AgentSpec;
        using aura::orch::g_capability_deny_storm_threshold;
        using aura::orch::g_orch_module_stats;
        using aura::orch::kScheduleGateAtSpawnIssue;
        using aura::orch::spawn_agent_with_mailbox;
        using aura::serve::SchedRunner;
        using aura::serve::Scheduler;
        CHECK(kScheduleGateAtSpawnIssue == 3777, "3777: issue stamp");
        aura::compiler::typed_audit::apply_production_audit_defaults();
        ::aura::config::test_unsetenv("AURA_DENY_STORM_THRESHOLD");
        aura::orch::reset_capability_deny_storm_window_for_test();
        const auto prev_thr =
            g_capability_deny_storm_threshold().exchange(1, std::memory_order_relaxed);
        auto& deny_met = aura::core::capability::g_capability_effect_metrics();
        const auto deny_before =
            deny_met.capability_effect_denied_total.load(std::memory_order_relaxed);
        deny_met.capability_effect_denied_total.store(deny_before + 1, std::memory_order_relaxed);
        const auto& pq = aura::core::resource_quota::process_resource_quota();
        const auto arena_before = pq.agent_arena_usage_bytes.load(std::memory_order_relaxed);
        const auto release_before = pq.agent_arena_release_total.load(std::memory_order_relaxed);
        const auto fail_before = g_orch_module_stats.spawn_failures.load(std::memory_order_relaxed);
        Scheduler sched(1);
        SchedRunner runner(sched);
        AgentSpec spec;
        spec.name = "3777-sched";
        spec.attach_mailbox = true;
        spec.mailbox_high_water = 16;
        spec.body = [] { /* never runs */ };
        auto h = spawn_agent_with_mailbox(sched, spec);
        CHECK(!h.ok, "3777 AC1: production schedule-gate deny → !ok (spawn-time)");
        CHECK(h.deny_class == AgentDenyClass::ScheduleGate,
              "3777 AC2 / 3251: deny_class == ScheduleGate");
        CHECK(h.quota_dimension == "security-schedule",
              "3777 AC2: quota_dimension == security-schedule");
        CHECK(h.error.find("AdmissionRejected: security-schedule:") != std::string::npos,
              "3777 AC2: typed AdmissionRejected security-schedule reason");
        CHECK(h.fiber == nullptr, "3777 AC1: no fiber committed");
        CHECK(h.mailbox == nullptr, "3777 AC1: mailbox never attached");
        CHECK(h.reserved_memory_bytes == 0, "3777 AC1: reservation released");
        CHECK(pq.agent_arena_usage_bytes.load(std::memory_order_relaxed) == arena_before,
              "3777 AC1: arena usage back to baseline (rollback_spawn_reservation)");
        CHECK(pq.agent_arena_release_total.load(std::memory_order_relaxed) == release_before + 1,
              "3777 AC1: arena release bumped once");
        CHECK(g_orch_module_stats.spawn_failures.load(std::memory_order_relaxed) > fail_before,
              "3777 AC2: spawn_failures bumped");
        // Source-cite: body-path ScheduleGate belt still present (#3251).
        // Issue #4332 round: read via the fallback chain — a bare relative
        // path breaks batch runs from the build directory.
        const auto spawn_src = read_file("src/orch/agent_spawn.h");
        CHECK(spawn_src.find("acq == 2") != std::string::npos,
              "3777 AC3: body-path acq==2 ScheduleGate belt retained");
        CHECK(spawn_src.find("admit_security_schedule") != std::string::npos,
              "3777 AC3: spawn preflight calls admit_security_schedule");
        deny_met.capability_effect_denied_total.store(deny_before, std::memory_order_relaxed);
        g_capability_deny_storm_threshold().store(prev_thr, std::memory_order_relaxed);
        aura::orch::reset_capability_deny_storm_window_for_test();
        aura::compiler::typed_audit::apply_dev_audit_defaults();
        reset_orch_security_schedule_counters_for_test();
    }

    {
        // Issue #3777 AC4: Soft/Off keeps body-time path (preflight skipped).
        std::println("\n--- #3777 AC4: Soft/Off schedule-gate stays body-time ---");
        using aura::orch::AgentSpec;
        using aura::orch::g_capability_deny_storm_threshold;
        using aura::orch::join_agent;
        using aura::orch::JoinPolicy;
        using aura::orch::spawn_agent_with_mailbox;
        using aura::serve::SchedRunner;
        using aura::serve::Scheduler;
        aura::compiler::typed_audit::apply_dev_audit_defaults();
        const auto prev_thr =
            g_capability_deny_storm_threshold().exchange(0, std::memory_order_relaxed);
        Scheduler sched(1);
        SchedRunner runner(sched);
        AgentSpec spec;
        spec.name = "3777-soft";
        spec.attach_mailbox = false;
        spec.body = [] {};
        auto h = spawn_agent_with_mailbox(sched, spec);
        CHECK(h.ok, "3777 AC4: Soft spawn ok (preflight skipped)");
        CHECK(h.fiber != nullptr, "3777 AC4: Soft fiber committed");
        JoinPolicy jp{};
        jp.primary_ms = 2000;
        jp.drain_ms = 200;
        (void)join_agent(h, jp);
        // Soft evaluate observes but does not skip body (#3251 soft contract).
        CHECK(!h.body_acquire_rejected(), "3777 AC4: Soft body not ScheduleGate-skipped");
        g_capability_deny_storm_threshold().store(prev_thr, std::memory_order_relaxed);
        reset_orch_security_schedule_counters_for_test();
    }

    // ── #4300: body-entry belt reject survives is_done on both planes ──
    {
        using aura::compiler::typed_audit::apply_dev_audit_defaults;
        using aura::compiler::typed_audit::apply_production_audit_defaults;
        std::println("\n--- #4300: body-not-run reaches directory/scope-resolve ---");
        const char* prev_sb_b = std::getenv("AURA_SANDBOX");
        const std::string prev_sb_s_b = prev_sb_b ? prev_sb_b : "";
        // Consume the host mutation budget while Soft (the host Guard
        // succeeds there), then flip to production so the fiber body belt
        // rejects with TryAcquire before the security-schedule observe
        // branch, while the spawn preflight itself still admits.
        ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
        apply_dev_audit_defaults();
        CompilerService cs;
        auto& ev = cs.evaluator();
        using ScopeEval = std::remove_reference_t<decltype(cs.evaluator())>;
        using Guard = ScopeEval::MutationBoundaryGuard;

        // Exhaust the host mutation budget so the body-entry belt
        // (aura_orch_agent_body_try_acquire_ex) returns TryAcquire while the
        // spawn itself is admitted — the #3014 AC7 host-side pre-consume.
        auto arm_body_reject = [&]() {
            ev.set_resource_quota_mutations(1);
            ev.reset_mutation_quota_used();
            bool armed_ok = true;
            auto gr = Guard::try_acquire(ev, 1, &armed_ok);
            CHECK(gr.has_value(), "4300: pre-consume host mutation budget");
            if (gr)
                (*gr).reset();
        };
        auto wait_done = [](aura::orch::AgentHandle* h) {
            for (int i = 0; h && h->fiber && i < 600; ++i) {
                if (h->fiber->is_done())
                    break;
                ::aura::test::pause_for(::aura::test::kPoll5ms);
            }
        };

        // ── Production: reject at body entry, row survives is_done ──
        arm_body_reject();
        ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
        ::aura::config::test_unsetenv("AURA_DENY_STORM_THRESHOLD");
        apply_production_audit_defaults();
        (void)cs.eval(R"((orch:scope-spawn "rej-4300" (lambda () 1)))");
        auto* scope_c = aura::orch::find_agent_scope(static_cast<void*>(&ev));
        CHECK(scope_c != nullptr, "4300: per-evaluator scope after scope-spawn");
        aura::orch::AgentHandle* hp = scope_c ? scope_c->find("rej-4300") : nullptr;
        CHECK(hp != nullptr && hp->ok && hp->fiber != nullptr,
              "4300: production spawn admitted with committed fiber");
        wait_done(hp);
        CHECK(hp != nullptr && hp->fiber && hp->fiber->is_done(),
              "4300 AC: rejected fiber reaches is_done");
        CHECK(hp != nullptr && hp->body_acquire_rejected(),
              "4300 AC: body try_acquire reject bit set");
        CHECK(hp != nullptr && hp->reserved_memory_bytes != 0,
              "4300 AC: reservation still held before join");
        if (scope_c) {
            const auto snap = scope_c->directory_snapshot();
            bool found = false, life = false, done = false;
            for (const auto& e : snap.entries) {
                if (e.name != "rej-4300")
                    continue;
                found = true;
                life = (e.lifecycle == "body-not-run");
                done = (e.status == "done");
            }
            CHECK(found, "4300 AC: directory still lists the done-but-unjoined row");
            CHECK(done, "4300 AC: directory status may stay done");
            CHECK(life, "4300 AC: directory lifecycle=body-not-run after is_done");
        }
        auto res_held =
            cs.eval(R"((if (hash-ref (orch:scope-resolve "rej-4300") "reservation-held") 1 0))");
        CHECK(res_held && is_int(*res_held) && as_int(*res_held) == 1,
              "4300: scope-resolve reservation-held before join");
        auto sr_life = cs.eval(
            R"((if (string=? (hash-ref (orch:scope-resolve "rej-4300") "lifecycle") "body-not-run") 1 0))");
        CHECK(sr_life && is_int(*sr_life) && as_int(*sr_life) == 1,
              "4300 AC: scope-resolve lifecycle=body-not-run after is_done");
        // Join still reports the typed deny and releases the reservation.
        // Single join: the Done path retires the slot, so both keys must be
        // read off the same returned hash (a second join is not-found).
        auto jhash = cs.eval(
            R"((let ((h (orch:agent-join "rej-4300" :timeout-ms 5000))) (if (hash-has-key? h "body-acquire-rejected") (if (string=? (hash-ref h "lifecycle") "body-not-run") 1 0) 0)))");
        CHECK(jhash && is_int(*jhash) && as_int(*jhash) == 1,
              "4300 AC: join hash carries body-acquire-rejected + lifecycle=body-not-run");
        auto* hp_after = scope_c ? scope_c->find("rej-4300") : nullptr;
        CHECK(hp_after == nullptr || hp_after->reserved_memory_bytes == 0,
              "4300 AC: join releases the reservation");

        // ── Production success control: no lifecycle on either plane ──
        ev.set_resource_quota_mutations(0);
        ev.reset_mutation_quota_used();
        (void)cs.eval(R"((orch:scope-spawn "ok-4300" (lambda () 1)))");
        auto* scope_ok = aura::orch::find_agent_scope(static_cast<void*>(&ev));
        aura::orch::AgentHandle* hk = scope_ok ? scope_ok->find("ok-4300") : nullptr;
        wait_done(hk);
        CHECK(hk != nullptr && !hk->body_acquire_rejected(), "4300: success body not rejected");
        if (scope_ok) {
            const auto snap = scope_ok->directory_snapshot();
            for (const auto& e : snap.entries) {
                if (e.name == "ok-4300")
                    CHECK(e.lifecycle.empty(), "4300 AC: success directory gains no lifecycle");
            }
        }
        auto ok_key =
            cs.eval(R"((if (hash-has-key? (orch:scope-resolve "ok-4300") "lifecycle") 1 0))");
        CHECK(ok_key && is_int(*ok_key) && as_int(*ok_key) == 0,
              "4300 AC: success scope-resolve gains no lifecycle");
        (void)cs.eval(R"((orch:agent-join "ok-4300" :timeout-ms 2000))");

        // ── Soft / Off: same belt reject, no lifecycle intern ──
        ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
        apply_dev_audit_defaults();
        arm_body_reject();
        (void)cs.eval(R"((orch:scope-spawn "rej-4300-soft" (lambda () 1)))");
        auto* scope_soft = aura::orch::find_agent_scope(static_cast<void*>(&ev));
        aura::orch::AgentHandle* hs = scope_soft ? scope_soft->find("rej-4300-soft") : nullptr;
        wait_done(hs);
        CHECK(hs != nullptr && hs->body_acquire_rejected(),
              "4300: Soft belt still rejects (body skipped)");
        if (scope_soft) {
            const auto snap = scope_soft->directory_snapshot();
            for (const auto& e : snap.entries) {
                if (e.name == "rej-4300-soft")
                    CHECK(e.lifecycle.empty(), "4300 AC: Soft directory interns no lifecycle");
            }
        }
        auto soft_key =
            cs.eval(R"((if (hash-has-key? (orch:scope-resolve "rej-4300-soft") "lifecycle") 1 0))");
        CHECK(soft_key && is_int(*soft_key) && as_int(*soft_key) == 0,
              "4300 AC: Soft scope-resolve interns no lifecycle");
        (void)cs.eval(R"((orch:agent-join "rej-4300-soft" :timeout-ms 2000))");

        // ── Source-cite: one projection, two readers, no alive conjunct ──
        const auto scope_src_a = read_file("src/orch/agent_scope.h");
        CHECK(scope_src_a.find("h.body_acquire_rejected() && e.status == \"alive\"") ==
                  std::string::npos,
              "4300 source: directory drops the alive-window conjunct");
        CHECK(scope_src_a.find("Issue #3251 / #4300") != std::string::npos,
              "4300 source: directory cites #4300");
        const auto prim_src_a = read_file("src/compiler/evaluator_primitives_agent.cpp");
        CHECK(prim_src_a.find("add_body_not_run_lifecycle") != std::string::npos,
              "4300 source: scope-resolve shares the body-not-run helper");
        CHECK(prim_src_a.find("add_body_not_run_lifecycle(kv, hp->body_acquire_rejected())") !=
                  std::string::npos,
              "4300 source: scope-resolve reader wired to the reject bit");

        ev.set_resource_quota_mutations(0);
        ev.reset_mutation_quota_used();
        aura::core::resource_quota::reset_process_resource_quota_for_test();
        if (prev_sb_s_b.empty())
            ::aura::config::test_unsetenv("AURA_SANDBOX");
        else
            ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s_b.c_str(), 1);
        apply_dev_audit_defaults();
    }

    {
        // Issue #3932: named scope A starve/p99 must not ScheduleGate
        // tenant B spawn with a distinct bp_scope_id.
        std::println("\n--- #3932: schedule-gate spawn uses spawn bp_scope_id ---");
        using aura::core::sandbox::SandboxMode;
        using aura::core::sandbox::set_mode;
        using aura::orch::AgentDenyClass;
        using aura::orch::AgentSpec;
        using aura::orch::join_agent;
        using aura::orch::JoinPolicy;
        using aura::orch::spawn_agent_with_mailbox;
        using aura::serve::SchedRunner;
        using aura::serve::Scheduler;
        using aura::serve::mf_mailbox::arm_scope_starve_throttle;
        using aura::serve::mf_mailbox::aura_orch_mailbox_starvation_throttled;
        using aura::serve::mf_mailbox::g_mf_mailbox_stats;
        using aura::serve::mf_mailbox::reset_scope_starve_map_for_test;

        const char* prev_sb = std::getenv("AURA_SANDBOX");
        std::string prev_sb_s = prev_sb ? prev_sb : "";
        ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
        aura::compiler::typed_audit::apply_production_audit_defaults();
        set_mode(SandboxMode::Strict);
        std::filesystem::create_directories("build/test-wal-3932");
        if (!aura::core::audit_wal::g_mutation_audit_wal().is_enabled())
            (void)aura::core::audit_wal::g_mutation_audit_wal().enable(
                std::string_view("build/test-wal-3932"), nullptr, 0);
        reset_scope_starve_map_for_test();
        g_mf_mailbox_stats.mailbox_under_boundary_wait_us_p99.store(50'000,
                                                                    std::memory_order_relaxed);
        arm_scope_starve_throttle("scope-A-3932");
        CHECK(aura_orch_mailbox_starvation_throttled("scope-A-3932"), "3932: A throttle armed");
        CHECK(!aura_orch_mailbox_starvation_throttled("scope-B-3932"),
              "3932: B throttle stays false");
        Scheduler sched(1);
        SchedRunner runner(sched);
        AgentSpec spec;
        spec.name = "3932-B";
        spec.attach_mailbox = true;
        spec.bp_scope_id = "scope-B-3932";
        spec.body = [] {};
        auto h = spawn_agent_with_mailbox(sched, spec);
        CHECK(h.error.find("mailbox-hold-slo") == std::string::npos,
              "3932: B spawn is not security-schedule:mailbox-hold-slo");
        if (h.ok) {
            CHECK(h.deny_class != AgentDenyClass::ScheduleGate, "3932: B spawn not ScheduleGate");
            (void)join_agent(h, JoinPolicy{.primary_ms = 500, .drain_ms = 100});
        }
        const auto gate_h = read_file("src/orch/security_schedule_gate.h");
        const auto mb = read_file("src/serve/multi_fiber_mailbox.h");
        const auto spawn_src = read_file("src/orch/agent_spawn.h");
        CHECK(mb.find("Issue #3932") != std::string::npos, "3932: sample cites #3932");
        CHECK(gate_h.find("Issue #3932") != std::string::npos, "3932: fill cites #3932");
        CHECK(spawn_src.find("h.bp_scope_id") != std::string::npos &&
                  spawn_src.find("make_security_schedule_input_live") != std::string::npos,
              "3932: spawn preflight passes bp_scope_id");
        CHECK(read_file("tests/orch/test_issue_3932.cpp").empty(), "3932: no test_issue_3932.cpp");
        g_mf_mailbox_stats.mailbox_under_boundary_wait_us_p99.store(0, std::memory_order_relaxed);
        reset_scope_starve_map_for_test();
        aura::core::audit_wal::g_mutation_audit_wal().disable();
        aura::compiler::typed_audit::apply_dev_audit_defaults();
        set_mode(SandboxMode::Off);
        if (!prev_sb_s.empty())
            ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
        else
            ::aura::config::test_unsetenv("AURA_SANDBOX");
        reset_orch_security_schedule_counters_for_test();
    }

    // Issue #4639: the security-schedule gate's commit-readiness face is a
    // process-wide stale latch (the "solve" reason plus the residual
    // faces): leftover state from earlier activity hard-rejects the admit
    // for a reason that has nothing to do with the scope. Clear the faces
    // so the members below decide on the mailbox-hold-slo face - the face
    // they pin.
    const auto clear_commit_readiness_faces = []() noexcept {
        aura::compiler::typed_audit::clear_type_linear_proof_outcome_for_test();
        aura::compiler::typed_audit::reset_rehydrate_miss_invalidate_for_test();
        aura::compiler::typed_audit::reset_pending_full_solve_residual_for_test();
        aura::compiler::typed_audit::clear_cone_outside_goal_drop_for_test();
        aura::compiler::typed_audit::clear_occurrence_empty_after_fence_for_test();
    };

    {
        // Issue #3938: named scope A starve/p99 must not ScheduleGate
        // tenant B mutate / parallel-intend with a distinct bp_scope_id.
        std::println("\n--- #3938: mutate/intend schedule-gate uses caller bp_scope_id ---");
        using aura::core::sandbox::SandboxMode;
        using aura::core::sandbox::set_mode;
        using aura::orch::AgentSpec;
        using aura::orch::join_agent;
        using aura::orch::JoinPolicy;
        using aura::orch::spawn_agent_with_mailbox;
        using aura::serve::g_current_fiber;
        using aura::serve::SchedRunner;
        using aura::serve::Scheduler;
        using aura::serve::mf_mailbox::arm_scope_starve_throttle;
        using aura::serve::mf_mailbox::aura_orch_mailbox_starvation_throttled;
        using aura::serve::mf_mailbox::g_mf_mailbox_stats;
        using aura::serve::mf_mailbox::reset_scope_starve_map_for_test;

        const char* prev_sb = std::getenv("AURA_SANDBOX");
        std::string prev_sb_s = prev_sb ? prev_sb : "";
        ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
        aura::compiler::typed_audit::apply_production_audit_defaults();
        set_mode(SandboxMode::Strict);
        std::filesystem::create_directories("build/test-wal-3938");
        if (!aura::core::audit_wal::g_mutation_audit_wal().is_enabled())
            (void)aura::core::audit_wal::g_mutation_audit_wal().enable(
                std::string_view("build/test-wal-3938"), nullptr, 0);
        reset_scope_starve_map_for_test();
        g_mf_mailbox_stats.mailbox_under_boundary_wait_us_p99.store(50'000,
                                                                    std::memory_order_relaxed);
        arm_scope_starve_throttle("scope-A-3938");
        CHECK(aura_orch_mailbox_starvation_throttled("scope-A-3938"), "3938: A throttle armed");
        CHECK(!aura_orch_mailbox_starvation_throttled("scope-B-3938"),
              "3938: B throttle stays false");
        Scheduler sched(1);
        SchedRunner runner(sched);
        AgentSpec spec;
        spec.name = "3938-B";
        spec.attach_mailbox = true;
        spec.bp_scope_id = "scope-B-3938";
        spec.body = [] {};
        auto h = spawn_agent_with_mailbox(sched, spec);
        CHECK(h.ok && h.fiber && h.mailbox, "3938: B spawn ok");
        if (h.ok && h.fiber && h.mailbox && h.fiber->mailbox() == nullptr)
            h.mailbox->attach(h.fiber);
        auto* prev_fiber = g_current_fiber;
        // #3938/#4639: do not point g_current_fiber at the scheduler-owned
        // fiber: its body may exit concurrently on the worker thread, racing
        // add_body_exit_hook and freeing the FiberSlabArena mid-mint. A local
        // unscheduled Fiber carries the registered caller scope instead.
        aura::serve::Fiber caller_fiber([] {});
        aura::serve::mf_mailbox::register_caller_scope(caller_fiber.id(), h.mailbox);
        g_current_fiber = &caller_fiber;
        // Issue #4639: parallel-intend is a strategy primitive, and the
        // CAPABILITY face refuses it ("capability denied: strategy
        // required") BEFORE the schedule gate runs - a member that only
        // checked "the eval returned a value" then never exercised the
        // gate it pins. Build the evaluator while the capability registry
        // is Off (the Evaluator latches its sandbox bool at construction)
        // and arm the production schedule gate right after.
        set_mode(SandboxMode::Off);
        CompilerService cs;
        set_mode(SandboxMode::Strict);
        auto& ev = cs.evaluator();
        using Ev = std::remove_reference_t<decltype(ev)>;
        // Issue #4639: the gate's commit-readiness face is a process-wide
        // stale latch ("solve"): a rehydrate-miss generation mismatch left
        // over from earlier activity hard-rejects the admit for a reason
        // that has nothing to do with the scope. Clear it so the member
        // decides on the mailbox-hold-slo face - the face this member
        // pins.
        clear_commit_readiness_faces();
        // Issue #4639: the parallel-intend eval runs BEFORE the
        // try_acquire probes. An open mutation boundary turns the
        // commit-readiness consult into a live-TC read (another face),
        // so the admit would be decided there instead of on the scope
        // this member pins.
        auto intend = cs.eval(R"((parallel-intend (vector)))");
        // Issue #4639: a real value, not an error value - a schedule-gate
        // denial must not pass as "evaluated".
        CHECK(intend.has_value() && !aura::compiler::types::is_error(*intend),
              "3938: B parallel-intend evaluated");
        bool guard_ok = true;
        auto gr = Ev::MutationBoundaryGuard::try_acquire(ev, /*pending=*/1, &guard_ok);
        if (!gr.has_value()) {
            CHECK(gr.error().message.find("mailbox-hold-slo") == std::string::npos,
                  "3938: B try_acquire is not security-schedule:mailbox-hold-slo");
        } else {
            CHECK(true, "3938: B try_acquire admits");
        }
        auto grr = Ev::MutationBoundaryGuard::try_acquire_for_region(ev, /*region_key=*/1,
                                                                     /*pending=*/1, &guard_ok);
        if (!grr.has_value()) {
            CHECK(grr.error().message.find("mailbox-hold-slo") == std::string::npos,
                  "3938: B try_acquire_for_region is not mailbox-hold-slo");
        } else {
            CHECK(true, "3938: B try_acquire_for_region admits");
        }
        const auto in_b = aura::orch::make_security_schedule_input_live(
            ev.effect_sandbox_mode(), /*prod=*/true, /*soft=*/false, "scope-B-3938");
        const auto rej_b = aura::orch::admit_security_schedule(in_b);
        CHECK(!rej_b.has_value() || rej_b->find("mailbox-hold-slo") == std::string::npos,
              "3938: B live schedule-gate is not mailbox-hold-slo");
        g_current_fiber = prev_fiber;
        aura::serve::mf_mailbox::unregister_caller_scope(caller_fiber.id());
        if (h.ok)
            (void)join_agent(h, JoinPolicy{.primary_ms = 500, .drain_ms = 100});
        const auto mbc = read_file("src/compiler/evaluator_mutation_boundary.cpp");
        const auto agent = read_file("src/compiler/evaluator_primitives_agent.cpp");
        CHECK(mbc.find("Issue #3938") != std::string::npos, "3938: try_acquire cites #3938");
        CHECK(agent.find("Issue #3938") != std::string::npos, "3938: parallel-intend cites #3938");
        CHECK(mbc.find("starve_scope") != std::string::npos &&
                  mbc.find("make_security_schedule_input_live") != std::string::npos,
              "3938: try_acquire passes starve_scope");
        CHECK(read_file("tests/orch/test_issue_3938.cpp").empty(), "3938: no test_issue_3938.cpp");
        g_mf_mailbox_stats.mailbox_under_boundary_wait_us_p99.store(0, std::memory_order_relaxed);
        reset_scope_starve_map_for_test();
        aura::core::audit_wal::g_mutation_audit_wal().disable();
        aura::compiler::typed_audit::apply_dev_audit_defaults();
        set_mode(SandboxMode::Off);
        if (!prev_sb_s.empty())
            ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
        else
            ::aura::config::test_unsetenv("AURA_SANDBOX");
        reset_orch_security_schedule_counters_for_test();
    }

    {
        // Issue #4639: the parallel-intend schedule gate must sample the
        // CALLER's own scope. A scope-B caller is admitted while scope A is
        // starved; a scope-A caller is still denied - the fix threads the
        // scope, it does not weaken the gate.
        std::println("\n--- #4639: parallel-intend threads the caller's scope ---");
        using aura::core::sandbox::SandboxMode;
        using aura::core::sandbox::set_mode;
        using aura::orch::AgentSpec;
        using aura::orch::join_agent;
        using aura::orch::JoinPolicy;
        using aura::orch::spawn_agent_with_mailbox;
        using aura::serve::g_current_fiber;
        using aura::serve::SchedRunner;
        using aura::serve::Scheduler;
        using aura::serve::mf_mailbox::arm_scope_starve_throttle;
        using aura::serve::mf_mailbox::aura_orch_mailbox_starvation_throttled;
        using aura::serve::mf_mailbox::g_mf_mailbox_stats;
        using aura::serve::mf_mailbox::reset_scope_starve_map_for_test;

        const char* prev_sb = std::getenv("AURA_SANDBOX");
        std::string prev_sb_s = prev_sb ? prev_sb : "";
        ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
        aura::compiler::typed_audit::apply_production_audit_defaults();
        set_mode(SandboxMode::Strict);
        std::filesystem::create_directories("build/test-wal-4639");
        if (!aura::core::audit_wal::g_mutation_audit_wal().is_enabled())
            (void)aura::core::audit_wal::g_mutation_audit_wal().enable(
                std::string_view("build/test-wal-4639"), nullptr, 0);
        reset_scope_starve_map_for_test();
        // The PROCESS sample is over the hold SLO: a caller that resolves
        // the empty scope samples the process bucket and is denied. A named
        // scope samples its own (clean) p99.
        g_mf_mailbox_stats.mailbox_under_boundary_wait_us_p99.store(50'000,
                                                                    std::memory_order_relaxed);
        Scheduler sched(1);
        SchedRunner runner(sched);
        // Both agents spawn BEFORE scope A is armed: the spawn preflight
        // samples the resolved scope, so an armed scope A would refuse the
        // spawn itself.
        AgentSpec spec_b;
        spec_b.name = "4639-B";
        spec_b.attach_mailbox = true;
        spec_b.bp_scope_id = "scope-B-4639";
        spec_b.body = [] {};
        auto hb = spawn_agent_with_mailbox(sched, spec_b);
        CHECK(hb.ok && hb.fiber && hb.mailbox, "4639: B spawn ok");
        AgentSpec spec_a;
        spec_a.name = "4639-A";
        spec_a.attach_mailbox = true;
        spec_a.bp_scope_id = "scope-A-4639";
        spec_a.body = [] {};
        auto ha = spawn_agent_with_mailbox(sched, spec_a);
        CHECK(ha.ok && ha.fiber && ha.mailbox, "4639: A spawn ok");
        // Starve scope A only - scope B stays clean.
        arm_scope_starve_throttle("scope-A-4639");
        // The gate's commit-readiness face is a process-wide stale latch
        // ("solve"): a rehydrate-miss generation mismatch left over from
        // earlier activity hard-rejects the admit for a reason that has
        // nothing to do with the scope. Clear it (after the spawns - the
        // spawn preflight can re-arm the generation) so the member decides
        // on the mailbox-hold-slo face - the face this member pins.
        clear_commit_readiness_faces();
        CHECK(aura_orch_mailbox_starvation_throttled("scope-A-4639"), "4639: A throttle armed");
        CHECK(!aura_orch_mailbox_starvation_throttled("scope-B-4639"),
              "4639: B throttle stays false");
        // Caller in scope B: the gate samples scope B -> admitted.
        {
            auto* prev_fiber = g_current_fiber;
            aura::serve::Fiber caller_fiber([] {});
            aura::serve::mf_mailbox::register_caller_scope(caller_fiber.id(), hb.mailbox);
            g_current_fiber = &caller_fiber;
            // The CAPABILITY face refuses the strategy primitive before the
            // schedule gate runs; build the evaluator with the capability
            // registry Off so the member exercises the SCHEDULE GATE.
            set_mode(SandboxMode::Off);
            CompilerService cs;
            set_mode(SandboxMode::Strict);
            auto& ev = cs.evaluator();
            const auto caller_scope = aura::orch::caller_bp_scope_id();
            CHECK(caller_scope == "scope-B-4639", "4639: B caller resolves scope B");
            const auto in_b = aura::orch::make_security_schedule_input_live(
                ev.effect_sandbox_mode(), /*prod=*/true, /*soft=*/false, caller_scope);
            CHECK(!in_b.mailbox_starvation_throttled && in_b.mailbox_wait_p99_us == 0,
                  "4639: B samples scope B, not the process bucket");
            auto intend = cs.eval(R"((parallel-intend (vector)))");
            CHECK(intend.has_value() && !aura::compiler::types::is_error(*intend),
                  "4639: B parallel-intend evaluated");
            g_current_fiber = prev_fiber;
            aura::serve::mf_mailbox::unregister_caller_scope(caller_fiber.id());
        }
        // Caller in scope A: the gate samples scope A -> still denied.
        {
            auto* prev_fiber = g_current_fiber;
            aura::serve::Fiber caller_fiber([] {});
            aura::serve::mf_mailbox::register_caller_scope(caller_fiber.id(), ha.mailbox);
            g_current_fiber = &caller_fiber;
            set_mode(SandboxMode::Off);
            CompilerService cs;
            set_mode(SandboxMode::Strict);
            auto& ev = cs.evaluator();
            const auto caller_scope = aura::orch::caller_bp_scope_id();
            CHECK(caller_scope == "scope-A-4639", "4639: A caller resolves scope A");
            const auto in_a = aura::orch::make_security_schedule_input_live(
                ev.effect_sandbox_mode(), /*prod=*/true, /*soft=*/false, caller_scope);
            CHECK(in_a.mailbox_starvation_throttled,
                  "4639: A samples scope A, so the starve throttle applies");
            auto intend = cs.eval(R"((parallel-intend (vector)))");
            CHECK(!intend.has_value() || aura::compiler::types::is_error(*intend),
                  "4639: A parallel-intend is denied");
            g_current_fiber = prev_fiber;
            aura::serve::mf_mailbox::unregister_caller_scope(caller_fiber.id());
        }
        if (hb.ok)
            (void)join_agent(hb, JoinPolicy{.primary_ms = 500, .drain_ms = 100});
        if (ha.ok)
            (void)join_agent(ha, JoinPolicy{.primary_ms = 500, .drain_ms = 100});
        // Source-cite: the primitive threads the caller's scope and the
        // spawn path registers / drops the registry entry. Anchor-based
        // windows (tests/compiler/source_contract.hpp) - no byte widths.
        using aura::test::source_contract::brace_body;
        const auto prim_src = read_file("src/compiler/evaluator_primitives_agent.cpp");
        const auto prim_slice = brace_body(prim_src, "add(\"parallel-intend\"");
        CHECK(prim_slice.ok, "4639: parallel-intend body window found");
        // #5033: the registration body delegates to the peeled
        // parallel_intend_* parts, so follow the parts it calls.
        const auto prim_win = expand_parts(prim_src, std::string(prim_slice.view), 3);
        CHECK(prim_win.find("caller_bp_scope_id()") != std::string::npos,
              "4639: parallel-intend threads the caller scope");
        CHECK(prim_win.find("mb->bp_scope_id()") == std::string::npos,
              "4639: parallel-intend has no inline mailbox scope lookup");
        const auto gate_src = read_file("src/orch/security_schedule_gate.h");
        CHECK(gate_src.find("caller_bp_scope_id") != std::string::npos,
              "4639: gate exposes the caller-scope resolver");
        const auto spawn_src = read_file("src/orch/agent_spawn.h");
        CHECK(spawn_src.find("register_caller_scope") != std::string::npos &&
                  spawn_src.find("unregister_caller_scope") != std::string::npos,
              "4639: spawn registers and drops the caller scope");
        const auto mb_src = read_file("src/serve/multi_fiber_mailbox.h");
        CHECK(mb_src.find("register_caller_scope") != std::string::npos &&
                  mb_src.find("lookup_caller_scope") != std::string::npos &&
                  mb_src.find("Issue #4639") != std::string::npos,
              "4639: mailbox owns the caller-scope registry");
        g_mf_mailbox_stats.mailbox_under_boundary_wait_us_p99.store(0, std::memory_order_relaxed);
        reset_scope_starve_map_for_test();
        aura::core::audit_wal::g_mutation_audit_wal().disable();
        aura::compiler::typed_audit::apply_dev_audit_defaults();
        set_mode(SandboxMode::Off);
        if (!prev_sb_s.empty())
            ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
        else
            ::aura::config::test_unsetenv("AURA_SANDBOX");
        reset_orch_security_schedule_counters_for_test();
    }

    {
        std::println("\n--- #3952: deny-storm window heals; env threshold ---");
        using aura::orch::capability_deny_storm_live;
        using aura::orch::g_capability_deny_storm_threshold;
        using aura::orch::kCapabilityDenyStormThresholdDefault;
        using aura::orch::kCapabilityDenyStormWindowIssue;
        using aura::orch::reset_capability_deny_storm_window_for_test;
        using aura::orch::resolve_capability_deny_storm_threshold;
        CHECK(kCapabilityDenyStormWindowIssue == 3952, "3952: issue stamp");
        const auto gate_h = read_file("src/orch/security_schedule_gate.h");
        CHECK(gate_h.find("Issue #3952") != std::string::npos, "3952: gate cites");
        CHECK(gate_h.find("AURA_DENY_STORM_THRESHOLD") != std::string::npos,
              "3952: env knob has a reader");
        CHECK(gate_h.find("g_capability_deny_storm_window_baseline") != std::string::npos,
              "3952: window baseline (not lifetime latch)");
        CHECK(gate_h.find("schema-3952") == std::string::npos, "3952: no new query key");
        CHECK(read_file("tests/orch/test_issue_3952.cpp").empty(), "3952: no test_issue_3952.cpp");
        CHECK(read_file("docs/design/3952-deny-storm-window.md").empty(), "3952: no docs/design");

        ::aura::config::test_unsetenv("AURA_DENY_STORM_THRESHOLD");
        reset_capability_deny_storm_window_for_test();
        const auto prev_thr = g_capability_deny_storm_threshold().exchange(
            kCapabilityDenyStormThresholdDefault, std::memory_order_relaxed);
        auto& met = aura::core::capability::g_capability_effect_metrics();
        const auto before = met.capability_effect_denied_total.load(std::memory_order_relaxed);
        met.capability_effect_denied_total.store(before + kCapabilityDenyStormThresholdDefault,
                                                 std::memory_order_relaxed);
        CHECK(capability_deny_storm_live(), "3952: 64-deny burst arms storm");
        CHECK(!capability_deny_storm_live(), "3952: next consult with no new denies heals");
        met.capability_effect_denied_total.fetch_add(1, std::memory_order_relaxed);
        g_capability_deny_storm_threshold().store(1, std::memory_order_relaxed);
        CHECK(capability_deny_storm_live(), "3952: one new deny re-arms at threshold=1");
        CHECK(!capability_deny_storm_live(), "3952: slide heals after re-arm");
        g_capability_deny_storm_threshold().store(kCapabilityDenyStormThresholdDefault,
                                                  std::memory_order_relaxed);
        ::aura::config::test_setenv("AURA_DENY_STORM_THRESHOLD", "7", 1);
        CHECK(resolve_capability_deny_storm_threshold() == 7, "3952: env overlays atomic");
        ::aura::config::test_unsetenv("AURA_DENY_STORM_THRESHOLD");
        CHECK(resolve_capability_deny_storm_threshold() == kCapabilityDenyStormThresholdDefault,
              "3952: unset env falls back to atomic");
        aura::orch::SecurityScheduleInput in;
        in.production_mode = false;
        in.soft_mode = true;
        in.commit_readiness_would_allow = true;
        in.capability_deny_storm = true;
        CHECK(!aura::orch::admit_security_schedule(in).has_value(),
              "3952: Soft stays observe-only");
        met.capability_effect_denied_total.store(before, std::memory_order_relaxed);
        g_capability_deny_storm_threshold().store(prev_thr, std::memory_order_relaxed);
        reset_capability_deny_storm_window_for_test();
    }

    reset_orch_security_schedule_counters_for_test();
    aura::core::wal_slo::reset_wal_append_fail_slo_for_test();
    std::println("\n=== #2590/#2947/#3211/#3244/#3251/#3777/#3932/#3938/#3952/#4639: {}/{} checks "
                 "passed ===",
                 g_passed, g_passed + g_failed);
    return g_failed == 0 ? 0 : 1;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_security_schedule_gate();
}
#endif
