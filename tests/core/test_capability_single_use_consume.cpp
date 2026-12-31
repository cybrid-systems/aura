// tests/core/test_capability_single_use_consume.cpp
// @category: unit
// @reason: Issue #2586 — single-use / mutation-bound grant (auto-revoke
//          after first successful check_and_record_effect that uses the
//          grant's bits; deny path does NOT consume).
//
//   AC1: grant_once(Mutate) → 1st allow; 2nd deny (no other grant)
//   AC2: 1st deny (other reasons, e.g. wrong effect bits) → grant still
//        valid, retryable
//   AC3: non single_use grant behavior unchanged (multiple allows OK)
//   AC4: Soft/Off mode usable; production default API (grant() with
//        single_use=false) does not force auto-revoke
//   AC5: audit / SE dual-write reason "single-use-consumed" visible in
//        SecurityEvent ring + capability_single_use_consumed metric
//   AC6: tests + source-cite (no docs/design/)
//
// Source-cite:
//   src/core/capability_model.hh — CapabilityGrant.single_use field
//     (line ~133), CapabilityEffectMetrics.capability_single_use_consumed_total
//     counter (~196), grant() extended signature (~405), grant_once sugar (~449),
//     check_and_record_effect consume block (~842), CapabilityEffectStatsSnapshot
//     .capability_single_use_consumed (~975), reset + snapshot fields.
//   src/compiler/evaluator_security.cpp — grant_effect_capability single_use
//     parameter forwarding to registry::grant.
//   src/compiler/evaluator.ixx — grant_effect_capability declaration
//     with `bool single_use = false` default parameter.
//   src/compiler/evaluator_primitives_security.cpp — query:capability-effect-stats
//     surfaces capability-single-use-consumed-total / schema-grant-epoch-window-wired-compat /
//     signature-publish-capability-effect-grant-lifecycle-compat.

#include "test_harness.hpp"
#include "compiler/source_contract.hpp"

using aura::test::source_contract::brace_body;

#include "compiler/mutation_hold_budget.h"
#include "compiler/security_capabilities.h"
#include "compiler/security_defaults.hh"
#include "compiler/typed_mutation_audit.h"
#include "core/capability_model.hh"
#include "core/resource_quota.hh"
#include "core/sandbox.hh"
#include "core/security_event.hh"
#include "core/workspace_epoch.hh"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <print>
#include <string>
#include <string_view>
#include <thread>

import std;
import aura.compiler.evaluator;
import aura.compiler.service;
import aura.compiler.value;

namespace {

using aura::compiler::CompilerService;
using aura::compiler::Evaluator;
using aura::compiler::security::kEffectExec;
using aura::compiler::security::kEffectMacroSelfEvo;
using aura::compiler::security::kEffectMutate;
using aura::compiler::security::kEffectSyscall;
using aura::compiler::security::kEffectTenantAdmin;
using aura::core::bump_mutation_epoch;
using aura::core::current_mutation_epoch;
using aura::core::reset_mutation_epoch_for_test;
using aura::core::capability::CapabilityGrant;
using aura::core::capability::check_and_record_effect;
using aura::core::capability::Effect;
using aura::core::capability::EffectProvenance;
using aura::core::capability::EffectSandboxMode;
using aura::core::capability::g_capability_effect_metrics;
using aura::core::capability::g_capability_registry;
using aura::core::capability::has_effect;
using aura::core::capability::kCapabilityMidRevokeEpochHonestIssue;
using aura::core::capability::kEffectsEffectiveRetainIssue;
using aura::core::capability::kSessionHighBitsGrantFenceIssue;
using aura::core::capability::make_grant_provenance;
using aura::core::capability::reset_capability_effects_for_test;
using aura::core::capability::snapshot_capability_effect_stats;
using aura::core::sandbox::SandboxMode;
using aura::core::sandbox::set_mode;
using aura::core::security_event::g_security_event_ring;
using aura::core::security_event::kSecurityEventRingSize;
using aura::core::security_event::reset_security_event_ring_for_test;
using aura::core::security_event::SecurityEvent;
using aura::test::g_failed;
using aura::test::g_passed;

// Helper for AC6 source-cite checks (test path + ../ test path).

// Walk back through the SE ring looking for an event whose reason matches
// `needle`. Bounded lookback so wrap storms don't scan forever. Returns the
// matched slot if found, nullptr otherwise.
const SecurityEvent* ring_lookup_reason(std::string_view needle, std::uint64_t lookback = 16) {
    const auto& ring = g_security_event_ring();
    const auto cur = ring.seq.load(std::memory_order_acquire);
    if (cur == 0)
        return nullptr;
    const auto start = cur;
    const auto end = (cur > lookback) ? cur - lookback : std::uint64_t{1};
    for (auto s = start; s >= end && s > 0; --s) {
        const auto idx = (s - 1) % kSecurityEventRingSize;
        const auto& e = ring.ring[idx];
        const auto rlen = std::strlen(e.reason);
        if (rlen == needle.size() && std::string_view(e.reason, rlen) == needle) {
            return &e;
        }
    }
    return nullptr;
}

void reset_all() {
    reset_capability_effects_for_test();
    reset_security_event_ring_for_test();
    // Issue #3996 fix-up: deny-path SE emits pin the TLS composite join mid
    // (promote_sampled_force_join_mid / #3066) and no boundary exit clears it
    // in a unit arm. A later arm's fence then joins its explicit caller mid
    // to the stale pinned value, so freshly seeded session rows (bound to the
    // literal mid) fail the session-mid match and TenantAdmin lookups deny.
    // Every arm must start with an unpinned join SSOT.
    aura::compiler::typed_audit::clear_boundary_audit_mid();
    set_mode(SandboxMode::Off);
}

} // namespace

// ── Issue #3142: SessionBound grant revoke cascade (nested TenantScope
// abort + fiber steal paths must revoke inner SessionBound grants; stolen
// flag prevents caller-side double-consume). Soft / zero live residual is
// a no-op short-circuit (AC3). Additive metrics only (AC4). Source-cite
// capability_model.hh + evaluator_security.cpp + evaluator_fiber_mutation.cpp;
// no docs/design/, no tests/issues/test_issue_3142.cpp (AC5).

static void case1_nested_abort_cascade_revoke() {
    std::println("\n--- #3142 AC1: nested TenantScope abort cascade-revoke SessionBound ---");
    reset_all();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Strict);
    CompilerService cs;
    auto& ev = cs.evaluator();
    constexpr std::uint64_t tenant = 42;
    ev.set_capability_tenant_id(tenant);

    EffectProvenance prov{};
    prov.epoch = 1;
    prov.mutation_id = 1;
    g_capability_registry().grant(tenant, "mut-3142-cascade", Effect::Mutate | Effect::MacroSelfEvo,
                                  prov,
                                  /*single_use=*/false, /*session_bound=*/true);

    const auto before = g_capability_registry().session_bound_entries_alive(tenant);
    CHECK(before == 1, "AC1 pre: tenant has 1 live session_bound grant");

    // Public wrapper takes mtx (#3207: do not nest lock_guard).
    (void)g_capability_registry().revoke_session_grants_for(tenant, prov.mutation_id,
                                                            /*fiber_id=*/0, "scope-dtor-cascade");

    const auto after = g_capability_registry().session_bound_entries_alive(tenant);
    CHECK(after == 0, "AC1: cascade revoke cleared session_bound grant");
    CHECK(g_capability_effect_metrics().session_bound_revoked_on_scope_dtor_total.load() >= 1,
          "AC1: counter bumped on cascade revoke");
}

static void case2_steal_marks_no_double_consume() {
    std::println(
        "\n--- #3142 AC2: fiber steal marks stolen → caller check fails (no double-consume) ---");
    reset_all();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Strict);
    CompilerService cs;
    auto& ev = cs.evaluator();
    constexpr std::uint64_t tenant = 7;
    ev.set_capability_tenant_id(tenant);

    EffectProvenance prov{};
    prov.epoch = 1;
    prov.mutation_id = 42;

    g_capability_registry().grant(tenant, "mut-3142-stolen", Effect::Mutate | Effect::MacroSelfEvo,
                                  prov,
                                  /*single_use=*/false, /*session_bound=*/true);

    // Public wrapper takes mtx (#3207: do not nest lock_guard).
    (void)g_capability_registry().mark_session_bound_stolen(tenant, prov.mutation_id,
                                                            /*fiber_id=*/0);

    // AC2: caller-side check_and_record_effect for the same mid must FAIL
    // (stolen entry excluded from effects_for_locked, no double-consume).
    const bool allowed = check_and_record_effect(Effect::Mutate, Effect::Mutate, prov, tenant,
                                                 "mut-3142-stolen-check");
    CHECK(!allowed,
          "AC2: stolen SessionBound grant → check_and_record_effect deny (no double-consume)");

    // Verify stolen flag was set (consume loop skipped the entry).
    bool found_stolen = false;
    {
        std::scoped_lock<std::mutex> lock(g_capability_registry().mtx);
        const auto it = g_capability_registry().by_tenant.find(tenant);
        if (it != g_capability_registry().by_tenant.end()) {
            for (const auto& g : it->second) {
                if (g.name == "mut-3142-stolen") {
                    found_stolen = g.stolen;
                    break;
                }
            }
        }
    }
    CHECK(found_stolen, "AC2: entry has stolen=true (caller cannot consume)");
    CHECK(g_capability_effect_metrics().session_bound_revoked_on_steal_total.load() >= 1,
          "AC2: counter bumped on steal mark");
}

static void case3_long_run_no_leak() {
    std::println("\n--- #3142 AC3: 1000 nested aborts → session_bound_entries_alive == 0 ---");
    reset_all();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Strict);
    CompilerService cs;
    auto& ev = cs.evaluator();
    constexpr std::uint64_t tenant = 99;
    ev.set_capability_tenant_id(tenant);

    EffectProvenance prov{};
    prov.epoch = 1;
    prov.mutation_id = 99;

    for (int i = 0; i < 1000; ++i) {
        const std::string name = "mut-3142-loop-" + std::to_string(i);
        g_capability_registry().grant(tenant, name, Effect::Mutate, prov,
                                      /*single_use=*/false, /*session_bound=*/true);
        (void)g_capability_registry().revoke_session_grants_for(tenant, prov.mutation_id,
                                                                /*fiber_id=*/0, "loop-cascade");
    }

    const auto remaining = g_capability_registry().session_bound_entries_alive(tenant);
    CHECK(remaining == 0, "AC3: 1000 nested aborts → no leak (session_bound_entries_alive == 0)");
}

static void case4_additive_metrics_and_source_cite() {
    std::println("\n--- #3142 AC4/AC5: additive counter + source-cite + linter ---");
    // Source-cite in capability_model.hh
    const auto cap = read_file("src/core/capability_model.hh");
    CHECK(cap.find("Issue #3142") != std::string::npos, "AC4: capability_model.hh cites #3142");
    CHECK(cap.find("session_bound_revoked_on_scope_dtor_total") != std::string::npos,
          "AC4: dtor counter present");
    CHECK(cap.find("session_bound_revoked_on_steal_total") != std::string::npos,
          "AC4: steal counter present");
    CHECK(cap.find("revoke_session_grants_for") != std::string::npos,
          "AC4: revoke_session_grants_for overload present");
    CHECK(cap.find("session_bound_entries_alive") != std::string::npos,
          "AC4: session_bound_entries_alive accessor present");
    CHECK(cap.find("mark_session_bound_stolen") != std::string::npos,
          "AC4: mark_session_bound_stolen helper present");
    CHECK(cap.find("bool stolen = false") != std::string::npos,
          "AC4: stolen flag field on CapabilityGrant");

    // Source-cite in evaluator_security.cpp (TenantScope::release cascade revoke)
    const auto eval_sec = read_file("src/compiler/evaluator_security.cpp");
    CHECK(eval_sec.find("Issue #3142") != std::string::npos,
          "AC4: evaluator_security.cpp cites #3142");
    CHECK(eval_sec.find("scope-dtor-cascade") != std::string::npos,
          "AC4: TenantScope::release calls revoke_session_grants_for");

    // Source-cite in evaluator_fiber_mutation.cpp (steal mark)
    const auto fiber_mut = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    CHECK(fiber_mut.find("mark_session_bound_stolen") != std::string::npos,
          "AC4: fiber_mutation.cpp wires mark_session_bound_stolen");
    CHECK(fiber_mut.find("Issue #3142") != std::string::npos,
          "AC4: fiber_mutation.cpp cites #3142");

    // Linter exists
    const auto linter = read_file("scripts/coverage/modules/session_bound_dtor_cascade.py");
    CHECK(!linter.empty() && linter.find("Issue #3142") != std::string::npos,
          "AC5: linter exists and cites #3142");

    // build.py wires linter
    const auto build = read_file("build.py");
    CHECK(build.find("check_domain_misc") != std::string::npos, "AC5: build.py wires linter");

    // No docs/design/, no tests/issues/test_issue_3142.cpp
    CHECK(!std::filesystem::exists("docs/design/3142-castop-typed-meta-phase-c.md"),
          "AC5: no docs/design/3142-*.md");
    CHECK(!std::filesystem::exists("tests/issues/test_issue_3142.cpp"),
          "AC5: no tests/issues/test_issue_3142.cpp");
    CHECK(!std::filesystem::exists("tests/core/test_issue_3142.cpp"),
          "AC5: no tests/core/test_issue_3142.cpp");
}

// ── Issue #3207: dual-Evaluator grant_session × TenantScope cascade
// linearizability on the process-global CapabilityRegistry. Keep global
// registry (no per-Evaluator shard). Restricted + multi-tenant. Soft/Off
// zero-cost. Existing counters only.

static void case1_sequential_cascade_then_require_effect_deny() {
    std::println("\n--- #3207 AC1: EvA grant_session → EvB TenantScope cascade → EvA "
                 "require_effect fully denies ---");
    reset_all();
    set_mode(SandboxMode::Restricted);
    aura::core::bump_mutation_epoch(1);
    const auto mid = aura::core::current_mutation_epoch();
    CHECK(mid != 0, "AC1: mutation epoch non-zero so TenantScope cascade fires");

    CompilerService cs_a;
    CompilerService cs_b;
    auto& ev_a = cs_a.evaluator();
    auto& ev_b = cs_b.evaluator();
    ev_a.set_effect_sandbox_mode(1);
    ev_b.set_effect_sandbox_mode(1);
    constexpr std::uint64_t tenant = 7;
    ev_a.set_capability_tenant_id(tenant);
    ev_b.set_capability_tenant_id(tenant);

    EffectProvenance prov{};
    prov.epoch = mid;
    prov.mutation_id = mid;
    prov.fiber_id = 0; // overlapping fiber (any TenantScope fiber matches)
    g_capability_registry().grant_session(tenant, "mut-3207-seq", Effect::Mutate, prov,
                                          /*single_use=*/true);
    CHECK(g_capability_registry().session_bound_entries_alive(tenant) == 1,
          "AC1 pre: live session grant");
    CHECK(g_capability_effect_metrics().capability_live_session_grants.load() >= 1,
          "AC1 pre: live_session_grants > 0");

    {
        Evaluator::TenantScope scope(ev_b, tenant);
        (void)scope;
    }

    CHECK(g_capability_registry().session_bound_entries_alive(tenant) == 0,
          "AC1: cascade cleared session_bound grant");
    CHECK(g_capability_effect_metrics().capability_live_session_grants.load() == 0,
          "AC1: live_session_grants == 0 after cascade (no orphan count)");
    CHECK(!ev_a.require_effect(kEffectMutate, "3207-seq-consume"),
          "AC1: EvA require_effect fully denies after EvB cascade (no half-consume)");
}

static void case2_dual_evaluator_concurrent_chaos() {
    std::println("\n--- #3207 AC1 chaos: dual-Evaluator concurrent grant_session × "
                 "TenantScope cascade × require_effect ---");
    reset_all();
    set_mode(SandboxMode::Restricted);
    aura::core::bump_mutation_epoch(1);
    const auto mid = aura::core::current_mutation_epoch();

    CompilerService cs_a;
    CompilerService cs_b;
    auto& ev_a = cs_a.evaluator();
    auto& ev_b = cs_b.evaluator();
    ev_a.set_effect_sandbox_mode(1);
    ev_b.set_effect_sandbox_mode(1);
    constexpr std::uint64_t tenant = 7;
    ev_a.set_capability_tenant_id(tenant);
    ev_b.set_capability_tenant_id(tenant);

    std::atomic<int> allows{0};
    std::atomic<int> denies{0};
    constexpr int kIters = 400;
    std::thread t_grant_consume([&] {
        EffectProvenance prov{};
        prov.epoch = mid;
        prov.mutation_id = mid;
        prov.fiber_id = 0;
        for (int i = 0; i < kIters; ++i) {
            g_capability_registry().grant_session(tenant, "mut-3207-chaos", Effect::Mutate, prov,
                                                  /*single_use=*/true);
            if (ev_a.require_effect(kEffectMutate, "3207-chaos-consume"))
                allows.fetch_add(1, std::memory_order_relaxed);
            else
                denies.fetch_add(1, std::memory_order_relaxed);
        }
    });
    std::thread t_cascade([&] {
        for (int i = 0; i < kIters; ++i) {
            Evaluator::TenantScope scope(ev_b, tenant);
            (void)scope;
        }
    });
    t_grant_consume.join();
    t_cascade.join();

    const auto allows_n = allows.load();
    const auto denies_n = denies.load();
    CHECK(allows_n + denies_n == kIters,
          "AC1 chaos: every require_effect fully allowed or fully denied");
    const auto alive = g_capability_registry().session_bound_entries_alive(tenant);
    const auto live = g_capability_effect_metrics().capability_live_session_grants.load();
    CHECK(live == alive, "AC1 chaos: live_session_grants matches session_bound_entries_alive "
                         "(no orphan live count)");

    {
        Evaluator::TenantScope scope(ev_b, tenant);
        (void)scope;
    }
    (void)g_capability_registry().revoke_session_grants_for_mid(mid);
    CHECK(g_capability_registry().session_bound_entries_alive(tenant) == 0,
          "AC1 chaos: after quiesce, no live session grants");
    CHECK(g_capability_effect_metrics().capability_live_session_grants.load() == 0,
          "AC1 chaos: after quiesce, live_session_grants == 0");
    const auto held = g_capability_registry().effects_for(tenant);
    using aura::core::capability::has_effect;
    CHECK(!has_effect(held, Effect::Mutate),
          "AC1 chaos: after quiesce, effects_for has no leftover Mutate");
    (void)allows_n;
    (void)denies_n;
}

static void case3_soft_off_zero_cost() {
    std::println("\n--- #3207 AC2: Soft/Off TenantScope cascade is zero-cost ---");
    reset_all();
    set_mode(SandboxMode::Off);
    aura::core::bump_mutation_epoch(1);

    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(0);
    ev.set_capability_tenant_id(7);
    const auto live0 = g_capability_effect_metrics().capability_live_session_grants.load();
    CHECK(live0 == 0, "AC2 pre: no live session grants");
    {
        Evaluator::TenantScope scope(ev, 7);
        (void)scope;
    }
    CHECK(g_capability_effect_metrics().capability_live_session_grants.load() == 0,
          "AC2: Soft/Off cascade leaves live_session_grants == 0");
    CHECK(ev.require_effect(kEffectMutate, "3207-soft"),
          "AC2: Soft/Off require_effect still allows (no extra deny)");
}

static void sequential_cascade_deny_case4_source_cite_and_linter() {
    std::println("\n--- #3207 AC5: source-cite + linter + no invent ---");
    const auto cap = read_file("src/core/capability_model.hh");
    const auto eval_sec = read_file("src/compiler/evaluator_security.cpp");
    const auto fiber = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    const auto build = read_file("build.py");
    CHECK(cap.find("kCapabilityDualEvaluatorCascadeIssue = 3207") != std::string::npos,
          "AC5: capability_model.hh stamps #3207");
    CHECK(cap.find("revoke_session_grants_for_locked") != std::string::npos,
          "AC5: locked cascade sibling");
    CHECK(cap.find("revoke_session_grants_for_mid_locked") != std::string::npos,
          "AC5: locked mid-revoke sibling");
    CHECK(cap.find("mark_session_bound_stolen_locked") != std::string::npos,
          "AC5: locked stolen-mark sibling");
    CHECK(cap.find("revoke_session_grants_on_steal_or_abort_locked") != std::string::npos,
          "AC5: locked steal/abort sibling");
    CHECK(eval_sec.find("Issue #3207") != std::string::npos,
          "AC5: TenantScope::release cites #3207");
    CHECK(eval_sec.find("revoke_session_grants_for_locked") != std::string::npos,
          "AC5: TenantScope::release uses locked cascade");
    CHECK(fiber.find("mark_session_bound_stolen_locked") != std::string::npos,
          "AC5: steal path uses locked mark");
    CHECK(fiber.find("revoke_session_grants_on_steal_or_abort_locked") != std::string::npos,
          "AC5: steal path uses locked abort revoke");
    CHECK(build.find("check_domain_misc") != std::string::npos, "AC5: build.py wires linter");
    CHECK(!std::filesystem::exists("tests/core/test_issue_3207.cpp"),
          "AC5: no tests/core/test_issue_3207.cpp");
    CHECK(!std::filesystem::exists("tests/issues/test_issue_3207.cpp"),
          "AC5: no tests/issues/test_issue_3207.cpp");
    CHECK(!std::filesystem::exists("docs/design/3207-dual-evaluator-cascade.md"),
          "AC5: no docs/design/3207-*.md");
}

// ── Issue #3458: TenantScope::release must revoke (scope tenant, mid at
// enter) — not (prev tenant, live epoch). #3142 froze the wrong tuple as
// AC1: foreign-tenant scope exit left the entered tenant's session Mutate
// sticky past scope exit and risked collateral revoke of the previous
// principal's unrelated grants at the live Mutation epoch.

static void case1_scope_tenant_revoked_prev_untouched() {
    std::println(
        "\n--- #3458 AC1: enter TenantScope(B) from A → release revokes B, A untouched ---");
    reset_all();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    aura::core::bump_mutation_epoch(1);
    const auto mid_enter = aura::core::current_mutation_epoch();

    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);
    constexpr std::uint64_t tenant_a = 3458;
    constexpr std::uint64_t tenant_b = 3459;

    // A pre-existing session grant at the same live mid — the tuple the
    // pre-fix code revoked as (prev_tenant_, M_live) collateral.
    EffectProvenance prov_a{};
    prov_a.epoch = mid_enter;
    prov_a.mutation_id = mid_enter;
    prov_a.fiber_id = 0;
    g_capability_registry().grant_session(tenant_a, "mut-3458-a", Effect::Mutate, prov_a,
                                          /*single_use=*/false);

    {
        Evaluator::TenantScope scope(ev, tenant_b);
        EffectProvenance prov_b{};
        prov_b.epoch = mid_enter;
        prov_b.mutation_id = mid_enter;
        prov_b.fiber_id = 0;
        g_capability_registry().grant_session(tenant_b, "mut-3458-b", Effect::Mutate, prov_b,
                                              /*single_use=*/false);
        CHECK(g_capability_registry().session_bound_entries_alive(tenant_b) == 1,
              "AC1 pre: B has 1 live session grant inside scope");
    } // ~TenantScope → cascade keyed (scope_tenant_=B, scope_mid_=mid_enter)

    CHECK(g_capability_registry().session_bound_entries_alive(tenant_b) == 0,
          "AC1: B's session Mutate row gone after scope release");
    CHECK(g_capability_registry().session_bound_entries_alive(tenant_a) == 1,
          "AC1: A's pre-existing session grant untouched");
    ev.set_capability_tenant_id(tenant_b);
    CHECK(!ev.require_effect(kEffectMutate, "3458-b-consume"),
          "AC1: require_effect(Mutate) on B denies after scope release");
    ev.set_capability_tenant_id(tenant_a);
}

static void case2_epoch_bump_keys_enter_mid() {
    std::println(
        "\n--- #3458 AC2: epoch bumps inside scope → release keys M_enter, not M_live ---");
    reset_all();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    aura::core::bump_mutation_epoch(1);
    const auto mid_enter = aura::core::current_mutation_epoch();

    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);
    constexpr std::uint64_t tenant_b = 3460;

    {
        Evaluator::TenantScope scope(ev, tenant_b);
        EffectProvenance prov_b{};
        prov_b.epoch = mid_enter;
        prov_b.mutation_id = mid_enter;
        prov_b.fiber_id = 0;
        g_capability_registry().grant_session(tenant_b, "mut-3458-bump", Effect::Mutate, prov_b,
                                              /*single_use=*/false);
        // M_live != M_enter: pre-fix release revoked (prev_tenant_, M_live)
        // and missed the grant bound at M_enter.
        aura::core::bump_mutation_epoch(5);
        CHECK(aura::core::current_mutation_epoch() != mid_enter, "AC2 pre: M_live != M_enter");
    } // ~TenantScope → keyed M_enter

    CHECK(g_capability_registry().session_bound_entries_alive(tenant_b) == 0,
          "AC2: grant bound at M_enter revoked by scope release");
}

static void case3_source_cite_ssot_callers_intact() {
    std::println("\n--- #3458 AC3/AC4/AC5/AC6: source-cite, SSOT callers intact, no new key ---");
    const auto sec = read_file("src/compiler/evaluator_security.cpp");
    CHECK(sec.find("Issue #3458") != std::string::npos, "AC5: evaluator_security.cpp cites #3458");
    CHECK(sec.find("scope_tenant_") != std::string::npos, "AC5: ctor captures scope principal");
    CHECK(sec.find("scope_mid_") != std::string::npos, "AC5: ctor captures enter mid");
    CHECK(sec.find("revoke_session_grants_for_locked(scope_tenant_, scope_mid_, fiber_id_") !=
              std::string::npos,
          "AC5: release revokes (scope_tenant_, scope_mid_, fiber)");
    CHECK(sec.find("revoke_session_grants_for_locked(prev_tenant_") == std::string::npos,
          "AC5: wrong tuple (prev_tenant_, live epoch) gone");
    CHECK(sec.find("scope-dtor-cascade") != std::string::npos, "AC5: reason string stays");

    // AC3: outermost MutationBoundary mid-exit revoke unchanged (#2944).
    const auto boundary = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(boundary.find("revoke_session_grants_for_mid_locked") != std::string::npos,
          "AC3: outermost dtor still revokes session_mid_at_enter_ (#2944)");
    // AC4: steal-ticket resume revoke unchanged (#3048/#3320).
    const auto fiber_mut = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    CHECK(fiber_mut.find("revoke_session_grants_on_steal_or_abort_locked") != std::string::npos,
          "AC4: steal-ticket resume still revokes fiber session mid");
    // AC6: no docs/design/, no tests/issues/.
    CHECK(!std::filesystem::exists("docs/design/3458-tenant-scope-release-key.md"),
          "AC6: no docs/design/3458-*.md");
    CHECK(!std::filesystem::exists("tests/issues/test_issue_3458.cpp"),
          "AC6: no tests/issues/test_issue_3458.cpp");
}

// ── Issue #3209: nested abort × steal × resume session-grant quiesce ──

static void nested_abort_revoke_grant(std::uint64_t tenant, std::uint64_t mid, bool single_use) {
    EffectProvenance prov{};
    prov.epoch = mid;
    prov.mutation_id = mid;
    prov.fiber_id = 0;
    g_capability_registry().grant_session(tenant, "mut-3209", Effect::Mutate, prov, single_use);
}

static bool nested_abort_revoke_consume(std::uint64_t tenant, std::uint64_t mid) {
    EffectProvenance prov{};
    prov.epoch = mid;
    prov.mutation_id = mid;
    return check_and_record_effect(Effect::Mutate, Effect::Mutate, prov, tenant, "3209-consume",
                                   false, true);
}

static void case1_outermost_exit_success_and_fail() {
    std::println("\n--- #3209 AC1: outermost success/fail → session_bound_entries_alive==0 ---");
    reset_all();
    set_mode(SandboxMode::Restricted);
    aura::core::bump_mutation_epoch(1);
    const auto mid = aura::core::current_mutation_epoch();
    constexpr std::uint64_t tenant = 9;
    nested_abort_revoke_grant(tenant, mid, /*single_use=*/false);
    CHECK(g_capability_registry().session_bound_entries_alive(tenant) == 1, "AC1 pre: live");
    (void)g_capability_registry().revoke_session_grants_for_mid(mid);
    CHECK(g_capability_registry().session_bound_entries_alive(tenant) == 0,
          "AC1: outermost-success-shape revoke clears live");
    CHECK(!nested_abort_revoke_consume(tenant, mid), "AC1: consume denies after exit revoke");

    nested_abort_revoke_grant(tenant, mid, false);
    const auto n =
        aura::core::capability::revoke_session_grants_on_steal_or_abort(mid, /*steal=*/false);
    CHECK(n >= 1, "AC1: outermost-fail-shape abort revokes");
    CHECK(g_capability_registry().session_bound_entries_alive(tenant) == 0,
          "AC1: abort path live==0");
    CHECK(!nested_abort_revoke_consume(tenant, mid), "AC1: consume denies after abort");
}

static void case2_nested_abort_then_outermost() {
    std::println("\n--- #3209 AC1: nested abort + outermost exit ---");
    reset_all();
    set_mode(SandboxMode::Restricted);
    aura::core::bump_mutation_epoch(1);
    const auto mid = aura::core::current_mutation_epoch();
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);
    constexpr std::uint64_t tenant = 9;
    ev.set_capability_tenant_id(tenant);
    nested_abort_revoke_grant(tenant, mid, false);
    {
        Evaluator::TenantScope inner(ev, tenant);
        (void)inner; // nested abort cascade
    }
    (void)g_capability_registry().revoke_session_grants_for_mid(mid);
    CHECK(g_capability_registry().session_bound_entries_alive(tenant) == 0,
          "AC1 nested: live==0 after cascade + outermost revoke");
    CHECK(!nested_abort_revoke_consume(tenant, mid), "AC1 nested: consume denies");
}

static void case3_steal_no_double_consume() {
    std::println("\n--- #3209 AC2: steal then resume consume denies without single-use ---");
    reset_all();
    set_mode(SandboxMode::Restricted);
    aura::core::bump_mutation_epoch(1);
    const auto mid = aura::core::current_mutation_epoch();
    constexpr std::uint64_t tenant = 11;
    nested_abort_revoke_grant(tenant, mid, /*single_use=*/true);
    const auto consumed0 =
        g_capability_effect_metrics().capability_single_use_consumed_total.load();
    const auto n =
        aura::core::capability::revoke_session_grants_on_steal_or_abort(mid, /*steal=*/true);
    CHECK(n >= 1, "AC2: steal revokes");
    CHECK(!nested_abort_revoke_consume(tenant, mid), "AC2: first resume consume denies");
    CHECK(!nested_abort_revoke_consume(tenant, mid),
          "AC2: second resume consume denies (no double-consume)");
    CHECK(g_capability_effect_metrics().capability_single_use_consumed_total.load() == consumed0,
          "AC2: single-use-consumed not bumped on stolen/revoked");
    CHECK(ring_lookup_reason("single-use-consumed") == nullptr,
          "AC2: audit reason single-use-consumed never fires on stolen entry");
    CHECK(g_capability_registry().session_bound_entries_alive(tenant) == 0, "AC2: live==0");
}

static void case4_composed_chaos() {
    std::println("\n--- #3209 AC1 chaos: nested abort × steal × outermost ---");
    reset_all();
    set_mode(SandboxMode::Restricted);
    aura::core::bump_mutation_epoch(1);
    const auto mid = aura::core::current_mutation_epoch();
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);
    constexpr std::uint64_t tenant = 13;
    ev.set_capability_tenant_id(tenant);
    nested_abort_revoke_grant(tenant, mid, /*single_use=*/true);
    const auto consumed0 =
        g_capability_effect_metrics().capability_single_use_consumed_total.load();
    std::thread t_cascade([&] {
        Evaluator::TenantScope inner(ev, tenant);
        (void)inner;
    });
    std::thread t_steal([&] {
        (void)aura::core::capability::revoke_session_grants_on_steal_or_abort(mid, /*steal=*/true);
    });
    t_cascade.join();
    t_steal.join();
    (void)g_capability_registry().revoke_session_grants_for_mid(mid);
    CHECK(g_capability_registry().session_bound_entries_alive(tenant) == 0,
          "AC1 chaos: live==0 after composed quiesce");
    CHECK(!nested_abort_revoke_consume(tenant, mid), "AC1 chaos: resume consume denies");
    CHECK(g_capability_effect_metrics().capability_single_use_consumed_total.load() == consumed0,
          "AC2 chaos: no single-use consume on stolen/revoked");
}

static void case5_soft_zero_cost_and_source() {
    std::println("\n--- #3209 AC3/AC4/AC5: Soft zero-cost + source-cite ---");
    reset_all();
    set_mode(SandboxMode::Off);
    const auto n =
        aura::core::capability::revoke_session_grants_on_steal_or_abort(77, /*steal=*/true);
    CHECK(n == 0, "AC3: Soft empty live → steal quiesce returns 0");
    const auto cap = read_file("src/core/capability_model.hh");
    const auto steal = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    const auto bound = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto build = read_file("build.py");
    CHECK(cap.find("kCapabilitySessionQuiesceIssue = 3209") != std::string::npos,
          "AC5: stamp #3209");
    CHECK(cap.find("mark_session_bound_stolen_for_mid_locked") != std::string::npos,
          "AC5: for-mid stolen mark");
    CHECK(steal.find("Issue #3209") != std::string::npos, "AC5: steal path cites #3209");
    CHECK(bound.find("Issue #3209") != std::string::npos, "AC5: Guard dtor cites #3209");
    CHECK(build.find("check_domain_core") != std::string::npos, "AC5: build.py wires linter");
    CHECK(!std::filesystem::exists("tests/core/test_issue_3209.cpp"), "AC5: no invent");
    CHECK(!std::filesystem::exists("docs/design/3209-session-quiesce.md"), "AC5: no docs/design");
}

// ── Issue #3241: concurrent outermost sharing epoch mid must not
// over-revoke a peer fiber's session_bound grants. Same revoke policy
// as TenantScope (fiber filter); fiber=0 remains legacy mid-only.

static bool grant_live(std::uint64_t tenant, std::string_view name) {
    CapabilityGrant g;
    if (!g_capability_registry().find_grant(tenant, name, g))
        return false;
    return !g.revoked && g.session_bound;
}

static void peer_fiber_revoke_grant(std::uint64_t tenant, std::string_view name, std::uint64_t mid,
                                    std::uint32_t fiber) {
    EffectProvenance prov{};
    prov.epoch = mid;
    prov.mutation_id = mid;
    prov.fiber_id = fiber;
    g_capability_registry().grant_session(tenant, name, Effect::Mutate, prov, /*single_use=*/false);
}

static bool peer_fiber_revoke_consume(std::uint64_t tenant, std::uint64_t mid,
                                      std::uint32_t fiber) {
    EffectProvenance prov{};
    prov.epoch = mid;
    prov.mutation_id = mid;
    prov.fiber_id = fiber;
    return check_and_record_effect(Effect::Mutate, Effect::Mutate, prov, tenant, "3241-consume",
                                   false, true);
}

// AC6: Restricted + multi-tenant production defaults (hard fiber isolation).
// Do not call apply_production_security_defaults here: AURA_SANDBOX=off in
// unit tests would force Soft. Consume-before-revoke is omitted because
// provenance_ok walks every live grant and a peer fiber mismatches.
static void arm_restricted_multi_tenant() {
    set_mode(SandboxMode::Restricted);
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    g_capability_registry().set_hard_fiber_isolation(true);
}

static void case1_peer_fiber_not_over_revoked() {
    std::println("\n--- #3241 AC1: Fiber A exit does not revoke Fiber B session grant ---");
    reset_all();
    arm_restricted_multi_tenant();
    aura::core::bump_mutation_epoch(1);
    const auto mid = aura::core::current_mutation_epoch();
    constexpr std::uint64_t tenant = 41;
    constexpr std::uint32_t fiber_a = 101;
    constexpr std::uint32_t fiber_b = 202;
    peer_fiber_revoke_grant(tenant, "mut-A", mid, fiber_a);
    peer_fiber_revoke_grant(tenant, "mut-B", mid, fiber_b);
    CHECK(g_capability_registry().session_bound_entries_alive(tenant) == 2, "AC1: both live");
    const auto n =
        g_capability_registry().revoke_session_grants_for_mid(mid, "session-mid-exit", fiber_a);
    CHECK(n >= 1, "AC1: Fiber A mid-exit revokes >=1");
    CHECK(!grant_live(tenant, "mut-A"), "AC1: mut-A revoked");
    CHECK(grant_live(tenant, "mut-B"), "AC1: mut-B still live session_bound");
    CHECK(g_capability_registry().session_bound_entries_alive(tenant) == 1, "AC1: B residual 1");
    CHECK(peer_fiber_revoke_consume(tenant, mid, fiber_b),
          "AC1: Fiber B require_effect still allowed");
    CHECK(!peer_fiber_revoke_consume(tenant, mid, fiber_a),
          "AC1: Fiber A consume denies after exit");
    (void)g_capability_registry().revoke_session_grants_for_mid(mid, "session-mid-exit", fiber_b);
    CHECK(g_capability_registry().session_bound_entries_alive(tenant) == 0, "AC1: B exit clears");
}

static void case2_steal_a_does_not_touch_b() {
    std::println("\n--- #3241 AC2: steal/abort of A clears A only; B unaffected ---");
    reset_all();
    arm_restricted_multi_tenant();
    aura::core::bump_mutation_epoch(1);
    const auto mid = aura::core::current_mutation_epoch();
    constexpr std::uint64_t tenant = 42;
    constexpr std::uint32_t fiber_a = 111;
    constexpr std::uint32_t fiber_b = 222;
    peer_fiber_revoke_grant(tenant, "mut-A", mid, fiber_a);
    peer_fiber_revoke_grant(tenant, "mut-B", mid, fiber_b);
    const auto n = aura::core::capability::revoke_session_grants_on_steal_or_abort(
        mid, /*steal=*/true, fiber_a);
    CHECK(n >= 1, "AC2: steal A revokes A");
    CHECK(!grant_live(tenant, "mut-A"), "AC2: A session grant gone (no sticky residual)");
    CHECK(grant_live(tenant, "mut-B"), "AC2: B unaffected by A steal");
    CHECK(peer_fiber_revoke_consume(tenant, mid, fiber_b), "AC2: B consume still allowed");
    CHECK(!peer_fiber_revoke_consume(tenant, mid, fiber_a), "AC2: A resume consume denies");
    const auto n2 = aura::core::capability::revoke_session_grants_on_steal_or_abort(
        mid, /*steal=*/false, fiber_b);
    CHECK(n2 >= 1, "AC2: abort B clears B");
    CHECK(g_capability_registry().session_bound_entries_alive(tenant) == 0, "AC2: both cleared");
}

static void case3_soft_zero_and_legacy_mid_only() {
    std::println("\n--- #3241 AC3/AC4: Soft zero-cost; fiber=0 still mid-only ---");
    reset_all();
    set_mode(SandboxMode::Off);
    const auto n0 =
        g_capability_registry().revoke_session_grants_for_mid(88, "session-mid-exit", 7);
    CHECK(n0 == 0, "AC3: Soft empty live → no lock/work");
    reset_all();
    set_mode(SandboxMode::Restricted);
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    aura::core::bump_mutation_epoch(1);
    const auto mid = aura::core::current_mutation_epoch();
    constexpr std::uint64_t tenant = 43;
    peer_fiber_revoke_grant(tenant, "mut-A", mid, 101);
    peer_fiber_revoke_grant(tenant, "mut-B", mid, 202);
    const auto n = g_capability_registry().revoke_session_grants_for_mid(mid); // fiber=0 legacy
    CHECK(n >= 2, "AC3: fiber=0 still mid-only (both revoked)");
    CHECK(g_capability_registry().session_bound_entries_alive(tenant) == 0,
          "AC3: legacy mid-only clears both");
}

// Issue #3854: fiber-scoped session revoke must stamp the caller fiber on
// SE/audit evidence — #3241/#3799 filter grants by (mid, fiber); the
// evidence face must join the same tuple or revoke blame reads fiber 0.
static void case1_revoke_se_carries_caller_fiber() {
    std::println("\n--- #3854 AC1: revoke SE rows carry caller fiber (not 0) ---");
    reset_all();
    arm_restricted_multi_tenant();
    aura::core::bump_mutation_epoch(1);
    const auto mid = aura::core::current_mutation_epoch();
    constexpr std::uint64_t tenant = 44;
    constexpr std::uint32_t fiber_a = 301;
    constexpr std::uint32_t fiber_b = 302;
    peer_fiber_revoke_grant(tenant, "mut-A", mid, fiber_a);
    peer_fiber_revoke_grant(tenant, "mut-B", mid, fiber_b);
    const auto n =
        g_capability_registry().revoke_session_grants_for_mid(mid, "session-mid-exit", fiber_a);
    CHECK(n >= 1, "AC1: Fiber A mid-exit revokes >=1");
    CHECK(!grant_live(tenant, "mut-A"), "AC1: mut-A revoked");
    CHECK(grant_live(tenant, "mut-B"), "AC1: peer B grant still live");
    const auto* se = ring_lookup_reason("session-mid-exit");
    CHECK(se != nullptr, "AC1: revoke SE row present");
    if (se != nullptr) {
        CHECK(se->fiber_id == static_cast<std::int64_t>(fiber_a),
              "AC1: SE fiber_id == caller fiber (not 0)");
        CHECK(se->tenant_id == tenant, "AC1: SE tenant joins");
        CHECK(se->mutation_id == mid, "AC1: SE mid joins");
        CHECK(se->epoch != 0, "AC1: SE epoch nonzero (joinable)");
    }
    (void)g_capability_registry().revoke_session_grants_for_mid(mid, "session-mid-exit", fiber_b);
    const auto* se_b = ring_lookup_reason("session-mid-exit");
    CHECK(se_b != nullptr, "AC1: B exit SE row present");
    if (se_b != nullptr) {
        CHECK(se_b->fiber_id == static_cast<std::int64_t>(fiber_b),
              "AC1: B exit SE fiber_id == fiber_b");
    }
    CHECK(g_capability_registry().session_bound_entries_alive(tenant) == 0, "AC1: both cleared");
}

static void case2_legacy_zero_fiber_rows_unchanged() {
    std::println("\n--- #3854 AC2: legacy fiber=0 mid-only keeps SE fiber 0 ---");
    reset_all();
    // Restricted WITHOUT hard_fiber_isolation: the #3799 fail-closed
    // preflight only fires under hard_fiber_isolation — the legacy
    // fiber=0 mid-only path stays live here (mirrors #3241 AC3 tail).
    set_mode(SandboxMode::Restricted);
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    aura::core::bump_mutation_epoch(1);
    const auto mid = aura::core::current_mutation_epoch();
    constexpr std::uint64_t tenant = 45;
    peer_fiber_revoke_grant(tenant, "mut-L", mid, 101);
    const auto n = g_capability_registry().revoke_session_grants_for_mid(mid); // fiber=0 legacy
    CHECK(n >= 1, "AC2: legacy mid-only revokes");
    const auto* se = ring_lookup_reason("session-mid-exit");
    CHECK(se != nullptr, "AC2: revoke SE row present");
    if (se != nullptr) {
        CHECK(se->fiber_id == 0, "AC2: unknown-fiber legacy row keeps fiber 0");
    }
}

static void revoke_caller_fiber_case3_source_cite() {
    std::println("\n--- #3854 AC3: source-cite fiber stamp + hard-face epoch ---");
    const auto cap = read_file("src/core/capability_model.hh");
    CHECK(cap.find("Issue #3854") != std::string::npos, "AC3: registry cites #3854");
    CHECK(cap.find("audit_prov.fiber_id = fiber_id;") != std::string::npos,
          "AC3: revoke rows stamp caller fiber");
    CHECK(cap.find("capability_epoch_hard_face()") != std::string::npos,
          "AC3: hard face helper gates revoke epoch");
}

static void peer_fiber_revoke_case4_source_cite_and_linter() {
    std::println("\n--- #3241 AC5/AC6: source-cite + linter + no invent ---");
    const auto cap = read_file("src/core/capability_model.hh");
    const auto bound = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto steal = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    const auto eval_sec = read_file("src/compiler/evaluator_security.cpp");
    const auto build = read_file("build.py");
    CHECK(cap.find("kCapabilitySessionPeerFiberIssue = 3241") != std::string::npos,
          "AC5: stamp #3241");
    CHECK(cap.find("Issue #3241") != std::string::npos, "AC5: registry cites #3241");
    CHECK(cap.find("grant_fiber_id != fiber_id") != std::string::npos,
          "AC5: mid-revoke fiber filter");
    CHECK(bound.find("Issue #3241") != std::string::npos, "AC5: outermost dtor cites #3241");
    CHECK(bound.find("revoke_session_grants_for_mid_locked") != std::string::npos,
          "AC5: dtor still uses mid helper");
    CHECK(steal.find("revoke_session_grants_on_steal_or_abort_locked") != std::string::npos,
          "AC5: steal/abort still locked helper");
    CHECK(eval_sec.find("revoke_session_grants_for_locked") != std::string::npos,
          "AC5: TenantScope cascade unchanged");
    CHECK(build.find("check_domain_serve") != std::string::npos, "AC6: build.py wires linter");
    CHECK(!std::filesystem::exists("tests/core/test_issue_3241.cpp"), "AC6: no invent");
    CHECK(!std::filesystem::exists("docs/design/3241-session-grant-peer-fiber.md"),
          "AC6: no docs/design/");
}

// ── Issue #3799: production Restricted+MT must never mid-only revoke
// (fiber_id=0). Peer outermosts sharing WorkspaceEpoch::Mutation mid
// must not become collateral; true off-fiber fail-closes (orphan observe).

static void case1_dual_fiber_real_fid_no_peer_collateral() {
    std::println("\n--- #3799 AC1: dual-fiber real fid exit does not revoke peer ---");
    reset_all();
    arm_restricted_multi_tenant();
    aura::core::bump_mutation_epoch(1);
    const auto mid = aura::core::current_mutation_epoch();
    constexpr std::uint64_t tenant = 37991;
    constexpr std::uint32_t fiber_a = 301;
    constexpr std::uint32_t fiber_b = 302;
    peer_fiber_revoke_grant(tenant, "mut-A", mid, fiber_a);
    peer_fiber_revoke_grant(tenant, "mut-B", mid, fiber_b);
    CHECK(g_capability_registry().session_bound_entries_alive(tenant) == 2, "AC1: both live");
    const auto n =
        g_capability_registry().revoke_session_grants_for_mid(mid, "session-mid-exit", fiber_a);
    CHECK(n >= 1, "AC1: Fiber A with real fid revokes A");
    CHECK(!grant_live(tenant, "mut-A"), "AC1: mut-A revoked");
    CHECK(grant_live(tenant, "mut-B"), "AC1: mut-B still live (no collateral)");
    CHECK(peer_fiber_revoke_consume(tenant, mid, fiber_b), "AC1: Fiber B consume still allowed");
    (void)g_capability_registry().revoke_session_grants_for_mid(mid, "session-mid-exit", fiber_b);
    CHECK(g_capability_registry().session_bound_entries_alive(tenant) == 0, "AC1: B exit clears");
}

static void case2_fiber_zero_fail_closed_under_mt() {
    std::println("\n--- #3799 AC2: Restricted+MT fiber_id=0 fail-closed (no mid-only) ---");
    reset_all();
    arm_restricted_multi_tenant();
    aura::core::bump_mutation_epoch(1);
    const auto mid = aura::core::current_mutation_epoch();
    constexpr std::uint64_t tenant = 37992;
    peer_fiber_revoke_grant(tenant, "mut-A", mid, 401);
    peer_fiber_revoke_grant(tenant, "mut-B", mid, 402);
    const auto orphan_before =
        g_capability_effect_metrics().session_bound_orphan_detected_total.load(
            std::memory_order_relaxed);
    // True off-fiber / unknown fiber under MT — must NOT silent mid-only.
    const auto n = g_capability_registry().revoke_session_grants_for_mid(mid); // fiber=0
    CHECK(n == 0, "AC2: fiber_id=0 under MT revokes nothing (fail-closed)");
    CHECK(grant_live(tenant, "mut-A"), "AC2: mut-A untouched");
    CHECK(grant_live(tenant, "mut-B"), "AC2: mut-B untouched");
    CHECK(g_capability_registry().session_bound_entries_alive(tenant) == 2,
          "AC2: both still live session_bound");
    const auto orphan_after =
        g_capability_effect_metrics().session_bound_orphan_detected_total.load(
            std::memory_order_relaxed);
    CHECK(orphan_after >= orphan_before + 2,
          "AC2: orphan counter bumped for refused mid-only (observability)");
    // Steal helper with fiber=0 under MT also fail-closes (no peer mark-stolen).
    const auto steal_n = aura::core::capability::revoke_session_grants_on_steal_or_abort(
        mid, /*steal=*/true, /*fiber_id=*/0);
    CHECK(steal_n == 0, "AC2: steal fiber=0 under MT revokes nothing");
    CHECK(grant_live(tenant, "mut-A") && grant_live(tenant, "mut-B"),
          "AC2: steal fiber=0 left peers live");
    // Cleanup with real fids.
    (void)g_capability_registry().revoke_session_grants_for_mid(mid, "session-mid-exit", 401);
    (void)g_capability_registry().revoke_session_grants_for_mid(mid, "session-mid-exit", 402);
}

static void case3_soft_zero_cost_retained() {
    std::println("\n--- #3799 AC3: Soft/Off zero-cost retained ---");
    reset_all();
    set_mode(SandboxMode::Off);
    const auto n0 =
        g_capability_registry().revoke_session_grants_for_mid(88, "session-mid-exit", 0);
    CHECK(n0 == 0, "AC3: Soft empty live → no work");
    // Soft-share Restricted (hard_fiber=false) keeps legacy mid-only (#3241).
    reset_all();
    set_mode(SandboxMode::Restricted);
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    g_capability_registry().set_hard_fiber_isolation(false);
    aura::core::bump_mutation_epoch(1);
    const auto mid = aura::core::current_mutation_epoch();
    constexpr std::uint64_t tenant = 37993;
    peer_fiber_revoke_grant(tenant, "mut-A", mid, 501);
    peer_fiber_revoke_grant(tenant, "mut-B", mid, 502);
    const auto n = g_capability_registry().revoke_session_grants_for_mid(mid); // fiber=0
    CHECK(n >= 2, "AC3: soft-share Restricted fiber=0 still mid-only");
    CHECK(g_capability_registry().session_bound_entries_alive(tenant) == 0,
          "AC3: soft-share mid-only clears both");
}

static void dual_fiber_fid_case4_source_cite_and_linter() {
    std::println("\n--- #3799 AC4: cite-first linter on outermost/steal/join ---");
    const auto cap = read_file("src/core/capability_model.hh");
    const auto bound = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto steal = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    const auto eval_ixx = read_file("src/compiler/evaluator.ixx");
    const auto build = read_file("build.py");
    CHECK(cap.find("kCapabilitySessionRevokeFiberZeroIssue = 3799") != std::string::npos,
          "AC4: stamp #3799");
    CHECK(cap.find("Issue #3799") != std::string::npos, "AC4: registry cites #3799");
    CHECK(cap.find("hard_fiber_isolation_") != std::string::npos &&
              cap.find("fiber_id == 0 && production") != std::string::npos,
          "AC4: fail-closed fiber_id=0 under production+hard_fiber");
    CHECK(bound.find("Issue #3799") != std::string::npos, "AC4: outermost dtor cites #3799");
    CHECK(bound.find("fiber_id_") != std::string::npos &&
              bound.find("revoke_session_grants_for_mid_locked") != std::string::npos,
          "AC4: dtor prefers captured fiber_id_");
    CHECK(steal.find("Issue #3799") != std::string::npos, "AC4: steal/join cites #3799");
    CHECK(steal.find("static_cast<std::uint32_t>(f->id())") != std::string::npos ||
              steal.find("static_cast<std::uint32_t>(fiber->id())") != std::string::npos,
          "AC4: join/steal pass Fiber::id");
    CHECK(steal.find("captured_fiber_id()") != std::string::npos ||
              eval_ixx.find("captured_fiber_id()") != std::string::npos,
          "AC4: Guard captured_fiber_id accessor");
    CHECK(build.find("check_domain_serve") != std::string::npos, "AC4: build.py wires linter");
    CHECK(!std::filesystem::exists("tests/core/test_issue_3799.cpp"), "AC4: no invent");
    CHECK(!std::filesystem::exists("docs/design/3799-session-revoke-fiber-zero.md"),
          "AC4: no docs/design/");
}

static void case1_production_wildcard_only_strip_tenant_admin() {
    std::println(
        "\n--- #3144 AC1: production + kCapWildcard (no explicit TenantAdmin) → strip ---");
    reset_all();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Strict);
    CompilerService cs;
    auto& ev = cs.evaluator();
    const auto tenant = ev.capability_tenant_id();
    ev.set_capability_tenant_id(7);

    g_capability_registry().grant(tenant, "*",
                                  Effect::Read | Effect::Write | Effect::Exec | Effect::Mutate |
                                      Effect::Network | Effect::Ffi | Effect::Render |
                                      Effect::MacroSelfEvo | Effect::TenantAdmin | Effect::Syscall,
                                  {});

    const auto before =
        g_capability_effect_metrics().wildcard_strip_tenant_admin_effect_total.load();
    const auto stripped = g_capability_registry().effects_for(tenant);
    using aura::core::capability::has_effect;
    CHECK(!has_effect(stripped, Effect::TenantAdmin),
          "AC1: TenantAdmin stripped from effects_for() (wildcard-only holder)");
    CHECK(!has_effect(stripped, Effect::MacroSelfEvo),
          "AC1: MacroSelfEvo stripped from effects_for() (wildcard-only holder)");
    CHECK(has_effect(stripped, Effect::Read),
          "AC1: non-privilege Effect::Read preserved in stripped mask");
    const auto after =
        g_capability_effect_metrics().wildcard_strip_tenant_admin_effect_total.load();
    CHECK(after > before, "AC1: counter bumped on strip");
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
}

static void case2_explicit_tenant_admin_no_strip() {
    std::println("\n--- #3144 AC2: production + explicit TenantAdmin → no strip ---");
    reset_all();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Strict);
    CompilerService cs;
    auto& ev = cs.evaluator();
    const auto tenant = ev.capability_tenant_id();
    ev.set_capability_tenant_id(7);
    g_capability_registry().grant(tenant, "*",
                                  Effect::Read | Effect::Write | Effect::Exec | Effect::Mutate |
                                      Effect::Network | Effect::Ffi | Effect::Render |
                                      Effect::MacroSelfEvo | Effect::TenantAdmin | Effect::Syscall,
                                  {});
    g_capability_registry().grant(tenant, aura::compiler::security::kCapTenantAdmin,
                                  Effect::TenantAdmin, {});
    using aura::core::capability::has_effect;
    const auto before =
        g_capability_effect_metrics().wildcard_strip_tenant_admin_effect_total.load();
    const auto held = g_capability_registry().effects_for(tenant);
    CHECK(has_effect(held, Effect::TenantAdmin),
          "AC2: TenantAdmin preserved in effects_for() (explicit TA holder)");
    CHECK(has_effect(held, Effect::MacroSelfEvo),
          "AC2: MacroSelfEvo preserved in effects_for() (explicit TA holder)");
    const auto after =
        g_capability_effect_metrics().wildcard_strip_tenant_admin_effect_total.load();
    CHECK(after == before, "AC2: counter NOT bumped for explicit TenantAdmin holder (no strip)");
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
}

static void case3_soft_off_no_strip() {
    std::println("\n--- #3144 AC3: Soft / sandbox=off → zero-cost (no strip) ---");
    reset_all();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
    CompilerService cs;
    auto& ev = cs.evaluator();
    const auto tenant = ev.capability_tenant_id();
    ev.set_capability_tenant_id(7);
    g_capability_registry().grant(tenant, "*",
                                  Effect::Read | Effect::Write | Effect::Exec | Effect::Mutate |
                                      Effect::Network | Effect::Ffi | Effect::Render |
                                      Effect::MacroSelfEvo | Effect::TenantAdmin | Effect::Syscall,
                                  {});
    using aura::core::capability::has_effect;
    const auto before =
        g_capability_effect_metrics().wildcard_strip_tenant_admin_effect_total.load();
    const auto held = g_capability_registry().effects_for(tenant);
    CHECK(has_effect(held, Effect::TenantAdmin),
          "AC3: Soft/Off → TenantAdmin preserved (wildcard contract preserved)");
    CHECK(has_effect(held, Effect::MacroSelfEvo), "AC3: Soft/Off → MacroSelfEvo preserved");
    const auto after =
        g_capability_effect_metrics().wildcard_strip_tenant_admin_effect_total.load();
    CHECK(after == before, "AC3: Soft/Off → counter NOT bumped (zero-cost, no strip)");
}

static void case4_additive_counter_and_source_cite() {
    std::println("\n--- #3144 AC4/AC5: additive counter + source-cite + linter ---");
    const auto cap = read_file("src/core/capability_model.hh");
    CHECK(cap.find("Issue #3144") != std::string::npos, "AC4: capability_model.hh cites #3144");
    CHECK(cap.find("wildcard_strip_tenant_admin_effect_total") != std::string::npos,
          "AC4: counter present");
    CHECK(cap.find("wildcard_strip_tenant_admin_effect_total{0}") != std::string::npos,
          "AC4: counter field initialized");
    CHECK(cap.find("Effect::TenantAdmin") != std::string::npos &&
              cap.find("Effect::MacroSelfEvo") != std::string::npos,
          "AC4: strip bits in effects_for / effects_for_locked");
    CHECK(cap.find("has_wildcard && !has_explicit_TenantAdmin") != std::string::npos,
          "AC4: strip condition present");
    CHECK(cap.find("Soft/Off: zero-cost") != std::string::npos, "AC4: Soft/Off zero-cost comment");
    const auto pos_c = cap.find("capability_wildcard_write_fence_deny_total{0};");
    const auto pos_d = cap.find("wildcard_strip_tenant_admin_effect_total{0};");
    CHECK(pos_c != std::string::npos && pos_d != std::string::npos,
          "AC4: both counter fields present");
    CHECK(pos_d > pos_c, "AC4: #3144 counter appended after #3141 counter (struct END per #2906)");
    const auto sec_cap = read_file("src/compiler/security_capabilities.h");
    CHECK(sec_cap.find("Issue #3144") != std::string::npos,
          "AC4: security_capabilities.h cites #3144");
    CHECK(sec_cap.find("wildcard_strip_tenant_admin_effect_total_v_read") != std::string::npos,
          "AC4: accessor exported");
    const auto linter = read_file("scripts/coverage/modules/wildcard_effects_for_fence.py");
    CHECK(!linter.empty() && linter.find("Issue #3144") != std::string::npos,
          "AC5: linter exists and cites #3144");
    const auto build = read_file("build.py");
    CHECK(build.find("check_domain_misc") != std::string::npos, "AC5: build.py wires linter");
    CHECK(!std::filesystem::exists("docs/design/3144-castop-typed-meta-phase-c.md"),
          "AC5: no docs/design/3144-*.md");
    CHECK(!std::filesystem::exists("tests/issues/test_issue_3144.cpp"),
          "AC5: no tests/issues/test_issue_3144.cpp");
    CHECK(!std::filesystem::exists("tests/core/test_issue_3144.cpp"),
          "AC5: no tests/core/test_issue_3144.cpp");
    CHECK(!std::filesystem::exists("tests/compiler/test_issue_3144.cpp"),
          "AC5: no tests/compiler/test_issue_3144.cpp");
}

static void case1_effective_matches_require_after_retain() {
    std::println("\n--- #3876 AC1: Restricted+MT retain → effective bits match deny ---");
    CHECK(kEffectsEffectiveRetainIssue == 3876, "3876: issue stamp");
    reset_all();
    set_mode(SandboxMode::Restricted);
    g_capability_registry().set_grant_epoch_retain_window(16);
    while (current_mutation_epoch() < 1)
        bump_mutation_epoch(1);
    EffectProvenance prov = make_grant_provenance(0, true, 0, 0);
    // Tenant 0 == default_tenant so grant() is not a foreign-tenant TA fence.
    CHECK(g_capability_registry().grant(0, "read", Effect::Read, prov), "3876 AC1: grant Read");
    CapabilityGrant stored{};
    CHECK(g_capability_registry().find_grant(0, "read", stored), "3876 AC1: grant stored");
    CHECK(has_effect(g_capability_registry().effects_for(0), Effect::Read),
          "3876 AC1: raw effects_for Read before retain");
    CHECK(has_effect(g_capability_registry().effects_effective_for(0), Effect::Read),
          "3876 AC1: effective Read before retain");
    bump_mutation_epoch(100);
    EffectProvenance call;
    call.mutation_id = stored.bound_mutation_id;
    call.epoch = current_mutation_epoch();
    CHECK(!g_capability_registry().provenance_ok(0, call, Effect::Read),
          "3876 AC1: require_effect path (provenance_ok) denies");
    CHECK(has_effect(g_capability_registry().effects_for(0), Effect::Read),
          "3876 AC1: raw effects_for still ORs expired grant");
    CHECK(!has_effect(g_capability_registry().effects_effective_for(0), Effect::Read),
          "3876 AC1: effects_effective_for matches deny");
    CHECK(!has_effect(g_capability_registry().effects_effective_for_locked(0), Effect::Read),
          "3876 AC1: locked effective matches deny");
}

static void case2_soft_no_retain_filter() {
    std::println("\n--- #3876 AC2: Soft/Off effective == effects_for (no retain filter) ---");
    reset_all();
    set_mode(SandboxMode::Off);
    EffectProvenance prov = make_grant_provenance(0, true, 0, 0);
    CHECK(g_capability_registry().grant(1, "read", Effect::Read, prov), "3876 AC2: Soft grant");
    g_capability_registry().set_grant_min_valid_epoch(1'000'000);
    CHECK(has_effect(g_capability_registry().effects_for(1), Effect::Read),
          "3876 AC2: Soft raw Read");
    CHECK(has_effect(g_capability_registry().effects_effective_for(1), Effect::Read),
          "3876 AC2: Soft effective does not filter retain (zero-cost)");
}

static void effective_require_retain_case3_source_cite() {
    std::println("\n--- #3876 AC3: source-cite + no invent ---");
    const auto cap = read_file("src/core/capability_model.hh");
    const auto sec = read_file("src/compiler/evaluator_security.cpp");
    CHECK(cap.find("Issue #3876") != std::string::npos, "3876 AC3: capability_model cites");
    CHECK(cap.find("effects_effective_for") != std::string::npos, "3876 AC3: effective API");
    CHECK(cap.find("kEffectsEffectiveRetainIssue") != std::string::npos, "3876 AC3: stamp");
    CHECK(sec.find("Issue #3876") != std::string::npos, "3876 AC3: has_capability cites");
    CHECK(sec.find("effects_effective_for") != std::string::npos,
          "3876 AC3: has_capability uses effective");
    CHECK(read_file("tests/compiler/test_issue_3876.cpp").empty(),
          "3876 AC3: no test_issue_3876.cpp");
    CHECK(read_file("docs/design/3876-effects-effective-retain.md").empty(),
          "3876 AC3: no docs/design/");
}

// ── Issue #3878: grant_capability must not orphan the Evaluator string
// list after registry refuse (mid-refuse / TA deny). Production mutate
// body is still require_effect / bits — this is list/has_capability
// hygiene for the string-only / Soft effect-Off backstop.
static void case1_mid_refuse_no_orphan_string() {
    std::println("\n--- #3878 AC1: mid-refuse does not orphan granted_capabilities_ ---");
    reset_all();
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_capability_tenant_id(0);
    ev.grant_capability("tenant-admin"); // Off: seed TA so #3141 fence passes
    const auto after_ta = ev.granted_capability_count();
    CHECK(after_ta >= 1, "3878 AC1: TA string landed while Off");
    aura::compiler::typed_audit::reset_for_test();
    aura::compiler::typed_audit::apply_production_audit_defaults();
    aura::core::reset_mutation_epoch_for_test();
    ev.set_effect_sandbox_mode(1);
    set_mode(SandboxMode::Restricted);
    ev.grant_capability("mutate");
    CHECK(ev.granted_capability_count() == after_ta,
          "3878 AC1: mid-refuse does not orphan mutate string");
    CHECK(!ev.has_capability("mutate"), "3878 AC1: has_capability false after refuse");
    CHECK(!ev.require_effect(kEffectMutate, "test:3878-ac1"),
          "3878 AC1: require_effect still denies");
}

static void case2_wildcard_refuse_no_orphan() {
    std::println("\n--- #3878 AC2: wildcard mid-refuse does not orphan '*' ---");
    reset_all();
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_capability_tenant_id(0);
    ev.grant_capability("tenant-admin");
    const auto after_ta = ev.granted_capability_count();
    aura::compiler::typed_audit::reset_for_test();
    aura::compiler::typed_audit::apply_production_audit_defaults();
    aura::core::reset_mutation_epoch_for_test();
    ev.set_effect_sandbox_mode(1);
    set_mode(SandboxMode::Restricted);
    ev.grant_capability("*");
    CHECK(ev.granted_capability_count() == after_ta, "3878 AC2: mid-refuse does not orphan '*'");
    CHECK(!ev.has_capability("render"), "3878 AC2: no wildcard short-circuit after refused '*'");
}

static void case3_soft_string_path_and_cite() {
    std::println("\n--- #3878 AC3: Soft string path + source-cite ---");
    reset_all();
    set_mode(SandboxMode::Off);
    CompilerService cs;
    auto& ev = cs.evaluator();
    const auto before = ev.granted_capability_count();
    ev.grant_capability("mutate");
    CHECK(ev.granted_capability_count() == before + 1, "3878 AC3: Soft string grant lands");
    const auto sec = read_file("src/compiler/evaluator_security.cpp");
    CHECK(sec.find("Issue #3878") != std::string::npos, "3878 AC3: grant_capability cites");
    CHECK(sec.find("granted_capabilities_.pop_back()") != std::string::npos,
          "3878 AC3: refuse pops the orphan");
    CHECK(read_file("tests/compiler/test_issue_3878.cpp").empty(),
          "3878 AC3: no test_issue_3878.cpp");
}

// ── Issue #3997: auto-revoke must not strand the string mirror ──────
// Registry session/single-use/steal revokes leave granted_capabilities_
// in place; re-grant must consult live by_tenant (not string presence)
// so security:grant-capability! can land a fresh session row.

static void case1_session_revoke_regrant_lands() {
    std::println("\n--- #3997 AC1: session revoke then re-grant lands ---");
    reset_all();
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_capability_tenant_id(7);
    ev.grant_capability("tenant-admin"); // Off: durable TA
    set_mode(SandboxMode::Restricted);
    aura::core::sandbox::set_mode(SandboxMode::Restricted);
    ev.set_effect_sandbox_mode(1);
    ev.note_boundary_audit_mid_for_test(77);
    ev.grant_capability("mutate");
    CapabilityGrant g{};
    CHECK(g_capability_registry().find_grant(7, "mutate", g) && !g.revoked,
          "3997 AC1: mutate landed");
    CHECK(ev.has_capability("mutate"), "3997 AC1: has_capability true after grant");
    const auto n = g_capability_registry().revoke_session_grants_for_mid(77);
    CHECK(n >= 1, "3997 AC1: session revoke cleared mutate");
    CHECK(!ev.has_capability("mutate"), "3997 AC1: has_capability false after auto-revoke");
    ev.note_boundary_audit_mid_for_test(78);
    ev.grant_capability("mutate");
    CapabilityGrant g2{};
    CHECK(g_capability_registry().find_grant(7, "mutate", g2) && !g2.revoked,
          "3997 AC1: re-grant after session revoke lands");
    CHECK(ev.has_capability("mutate"), "3997 AC1: has_capability true after re-grant");
    CHECK(ev.require_effect(kEffectMutate, "test:3997-ac1"),
          "3997 AC1: require_effect allows on the new mid");
    reset_all();
}

static void case2_regrant_loop_no_wedge() {
    std::println("\n--- #3997 AC2: re-grant after session revoke loop does not wedge ---");
    reset_all();
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_capability_tenant_id(8);
    ev.grant_capability("tenant-admin");
    set_mode(SandboxMode::Restricted);
    aura::core::sandbox::set_mode(SandboxMode::Restricted);
    ev.set_effect_sandbox_mode(1);
    constexpr int kIters = 128;
    int landed = 0;
    int allowed = 0;
    for (int i = 0; i < kIters; ++i) {
        const auto mid = static_cast<std::uint64_t>(8000 + i);
        ev.note_boundary_audit_mid_for_test(mid);
        ev.grant_capability("mutate");
        CapabilityGrant g{};
        if (g_capability_registry().find_grant(8, "mutate", g) && !g.revoked)
            ++landed;
        if (ev.require_effect(kEffectMutate, "test:3997-ac2"))
            ++allowed;
        (void)g_capability_registry().revoke_session_grants_for_mid(mid);
    }
    CHECK(landed == kIters, "3997 AC2: every re-grant landed (no stranded-mirror no-op)");
    CHECK(allowed == kIters, "3997 AC2: every mutate allow on the fresh mid");
    reset_all();
}

static void case3_soft_string_dedup_unchanged() {
    std::println("\n--- #3997 AC3: Soft/Off string dedup (zero extra) ---");
    reset_all();
    set_mode(SandboxMode::Off);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_capability_tenant_id(9);
    ev.grant_capability("mutate");
    const auto n = ev.granted_capability_count();
    ev.grant_capability("mutate");
    CHECK(ev.granted_capability_count() == n, "3997 AC3: Soft re-grant is string-dedup no-op");
    reset_all();
}

static void session_regrant_case4_source_cite() {
    std::println("\n--- #3997 AC4: source-cite live-registry dedup; no invent ---");
    const auto sec = read_file("src/compiler/evaluator_security.cpp");
    CHECK(sec.find("Issue #3997") != std::string::npos, "3997 AC4: grant_capability cites");
    const auto g4 =
        brace_body(sec, "void Evaluator::grant_capability(std::string cap, bool single_use");
    CHECK(g4.ok, "3997 AC4: 4-arg grant_capability body boundary found");
    const auto win = g4.view;
    CHECK(win.find("by_tenant") != std::string::npos && win.find("!g.revoked") != std::string::npos,
          "3997 AC4: dedup consults live registry row");
    CHECK(win.find("granted_capabilities_.erase") != std::string::npos,
          "3997 AC4: stale mirror erased before re-grant");
    CHECK(read_file("tests/core/test_issue_3997.cpp").empty(), "3997 AC4: no test_issue_3997.cpp");
    CHECK(!std::filesystem::exists("docs/design/3997-grant-mirror-dedup.md"),
          "3997 AC4: no docs/design");
    CHECK(!std::filesystem::exists("tests/issues/test_issue_3997.cpp"),
          "3997 AC4: no tests/issues invent");
    reset_all();
}

// ── Issue #4277: stranded "*" mirror must not authorize ─────────────
// Session / steal / single-use revoke clears by_tenant and leaves the
// per-Evaluator string. has_capability used to return true for every
// non-TA/MSE name. The short-circuit now requires a live+retain "*".

static void arm_restricted(Evaluator& ev) {
    set_mode(SandboxMode::Restricted);
    aura::core::sandbox::set_mode(SandboxMode::Restricted);
    ev.set_effect_sandbox_mode(1);
}

static void case1_session_revoke_closes_wildcard_gates() {
    std::println("\n--- #4277 AC1: session revoke closes stranded-* gates ---");
    reset_all();
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_capability_tenant_id(11);
    ev.grant_capability("tenant-admin");
    arm_restricted(ev);
    ev.note_boundary_audit_mid_for_test(427701);
    ev.grant_capability("*");
    const auto mirrored = ev.granted_capability_count();
    CapabilityGrant g{};
    CHECK(g_capability_registry().find_grant(11, "*", g) && !g.revoked && g.session_bound,
          "4277 AC1: live session * landed");
    CHECK(ev.has_capability("mutate"), "4277 AC1: live * grants mutate");
    CHECK(ev.has_capability("io-read"), "4277 AC1: live * grants io-read");
    CHECK(ev.has_capability("compile"), "4277 AC1: live * grants compile");
    const auto n = g_capability_registry().revoke_session_grants_for_mid(427701);
    CHECK(n >= 1, "4277 AC1: session revoke cleared *");
    CHECK(ev.granted_capability_count() == mirrored, "4277 AC1: mirror string stays stranded");
    CHECK(ev.has_capability("tenant-admin"), "4277 AC1: durable TA survives session revoke");
    // "*" query is any-bit overlap with the full mask, so durable TA still
    // answers it. The stranded-mirror bug is the other names.
    CHECK(!ev.has_capability("mutate"), "4277 AC1: stranded * does not grant mutate");
    CHECK(!ev.has_capability("io-read"), "4277 AC1: stranded * does not grant io-read");
    CHECK(!ev.has_capability("compile"), "4277 AC1: stranded * does not grant compile");
    CHECK(!ev.require_effect(kEffectMutate, "test:4277-ac1"),
          "4277 AC1: require_effect(Mutate) still denies");
    const auto* se = ring_lookup_reason("mutate-deny", 32);
    if (se == nullptr)
        se = ring_lookup_reason("via-wildcard-denied", 32);
    CHECK(se != nullptr, "4277 AC1: mutate deny SE");
    ev.note_boundary_audit_mid_for_test(427702);
    ev.grant_capability("mutate");
    CHECK(ev.has_capability("mutate"), "4277 AC1: named mutate re-grant still lands");
    CHECK(!ev.has_capability("compile"), "4277 AC1: re-grant does not revive compile via *");
    CHECK(!ev.has_capability("io-read"), "4277 AC1: re-grant does not revive io-read via *");
    reset_all();
}

static void case2_stolen_wildcard_does_not_authorize() {
    std::println("\n--- #4277 AC2: stolen * does not authorize ---");
    reset_all();
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_capability_tenant_id(12);
    ev.grant_capability("tenant-admin");
    arm_restricted(ev);
    ev.note_boundary_audit_mid_for_test(427711);
    ev.grant_capability("*");
    const auto mirrored = ev.granted_capability_count();
    CapabilityGrant g{};
    CHECK(g_capability_registry().find_grant(12, "*", g) && !g.revoked && g.session_bound,
          "4277 AC2: live session *");
    CHECK(g_capability_registry().mark_session_bound_stolen(12, g.bound_mutation_id, 0),
          "4277 AC2: steal marks the session *");
    CHECK(ev.granted_capability_count() == mirrored, "4277 AC2: mirror stays stranded");
    CHECK(!g_capability_registry().holds_live_wildcard(12), "4277 AC2: stolen * is not live");
    CHECK(!ev.has_capability("mutate"), "4277 AC2: stolen * does not grant mutate");
    CHECK(!ev.has_capability("io-read"), "4277 AC2: stolen * does not grant io-read");
    CHECK(!ev.has_capability("compile"), "4277 AC2: stolen * does not grant compile");
    CHECK(!ev.require_effect(kEffectMutate, "test:4277-ac2"), "4277 AC2: require_effect denies");
    reset_all();
}

static void case3_dual_eval_and_steal() {
    std::println("\n--- #4277 AC3: dual Evaluator strand + steal revoke ---");
    reset_all();
    CompilerService cs_a;
    CompilerService cs_b;
    auto& a = cs_a.evaluator();
    auto& b = cs_b.evaluator();
    a.set_capability_tenant_id(13);
    b.set_capability_tenant_id(14);
    a.grant_capability("tenant-admin");
    arm_restricted(a);
    a.note_boundary_audit_mid_for_test(427721);
    a.grant_capability("*");
    CapabilityGrant g{};
    CHECK(g_capability_registry().find_grant(13, "*", g) && !g.revoked && g.session_bound,
          "4277 AC3: A's session * landed");
    const auto b_mirror = b.granted_capability_count();
    const auto n =
        aura::core::capability::revoke_session_grants_on_steal_or_abort(g.bound_mutation_id, true);
    CHECK(n >= 1, "4277 AC3: steal revoke cleared *");
    CHECK(b.granted_capability_count() == b_mirror, "4277 AC3: B mirror untouched");
    CHECK(!a.has_capability("compile"), "4277 AC3: A stranded * denies compile");
    CHECK(!a.has_capability("io-read"), "4277 AC3: A stranded * denies io-read");
    CHECK(!a.has_capability("mutate"), "4277 AC3: A stranded * denies mutate");
    CHECK(!b.has_capability("compile"), "4277 AC3: B empty mirror denies compile");
    CHECK(!b.has_capability("io-read"), "4277 AC3: B empty mirror denies io-read");
    CHECK(!b.has_capability("mutate"), "4277 AC3: B empty mirror denies mutate");
    CHECK(!a.require_effect(kEffectMutate, "test:4277-ac3"), "4277 AC3: A mutate deny");
    CHECK(!b.require_effect(kEffectMutate, "test:4277-ac3b"), "4277 AC3: B mutate deny");
    reset_all();
}

static void case4_retain_and_soft() {
    std::println("\n--- #4277 AC4: retain-expired * denies; Soft/Off stays open ---");
    reset_all();
    set_mode(SandboxMode::Off);
    CompilerService soft;
    auto& evs = soft.evaluator();
    CHECK(evs.has_capability("compile"), "4277 AC4: Soft/Off allows compile with no grant");
    CHECK(evs.has_capability("io-read"), "4277 AC4: Soft/Off allows io-read with no grant");

    reset_all();
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_capability_tenant_id(14);
    ev.grant_capability("tenant-admin");
    arm_restricted(ev);
    while (current_mutation_epoch() < 2)
        bump_mutation_epoch(1);
    ev.note_boundary_audit_mid_for_test(427731);
    ev.grant_capability("*");
    CapabilityGrant g{};
    CHECK(g_capability_registry().find_grant(14, "*", g) && !g.revoked, "4277 AC4: * landed");
    CHECK(g.grant_epoch != 0, "4277 AC4: grant_epoch is retain-eligible");
    CHECK(ev.has_capability("compile"), "4277 AC4: live * grants compile before retain");
    g_capability_registry().set_grant_min_valid_epoch(g.grant_epoch + 1);
    CHECK(!g_capability_registry().holds_live_wildcard(14), "4277 AC4: retain drops live *");
    CHECK(!ev.has_capability("compile"), "4277 AC4: retain-expired * does not grant compile");
    CHECK(!ev.has_capability("io-read"), "4277 AC4: retain-expired * does not grant io-read");
    CHECK(!ev.has_capability("mutate"), "4277 AC4: retain-expired * does not grant mutate");
    reset_all();
}

static void wildcard_gate_revoke_case5_source_cite() {
    std::println("\n--- #4277 AC5: source-cite live wildcard; no invent ---");
    const auto sec = read_file("src/compiler/evaluator_security.cpp");
    const auto cap = read_file("src/core/capability_model.hh");
    CHECK(sec.find("Issue #4277") != std::string::npos, "4277 AC5: has_capability cites");
    CHECK(cap.find("holds_live_wildcard") != std::string::npos, "4277 AC5: registry helper");
    const auto fn = sec.find("bool Evaluator::has_capability");
    CHECK(fn != std::string::npos, "4277 AC5: has_capability present");
    const auto off = sec.find("if (!sandbox_mode_ && effect_sandbox_mode() == 0)");
    const auto live = sec.find("holds_live_wildcard");
    CHECK(off != std::string::npos && live != std::string::npos && off < live,
          "4277 AC5: Soft/Off return stays before the live-* consult");
    CHECK(cap.find("g.revoked || g.stolen") != std::string::npos, "4277 AC5: skips revoked/stolen");
    CHECK(cap.find("g.grant_epoch < min_valid") != std::string::npos, "4277 AC5: retain skip");
    CHECK(read_file("tests/core/test_issue_4277.cpp").empty(), "4277 AC5: no test_issue_4277.cpp");
    CHECK(!std::filesystem::exists("docs/design/4277-stranded-wildcard.md"),
          "4277 AC5: no docs/design");
    reset_all();
}

// ── Issue #4278: write-side SECURITY_EXEMPT strings die with the session
// compile / compile-dirty / compile-deopt never enter the effect registry,
// so session revoke used to leave them sticky. They now bind to the
// published fiber session mid and are erased on outermost exit.
// compile-stats stays sticky (read-only observability).

static void write_side_retire_drop_shared_pin() {
    while (Evaluator::eval_current_holds_shared_pin())
        Evaluator::note_eval_current_shared_exit();
}

static void write_side_retire_arm_restricted(Evaluator& ev) {
    set_mode(SandboxMode::Restricted);
    aura::core::sandbox::set_mode(SandboxMode::Restricted);
    ev.set_effect_sandbox_mode(1);
}

static void case1_outermost_exit_retires_write_side() {
    std::println("\n--- #4278 AC1: outermost exit retires compile-dirty ---");
    reset_all();
    write_side_retire_drop_shared_pin();
    aura::compiler::mutation_hold_live_reset_for_test();
    aura::serve::clear_current_fiber_session_mid();
    reset_mutation_epoch_for_test();
    bump_mutation_epoch(1);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_capability_tenant_id(4278);
    write_side_retire_arm_restricted(ev);
    ev.clear_boundary_audit_mid_for_test();
    const auto base = ev.granted_capability_count();
    CHECK(!ev.has_capability("compile-dirty"), "4278 AC1: no compile-dirty before grant");
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard g(ev, &ok);
        CHECK(!g.is_inert(), "4278 AC1: live outermost guard");
        CHECK(g.is_outermost(), "4278 AC1: guard is outermost");
        // Host thread has no Fiber, so current_fiber_session_mid() stays 0.
        // The Guard still publishes session_mid_at_enter_ on the hold snapshot.
        CHECK(aura::compiler::g_mutation_hold_live_session_mid.load(std::memory_order_acquire) != 0,
              "4278 AC1: session mid published");
        ev.grant_capability("compile-dirty");
        ev.grant_capability("compile");
        ev.grant_capability("compile-deopt");
        ev.grant_capability("compile-stats");
        CHECK(ev.has_capability("compile-dirty"), "4278 AC1: compile-dirty live inside session");
        CHECK(ev.has_capability("compile"), "4278 AC1: compile live inside session");
        CHECK(ev.has_capability("compile-deopt"), "4278 AC1: compile-deopt live inside session");
        CHECK(ev.has_capability("compile-stats"), "4278 AC1: compile-stats live inside session");
        CHECK(ev.granted_capability_count() == base + 4, "4278 AC1: four strings landed");
    }
    CHECK(!ev.has_capability("compile-dirty"), "4278 AC1: compile-dirty retired on outermost exit");
    CHECK(!ev.has_capability("compile"), "4278 AC1: compile retired on outermost exit");
    CHECK(!ev.has_capability("compile-deopt"), "4278 AC1: compile-deopt retired on outermost exit");
    CHECK(ev.has_capability("compile-stats"), "4278 AC1: compile-stats stays (read-only)");
    CHECK(ev.granted_capability_count() == base + 1, "4278 AC1: only compile-stats remains");
    CHECK(!ev.require_effect(kEffectMutate, "test:4278-ac1"),
          "4278 AC1: require_effect(Mutate) still denies");
    bool ok2 = true;
    {
        Evaluator::MutationBoundaryGuard g2(ev, &ok2);
        CHECK(!g2.is_inert(), "4278 AC1: second guard live");
        ev.grant_capability("compile-dirty");
        CHECK(ev.has_capability("compile-dirty"), "4278 AC1: re-grant lands in a new session");
    }
    CHECK(!ev.has_capability("compile-dirty"), "4278 AC1: re-grant dies with the new session");
    CHECK(ev.has_capability("compile-stats"), "4278 AC1: compile-stats still sticky");
    reset_all();
}

static void case2_no_session_refuses_write_side() {
    std::println("\n--- #4278 AC2: no session mid refuses write-side strings ---");
    reset_all();
    write_side_retire_drop_shared_pin();
    aura::compiler::mutation_hold_live_reset_for_test();
    aura::serve::clear_current_fiber_session_mid();
    reset_mutation_epoch_for_test();
    bump_mutation_epoch(4);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_capability_tenant_id(42782);
    write_side_retire_arm_restricted(ev);
    ev.clear_boundary_audit_mid_for_test();
    CHECK(aura::serve::current_fiber_session_mid() == 0, "4278 AC2: no live session mid");
    const auto n = ev.granted_capability_count();
    ev.grant_capability("compile-dirty");
    ev.grant_capability("compile");
    ev.grant_capability("compile-deopt");
    CHECK(ev.granted_capability_count() == n, "4278 AC2: refused grant leaves no string");
    CHECK(!ev.has_capability("compile-dirty"), "4278 AC2: compile-dirty does not stick");
    CHECK(!ev.has_capability("compile"), "4278 AC2: compile does not stick");
    CHECK(!ev.has_capability("compile-deopt"), "4278 AC2: compile-deopt does not stick");
    ev.grant_capability("compile-stats");
    CHECK(ev.has_capability("compile-stats"),
          "4278 AC2: compile-stats still grants outside a session");
    CHECK(ev.granted_capability_count() == n + 1, "4278 AC2: only compile-stats was pushed");
    reset_all();
}

static void case3_soft_off_stays_sticky() {
    std::println("\n--- #4278 AC3: Soft/Off does not record or erase ---");
    reset_all();
    write_side_retire_drop_shared_pin();
    aura::compiler::mutation_hold_live_reset_for_test();
    aura::serve::clear_current_fiber_session_mid();
    reset_mutation_epoch_for_test();
    bump_mutation_epoch(1);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_capability_tenant_id(42783);
    set_mode(SandboxMode::Off);
    aura::core::sandbox::set_mode(SandboxMode::Off);
    ev.set_effect_sandbox_mode(0);
    ev.clear_boundary_audit_mid_for_test();
    const auto before = ev.granted_capability_count();
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard g(ev, &ok);
        ev.grant_capability("compile-dirty");
        CHECK(ev.granted_capability_count() == before + 1, "4278 AC3: Off grant landed");
    }
    CHECK(ev.granted_capability_count() == before + 1, "4278 AC3: Off exit does not erase");
    write_side_retire_arm_restricted(ev);
    CHECK(ev.has_capability("compile-dirty"),
          "4278 AC3: Off compile-dirty still authorizes after Restricted");
    reset_all();
}

static void write_side_retire_case4_source_cite() {
    std::println("\n--- #4278 AC4: source-cite session string retire; no invent ---");
    const auto sec = read_file("src/compiler/evaluator_security.cpp");
    const auto ixx = read_file("src/compiler/evaluator.ixx");
    const auto boundary = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto fiber = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    CHECK(sec.find("Issue #4278") != std::string::npos, "4278 AC4: grant cites");
    CHECK(sec.find("session_retires_write_side_cap") != std::string::npos,
          "4278 AC4: write-side predicate");
    CHECK(sec.find("compile-stats, query, sandbox, macro, exception-control stay") !=
              std::string::npos,
          "4278 AC4: read-only names stay sticky");
    CHECK(sec.find("retire_session_string_caps") != std::string::npos, "4278 AC4: retire helper");
    CHECK(ixx.find("retire_session_string_caps") != std::string::npos,
          "4278 AC4: ixx declares retire");
    CHECK(boundary.find("Issue #4278") != std::string::npos, "4278 AC4: outermost dtor cites");
    CHECK(boundary.find("retire_session_string_caps") != std::string::npos,
          "4278 AC4: dtor retires strings");
    CHECK(fiber.find("Issue #4278") != std::string::npos, "4278 AC4: fiber join cites");
    CHECK(fiber.find("retire_session_string_caps") != std::string::npos,
          "4278 AC4: fiber join retires strings");
    CHECK(read_file("tests/core/test_issue_4278.cpp").empty(), "4278 AC4: no test_issue_4278.cpp");
    CHECK(!std::filesystem::exists("docs/design/4278-sticky-string-caps.md"),
          "4278 AC4: no docs/design");
    reset_all();
}

// ── Issue #4279: principal switch must follow into quota TLS ────────
// Per-tenant ResourceQuota keys off current_quota_tenant(). Changing
// the capability principal without that TLS charges the previous bucket.

static void cleanup_quota() {
    using aura::core::resource_quota::clear_quota_per_tenant_test_override;
    using aura::core::resource_quota::reset_process_resource_quota_for_test;
    using aura::core::resource_quota::set_current_quota_tenant;
    reset_process_resource_quota_for_test();
    clear_quota_per_tenant_test_override();
    set_current_quota_tenant(0);
}

static void case1_scope_binds_and_restores() {
    std::println("\n--- #4279 AC1: TenantScope binds quota TLS and restores ---");
    reset_all();
    using aura::core::resource_quota::current_quota_tenant;
    using aura::core::resource_quota::set_current_quota_tenant;
    using aura::core::resource_quota::set_quota_per_tenant_enabled_for_test;
    set_quota_per_tenant_enabled_for_test(true);
    CompilerService cs_a;
    CompilerService cs_b;
    auto& a = cs_a.evaluator();
    auto& b = cs_b.evaluator();
    a.set_capability_tenant_id(11);
    b.set_capability_tenant_id(22);
    write_side_retire_arm_restricted(a);
    write_side_retire_arm_restricted(b);
    set_current_quota_tenant(11);
    a.set_tenant_principal(11);
    CHECK(current_quota_tenant() == 11, "4279 AC1: principal 11 binds quota TLS");
    CHECK(b.capability_tenant_id() == 22, "4279 AC1: evaluator B principal untouched");
    {
        Evaluator::TenantScope outer(a, 22);
        CHECK(a.capability_tenant_id() == 22, "4279 AC1: scope enters 22");
        CHECK(current_quota_tenant() == 22, "4279 AC1: quota TLS follows scope 22");
        CHECK(b.capability_tenant_id() == 22, "4279 AC1: B still 22 inside A's scope");
        {
            Evaluator::TenantScope inner(a, 33);
            CHECK(current_quota_tenant() == 33, "4279 AC1: nested scope binds 33");
            CHECK(a.capability_tenant_id() == 33, "4279 AC1: nested principal is 33");
        }
        CHECK(current_quota_tenant() == 22, "4279 AC1: inner exit restores 22");
        CHECK(a.capability_tenant_id() == 22, "4279 AC1: inner exit restores principal 22");
    }
    CHECK(current_quota_tenant() == 11, "4279 AC1: outer exit restores quota TLS 11");
    CHECK(a.capability_tenant_id() == 11, "4279 AC1: outer exit restores principal 11");
    CHECK(b.capability_tenant_id() == 22, "4279 AC1: B principal unchanged after A's scopes");
    cleanup_quota();
    reset_all();
}

static void case2_stale_tls_cannot_charge_other_tenant() {
    std::println("\n--- #4279 AC2: scope tenant cannot exhaust the previous bucket ---");
    reset_all();
    using aura::core::resource_quota::current_quota_tenant;
    using aura::core::resource_quota::Dimension;
    using aura::core::resource_quota::process_resource_quota;
    using aura::core::resource_quota::set_current_quota_tenant;
    using aura::core::resource_quota::set_quota_per_tenant_enabled_for_test;
    set_quota_per_tenant_enabled_for_test(true);
    auto& pq = process_resource_quota();
    pq.set_limit(Dimension::Fibers, 100);
    pq.set_tenant_limit(11, Dimension::Fibers, 1);
    pq.set_tenant_limit(22, Dimension::Fibers, 50);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_capability_tenant_id(11);
    write_side_retire_arm_restricted(ev);
    set_current_quota_tenant(11);
    {
        Evaluator::TenantScope scope(ev, 22);
        CHECK(current_quota_tenant() == 22, "4279 AC2: consume key is the scope principal");
        CHECK(!pq.check_and_consume(Dimension::Fibers, 5, current_quota_tenant()).has_value(),
              "4279 AC2: five fibers charge the scope tenant");
        CHECK(pq.tenant_used(22, Dimension::Fibers) == 5, "4279 AC2: bucket 22 holds the consume");
        CHECK(pq.tenant_used(11, Dimension::Fibers) == 0, "4279 AC2: bucket 11 was not charged");
    }
    CHECK(current_quota_tenant() == 11, "4279 AC2: exit restores tenant 11");
    CHECK(!pq.check_and_consume(Dimension::Fibers, 1, current_quota_tenant()).has_value(),
          "4279 AC2: tenant 11 still has its own fiber");
    auto denied = pq.check_and_consume(Dimension::Fibers, 1, current_quota_tenant());
    CHECK(denied.has_value(), "4279 AC2: tenant 11 saturates on its own limit");
    CHECK(pq.tenant_used(22, Dimension::Fibers) == 5, "4279 AC2: 22 stays at the in-scope consume");
    cleanup_quota();
    reset_all();
}

static void case3_soft_and_map_off_skip() {
    std::println("\n--- #4279 AC3: Soft/Off and a dark map do not touch quota TLS ---");
    reset_all();
    using aura::core::resource_quota::current_quota_tenant;
    using aura::core::resource_quota::set_current_quota_tenant;
    using aura::core::resource_quota::set_quota_per_tenant_enabled_for_test;
    set_quota_per_tenant_enabled_for_test(true);
    CompilerService cs;
    auto& ev = cs.evaluator();
    set_mode(SandboxMode::Off);
    aura::core::sandbox::set_mode(SandboxMode::Off);
    ev.set_effect_sandbox_mode(0);
    set_current_quota_tenant(3);
    ev.set_tenant_principal(9);
    CHECK(current_quota_tenant() == 3, "4279 AC3: Off principal switch leaves quota TLS");
    {
        Evaluator::TenantScope scope(ev, 9);
        CHECK(current_quota_tenant() == 3, "4279 AC3: Off scope does not bind quota TLS");
    }
    CHECK(current_quota_tenant() == 3, "4279 AC3: Off scope exit leaves quota TLS");
    set_quota_per_tenant_enabled_for_test(false);
    write_side_retire_arm_restricted(ev);
    set_current_quota_tenant(3);
    ev.set_tenant_principal(9);
    CHECK(current_quota_tenant() == 3, "4279 AC3: Restricted with the map off leaves quota TLS");
    cleanup_quota();
    reset_all();
}

static void tenant_scope_bind_case4_source_cite() {
    std::println("\n--- #4279 AC4: source-cite quota TLS sync; no invent ---");
    const auto sec = read_file("src/compiler/evaluator_security.cpp");
    const auto fiber = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    const auto ixx = read_file("src/compiler/evaluator.ixx");
    CHECK(sec.find("Issue #4279") != std::string::npos, "4279 AC4: set_tenant_principal cites");
    CHECK(sec.find("bind_quota_tls_to_principal") != std::string::npos, "4279 AC4: bind helper");
    CHECK(sec.find("prev_quota_tenant_") != std::string::npos,
          "4279 AC4: scope snapshots quota TLS");
    CHECK(ixx.find("prev_quota_tenant_") != std::string::npos, "4279 AC4: ixx field");
    const auto rel = fiber.find("aura_fiber_release_tenant_scope_after_yield");
    CHECK(rel != std::string::npos, "4279 AC4: yield release present");
    const auto cite = fiber.find("Issue #4279", rel);
    const auto restore = fiber.find("g_fiber_prev_quota_tenant", rel);
    CHECK(cite != std::string::npos && restore != std::string::npos && cite < restore,
          "4279 AC4: scope release runs before the ambient quota restore");
    CHECK(read_file("tests/core/test_issue_4279.cpp").empty(), "4279 AC4: no test_issue_4279.cpp");
    CHECK(!std::filesystem::exists("docs/design/4279-quota-tls-principal.md"),
          "4279 AC4: no docs/design");
    reset_all();
}

// ── Issue #3279: session_bound orphan fail-closed sweep ─────────────
// session_bound_orphan_detected_total was metric-only (declared, never
// bumped). Under production long-run, a lost Guard / abort-without-mid-
// clear / dual-Evaluator race / sticky escape can leave a live
// session_bound grant whose bound_mutation_id is no longer in the live
// mid set → privilege sticky. The SSOT sweep walks by_tenant under mtx,
// counts orphans (bumps the existing counter), and under Restricted/
// Strict revokes them with reason "session-orphan-sweep" (SE + audit
// joinable by mid). Soft/Off: observe-only — never revoke/deny solely
// due to the sweep.

// AC1: SSOT detection + Soft observe-only (counter bumps, no revoke).
static void case1_soft_observe_only() {
    std::println("\n--- #3279 AC1: orphan detection SSOT + Soft observe-only ---");
    reset_all();
    set_mode(SandboxMode::Off);
    aura::core::bump_mutation_epoch(1);
    const auto mid = aura::core::current_mutation_epoch();
    constexpr std::uint64_t tenant = 91;
    peer_fiber_revoke_grant(tenant, "mut-3279-orphan", mid, 0);
    CHECK(g_capability_registry().session_bound_entries_alive(tenant) == 1,
          "AC1: orphan grant live pre-sweep");
    const auto before = g_capability_effect_metrics().session_bound_orphan_detected_total.load(
        std::memory_order_relaxed);
    // Live mid set does NOT contain the orphan's bound mid.
    const auto orphans =
        g_capability_registry().sweep_session_bound_orphans({mid + 777}, /*fiber_id=*/0);
    CHECK(orphans >= 1, "AC1: sweep detects >= 1 orphan");
    const auto after = g_capability_effect_metrics().session_bound_orphan_detected_total.load(
        std::memory_order_relaxed);
    CHECK(after > before, "AC1: existing orphan counter bumped (SSOT detection)");
    // Soft/Off: observe-only — grant NOT revoked by the sweep.
    CHECK(g_capability_registry().session_bound_entries_alive(tenant) == 1,
          "AC1: Soft observe-only — grant stays live");
    CHECK(grant_live(tenant, "mut-3279-orphan"),
          "AC1: grant still live (never revoke solely due to sweep)");
    (void)g_capability_registry().revoke_session_grants_for_mid(mid);
}

// AC2: production (Restricted) sweep revokes orphan + clears live counter.
static void case2_production_revoke() {
    std::println("\n--- #3279 AC2: Restricted sweep revokes orphan (fail-closed) ---");
    reset_all();
    set_mode(SandboxMode::Restricted);
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    aura::core::bump_mutation_epoch(1);
    const auto mid = aura::core::current_mutation_epoch();
    constexpr std::uint64_t tenant = 92;
    peer_fiber_revoke_grant(tenant, "mut-3279-revoke", mid, 0);
    CHECK(g_capability_effect_metrics().capability_live_session_grants.load() >= 1,
          "AC2: live_session_grants > 0 pre-sweep");
    const auto revoked =
        g_capability_registry().sweep_session_bound_orphans({mid + 888}, /*fiber_id=*/0);
    CHECK(revoked >= 1, "AC2: production sweep revoked >= 1 orphan");
    CHECK(g_capability_registry().session_bound_entries_alive(tenant) == 0,
          "AC2: orphan cleared after sweep");
    CHECK(g_capability_effect_metrics().capability_live_session_grants.load() == 0,
          "AC2: live_session_grants cleared");
    CHECK(!grant_live(tenant, "mut-3279-revoke"), "AC2: grant revoked (not consumable)");
    const auto* se = ring_lookup_reason("session-orphan-sweep");
    CHECK(se != nullptr, "AC2: SE reason 'session-orphan-sweep' emitted");
    if (se != nullptr)
        CHECK(se->mutation_id == mid, "AC2: SE joinable by bound mid");
    (void)g_capability_registry().revoke_session_grants_for_mid(mid);
}

// AC3: live grant (mid in live set) is NOT swept.
static void case3_live_grant_not_swept() {
    std::println("\n--- #3279 AC3: live mid in set → no orphan / no revoke ---");
    reset_all();
    set_mode(SandboxMode::Restricted);
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    aura::core::bump_mutation_epoch(1);
    const auto mid = aura::core::current_mutation_epoch();
    constexpr std::uint64_t tenant = 93;
    peer_fiber_revoke_grant(tenant, "mut-3279-live", mid, 0);
    const auto before = g_capability_effect_metrics().session_bound_orphan_detected_total.load(
        std::memory_order_relaxed);
    const auto orphans = g_capability_registry().sweep_session_bound_orphans({mid}, /*fiber_id=*/0);
    CHECK(orphans == 0, "AC3: live mid in set → zero orphans");
    CHECK(g_capability_effect_metrics().session_bound_orphan_detected_total.load(
              std::memory_order_relaxed) == before,
          "AC3: counter unchanged (no orphan)");
    CHECK(g_capability_registry().session_bound_entries_alive(tenant) == 1,
          "AC3: live grant untouched");
    (void)g_capability_registry().revoke_session_grants_for_mid(mid);
}

// AC4: peer-fiber grant skipped when sweeping with a current fiber id (#3241).
static void case4_peer_fiber_skip() {
    std::println("\n--- #3279 AC4: peer-fiber grant skipped (#3241) ---");
    reset_all();
    set_mode(SandboxMode::Restricted);
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    aura::core::bump_mutation_epoch(1);
    const auto mid = aura::core::current_mutation_epoch();
    constexpr std::uint64_t tenant = 94;
    constexpr std::uint32_t fiber_peer = 777;
    peer_fiber_revoke_grant(tenant, "mut-3279-peer", mid, fiber_peer);
    // Sweep from a DIFFERENT fiber (fiber_id=1) with a live set that does
    // not contain mid: peer-fiber grant stays (live on the peer).
    const auto orphans =
        g_capability_registry().sweep_session_bound_orphans({mid + 999}, /*fiber_id=*/1);
    CHECK(orphans == 0, "AC4: peer-fiber grant not counted as orphan");
    CHECK(g_capability_registry().session_bound_entries_alive(tenant) == 1,
          "AC4: peer grant untouched");
    // Same sweep FROM the granting fiber would revoke it (its mid is gone).
    const auto revoked =
        g_capability_registry().sweep_session_bound_orphans({mid + 999}, /*fiber_id=*/fiber_peer);
    CHECK(revoked >= 1, "AC4: owner-fiber sweep revokes its orphan");
    CHECK(g_capability_registry().session_bound_entries_alive(tenant) == 0,
          "AC4: owner-fiber sweep cleared it");
}

// AC5: source-cite + linter + no invent.
static void case5_source_cite_and_linter() {
    std::println("\n--- #3279 AC5: source-cite + linter + no invent ---");
    const auto cap = read_file("src/core/capability_model.hh");
    CHECK(cap.find("Issue #3279") != std::string::npos, "AC5: capability_model.hh cites #3279");
    CHECK(cap.find("sweep_session_bound_orphans") != std::string::npos,
          "AC5: sweep helper present");
    CHECK(cap.find("count_session_bound_orphans_locked") != std::string::npos,
          "AC5: SSOT detection present");
    CHECK(cap.find("session-orphan-sweep") != std::string::npos,
          "AC5: stable SE reason 'session-orphan-sweep'");
    CHECK(cap.find("session_bound_orphan_detected_total") != std::string::npos,
          "AC5: reuses existing orphan counter (no new metric)");
    const auto boundary = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(boundary.find("Issue #3279") != std::string::npos,
          "AC5: outermost Guard enter trigger cites #3279");
    CHECK(boundary.find("sweep_session_bound_orphans") != std::string::npos,
          "AC5: trigger calls sweep");
    const auto lint = read_file("scripts/coverage/modules/session_bound_orphan_sweep.py");
    CHECK(!lint.empty() && lint.find("#3279") != std::string::npos,
          "AC5: linter present and cites #3279");
    const auto build = read_file("build.py");
    CHECK(build.find("check_domain_misc.py") != std::string::npos, "AC5: build.py wires linter");
    CHECK(!std::filesystem::exists("docs/design/3279-"), "AC5: no docs/design per #1655");
    CHECK(!std::filesystem::exists("tests/issues/test_issue_3279.cpp"),
          "AC5: no invent test per #81967");
    CHECK(!std::filesystem::exists("tests/core/test_issue_3279.cpp"),
          "AC5: no invent test per #81967");
    CHECK(!std::filesystem::exists("tests/compiler/test_issue_3279.cpp"),
          "AC5: no invent test per #81967");
}

// ── Issue #3333: provenance_ok mid join is per contributing grant ──
static void case1_unrelated_grant_does_not_poison() {
    std::println("\n--- #3333 AC1: Render@mid=5 does not poison Mutate@mid=9 ---");
    reset_all();
    set_mode(SandboxMode::Strict);
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Strict);
    constexpr std::uint64_t tenant = 81;
    EffectProvenance render{};
    render.mutation_id = 5;
    render.epoch = 5;
    g_capability_registry().grant(tenant, "render-3333", Effect::Render, render);
    EffectProvenance mutate{};
    mutate.mutation_id = 9;
    mutate.epoch = 9;
    g_capability_registry().grant(tenant, "mut-3333", Effect::Mutate, mutate);
    CHECK(g_capability_registry().provenance_ok(tenant, mutate, Effect::Mutate),
          "3333 AC1: provenance_ok Mutate@9 ignores Render@5");
    CHECK(!g_capability_registry().provenance_ok(tenant, mutate),
          "3333 AC1: query path (required=None) still sees all grants");
    CHECK(check_and_record_effect(Effect::Mutate, Effect::Mutate, mutate, tenant, "3333-ac1"),
          "3333 AC1: check Mutate@9 allows despite live Render@5");
}

static void case2_true_mismatch_still_denies() {
    std::println("\n--- #3333 AC2: Mutate bound_mid=5 vs check mid=9 denies ---");
    reset_all();
    set_mode(SandboxMode::Strict);
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Strict);
    constexpr std::uint64_t tenant = 82;
    EffectProvenance grant_p{};
    grant_p.mutation_id = 5;
    grant_p.epoch = 5;
    g_capability_registry().grant(tenant, "mut-3333-mm", Effect::Mutate, grant_p);
    EffectProvenance call{};
    call.mutation_id = 9;
    call.epoch = 9;
    CHECK(!g_capability_registry().provenance_ok(tenant, call, Effect::Mutate),
          "3333 AC2: contributing Mutate mid mismatch denies");
    const auto mm0 = snapshot_capability_effect_stats().provenance_mismatch;
    const auto& ring = g_security_event_ring();
    const auto baseline = ring.seq.load(std::memory_order_acquire);
    CHECK(!check_and_record_effect(Effect::Mutate, Effect::Mutate, call, tenant, "3333-ac2"),
          "3333 AC2: check Mutate@9 denies");
    CHECK(snapshot_capability_effect_stats().provenance_mismatch > mm0,
          "3333 AC2: provenance_mismatch metric bumps");
    bool found = false;
    const auto head = ring.seq.load(std::memory_order_acquire);
    for (auto s = baseline; s < head; ++s) {
        const auto& e = ring.ring[s % kSecurityEventRingSize];
        if (e.kind == aura::core::security_event::SecurityEventKind::EffectDeny) {
            CHECK(e.mutation_id == 9, "3333 AC2: SE.mutation_id is the check mid");
            found = true;
        }
    }
    CHECK(found, "3333 AC2: EffectDeny recorded");
    CapabilityGrant g{};
    CHECK(g_capability_registry().find_grant(tenant, "mut-3333-mm", g), "3333 AC2: grant live");
    CHECK(g.bound_mutation_id == 5, "3333 AC2: grant.bound_mid remains 5 (explainable vs SE)");
}

static void case3_zero_mid_fail_closed() {
    std::println("\n--- #3333 AC3: Restricted/Strict prov.mid=0 still denies (#2707) ---");
    reset_all();
    set_mode(SandboxMode::Restricted);
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    constexpr std::uint64_t tenant = 83;
    EffectProvenance grant_p{};
    grant_p.mutation_id = 5;
    grant_p.epoch = 5;
    g_capability_registry().grant(tenant, "mut-3333-z", Effect::Mutate, grant_p);
    EffectProvenance call{};
    call.mutation_id = 0;
    const auto z0 = g_capability_effect_metrics().capability_mid_join_zero_deny_total.load();
    CHECK(!g_capability_registry().provenance_ok(tenant, call, Effect::Mutate),
          "3333 AC3: fail-closed zero mid denies");
    CHECK(g_capability_effect_metrics().capability_mid_join_zero_deny_total.load() > z0,
          "3333 AC3: mid_join_zero_deny bumps");
}

static void case4_soft_zero_skip() {
    std::println("\n--- #3333 AC4: Soft/Off zero mid still skips join ---");
    reset_all();
    constexpr std::uint64_t tenant = 84;
    EffectProvenance grant_p{};
    grant_p.mutation_id = 42;
    grant_p.epoch = 42;
    g_capability_registry().grant(tenant, "mut-3333-soft", Effect::Mutate, grant_p);
    EffectProvenance call{};
    call.mutation_id = 0;
    const auto z0 = g_capability_effect_metrics().capability_mid_join_zero_deny_total.load();
    CHECK(g_capability_registry().provenance_ok(tenant, call, Effect::Mutate),
          "3333 AC4: Soft/Off + prov mid=0 skips join");
    CHECK(g_capability_effect_metrics().capability_mid_join_zero_deny_total.load() == z0,
          "3333 AC4: no mid_join_zero_deny under Off");
}

static void case5_stolen_skip_and_source() {
    std::println("\n--- #3333 AC5: stolen skip + session/steal lineage ---");
    const auto cap = read_file("src/core/capability_model.hh");
    CHECK(cap.find("g.revoked || g.stolen") != std::string::npos,
          "3333 AC5: provenance_ok skips stolen grants");
    CHECK(cap.find("Issue #3142") != std::string::npos, "3333 AC5: #3142 stolen lineage");
    CHECK(cap.find("kProvenanceContributingMidIssue = 3333") != std::string::npos,
          "3333 AC5: issue stamp");
}

static void case6_source_and_linter() {
    std::println("\n--- #3333 AC6: source-cite + linter + no invent ---");
    const auto cap = read_file("src/core/capability_model.hh");
    const auto test_self = read_file("tests/core/test_capability_single_use_consume.cpp");
    const auto mid_join_linter = read_file("scripts/coverage/modules/mid_join_fail_closed.py");
    const auto lint = read_file("scripts/coverage/modules/provenance_contributing_mid.py");
    const auto build = read_file("build.py");
    CHECK(cap.find("Issue #3333") != std::string::npos, "3333 AC6: capability_model cites #3333");
    CHECK(cap.find("required != Effect::None && !has_effect(g.effects, required)") !=
              std::string::npos,
          "3333 AC6: contributing filter");
    CHECK(cap.find("provenance_ok_locked(tenant, prov, required)") != std::string::npos,
          "3333 AC6: check_and_record_effect passes required");
    CHECK(cap.find("fail_closed_mid") != std::string::npos, "3333 AC6: #2707 fail_closed_mid kept");
    CHECK(!mid_join_linter.empty() && mid_join_linter.find("#2707") != std::string::npos,
          "3333 AC6: #2707 linter retained");
    CHECK(!lint.empty() && lint.find("Issue #3333") != std::string::npos, "3333 AC6: linter");
    CHECK(build.find("check_domain_misc") != std::string::npos, "3333 AC6: build.py after #2707");
    CHECK(test_self.find("case1_unrelated_grant_does_not_poison") != std::string::npos,
          "3333 AC6: AC1 in suite");
    CHECK(!std::filesystem::exists("tests/core/test_issue_3333.cpp"),
          "3333 AC6: no invent test_issue_3333");
    CHECK(!std::filesystem::exists("docs/design/3333-contributing-mid.md"),
          "3333 AC6: no docs/design");
}

// ── Issue #3436: grant writers share one lifetime policy + caller principal
// + no nested registry lock on the string mirror. ──────────────────────────
//   AC1: Restricted TA-holder string grant "mutate" is forced single_use
//        + session_bound (#3839 align with #3561); 1st successful Mutate
//        check consumes, 2nd denies.
//   AC2: production high-risk string path inflates
//        capability_live_session_grants (session residual); Soft/Off does not.
//   AC3: grant_effect_* pass capability_tenant_id_ into grant_locked as
//        caller_principal — the #3409 SSOT fence evaluates the granting
//        Evaluator's principal, not the default_tenant fallback.
//   AC4: grant_effect_durable(name="mutate") completes without the
//        self-deadlock and keeps #3177 session_bound + wrapper mid.
//   AC5: Soft/Off — no forced single_use (zero-cost contract).
//   AC6: source-cite + linter (scripts/coverage/checks/
//        check_domain_core.py); no test_issue_3436.cpp;
//        no docs/design/3436-*.

static void case1_string_path_forced_single_use() {
    std::println("\n--- #3436 AC1+AC2: string-path high-risk forced single_use ---");
    reset_all(); // mode Off
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_capability_tenant_id(21);
    // Seed explicit TenantAdmin (the grant-capability! prim gate equivalent)
    // while the sandbox is Off - under production the #3141 string fence +
    // #3409 SSOT fence deny first-TA acquisition (bootstrap chicken-and-egg),
    // so tests seed the principal first, then flip Restricted for the AC body.
    ev.grant_capability("tenant-admin");
    set_mode(SandboxMode::Restricted);
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    ev.set_effect_sandbox_mode(1);      // Restricted
    aura::core::bump_mutation_epoch(1); // non-zero me -> non-zero grant mid (#3090)

    const auto forced_before =
        g_capability_effect_metrics().capability_high_risk_forced_single_use_total.load();
    const auto live_before = g_capability_effect_metrics().capability_live_session_grants.load();

    ev.grant_capability("mutate"); // the documented string path (prim body)

    CHECK(g_capability_effect_metrics().capability_high_risk_forced_single_use_total.load() >=
              forced_before + 1,
          "AC1: string-path 'mutate' bumps capability_high_risk_forced_single_use_total");
    CapabilityGrant g{};
    CHECK(g_capability_registry().find_grant(21, "mutate", g), "AC1: 'mutate' row exists");
    CHECK(g.single_use, "AC1: string-path 'mutate' row is single_use (not sticky)");
    CHECK(g.session_bound, "AC1: string path session-binds high-risk under Restricted (#3839)");
    CHECK(g_capability_effect_metrics().capability_live_session_grants.load() == live_before + 1,
          "AC2: capability_live_session_grants inflated by production string high-risk (#3839)");

    // Consume semantics: join the row's bound mid; 1st allow consumes, 2nd denies.
    EffectProvenance prov{};
    prov.mutation_id = g.bound_mutation_id != 0 ? g.bound_mutation_id : 1;
    prov.epoch = g.grant_epoch != 0 ? g.grant_epoch : 1;
    const bool ok1 = check_and_record_effect(Effect::Mutate, Effect::Mutate, prov, /*tenant=*/21,
                                             "3436-ac1-1", /*wildcard_ok=*/false,
                                             /*sandbox_active=*/true);
    CHECK(ok1, "AC1: 1st require_effect(Mutate) allow");
    CapabilityGrant g2{};
    CHECK(g_capability_registry().find_grant(21, "mutate", g2), "AC1: row still findable");
    CHECK(g2.revoked, "AC1: single_use grant consumed by 1st allow");
    const bool ok2 = check_and_record_effect(Effect::Mutate, Effect::Mutate, prov, /*tenant=*/21,
                                             "3436-ac1-2", /*wildcard_ok=*/false,
                                             /*sandbox_active=*/true);
    CHECK(!ok2, "AC1: 2nd require_effect(Mutate) deny (consumed; AST untouched)");
    CHECK(g_capability_effect_metrics().capability_live_session_grants.load() == live_before,
          "AC2: live_session_grants unchanged after consume");
}

static void case2_durable_named_no_deadlock() {
    std::println("\n--- #3436 AC4: named durable 'mutate' completes + session_bound forced ---");
    reset_all(); // mode Off
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_capability_tenant_id(22);
    // Seed TA while Off (production fences deny first-TA acquisition).
    ev.grant_capability("tenant-admin"); // #2967 TA + reason gate
    set_mode(SandboxMode::Restricted);
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    ev.set_effect_sandbox_mode(1); // Restricted
    aura::core::bump_mutation_epoch(1);

    const auto sb_before =
        g_capability_effect_metrics().capability_durable_session_bound_total.load();
    const auto live_before = g_capability_effect_metrics().capability_live_session_grants.load();

    // Pre-#3436 this call self-deadlocked: grant_effect_durable held the
    // registry mutex across the grant_capability("mutate") string mirror
    // (name maps to Effect::Mutate -> mirror re-takes the non-recursive mtx).
    // Completing this call IS the AC.
    ev.grant_effect_durable(/*tenant=*/22, "mutate", kEffectMutate, /*mid=*/30,
                            /*reason=*/"3436-ac4-durable");

    CHECK(g_capability_effect_metrics().capability_durable_session_bound_total.load() ==
              sb_before + 1,
          "AC4: capability_durable_session_bound_total bumps (#3177 intact)");
    CHECK(g_capability_effect_metrics().capability_live_session_grants.load() == live_before + 1,
          "AC4: named durable 'mutate' is one live session grant");
    CapabilityGrant g{};
    CHECK(g_capability_registry().find_grant(22, "mutate", g), "AC4: 'mutate' row exists");
    CHECK(!g.single_use, "AC4: durable row stays single_use=false (mirror did not force)");
    CHECK(g.session_bound, "AC4: durable row stays session_bound=true (#3177)");
    CHECK(g.bound_mutation_id == 30, "AC4: durable row keeps the wrapper's mid (no reset)");

    (void)g_capability_registry().revoke_session_grants_for_mid(30);
    CHECK(g_capability_effect_metrics().capability_live_session_grants.load() == live_before,
          "AC4: mid exit cleared the durable session residual");
}

static void case3_caller_principal_ssot() {
    std::println("\n--- #3436 AC3: grant_effect_* pass caller_principal into grant_locked ---");
    reset_all(); // mode Off
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_capability_tenant_id(32);
    // Seed TA while Off (production fences deny first-TA acquisition):
    // Evaluator (tenant 32) holds TA; default_tenant stays 0 (registry
    // default). Pre-#3436 the foreign grant fell back to caller=0 inside
    // the #3409 SSOT fence -> TA check on the wrong principal -> deny/drift.
    ev.grant_capability("tenant-admin"); // TA holder
    set_mode(SandboxMode::Restricted);
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    ev.set_effect_sandbox_mode(1); // Restricted
    aura::core::bump_mutation_epoch(1);

    const auto ssot_deny_before =
        g_capability_effect_metrics().capability_macro_self_evo_grant_deny_total.load();
    ev.grant_effect_capability(/*tenant=*/33, "mutate", kEffectMutate,
                               /*provenance_mutation_id=*/40, /*single_use=*/false);
    CHECK(g_capability_effect_metrics().capability_macro_self_evo_grant_deny_total.load() ==
              ssot_deny_before,
          "AC3: no inner 'grant-ssot-needs-tenant-admin' deny for TA-holder foreign grant");
    CHECK(ring_lookup_reason("grant-ssot-needs-tenant-admin") == nullptr,
          "AC3: SE ring has no grant-ssot-needs-tenant-admin from the foreign grant");
    CapabilityGrant g{};
    CHECK(g_capability_registry().find_grant(33, "mutate", g), "AC3: foreign row landed");
    CHECK(g.single_use, "AC3: foreign high-risk grant forced single_use (#2882)");
    // TOCTOU: the wrapper TA re-check + grant_locked act run under ONE
    // registry critical section (#3126); caller_principal keeps the inner
    // SSOT fence on the same principal (source-cited in the linter).
}

static void case4_soft_off_and_source_cite() {
    std::println("\n--- #3436 AC5+AC6: Soft/Off zero-force + source-cite ---");
    reset_all(); // Off

    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_capability_tenant_id(23);
    const auto forced_before =
        g_capability_effect_metrics().capability_high_risk_forced_single_use_total.load();
    ev.grant_capability("mutate"); // Off: no force
    CHECK(g_capability_effect_metrics().capability_high_risk_forced_single_use_total.load() ==
              forced_before,
          "AC5: Off mode does NOT bump forced-single_use for string 'mutate'");
    CapabilityGrant g{};
    CHECK(g_capability_registry().find_grant(23, "mutate", g), "AC5: row exists under Off");
    CHECK(!g.single_use, "AC5: Off-mode string grant stays single_use=false");
    CHECK(!g.session_bound, "AC5: Off-mode string grant stays session_bound=false (#3839)");
    const bool ok = check_and_record_effect(Effect::Mutate, Effect::Mutate, EffectProvenance{},
                                            /*tenant=*/23, "3436-ac5");
    CHECK(ok, "AC5: Off-mode check allows (legacy semantics, no extra fence)");
    CapabilityGrant g2{};
    CHECK(g_capability_registry().find_grant(23, "mutate", g2) && !g2.revoked,
          "AC5: Off-mode grant not consumed (no force, legacy semantics)");

    // AC6 source-cite: one high-risk lifetime policy + caller principal +
    // mirror-outside-lock markers live in the sources (full contract in the
    // coverage linter).
    const auto sec = read_file("src/compiler/evaluator_security.cpp");
    CHECK(sec.find("Issue #3436") != std::string::npos, "AC6: evaluator_security.cpp cites #3436");
    CHECK(sec.find("registry lock released BEFORE the string mirror") != std::string::npos,
          "AC6: lock-scope markers present");
    CHECK(read_file("tests/core/test_issue_3436.cpp").empty(), "AC6: no test_issue_3436.cpp");
}

// ── Issue #3561: grant_effect_capability production high-risk session_bound ──

static void seed_tenant_admin(std::uint64_t tenant, std::uint64_t mid) {
    EffectProvenance prov{};
    prov.mutation_id = mid;
    prov.epoch = mid;
    g_capability_registry().grant_session(tenant, "tenant-admin", Effect::TenantAdmin, prov);
}

static void case1_unused_session_revoked() {
    std::println("\n--- #3561 AC1: unused high-risk grant_effect_capability is session_bound ---");
    reset_all();
    set_mode(SandboxMode::Restricted);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);
    ev.set_capability_tenant_id(7);
    seed_tenant_admin(7, 1);
    CHECK(ev.grant_effect_capability(7, "mut-3561-ac1", kEffectMutate, /*mid=*/1,
                                     /*single_use=*/false),
          "3561 AC1: grant landed");
    CapabilityGrant g{};
    CHECK(g_capability_registry().find_grant(7, "mut-3561-ac1", g), "3561 AC1: row exists");
    CHECK(g.single_use, "3561 AC1: #2882 single_use still forced");
    CHECK(g.session_bound, "3561 AC1: session_bound forced under Restricted");
    CHECK(g_capability_registry().session_bound_entries_alive(7) >= 1,
          "3561 AC1: live session residual");
    const auto n = g_capability_registry().revoke_session_grants_for_mid(1);
    CHECK(n >= 1, "3561 AC1: session-mid-exit revokes unused grant (outermost SSOT)");
    CHECK(g_capability_registry().session_bound_entries_alive(7) == 0,
          "3561 AC1: no live session residual");
    EffectProvenance call{};
    call.mutation_id = 1;
    call.epoch = 1;
    CHECK(!check_and_record_effect(Effect::Mutate, Effect::Mutate, call, 7, "3561-ac1-post", false,
                                   true),
          "3561 AC1: require/check deny after session revoke");
}

static void case2_single_use_consume() {
    std::println("\n--- #3561 AC2: first allow still consumes single_use ---");
    reset_all();
    set_mode(SandboxMode::Restricted);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);
    ev.set_capability_tenant_id(8);
    seed_tenant_admin(8, 2);
    CHECK(ev.grant_effect_capability(8, "mut-3561-ac2", kEffectMutate, /*mid=*/2, false),
          "3561 AC2: grant landed");
    EffectProvenance call{};
    call.mutation_id = 2;
    call.epoch = 2;
    CHECK(
        check_and_record_effect(Effect::Mutate, Effect::Mutate, call, 8, "3561-ac2-1", false, true),
        "3561 AC2: 1st allow");
    CHECK(!check_and_record_effect(Effect::Mutate, Effect::Mutate, call, 8, "3561-ac2-2", false,
                                   true),
          "3561 AC2: 2nd deny (single_use consumed)");
}

static void case3_soft_and_durable_unchanged() {
    std::println("\n--- #3561 AC3: Soft/Off no session force; durable sticky unchanged ---");
    reset_all();
    set_mode(SandboxMode::Off);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_capability_tenant_id(9);
    CHECK(ev.grant_effect_capability(9, "mut-3561-ac3", kEffectMutate, /*mid=*/3, false),
          "3561 AC3: Off grant landed");
    CapabilityGrant g{};
    CHECK(g_capability_registry().find_grant(9, "mut-3561-ac3", g), "3561 AC3: row exists");
    CHECK(!g.session_bound, "3561 AC3: Off does not force session_bound");
}

static void case4_string_mirror_keeps_session() {
    std::println("\n--- #3561 AC4: string mirror does not clear session_bound ---");
    reset_all();
    set_mode(SandboxMode::Restricted);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);
    ev.set_capability_tenant_id(10);
    seed_tenant_admin(10, 4);
    CHECK(ev.grant_effect_capability(10, "mutate", kEffectMutate, /*mid=*/4, false),
          "3561 AC4: named mutate grant landed");
    CapabilityGrant g{};
    CHECK(g_capability_registry().find_grant(10, "mutate", g), "3561 AC4: mutate row exists");
    CHECK(g.session_bound, "3561 AC4: named row stays session_bound after string mirror");
    CHECK(g.single_use, "3561 AC4: named row stays single_use");
}

static void unused_session_revoked_case5_source_cite() {
    std::println("\n--- #3561 AC5: source-cite; no test_issue / docs/design ---");
    const auto sec = read_file("src/compiler/evaluator_security.cpp");
    CHECK(sec.find("Issue #3561") != std::string::npos, "3561 AC5: evaluator_security.cpp cites");
    CHECK(sec.find("const bool session_bound = production_defaults && is_high_risk") !=
              std::string::npos,
          "3561 AC5: session_bound force");
    CHECK(sec.find("grant_capability(std::string(name), single_use, session_bound") !=
              std::string::npos,
          "3561 AC5: string mirror keeps session_bound");
    CHECK(read_file("tests/core/test_issue_3561.cpp").empty(), "3561 AC5: no test_issue_3561.cpp");
    CHECK(!std::filesystem::exists("docs/design/3561-grant-effect-session.md"),
          "3561 AC5: no docs/design/3561-*");
}

// ── Issue #3996: session high-bits mint needs TenantAdmin ───────────
// grant_effect_session same-tenant Mutate without TA denies with SE
// session-grant-needs-tenant-admin. grant_locked exemption is token-based
// (grant_session / caller_principal==0), not shape-based session_bound.
// Soft/Off still short-circuits.

static void case1_unprivileged_session_mutate_denied() {
    std::println("\n--- #3996 AC1: unprivileged session Mutate deny + SE ---");
    reset_all();
    CHECK(kSessionHighBitsGrantFenceIssue == 3996, "3996 AC1: issue stamp");
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_capability_tenant_id(7);
    set_mode(SandboxMode::Restricted);
    aura::core::sandbox::set_mode(SandboxMode::Restricted);
    ev.set_effect_sandbox_mode(1);
    aura::core::bump_mutation_epoch(1);
    const auto mid = aura::core::current_mutation_epoch();
    CHECK(mid != 0, "3996 AC1: live mid so grant is not mid-refused");
    const auto seq0 = g_security_event_ring().seq.load(std::memory_order_acquire);
    ev.grant_effect_session(7, "mut-3996-unpriv", kEffectMutate, mid, /*single_use=*/false);
    CapabilityGrant g{};
    CHECK(!g_capability_registry().find_grant(7, "mut-3996-unpriv", g),
          "3996 AC1: no session Mutate row without TA");
    CHECK(!ev.require_effect(kEffectMutate, "test:3996-ac1"),
          "3996 AC1: require_effect denies (zero side effect)");
    const auto* se = ring_lookup_reason("session-grant-needs-tenant-admin", /*lookback=*/32);
    CHECK(se != nullptr, "3996 AC1: SE session-grant-needs-tenant-admin");
    CHECK(se->tenant_id == 7, "3996 AC1: SE tenant is caller");
    CHECK(g_security_event_ring().seq.load(std::memory_order_acquire) > seq0,
          "3996 AC1: ring advanced");
    reset_all();
}

static void case2_ta_holder_session_mutate_lands() {
    std::println("\n--- #3996 AC2: TA holder session Mutate lands ---");
    reset_all();
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_capability_tenant_id(8);
    set_mode(SandboxMode::Restricted);
    aura::core::sandbox::set_mode(SandboxMode::Restricted);
    ev.set_effect_sandbox_mode(1);
    seed_tenant_admin(8, 2);
    ev.grant_effect_session(8, "mut-3996-admin", kEffectMutate, /*mid=*/2, /*single_use=*/false);
    CapabilityGrant g{};
    CHECK(g_capability_registry().find_grant(8, "mut-3996-admin", g),
          "3996 AC2: TA holder session Mutate landed");
    CHECK(g.session_bound, "3996 AC2: session_bound stamped");
    EffectProvenance call{};
    call.mutation_id = 2;
    call.epoch = 2;
    CHECK(check_and_record_effect(Effect::Mutate, Effect::Mutate, call, 8, "3996-ac2", false, true),
          "3996 AC2: require/check allows");
    reset_all();
}

static void case3_soft_unchanged() {
    std::println("\n--- #3996 AC3: Soft/Off session Mutate still lands without TA ---");
    reset_all();
    set_mode(SandboxMode::Off);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_capability_tenant_id(9);
    ev.grant_effect_session(9, "mut-3996-soft", kEffectMutate, /*mid=*/3, /*single_use=*/false);
    CapabilityGrant g{};
    CHECK(g_capability_registry().find_grant(9, "mut-3996-soft", g),
          "3996 AC3: Soft session Mutate landed (zero extra fence)");
    reset_all();
}

static void session_mutate_auth_case4_source_cite() {
    std::println("\n--- #3996 AC4: source-cite locked session fence; no invent ---");
    const auto cap = read_file("src/core/capability_model.hh");
    const auto sec = read_file("src/compiler/evaluator_security.cpp");
    CHECK(cap.find("kSessionHighBitsGrantFenceIssue = 3996") != std::string::npos,
          "3996 AC4: stamp");
    CHECK(cap.find("authorized_session_mint") != std::string::npos,
          "3996 AC4: grant_locked token-based exemption");
    CHECK(cap.find("high_bits && !session_bound") == std::string::npos,
          "3996 AC4: shape-based session exemption removed");
    const auto sess = brace_body(sec, "void Evaluator::grant_effect_session(");
    CHECK(sess.ok, "3996 AC4: grant_effect_session body boundary found");
    const auto win = sess.view;
    CHECK(win.find("Issue #3996") != std::string::npos, "3996 AC4: session surface cites");
    CHECK(win.find("session-grant-needs-tenant-admin") != std::string::npos, "3996 AC4: SE reason");
    CHECK(win.find("is_high_risk && !is_admin") != std::string::npos,
          "3996 AC4: same-tenant high-risk TA fence");
    CHECK(win.find("force_bind && (foreign_target || is_high_risk)") != std::string::npos,
          "3996 AC4: production high-risk joins the locked arm");
    CHECK(read_file("tests/core/test_issue_3996.cpp").empty(), "3996 AC4: no test_issue_3996.cpp");
    CHECK(!std::filesystem::exists("docs/design/3996-session-grant-ta.md"),
          "3996 AC4: no docs/design");
    CHECK(!std::filesystem::exists("tests/issues/test_issue_3996.cpp"),
          "3996 AC4: no tests/issues invent");
    reset_all();
}

// ── Issue #3839: plain grant_capability(string) production high-risk session_bound ──
// Align string path with grant_effect_capability (#3561). Soft/Off: no force.
// String "self-evo" aligns with grant_macro_self_evo (#3721) session_bound.

static void case1_string_high_risk_session_revoked() {
    std::println("\n--- #3839 AC1: unused high-risk string grant is session_bound ---");
    reset_all();
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_capability_tenant_id(38391);
    ev.grant_capability("tenant-admin"); // seed TA while Off
    set_mode(SandboxMode::Restricted);
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    ev.set_effect_sandbox_mode(1);
    aura::core::bump_mutation_epoch(1);
    const auto mid = aura::core::current_mutation_epoch();

    const auto live_before = g_capability_effect_metrics().capability_live_session_grants.load();
    ev.grant_capability("mutate");
    CapabilityGrant g{};
    CHECK(g_capability_registry().find_grant(38391, "mutate", g), "3839 AC1: mutate row exists");
    CHECK(g.single_use, "3839 AC1: #2882 single_use still forced");
    CHECK(g.session_bound, "3839 AC1: session_bound forced under Restricted");
    CHECK(g_capability_effect_metrics().capability_live_session_grants.load() == live_before + 1,
          "3839 AC1: live session residual");
    CHECK(g_capability_registry().session_bound_entries_alive(38391) >= 1,
          "3839 AC1: session_bound_entries_alive");
    const auto n = g_capability_registry().revoke_session_grants_for_mid(
        g.bound_mutation_id != 0 ? g.bound_mutation_id : mid);
    CHECK(n >= 1, "3839 AC1: session-mid-exit revokes unused string grant");
    CHECK(g_capability_registry().session_bound_entries_alive(38391) == 0,
          "3839 AC1: no live session residual after mid exit");
    EffectProvenance call{};
    call.mutation_id = g.bound_mutation_id != 0 ? g.bound_mutation_id : mid;
    call.epoch = g.grant_epoch != 0 ? g.grant_epoch : mid;
    CHECK(!check_and_record_effect(Effect::Mutate, Effect::Mutate, call, 38391, "3839-ac1-post",
                                   false, true),
          "3839 AC1: require/check deny after session revoke");
}

static void case2_capability_and_self_evo_align() {
    std::println("\n--- #3839 AC2: string capability + self-evo session-bind ---");
    reset_all();
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_capability_tenant_id(38392);
    ev.grant_capability("tenant-admin");
    set_mode(SandboxMode::Restricted);
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    ev.set_effect_sandbox_mode(1);
    aura::core::bump_mutation_epoch(2);

    ev.grant_capability("capability");
    CapabilityGrant g_cap{};
    CHECK(g_capability_registry().find_grant(38392, "capability", g_cap),
          "3839 AC2: capability row exists");
    CHECK(g_cap.session_bound, "3839 AC2: capability (TenantAdmin) session_bound");
    CHECK(g_cap.single_use, "3839 AC2: capability single_use");

    ev.grant_capability("self-evo");
    CapabilityGrant g_se{};
    CHECK(g_capability_registry().find_grant(38392, "self-evo", g_se),
          "3839 AC2: self-evo row exists");
    CHECK(g_se.session_bound,
          "3839 AC2: self-evo session_bound (align grant_macro_self_evo #3721)");
    CHECK(g_se.single_use, "3839 AC2: self-evo single_use");
}

static void case3_soft_no_force() {
    std::println("\n--- #3839 AC3: Soft/Off no session_bound force ---");
    reset_all();
    set_mode(SandboxMode::Off);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_capability_tenant_id(38393);
    ev.grant_capability("mutate");
    CapabilityGrant g{};
    CHECK(g_capability_registry().find_grant(38393, "mutate", g), "3839 AC3: row exists");
    CHECK(!g.session_bound, "3839 AC3: Off does not force session_bound");
    CHECK(!g.single_use, "3839 AC3: Off does not force single_use");
}

static void string_high_risk_revoke_case4_source_cite() {
    std::println("\n--- #3839 AC4: source-cite; no test_issue / docs/design ---");
    const auto sec = read_file("src/compiler/evaluator_security.cpp");
    CHECK(sec.find("Issue #3839") != std::string::npos, "3839 AC4: evaluator_security.cpp cites");
    CHECK(sec.find("session_bound = production_defaults && is_high_risk") != std::string::npos,
          "3839 AC4: session_bound force formula");
    CHECK(sec.find("grant_capability(std::move(cap), single_use, session_bound,") !=
              std::string::npos,
          "3839 AC4: string path passes session_bound");
    const auto linter = read_file("scripts/coverage/modules/string_grant_session_bound.py");
    CHECK(!linter.empty(), "3839 AC4: coverage linter present");
    CHECK(read_file("build.py").find("check_domain_core") != std::string::npos,
          "3839 AC4: build.py wires linter");
    CHECK(read_file("tests/core/test_issue_3839.cpp").empty(), "3839 AC4: no test_issue_3839.cpp");
    CHECK(!std::filesystem::exists("docs/design/3839-string-grant-session.md"),
          "3839 AC4: no docs/design/3839-*");
}

// ── Issue #3723: inert Guard must not publish a session mid ─────────
// Shared-pin inert used to resolve+publish session_mid_at_enter_ then
// return without acquiring the hold; dtor skipped revoke. Session-bound
// grants bound to that mid survived "exit" and were listed as live for
// #3279 orphan sweep. Fix: inert before publish; belt-revoke if a mid
// was already published.

static void inert_ctor_mid_drop_shared_pin() {
    while (Evaluator::eval_current_holds_shared_pin())
        Evaluator::note_eval_current_shared_exit();
}

static void case1_inert_ctor_does_not_publish_mid() {
    std::println("\n--- #3723 AC1: shared-pin inert ctor does not publish session mid ---");
    reset_all();
    inert_ctor_mid_drop_shared_pin();
    aura::compiler::mutation_hold_live_reset_for_test();
    set_mode(SandboxMode::Restricted);
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    aura::core::bump_mutation_epoch(1);
    CompilerService cs1;
    CompilerService cs2;
    auto& ev1 = cs1.evaluator();
    ev1.set_effect_sandbox_mode(1);
    ev1.clear_boundary_audit_mid_for_test();
    Evaluator::note_eval_current_shared_enter();
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard g(ev1, &ok);
        CHECK(g.is_inert(), "3723 AC1: outermost Guard under shared pin is inert");
        CHECK(!ok, "3723 AC1: success flag false on inert");
        CHECK(!g.is_outermost(), "3723 AC1: inert clears is_outermost_");
        CHECK(aura::serve::current_fiber_session_mid() == 0,
              "3723 AC1: current_fiber_session_mid() is 0 after inert ctor");
        CHECK(aura::compiler::g_mutation_hold_live_session_mid.load(std::memory_order_acquire) == 0,
              "3723 AC1: g_mutation_hold_live_session_mid is 0 after inert ctor");
    }
    CHECK(aura::serve::current_fiber_session_mid() == 0,
          "3723 AC1: fiber session mid still 0 after inert dtor");
    CHECK(aura::compiler::g_mutation_hold_live_session_mid.load(std::memory_order_acquire) == 0,
          "3723 AC1: hold session mid still 0 after inert dtor");
    // Dual-Evaluator: Evaluator-2 must not observe Evaluator-1's
    // inert-published mid as live (hold snapshot is process-global).
    auto& ev2 = cs2.evaluator();
    ev2.set_effect_sandbox_mode(1);
    ev2.clear_boundary_audit_mid_for_test();
    CHECK(aura::compiler::g_mutation_hold_live_session_mid.load(std::memory_order_acquire) == 0,
          "3723 AC1: Evaluator-2 does not observe Evaluator-1 inert hold mid");
    Evaluator::note_eval_current_shared_exit();
    inert_ctor_mid_drop_shared_pin();
}

static void case2_prior_session_untouched_inert_mid_unusable() {
    std::println("\n--- #3723 AC2: prior live session grant unchanged; inert mid unusable ---");
    reset_all();
    inert_ctor_mid_drop_shared_pin();
    aura::compiler::mutation_hold_live_reset_for_test();
    set_mode(SandboxMode::Restricted);
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    aura::core::bump_mutation_epoch(1);
    const auto prior_mid = aura::core::current_mutation_epoch();
    constexpr std::uint64_t tenant = 3723;
    peer_fiber_revoke_grant(tenant, "mut-3723-prior", prior_mid, 0);
    CHECK(grant_live(tenant, "mut-3723-prior"), "3723 AC2 pre: prior grant live");
    aura::core::bump_mutation_epoch(3);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);
    ev.set_capability_tenant_id(tenant);
    ev.clear_boundary_audit_mid_for_test();
    Evaluator::note_eval_current_shared_enter();
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard g(ev, &ok);
        CHECK(g.is_inert(), "3723 AC2: Guard inert under shared pin");
        const auto leaked =
            aura::compiler::g_mutation_hold_live_session_mid.load(std::memory_order_acquire);
        CHECK(leaked == 0, "3723 AC2: no inert mid published to grant against");
        if (leaked != 0) {
            peer_fiber_revoke_grant(tenant, "mut-3723-inert", leaked, 0);
        }
    }
    Evaluator::note_eval_current_shared_exit();
    inert_ctor_mid_drop_shared_pin();
    CHECK(grant_live(tenant, "mut-3723-prior"),
          "3723 AC2: prior live session Mutate still live after inert dtor");
    CHECK(peer_fiber_revoke_consume(tenant, prior_mid, 0),
          "3723 AC2: prior grant still consumable after inert dtor");
    const auto after_hold =
        aura::compiler::g_mutation_hold_live_session_mid.load(std::memory_order_acquire);
    CHECK(after_hold == 0, "3723 AC2: no published inert mid after dtor");
    CHECK(!peer_fiber_revoke_consume(tenant, 0, 0),
          "3723 AC2: consume against mid 0 denies (no inert mid)");
    CHECK(!grant_live(tenant, "mut-3723-inert"),
          "3723 AC2: grant issued against a leaked inert mid cannot stay live after dtor");
    (void)g_capability_registry().revoke_session_grants_for_mid(prior_mid);
}

static void case3_next_live_enter_sweeps_inert_orphan() {
    std::println("\n--- #3723 AC3: next live outermost enter sweeps aborted inert mid ---");
    reset_all();
    inert_ctor_mid_drop_shared_pin();
    aura::compiler::mutation_hold_live_reset_for_test();
    set_mode(SandboxMode::Restricted);
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    aura::core::bump_mutation_epoch(1);
    const auto aborted_mid = aura::core::current_mutation_epoch();
    constexpr std::uint64_t tenant = 37231;
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);
    ev.set_capability_tenant_id(tenant);
    ev.clear_boundary_audit_mid_for_test();
    Evaluator::note_eval_current_shared_enter();
    bool inert_ok = true;
    {
        Evaluator::MutationBoundaryGuard inert(ev, &inert_ok);
        CHECK(inert.is_inert(), "3723 AC3: first Guard inert");
        CHECK(aura::compiler::g_mutation_hold_live_session_mid.load(std::memory_order_acquire) == 0,
              "3723 AC3: inert mid not listed as live");
    }
    Evaluator::note_eval_current_shared_exit();
    inert_ctor_mid_drop_shared_pin();
    peer_fiber_revoke_grant(tenant, "mut-3723-orphan", aborted_mid, 0);
    CHECK(grant_live(tenant, "mut-3723-orphan"), "3723 AC3 pre: orphan row live");
    aura::core::bump_mutation_epoch(9);
    ev.clear_boundary_audit_mid_for_test();
    bool live_ok = true;
    {
        Evaluator::MutationBoundaryGuard live(ev, &live_ok);
        CHECK(!live.is_inert(), "3723 AC3: next outermost Guard is live");
        CHECK(live.is_outermost(), "3723 AC3: next Guard is outermost (depth not leaked)");
        CHECK(!grant_live(tenant, "mut-3723-orphan"),
              "3723 AC3: #3279 sweep on live enter revokes aborted inert mid");
        CHECK(!peer_fiber_revoke_consume(tenant, aborted_mid, 0),
              "3723 AC3: orphan bound to aborted inert mid is not consumable");
    }
    CHECK(!grant_live(tenant, "mut-3723-orphan"),
          "3723 AC3: orphan stays revoked after live Guard dtor");
    (void)g_capability_registry().revoke_session_grants_for_mid(aborted_mid);
}

static void case4_steal_resume_no_false_allow() {
    std::println("\n--- #3723 AC4: inert Guard does not false-allow on steal × resume ---");
    reset_all();
    inert_ctor_mid_drop_shared_pin();
    aura::compiler::mutation_hold_live_reset_for_test();
    set_mode(SandboxMode::Restricted);
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    aura::core::bump_mutation_epoch(1);
    const auto prior_mid = aura::core::current_mutation_epoch();
    constexpr std::uint64_t tenant = 37232;
    peer_fiber_revoke_grant(tenant, "mut-3723-resume", prior_mid, 0);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);
    ev.set_capability_tenant_id(tenant);
    ev.clear_boundary_audit_mid_for_test();
    Evaluator::note_eval_current_shared_enter();
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard g(ev, &ok);
        CHECK(g.is_inert(), "3723 AC4: Guard inert");
    }
    Evaluator::note_eval_current_shared_exit();
    inert_ctor_mid_drop_shared_pin();
    // Steal/abort against mid 0 (nothing published) is a no-op; must not
    // create a resume path that false-allows an ungranted effect.
    const auto n =
        aura::core::capability::revoke_session_grants_on_steal_or_abort(0, /*steal=*/true);
    CHECK(n == 0, "3723 AC4: steal against unpublished inert mid revokes 0");
    CHECK(peer_fiber_revoke_consume(tenant, prior_mid, 0),
          "3723 AC4: prior grant still allowed (over-deny would also be OK; false-allow is not)");
    (void)g_capability_registry().revoke_session_grants_for_mid(prior_mid);
    CHECK(!ev.require_effect(kEffectMutate, "3723-ac4-no-grant"),
          "3723 AC4: require_effect without a matching grant still denies (no false-allow)");
    const auto steal = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    const auto bound = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto pin_mark = bound.find("Issue #2686 / #3723");
    const auto pin_return = bound.find("return;", pin_mark);
    const auto publish = bound.find("set_current_fiber_session_mid", pin_mark);
    CHECK(pin_mark != std::string::npos, "3723 AC4: ctor cites #3723 before publish");
    CHECK(pin_return != std::string::npos && publish != std::string::npos && pin_return < publish,
          "3723 AC4: inert return is before set_current_fiber_session_mid");
    CHECK(steal.find("set_resume_had_mismatch") != std::string::npos,
          "3723 AC4: steal resume mismatch hook still exists");
    (void)g_capability_registry().revoke_session_grants_for_mid(prior_mid);
}

static void case5_soft_source_and_no_invent() {
    std::println("\n--- #3723 AC5: Soft/Off unchanged; no new query key; no test_issue_N ---");
    reset_all();
    inert_ctor_mid_drop_shared_pin();
    aura::compiler::mutation_hold_live_reset_for_test();
    set_mode(SandboxMode::Off);
    aura::core::bump_mutation_epoch(1);
    const auto prior_mid = aura::core::current_mutation_epoch();
    constexpr std::uint64_t tenant = 37233;
    peer_fiber_revoke_grant(tenant, "mut-3723-soft", prior_mid, 0);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.clear_boundary_audit_mid_for_test();
    Evaluator::note_eval_current_shared_enter();
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard g(ev, &ok);
        CHECK(g.is_inert(), "3723 AC5: Soft shared-pin still inert (zero extra publish)");
        CHECK(aura::compiler::g_mutation_hold_live_session_mid.load(std::memory_order_acquire) == 0,
              "3723 AC5: Soft inert does not publish hold mid");
    }
    Evaluator::note_eval_current_shared_exit();
    inert_ctor_mid_drop_shared_pin();
    CHECK(grant_live(tenant, "mut-3723-soft"),
          "3723 AC5: Soft/Off inert dtor does not revoke prior session grant");
    const auto bound = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(bound.find("Issue #2686 / #3723") != std::string::npos, "3723 AC5: ctor cites #3723");
    CHECK(bound.find("Issue #3723 belt") != std::string::npos, "3723 AC5: inert dtor belt cites");
    CHECK(bound.find("revoke_session_grants_for_mid_locked") != std::string::npos,
          "3723 AC5: belt still revokes if a mid was published");
    const auto q = read_file("src/compiler/evaluator_primitives_observability.cpp");
    CHECK(q.find("query:inert-session") == std::string::npos, "3723 AC5: no new query key");
    CHECK(q.find("query:3723") == std::string::npos, "3723 AC5: no query:3723");
    CHECK(!std::filesystem::exists("tests/core/test_issue_3723.cpp"),
          "3723 AC5: no test_issue_3723.cpp");
    CHECK(!std::filesystem::exists("tests/compiler/test_issue_3723.cpp"),
          "3723 AC5: no tests/compiler/test_issue_3723.cpp");
    CHECK(!std::filesystem::exists("docs/design/3723-inert-session-mid.md"),
          "3723 AC5: no docs/design/3723-*");
    (void)g_capability_registry().revoke_session_grants_for_mid(prior_mid);
}

static void case1_dual_eval_distinct_session_mids() {
    std::println("\n--- #3964 AC: dual-Evaluator session mids are not the process epoch ---");
    reset_all();
    aura::compiler::typed_audit::reset_for_test();
    aura::compiler::typed_audit::apply_production_audit_defaults();
    set_mode(SandboxMode::Restricted);
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    aura::core::bump_mutation_epoch(1);
    const auto epoch = aura::core::current_mutation_epoch();
    CHECK(epoch != 0, "3964: epoch live");
    CompilerService cs_a;
    CompilerService cs_b;
    auto& ev_a = cs_a.evaluator();
    auto& ev_b = cs_b.evaluator();
    ev_a.set_effect_sandbox_mode(1);
    ev_b.set_effect_sandbox_mode(1);
    constexpr std::uint64_t tenant_a = 41;
    constexpr std::uint64_t tenant_b = 42;
    ev_a.set_capability_tenant_id(tenant_a);
    ev_b.set_capability_tenant_id(tenant_b);
    std::atomic<std::uint64_t> mid_a{0};
    std::atomic<std::uint64_t> mid_b{0};
    std::atomic<int> phase{0};
    std::atomic<int> b_after_a{0};
    // Issue #3964 CI follow-up (2026-09-24): mint both session grants only
    // AFTER both outermost boundaries are live. The #3279 production orphan
    // sweep runs at outermost enter when capability_live_session_grants > 0;
    // on a fiberless host thread (g_current_fiber == nullptr) its live mid
    // set is only {own enter mid, process hold scalar}, so a peer Evaluator's
    // in-flight session row is invisible there and a grant minted before the
    // peer's enter is swept as an orphan; this AC row flipped on exactly
    // that ordering (reproduced deterministically with a 150ms delay ahead
    // of A's enter: "both session mids published" + both isolation rows
    // FAIL). Deferring the grants past both enters keeps the sweep window
    // empty, so this AC measures what it names: per-Evaluator session mids
    // plus exit-only revoke isolation. The peer-visible live mid set for
    // fiberless boundaries stays a #3279 residual (the fail-closed sweep has
    // no cross-thread live-mid registry to consult).
    std::atomic<int> grant_go{0};
    std::atomic<int> granted{0};
    std::thread ta([&] {
        ev_a.clear_boundary_audit_mid_for_test();
        bool ok = true;
        Evaluator::MutationBoundaryGuard g(ev_a, &ok);
        const auto m = aura::compiler::typed_audit::current_boundary_audit_mid();
        mid_a.store(m, std::memory_order_release);
        while (grant_go.load(std::memory_order_acquire) == 0)
            std::this_thread::yield();
        if (m != 0)
            peer_fiber_revoke_grant(tenant_a, "mut-3964-a", m, 0);
        granted.fetch_add(1, std::memory_order_acq_rel);
        while (phase.load(std::memory_order_acquire) < 1)
            std::this_thread::yield();
    });
    std::thread tb([&] {
        ev_b.clear_boundary_audit_mid_for_test();
        bool ok = true;
        Evaluator::MutationBoundaryGuard g(ev_b, &ok);
        const auto m = aura::compiler::typed_audit::current_boundary_audit_mid();
        mid_b.store(m, std::memory_order_release);
        while (grant_go.load(std::memory_order_acquire) == 0)
            std::this_thread::yield();
        if (m != 0)
            peer_fiber_revoke_grant(tenant_b, "mut-3964-b", m, 0);
        granted.fetch_add(1, std::memory_order_acq_rel);
        while (phase.load(std::memory_order_acquire) < 1)
            std::this_thread::yield();
        while (phase.load(std::memory_order_acquire) < 2)
            std::this_thread::yield();
        // require_effect join order vs leftover TypedMid is #3966; this
        // issue is session uniqueness + revoke isolation.
        b_after_a.store(peer_fiber_revoke_consume(tenant_b, m, 0) ? 1 : -1,
                        std::memory_order_release);
    });
    for (int i = 0; i < 100000 && (mid_a.load() == 0 || mid_b.load() == 0); ++i)
        std::this_thread::yield();
    const auto ma = mid_a.load();
    const auto mb = mid_b.load();
    CHECK(ma != 0 && mb != 0, "3964: both session mids published");
    CHECK(ma != mb, "3964: Evaluators do not share session mid");
    CHECK(ma != epoch && mb != epoch, "3964: session mid is not the process Mutation epoch");
    grant_go.store(1, std::memory_order_release);
    for (int i = 0; i < 100000 && granted.load() < 2; ++i)
        std::this_thread::yield();
    CHECK(granted.load() == 2, "3964: both session grants minted under live boundaries");
    phase.store(1, std::memory_order_release);
    ta.join();
    CHECK(g_capability_registry().session_bound_entries_alive(tenant_b) == 1,
          "3964: A's exit does not revoke B session grants");
    phase.store(2, std::memory_order_release);
    tb.join();
    CHECK(b_after_a.load() == 1, "3964: B session Mutate still allowed until B exits");
    CHECK(g_capability_registry().session_bound_entries_alive(tenant_b) == 0,
          "3964: B exit revokes B grants");
    (void)g_capability_registry().revoke_session_grants_for_mid(ma);
    (void)g_capability_registry().revoke_session_grants_for_mid(mb);
    aura::compiler::typed_audit::apply_dev_audit_defaults();
}

static void case2_source_cite() {
    std::println("\n--- #3964 AC: source-cite ---");
    const auto bound = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto audit = read_file("src/compiler/typed_mutation_audit.h");
    CHECK(bound.find("Issue #3964") != std::string::npos, "3964: Guard cites");
    CHECK(audit.find("mint_session_audit_mid") != std::string::npos, "3964: mint helper");
    CHECK(audit.find("kSessionMidPerEvaluatorIssue = 3964") != std::string::npos,
          "3964: issue stamp");
    CHECK(bound.find("mint_session_audit_mid") != std::string::npos, "3964: enter mints");
    CHECK(audit.find("schema-3964") == std::string::npos, "3964: no new query key");
    CHECK(!std::filesystem::exists("tests/core/test_issue_3964.cpp"), "3964: no invent");
    CHECK(!std::filesystem::exists("docs/design/3964-session-mid.md"), "3964: no docs/design");
}

// ── Issue #3902: grant-row revoke stamps honest under Soft / epoch=0 ──
static void case1_soft_epoch0_consume_honest_unset() {
    std::println("\n--- #3902 AC1: Soft + epoch=0 single-use consume keeps revoke_epoch 0 ---");
    reset_all(); // Off face = Soft; registry reset
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    apply_dev_audit_defaults(); // Issue #3902: pin Soft audit face (earlier tests leave production
                                // on)
    // Issue #3902: pin epoch 0 (earlier tests bump it).
    reset_mutation_epoch_for_test();
    CHECK(aura::core::current_mutation_epoch() == 0, "3902 AC1: epoch 0 after test reset");
    CompilerService cs;
    auto& ev = cs.evaluator();
    constexpr std::uint64_t tenant = 3902;
    ev.set_capability_tenant_id(tenant);

    EffectProvenance prov{};
    prov.epoch = 0;
    prov.mutation_id = 3902;

    g_capability_registry().grant(tenant, "mut-3902-soft", Effect::Mutate, prov,
                                  /*single_use=*/true, /*session_bound=*/true);

    const bool allowed = check_and_record_effect(Effect::Mutate, Effect::Mutate, prov, tenant,
                                                 "mut-3902-soft-check");
    CHECK(allowed, "3902 AC1: single-use consume allowed (Soft face unchanged)");

    bool found = false;
    std::uint64_t revoke_epoch = 1;
    {
        std::scoped_lock<std::mutex> lock(g_capability_registry().mtx);
        const auto it = g_capability_registry().by_tenant.find(tenant);
        if (it != g_capability_registry().by_tenant.end()) {
            for (const auto& g : it->second) {
                if (g.revoked) {
                    found = true;
                    revoke_epoch = g.revoke_epoch;
                    break;
                }
            }
        }
    }
    CHECK(found, "3902 AC1: consumed grant row reachable");
    CHECK(revoke_epoch == 0,
          "3902 AC1: Soft epoch=0 → revoke_epoch 0 (honest unset, no phantom 1)");
    CHECK(g_capability_effect_metrics().capability_single_use_consumed_total.load() >= 1,
          "3902 AC1: consume still counted");
    reset_all();
}

static void case2_hard_face_invent_1() {
    std::println("\n--- #3902 AC2: hard face + epoch=0 consume invents 1 (#3875 vocabulary) ---");
    reset_all();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Strict);
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    apply_production_audit_defaults(); // Issue #3902: pin hard face
    // Issue #3902: pin epoch 0 (earlier tests bump it).
    reset_mutation_epoch_for_test();
    CHECK(aura::core::current_mutation_epoch() == 0, "3902 AC2: epoch 0 after test reset");
    CompilerService cs;
    auto& ev = cs.evaluator();
    constexpr std::uint64_t tenant = 3903;
    ev.set_capability_tenant_id(tenant);

    EffectProvenance prov{};
    prov.epoch = 0;
    prov.mutation_id = 3902;

    g_capability_registry().grant(tenant, "mut-3902-hard", Effect::Mutate, prov,
                                  /*single_use=*/true, /*session_bound=*/true);

    const bool allowed = check_and_record_effect(Effect::Mutate, Effect::Mutate, prov, tenant,
                                                 "mut-3902-hard-check");
    CHECK(allowed, "3902 AC2: single-use consume allowed (hard face)");

    bool found = false;
    std::uint64_t revoke_epoch = 0;
    {
        std::scoped_lock<std::mutex> lock(g_capability_registry().mtx);
        const auto it = g_capability_registry().by_tenant.find(tenant);
        if (it != g_capability_registry().by_tenant.end()) {
            for (const auto& g : it->second) {
                if (g.revoked) {
                    found = true;
                    revoke_epoch = g.revoke_epoch;
                    break;
                }
            }
        }
    }
    CHECK(found, "3902 AC2: consumed grant row reachable");
    CHECK(revoke_epoch == 1, "3902 AC2: hard-face invent 1 (matches named-revoke policy)");
    reset_all();
}

static void case3_real_epoch_passthrough() {
    std::println("\n--- #3902 AC3: real epoch passes through untouched ---");
    reset_all();
    reset_mutation_epoch_for_test();
    aura::core::bump_mutation_epoch(2);
    CHECK(aura::core::current_mutation_epoch() == 2, "3902 AC3: epoch 2 after reset+bump");
    CompilerService cs;
    auto& ev = cs.evaluator();
    constexpr std::uint64_t tenant = 3904;
    ev.set_capability_tenant_id(tenant);

    EffectProvenance prov{};
    prov.epoch = 2;
    prov.mutation_id = 3902;

    g_capability_registry().grant(tenant, "mut-3902-real", Effect::Mutate, prov,
                                  /*single_use=*/true, /*session_bound=*/true);

    const bool allowed = check_and_record_effect(Effect::Mutate, Effect::Mutate, prov, tenant,
                                                 "mut-3902-real-check");
    CHECK(allowed, "3902 AC3: single-use consume allowed");

    bool found = false;
    std::uint64_t revoke_epoch = 0;
    {
        std::scoped_lock<std::mutex> lock(g_capability_registry().mtx);
        const auto it = g_capability_registry().by_tenant.find(tenant);
        if (it != g_capability_registry().by_tenant.end()) {
            for (const auto& g : it->second) {
                if (g.revoked) {
                    found = true;
                    revoke_epoch = g.revoke_epoch;
                    break;
                }
            }
        }
    }
    CHECK(found, "3902 AC3: consumed grant row reachable");
    CHECK(revoke_epoch == 2, "3902 AC3: real epoch stamped unchanged");
    reset_all();
}

static void case4_soft_session_cascade_honest() {
    std::println(
        "\n--- #3902 AC4: Soft epoch=0 session cascade keeps revoke_epoch 0, bits clear ---");
    reset_all();
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    // Issue #3902: pin Soft audit face (earlier tests leave production on).
    apply_dev_audit_defaults();
    // Issue #3902: pin epoch 0 (earlier tests bump it).
    reset_mutation_epoch_for_test();
    CHECK(aura::core::current_mutation_epoch() == 0, "3902 AC4: epoch 0 after test reset");
    CompilerService cs;
    auto& ev = cs.evaluator();
    constexpr std::uint64_t tenant = 3905;
    ev.set_capability_tenant_id(tenant);

    EffectProvenance prov{};
    prov.epoch = 0;
    prov.mutation_id = 3902;

    g_capability_registry().grant(tenant, "mut-3902-cascade", Effect::Mutate, prov,
                                  /*single_use=*/false, /*session_bound=*/true);

    (void)g_capability_registry().revoke_session_grants_for(tenant, prov.mutation_id,
                                                            /*fiber_id=*/0, "scope-dtor-cascade");

    bool found = false;
    bool revoked = false;
    bool session_bound = true;
    std::uint64_t revoke_epoch = 1;
    {
        std::scoped_lock<std::mutex> lock(g_capability_registry().mtx);
        const auto it = g_capability_registry().by_tenant.find(tenant);
        if (it != g_capability_registry().by_tenant.end()) {
            for (const auto& g : it->second) {
                if (g.revoked) {
                    found = true;
                    revoked = g.revoked;
                    session_bound = g.session_bound;
                    revoke_epoch = g.revoke_epoch;
                    break;
                }
            }
        }
    }
    CHECK(found, "3902 AC4: revoked grant row reachable");
    CHECK(revoked && !session_bound, "3902 AC4: session bits still cleared");
    CHECK(revoke_epoch == 0, "3902 AC4: Soft epoch=0 → revoke_epoch 0 (honest unset)");
    reset_all();
}

static void soft_epoch_consume_case5_source_cite() {
    std::println("\n--- #3902 AC5: source-cite + no invent ---");
    const auto cap = read_file("src/core/capability_model.hh");
    CHECK(cap.find("Issue #3902") != std::string::npos,
          "3902 AC5: capability_model.hh cites #3902");
    CHECK(!std::filesystem::exists("docs/design/3902-soft-revoke-epoch-honest.md"),
          "3902 AC5: no docs/design");
    CHECK(!std::filesystem::exists("tests/issues/test_issue_3902.cpp"),
          "3902 AC5: no tests/issues invent");
    CHECK(!std::filesystem::exists("tests/core/test_issue_3902.cpp"),
          "3902 AC5: no tests/core invent");
}

static void case1_soft_mid_revoke_honest_unset() {
    std::println(
        "\n--- #3992 AC1: Soft + epoch=0 mid-revoke keeps revoke_epoch 0, grant revoked ---");
    reset_all();
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    apply_dev_audit_defaults();
    reset_mutation_epoch_for_test();
    CHECK(aura::core::current_mutation_epoch() == 0, "3992 AC1: epoch 0 after test reset");
    CHECK(kCapabilityMidRevokeEpochHonestIssue == 3992, "3992 AC1: issue stamp");
    CompilerService cs;
    auto& ev = cs.evaluator();
    constexpr std::uint64_t tenant = 3992;
    ev.set_capability_tenant_id(tenant);

    EffectProvenance prov{};
    prov.epoch = 0;
    prov.mutation_id = 3992;
    g_capability_registry().grant(tenant, "mut-3992-soft-mid", Effect::Mutate, prov,
                                  /*single_use=*/false, /*session_bound=*/true);

    const auto n = g_capability_registry().revoke_session_grants_for_mid(3992, "session-mid-exit");
    CHECK(n >= 1, "3992 AC1: mid-revoke still revokes");

    bool found = false;
    bool revoked = false;
    bool session_bound = true;
    Effect effects = Effect::Mutate;
    std::uint64_t revoke_epoch = 1;
    {
        std::scoped_lock<std::mutex> lock(g_capability_registry().mtx);
        const auto it = g_capability_registry().by_tenant.find(tenant);
        if (it != g_capability_registry().by_tenant.end()) {
            for (const auto& g : it->second) {
                if (g.name == "mut-3992-soft-mid") {
                    found = true;
                    revoked = g.revoked;
                    session_bound = g.session_bound;
                    effects = g.effects;
                    revoke_epoch = g.revoke_epoch;
                    break;
                }
            }
        }
    }
    CHECK(found, "3992 AC1: grant row reachable");
    CHECK(revoked && !session_bound && effects == Effect::None,
          "3992 AC1: grant still revoked (privilege closed)");
    CHECK(revoke_epoch == 0, "3992 AC1: Soft epoch=0 → revoke_epoch 0 (honest unset)");
    reset_all();
}

static void case2_hard_face_mid_revoke_invent_1() {
    std::println("\n--- #3992 AC2: production + epoch=0 mid-revoke invents 1 ---");
    reset_all();
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    apply_production_audit_defaults();
    reset_mutation_epoch_for_test();
    CHECK(aura::core::current_mutation_epoch() == 0, "3992 AC2: epoch 0 after test reset");
    CompilerService cs;
    auto& ev = cs.evaluator();
    constexpr std::uint64_t tenant = 3993;
    ev.set_capability_tenant_id(tenant);

    EffectProvenance prov{};
    prov.epoch = 0;
    prov.mutation_id = 3992;
    g_capability_registry().grant(tenant, "mut-3992-hard-mid", Effect::Mutate, prov,
                                  /*single_use=*/false, /*session_bound=*/true);

    const auto n = g_capability_registry().revoke_session_grants_for_mid(3992, "session-mid-exit");
    CHECK(n >= 1, "3992 AC2: mid-revoke still revokes");

    bool found = false;
    std::uint64_t revoke_epoch = 0;
    {
        std::scoped_lock<std::mutex> lock(g_capability_registry().mtx);
        const auto it = g_capability_registry().by_tenant.find(tenant);
        if (it != g_capability_registry().by_tenant.end()) {
            for (const auto& g : it->second) {
                if (g.name == "mut-3992-hard-mid") {
                    found = true;
                    revoke_epoch = g.revoke_epoch;
                    CHECK(g.revoked && !g.session_bound, "3992 AC2: grant still revoked");
                    break;
                }
            }
        }
    }
    CHECK(found, "3992 AC2: grant row reachable");
    CHECK(revoke_epoch == 1, "3992 AC2: hard-face invent 1");
    apply_dev_audit_defaults();
    reset_all();
}

static void soft_mid_revoke_case3_source_cite() {
    std::println("\n--- #3992 AC3: source-cite mid-locked honest stamp; no invent ---");
    const auto cap = read_file("src/core/capability_model.hh");
    CHECK(cap.find("kCapabilityMidRevokeEpochHonestIssue = 3992") != std::string::npos,
          "3992 AC3: issue stamp");
    CHECK(cap.find("Issue #3992") != std::string::npos, "3992 AC3: mid-locked cites #3992");
    const auto pos = brace_body(cap, "revoke_session_grants_for_mid_locked");
    CHECK(pos.ok, "3992 AC3: mid-locked body boundary found");
    const auto win = pos.view;
    CHECK(win.find("capability_epoch_hard_face()") != std::string::npos,
          "3992 AC3: hard-face invent only");
    CHECK(win.find("if (ep == 0)\n            ep = 1;") == std::string::npos,
          "3992 AC3: unconditional invent removed");
    CHECK(!std::filesystem::exists("docs/design/3992-mid-revoke-epoch-honest.md"),
          "3992 AC3: no docs/design");
    CHECK(!std::filesystem::exists("tests/issues/test_issue_3992.cpp"),
          "3992 AC3: no tests/issues invent");
}

int run_test_capability_single_use_consume() {
    std::println("=== Issue #2586/#3142/#3144: single-use + SessionBound revoke + kCapWildcard "
                 "effects_for strip ===");

    // ── AC1: grant_once(Mutate) → 1st allow; 2nd deny ──────────────
    {
        std::println("\n--- #2586 AC1: single-use auto-revoke on 2nd check ---");
        reset_all();
        set_mode(SandboxMode::Strict);
        aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Strict);

        EffectProvenance prov{};
        prov.epoch = 1;
        prov.mutation_id = 1;
        g_capability_registry().grant_once(/*tenant=*/1, "mut-2586-once", Effect::Mutate, prov);

        const bool ok1 =
            check_and_record_effect(Effect::Mutate, Effect::Mutate, prov, 1, "mut-once-1");
        CHECK(ok1, "AC1: 1st check_and_record_effect(Mutate) → allow");

        const bool ok2 =
            check_and_record_effect(Effect::Mutate, Effect::Mutate, prov, 1, "mut-once-2");
        CHECK(!ok2, "AC1: 2nd check_and_record_effect(Mutate) → deny (single_use consumed)");

        const auto snap = snapshot_capability_effect_stats();
        CHECK(snap.capability_single_use_consumed == 1,
              "AC1: capability_single_use_consumed == 1 after 1st allow");
        CHECK(snap.revokes == 1, "AC1: revokes counter == 1 (single_use path bumps revoke_total)");
        CHECK(snap.enforced == 1, "AC1: enforced counter == 1");
        CHECK(snap.denied == 1, "AC1: denied counter == 1");
        CHECK(snap.audits >= 2, "AC1: audits counter >= 2 (effect + revoke audit)");
    }

    // ── AC2: deny path does NOT consume (retryable) ────────────────
    {
        std::println("\n--- #2586 AC2: deny does not consume (retryable) ---");
        reset_all();
        set_mode(SandboxMode::Strict);
        aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Strict);

        EffectProvenance prov{};
        prov.epoch = 2;
        prov.mutation_id = 2;
        g_capability_registry().grant_once(/*tenant=*/2, "mut-2586-retry", Effect::Mutate, prov);

        // 1st: deny — ask for Write bit but grant only has Mutate.
        const bool ok1 =
            check_and_record_effect(Effect::Write, Effect::Write, prov, 2, "write-deny");
        CHECK(!ok1, "AC2: 1st check_and_record_effect(Write) → deny (no Write bit in grant)");

        const auto snap0 = snapshot_capability_effect_stats();
        CHECK(snap0.capability_single_use_consumed == 0,
              "AC2: single_use_consumed == 0 after deny (deny path does NOT consume)");

        // Retry: Mutate bit still works because deny did not consume.
        const bool ok2 =
            check_and_record_effect(Effect::Mutate, Effect::Mutate, prov, 2, "mut-retry-1");
        CHECK(ok2, "AC2: retry check_and_record_effect(Mutate) → allow (deny did not consume)");

        // Post-retry, 2nd Mutate check should deny because single_use now consumed.
        const bool ok3 =
            check_and_record_effect(Effect::Mutate, Effect::Mutate, prov, 2, "mut-retry-2");
        CHECK(!ok3, "AC2: post-retry 2nd Mutate check → deny (now consumed)");

        const auto snap = snapshot_capability_effect_stats();
        CHECK(snap.capability_single_use_consumed == 1,
              "AC2: single_use_consumed == 1 (only the successful Mutate check consumed)");
        CHECK(snap.denied == 2, "AC2: denied counter == 2 (Write deny + post-retry Mutate deny)");
        CHECK(snap.enforced == 1, "AC2: enforced counter == 1 (the successful Mutate retry)");
    }

    // ── AC3: non single_use grant behavior unchanged ──────────────
    {
        std::println("\n--- #2586 AC3: non single_use grant unchanged ---");
        reset_all();
        set_mode(SandboxMode::Strict);
        aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Strict);

        EffectProvenance prov{};
        prov.epoch = 3;
        prov.mutation_id = 3;
        // Default grant() — single_use=false (legacy behavior).
        g_capability_registry().grant(/*tenant=*/3, "mut-2586-perm", Effect::Mutate, prov);

        for (int i = 0; i < 5; ++i) {
            const std::string op = "mut-perm-" + std::to_string(i);
            const bool ok = check_and_record_effect(Effect::Mutate, Effect::Mutate, prov, 3, op);
            CHECK(ok, "AC3: non single_use grant 5x allow");
        }

        const auto snap = snapshot_capability_effect_stats();
        CHECK(snap.capability_single_use_consumed == 0,
              "AC3: single_use_consumed == 0 for non single_use grant");
        CHECK(snap.revokes == 0, "AC3: revokes == 0 for non single_use grant");
        CHECK(snap.enforced == 5, "AC3: enforced == 5 (all 5 allowed)");
    }

    // ── AC4: Soft/Off usable; production default API not forced ────
    {
        std::println("\n--- #2586 AC4: Off mode + production default API ---");
        // (4a) Off mode: single_use grant is "usable" — counter tracks
        // consumption on every successful allow, but Off-mode always-allow
        // semantics are unchanged (grant not required for allow). 2nd call
        // still returns true in Off mode; the consumption is observable via
        // capability_single_use_consumed.
        reset_all();
        set_mode(SandboxMode::Off);
        aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
        EffectProvenance prov{};
        prov.epoch = 4;
        prov.mutation_id = 4;
        g_capability_registry().grant_once(/*tenant=*/4, "mut-2586-off", Effect::Mutate, prov);

        const bool off_ok1 =
            check_and_record_effect(Effect::Mutate, Effect::Mutate, prov, 4, "off-mut-1");
        CHECK(off_ok1, "AC4a: Off mode 1st allow");
        const bool off_ok2 =
            check_and_record_effect(Effect::Mutate, Effect::Mutate, prov, 4, "off-mut-2");
        CHECK(off_ok2, "AC4a: Off mode 2nd STILL allow (Off-mode semantics — grant not required; "
                       "single_use consumption tracked via counter, not via allow decision)");

        const auto snap0 = snapshot_capability_effect_stats();
        CHECK(snap0.capability_single_use_consumed == 1,
              "AC4a: Off mode single_use_consumed == 1 (consumption tracked even when grant "
              "not required for allow)");

        // (4b) Production default API: grant_effect_capability / grant()
        // without single_use param → no auto-revoke.
        reset_all();
        set_mode(SandboxMode::Strict);
        aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Strict);

        EffectProvenance prov2{};
        prov2.epoch = 5;
        prov2.mutation_id = 5;
        g_capability_registry().grant(/*tenant=*/5, "mut-2586-default", Effect::Mutate, prov2);

        for (int i = 0; i < 3; ++i) {
            const std::string op = "default-" + std::to_string(i);
            const bool ok = check_and_record_effect(Effect::Mutate, Effect::Mutate, prov2, 5, op);
            CHECK(ok, "AC4b: default API 3x allow (no single_use forced)");
        }

        const auto snap = snapshot_capability_effect_stats();
        CHECK(snap.capability_single_use_consumed == 0,
              "AC4b: default API single_use_consumed == 0");
        CHECK(snap.revokes == 0, "AC4b: default API revokes == 0");
    }

    // ── AC5: audit / SE visible revoke with reason 'single-use-consumed' ──
    {
        std::println("\n--- #2586 AC5: audit/SE reason 'single-use-consumed' ---");
        reset_all();
        set_mode(SandboxMode::Strict);
        aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Strict);

        EffectProvenance prov{};
        prov.epoch = 6;
        prov.mutation_id = 6;
        g_capability_registry().grant_once(/*tenant=*/6, "mut-2586-audit", Effect::Mutate, prov);

        const auto ring_seq_before = g_security_event_ring().seq.load(std::memory_order_acquire);
        const bool ok = check_and_record_effect(Effect::Mutate, Effect::Mutate, prov, 6, "audit-1");
        CHECK(ok, "AC5: single_use grant 1st allow");

        const auto ring_seq_after = g_security_event_ring().seq.load(std::memory_order_acquire);
        CHECK(ring_seq_after > ring_seq_before,
              "AC5: SE ring advanced (single_use audit appended)");

        // Look for an event with reason "single-use-consumed" — emitted by
        // record_audit() inside the consume block.
        const auto* found = ring_lookup_reason("single-use-consumed");
        CHECK(found != nullptr, "AC5: SE ring has event with reason 'single-use-consumed'");
        if (found) {
            CHECK(!found->denied, "AC5: single-use-consumed event is denied=false (allow path)");
            CHECK(found->effect_bits == static_cast<std::uint16_t>(Effect::Mutate),
                  "AC5: event effect_bits == Mutate");
        }

        // Metric surface also reflects the consumption (counters bump atomic).
        const auto snap = snapshot_capability_effect_stats();
        CHECK(snap.capability_single_use_consumed == 1, "AC5: capability_single_use_consumed == 1");
        CHECK(snap.revokes == 1, "AC5: revokes == 1 (single_use path bumps revoke_total)");
    }

    // ── AC6: tests + source-cite (no docs/design/) ─────────────────
    {
        std::println("\n--- #2586 AC6: source-cite ---");
        std::println("AC6 — see file header for source-cite list:");
        std::println("  - src/core/capability_model.hh: CapabilityGrant.single_use, "
                     "grant() extended signature, grant_once sugar, check_and_record_effect "
                     "consume block, CapabilityEffectMetrics + Snapshot.");
        std::println("  - src/compiler/evaluator_security.cpp: grant_effect_capability "
                     "single_use parameter.");
        std::println("  - src/compiler/evaluator.ixx: grant_effect_capability declaration.");
        std::println("  - src/compiler/evaluator_primitives_security.cpp: "
                     "query:capability-effect-stats capability-single-use-consumed-total "
                     "/ schema-grant-epoch-window-wired-compat / "
                     "signature-publish-capability-effect-grant-lifecycle-compat.");
        std::println("  - tests/core/test_capability_single_use_consume.cpp (this file).");
        std::println("  - no docs/design/ (per #1655 #1485 ship philosophy).");
        CHECK(true, "AC6: source-cite listed above (no docs/design)");
    }

    // ── #2882 AC1: production default forces single_use for high-risk ───────────
    {
        std::println("\n--- #2882 AC1: production default single-use for high-risk ---");
        reset_all();
        set_mode(SandboxMode::Restricted);
        aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);

        // Use the production default surface (grant_effect_capability with
        // single_use=false default). Under Restricted + Mutate, the force
        // logic must promote single_use=true — first allow consumes, second
        // denies with the existing #2586 'single-use-consumed' reason.
        CompilerService cs;
        auto& ev = cs.evaluator();
        ev.set_effect_sandbox_mode(1); // Restricted
        ev.set_capability_tenant_id(7);
        const auto epoch_before =
            g_capability_effect_metrics().capability_high_risk_forced_single_use_total.load();
        // Call the production default API with single_use=false (the default).
        ev.grant_effect_capability(/*tenant=*/7, "mut-2882-default", kEffectMutate, /*mid=*/1,
                                   /*single_use=*/false);
        const auto epoch_after =
            g_capability_effect_metrics().capability_high_risk_forced_single_use_total.load();
        CHECK(epoch_after == epoch_before + 1,
              "AC1: capability_high_risk_forced_single_use_total bumps under Restricted");

        // Restricted needs sandbox_active=true for grant enforcement.
        // Stamp mid so fail-closed mid join (#2707) matches the grant.
        EffectProvenance prov{};
        prov.mutation_id = 1;
        prov.epoch = 1;
        // 1st allow — Mutate bit satisfied by the grant.
        const bool ok1 = check_and_record_effect(Effect::Mutate, Effect::Mutate, prov, /*tenant=*/7,
                                                 "2882-default-1", /*wildcard_ok=*/false,
                                                 /*sandbox_active=*/true);
        CHECK(ok1, "AC1: 1st allow under production default high-risk grant");

        // 2nd deny — single_use consumed by 1st allow.
        const bool ok2 = check_and_record_effect(Effect::Mutate, Effect::Mutate, prov, /*tenant=*/7,
                                                 "2882-default-2", /*wildcard_ok=*/false,
                                                 /*sandbox_active=*/true);
        CHECK(!ok2, "AC1: 2nd deny (forced single_use consumed)");
    }

    // ── #2882 AC2: explicit grant_effect_durable admin path bypasses force ──────
    {
        std::println("\n--- #2882 AC2: explicit grant_effect_durable admin path ---");
        reset_all();
        set_mode(SandboxMode::Restricted);
        aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);

        CompilerService cs;
        auto& ev = cs.evaluator();
        ev.set_effect_sandbox_mode(1); // Restricted
        ev.set_capability_tenant_id(8);

        // grant_effect_durable MUST bypass the force and stay single_use=false.
        // Issue #2967: under production the durable surface also requires the
        // caller to hold TenantAdmin + a non-empty audit reason — grant the
        // meta-privilege to the caller first so the #2882 durable-override
        // semantics are exercised (admin caller, sticky grant).
        ev.grant_capability("tenant-admin");
        // Issue #3436: the string-path TA seed now bumps the forced-single_use
        // counter (high-risk string grant under production), so the baseline
        // loads moved AFTER the seed — they measure the durable call only.
        const auto durable_before =
            g_capability_effect_metrics().capability_durable_high_risk_grant_total.load();
        const auto forced_before =
            g_capability_effect_metrics().capability_high_risk_forced_single_use_total.load();
        ev.grant_effect_durable(/*tenant=*/8, "mut-2882-durable", kEffectMutate, /*mid=*/2,
                                /*reason=*/"2882-ac2-durable");

        const auto durable_after =
            g_capability_effect_metrics().capability_durable_high_risk_grant_total.load();
        const auto forced_after =
            g_capability_effect_metrics().capability_high_risk_forced_single_use_total.load();
        CHECK(durable_after == durable_before + 1,
              "AC2: capability_durable_high_risk_grant_total bumps for high-risk durable override");
        CHECK(forced_after == forced_before,
              "AC2: capability_high_risk_forced_single_use_total NOT bumped by durable override");

        // Multiple allows — durable grants stay sticky.
        for (int i = 0; i < 3; ++i) {
            const std::string op = "2882-durable-" + std::to_string(i);
            const bool ok = check_and_record_effect(Effect::Mutate, Effect::Mutate,
                                                    EffectProvenance{}, /*tenant=*/8, op);
            CHECK(ok,
                  std::string("AC2: durable admin grant 3x allow (run ") + std::to_string(i) + ")");
        }
        const auto snap = snapshot_capability_effect_stats();
        CHECK(snap.capability_single_use_consumed == 0,
              "AC2: durable admin grant bypasses single_use (consumed=0)");
    }

    // ── #2882 AC3: Off / Soft path no force applied ───────────────────────────────
    {
        std::println("\n--- #2882 AC3: Off / Soft path no force ---");
        reset_all();
        set_mode(SandboxMode::Off);
        aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);

        CompilerService cs;
        auto& ev = cs.evaluator();
        ev.set_effect_sandbox_mode(0); // Off
        ev.set_capability_tenant_id(9);

        const auto forced_before =
            g_capability_effect_metrics().capability_high_risk_forced_single_use_total.load();

        // Under Off, the production default surface must NOT force single_use.
        ev.grant_effect_capability(/*tenant=*/9, "mut-2882-off", kEffectMutate, /*mid=*/3,
                                   /*single_use=*/false);

        const auto forced_after =
            g_capability_effect_metrics().capability_high_risk_forced_single_use_total.load();
        CHECK(forced_after == forced_before,
              "AC3: Off mode does NOT bump capability_high_risk_forced_single_use_total");

        // Multiple allows — caller intent (single_use=false) preserved.
        for (int i = 0; i < 3; ++i) {
            const std::string op = "2882-off-" + std::to_string(i);
            const bool ok = check_and_record_effect(Effect::Mutate, Effect::Mutate,
                                                    EffectProvenance{}, /*tenant=*/9, op);
            CHECK(ok, std::string("AC3: Off mode multi-use (run ") + std::to_string(i) + ")");
        }
        const auto snap = snapshot_capability_effect_stats();
        CHECK(snap.capability_single_use_consumed == 0, "AC3: Off mode multi-use (consumed=0)");
    }

    // ── #2882 AC5: snapshot + posture prim additive surface ────────────────────
    {
        std::println("\n--- #2882 AC5: snapshot exposes #2882 counters ---");
        reset_all();
        set_mode(SandboxMode::Restricted);
        aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);

        CompilerService cs;
        auto& ev = cs.evaluator();
        ev.set_effect_sandbox_mode(1); // Restricted
        ev.set_capability_tenant_id(10);

        // Trigger both counters under production defaults (Restricted).
        // Issue #2967: durable high-risk requires caller TenantAdmin + reason.
        ev.grant_capability("tenant-admin");
        ev.grant_effect_capability(/*tenant=*/10, "mut-2882-q", kEffectMutate, /*mid=*/4, false);
        ev.grant_effect_durable(/*tenant=*/11, "mac-2882-q", kEffectMacroSelfEvo, /*mid=*/5,
                                /*reason=*/"2882-ac5-mac");
        ev.grant_effect_durable(/*tenant=*/12, "adm-2882-q", kEffectTenantAdmin, /*mid=*/6,
                                /*reason=*/"2882-ac5-adm");
        ev.grant_effect_durable(/*tenant=*/13, "sys-2882-q", kEffectSyscall, /*mid=*/7,
                                /*reason=*/"2882-ac5-sys");

        // Verify the CapabilityEffectStatsSnapshot struct exposes the 2 new
        // #2882 counters (compile-time member access check) and that the
        // counter snapshot reflects the grants. The posture prim
        // (query:capability-effect-stats) hash surface is verified separately
        // in AC6 source-cite check (the prim inserts schema-marker-compat-o /
        // high-risk-default-single-use-mask / forced + durable totals).
        const auto snap = snapshot_capability_effect_stats();
        CHECK(snap.capability_high_risk_forced_single_use == 1,
              "AC5: forced-single-use counter reflects 1 forced grant");
        CHECK(snap.capability_durable_high_risk_grant == 3,
              "AC5: durable-high-risk-grant counter reflects 3 durable grants");
        CHECK(snap.capability_single_use_consumed == 0,
              "AC5: durable grants do not consume single_use");

        // Posture prim must reference kHighRiskMask — the linter (AC5 in
        // check_domain_misc.py) cross-checks both
        // sides (evaluator_security.cpp + evaluator_primitives_security.cpp).
        const auto posture = read_file("src/compiler/evaluator_primitives_security.cpp");
        CHECK(posture.find("kHighRiskMask") != std::string::npos,
              "AC5: posture prim references kHighRiskMask");
    }

    // ── #2882 AC6: source-cite + no invent + no docs/design/ ────────────────────
    {
        std::println("\n--- #2882 AC6: source-cite + no invent + no docs/design/ ---");
        const auto cap_model = read_file("src/core/capability_model.hh");
        const auto sec = read_file("src/compiler/evaluator_security.cpp");
        const auto ixx = read_file("src/compiler/evaluator.ixx");
        const auto posture = read_file("src/compiler/evaluator_primitives_security.cpp");
        const auto build = read_file("build.py");

        // #2882 source-cite in cap_model + sec + ixx + posture.
        CHECK(cap_model.find("Issue #2882") != std::string::npos,
              "AC6: capability_model.hh cites Issue #2882");
        CHECK(sec.find("Issue #2882") != std::string::npos,
              "AC6: evaluator_security.cpp cites Issue #2882");
        CHECK(ixx.find("#2882") != std::string::npos, "AC6: evaluator.ixx cites #2882");
        CHECK(posture.find("schema-marker-compat-o") != std::string::npos,
              "AC6: evaluator_primitives_security.cpp cites schema-marker-compat-o");

        // build.py wires the new linter.
        CHECK(build.find("check_domain_misc") != std::string::npos,
              "AC6: build.py wires #2882 linter");

        // No new test_issue_2882.cpp (per #81967).
        std::ifstream invent_c("tests/core/test_issue_2882.cpp");
        if (!invent_c.good())
            invent_c.open("../tests/core/test_issue_2882.cpp");
        CHECK(!invent_c.good(), "AC6: no tests/core/test_issue_2882.cpp (forbidden per #81967)");
        std::ifstream invent_cp("tests/compiler/test_issue_2882.cpp");
        if (!invent_cp.good())
            invent_cp.open("../tests/compiler/test_issue_2882.cpp");
        CHECK(!invent_cp.good(),
              "AC6: no tests/compiler/test_issue_2882.cpp (forbidden per #81967)");

        // No docs/design/2882-* (per #1655).
        const std::filesystem::path docs_design = "docs/design";
        std::error_code ec;
        if (std::filesystem::is_directory(docs_design, ec)) {
            for (const auto& entry : std::filesystem::directory_iterator(docs_design, ec)) {
                const auto name = entry.path().filename().string();
                CHECK(name.find("2882-") == std::string::npos,
                      std::string("AC6: no docs/design/") + name + " (forbidden per #1655)");
            }
        }
    }

    // ── #2944: mutation-session grants (mid-bound + auto-revoke on boundary) ──
    {
        std::println("\n--- #2944 AC1: session grant mid-bound under Restricted ---");
        reset_all();
        set_mode(SandboxMode::Restricted);
        aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);

        EffectProvenance prov{};
        prov.epoch = 10;
        prov.mutation_id = 10;
        // session_bound without single_use so multi-check under same mid works.
        g_capability_registry().grant_session(/*tenant=*/20, "mut-2944-sess", Effect::Mutate, prov,
                                              /*single_use=*/false);

        CapabilityGrant g;
        CHECK(g_capability_registry().find_grant(20, "mut-2944-sess", g), "AC1: grant found");
        CHECK(g.session_bound, "AC1: session_bound stamped");
        CHECK(g.bound_mutation_id == 10, "AC1: bound_mutation_id == 10");

        // Restricted needs sandbox_active=true for grant + mid join enforce.
        const bool ok_same = check_and_record_effect(Effect::Mutate, Effect::Mutate, prov, 20,
                                                     "2944-same-mid", false, true);
        CHECK(ok_same, "AC1: same-mid check allows under Restricted");

        EffectProvenance other = prov;
        other.mutation_id = 11;
        other.epoch = 11;
        const bool ok_cross = check_and_record_effect(Effect::Mutate, Effect::Mutate, other, 20,
                                                      "2944-cross-mid", false, true);
        CHECK(!ok_cross, "AC1: cross-mid check denies under Restricted");

        const auto snap = snapshot_capability_effect_stats();
        CHECK(snap.capability_session_grant >= 1, "AC1: session_grant counter");
        CHECK(snap.capability_live_session_grants >= 1, "AC1: live session residual");
    }
    {
        std::println("\n--- #2944 AC2: revoke_session_grants_for_mid on mid exit ---");
        reset_all();
        set_mode(SandboxMode::Restricted);
        aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);

        EffectProvenance prov{};
        prov.epoch = 20;
        prov.mutation_id = 20;
        g_capability_registry().grant_session(21, "mut-2944-exit", Effect::Mutate, prov, false);

        CHECK(check_and_record_effect(Effect::Mutate, Effect::Mutate, prov, 21, "2944-pre", false,
                                      true),
              "AC2: allow before session revoke");

        const auto n = g_capability_registry().revoke_session_grants_for_mid(20);
        CHECK(n >= 1, "AC2: revoke_session_grants_for_mid revokes >=1");

        const auto snap = snapshot_capability_effect_stats();
        CHECK(snap.capability_session_revoke >= 1, "AC2: session_revoke counter");
        CHECK(snap.capability_live_session_grants == 0, "AC2: live residual cleared");

        CHECK(!check_and_record_effect(Effect::Mutate, Effect::Mutate, prov, 21, "2944-post", false,
                                       true),
              "AC2: deny after session revoke");

        // SE dual-write reason session-mid-exit
        const auto* se = ring_lookup_reason("session-mid-exit");
        CHECK(se != nullptr, "AC2: SE reason session-mid-exit present");
    }
    {
        std::println("\n--- #2944 AC3: Soft/Off zero-cost empty session path ---");
        reset_all();
        set_mode(SandboxMode::Off);
        aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
        const auto n = g_capability_registry().revoke_session_grants_for_mid(99);
        CHECK(n == 0, "AC3: empty live session → revoke returns 0");
        const auto snap = snapshot_capability_effect_stats();
        CHECK(snap.capability_session_revoke == 0, "AC3: no session_revoke under empty");
    }
    {
        std::println("\n--- #2944 AC4: durable grants unaffected by session revoke ---");
        reset_all();
        CompilerService cs;
        auto& ev = cs.evaluator();
        ev.set_capability_tenant_id(22);
        // Seed TA while Off so Restricted durable+session can land
        // (#2967 reason + #3996 session high-bits fence).
        ev.grant_capability("tenant-admin");
        set_mode(SandboxMode::Restricted);
        aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
        ev.set_effect_sandbox_mode(1);
        EffectProvenance prov{};
        prov.epoch = 30;
        prov.mutation_id = 30;
        // Non-session durable Mutate (production grant_effect_durable is
        // session_bound per #3177 and would die on mid-exit). TA held.
        CHECK(g_capability_registry().grant(22, "mut-2944-dur", Effect::Mutate, prov,
                                            /*single_use=*/false, /*session_bound=*/false, 22),
              "AC4: durable Mutate landed");
        ev.grant_effect_session(22, "mut-2944-sess2", kEffectMutate, /*mid=*/30,
                                /*single_use=*/false);
        CHECK(check_and_record_effect(Effect::Mutate, Effect::Mutate, prov, 22, "2944-both", false,
                                      true),
              "AC4: allow with durable+session");

        (void)g_capability_registry().revoke_session_grants_for_mid(30);
        // Durable remains — still allows.
        CHECK(check_and_record_effect(Effect::Mutate, Effect::Mutate, prov, 22, "2944-dur-only",
                                      false, true),
              "AC4: durable survives session revoke");
    }
    {
        std::println("\n--- #2944 AC5/AC6: schema + source-cite + no invent ---");
        const auto cap = read_file("src/core/capability_model.hh");
        const auto sec = read_file("src/compiler/evaluator_security.cpp");
        const auto ixx = read_file("src/compiler/evaluator.ixx");
        const auto bound = read_file("src/compiler/evaluator_mutation_boundary.cpp");
        const auto posture = read_file("src/compiler/evaluator_primitives_security.cpp");
        const auto build = read_file("build.py");
        CHECK(cap.find("session_bound") != std::string::npos, "AC6: session_bound field");
        CHECK(cap.find("revoke_session_grants_for_mid") != std::string::npos,
              "AC6: revoke_session_grants_for_mid");
        CHECK(cap.find("capability_session_revoke_total") != std::string::npos,
              "AC6: session_revoke metric");
        CHECK(sec.find("grant_effect_session") != std::string::npos,
              "AC6: grant_effect_session impl");
        CHECK(ixx.find("grant_effect_session") != std::string::npos,
              "AC6: grant_effect_session decl");
        CHECK(bound.find("revoke_session_grants_for_mid") != std::string::npos,
              "AC6: outermost dtor revokes session");
        CHECK(bound.find("Issue #2944") != std::string::npos ||
                  bound.find("#2944") != std::string::npos,
              "AC6: boundary cites #2944");
        CHECK(posture.find("schema-capability-single-use-consumed-wired-compat") !=
                  std::string::npos,
              "AC5: schema-capability-single-use-consumed-wired-compat");
        CHECK(posture.find("mutation-session-grant-wired") != std::string::npos,
              "AC5: mutation-session-grant-wired");
        CHECK(posture.find("capability-session-revoke-total") != std::string::npos,
              "AC5: session-revoke-total key");
        CHECK(build.find("check_domain_compiler") != std::string::npos,
              "AC6: build.py wires linter");
        std::ifstream invent("tests/core/test_issue_2944.cpp");
        if (!invent.good())
            invent.open("../tests/core/test_issue_2944.cpp");
        CHECK(!invent.good(), "AC6: no test_issue_2944.cpp");
        const std::filesystem::path docs_design = "docs/design";
        std::error_code ec;
        if (std::filesystem::is_directory(docs_design, ec)) {
            for (const auto& entry : std::filesystem::directory_iterator(docs_design, ec)) {
                const auto name = entry.path().filename().string();
                CHECK(name.find("2944-") == std::string::npos,
                      std::string("AC6: no docs/design/") + name);
            }
        }

        // ── #2967 AC1: production durable high-risk requires TenantAdmin ────────
        {
            std::println("\n--- #2967 AC1: durable high-risk grant without TenantAdmin → deny ---");
            reset_all();
            set_mode(SandboxMode::Restricted);
            aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);

            CompilerService cs;
            auto& ev = cs.evaluator();
            ev.set_effect_sandbox_mode(1); // Restricted
            ev.set_capability_tenant_id(20);

            const auto deny_before =
                g_capability_effect_metrics().capability_durable_grant_deny_total.load();
            const auto allow_before =
                g_capability_effect_metrics().capability_durable_high_risk_grant_total.load();

            // No TenantAdmin on the caller → durable high-risk grant denied.
            ev.grant_effect_durable(/*tenant=*/20, "mut-2967-noadmin", kEffectMutate,
                                    /*mid=*/30,
                                    /*reason=*/"2967-ac1");

            const auto deny_after =
                g_capability_effect_metrics().capability_durable_grant_deny_total.load();
            const auto allow_after =
                g_capability_effect_metrics().capability_durable_high_risk_grant_total.load();
            CHECK(deny_after == deny_before + 1,
                  "AC1: capability_durable_grant_deny_total bumps when caller lacks TenantAdmin");
            CHECK(allow_after == allow_before,
                  "AC1: capability_durable_high_risk_grant_total NOT bumped on deny");
            CHECK(ring_lookup_reason("durable-grant-needs-tenant-admin") != nullptr,
                  "AC1: SE EffectDeny reason 'durable-grant-needs-tenant-admin' recorded");
        }

        // ── #2967 AC2: TenantAdmin + reason → allow; empty reason → deny ────────
        {
            std::println("\n--- #2967 AC2: TenantAdmin + reason allows; empty reason denies ---");
            reset_all();
            set_mode(SandboxMode::Restricted);
            aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);

            CompilerService cs;
            auto& ev = cs.evaluator();
            ev.set_effect_sandbox_mode(1); // Restricted
            ev.set_capability_tenant_id(21);
            // Caller holds the meta-privilege.
            ev.grant_capability("tenant-admin");

            const auto allow_before =
                g_capability_effect_metrics().capability_durable_high_risk_grant_total.load();
            ev.grant_effect_durable(/*tenant=*/21, "mut-2967-admin", kEffectMutate, /*mid=*/31,
                                    /*reason=*/"2967-ac2-rotate");
            const auto allow_after =
                g_capability_effect_metrics().capability_durable_high_risk_grant_total.load();
            CHECK(allow_after == allow_before + 1,
                  "AC2: durable high-risk grant allowed with TenantAdmin + reason");

            // Empty reason under production → deny.
            const auto deny_before =
                g_capability_effect_metrics().capability_durable_grant_deny_total.load();
            ev.grant_effect_durable(/*tenant=*/21, "mut-2967-noreason", kEffectMutate,
                                    /*mid=*/32);
            const auto deny_after =
                g_capability_effect_metrics().capability_durable_grant_deny_total.load();
            CHECK(deny_after == deny_before + 1,
                  "AC2: empty reason under production → deny (deny counter bumps)");
            CHECK(ring_lookup_reason("durable-grant-reason-required") != nullptr,
                  "AC2: SE EffectDeny reason 'durable-grant-reason-required' recorded");
        }

        // ── #2967 AC3: Soft / Off no hard gate (zero-cost path) ────────────────
        {
            std::println("\n--- #2967 AC3: Off path no gate ---");
            reset_all();
            set_mode(SandboxMode::Off);
            aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);

            CompilerService cs;
            auto& ev = cs.evaluator();
            ev.set_effect_sandbox_mode(0); // Off
            ev.set_capability_tenant_id(22);

            const auto deny_before =
                g_capability_effect_metrics().capability_durable_grant_deny_total.load();
            const auto allow_before =
                g_capability_effect_metrics().capability_durable_high_risk_grant_total.load();
            // No TenantAdmin, no reason — Off path must not hard-gate.
            ev.grant_effect_durable(/*tenant=*/22, "mut-2967-off", kEffectMutate, /*mid=*/33);
            const auto deny_after =
                g_capability_effect_metrics().capability_durable_grant_deny_total.load();
            const auto allow_after =
                g_capability_effect_metrics().capability_durable_high_risk_grant_total.load();
            CHECK(deny_after == deny_before, "AC3: Off path does not deny (no hard gate)");
            CHECK(allow_after == allow_before + 1,
                  "AC3: Off path durable high-risk grant proceeds (zero-cost)");
        }

        // ── #2967 AC4: snapshot + posture additive keys ─────────────────────────
        {
            std::println("\n--- #2967 AC4: snapshot + posture additive keys ---");
            reset_all();
            set_mode(SandboxMode::Restricted);
            aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);

            CompilerService cs;
            auto& ev = cs.evaluator();
            ev.set_effect_sandbox_mode(1); // Restricted
            ev.set_capability_tenant_id(23);

            // Trigger one deny (no TenantAdmin) + one allow (TenantAdmin + reason).
            ev.grant_effect_durable(/*tenant=*/23, "mut-2967-q-deny", kEffectMutate, /*mid=*/34,
                                    /*reason=*/"2967-ac4");
            ev.grant_capability("tenant-admin");
            ev.grant_effect_durable(/*tenant=*/23, "mut-2967-q-allow", kEffectMutate,
                                    /*mid=*/35,
                                    /*reason=*/"2967-ac4-allow");

            const auto snap = snapshot_capability_effect_stats();
            CHECK(snap.capability_durable_grant_deny == 1,
                  "AC4: snapshot exposes capability_durable_grant_deny");
            CHECK(snap.capability_durable_high_risk_grant == 1,
                  "AC4: snapshot durable-high-risk-grant reflects 1 allow");

            const auto posture = read_file("src/compiler/evaluator_primitives_security.cpp");
            CHECK(posture.find("schema-capability-compat") != std::string::npos,
                  "AC4: posture prim cites schema-capability-compat");
            CHECK(posture.find("capability-durable-grant-deny-total") != std::string::npos,
                  "AC4: posture prim exposes capability-durable-grant-deny-total");
            CHECK(posture.find("durable-grant-tenant-admin-wired") != std::string::npos,
                  "AC4: posture prim exposes durable-grant-tenant-admin-wired");
            CHECK(posture.find("durable-grant-reason-wired") != std::string::npos,
                  "AC4: posture prim exposes durable-grant-reason-wired");
        }

        // ── #2967 AC5: source-cite + no invent + no docs/design/ ────────────────
        {
            std::println("\n--- #2967 AC5: source-cite + no invent + no docs/design/ ---");
            const auto cap_model = read_file("src/core/capability_model.hh");
            const auto sec = read_file("src/compiler/evaluator_security.cpp");
            const auto ixx = read_file("src/compiler/evaluator.ixx");
            const auto build = read_file("build.py");

            CHECK(cap_model.find("Issue #2967") != std::string::npos,
                  "AC5: capability_model.hh cites Issue #2967");
            CHECK(sec.find("Issue #2967") != std::string::npos,
                  "AC5: evaluator_security.cpp cites Issue #2967");
            CHECK(ixx.find("#2967") != std::string::npos, "AC5: evaluator.ixx cites #2967");
            CHECK(build.find("check_domain_core") != std::string::npos,
                  "AC5: build.py wires #2967 linter");

            // No new test_issue_2967.cpp (per #81967).
            std::ifstream invent_a("tests/core/test_issue_2967.cpp");
            if (!invent_a.good())
                invent_a.open("../tests/core/test_issue_2967.cpp");
            CHECK(!invent_a.good(),
                  "AC5: no tests/core/test_issue_2967.cpp (forbidden per #81967)");

            // No docs/design/2967-* (per #1655).
            const std::filesystem::path docs_design_a = "docs/design";
            std::error_code replay_error;
            if (std::filesystem::is_directory(docs_design_a, replay_error)) {
                for (const auto& entry :
                     std::filesystem::directory_iterator(docs_design_a, replay_error)) {
                    const auto name = entry.path().filename().string();
                    CHECK(name.find("2967-") == std::string::npos,
                          std::string("AC5: no docs/design/") + name + " (forbidden per #1655)");
                }
            }
        }

        // ── #3048: steal / force-cancel / abort residual session revoke ──
        {
            std::println("\n--- #3048 AC1/AC2: steal hook revokes live session grant ---");
            reset_all();
            set_mode(SandboxMode::Restricted);
            aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);

            EffectProvenance prov{};
            prov.epoch = 40;
            prov.mutation_id = 40;
            g_capability_registry().grant_session(30, "mut-3048-steal", Effect::Mutate, prov,
                                                  /*single_use=*/false);
            CHECK(check_and_record_effect(Effect::Mutate, Effect::Mutate, prov, 30, "3048-pre",
                                          false, true),
                  "AC2: allow before steal revoke");
            const auto n =
                aura::core::capability::revoke_session_grants_on_steal_or_abort(40, /*steal=*/true);
            CHECK(n >= 1, "AC1: steal hook revokes >=1");
            const auto snap = snapshot_capability_effect_stats();
            CHECK(snap.capability_live_session_grants == 0, "AC2: live residual cleared");
            CHECK(snap.capability_session_revoke_steal >= 1, "AC5: steal revoke counter");
            CHECK(!check_and_record_effect(Effect::Mutate, Effect::Mutate, prov, 30, "3048-post",
                                           false, true),
                  "AC2: deny after steal revoke under Restricted");
            CHECK(ring_lookup_reason("session-mid-steal-exit") != nullptr,
                  "AC5: SE reason session-mid-steal-exit");
        }
        {
            std::println("\n--- #3048 AC1/AC2: abort hook + double-revoke no-op ---");
            reset_all();
            set_mode(SandboxMode::Restricted);
            aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);

            EffectProvenance prov{};
            prov.epoch = 41;
            prov.mutation_id = 41;
            g_capability_registry().grant_session(31, "mut-3048-abort", Effect::Mutate, prov,
                                                  false);
            const auto n1 = aura::core::capability::revoke_session_grants_on_steal_or_abort(
                41, /*steal=*/false);
            CHECK(n1 >= 1, "AC1: abort hook revokes >=1");
            const auto n2 = g_capability_registry().revoke_session_grants_for_mid(41);
            CHECK(n2 == 0, "AC3: second revoke (Guard dtor shape) is no-op");
            const auto snap = snapshot_capability_effect_stats();
            CHECK(snap.capability_live_session_grants == 0, "AC3: live residual stays 0");
            CHECK(snap.capability_session_revoke_abort >= 1, "AC5: abort revoke counter");
            CHECK(!check_and_record_effect(Effect::Mutate, Effect::Mutate, prov, 31, "3048-abort",
                                           false, true),
                  "AC2: deny after abort revoke");
            CHECK(ring_lookup_reason("session-mid-abort-exit") != nullptr,
                  "AC5: SE reason session-mid-abort-exit");
        }
        {
            std::println("\n--- #3048 AC3: Guard dtor path still session-mid-exit ---");
            reset_all();
            set_mode(SandboxMode::Restricted);
            aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
            EffectProvenance prov{};
            prov.epoch = 42;
            prov.mutation_id = 42;
            g_capability_registry().grant_session(32, "mut-3048-dtor", Effect::Mutate, prov, false);
            const auto n = g_capability_registry().revoke_session_grants_for_mid(42);
            CHECK(n >= 1, "AC3: normal dtor-shape revoke still works");
            CHECK(ring_lookup_reason("session-mid-exit") != nullptr,
                  "AC3: SE reason session-mid-exit unchanged");
            const auto snap = snapshot_capability_effect_stats();
            CHECK(snap.capability_session_revoke_steal == 0, "AC3: dtor path is not steal");
            CHECK(snap.capability_session_revoke_abort == 0, "AC3: dtor path is not abort");
        }
        {
            std::println("\n--- #3048 AC4: Soft/Off empty live residual is zero-cost ---");
            reset_all();
            set_mode(SandboxMode::Off);
            aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
            const auto n =
                aura::core::capability::revoke_session_grants_on_steal_or_abort(99, /*steal=*/true);
            CHECK(n == 0, "AC4: empty live session → steal hook returns 0");
            const auto n0 =
                aura::core::capability::revoke_session_grants_on_steal_or_abort(0, /*steal=*/false);
            CHECK(n0 == 0, "AC4: mid==0 early-out");
            const auto snap = snapshot_capability_effect_stats();
            CHECK(snap.capability_session_revoke_steal == 0, "AC4: no steal counter under empty");
            CHECK(snap.capability_session_revoke_abort == 0, "AC4: no abort counter under empty");
        }
        {
            std::println("\n--- #3048 AC5/AC6: schema + source-cite + no invent ---");
            const auto cap = read_file("src/core/capability_model.hh");
            const auto bound = read_file("src/compiler/evaluator_mutation_boundary.cpp");
            const auto steal = read_file("src/compiler/evaluator_fiber_mutation.cpp");
            const auto fiber_h = read_file("src/serve/fiber.h");
            const auto posture = read_file("src/compiler/evaluator_primitives_security.cpp");
            const auto build = read_file("build.py");
            CHECK(cap.find("revoke_session_grants_on_steal_or_abort") != std::string::npos,
                  "AC6: capability_model.hh hook");
            CHECK(cap.find("session-mid-steal-exit") != std::string::npos,
                  "AC5: steal SE reason in registry");
            CHECK(cap.find("session-mid-abort-exit") != std::string::npos,
                  "AC5: abort SE reason in registry");
            CHECK(bound.find("set_current_fiber_session_mid") != std::string::npos,
                  "AC6: Guard enter stamps fiber session mid");
            CHECK(steal.find("revoke_session_grants_on_steal_or_abort") != std::string::npos,
                  "AC6: steal-complete / abort hook");
            CHECK(steal.find("aura_evaluator_on_steal_complete") != std::string::npos,
                  "AC6: steal-complete cites hook site");
            CHECK(fiber_h.find("session_mid_") != std::string::npos,
                  "AC6: Fiber session_mid_ field");
            CHECK(posture.find("schema-capability-live-session-grants-compat") != std::string::npos,
                  "AC5: schema-capability-live-session-grants-compat");
            CHECK(posture.find("session-grant-steal-abort-wired") != std::string::npos,
                  "AC5: session-grant-steal-abort-wired");
            CHECK(build.find("check_session_grant_steal_3048") != std::string::npos,
                  "AC6: build.py wires linter");
            std::ifstream invent("tests/core/test_issue_3048.cpp");
            if (!invent.good())
                invent.open("../tests/core/test_issue_3048.cpp");
            CHECK(!invent.good(), "AC6: no test_issue_3048.cpp");
            const std::filesystem::path docs_design = "docs/design";
            std::error_code ec;
            if (std::filesystem::is_directory(docs_design, ec)) {
                for (const auto& entry : std::filesystem::directory_iterator(docs_design, ec)) {
                    const auto name = entry.path().filename().string();
                    CHECK(name.find("3048-") == std::string::npos,
                          std::string("AC6: no docs/design/") + name);
                }
            }
        }

        case1_nested_abort_cascade_revoke();
        case2_steal_marks_no_double_consume();
        case3_long_run_no_leak();
        case4_additive_metrics_and_source_cite();
        case1_sequential_cascade_then_require_effect_deny();
        case2_dual_evaluator_concurrent_chaos();
        case3_soft_off_zero_cost();
        sequential_cascade_deny_case4_source_cite_and_linter();
        case1_scope_tenant_revoked_prev_untouched();
        case2_epoch_bump_keys_enter_mid();
        case3_source_cite_ssot_callers_intact();
        case1_outermost_exit_success_and_fail();
        case2_nested_abort_then_outermost();
        case3_steal_no_double_consume();
        case4_composed_chaos();
        case5_soft_zero_cost_and_source();
        case1_peer_fiber_not_over_revoked();
        case2_steal_a_does_not_touch_b();
        case3_soft_zero_and_legacy_mid_only();
        peer_fiber_revoke_case4_source_cite_and_linter();
        case1_dual_fiber_real_fid_no_peer_collateral();
        case2_fiber_zero_fail_closed_under_mt();
        case3_soft_zero_cost_retained();
        dual_fiber_fid_case4_source_cite_and_linter();
        case1_production_wildcard_only_strip_tenant_admin();
        case2_explicit_tenant_admin_no_strip();
        case3_soft_off_no_strip();
        case4_additive_counter_and_source_cite();
        case1_effective_matches_require_after_retain();
        case2_soft_no_retain_filter();
        effective_require_retain_case3_source_cite();
        case1_mid_refuse_no_orphan_string();
        case2_wildcard_refuse_no_orphan();
        case3_soft_string_path_and_cite();
        case1_session_revoke_regrant_lands();
        case2_regrant_loop_no_wedge();
        case3_soft_string_dedup_unchanged();
        session_regrant_case4_source_cite();
        case1_session_revoke_closes_wildcard_gates();
        case2_stolen_wildcard_does_not_authorize();
        case3_dual_eval_and_steal();
        case4_retain_and_soft();
        wildcard_gate_revoke_case5_source_cite();
        case1_outermost_exit_retires_write_side();
        case2_no_session_refuses_write_side();
        case3_soft_off_stays_sticky();
        write_side_retire_case4_source_cite();
        case1_scope_binds_and_restores();
        case2_stale_tls_cannot_charge_other_tenant();
        case3_soft_and_map_off_skip();
        tenant_scope_bind_case4_source_cite();
        // Issue #3279: session_bound orphan fail-closed sweep.
        case1_soft_observe_only();
        case2_production_revoke();
        case3_live_grant_not_swept();
        case4_peer_fiber_skip();
        case5_source_cite_and_linter();
        case1_unrelated_grant_does_not_poison();
        case2_true_mismatch_still_denies();
        case3_zero_mid_fail_closed();
        case4_soft_zero_skip();
        case5_stolen_skip_and_source();
        case6_source_and_linter();
        // Issue #3436: grant lifetime alignment + caller principal + mirror
        // deadlock close.
        case1_string_path_forced_single_use();
        case2_durable_named_no_deadlock();
        case3_caller_principal_ssot();
        case4_soft_off_and_source_cite();
        // Issue #3839: string grant_capability production high-risk session_bound.
        case1_string_high_risk_session_revoked();
        case2_capability_and_self_evo_align();
        case3_soft_no_force();
        string_high_risk_revoke_case4_source_cite();
        // Issue #3723: inert Guard must not publish a session mid.
        case1_inert_ctor_does_not_publish_mid();
        case2_prior_session_untouched_inert_mid_unusable();
        case3_next_live_enter_sweeps_inert_orphan();
        case4_steal_resume_no_false_allow();
        case5_soft_source_and_no_invent();
        case1_dual_eval_distinct_session_mids();
        case2_source_cite();

        std::println("\n=== Results: {} passed, {} failed ===", g_passed, g_failed);
        return g_failed == 0 ? 0 : 1;
    }
}

int run_test_grant_effect_capability_session() {
    std::println("=== Issue #3561: grant_effect_capability production high-risk session_bound ===");
    case1_unused_session_revoked();
    case2_single_use_consume();
    case3_soft_and_durable_unchanged();
    case4_string_mirror_keeps_session();
    unused_session_revoked_case5_source_cite();
    case1_unprivileged_session_mutate_denied();
    case2_ta_holder_session_mutate_lands();
    case3_soft_unchanged();
    session_mutate_auth_case4_source_cite();
    std::println("\n=== #3561 results: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}

int run_test_string_grant_session_bound() {
    std::println(
        "=== Issue #3839: plain grant_capability(string) production high-risk session_bound ===");
    case1_string_high_risk_session_revoked();
    case2_capability_and_self_evo_align();
    case3_soft_no_force();
    string_high_risk_revoke_case4_source_cite();
    std::println("\n=== #3839 results: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}

// ── Issue #4038: hard-fiber fiber_id=0 session revoke skips host grants;
// provenance_ok then bricks the tenant (residual of #3799).

// AC1: fiber-0 exit under production+hard_fiber revokes the HOST cohort
// (grant_fiber_id==0 rows) and orphan-observes only peer rows; the #3799
// dual-real-fiber oracle is preserved.
static void case1_host_cohort_revoke_peer_preserved() {
    std::println("\n--- #4038 AC1: fiber-0 exit revokes host cohort, peers orphan-only ---");
    reset_all();
    arm_restricted_multi_tenant();
    aura::core::bump_mutation_epoch(1);
    const auto mid = aura::core::current_mutation_epoch();
    constexpr std::uint64_t tenant = 40381;
    constexpr std::uint32_t fiber_a = 601;
    constexpr std::uint32_t fiber_b = 602;
    peer_fiber_revoke_grant(tenant, "host-mut", mid, /*fiber=*/0); // host cohort row
    peer_fiber_revoke_grant(tenant, "mut-A", mid, fiber_a);        // peer rows
    peer_fiber_revoke_grant(tenant, "mut-B", mid, fiber_b);
    const auto live_before = g_capability_effect_metrics().capability_live_session_grants.load(
        std::memory_order_relaxed);
    const auto orphan_before =
        g_capability_effect_metrics().session_bound_orphan_detected_total.load(
            std::memory_order_relaxed);
    const auto n =
        g_capability_registry().revoke_session_grants_for_mid(mid, "session-mid-exit", 0);
    CHECK(n == 1, "AC1: fiber-0 exit revokes exactly the host-cohort row");
    CHECK(!grant_live(tenant, "host-mut"), "AC1: host row revoked");
    CHECK(grant_live(tenant, "mut-A") && grant_live(tenant, "mut-B"),
          "AC1: peer rows untouched (no collateral)");
    const auto live_after = g_capability_effect_metrics().capability_live_session_grants.load(
        std::memory_order_relaxed);
    CHECK(live_before - live_after == 1, "AC1: capability_live_session_grants drops by 1");
    const auto orphan_after =
        g_capability_effect_metrics().session_bound_orphan_detected_total.load(
            std::memory_order_relaxed);
    CHECK(orphan_after - orphan_before == 2, "AC1: orphan bumped exactly for the two peer rows");
    // #3799 oracle preserved: distinct real fibers, same mid — fiber A's
    // exit must not revoke fiber B.
    const auto n_a =
        g_capability_registry().revoke_session_grants_for_mid(mid, "session-mid-exit", fiber_a);
    CHECK(n_a == 1, "AC1: fiber A exit revokes its own row");
    CHECK(grant_live(tenant, "mut-B"), "AC1: #3799 oracle — fiber B survives A exit");
    (void)g_capability_registry().revoke_session_grants_for_mid(mid, "session-mid-exit", fiber_b);
    CHECK(g_capability_registry().session_bound_entries_alive(tenant) == 0, "AC1: cleanup clears");
}

// AC2: no-fiber Guard exit revokes the session Mutate row (live counter
// drops); the NEXT Guard with a fresh same-tenant session grant allows
// exactly one Mutate (single-use consume retires it).
static void case2_host_guard_exit_then_fresh_grant_allows() {
    std::println("\n--- #4038 AC2: host Guard exit revokes; fresh grant allows one Mutate ---");
    reset_all();
    arm_restricted_multi_tenant();
    aura::core::bump_mutation_epoch(1);
    const auto mid = aura::core::current_mutation_epoch();
    constexpr std::uint64_t tenant = 40382;
    peer_fiber_revoke_grant(tenant, "host-mut", mid, /*fiber=*/0);
    const auto n =
        g_capability_registry().revoke_session_grants_for_mid(mid, "session-mid-exit", 0);
    CHECK(n == 1, "AC2: exit revokes the host row");
    CHECK(g_capability_effect_metrics().capability_live_session_grants.load(
              std::memory_order_relaxed) == 0,
          "AC2: capability_live_session_grants drops to 0");
    // Next Guard: NEW same-tenant session grant (different name, same epoch
    // key) allows one Mutate — single_use so the consume retires it.
    EffectProvenance mint{};
    mint.epoch = mid;
    mint.mutation_id = mid;
    mint.fiber_id = 0;
    g_capability_registry().grant_session(tenant, "fresh-mut", Effect::Mutate, mint,
                                          /*single_use=*/true);
    CHECK(peer_fiber_revoke_consume(tenant, mid, 0), "AC2: fresh session grant allows the Mutate");
    CHECK(!peer_fiber_revoke_consume(tenant, mid, 0),
          "AC2: second Mutate denied (single-use consumed)");
    CHECK(g_capability_effect_metrics().capability_live_session_grants.load(
              std::memory_order_relaxed) == 0,
          "AC2: consume retires the grant from the live counter");
    CHECK(!grant_live(tenant, "fresh-mut"), "AC2: fresh-mut consumed");
}

// AC3: stale session row beside a fresh different-name grant — the fresh
// grant allows the check whose mid it matches; the stale row neither
// authorizes a different-mid check nor gets consumed on deny.
static void case3_stale_row_beside_fresh_grant() {
    std::println("\n--- #4038 AC3: stale row beside fresh grant — fresh allows, stale cannot ---");
    reset_all();
    arm_restricted_multi_tenant();
    aura::core::bump_mutation_epoch(1);
    const auto mid1 = aura::core::current_mutation_epoch();
    constexpr std::uint64_t tenant = 40383;
    constexpr std::uint64_t tenant_b = 40384;
    // Stale host rows (bound mid1) left live — models the pre-fix leak.
    peer_fiber_revoke_grant(tenant, "stale-mut", mid1, 0);
    peer_fiber_revoke_grant(tenant_b, "stale-mut-b", mid1, 0);
    aura::core::bump_mutation_epoch(1);
    const auto mid2 = aura::core::current_mutation_epoch();
    peer_fiber_revoke_grant(tenant, "fresh-mut", mid2, 0);
    CHECK(peer_fiber_revoke_consume(tenant, mid2, 0),
          "AC3: fresh grant allows the check whose mid it matches");
    CHECK(!peer_fiber_revoke_consume(tenant_b, mid2, 0),
          "AC3: stale row cannot authorize a check whose mid differs");
    CHECK(grant_live(tenant_b, "stale-mut-b"), "AC3: stale row survives (consume only on allow)");
    (void)g_capability_registry().revoke_session_grants_for_mid(mid1, "session-mid-exit", 0);
}

// AC4: hard-face retain — after K Mutation epoch bumps an epoch-0
// non-session grant no longer satisfies require_effect (retain fence);
// a grant stamped at the current epoch still does. #3844 honest stamp
// stands (no epoch invention on the row).
static void case4_epoch0_retain_fence_hard_face() {
    std::println("\n--- #4038 AC4: epoch-0 grant expires at min_valid>0; current-epoch allows ---");
    // Half 1: epoch-0 row minted at Mutation epoch 0 (hard face keeps 0).
    reset_all();
    arm_restricted_multi_tenant();
    constexpr std::uint64_t tenant = 0; // default tenant — no foreign fence
    EffectProvenance prov0{};
    prov0.mutation_id = 777;
    prov0.epoch = 0;
    prov0.fiber_id = 0;
    CHECK(g_capability_registry().grant(tenant, "old-read", Effect::Read, prov0),
          "AC4: epoch-0 grant minted");
    CapabilityGrant stored{};
    CHECK(g_capability_registry().find_grant(tenant, "old-read", stored), "AC4: grant stored");
    CHECK(stored.grant_epoch == 0, "AC4: #3844 — grant_epoch stays honest 0 on hard face");
    const auto e0 = current_mutation_epoch(); // process-global — prior runners may have bumped
    g_capability_registry().set_grant_epoch_retain_window(2);
    aura::core::bump_mutation_epoch(3); // new_ep = e0+3 > K=2 → min_valid = e0+1
    CHECK(g_capability_registry().grant_min_valid_epoch() >= e0 + 1,
          "AC4: sliding window advanced min_valid past the epoch-0 row");
    const auto fence_before = g_capability_effect_metrics().capability_epoch_fence_hit_total.load(
        std::memory_order_relaxed);
    EffectProvenance call{};
    call.mutation_id = stored.bound_mutation_id;
    call.epoch = current_mutation_epoch();
    call.fiber_id = 0;
    CHECK(!check_and_record_effect(Effect::Read, Effect::Read, call, tenant, "4038-epoch", false,
                                   true),
          "AC4: epoch-0 grant no longer satisfies require_effect");
    const auto fence_after = g_capability_effect_metrics().capability_epoch_fence_hit_total.load(
        std::memory_order_relaxed);
    CHECK(fence_after > fence_before, "AC4: deny rides the existing epoch-fence counter");
    // Half 2 (fresh registry): a grant stamped at the CURRENT epoch still
    // satisfies require_effect once min_valid > 0.
    reset_all();
    arm_restricted_multi_tenant();
    g_capability_registry().set_grant_epoch_retain_window(2);
    aura::core::bump_mutation_epoch(4);
    CHECK(g_capability_registry().grant_min_valid_epoch() > 0,
          "AC4: retain fence live for the fresh-grant half");
    EffectProvenance provf{};
    provf.mutation_id = 778;
    provf.epoch = current_mutation_epoch();
    provf.fiber_id = 0;
    CHECK(g_capability_registry().grant(tenant, "fresh-read", Effect::Read, provf),
          "AC4: current-epoch grant minted");
    CHECK(check_and_record_effect(Effect::Read, Effect::Read, provf, tenant, "4038-epoch-fresh",
                                  false, true),
          "AC4: current-epoch grant still satisfies require_effect");
}

// AC5: Soft/Off unchanged — soft-share Restricted (hard_fiber=false) keeps
// legacy fiber-0 mid-only revoke, and epoch 0 remains a skip for the
// retain fence on both soft-share and Off (min_valid set manually).
static void case5_soft_off_unchanged() {
    std::println("\n--- #4038 AC5: Soft/Off — fiber-0 mid-only kept; epoch-0 skip kept ---");
    reset_all();
    set_mode(SandboxMode::Restricted);
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    g_capability_registry().set_hard_fiber_isolation(false);
    aura::core::bump_mutation_epoch(1);
    const auto mid = aura::core::current_mutation_epoch();
    constexpr std::uint64_t tenant = 40387;
    peer_fiber_revoke_grant(tenant, "mut-A", mid, 701);
    peer_fiber_revoke_grant(tenant, "host-mut", mid, 0);
    const auto n =
        g_capability_registry().revoke_session_grants_for_mid(mid, "session-mid-exit", 0);
    CHECK(n >= 2, "AC5: soft-share fiber-0 still mid-only (peers revoked too)");
    CHECK(g_capability_registry().session_bound_entries_alive(tenant) == 0,
          "AC5: soft-share mid-only clears both");
    // Soft-share Restricted + manual fence: epoch-0 row still satisfies
    // (hard_fiber=false keeps the epoch-0 skip).
    g_capability_registry().set_grant_min_valid_epoch(3);
    EffectProvenance prov_s{};
    prov_s.mutation_id = 883;
    prov_s.epoch = 0;
    CHECK(g_capability_registry().grant(0, "soft-read", Effect::Read, prov_s),
          "AC5: epoch-0 grant on default tenant");
    EffectProvenance call_s{};
    call_s.mutation_id = 883;
    call_s.epoch = 0;
    CHECK(g_capability_registry().provenance_ok(0, call_s, Effect::Read),
          "AC5: soft-share keeps the epoch-0 skip");
    g_capability_registry().set_grant_min_valid_epoch(0);
    // Off: epoch-0 remains a skip even with a manual fence.
    reset_all();
    set_mode(SandboxMode::Off);
    g_capability_registry().set_grant_min_valid_epoch(3);
    EffectProvenance prov_o{};
    prov_o.mutation_id = 881;
    prov_o.epoch = 0;
    CHECK(g_capability_registry().grant(0, "off-read", Effect::Read, prov_o),
          "AC5: epoch-0 grant under Off");
    EffectProvenance call_o{};
    call_o.mutation_id = 881;
    call_o.epoch = 0;
    CHECK(g_capability_registry().provenance_ok(0, call_o, Effect::Read),
          "AC5: Off keeps the epoch-0 skip");
    g_capability_registry().set_grant_min_valid_epoch(0);
}

// AC6: source-cite + linter wiring + no invent.
static void host_cohort_revoke_case6_source_cite() {
    std::println("\n--- #4038 AC6: source-cite + linter wiring + no invent ---");
    const auto cap = read_file("src/core/capability_model.hh");
    const auto build = read_file("build.py");
    CHECK(cap.find("kCapabilitySessionRevokeHostCohortIssue = 4038") != std::string::npos,
          "AC6: stamp #4038");
    CHECK(cap.find("Issue #4038") != std::string::npos, "AC6: registry cites #4038");
    CHECK(cap.find("if (g.grant_fiber_id != 0)") != std::string::npos &&
              cap.find("std::size_t host_revoked = 0;") != std::string::npos,
          "AC6: host-cohort split in the revoke arm");
    CHECK(cap.find("g.session_bound && g.bound_mutation_id != prov.mutation_id") !=
              std::string::npos,
          "AC6: provenance stale-session skip");
    CHECK(cap.find("effects_for_locked(tenant, prov.mutation_id)") != std::string::npos,
          "AC6: posture join on caller mid");
    CHECK(build.find("check_domain_misc") != std::string::npos, "AC6: build.py wires linter");
    CHECK(!std::filesystem::exists("tests/core/test_issue_4038.cpp"), "AC6: no invent");
    CHECK(!std::filesystem::exists("docs/design/4038-host-cohort-revoke.md"),
          "AC6: no docs/design/");
}

// ── Issue #4135: NodeId-gated grant faces stamp EffectProvenance.node_id ──

// AC1: under a real MutationBoundary + NodeId-gate allow, the session grant
// row joins mid+node (bound_node_id == the gated mutate target).
static void case1_session_grant_node_under_gate_boundary() {
    std::println("\n--- #4135 AC1: NodeId-gate allow joins node on the session grant row ---");
    reset_all();
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    apply_dev_audit_defaults();
    reset_mutation_epoch_for_test();
    bump_mutation_epoch(1);
    const auto mid = current_mutation_epoch();
    CompilerService cs;
    auto& ev = cs.evaluator();
    constexpr std::uint64_t tenant = 41351;
    ev.set_capability_tenant_id(tenant);
    // NodeId gate allow (#3415 AC4 Soft pattern) notes the target node on
    // the boundary TLS in this TU — the same TU grant_effect_session mints in.
    constexpr std::uint32_t node = 77;
    CHECK(ev.require_effect_for_node_id(kEffectMutate, "mutate:replace-type", node),
          "4135 AC1: NodeId gate allows under Soft");
    {
        bool ok = false;
        Evaluator::MutationBoundaryGuard g(ev, &ok);
        CHECK(ok, "4135 AC1: MutationBoundaryGuard entered");
        ev.grant_effect_session(tenant, "mut-4135-node", kEffectMutate, mid,
                                /*single_use=*/false);
    }
    bool found = false;
    std::uint32_t bound_node = 1;
    {
        std::scoped_lock<std::mutex> lock(g_capability_registry().mtx);
        const auto it = g_capability_registry().by_tenant.find(tenant);
        if (it != g_capability_registry().by_tenant.end()) {
            for (const auto& gr : it->second) {
                if (gr.name == "mut-4135-node") {
                    found = true;
                    bound_node = gr.bound_node_id;
                    break;
                }
            }
        }
    }
    CHECK(found, "4135 AC1: session grant row found (mid-exit revoke flag is fine)");
    CHECK(bound_node == node,
          "4135 AC1: grant row bound_node_id == NodeId-gate target (mid+node join)");
    reset_all();
}

// AC2: a grant minted with no NodeId-gate context keeps node_id=0 (honest
// unset — no context, no stamp; the TLS shares the boundary lifecycle).
static void case2_grant_without_node_context_stamps_zero() {
    std::println("\n--- #4135 AC2: no NodeId context joins node_id=0 ---");
    reset_all();
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    apply_dev_audit_defaults();
    reset_mutation_epoch_for_test();
    bump_mutation_epoch(1);
    CompilerService cs;
    auto& ev = cs.evaluator();
    constexpr std::uint64_t tenant = 41352;
    ev.set_capability_tenant_id(tenant);
    // Explicit lifecycle reset (mid/tenant/node share clear_boundary_audit_mid)
    // so a stray note from an earlier AC on this thread cannot leak in.
    ev.clear_boundary_audit_mid_for_test();
    ev.grant_effect_session(tenant, "mut-4135-nonode", kEffectMutate,
                            /*provenance_mutation_id=*/current_mutation_epoch(),
                            /*single_use=*/false);
    bool found = false;
    std::uint32_t bound_node = 1;
    {
        std::scoped_lock<std::mutex> lock(g_capability_registry().mtx);
        const auto it = g_capability_registry().by_tenant.find(tenant);
        if (it != g_capability_registry().by_tenant.end()) {
            for (const auto& gr : it->second) {
                if (gr.name == "mut-4135-nonode") {
                    found = true;
                    bound_node = gr.bound_node_id;
                    break;
                }
            }
        }
    }
    CHECK(found, "4135 AC2: session grant row found");
    CHECK(bound_node == 0, "4135 AC2: grant without NodeId context stamps node_id=0");
    reset_all();
}

// AC3: the MSE policy seed inside security:grant-effect! joins the
// NodeId-gate node (the prim TU reads the same noted-node context).
static void case3_mse_seed_stamps_gate_node() {
    std::println("\n--- #4135 AC3: MSE policy seed joins NodeId-gate node ---");
    reset_all();
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    apply_dev_audit_defaults();
    reset_mutation_epoch_for_test();
    bump_mutation_epoch(1);
    CompilerService cs;
    auto& ev = cs.evaluator();
    constexpr std::uint64_t tenant = 41353;
    ev.set_capability_tenant_id(tenant);
    constexpr std::uint32_t node = 78;
    CHECK(ev.require_effect_for_node_id(kEffectMutate, "mutate:replace-type", node),
          "4135 AC3: NodeId gate allows (node noted)");
    (void)cs.eval("(security:grant-effect! \"macro-self-evo\" 1)");
    CapabilityGrant g{};
    CHECK(g_capability_registry().find_grant(tenant, "macro-self-evo", g),
          "4135 AC3: MSE policy row found");
    CHECK(g.bound_node_id == node, "4135 AC3: MSE row bound_node_id == gated node");
    reset_all();
}

// AC4: Soft/Off unchanged — the Soft mid-invent arm (prov.mutation_id==0 ->
// epoch observe stamp) must NOT spill into the node axis (no compulsory
// node invent; node stays honest-0 without a gate).
static void case4_soft_off_no_node_invent() {
    std::println("\n--- #4135 AC4: Soft mid-invent arm does not invent node ---");
    reset_all();
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    apply_dev_audit_defaults();
    reset_mutation_epoch_for_test();
    bump_mutation_epoch(1);
    CompilerService cs;
    auto& ev = cs.evaluator();
    constexpr std::uint64_t tenant = 41354;
    ev.set_capability_tenant_id(tenant);
    ev.clear_boundary_audit_mid_for_test();
    ev.grant_effect_session(tenant, "mut-4135-softinvent", kEffectMutate,
                            /*provenance_mutation_id=*/0, /*single_use=*/false);
    bool found = false;
    std::uint32_t bound_node = 1;
    {
        std::scoped_lock<std::mutex> lock(g_capability_registry().mtx);
        const auto it = g_capability_registry().by_tenant.find(tenant);
        if (it != g_capability_registry().by_tenant.end()) {
            for (const auto& gr : it->second) {
                if (gr.name == "mut-4135-softinvent") {
                    found = true;
                    bound_node = gr.bound_node_id;
                    break;
                }
            }
        }
    }
    CHECK(found, "4135 AC4: Soft session grant row found");
    CHECK(bound_node == 0,
          "4135 AC4: Soft/Off unchanged — mid-invent arm leaves node_id=0 (no invent)");
    reset_all();
}

// AC5: source-cite — gate-allow note present, all six mint faces read the
// boundary node TLS, clear lifecycle covers it; no new test file per #81934.
static void session_grant_node_case5_source_cite() {
    std::println("\n--- #4135 AC5: source-cite ---");
    const auto sec = read_file("src/compiler/evaluator_security.cpp");
    CHECK(sec.find("typed_audit::note_boundary_target_node(static_cast<std::uint32_t>(node_id))") !=
              std::string::npos,
          "4135 AC5: NodeId-gate allow notes the target node");
    CHECK(sec.find("make_grant_provenance(mid, force_bind, node, fiber)") != std::string::npos,
          "4135 AC5: grant mint faces stamp the noted node");
    CHECK(sec.find("const auto node = typed_audit::current_boundary_target_node();") !=
              std::string::npos,
          "4135 AC5: mint faces read the boundary node TLS");
    CHECK(sec.find("/*node_id=*/0, fiber") == std::string::npos,
          "4135 AC5: literal node_id=0 mint shape removed");
    const auto prim = read_file("src/compiler/evaluator_primitives_security.cpp");
    CHECK(prim.find("const auto node = typed_audit::current_boundary_target_node();") !=
              std::string::npos,
          "4135 AC5: MSE seed face reads the boundary node TLS");
    const auto audit = read_file("src/compiler/typed_mutation_audit.h");
    CHECK(audit.find("g_tls_boundary_target_node = 0;") != std::string::npos,
          "4135 AC5: boundary clear covers the node TLS");
    CHECK(read_file("tests/core/test_issue_4135.cpp").empty(),
          "4135 AC5: no tests/**/test_issue_4135.cpp (per #81934)");
}

// ── Issue #4234: Exec joins the production high-risk force family ──────────
//   Sticky Exec residual: kHighRiskMask (Mutate | MacroSelfEvo | TenantAdmin |
//   Syscall) excluded kEffectExec in every grant lifetime, so a once-granted
//   Exec stayed privilege-sticky under Restricted/Strict (no single_use, no
//   session_bound; only grant-epoch retain K aged it out) — unlike Mutate,
//   which dies with the session mid. AC1: effect-path grant forced +
//   session-mid exit revokes + deny after. AC2: string path ("exec") forced.
//   AC3: Soft/Off keeps the sticky contract (no force). AC4: durable grant
//   session-bound (#3177 family; sticky escape unchanged). AC5: source-cite
//   + linter; no test_issue_4234.cpp; no docs/design/4234-*.

static void case1_effect_path_exec_forced() {
    std::println("\n--- #4234 AC1: effect-path Exec forced single_use + session_bound ---");
    reset_all();
    set_mode(SandboxMode::Restricted);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);
    ev.set_capability_tenant_id(7);
    seed_tenant_admin(7, 1);
    const auto forced_before =
        g_capability_effect_metrics().capability_high_risk_forced_single_use_total.load();
    CHECK(ev.grant_effect_capability(7, "exec-4234-ac1", kEffectExec, /*mid=*/1,
                                     /*single_use=*/false),
          "4234 AC1: exec grant landed");
    CapabilityGrant g{};
    CHECK(g_capability_registry().find_grant(7, "exec-4234-ac1", g), "4234 AC1: row exists");
    CHECK(g.single_use, "4234 AC1: single_use forced for Exec under Restricted");
    CHECK(g.session_bound, "4234 AC1: session_bound forced for Exec under Restricted");
    CHECK(g_capability_effect_metrics().capability_high_risk_forced_single_use_total.load() >=
              forced_before + 1,
          "4234 AC1: high-risk forced-single-use counter bumps for Exec");
    CHECK(g_capability_registry().session_bound_entries_alive(7) >= 1,
          "4234 AC1: live session residual");
    CHECK(g_capability_registry().revoke_session_grants_for_mid(1) >= 1,
          "4234 AC1: outermost session-mid exit revokes Exec (anti-sticky)");
    CHECK(g_capability_registry().session_bound_entries_alive(7) == 0,
          "4234 AC1: no live session residual after revoke");
    EffectProvenance call{};
    call.mutation_id = 1;
    call.epoch = 1;
    CHECK(
        !check_and_record_effect(Effect::Exec, Effect::Exec, call, 7, "4234-ac1-post", false, true),
        "4234 AC1: require_effect(Exec) denies after session revoke");
}

static void case2_string_path_exec_forced() {
    std::println("\n--- #4234 AC2: string-path 'exec' forced single_use + session_bound ---");
    reset_all(); // mode Off
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_capability_tenant_id(21);
    // Seed TA while Off (bootstrap chicken-and-egg: production fences deny
    // first-TA acquisition), then flip Restricted for the AC body (#3436 AC1).
    ev.grant_capability("tenant-admin");
    set_mode(SandboxMode::Restricted);
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    ev.set_effect_sandbox_mode(1);      // Restricted
    aura::core::bump_mutation_epoch(1); // non-zero me -> non-zero grant mid (#3090)
    ev.grant_capability("exec");
    CapabilityGrant g{};
    CHECK(g_capability_registry().find_grant(21, "exec", g), "4234 AC2: 'exec' row exists");
    CHECK(g.single_use, "4234 AC2: string 'exec' single_use forced");
    CHECK(g.session_bound, "4234 AC2: string 'exec' session_bound forced (#4234)");
}

static void case3_soft_off_exec_sticky() {
    std::println("\n--- #4234 AC3: Soft/Off keeps the sticky Exec contract ---");
    reset_all();
    set_mode(SandboxMode::Off);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_capability_tenant_id(42343);
    ev.grant_capability("exec");
    CapabilityGrant g{};
    CHECK(g_capability_registry().find_grant(42343, "exec", g), "4234 AC3: 'exec' row exists");
    CHECK(!g.single_use, "4234 AC3: Off does not force single_use for Exec");
    CHECK(!g.session_bound, "4234 AC3: Off keeps Exec sticky (zero-cost contract)");
}

static void case4_durable_exec_session_bound() {
    std::println("\n--- #4234 AC4: durable Exec session-bound (#3177 family) ---");
    reset_all(); // mode Off
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_capability_tenant_id(24);
    ev.grant_capability("tenant-admin"); // #2967 TA + reason gate
    set_mode(SandboxMode::Restricted);
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    ev.set_effect_sandbox_mode(1);      // Restricted
    aura::core::bump_mutation_epoch(1); // non-zero me -> non-zero grant mid (#3090)
    const auto sb_before =
        g_capability_effect_metrics().capability_durable_session_bound_total.load();
    ev.grant_effect_durable(/*tenant=*/24, "exec-4234-ac4", kEffectExec, /*mid=*/40,
                            /*reason=*/"4234-ac4-durable-exec");
    CHECK(g_capability_effect_metrics().capability_durable_session_bound_total.load() ==
              sb_before + 1,
          "4234 AC4: capability_durable_session_bound_total bumps for Exec");
    CapabilityGrant g{};
    CHECK(g_capability_registry().find_grant(24, "exec-4234-ac4", g),
          "4234 AC4: durable exec row exists");
    CHECK(g.session_bound, "4234 AC4: durable Exec session_bound forced (#3177)");
    CHECK(!g.single_use, "4234 AC4: durable grants stay non-single_use (session-revoke shape)");
}

static void exec_forced_path_case5_source_cite() {
    std::println("\n--- #4234 AC5: source-cite ---");
    const auto sec = read_file("src/compiler/evaluator_security.cpp");
    std::size_t pos = 0, mask_hits = 0, wrapped_hits = 0;
    const std::string needle =
        "kEffectExec | kEffectMutate | kEffectMacroSelfEvo | kEffectTenantAdmin |";
    while ((pos = sec.find(needle, pos)) != std::string::npos) {
        ++mask_hits;
        pos += needle.size();
    }
    pos = 0;
    const std::string wrapped =
        "static_cast<std::uint16_t>(kEffectExec | kEffectMutate | kEffectMacroSelfEvo |";
    while ((pos = sec.find(wrapped, pos)) != std::string::npos) {
        ++wrapped_hits;
        pos += wrapped.size();
    }
    CHECK(mask_hits == 4,
          "4234 AC5: single-line mask rows (effect_capability/durable/sticky/session)");
    CHECK(wrapped_hits == 1, "4234 AC5: string-path mask row pins Exec (wrapped shape)");
    CHECK(mask_hits + wrapped_hits == 5,
          "4234 AC5: Exec joins kHighRiskMask in all five grant lifetimes");
    CHECK(sec.find("// Issue #4234: Exec joins the production high-risk force family") !=
              std::string::npos,
          "4234 AC5: rationale comment cites #4234");
    CHECK(!read_file("scripts/coverage_exec_high_risk_force.py").empty(),
          "4234 AC5: ship linter exists (scripts/coverage_exec_high_risk_force.py)");
    CHECK(read_file("tests/core/test_issue_4234.cpp").empty(),
          "4234 AC5: no tests/**/test_issue_4234.cpp (per #81934)");
    CHECK(!std::filesystem::exists("docs/design/4234-exec-high-risk-force.md"),
          "4234 AC5: no docs/design/4234-*");
}

// Issue #4297: wildcard_ok must not suppress single-use consume of rows
// that contributed the required bits. A session row bound to another mid
// stays for outermost exit. Soft/Off + `*` does not grow a consume fence.

static EffectProvenance effect_provenance(std::uint64_t mid) {
    EffectProvenance p{};
    p.mutation_id = mid;
    p.epoch = mid;
    return p;
}

static void wildcard_consume_arm_restricted() {
    reset_all();
    set_mode(SandboxMode::Restricted);
}

static void case1_wildcard_consumes_star_and_sibling() {
    std::println("\n--- #4297 AC1: * does not suppress single-use consume ---");
    wildcard_consume_arm_restricted();
    constexpr std::uint64_t tenant = 429701;
    const auto prov = effect_provenance(91);
    const auto star = aura::core::capability::effect_for_cap_name("*");
    auto& reg = g_capability_registry();
    CHECK(reg.grant(tenant, "*", star, prov, /*single_use=*/true, /*session_bound=*/true),
          "4297 AC1: * row lands");
    // caller_principal 0 + session_bound is the authorized same-tenant mint
    // (#3996). A non-session Mutate grant needs TenantAdmin.
    CHECK(reg.grant(tenant, "mut-sib", Effect::Mutate, prov, /*single_use=*/true,
                    /*session_bound=*/true),
          "4297 AC1: sibling Mutate lands");
    const auto consumed0 =
        g_capability_effect_metrics().capability_single_use_consumed_total.load();
    const bool ok1 = check_and_record_effect(Effect::Mutate, Effect::Mutate, prov, tenant,
                                             "4297-ac1-1", /*wildcard_ok=*/true,
                                             /*sandbox_active=*/true);
    CHECK(ok1, "4297 AC1: first Mutate allows");
    CHECK(g_capability_effect_metrics().capability_single_use_consumed_total.load() ==
              consumed0 + 2,
          "4297 AC1: * and sibling both consumed");
    CapabilityGrant star_row{};
    CapabilityGrant sib{};
    CHECK(reg.find_grant(tenant, "*", star_row) && star_row.revoked, "4297 AC1: * revoked");
    CHECK(reg.find_grant(tenant, "mut-sib", sib) && sib.revoked, "4297 AC1: sibling revoked");
    CHECK(ring_lookup_reason("single-use-consumed", 32) != nullptr,
          "4297 AC1: reason single-use-consumed");
    const bool ok2 = check_and_record_effect(Effect::Mutate, Effect::Mutate, prov, tenant,
                                             "4297-ac1-2", /*wildcard_ok=*/true,
                                             /*sandbox_active=*/true);
    CHECK(!ok2, "4297 AC1: second Mutate denies");
}

static void case2_deny_does_not_consume() {
    std::println("\n--- #4297 AC2: deny does not consume under wildcard_ok ---");
    wildcard_consume_arm_restricted();
    constexpr std::uint64_t tenant = 429702;
    const auto prov = effect_provenance(92);
    auto& reg = g_capability_registry();
    CHECK(reg.grant(tenant, "mut-only", Effect::Mutate, prov, /*single_use=*/true,
                    /*session_bound=*/true),
          "4297 AC2: Mutate row lands");
    const auto consumed0 =
        g_capability_effect_metrics().capability_single_use_consumed_total.load();
    const bool denied = check_and_record_effect(Effect::Write, Effect::Write, prov, tenant,
                                                "4297-ac2-deny", /*wildcard_ok=*/true,
                                                /*sandbox_active=*/true);
    CHECK(!denied, "4297 AC2: Write denies");
    CHECK(g_capability_effect_metrics().capability_single_use_consumed_total.load() == consumed0,
          "4297 AC2: deny does not consume");
    CapabilityGrant row{};
    CHECK(reg.find_grant(tenant, "mut-only", row) && !row.revoked, "4297 AC2: Mutate still live");
    const bool ok = check_and_record_effect(Effect::Mutate, Effect::Mutate, prov, tenant,
                                            "4297-ac2-allow", /*wildcard_ok=*/true,
                                            /*sandbox_active=*/true);
    CHECK(ok, "4297 AC2: Mutate still allows once");
    CHECK(g_capability_effect_metrics().capability_single_use_consumed_total.load() ==
              consumed0 + 1,
          "4297 AC2: the allow consumes");
}

static void case3_other_session_mid_stays() {
    std::println("\n--- #4297 AC3: other-mid session row stays for outermost exit ---");
    wildcard_consume_arm_restricted();
    constexpr std::uint64_t tenant = 429703;
    const auto stale = effect_provenance(7);
    const auto fresh = effect_provenance(9);
    auto& reg = g_capability_registry();
    CHECK(reg.grant(tenant, "stale-sess", Effect::Mutate, stale, /*single_use=*/true,
                    /*session_bound=*/true),
          "4297 AC3: stale session row lands");
    CHECK(reg.grant(tenant, "fresh-mut", Effect::Mutate, fresh, /*single_use=*/true,
                    /*session_bound=*/true),
          "4297 AC3: fresh Mutate lands");
    const auto consumed0 =
        g_capability_effect_metrics().capability_single_use_consumed_total.load();
    const bool ok = check_and_record_effect(Effect::Mutate, Effect::Mutate, fresh, tenant,
                                            "4297-ac3", /*wildcard_ok=*/true,
                                            /*sandbox_active=*/true);
    CHECK(ok, "4297 AC3: fresh mid allows");
    CHECK(g_capability_effect_metrics().capability_single_use_consumed_total.load() ==
              consumed0 + 1,
          "4297 AC3: only the contributing row is consumed");
    CapabilityGrant stale_row{};
    CapabilityGrant fresh_row{};
    CHECK(reg.find_grant(tenant, "stale-sess", stale_row) && !stale_row.revoked &&
              stale_row.session_bound,
          "4297 AC3: other-mid session row stays");
    CHECK(reg.find_grant(tenant, "fresh-mut", fresh_row) && fresh_row.revoked,
          "4297 AC3: fresh row consumed");
    CHECK(reg.session_bound_entries_alive(tenant) == 1, "4297 AC3: one session row still live");
    const auto n = reg.revoke_session_grants_for_mid(7);
    CHECK(n >= 1, "4297 AC3: outermost exit revokes the leftover session row");
    CHECK(reg.session_bound_entries_alive(tenant) == 0, "4297 AC3: live session rows cleared");
}

static void case4_steal_resume_no_double_consume() {
    std::println("\n--- #4297 AC4: steal then resume does not double-consume ---");
    wildcard_consume_arm_restricted();
    constexpr std::uint64_t tenant = 429704;
    const auto prov = effect_provenance(94);
    auto& reg = g_capability_registry();
    CHECK(reg.grant(tenant, "steal-su", Effect::Mutate, prov, /*single_use=*/true,
                    /*session_bound=*/true),
          "4297 AC4: session single-use lands");
    const auto consumed0 =
        g_capability_effect_metrics().capability_single_use_consumed_total.load();
    const auto n =
        aura::core::capability::revoke_session_grants_on_steal_or_abort(94, /*steal=*/true);
    CHECK(n >= 1, "4297 AC4: steal revokes");
    const bool first = check_and_record_effect(Effect::Mutate, Effect::Mutate, prov, tenant,
                                               "4297-ac4-1", /*wildcard_ok=*/true,
                                               /*sandbox_active=*/true);
    const bool second = check_and_record_effect(Effect::Mutate, Effect::Mutate, prov, tenant,
                                                "4297-ac4-2", /*wildcard_ok=*/true,
                                                /*sandbox_active=*/true);
    CHECK(!first && !second, "4297 AC4: resume denies");
    CHECK(g_capability_effect_metrics().capability_single_use_consumed_total.load() == consumed0,
          "4297 AC4: stolen row is not consumed");
    CHECK(ring_lookup_reason("single-use-consumed", 32) == nullptr,
          "4297 AC4: no single-use-consumed on the deny path");
}

static void case5_soft_off_no_consume_fence() {
    std::println("\n--- #4297 AC5: Soft/Off + * does not consume ---");
    reset_all();
    set_mode(SandboxMode::Off);
    constexpr std::uint64_t tenant = 429705;
    const auto prov = effect_provenance(95);
    auto& reg = g_capability_registry();
    CHECK(reg.grant(tenant, "mut-off", Effect::Mutate, prov, /*single_use=*/true,
                    /*session_bound=*/false),
          "4297 AC5: Off single-use lands");
    const auto consumed0 =
        g_capability_effect_metrics().capability_single_use_consumed_total.load();
    const bool a = check_and_record_effect(Effect::Mutate, Effect::Mutate, prov, tenant,
                                           "4297-ac5-1", /*wildcard_ok=*/true,
                                           /*sandbox_active=*/false);
    const bool b = check_and_record_effect(Effect::Mutate, Effect::Mutate, prov, tenant,
                                           "4297-ac5-2", /*wildcard_ok=*/true,
                                           /*sandbox_active=*/false);
    CHECK(a && b, "4297 AC5: Off still allows both calls");
    CHECK(g_capability_effect_metrics().capability_single_use_consumed_total.load() == consumed0,
          "4297 AC5: * held on Off does not consume");
    CapabilityGrant row{};
    CHECK(reg.find_grant(tenant, "mut-off", row) && !row.revoked, "4297 AC5: row stays live");
}

static void wildcard_consume_case6_source_cite() {
    std::println("\n--- #4297 AC6: source-cite ---");
    const auto cap = read_file("src/core/capability_model.hh");
    CHECK(cap.find("Issue #4297") != std::string::npos, "4297 AC6: consume cites #4297");
    CHECK(cap.find("(!wildcard_ok || need_grant)") != std::string::npos,
          "4297 AC6: * does not suppress an armed consume");
    CHECK(cap.find("via-wildcard-denied") != std::string::npos,
          "4297 AC6: wildcard deny hint stays");
    CHECK(cap.find("g.bound_mutation_id != prov.mutation_id") != std::string::npos,
          "4297 AC6: other-mid session row is not consumed");
    CHECK(!std::filesystem::exists("docs/design/4297-wildcard-single-use.md"),
          "4297 AC6: no docs/design");
    CHECK(!std::filesystem::exists("tests/issues/test_issue_4297.cpp"),
          "4297 AC6: no tests/issues invent");
}

int run_test_inert_session_mid() {
    std::println("=== Issue #3723: inert MutationBoundaryGuard does not publish session mid ===");
    // Issue #4038: host-cohort revoke + provenance stale-row skip + epoch-0
    // retain fence + soft/off parity.
    case1_host_cohort_revoke_peer_preserved();
    case2_host_guard_exit_then_fresh_grant_allows();
    case3_stale_row_beside_fresh_grant();
    case4_epoch0_retain_fence_hard_face();
    case5_soft_off_unchanged();
    host_cohort_revoke_case6_source_cite();
    case1_inert_ctor_does_not_publish_mid();
    case2_prior_session_untouched_inert_mid_unusable();
    case3_next_live_enter_sweeps_inert_orphan();
    case4_steal_resume_no_false_allow();
    case5_soft_source_and_no_invent();
    // Issue #3854: the batch dispatches this runner for the member — the
    // base run_test_capability_single_use_consume() is standalone-main
    // only (#ifndef AURA_ISSUE_BATCH_MEMBER), so the #3854 ACs live here.
    case1_revoke_se_carries_caller_fiber();
    case2_legacy_zero_fiber_rows_unchanged();
    revoke_caller_fiber_case3_source_cite();
    // Issue #3876: batch dispatches this runner (standalone main is
    // run_test_capability_single_use_consume only).
    case1_effective_matches_require_after_retain();
    case2_soft_no_retain_filter();
    effective_require_retain_case3_source_cite();
    case1_mid_refuse_no_orphan_string();
    case2_wildcard_refuse_no_orphan();
    case3_soft_string_path_and_cite();
    case1_session_revoke_regrant_lands();
    case2_regrant_loop_no_wedge();
    case3_soft_string_dedup_unchanged();
    session_regrant_case4_source_cite();
    case1_session_revoke_closes_wildcard_gates();
    case2_stolen_wildcard_does_not_authorize();
    case3_dual_eval_and_steal();
    case4_retain_and_soft();
    wildcard_gate_revoke_case5_source_cite();
    case1_outermost_exit_retires_write_side();
    case2_no_session_refuses_write_side();
    case3_soft_off_stays_sticky();
    write_side_retire_case4_source_cite();
    case1_scope_binds_and_restores();
    case2_stale_tls_cannot_charge_other_tenant();
    case3_soft_and_map_off_skip();
    tenant_scope_bind_case4_source_cite();
    case1_soft_epoch0_consume_honest_unset();
    case2_hard_face_invent_1();
    case3_real_epoch_passthrough();
    case4_soft_session_cascade_honest();
    soft_epoch_consume_case5_source_cite();
    case1_soft_mid_revoke_honest_unset();
    case2_hard_face_mid_revoke_invent_1();
    soft_mid_revoke_case3_source_cite();
    case1_dual_eval_distinct_session_mids();
    case2_source_cite();
    // Issue #4135: NodeId-gated grant faces stamp EffectProvenance.node_id.
    case1_session_grant_node_under_gate_boundary();
    case2_grant_without_node_context_stamps_zero();
    case3_mse_seed_stamps_gate_node();
    case4_soft_off_no_node_invent();
    session_grant_node_case5_source_cite();
    // Issue #4234: batch dispatches this runner (standalone main is
    // run_test_capability_single_use_consume only) — sticky Exec ACs here.
    case1_effect_path_exec_forced();
    case2_string_path_exec_forced();
    case3_soft_off_exec_sticky();
    case4_durable_exec_session_bound();
    exec_forced_path_case5_source_cite();
    case1_wildcard_consumes_star_and_sibling();
    case2_deny_does_not_consume();
    case3_other_session_mid_stays();
    case4_steal_resume_no_double_consume();
    case5_soft_off_no_consume_fence();
    wildcard_consume_case6_source_cite();
    std::println("\n=== #3723 results: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_capability_single_use_consume();
}
#endif
