// @category: unit
// @reason: Issue #2534 — query:security-posture + security-correlated-trail.
//
//   AC1: posture returns schema-epoch-fence-hits-compat
//   AC2: after EffectDeny, correlated-trail sees se/cap hits for mid
//   AC3: mid=0 empty
//   AC4: Soft callable
//   AC5: security-health still works
//   AC6: source-cite

#include "core/runtime_config.hh"
#include "test_harness.hpp"
#include "compiler/security_capabilities.h"
#include "compiler/security_defaults.hh"
#include "compiler/typed_mutation_audit.h"
#include "core/capability_model.hh"
#include "core/sandbox.hh"
#include "core/security_event.hh"
#include "core/security_event_wal.hh"
#include "core/wal_append_fail_slo.h"
#include "core/workspace_epoch.hh"
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <print>
#include <string>

import std;
import aura.compiler.service;
import aura.compiler.value;

namespace {
using aura::compiler::CompilerService;
using aura::compiler::security::apply_production_security_defaults;
using aura::compiler::security::kEffectMutate;
using aura::compiler::typed_audit::apply_dev_audit_defaults;
using aura::compiler::typed_audit::apply_production_audit_defaults;
using aura::compiler::types::as_int;
using aura::compiler::types::is_int;
using aura::core::capability::Effect;
using aura::core::capability::EffectProvenance;
using aura::core::capability::EffectSandboxMode;
using aura::core::capability::g_capability_registry;
using aura::core::capability::reset_capability_effects_for_test;
using aura::test::g_failed;
using aura::test::g_passed;

std::int64_t href(CompilerService& cs, std::string_view key) {
    auto r =
        cs.eval(std::format("(hash-ref (engine:metrics \"query:security-posture\") \"{}\")", key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}
std::int64_t trail(CompilerService& cs, std::uint64_t mid, std::string_view key) {
    auto r = cs.eval(std::format(
        "(hash-ref (engine:metrics \"query:security-correlated-trail\" {}) \"{}\")", mid, key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}
} // namespace

int run_test_security_posture_trail() {
    std::println("=== Issue #2534: security posture + correlated trail ===");
    reset_capability_effects_for_test();
    aura::core::security_event::reset_security_event_ring_for_test();
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);

    CHECK(href(cs, "schema-epoch-fence-hits-compat") == 2534, "AC1: schema");
    CHECK(href(cs, "security-posture-wired") == 1, "AC1: wired");
    CHECK(href(cs, "cap-audit-ring-size") == 1024, "AC1: cap ring size");
    CHECK(href(cs, "iso-audit-ring-size") == 1024, "AC1: iso ring size");
    // Issue #4016: posture exposes production-defaults-active matching SSOT.
    {
        using aura::compiler::typed_audit::production_defaults_active;
        const auto expect = production_defaults_active() ? 1 : 0;
        CHECK(href(cs, "production-defaults-active") == expect,
              "4016: posture production-defaults-active matches SSOT");
    }

    CHECK(trail(cs, 0, "match-count") == 0, "AC3: mid=0 empty");

    // EffectDeny with mid
    EffectProvenance prov;
    prov.mutation_id = 4242;
    prov.epoch = 4242;
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    g_capability_registry().record_audit(Effect::Mutate, Effect::None, 1, prov, true, "deny-test");

    CHECK(trail(cs, 4242, "capability-hits") >= 1, "AC2: cap audit hit");
    CHECK(trail(cs, 4242, "se-hits") >= 1, "AC2: SE hit");

    auto r =
        cs.eval("(hash-ref (engine:metrics \"query:security-health\") \"schema-security-health\")");
    CHECK(r && is_int(*r) && as_int(*r) == 2389, "AC5: health preserved");

    auto sec = read_file("src/compiler/evaluator_primitives_security.cpp");
    CHECK(sec.find("query:security-posture") != std::string::npos, "AC6: posture");
    CHECK(sec.find("query:security-correlated-trail") != std::string::npos, "AC6: trail");
    CHECK(sec.find("2534") != std::string::npos, "AC6: cite");
    CHECK(href(cs, "schema-wal-append-fail-slo") == 3056, "3056: posture schema");
    CHECK(href(cs, "wal-append-fail-slo-wired") == 1, "3056: slo wired");
    CHECK(href(cs, "wal-append-fail-breach") == 0, "3056: idle no breach");

    // ── #3109: production WAL append fail-closed option ────────────────
    // Soft/Off / no-env: wal-fail-closed-active=0, wal-overflow-ring-depth=0.
    // Default behavior unchanged (fail-open + #3056 SLO arm).
    CHECK(href(cs, "schema-wal-overflow-ring-wrap-refuse-total-compat") == 3109,
          "3109 AC5: schema-wal-overflow-ring-wrap-refuse-total-compat");
    CHECK(href(cs, "signature-marker-compat-r") == 3109, "3109 AC5: signature-marker-compat-r");
    CHECK(href(cs, "wal-fail-closed-active") == 0, "3109 AC1: no env → fail-closed inactive");
    CHECK(href(cs, "wal-overflow-ring-depth") == 0, "3109 AC1: overflow ring depth=0 (Soft/Off)");
    // Issue #3806: Soft/Off wrap/full stay 0 (additive; depth key not renamed).
    CHECK(href(cs, "wal-overflow-wrap-total") == 0, "3806 AC3: wrap-total=0 Soft/Off");
    CHECK(href(cs, "wal-overflow-full") == 0, "3806 AC3: full=0 Soft/Off");
    CHECK(href(cs, "schema-aura-core-security-event-wal-k-wal-overflow-wrap") == 3806,
          "3806 AC2: schema-aura-core-security-event-wal-k-wal-overflow-wrap on posture");
    CHECK(href(cs, "signature-aura-core-security-event-wal-k-wal-overflow-wrap") == 3806,
          "3806 AC2: signature-aura-core-security-event-wal-k-wal-overflow-wrap on posture");
    // 3109 AC3: overflow ring path wired (source-cite only — env is unset in this run,
    // so depth stays 0; the gate is verified by the AC5 source-cite checks below)
    CHECK(href(cs, "wal-overflow-ring-depth") == 0,
          "3109 AC3: overflow ring depth observable (additive key)");
    // 3109 AC4: require_effect deny path wired (source-cite only — require_effect deny
    // is verified by AC2 source-cite below since Strict + fail-closed + overflow-full
    // is hard to trigger in this test harness)

    // Source-cite: helper + ring + require_effect deny path
    const auto slo = read_file("src/core/wal_append_fail_slo.h");
    CHECK(slo.find("wal_append_fail_closed_active") != std::string::npos,
          "3109 AC1: helper declared");
    const auto sew = read_file("src/core/security_event_wal.hh");
    CHECK(sew.find("kWalOverflowRingCapacity") != std::string::npos,
          "3109 AC1: overflow ring capacity declared");
    CHECK(sew.find("wal_overflow_ring_push") != std::string::npos,
          "3109 AC1: overflow ring push helper");
    CHECK(sew.find("wal_append_fail_closed_active()") != std::string::npos,
          "3109 AC1: append wires fail-closed check");
    const auto ev_src = read_file("src/compiler/evaluator_security.cpp");
    const auto deny_if = ev_src.find(
        "if (req_bits != 0 && ::aura::core::wal_slo::wal_append_fail_closed_active() &&");
    CHECK(deny_if != std::string::npos &&
              ev_src.find("wal_overflow_ring_full()", deny_if) != std::string::npos,
          "3109 AC2: require_effect deny path wired (fail-closed + overflow full)");
    CHECK(deny_if != std::string::npos &&
              ev_src.substr(deny_if, 400).find("is_strict()") == std::string::npos,
          "3109 AC2 / #3493: deny if does not extra-AND is_strict()");
    // Build.py wires the linter
    const auto build = read_file("build.py");
    CHECK(build.find("check_domain_core") != std::string::npos,
          "3109 AC5: build.py wires 3109 linter");
    // No-invent / no-design enforcement
    if (std::FILE* f = std::fopen("tests/compiler/test_issue_3109.cpp", "r")) {
        std::fclose(f);
        CHECK(false, "3109 AC5: no invent test_issue_3109.cpp");
    }
    const auto docs = std::string("docs/design/");
    // Source-cite #3056 lineage preserved (SLO + breach arm)
    CHECK(slo.find("kWalAppendFailSloIssue = 3056") != std::string::npos,
          "3109 AC5: #3056 lineage preserved");

    // ── #3302: force_wal default-arms fail-closed ───────────────────────
    {
        std::println("\n--- #3302 force_wal default fail-closed ---");
        const char* prev_sb = std::getenv("AURA_SANDBOX");
        const std::string prev_sb_s = prev_sb ? prev_sb : "";
        const char* prev_open = std::getenv("AURA_WAL_APPEND_FAIL_OPEN");
        const std::string prev_open_s = prev_open ? prev_open : "";
        const char* prev_closed = std::getenv("AURA_WAL_APPEND_FAIL_CLOSED");
        const std::string prev_closed_s = prev_closed ? prev_closed : "";
        auto restore_env = [&] {
            if (prev_sb_s.empty())
                ::aura::config::test_unsetenv("AURA_SANDBOX");
            else
                ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
            if (prev_open_s.empty())
                ::aura::config::test_unsetenv("AURA_WAL_APPEND_FAIL_OPEN");
            else
                ::aura::config::test_setenv("AURA_WAL_APPEND_FAIL_OPEN", prev_open_s.c_str(), 1);
            if (prev_closed_s.empty())
                ::aura::config::test_unsetenv("AURA_WAL_APPEND_FAIL_CLOSED");
            else
                ::aura::config::test_setenv("AURA_WAL_APPEND_FAIL_CLOSED", prev_closed_s.c_str(),
                                            1);
            apply_dev_audit_defaults();
            aura::core::wal_slo::reset_wal_append_fail_slo_for_test();
            aura::core::security_event_wal::wal_overflow_ring_clear_for_test();
            aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
        };

        ::aura::config::test_unsetenv("AURA_WAL_APPEND_FAIL_OPEN");
        ::aura::config::test_unsetenv("AURA_WAL_APPEND_FAIL_CLOSED");
        aura::core::security_event_wal::wal_overflow_ring_clear_for_test();
        aura::core::wal_slo::reset_wal_append_fail_slo_for_test();

        // AC1: Soft / sandbox=off never arms fail-closed.
        ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
        apply_production_security_defaults();
        CHECK(!aura::core::wal_slo::wal_append_fail_closed_active(),
              "3302 AC1: Soft fail-closed inactive");
        CHECK(aura::core::wal_slo::wal_fail_closed_defaulted_by_force_wal() == 0,
              "3302 AC1: Soft defaulted-by-force-wal=0");
        CHECK(href(cs, "wal-fail-closed-active") == 0, "3302 AC1: query fail-closed-active=0");
        CHECK(href(cs, "wal-fail-closed-defaulted-by-force-wal") == 0,
              "3302 AC1: query defaulted=0");

        // AC2: Restricted force_wal (no FAIL_OPEN) default-arms fail-closed.
        ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
        aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
        apply_production_security_defaults();
        CHECK(aura::core::wal_slo::wal_fail_closed_defaulted_by_force_wal() != 0,
              "3302 AC2: force_wal defaulted flag");
        CHECK(aura::core::wal_slo::wal_append_fail_closed_active(),
              "3302 AC2: fail-closed active under Restricted force_wal");
        CHECK(href(cs, "wal-fail-closed-active") == 1, "3302 AC2: query fail-closed-active=1");
        CHECK(href(cs, "wal-fail-closed-defaulted-by-force-wal") == 1,
              "3302 AC2: query defaulted=1");
        {
            namespace fs = std::filesystem;
            const auto dir = fs::temp_directory_path() / "aura-3302-ac2-XXXXXX";
            fs::remove_all(dir);
            fs::create_directories(dir);
            CHECK(ev.enable_security_event_wal(dir.string()), "3302 AC2: enable SE WAL");
            aura::core::wal_slo::g_wal_append_fail_slo_counters.inject_fail_remaining.store(
                1, std::memory_order_relaxed);
            const bool fail_ret = aura::core::security_event_wal::persist_security_event(
                aura::core::security_event::SecurityEventKind::EffectDeny, 7, 0x3302, 1, 0,
                "test:3302-ac2", "inject", true, 1, 0);
            CHECK(!fail_ret, "3302 AC2: inject fail returns false");
            CHECK(aura::core::security_event_wal::wal_overflow_ring_depth() >= 1,
                  "3302 AC2: overflow ring captured inject");
            ev.disable_security_event_wal();
            fs::remove_all(dir);
        }

        // AC3: explicit FAIL_OPEN restores fail-open (no overflow push).
        aura::core::security_event_wal::wal_overflow_ring_clear_for_test();
        ::aura::config::test_setenv("AURA_WAL_APPEND_FAIL_OPEN", "1", 1);
        CHECK(!aura::core::wal_slo::wal_append_fail_closed_active(),
              "3302 AC3: FAIL_OPEN opts out");
        CHECK(aura::core::wal_slo::wal_fail_closed_defaulted_by_force_wal() != 0,
              "3302 AC3: defaulted flag still set (force_wal happened)");
        {
            namespace fs = std::filesystem;
            const auto dir = fs::temp_directory_path() / "aura-3302-ac3-XXXXXX";
            fs::remove_all(dir);
            fs::create_directories(dir);
            CHECK(ev.enable_security_event_wal(dir.string()), "3302 AC3: enable SE WAL");
            aura::core::wal_slo::g_wal_append_fail_slo_counters.inject_fail_remaining.store(
                1, std::memory_order_relaxed);
            (void)aura::core::security_event_wal::persist_security_event(
                aura::core::security_event::SecurityEventKind::EffectDeny, 7, 0x3303, 1, 0,
                "test:3302-ac3", "inject", true, 1, 0);
            CHECK(aura::core::security_event_wal::wal_overflow_ring_depth() == 0,
                  "3302 AC3: overflow ring not written under FAIL_OPEN");
            ev.disable_security_event_wal();
            fs::remove_all(dir);
        }
        ::aura::config::test_unsetenv("AURA_WAL_APPEND_FAIL_OPEN");

        // AC4: explicit FAIL_CLOSED still forces on without force_wal flag.
        apply_dev_audit_defaults();
        aura::core::wal_slo::set_wal_fail_closed_defaulted_by_force_wal(false);
        ::aura::config::test_setenv("AURA_WAL_APPEND_FAIL_CLOSED", "1", 1);
        apply_production_audit_defaults();
        CHECK(aura::core::wal_slo::wal_fail_closed_defaulted_by_force_wal() == 0,
              "3302 AC4: explicit CLOSED is not force_wal-defaulted");
        CHECK(aura::core::wal_slo::wal_append_fail_closed_active(),
              "3302 AC4: FAIL_CLOSED=1 still forces on");
        ::aura::config::test_unsetenv("AURA_WAL_APPEND_FAIL_CLOSED");

        // AC5: Strict + overflow full → require_effect deny (#3109 path).
        ::aura::config::test_setenv("AURA_SANDBOX", "strict", 1);
        aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Strict);
        apply_production_security_defaults();
        aura::core::security_event_wal::wal_overflow_ring_clear_for_test();
        for (std::uint32_t i = 0; i < aura::core::security_event_wal::kWalOverflowRingCapacity;
             ++i) {
            aura::core::security_event_wal::WalOverflowRecord rec{};
            rec.mid = i + 1;
            rec.reason = "test:3302-fill";
            (void)aura::core::security_event_wal::wal_overflow_ring_push(rec);
        }
        CHECK(aura::core::security_event_wal::wal_overflow_ring_full(),
              "3302 AC5: overflow ring full");
        CHECK(aura::core::wal_slo::wal_append_fail_closed_active(),
              "3302 AC5: fail-closed active under Strict force_wal");
        CHECK(!ev.require_effect(kEffectMutate, "test:3302-ac5", 0),
              "3302 AC5: require_effect denies when overflow full");

        // #3493: Restricted + overflow full also denies (not Strict-only).
        ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
        aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
        apply_production_security_defaults();
        CHECK(aura::core::security_event_wal::wal_overflow_ring_full(),
              "3493: overflow ring still full");
        CHECK(aura::core::wal_slo::wal_append_fail_closed_active(),
              "3493: fail-closed active under Restricted force_wal");
        CHECK(!ev.require_effect(kEffectMutate, "test:3493-restricted", 0),
              "3493: Restricted + overflow full → require_effect deny");

        // ── #3639: same-mutate WAL append miss → fail-closed deny ─────
        {
            // Deterministic mid join: production require_effect refuses
            // join-0 (#3594) before the append — give Mutation a nonzero
            // epoch so AC1's deny can only come from the new append-miss
            // branch (AC2's from the #3493 entry gate).
            aura::core::bump_mutation_epoch(0x3639);
            // Grant under Off: production Restricted/Strict fences Mutate
            // grants behind TenantAdmin (#3409), so arm the grant while
            // Soft/Off (no fence) then re-enter Restricted force_wal.
            // Non-zero tenant + force-bound provenance mirrors the #3594
            // AC2 durable-row pattern (raw tenant-0 prov does not clear
            // the production capability check).
            const auto prev_a =
                aura::core::sandbox::g_sandbox_mode_atomic().load(std::memory_order_acquire);
            aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
            const auto gprov = aura::core::capability::make_grant_provenance(
                0x3639, /*force_mutation_bind=*/true, 0, 0);
            CHECK(g_capability_registry().grant(7, "mut-3639", Effect::Mutate, gprov),
                  "3639 setup: Mutate grant (tenant 7)");
            ev.set_capability_tenant_id(7);
            ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
            aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
            apply_production_security_defaults();
            // Deterministic inject: park the SE side-car so the #3056
            // inject lands on the MUTATION WAL append (force_wal pairs
            // both WALs; whichever appends first consumes the inject).
            ev.disable_security_event_wal();
            aura::core::security_event_wal::wal_overflow_ring_clear_for_test();
            CHECK(aura::core::wal_slo::wal_append_fail_closed_active(),
                  "3639 setup: fail-closed active (Restricted force_wal)");

            // AC1: inject mutation-WAL append miss (overflow NOT full) →
            // require_effect(Mutate) denies THIS mutate (zero side
            // effect); overflow ring captures the lost record (#3109).
            aura::core::wal_slo::g_wal_append_fail_slo_counters.inject_fail_remaining.store(
                1, std::memory_order_relaxed);
            const auto depth0 = aura::core::security_event_wal::wal_overflow_ring_depth();
            CHECK(depth0 < aura::core::security_event_wal::kWalOverflowRingCapacity,
                  "3639 AC1: overflow ring not full on entry");
            CHECK(!ev.require_effect(kEffectMutate, "test:3639-ac1", 0),
                  "3639 AC1: WAL append miss → require_effect denies this mutate");
            CHECK(aura::core::wal_slo::g_wal_append_fail_slo_counters.inject_fail_remaining.load(
                      std::memory_order_relaxed) == 0,
                  "3639 AC1: inject consumed by the mutation WAL append");
            CHECK(aura::core::security_event_wal::wal_overflow_ring_depth() == depth0 + 1,
                  "3639 AC1: overflow ring captured the miss (#3109 caller pattern)");

            // AC2: overflow full still denies (#3493 entry gate intact).
            aura::core::security_event_wal::wal_overflow_ring_clear_for_test();
            for (std::uint32_t i = 0; i < aura::core::security_event_wal::kWalOverflowRingCapacity;
                 ++i) {
                aura::core::security_event_wal::WalOverflowRecord rec{};
                rec.mid = i + 1;
                rec.reason = "test:3639-fill";
                (void)aura::core::security_event_wal::wal_overflow_ring_push(rec);
            }
            CHECK(!ev.require_effect(kEffectMutate, "test:3639-ac2", 0),
                  "3639 AC2: overflow full still denies (#3493 regression)");
            aura::core::security_event_wal::wal_overflow_ring_clear_for_test();

            // AC3: Soft / production_defaults off keeps #3056 fail-open.
            ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
            aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
            apply_production_security_defaults();
            CHECK(!aura::core::wal_slo::wal_append_fail_closed_active(),
                  "3639 AC3: Soft fail-closed inactive");
            aura::core::wal_slo::g_wal_append_fail_slo_counters.inject_fail_remaining.store(
                1, std::memory_order_relaxed);
            CHECK(ev.require_effect(kEffectMutate, "test:3639-ac3", 0),
                  "3639 AC3: Soft append miss stays fail-open");

            // AC4: explicit FAIL_OPEN restores fail-open under force_wal.
            ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
            aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
            apply_production_security_defaults();
            ::aura::config::test_setenv("AURA_WAL_APPEND_FAIL_OPEN", "1", 1);
            CHECK(!aura::core::wal_slo::wal_append_fail_closed_active(),
                  "3639 AC4: FAIL_OPEN opts out");
            aura::core::wal_slo::g_wal_append_fail_slo_counters.inject_fail_remaining.store(
                1, std::memory_order_relaxed);
            CHECK(ev.require_effect(kEffectMutate, "test:3639-ac4", 0),
                  "3639 AC4: FAIL_OPEN append miss stays fail-open");
            ::aura::config::test_unsetenv("AURA_WAL_APPEND_FAIL_OPEN");

            // AC5: #3211 next-outermost schedule-gate untouched — this
            // ticket only extends fail-closed to the same mutate.
            const auto sloh = read_file("src/core/wal_append_fail_slo.h");
            CHECK(sloh.find("hard-denies the *next* outermost mutate") != std::string::npos,
                  "3639 AC5: #3211 next-outermost gate contract intact");
            const auto sched = read_file("tests/orch/test_security_schedule_gate.cpp");
            CHECK(!sched.empty(), "3639 AC5: schedule-gate regression binary present");

            // ── #3855: WAL-miss deny compensates the premature EffectAllow SE ─────
            // The capability dual-write emits EffectAllow before the append;
            // on a fail-closed miss the deny must leave a matching EffectDeny
            // row (reason mutation_wal_append_miss) so forensics join the
            // verdict that actually gates the body.
            {
                // Issue #3855 AC: self-contained state — the #3639 block's
                // leftover session-bound grant (mut-3639, bound 0x3639)
                // would win provenance_ok_locked's per-grant mid match and
                // deny (via-wildcard) before our grant is ever consulted.
                reset_capability_effects_for_test();
                aura::core::bump_mutation_epoch(0x3855);
                aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
                const auto gprov_a = aura::core::capability::make_grant_provenance(
                    0x3855, /*force_mutation_bind=*/true, 0, 0);
                CHECK(g_capability_registry().grant(7, "mut-3855", Effect::Mutate, gprov_a),
                      "3855 setup: Mutate grant (tenant 7)");
                ev.set_capability_tenant_id(7);
                aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
                apply_production_security_defaults();
                // Re-enable the SE side-car (AC1 parked it): the compensating
                // EffectDeny must land in the SE ring for the join assert.
                // Inject two misses so force_wal's paired appends (SE then
                // mutation) both miss and the MUTATION append — the #3639
                // gate — is the one that counts.
                namespace apply_production_security_namespace_std_fs = std::filesystem;
                const auto dir_e =
                    apply_production_security_namespace_std_fs::temp_directory_path() /
                    "aura-3855-ac1-XXXXXX";
                apply_production_security_namespace_std_fs::remove_all(dir_e);
                apply_production_security_namespace_std_fs::create_directories(dir_e);
                CHECK(ev.enable_security_event_wal(dir_e.string()),
                      "3855 setup: SE WAL re-enabled");
                aura::core::security_event_wal::wal_overflow_ring_clear_for_test();
                CHECK(aura::core::wal_slo::wal_append_fail_closed_active(),
                      "3855 setup: fail-closed active");
                const auto& ring = aura::core::security_event::g_security_event_ring();
                const auto se_base = ring.seq.load(std::memory_order_acquire);
                const auto depth0 = aura::core::security_event_wal::wal_overflow_ring_depth();
                aura::core::wal_slo::g_wal_append_fail_slo_counters.inject_fail_remaining.store(
                    2, std::memory_order_relaxed);
                // Issue #2706 test surface: explicit mid — deterministic.
                // prov.mid 0x3855 == the grant's bound mid → capability
                // allows (bits 8/8) → the paired WAL appends both miss →
                // the #3639 gate compensates and denies.
                CHECK(!ev.check_and_record_effect_for_test(kEffectMutate, kEffectMutate,
                                                           "test:3855-ac1", 0, 7, 0x3855),
                      "3855 AC1: WAL append miss → deny");
                CHECK(aura::core::security_event_wal::wal_overflow_ring_depth() > depth0,
                      "3855 AC1: overflow captured the WAL miss(es)");
                const auto head = ring.seq.load(std::memory_order_acquire);
                int allow_rows = 0, deny_rows = 0;
                for (auto s = se_base; s < head; ++s) {
                    const auto& e = ring.ring[s % ring.ring.size()];
                    if (std::string_view(e.op) != "test:3855-ac1")
                        continue;
                    if (e.kind == aura::core::security_event::SecurityEventKind::EffectAllow &&
                        std::string_view(e.reason) == "mutation_wal_append_miss")
                        ++allow_rows; // compensator misfiled as Allow
                    if (e.kind == aura::core::security_event::SecurityEventKind::EffectDeny &&
                        std::string_view(e.reason) == "mutation_wal_append_miss")
                        ++deny_rows;
                }
                CHECK(deny_rows >= 1, "3855 AC1: compensating EffectDeny SE (miss reason)");
                CHECK(allow_rows == 0, "3855 AC1: no compensator misfiled as Allow");

                // Issue #3877: forensic helper last-SE-wins; WAL-miss Deny
                // on the same mid refuses an Allow-only conclusion even
                // if an EffectAllow row predates the compensator.
                using aura::core::security_event::forensic_effect_verdict_for_mid;
                using aura::core::security_event::forensic_mid_has_wal_append_miss;
                using aura::core::security_event::ForensicEffectVerdict;
                using aura::core::security_event::kForensicLastSeWinsIssue;
                CHECK(kForensicLastSeWinsIssue == 3877, "3877 AC: issue stamp");
                CHECK(forensic_mid_has_wal_append_miss(0x3855),
                      "3877 AC1: WAL-miss Deny shares mid 0x3855");
                CHECK(forensic_effect_verdict_for_mid(0x3855) == ForensicEffectVerdict::Deny,
                      "3877 AC1: last-SE-wins refuses Allow-only when miss Deny exists");
                CHECK(!forensic_mid_has_wal_append_miss(0xDEAD),
                      "3877 AC1: unrelated mid has no miss Deny");
                auto last_se_wins_verdict =
                    cs.eval("(hash-ref (engine:metrics \"query:capability-effect-stats\" 14421) "
                            "\"last-se-wins-verdict\")");
                CHECK(last_se_wins_verdict && is_int(*last_se_wins_verdict) &&
                          as_int(*last_se_wins_verdict) == 2,
                      "3877 AC1: audit-replay-join last-se-wins-verdict=Deny");
                auto wal_miss_deny_count =
                    cs.eval("(hash-ref (engine:metrics \"query:capability-effect-stats\" 14421) "
                            "\"wal-miss-deny\")");
                CHECK(wal_miss_deny_count && is_int(*wal_miss_deny_count) &&
                          as_int(*wal_miss_deny_count) == 1,
                      "3877 AC1: audit-replay-join wal-miss-deny=1");

                // 3877 AC2: lone Allow (no miss Deny) still reports Allow.
                {
                    using aura::core::security_event::append_security_event;
                    using aura::core::security_event::g_security_event_ring;
                    using aura::core::security_event::SecurityEventKind;
                    append_security_event(g_security_event_ring(), SecurityEventKind::EffectAllow,
                                          7, 0x3877, 0x3877, kEffectMutate, "test:3877-ac2", "",
                                          /*denied=*/false, 0);
                    CHECK(forensic_effect_verdict_for_mid(0x3877) == ForensicEffectVerdict::Allow,
                          "3877 AC2: last-SE-wins Allow when no miss Deny shares mid");
                    CHECK(!forensic_mid_has_wal_append_miss(0x3877),
                          "3877 AC2: lone Allow is not a WAL-miss Deny");
                }
            }

            aura::core::reset_mutation_epoch_for_test();
        }

        CHECK(href(cs, "schema-aura-core-wal-slo-k-wal-append-fail-closed-force-wal") == 3302,
              "3302 AC6: schema-aura-core-wal-slo-k-wal-append-fail-closed-force-wal");
        CHECK(href(cs, "signature-aura-core-wal-slo-k-wal-append-fail-closed-force-wal") == 3302,
              "3302 AC6: signature-aura-core-wal-slo-k-wal-append-fail-closed-force-wal");
        const auto wal_append_fail_slo_source = read_file("src/core/wal_append_fail_slo.h");
        CHECK(wal_append_fail_slo_source.find("AURA_WAL_APPEND_FAIL_OPEN") != std::string::npos,
              "3302 AC6: FAIL_OPEN env");
        CHECK(wal_append_fail_slo_source.find("kWalAppendFailClosedForceWalIssue = 3302") !=
                  std::string::npos,
              "3302 AC6: issue stamp");
        const auto posture_trail_build_py = read_file("build.py");
        CHECK(posture_trail_build_py.find("check_domain_core") != std::string::npos,
              "3302 AC6: build.py wires 3302 linter");
        CHECK(posture_trail_build_py.find("check_domain_core") != std::string::npos,
              "3302 AC6: 3109 linter still wired");
        if (std::FILE* f = std::fopen("tests/compiler/test_issue_3302.cpp", "r")) {
            std::fclose(f);
            CHECK(false, "3302 AC6: no invent test_issue_3302.cpp");
        }

        const auto security_event_source = read_file("src/core/security_event.hh");
        CHECK(security_event_source.find("kForensicLastSeWinsIssue = 3877") != std::string::npos,
              "3877 AC3: forensic last-SE-wins helper stamp");
        CHECK(security_event_source.find("forensic_effect_verdict_for_mid") != std::string::npos,
              "3877 AC3: verdict helper present");
        if (std::FILE* f = std::fopen("tests/compiler/test_issue_3877.cpp", "r")) {
            std::fclose(f);
            CHECK(false, "3877 AC4: no invent test_issue_3877.cpp");
        }

        restore_env();
    }

    std::println("\n=== #2534/#3109/#3302: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_security_posture_trail();
}
#endif
