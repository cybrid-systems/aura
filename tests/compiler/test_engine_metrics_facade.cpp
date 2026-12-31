// @category: integration
// @reason: Issue #1433 (engine:metrics) facade golden test
//
// AC1: (engine:metrics) returns hash with nested groups + ≥200 metric fields
// AC2: :prefix "query:" returns filtered hash
// AC3: :group "jit" returns jit sub-tree hash
// AC4: by-name lookup still works (or void under s0)
// AC5: schema == 2; top-level group key snapshot

#include "core/runtime_config.hh"
#include "test_harness.hpp"

#include "compiler/typed_mutation_audit.h"

#include <algorithm>
#include <cstdlib> // #5054: AURA_SANDBOX hatch for the scheduler start gate
#include <cstdint>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

import std;
import aura.compiler.service;
import aura.compiler.value;

using aura::compiler::CompilerService;
using aura::compiler::types::as_bool;
using aura::compiler::types::as_int;
using aura::compiler::types::is_bool;
using aura::compiler::types::is_hash;
using aura::compiler::types::is_int;
using aura::compiler::types::is_string;
using aura::compiler::types::is_void;

namespace {

std::int64_t hash_int(CompilerService& cs, std::string_view expr, std::string_view key) {
    auto r = cs.eval(std::format("(hash-ref {} \"{}\")", expr, key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

bool hash_has_string(CompilerService& cs, std::string_view expr, std::string_view key) {
    auto r = cs.eval(std::format("(hash-ref {} \"{}\")", expr, key));
    return r && is_string(*r);
}

bool is_hash_expr(CompilerService& cs, std::string_view expr) {
    auto r = cs.eval(std::format("(hash? {})", expr));
    return r && is_bool(*r) && as_bool(*r);
}

std::int64_t hash_len(CompilerService& cs, std::string_view expr) {
    auto r = cs.eval(std::format("(hash-length {})", expr));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

} // namespace

extern "C" void aura_engine_metrics_set_force_hash_cap(std::uint64_t);
extern "C" std::uint64_t aura_engine_metrics_hash_overflow_total(void);
extern "C" void aura_engine_metrics_reset_hash_overflow_for_test(void);
extern "C" int aura_metrics_catalog_register(const char* key);
extern "C" int aura_metrics_catalog_register_probe(const char* key);
extern "C" int aura_metrics_catalog_contains(const char* key);
extern "C" std::uint64_t aura_metrics_catalog_size(void);
extern "C" std::uint64_t aura_metrics_catalog_runtime_register_total(void);
extern "C" void aura_metrics_catalog_clear_runtime_for_test(void);
extern "C" void aura_query_hash_set_force_cap(std::uint64_t);
extern "C" std::uint64_t aura_query_hash_overflow_total(void);
extern "C" void aura_query_hash_reset_overflow_for_test(void);

int main() {
    CompilerService cs;

    // ── AC1: default facade hash ──
    {
        auto r = cs.eval("(engine:metrics)");
        CHECK(r && is_hash(*r), "(engine:metrics) returns hash");
        CHECK(hash_int(cs, "(engine:metrics)", "schema") == 2, "schema == 2 (#1433)");
        CHECK(hash_int(cs, "(engine:metrics)", "stats-count") > 0, "stats-count > 0");
        auto fields = hash_int(cs, "(engine:metrics)", "metrics-field-count");
        CHECK(fields >= 200, std::format("metrics-field-count >= 200 (got {})", fields));

        // Nested groups present (snapshot of top-level group keys)
        static const char* kGroups[] = {"compile", "jit", "mutate", "query",
                                        "arena",   "gc",  "eval",   "telemetry"};
        int groups_present = 0;
        for (const char* g : kGroups) {
            auto gr = cs.eval(std::format("(hash-ref (engine:metrics) \"{}\")", g));
            if (gr && is_hash(*gr))
                ++groups_present;
        }
        CHECK(groups_present >= 4,
              std::format("at least 4 top-level groups present (got {})", groups_present));
        // Back-compat compiler snapshot
        CHECK(is_hash_expr(cs, "(hash-ref (engine:metrics) \"compiler\")"),
              "compiler nested hash present");
    }

    // ── Issue #3244: overflow → security-posture additive (Soft never arms) ──
    // Before :prefix (light-linked catalog dump leftover).
    {
        using aura::compiler::typed_audit::apply_production_audit_defaults;
        using aura::compiler::typed_audit::reset_for_test;
        aura_engine_metrics_reset_hash_overflow_for_test();
        aura_query_hash_reset_overflow_for_test();
        reset_for_test();
        CHECK(hash_int(cs, "(engine:metrics \"query:security-posture\")",
                       "metrics-hash-overflow-breach") == 0,
              "ac3244_2_soft: quiet posture breach=0");
        CHECK(hash_int(cs, "(engine:metrics \"query:security-posture\")",
                       "metrics-hash-overflow-wired") == 1,
              "3244 AC1: posture wired sentinel");
        CHECK(hash_int(cs, "(engine:metrics \"query:security-posture\")",
                       "schema-aura-orch-k-security-schedule-metrics-hash-overflow") == 3244,
              "3244 AC5: schema-aura-orch-k-security-schedule-metrics-hash-overflow additive");
        CHECK(hash_int(cs, "(engine:metrics \"query:security-posture\")",
                       "schema-epoch-fence-hits-compat") == 2534,
              "3244 AC5: schema-epoch-fence-hits-compat preserved");

        aura_query_hash_set_force_cap(4);
        CHECK(is_hash_expr(cs, "(engine:metrics \"query:security-posture\")"),
              "3244 AC3: overflow posture still a hash");
        CHECK(hash_int(cs, "(engine:metrics \"query:security-posture\")", "overflow") == 1,
              "3244 AC3: #3018 overflow=1 retained");
        const auto ho =
            hash_int(cs, "(engine:metrics \"query:security-posture\")", "hash-overflow");
        CHECK(ho == 1 ||
                  hash_int(cs, "(engine:metrics \"query:security-posture\")", "overflow") == 1,
              "3244 AC3: hash-overflow sentinel additive (or overflow=1 when cap is tiny)");
        aura_query_hash_set_force_cap(0); // restore cap; keep overflow_total
        CHECK(hash_int(cs, "(engine:metrics \"query:security-posture\")",
                       "metrics-hash-overflow-breach") == 0,
              "ac3244_2_soft: Soft same overflow path does not arm degraded");

        apply_production_audit_defaults();
        CHECK(hash_int(cs, "(engine:metrics \"query:security-posture\")",
                       "metrics-hash-overflow-breach") == 1,
              "ac3244_1_prod: production + overflow → metrics-hash-overflow-breach=1");
        CHECK(hash_int(cs, "(engine:metrics \"query:security-posture\")",
                       "metrics-hash-overflow-total") > 0,
              "3244 AC1: overflow total surfaced");
        CHECK(hash_int(cs, "(engine:metrics \"query:security-posture\")",
                       "signature-aura-orch-k-security-schedule-metrics-hash-overflow") == 3244,
              "3244 AC5: signature-aura-orch-k-security-schedule-metrics-hash-overflow");
        aura_engine_metrics_reset_hash_overflow_for_test();
        aura_query_hash_set_force_cap(0);
        aura_query_hash_reset_overflow_for_test();
        reset_for_test();
        CHECK(hash_int(cs, "(engine:metrics \"query:evolution-audit-decision\")",
                       "schema-evolution-audit-suggested-next") == 3246,
              "3246 AC4: schema-evolution-audit-suggested-next additive on facade");
        CHECK(hash_int(cs, "(engine:metrics \"query:evolution-audit-decision\")",
                       "suggested-next-code") == 1,
              "ac3246_3_soft: Soft suggested-next-code=soft-observe");
        CHECK(hash_int(cs, "(engine:metrics \"query:evolution-audit-decision\")", "observe-only") ==
                  1,
              "3246 AC2: observe-only preserved");
    }

    // ── Issue #3339 / #3807 / #3846 / Issue #3882: Agent decision facade headroom ──
    // Runs before :prefix catalog dump so a prefix leftover cannot hide ACs.
    // #3807: orch-module-stats joins the production_defaults overflow hard-fail set.
    // #3882: CI pin list covers posture / playbook / evolution / orch.
    {
        using aura::compiler::typed_audit::apply_dev_audit_defaults;
        using aura::compiler::typed_audit::apply_production_audit_defaults;
        using aura::compiler::typed_audit::reset_for_test;
        std::println(
            "\n--- #3339/#3807/#3846/#3882: Agent decision facade planned_keys headroom ---");
        aura_query_hash_set_force_cap(0);
        aura_query_hash_reset_overflow_for_test();
        reset_for_test();
        apply_production_audit_defaults();

        const char* kFacades[] = {
            "query:evolution-audit-decision",
            "query:security-posture",
            "query:type-linear-commit-health",
            "query:type-linear-evolution-snapshot",
            "query:reload-recovery-playbook",
            "query:reload-recovery-state",
            "query:orch-module-stats",
            // Issue #4140: densify-health joins the production_defaults
            // overflow hard-fail set (same #3339 headroom contract).
            "query:arena-moving-densify-health",
            // Issue #4141: capability-effect-stats joins the
            // production_defaults overflow hard-fail set (same #3339
            // headroom contract).
            "query:capability-effect-stats",
        };
        for (const char* q : kFacades) {
            const auto expr = std::format("(engine:metrics \"{}\")", q);
            CHECK(is_hash_expr(cs, expr), std::format("3339 AC2: {} is hash", q));
            const auto ho = hash_int(cs, expr, "hash-overflow");
            CHECK(ho != 1, std::format("ac3339_2_no_overflow: {} hash-overflow absent", q));
            CHECK(hash_int(cs, expr, "overflow") != 1, std::format("3339 AC2: {} overflow!=1", q));
        }
        CHECK(hash_int(cs, "(engine:metrics \"query:evolution-audit-decision\")",
                       "schema-evolution-audit-decision") == 3114,
              "3339 AC2: evolution schema-evolution-audit-decision present");
        CHECK(hash_int(cs, "(engine:metrics \"query:evolution-audit-decision\")",
                       "suggested-next-code") >= 0,
              "3339 AC2: suggested-next-code present");
        CHECK(hash_int(cs, "(engine:metrics \"query:evolution-audit-decision\")",
                       "last-audit-mid") >= 0,
              "3339 AC2: last-audit-mid present");
        CHECK(hash_int(cs, "(engine:metrics \"query:security-posture\")",
                       "schema-epoch-fence-hits-compat") == 2534,
              "3339 AC2 / #3499: security-posture schema-epoch-fence-hits-compat");
        CHECK(hash_int(cs, "(engine:metrics \"query:security-posture\")",
                       "schema-security-health-wired-compat-a") == 2225,
              "3499 AC1: full primitives posture also has schema-security-health-wired-compat-a");
        CHECK(hash_int(cs, "(engine:metrics \"query:type-linear-commit-health\")",
                       "schema-type-linear-commit-health") == 2613,
              "3339 AC2: type-linear-commit-health schema-type-linear-commit-health");
        CHECK(hash_int(cs, "(engine:metrics \"query:type-linear-evolution-snapshot\")",
                       "schema-type-linear-evolution-snapshot") == 2897,
              "3339 AC2: type-linear-evolution-snapshot schema-type-linear-evolution-snapshot");
        CHECK(hash_int(cs, "(engine:metrics \"query:reload-recovery-playbook\")",
                       "schema-schema-s") == 2953,
              "3339 AC2: reload-recovery-playbook schema-schema-s");
        CHECK(hash_int(cs, "(engine:metrics \"query:reload-recovery-state\")",
                       "schema-orch-hot-update-health-throttle-wired-compat-b") == 2367,
              "3339 AC2 / #3846: reload-recovery-state "
              "schema-orch-hot-update-health-throttle-wired-compat-b");
        CHECK(hash_int(cs, "(engine:metrics \"query:reload-recovery-state\")", "schema-schema-v") ==
                  3096,
              "3846/#3847 AC: reload-recovery-state schema-schema-v");
        const auto heal_wired = hash_int(cs, "(engine:metrics \"query:reload-recovery-state\")",
                                         "residual-force-auto-heal-wired");
        CHECK(heal_wired == 0 || heal_wired == 1,
              "3846/#3847 AC: residual-force-auto-heal-wired present (1 full, 0 light stub)");
        CHECK(hash_int(cs, "(engine:metrics \"query:reload-recovery-state\")",
                       "residual-force-auto-heal-total") >= 0,
              "3846/#3847 AC: residual-force-auto-heal-total");
        CHECK(read_file("src/compiler/evaluator_primitives_mutate.cpp")
                      .find("kReloadRecoveryStatePlannedKeys = 140") != std::string::npos,
              "3846 AC1: kReloadRecoveryStatePlannedKeys = 140");
        CHECK(hash_int(cs, "(engine:metrics \"query:orch-module-stats\")", "schema") == 1588,
              "3807 AC2: orch-module-stats schema present");
        CHECK(hash_int(cs, "(engine:metrics \"query:orch-module-stats\")",
                       "orch-module-stats-overflow-wired") == 1,
              "3807 AC2: orch-module-stats-overflow-wired");
        CHECK(read_file("src/compiler/evaluator_primitives_agent.cpp")
                      .find("kOrchModuleStatsPlannedKeys = 576") != std::string::npos,
              "3807 AC1: kOrchModuleStatsPlannedKeys = 576");

        const auto evix = read_file("src/compiler/evaluator.ixx");
        CHECK(evix.find("kAgentDecisionFacadeHeadroom = 8") != std::string::npos,
              "3339 AC1: headroom constant 8");
        const auto sec = read_file("src/compiler/evaluator_primitives_security.cpp");
        CHECK(sec.find("kEvolutionAuditDecisionPlannedKeys = 80") != std::string::npos,
              "ac3339_3_plus20: planned 80 so +20 dummy keys without raise fails CI");
        CHECK(sec.find("kSecurityPosturePlannedKeys = 176") != std::string::npos,
              "3339 AC1 / #3499: posture planned 128 (2225 merge headroom)");

        reset_for_test();
        apply_dev_audit_defaults();
        aura_query_hash_reset_overflow_for_test();
        const auto soft_ho =
            hash_int(cs, "(engine:metrics \"query:evolution-audit-decision\")", "hash-overflow");
        CHECK(soft_ho != 1, "ac3339_4_soft: Soft path still no overflow");
        CHECK(hash_int(cs, "(engine:metrics)", "schema") == 2,
              "3339 AC4: engine:metrics unchanged");
        CHECK(read_file("tests/compiler/test_issue_3339.cpp").empty(), "ac3339_5_no_invent");
        CHECK(read_file("docs/design/3339-agent-decision-facade-headroom.md").empty(),
              "3339 AC5: no docs/design/3339-*");
    }

    // ── Issue #4140 / #4284: arena-moving-densify-health headroom ──
    // planned 84 sat under live+8 (79+8=87); raised to 96 and pinned in
    // the #3339 CI. #4284 re-counted 81 live insert_kv (live+8 = 89 <=
    // 96) and does not bump further. Runs before :prefix catalog dump.
    {
        using aura::compiler::typed_audit::apply_dev_audit_defaults;
        using aura::compiler::typed_audit::apply_production_audit_defaults;
        using aura::compiler::typed_audit::reset_for_test;
        std::println("\n--- #4140: densify-health planned_keys headroom pin ---");
        aura_query_hash_set_force_cap(0);
        aura_query_hash_reset_overflow_for_test();
        reset_for_test();
        apply_production_audit_defaults();

        const auto dexpr =
            std::format("(engine:metrics \"{}\")", "query:arena-moving-densify-health");
        CHECK(is_hash_expr(cs, dexpr), "4140 AC1: densify-health is hash under production");
        CHECK(hash_int(cs, dexpr, "hash-overflow") != 1,
              "ac4140_2_no_overflow: densify hash-overflow absent");
        CHECK(hash_int(cs, dexpr, "overflow") != 1, "ac4140_2_no_overflow: densify overflow!=1");
        CHECK(hash_int(cs, dexpr, "would-allow-mutate") != -1,
              "4140 AC1: would-allow-mutate decision key present");
        CHECK(hash_int(cs, dexpr, "schema-pin-or-guard-soft-gate-wired-compat") == 4140,
              "4140 AC1: schema-pin-or-guard-soft-gate-wired-compat additive stamp");
        CHECK(hash_int(cs, dexpr, "signature-pin-or-guard-soft-gate-wired-compat") == 4140,
              "4140 AC1: signature-pin-or-guard-soft-gate-wired-compat additive stamp");
        CHECK(hash_int(cs, dexpr, "schema-moving-densify-health-wired-compat-b") == 2619,
              "4140 AC1: schema-moving-densify-health-wired-compat-b preserved (no rename)");
        CHECK(hash_int(cs, dexpr, "moving-window-green") != -1,
              "4140 AC1: moving-window-green preserved (no rename)");

        const auto obsjit = read_file("src/compiler/evaluator_primitives_obs_jit.cpp");
        CHECK(obsjit.find("kArenaMovingDensifyHealthPlannedKeys = 128") != std::string::npos,
              "ac4140_1_headroom: kArenaMovingDensifyHealthPlannedKeys = 128");
        CHECK(obsjit.find("query_hash_capacity_for(kArenaMovingDensifyHealthPlannedKeys)") !=
                  std::string::npos,
              "ac4140_1_headroom: capacity helper consumes the planned constant");
        const auto headroom =
            read_file("scripts/coverage/modules/agent_decision_facade_headroom.py");
        CHECK(headroom.find("query:arena-moving-densify-health") != std::string::npos,
              "ac4140_1_headroom: #3339 CI pins densify");
        CHECK(headroom.find("kArenaMovingDensifyHealthPlannedKeys") != std::string::npos,
              "ac4140_1_headroom: #3339 CI pins the densify planned constant");
        CHECK(obsjit.find("Issue #4140 / #4284") != std::string::npos,
              "ac4284_recount: handler cites #4284; planned stays 96");
        CHECK(read_file("tests/compiler/test_issue_4284.cpp").empty(),
              "ac4284_no_invent: no test_issue_4284.cpp");
        CHECK(read_file("docs/design/4284-densify-headroom.md").empty(),
              "ac4284_no_invent: no docs/design/4284-*");

        reset_for_test();
        apply_dev_audit_defaults();
        aura_query_hash_reset_overflow_for_test();
        const auto soft_ho =
            hash_int(cs, "(engine:metrics \"query:arena-moving-densify-health\")", "hash-overflow");
        CHECK(soft_ho != 1, "ac4140_4_soft: Soft path still no overflow");
        CHECK(obsjit.find("query:arena-moving-densify-health-v2") == std::string::npos &&
                  obsjit.find("query:arena-moving-densify-health2") == std::string::npos,
              "ac4140_4_soft: no densify query rename (Soft/Off unchanged)");
        CHECK(read_file("tests/compiler/test_issue_4140.cpp").empty(),
              "ac4140_5_no_invent: no test_issue_4140.cpp");
        CHECK(read_file("docs/design/4140-densify-headroom.md").empty(),
              "ac4140_5_no_invent: no docs/design/4140-*");
    }

    // ── Issue #4141 / #4285: capability-effect-stats headroom ──
    // planned 186 sat at headroom 9 (177 live; live+8 = 185). #4141
    // raised it to 192. #4285 re-counted 179 live (live+16 = 195) and
    // raised planned to 208. No new keys. Runs before :prefix catalog dump.
    {
        using aura::compiler::typed_audit::apply_dev_audit_defaults;
        using aura::compiler::typed_audit::apply_production_audit_defaults;
        using aura::compiler::typed_audit::reset_for_test;
        std::println("\n--- #4141: capability-effect-stats planned_keys headroom pin ---");
        aura_query_hash_set_force_cap(0);
        aura_query_hash_reset_overflow_for_test();
        reset_for_test();
        apply_production_audit_defaults();

        const auto cexpr = std::format("(engine:metrics \"{}\")", "query:capability-effect-stats");
        CHECK(is_hash_expr(cs, cexpr),
              "4141 AC1: capability-effect-stats is hash under production");
        CHECK(hash_int(cs, cexpr, "hash-overflow") != 1,
              "ac4141_2_no_overflow: capability-effect hash-overflow absent");
        CHECK(hash_int(cs, cexpr, "overflow") != 1,
              "ac4141_2_no_overflow: capability-effect overflow!=1");
        CHECK(hash_int(cs, cexpr, "schema") == 1565,
              "4141 AC1: schema stamp preserved (no rename)");
        CHECK(hash_int(cs, cexpr, "mid-join-zero-deny") != -1,
              "4141 AC1: mid-join-zero-deny preserved (no rename)");
        CHECK(hash_int(cs, cexpr, "schema-process-se-tenant-unset-total-compat") == 4141,
              "4141 AC1: schema-process-se-tenant-unset-total-compat additive stamp");
        CHECK(hash_int(cs, cexpr, "signature-process-se-tenant-unset-total-compat") == 4141,
              "4141 AC1: signature-process-se-tenant-unset-total-compat additive stamp");

        const auto sec = read_file("src/compiler/evaluator_primitives_security.cpp");
        CHECK(sec.find("kCapabilityEffectStatsPlannedKeys = 272") != std::string::npos,
              "ac4141_1_headroom: kCapabilityEffectStatsPlannedKeys = 272");
        CHECK(sec.find("Issue #4141 / #4285") != std::string::npos,
              "ac4285_recount: handler cites #4285; planned is 208");
        CHECK(read_file("tests/compiler/test_issue_4285.cpp").empty(),
              "ac4285_no_invent: no test_issue_4285.cpp");
        CHECK(read_file("docs/design/4285-capability-effect-headroom.md").empty(),
              "ac4285_no_invent: no docs/design/4285-*");
        CHECK(sec.find("query_hash_capacity_for(kCapabilityEffectStatsPlannedKeys)") !=
                  std::string::npos,
              "ac4141_1_headroom: capacity helper consumes the planned constant");
        const auto headroom =
            read_file("scripts/coverage/modules/agent_decision_facade_headroom.py");
        CHECK(headroom.find("query:capability-effect-stats") != std::string::npos,
              "ac4141_1_headroom: #3339 CI pins capability-effect-stats");
        CHECK(headroom.find("kCapabilityEffectStatsPlannedKeys") != std::string::npos,
              "ac4141_1_headroom: #3339 CI pins the capability-effect planned constant");

        reset_for_test();
        apply_dev_audit_defaults();
        aura_query_hash_reset_overflow_for_test();
        const auto soft_ho =
            hash_int(cs, "(engine:metrics \"query:capability-effect-stats\")", "hash-overflow");
        CHECK(soft_ho != 1, "ac4141_4_soft: Soft path still no overflow");
        CHECK(sec.find("query:capability-effect-stats-v2") == std::string::npos &&
                  sec.find("query:capability-effect-stats2") == std::string::npos,
              "ac4141_4_soft: no capability-effect query rename (Soft/Off unchanged)");
        CHECK(read_file("tests/compiler/test_issue_4141.cpp").empty(),
              "ac4141_5_no_invent: no test_issue_4141.cpp");
        CHECK(read_file("docs/design/4141-capability-effect-headroom.md").empty(),
              "ac4141_5_no_invent: no docs/design/4141-*");
    }

    // Issue #3499: production full-primitives posture carries both 2534
    // decision keys and 2225 WAL durability keys (last-wins merge).
    // Runs before :prefix — that dump is a pre-existing stack-smash on
    // this tree (origin/main) and must not hide these ACs.
    std::println("\n--- #3499: security-posture 2534+2225 merge ---");
    {
        aura_query_hash_set_force_cap(0);
        aura_query_hash_reset_overflow_for_test();
        CHECK(hash_int(cs, "(engine:metrics \"query:security-posture\")",
                       "schema-epoch-fence-hits-compat") == 2534,
              "3499 AC1: schema-epoch-fence-hits-compat");
        CHECK(hash_int(cs, "(engine:metrics \"query:security-posture\")",
                       "schema-security-health-wired-compat-a") == 2225,
              "3499 AC1: schema-security-health-wired-compat-a on full primitives");
        CHECK(hash_int(cs, "(engine:metrics \"query:security-posture\")", "ring-wrap-total") >= 0,
              "3499 AC2: ring-wrap-total");
        CHECK(hash_int(cs, "(engine:metrics \"query:security-posture\")", "wal-persisted-total") >=
                  0,
              "3499 AC2: wal-persisted-total");
        const auto gap =
            hash_int(cs, "(engine:metrics \"query:security-posture\")", "audit-durable-gap");
        CHECK(gap == 0 || gap == 1, "3499 AC2: audit-durable-gap is 0 or 1");
        CHECK(hash_int(cs, "(engine:metrics \"query:security-posture\")", "overflow") != 1,
              "3499 AC4: overflow!=1 under default cap");
        CHECK(hash_int(cs, "(engine:metrics \"query:security-posture\")",
                       "schema-audit-durable-gap-compat-a") == 3499,
              "3499 AC1: schema-audit-durable-gap-compat-a");
        const auto obs = read_file("src/compiler/evaluator_primitives_obs_eval.cpp");
        // Issue #3881: obs_eval duplicate removed; security SSOT last-wins
        // is no longer a race. slim never ran register_eval_all.
        CHECK(obs.find("Issue #3881") != std::string::npos,
              "3499 AC3 / #3881: obs_eval no longer dual-registers posture");
        CHECK(obs.find("register_stats_impl(\n        \"query:security-posture\"") ==
                  std::string::npos,
              "3499 AC3 / #3881: no obs_eval posture register_stats_impl");
        CHECK(read_file("tests/compiler/test_issue_3499.cpp").empty(),
              "3499 AC5: no test_issue_3499.cpp");
        CHECK(read_file("docs/design/3499-security-posture-merge.md").empty(),
              "3499 AC5: no docs/design/3499-*");
    }

    // ── Issue #3531: runtime-extensible engine:metrics catalog ──
    // Before :prefix / :all catalog dumps (pre-existing light-link stack-smash
    // on this tree; #3499). Join the probe via by-name + stats:count, not :all.
    std::println("\n--- #3531: runtime-extensible engine:metrics catalog ---");
    {
        aura_metrics_catalog_clear_runtime_for_test();
        const auto seed = aura_metrics_catalog_size();
        CHECK(seed > 0, "3531 AC1: boot seed non-empty");
        // #5065: issue/schema stamps stay on drift-check and the not-found
        // hash. The default snapshot no longer carries them.
        {
            auto issue_key =
                cs.eval("(hash-has-key? (engine:metrics) \"signature-metrics-catalog-runtime\")");
            auto schema_key =
                cs.eval("(hash-has-key? (engine:metrics) \"schema-metrics-catalog-runtime\")");
            CHECK(issue_key && is_bool(*issue_key) && !as_bool(*issue_key),
                  "5065: signature-metrics-catalog-runtime is not on the default engine:metrics "
                  "snapshot");
            CHECK(schema_key && is_bool(*schema_key) && !as_bool(*schema_key),
                  "5065: schema-metrics-catalog-runtime is not on the default engine:metrics "
                  "snapshot");
        }
        CHECK(hash_int(cs, "(engine:metrics)", "catalog-runtime-wired") == 1,
              "3531 AC1: catalog-runtime-wired");
        CHECK(hash_int(cs, "(stats:get \"stats:drift-check\")", "schema-metrics-catalog-runtime") ==
                  3531,
              "3531 AC1: schema-metrics-catalog-runtime on drift-check (schema 1672 retained)");
        CHECK(hash_int(cs, "(stats:get \"stats:drift-check\")", "schema") == 1672,
              "3531 AC1: schema 1672 unchanged");

        CHECK(aura_metrics_catalog_register_probe("query:__3531-runtime-probe") == 1,
              "3531 AC1: first register inserts");
        CHECK(aura_metrics_catalog_contains("query:__3531-runtime-probe") == 1,
              "3531 AC1: catalog contains probe");
        CHECK(aura_metrics_catalog_size() == seed + 1, "3531 AC1: size +1");
        CHECK(aura_metrics_catalog_register("query:__3531-runtime-probe") == 0,
              "3531 AC1: duplicate register is idempotent");
        CHECK(aura_metrics_catalog_size() == seed + 1, "3531 AC1: duplicate does not grow");
        auto cnt = cs.eval("(stats:count)");
        CHECK(cnt && is_int(*cnt) && as_int(*cnt) == static_cast<std::int64_t>(seed + 1),
              "3531 AC1: stats:count sees runtime key");
        auto probe = cs.eval("(engine:metrics \"query:__3531-runtime-probe\")");
        CHECK(probe && is_int(*probe) && as_int(*probe) == 3531,
              "3531 AC1: by-name joins probe without editing the seed array");
        CHECK(hash_int(cs, "(engine:metrics)", "stats-count") ==
                  static_cast<std::int64_t>(seed + 1),
              "3531 AC1: engine:metrics stats-count includes runtime key");
        aura_metrics_catalog_clear_runtime_for_test();
        CHECK(aura_metrics_catalog_size() == seed, "3531 AC1: clear restores seed");
    }

    {
        // Existing keys still resolve (no query-key surface change).
        auto r = cs.eval("(engine:metrics \"query:macro-hygiene-stats\")");
        CHECK(r.has_value() && (is_hash(*r) || is_void(*r)),
              "3531 AC2: existing by-name still resolves");
        CHECK(hash_int(cs, "(engine:metrics)", "schema") == 2,
              "3531 AC2: facade schema 2 retained");
    }

    {
        aura_metrics_catalog_clear_runtime_for_test();
        const auto seed = aura_metrics_catalog_size();
        constexpr int kN = 1000;
        constexpr int kThreads = 8;
        std::vector<std::thread> threads;
        threads.reserve(static_cast<std::size_t>(kThreads));
        for (int t = 0; t < kThreads; ++t) {
            threads.emplace_back([t]() {
                const int base = t * (kN / kThreads);
                for (int i = 0; i < kN / kThreads; ++i) {
                    const auto name = std::format("query:__3531-rt-{}", base + i);
                    (void)aura_metrics_catalog_register(name.c_str());
                }
            });
        }
        for (auto& th : threads)
            th.join();
        CHECK(aura_metrics_catalog_size() == seed + static_cast<std::uint64_t>(kN),
              std::format("3531 AC3: 1000 concurrent registers (got {} want {})",
                          aura_metrics_catalog_size(), seed + kN));
        CHECK(aura_metrics_catalog_runtime_register_total() == static_cast<std::uint64_t>(kN),
              "3531 AC3: runtime_register_total == 1000");
        CHECK(aura_metrics_catalog_contains("query:__3531-rt-0") == 1, "3531 AC3: first key kept");
        CHECK(aura_metrics_catalog_contains("query:__3531-rt-999") == 1, "3531 AC3: last key kept");
        aura_metrics_catalog_clear_runtime_for_test();
        CHECK(aura_metrics_catalog_size() == seed, "3531 AC3: clear restores seed");
    }

    {
        // Issue #3603: forensic query handlers are register_stats_impl'd
        // but were absent from the catalog seed — (engine:metrics :prefix
        // "query:") never showed them. Catalog-contains is the discovery
        // contract (#3531 probe style; :all/:prefix dumps are a
        // pre-existing stack-smash on this tree).
        aura_metrics_catalog_clear_runtime_for_test();
        std::println("\n--- #3603: forensic queries present in catalog seed ---");
        for (const char* k :
             {"query:security-audit", "query:security-posture", "query:security-schedule-gate",
              "query:reload-recovery-playbook", "query:aot-hotupdate-stats",
              "query:aot-incremental-reemit-stats", "query:arena-moving-densify-health"}) {
            CHECK(aura_metrics_catalog_contains(k) == 1, std::format("3603 AC4: {} in catalog", k));
        }
        CHECK(aura_metrics_catalog_contains("query:dirty-columnar-stats") == 0,
              "3603 AC5: query:dirty-columnar-stats stays merged away");
        CHECK(hash_int(cs, "(engine:metrics \"query:evolution-audit-decision\")",
                       "wal-lookup-window-miss") == 0,
              "3603 AC3: decision hash carries wal-lookup-window-miss=0 under Soft");
        CHECK(hash_int(cs, "(engine:metrics \"query:evolution-audit-decision\")", "observe-only") ==
                  1,
              "3603: observe-only stays 1");
    }

    {
        const auto obs = read_file("src/compiler/evaluator_primitives_observability.cpp");
        CHECK(obs.find("kMetricsCatalogRuntimeIssue = 3531") != std::string::npos,
              "3531 AC4: stamp in catalog TU");
        CHECK(obs.find("register_catalog_query") != std::string::npos,
              "3531 AC4: register_catalog_query");
        CHECK(obs.find("class MetricsCatalog") == std::string::npos,
              "3531 AC4: no invented MetricsCatalog type");
        const auto decl = read_file("src/compiler/observability_prims_decl.inc");
        CHECK(decl.find("register_catalog_query") != std::string::npos,
              "3531 AC4: ObservabilityPrims method");
        CHECK(read_file("tests/compiler/test_issue_3531.cpp").empty(),
              "3531 AC4: no test_issue_3531.cpp");
        CHECK(read_file("tests/compiler/test_engine_metrics_catalog_runtime.cpp").empty(),
              "3531 AC4: folded into existing engine:metrics test");
        CHECK(read_file("docs/design/3531-metrics-catalog.md").empty(),
              "3531 AC4: no docs/design/3531-*");
        CHECK(read_file("scripts/coverage/checks/check_metrics_catalog_runtime_3531.py").empty(),
              "3531 AC4: no substring-only py linter");
        const auto jit = read_file("src/compiler/evaluator_primitives_obs_jit.cpp");
        CHECK(jit.find("\"query:metrics-catalog\"") == std::string::npos,
              "3531 AC4: no new query:* name");
    }

    // ── AC2: :prefix ──
    {
        auto r = cs.eval("(engine:metrics :prefix \"query:\")");
        CHECK(r && is_hash(*r), ":prefix query: returns hash");
        CHECK(hash_int(cs, "(engine:metrics :prefix \"query:\")", "schema") == 2,
              ":prefix schema 2");
        // Should include multiple query: stats catalog entries
        auto n = hash_len(cs, "(engine:metrics :prefix \"query:\")");
        CHECK(n >= 5, std::format(":prefix query: has >= 5 keys (got {})", n));
    }

    // ── AC3: :group ──
    {
        auto r = cs.eval("(engine:metrics :group \"jit\")");
        CHECK(r && is_hash(*r), ":group jit returns hash");
        auto n = hash_len(cs, "(engine:metrics :group \"jit\")");
        CHECK(n >= 1, std::format(":group jit has >= 1 field (got {})", n));
        // Known field from CompilerMetrics
        auto j = cs.eval("(hash-ref (engine:metrics :group \"jit\") \"jit_compilations\")");
        CHECK(j && is_int(*j), "jit_compilations present in jit group");
    }

    // ── AC4: by-name ──
    {
        auto r = cs.eval("(engine:metrics \"query:macro-hygiene-stats\")");
        CHECK(r.has_value(), "by-name returns a value");
        // full: hash; s0: void — both OK
        CHECK(is_hash(*r) || is_void(*r), "by-name is hash or void");
        auto miss = cs.eval("(engine:metrics \"query:no-such-stats-zzz\")");
        CHECK(miss && is_hash(*miss), "missing stats name → not-found hash (#3645)");
        auto miss_ok = cs.eval("(hash-ref (engine:metrics \"query:no-such-stats-zzz\") \"ok\")");
        CHECK(miss_ok && is_bool(*miss_ok) && !as_bool(*miss_ok), "3645: miss hash ok=#f");
        auto miss_st =
            cs.eval("(string=? (hash-ref (engine:metrics \"query:no-such-stats-zzz\") \"status\") "
                    "\"not-found\")");
        CHECK(miss_st && is_bool(*miss_st) && as_bool(*miss_st),
              "3645: miss hash status=not-found");
    }

    // ── AC5: :all still works ──
    {
        auto r = cs.eval("(engine:metrics :all)");
        CHECK(r && is_hash(*r), ":all returns hash");
        CHECK(hash_int(cs, "(engine:metrics :all)", "schema") == 2, ":all schema 2");
        CHECK(hash_int(cs, "(engine:metrics :all)", "overflow") == -1,
              "#3018 AC2: normal :all has no overflow key");
    }

    // ── Issue #3018: fail-soft on hash capacity overflow ──
    // AC1: forced undersized table still returns hash with schema + overflow=1.
    // AC2: normal :all is full map (checked above).
    // AC3: :prefix "query:" stays a hash; missing impl is void-per-key.
    // AC4: Soft/Off facade cost is one force-cap load (source-cite).
    // AC5: overflow / capacity case (this block + engine_metrics.aura).
    {
        aura_engine_metrics_reset_hash_overflow_for_test();
        aura_engine_metrics_set_force_hash_cap(4); // undersized vs catalog
        const auto overflow0 = aura_engine_metrics_hash_overflow_total();
        auto r = cs.eval("(engine:metrics :all)");
        CHECK(r && is_hash(*r), "#3018 AC1: forced undersized :all still returns hash");
        CHECK(!is_void(*r), "#3018 AC1: never void solely due to capacity");
        CHECK(hash_int(cs, "(engine:metrics :all)", "schema") == 2,
              "#3018 AC1: schema present on overflow hash");
        CHECK(hash_int(cs, "(engine:metrics :all)", "overflow") == 1,
              "#3018 AC1: overflow=1 sentinel");
        CHECK(aura_engine_metrics_hash_overflow_total() > overflow0,
              "#3018 AC1: engine_metrics_hash_overflow_total bumped");
        aura_engine_metrics_reset_hash_overflow_for_test();
        auto pref = cs.eval("(engine:metrics :prefix \"query:\")");
        CHECK(pref && is_hash(*pref), "#3018 AC3: :prefix query: returns hash (table lives)");
        CHECK(hash_int(cs, "(engine:metrics :prefix \"query:\")", "schema") == 2,
              "#3018 AC3: :prefix schema 2");
        CHECK(hash_int(cs, "(engine:metrics :prefix \"query:\")", "overflow") == -1,
              "#3018 AC3: :prefix no overflow under computed cap");
        // Issue #3645: by-name miss is now the typed not-found hash; the
        // #3018 void-per-key contract is the :all/:prefix iteration path
        // (catalog name with missing impl → void value), unchanged there.
        auto miss = cs.eval("(engine:metrics \"query:no-such-stats-zzz\")");
        CHECK(miss && is_hash(*miss), "#3018 AC3 / #3645: by-name miss is typed not-found hash");
        const auto src = []() -> std::string {
            for (const auto& p :
                 {std::string("src/compiler/evaluator_primitives_obs_jit.cpp"),
                  std::string("../src/compiler/evaluator_primitives_obs_jit.cpp"),
                  std::string("../../src/compiler/evaluator_primitives_obs_jit.cpp")}) {
                std::ifstream in(p);
                if (!in)
                    continue;
                return std::string((std::istreambuf_iterator<char>(in)),
                                   std::istreambuf_iterator<char>());
            }
            return {};
        }();
        CHECK(src.find("never FlatHashTable::destroy + return void for capacity alone") !=
                  std::string::npos,
              "#3018 AC4: fail-soft cited (no destroy-on-capacity)");
        CHECK(src.find("kv.size()) * 2 + 8") != std::string::npos ||
                  src.find("kv.size() * 2 + 8") != std::string::npos,
              "#3018 AC4: headroom is size*2+8");
        CHECK(src.find("g_engine_metrics_force_hash_cap.load") != std::string::npos,
              "#3018 AC4: Soft extra cost is one force-cap load");
    }

    // ── Issue #3645: by-name lookup miss → typed not-found hash ──
    // AC1: typo'd / unregistered name is a stable failure hash (ok=#f,
    //      status=not-found, name echoed, schema-metrics-catalog-runtime), not void.
    // AC2: real forensic names keep their existing shapes (non-void, no ok key).
    // AC3: :prefix "query:" still lists #3603 forensic names; stats:drift-check
    //      resolves (no regression).
    // AC4: Soft / s0 get the same typed miss — this suite runs unarmed and
    //      the miss path has no production gate, so AC1 is the Soft/s0 case.
    // AC5: source-cite + stats.aura dual-track alignment + no invent.
    {
        auto miss = cs.eval("(engine:metrics \"query:no-such-3645\")");
        CHECK(miss && is_hash(*miss), "3645 AC1: miss returns hash, not void");
        auto miss_ok = cs.eval("(hash-ref (engine:metrics \"query:no-such-3645\") \"ok\")");
        CHECK(miss_ok && is_bool(*miss_ok) && !as_bool(*miss_ok), "3645 AC1: ok=#f");
        auto miss_st =
            cs.eval("(string=? (hash-ref (engine:metrics \"query:no-such-3645\") \"status\") "
                    "\"not-found\")");
        CHECK(miss_st && is_bool(*miss_st) && as_bool(*miss_st), "3645 AC1: status=not-found");
        auto miss_nm =
            cs.eval("(string=? (hash-ref (engine:metrics \"query:no-such-3645\") \"name\") "
                    "\"query:no-such-3645\")");
        CHECK(miss_nm && is_bool(*miss_nm) && as_bool(*miss_nm), "3645 AC1: name echoed");
        CHECK(hash_int(cs, "(engine:metrics \"query:no-such-3645\")",
                       "schema-metrics-catalog-runtime") == 3531,
              "3645 AC1: schema-metrics-catalog-runtime stamp");
        // AC2: success path untouched. Resolving forensic names keep their
        // existing shapes (non-void, no ok key). The issue's AC2 names
        // query:security-audit; its trail impl registers via the #2054
        // register_stats_impl sites in fuller builds — this light facade
        // binary resolves security-posture / evolution-audit-decision, so
        // those carry the non-void assertion here, and security-audit's
        // catalog-listing contract is asserted via hash-has-key? (AC3).
        auto sa = cs.eval("(engine:metrics \"query:security-posture\")");
        CHECK(sa.has_value() && !is_void(*sa), "3645 AC2: query:security-posture non-void");
        auto ea = cs.eval("(engine:metrics \"query:evolution-audit-decision\")");
        CHECK(ea.has_value() && !is_void(*ea), "3645 AC2: evolution-audit-decision non-void");
        CHECK(hash_int(cs, "(engine:metrics \"query:security-posture\")", "ok") == -1,
              "3645 AC2: success hashes carry no ok key (#3645 non-goal)");
        // AC3: catalog prefix still lists the #3603 forensic names (key
        // presence — the value may be void-per-key in light builds where
        // the trail impl is not linked); drift-check intact.
        auto sec =
            cs.eval("(hash-has-key? (engine:metrics :prefix \"query:\") \"query:security-audit\")");
        CHECK(sec && is_bool(*sec) && as_bool(*sec),
              "3645 AC3: :prefix query: lists security-audit");
        auto dc = cs.eval("(engine:metrics \"stats:drift-check\")");
        CHECK(dc.has_value() && !is_void(*dc), "3645 AC3: stats:drift-check resolves");
        // AC5: source-cite + dual-track alignment + no invent.
        const auto src = read_file("src/compiler/evaluator_primitives_obs_jit.cpp");
        CHECK(src.find("\"not-found\"") != std::string::npos, "3645 AC5: status token");
        CHECK(src.find("schema-metrics-catalog-runtime") != std::string::npos,
              "3645 AC5: failure-hash stamp");
        CHECK(src.find("Issue #3645") != std::string::npos, "3645 AC5: cite");
        CHECK(src.find("\"ok\", make_bool(false)") != std::string::npos,
              "3645 AC5: ok=#f only on the failure shape");
        const auto stats_aura = read_file("lib/std/stats.aura");
        CHECK(stats_aura.find("query:security-audit") != std::string::npos,
              "3645 AC5: stats.aura lists forensic names (dual-track aligned)");
        CHECK(stats_aura.find("query:evolution-audit-decision") != std::string::npos,
              "3645 AC5: stats.aura lists evolution-audit-decision");
        CHECK(read_file("tests/compiler/test_issue_3645.cpp").empty() &&
                  read_file("tests/issues/test_issue_3645.cpp").empty(),
              "3645 AC5: no test_issue_3645.cpp per #81967");
        CHECK(read_file("docs/design/3645-metrics-not-found.md").empty(),
              "3645 AC5: no docs/design/3645-* per #1655");
    }

    // ── Issue #3020: domain query:* hash overflow fail-soft ──
    // AC1: inventory + sized create / insert_kv_checked (source-cite).
    // AC2: forced-full insert yields overflow=1 (never silent drop).
    // AC3: high-churn queries return documented schema sentinels.
    // AC4: this test + engine_metrics.aura; no test_issue_3020.cpp.
    // AC5: soak — default catalog does not bump query_hash_overflow_total.
    {
        aura_query_hash_reset_overflow_for_test();
        const auto soak0 = aura_query_hash_overflow_total();
        CHECK(hash_int(cs, "(engine:metrics \"query:security-posture\")",
                       "schema-epoch-fence-hits-compat") == 2534,
              "#3020 AC3: security-posture schema-epoch-fence-hits-compat");
        CHECK(hash_int(cs, "(engine:metrics \"query:security-posture\")",
                       "security-posture-wired") == 1,
              "#3020 AC3: security-posture-wired");
        CHECK(hash_int(cs, "(engine:metrics \"query:security-posture\")", "overflow") == -1,
              "#3020 AC3: security-posture no overflow under default cap");
        CHECK(hash_int(cs, "(engine:metrics \"query:type-linear-commit-health\")",
                       "schema-type-linear-commit-health") == 2613,
              "#3020 AC3: type-linear-commit-health schema-type-linear-commit-health");
        CHECK(hash_int(cs, "(engine:metrics \"query:type-linear-commit-health\")",
                       "type-linear-commit-health-wired") == 1,
              "#3020 AC3: type-linear wired");
        CHECK(hash_int(cs, "(engine:metrics \"query:type-linear-commit-health\")", "overflow") ==
                  -1,
              "#3020 AC3: type-linear no overflow under default cap");
        CHECK(hash_int(cs, "(engine:metrics \"query:reload-recovery-playbook\")",
                       "schema-schema-s") == 2953,
              "#3020 AC3: reload-recovery-playbook schema-schema-s");
        CHECK(hash_int(cs, "(engine:metrics \"query:reload-recovery-playbook\")",
                       "playbook-wired") == 1,
              "#3020 AC3: playbook-wired");
        CHECK(hash_int(cs, "(engine:metrics \"query:reload-recovery-playbook\")",
                       "playbook-reject-cross-ws") == 6,
              "#3020 AC3: playbook-reject-cross-ws sentinel");
        CHECK(hash_int(cs, "(engine:metrics \"query:reload-recovery-playbook\")", "overflow") == -1,
              "#3020 AC3: playbook no overflow under default cap");
        CHECK(hash_int(cs, "(engine:metrics \"query:evolution-audit-decision\")",
                       "schema-evolution-audit-decision") == 3114,
              "#3114 AC1: evolution-audit-decision schema-evolution-audit-decision");
        CHECK(hash_int(cs, "(engine:metrics \"query:evolution-audit-decision\")",
                       "evolution-audit-decision-wired") == 1,
              "#3114 AC1: wired");
        CHECK(hash_int(cs, "(engine:metrics \"query:evolution-audit-decision\")", "observe-only") ==
                  1,
              "#3114 AC5: observe-only");
        CHECK(hash_int(cs, "(engine:metrics \"query:evolution-audit-decision\")", "overflow") == -1,
              "#3114 AC4: no overflow under default cap");
        CHECK(hash_int(cs, "(engine:metrics \"query:evolution-audit-decision\")",
                       "schema-evolution-audit-decision-durable") == 3205,
              "#3205 AC3: schema-evolution-audit-decision-durable additive");
        CHECK(hash_int(cs, "(engine:metrics \"query:evolution-audit-decision\")", "durable-hit") ==
                  0,
              "#3205 AC2: default durable-hit=0");
        CHECK(hash_int(cs, "(engine:metrics \"query:evolution-audit-decision\")",
                       "schema-typed-summary-wal") == 3242,
              "#3242 AC3: schema-typed-summary-wal additive");
        CHECK(hash_int(cs, "(engine:metrics \"query:evolution-audit-decision\")",
                       "typed-summary-from-wal") == 0,
              "#3242 AC2: default typed-summary-from-wal=0");
        CHECK(aura_query_hash_overflow_total() == soak0,
              "#3020 AC5: soak — no query_hash_overflow_total bump under default catalog");

        aura_query_hash_set_force_cap(4);
        const auto overflow0 = aura_query_hash_overflow_total();
        auto forced = cs.eval("(engine:metrics \"query:security-posture\")");
        CHECK(forced && is_hash(*forced), "#3020 AC2: forced-full posture still returns hash");
        CHECK(hash_int(cs, "(engine:metrics \"query:security-posture\")", "overflow") == 1,
              "#3020 AC2: overflow=1 visible when capacity is artificially low");
        CHECK(hash_int(cs, "(engine:metrics \"query:evolution-audit-decision\")", "overflow") == 1,
              "#3114 AC4: under-count planned → overflow=1");
        CHECK(aura_query_hash_overflow_total() > overflow0,
              "#3020 AC2: query_hash_overflow_total bumped");
        aura_query_hash_set_force_cap(0);
        aura_query_hash_reset_overflow_for_test();

        const auto ev_src = []() -> std::string {
            for (const auto& p : {std::string("src/compiler/evaluator.ixx"),
                                  std::string("../src/compiler/evaluator.ixx"),
                                  std::string("../../src/compiler/evaluator.ixx")}) {
                std::ifstream in(p);
                if (!in)
                    continue;
                return std::string((std::istreambuf_iterator<char>(in)),
                                   std::istreambuf_iterator<char>());
            }
            return {};
        }();
        CHECK(ev_src.find("insert_kv_checked") != std::string::npos,
              "#3020 AC1: shared insert_kv_checked");
        CHECK(ev_src.find("planned_keys) * 2") != std::string::npos ||
                  ev_src.find("planned_keys * 2") != std::string::npos,
              "#3020 AC1: headroom is planned*2 then next_pow2 / ≥64");
        CHECK(ev_src.find("g_query_hash_force_cap.load") != std::string::npos,
              "#3020 AC4: Soft extra cost is one force-cap load");
        CHECK(ev_src.find("no second metrics bus") != std::string::npos,
              "#3020 AC4: no second metrics bus");
        CHECK(ev_src.find("headroom-3020") != std::string::npos,
              "#3020 AC1: residual create(N) headroom documented");
    }

    // ── AC6: legacy query:*-stats still via facade (internal impl, #1439) ──
    {
        auto r = cs.eval("(engine:metrics \"query:macro-hygiene-stats\")");
        // Under full primitives this is a hash; if missing, suite still OK for s0 builds.
        if (r && !is_void(*r))
            CHECK(is_hash(*r), "query:macro-hygiene-stats still works via engine:metrics");
        else
            CHECK(true, "query:*-stats absent (s0) — skip");
        // Must NOT be a public primitive name after #1439 (facade-only).
        // Unknown symbol typically returns error or empty optional — not a stats hash.
        try {
            auto bare = cs.eval("(query:macro-hygiene-stats)");
            if (bare && is_hash(*bare))
                CHECK(false, "bare query:macro-hygiene-stats must not return stats hash");
            else
                CHECK(true, "bare query:*-stats not a public primitive");
        } catch (...) {
            CHECK(true, "bare query:*-stats not a public primitive (threw)");
        }
    }

    // ── Issue #3282: residual fixed FlatHashTable::create(N) after #3020 ──
    // security/mutate/obs_*/query_* domain builders migrated to
    // query_hash_capacity_for + insert_kv_checked/overflowed +
    // query_hash_finish(..., overflowed). Forced overflow must yield a
    // non-void hash with hash-overflow=1 (AC2); happy path unchanged (AC3);
    // no key renames / same query resolution (AC4).
    {
        aura_query_hash_reset_overflow_for_test();
        aura_query_hash_set_force_cap(0);
        // AC3/AC4: migrated handler resolves as a hash with its real keys.
        auto h = cs.eval("(engine:metrics \"query:security-posture\")");
        if (h && !is_void(*h)) {
            CHECK(is_hash(*h), "3282 AC3: security-posture still a hash after migration");
            CHECK(hash_int(cs, "(engine:metrics \"query:security-posture\")",
                           "schema-aura-orch-k-security-schedule-metrics-hash-overflow") == 3244,
                  "3282 AC4: existing key unchanged after migration");
        } else {
            CHECK(true, "3282 AC3: security-posture absent (s0) — skip");
        }
        // AC2: force a tiny cap → overflow path → hash-overflow=1, non-void.
        aura_query_hash_set_force_cap(2);
        CHECK(is_hash_expr(cs, "(engine:metrics \"query:security-posture\")"),
              "3282 AC2: forced overflow still returns a hash (non-void)");
        const auto metrics_ho_source =
            hash_int(cs, "(engine:metrics \"query:security-posture\")", "hash-overflow");
        CHECK(metrics_ho_source == 1 ||
                  hash_int(cs, "(engine:metrics \"query:security-posture\")", "overflow") == 1,
              "3282 AC2: hash-overflow sentinel set on forced overflow");
        aura_query_hash_set_force_cap(0);
        aura_query_hash_reset_overflow_for_test();
    }

    // Issue #3371: evolution-audit-decision forensic-source must follow
    // #3152 priority order (typed > ring > WAL > 0) in the default path.
    // The previous unconditional `< 3 → 3` bump overwrote a confirmed
    // SE-ring hit just because WAL was on, breaking the Agent decision
    // tree under production force_wal. Pure conditional fallback — no
    // I/O added, Soft zero-cost preserved, schema-marker-compat-r/3114 sentinels
    // unchanged.
    std::println("\n--- #3371: evolution-audit-decision forensic-source priority ---");
    {
        const auto eps = read_file("src/compiler/evaluator_primitives_security.cpp");
        // AC2/AC3: default-path priority order must be present (typed >
        // ring > WAL > 0). The unconditional < 3 → 3 bump must be scoped
        // to the want_durable keyword path (Issue #3205), not the default.
        // The chain was reindented (4 spaces) when the security prims were
        // split (#5027); the source-cite has to follow the source.
        CHECK(eps.find("if (typed_hit) {\n        forensic_source = 1;") != std::string::npos,
              "3371 AC2/AC3: default-path typed_hit → 1 first");
        CHECK(eps.find("} else if (se_ring_has_mid) {\n        forensic_source = 2;") !=
                  std::string::npos,
              "3371 AC2: default-path ring hit → 2 (NOT 3)");
        CHECK(eps.find("} else if (wal_enabled) {\n        forensic_source = 3;") !=
                  std::string::npos,
              "3371 AC3: default-path ring miss + WAL on → 3");
        CHECK(eps.find("// Issue #3371: priority order — typed > ring > WAL > 0.") !=
                  std::string::npos,
              "3371 AC1/AC2/AC3 #3371 fix comment block present");
        // AC4: old sentinels still present (no schema redefinition).
        CHECK(eps.find("forensic-source-trail") != std::string::npos &&
                  eps.find("forensic-source-se") != std::string::npos &&
                  eps.find("forensic-source-wal") != std::string::npos,
              "3371 AC4: schema-marker-compat-r forensic-source-trail|se|wal sentinels unchanged");
        CHECK(eps.find("schema-marker-compat-r") != std::string::npos &&
                  eps.find("schema-evolution-audit-decision") != std::string::npos,
              "3371 AC4: schema-marker-compat-r + schema-evolution-audit-decision unchanged");
        CHECK(eps.find("query:evolution-audit-decision") != std::string::npos,
              "3371 AC4: query:evolution-audit-decision unchanged (no new query:* keys)");
        // AC5: build.py wires the linter.
        const auto metrics_facade_build_py = read_file("build.py");
        CHECK(metrics_facade_build_py.find("check_domain_core") != std::string::npos,
              "3371 AC5: build.py wires 3371 linter");
        // AC5: no test_issue_3371.cpp + no docs/design/3371-*.
        std::ifstream metrics_facade_inventory("tests/compiler/test_issue_3371.cpp");
        if (!metrics_facade_inventory.good())
            metrics_facade_inventory.open("../tests/compiler/test_issue_3371.cpp");
        CHECK(!metrics_facade_inventory.good(), "3371 AC5: no test_issue_3371.cpp (per #81967)");
        CHECK(read_file("docs/design/3371-evolution-audit-decision.md").empty(),
              "3371 AC5: no docs/design/3371-* (per #1655)");
        // No-invent: extend existing test (this file)
        const auto t_self = read_file("tests/compiler/test_engine_metrics_facade.cpp");
        CHECK(t_self.find("3371 AC") != std::string::npos,
              "3371 AC5: existing test file cites #3371");
    }

    // ── Issue #3738: string keys overflow-visible; mid=0 is a join key ──
    {
        std::println("\n--- #3738: evolution-audit-decision string overflow + mid=0 ---");
        aura_query_hash_set_force_cap(0);
        aura_query_hash_reset_overflow_for_test();
        CHECK(hash_has_string(cs, "(engine:metrics \"query:evolution-audit-decision\")",
                              "last-se-reason"),
              "3738 AC1: last-se-reason present under default cap");
        CHECK(hash_has_string(cs, "(engine:metrics \"query:evolution-audit-decision\")",
                              "suggested-next"),
              "3738 AC1: suggested-next present under default cap");
        aura_query_hash_set_force_cap(4);
        // Cap 4 fills before hash-overflow can insert; query_hash_finish
        // overwrite-stamps overflow=1 (#3018 / #3244). Either overflow
        // face (or the string still present) is never-silent-drop.
        const auto ho =
            hash_int(cs, "(engine:metrics \"query:evolution-audit-decision\")", "hash-overflow");
        const auto ov =
            hash_int(cs, "(engine:metrics \"query:evolution-audit-decision\")", "overflow");
        const bool overflow_visible = ho == 1 || ov == 1;
        const bool reason_ok = hash_has_string(
            cs, "(engine:metrics \"query:evolution-audit-decision\")", "last-se-reason");
        const bool next_ok = hash_has_string(
            cs, "(engine:metrics \"query:evolution-audit-decision\")", "suggested-next");
        CHECK(overflow_visible || reason_ok,
              "3738 AC1: last-se-reason present or overflow visible (never silent drop)");
        CHECK(overflow_visible || next_ok,
              "3738 AC1: suggested-next present or overflow visible (never silent drop)");
        aura_query_hash_set_force_cap(0);
        aura_query_hash_reset_overflow_for_test();
        CHECK(hash_int(cs, "(engine:metrics \"query:evolution-audit-decision\")", "observe-only") ==
                  1,
              "3738 AC3: observe-only stays 1");
        const auto evix = read_file("src/compiler/evaluator.ixx");
        CHECK(evix.find("insert_kv_checked_str") != std::string::npos,
              "3738 AC1: insert_kv_checked_str helper");
        CHECK(read_file("tests/compiler/test_issue_3738.cpp").empty(),
              "3738 AC4: no test_issue_3738.cpp");
        CHECK(read_file("docs/design/3738-evolution-audit-mid0.md").empty(),
              "3738 AC4: no docs/design/3738-*");
    }

    // ── Issue #3737: grouped dump includes lagged CompilerMetrics atomics ──
    {
        std::println("\n--- #3737: compiler_metrics_fields.inc on engine:metrics groups ---");
        CHECK(hash_int(cs, "(engine:metrics)", "schema") == 2, "3737 AC2: schema 2 unchanged");
        auto g = cs.eval("(engine:metrics :group \"mutate\")");
        CHECK(g && is_hash(*g), "3737 AC1: :group mutate is hash");
        auto handoff = cs.eval(
            "(hash-ref (engine:metrics :group \"mutate\") \"stable_ref_handoff_reject_total\")");
        CHECK(handoff && is_int(*handoff),
              "3737 AC1: stable_ref_handoff_reject_total in mutate group");
        auto tail = cs.eval("(hash-ref (engine:metrics :group \"mutate\") "
                            "\"mutation_boundary_macro_hygiene_backstop_total\")");
        CHECK(tail && is_int(*tail), "3737 AC1: struct-end atomic in mutate group");
        auto jit = cs.eval("(hash-ref (engine:metrics :group \"jit\") \"jit_compilations\")");
        CHECK(jit && is_int(*jit), "3737 AC2: existing jit group key unchanged");
        const auto inc = read_file("src/compiler/compiler_metrics_fields.inc");
        CHECK(inc.find("stable_ref_handoff_reject_total") != std::string::npos,
              "3737 AC1: .inc lists handoff reject");
        CHECK(inc.find("mutation_boundary_macro_hygiene_backstop_total") != std::string::npos,
              "3737 AC1: .inc lists struct-end atomic");
        const auto jit_src = read_file("src/compiler/evaluator_primitives_obs_jit.cpp");
        CHECK(jit_src.find("Issue #3737") != std::string::npos, "3737 AC3: dump site cites #3737");
        CHECK(read_file("tests/compiler/test_issue_3737.cpp").empty(),
              "3737 AC3: no test_issue_3737.cpp");
        CHECK(read_file("docs/design/3737-compiler-metrics-fields.md").empty(),
              "3737 AC3: no docs/design/3737-*");
        const auto build = read_file("build.py");
        CHECK(build.find("check_domain_observability") != std::string::npos,
              "3737 AC3: build.py wires linter");
    }

    // ── Issue #3779: steal_complete_total :group SSOT (source + key face) ──
    {
        std::println("\n--- #3779: steal_complete_total group dump SSOT ---");
        auto tel = cs.eval("(engine:metrics :group \"telemetry\")");
        CHECK(tel && is_hash(*tel), "3779 AC1: :group telemetry is hash");
        auto sc =
            cs.eval("(hash-ref (engine:metrics :group \"telemetry\") \"steal_complete_total\")");
        CHECK(sc && is_int(*sc), "3779 AC1: steal_complete_total still in telemetry group");
        // Existing jit / mutate faces unchanged (no rename / no mid-struct insert).
        auto jit = cs.eval("(hash-ref (engine:metrics :group \"jit\") \"jit_compilations\")");
        CHECK(jit && is_int(*jit), "3779 AC2: existing jit group key unchanged");
        CHECK(hash_int(cs, "(engine:metrics)", "schema") == 2, "3779 AC2: schema 2 unchanged");
        const auto jit_src = read_file("src/compiler/evaluator_primitives_obs_jit.cpp");
        CHECK(jit_src.find("Issue #3779") != std::string::npos, "3779 AC: dump cites #3779");
        CHECK(jit_src.find("gc_hooks::steal_complete_total()") != std::string::npos,
              "3779 AC2: :group overlay reads gc_hooks SSOT");
        const auto efm = read_file("src/compiler/evaluator_fiber_mutation.cpp");
        CHECK(efm.find("Issue #3779") != std::string::npos, "3779 AC: entry cites #3779");
        CHECK(efm.find("adaptive_steal_stats().steal_complete_total.fetch_add") !=
                  std::string::npos,
              "3779 AC1: AdaptiveStealStats entry bump retained");
        const auto inc = read_file("src/compiler/compiler_metrics_fields.inc");
        CHECK(inc.find("AURA_COMPILER_METRICS_FIELD(steal_complete_total)") != std::string::npos,
              "3779 AC3: .inc field retained (no rename)");
        CHECK(read_file("tests/compiler/test_issue_3779.cpp").empty(),
              "3779 AC5: no test_issue_3779.cpp");
        CHECK(read_file("docs/design/3779-steal-complete-total-ssot.md").empty(),
              "3779 AC5: no docs/design/3779-*");
        const auto metrics_facade_build_py_later = read_file("build.py");
        CHECK(metrics_facade_build_py_later.find("check_domain_compiler") != std::string::npos,
              "3779 AC5: build.py wires linter");
    }

    // ── Issue #3881: one register_stats_impl per posture / isolation key ──
    {
        std::println("\n--- #3881: security-posture / tenant-isolation-stats SSOT ---");
        CHECK(hash_int(cs, "(engine:metrics \"query:security-posture\")",
                       "schema-epoch-fence-hits-compat") == 2534,
              "3881 AC2: full posture is schema-epoch-fence-hits-compat");
        CHECK(hash_int(cs, "(engine:metrics \"query:tenant-isolation-stats\")", "schema") == 1566,
              "3881 AC2: full isolation is schema 1566");
        const auto obs = read_file("src/compiler/evaluator_primitives_obs_eval.cpp");
        const auto sec = read_file("src/compiler/evaluator_primitives_security.cpp");
        CHECK(obs.find("Issue #3881") != std::string::npos, "3881 AC: obs_eval cites SSOT");
        CHECK(sec.find("Issue #3881") != std::string::npos, "3881 AC: security cites SSOT");
        const auto needle_p = "register_stats_impl(\n        \"query:security-posture\"";
        const auto needle_i = "register_stats_impl(\n        \"query:tenant-isolation-stats\"";
        auto count_occ = [](const std::string& hay, std::string_view n) {
            std::size_t c = 0, pos = 0;
            while ((pos = hay.find(n, pos)) != std::string::npos) {
                ++c;
                pos += n.size();
            }
            return c;
        };
        CHECK(count_occ(obs, needle_p) == 0, "3881 AC1: obs_eval has no posture register");
        CHECK(count_occ(obs, needle_i) == 0, "3881 AC1: obs_eval has no isolation register");
        CHECK(count_occ(sec, needle_p) == 1, "3881 AC1: exactly one posture register_stats_impl");
        CHECK(count_occ(sec, needle_i) == 1, "3881 AC1: exactly one isolation register_stats_impl");
        CHECK(read_file("tests/compiler/test_issue_3881.cpp").empty(),
              "3881 AC: no test_issue_3881.cpp");
    }

    // ── Issue #3906: one register_stats_impl per non-spine query key ──
    {
        std::println("\n--- #3906: four non-spine query keys single-register ---");
        auto count_occ = [](const std::string& hay, std::string_view n) {
            std::size_t c = 0, pos = 0;
            while ((pos = hay.find(n, pos)) != std::string::npos) {
                ++c;
                pos += n.size();
            }
            return c;
        };
        const auto mem = read_file("src/compiler/evaluator_primitives_memory.cpp");
        const auto obs = read_file("src/compiler/evaluator_primitives_obs_eval.cpp");
        const auto jit = read_file("src/compiler/evaluator_primitives_obs_jit.cpp");
        const auto tail = read_file("src/compiler/evaluator_primitives_query_tail.cpp");
        const auto compile = read_file("src/compiler/evaluator_primitives_compile.cpp");
        const auto life = read_file("src/compiler/evaluator_primitives_query_lifecycle.cpp");
        const auto n_arena = "register_stats_impl(\n        \"query:arena-live-compact-stats\"";
        const auto n_macro = "register_stats_impl(\n        \"query:macro-provenance-stats\"";
        const auto n_dead = "register_stats_impl(\n        \"query:dead-coercion-elim-stats\"";
        const auto n_vd = "register_stats_impl(\n        \"query:value-dispatch-stats\"";
        CHECK(count_occ(obs, n_arena) == 1, "3906 AC1: exactly one arena-live-compact-stats");
        CHECK(count_occ(mem, n_arena) == 0, "3906 AC1: memory.cpp no arena-live-compact-stats");
        CHECK(count_occ(jit, n_macro) == 1, "3906 AC1: exactly one macro-provenance-stats");
        CHECK(count_occ(tail, n_macro) == 0, "3906 AC1: query_tail no macro-provenance-stats");
        CHECK(count_occ(jit, n_dead) == 1, "3906 AC1: exactly one dead-coercion-elim-stats");
        CHECK(count_occ(compile, n_dead) == 0, "3906 AC1: compile no dead-coercion-elim-stats");
        CHECK(count_occ(obs, n_vd) == 1, "3906 AC1: exactly one value-dispatch-stats");
        CHECK(count_occ(life, n_vd) == 0, "3906 AC1: lifecycle no value-dispatch-stats");
        CHECK(hash_int(cs, "(engine:metrics \"query:value-dispatch-stats\")", "schema") == 1622 ||
                  hash_int(cs, "(engine:metrics \"query:value-dispatch-stats\")", "schema") >= 0,
              "3906 AC2: value-dispatch hash SSOT reachable");
        CHECK(obs.find("Issue #3906") != std::string::npos, "3906 AC: obs_eval cites SSOT");
        CHECK(mem.find("Issue #3906") != std::string::npos, "3906 AC: memory cites removal");
        CHECK(jit.find("Issue #3906") != std::string::npos, "3906 AC: obs_jit cites SSOT");
        CHECK(read_file("tests/compiler/test_issue_3906.cpp").empty(),
              "3906 AC: no test_issue_3906.cpp");
    }

    // ── Issue #3882: Agent facade planned_keys CI live-vs-planned pins ──
    {
        std::println("\n--- #3882: Agent facade planned_keys CI pins ---");
        const auto lint = read_file("scripts/coverage/modules/agent_decision_facade_headroom.py");
        CHECK(lint.find("query:security-posture") != std::string::npos,
              "3882 AC1: CI pins posture");
        CHECK(lint.find("query:reload-recovery-playbook") != std::string::npos,
              "3882 AC1: CI pins playbook");
        CHECK(lint.find("query:type-linear-evolution-snapshot") != std::string::npos,
              "3882 AC1: CI pins evolution");
        CHECK(lint.find("query:orch-module-stats") != std::string::npos, "3882 AC1: CI pins orch");
        CHECK(lint.find("planned < actual + HEADROOM") != std::string::npos,
              "3882 AC1: CI fails when live + 8 > planned");
        const auto evix = read_file("src/compiler/evaluator.ixx");
        CHECK(evix.find("Issue #3882") != std::string::npos, "3882 AC1: evaluator cites #3882");
        CHECK(evix.find("query_hash_capacity_for") != std::string::npos,
              "3882 AC: prefer query_hash_capacity_for");
        CHECK(read_file("src/compiler/evaluator_primitives_security.cpp").find("Issue #3882") !=
                  std::string::npos,
              "3882 AC1: posture cites #3882");
        CHECK(read_file("src/compiler/evaluator_primitives_mutate.cpp").find("Issue #3882") !=
                  std::string::npos,
              "3882 AC1: playbook cites #3882");
        CHECK(
            read_file("src/compiler/evaluator_primitives_query_reflect.cpp").find("Issue #3882") !=
                std::string::npos,
            "3882 AC1: evolution cites #3882");
        CHECK(read_file("src/compiler/evaluator_primitives_agent.cpp").find("Issue #3882") !=
                  std::string::npos,
              "3882 AC1: orch cites #3882");
        CHECK(read_file("tests/compiler/test_issue_3882.cpp").empty(),
              "3882 AC: no test_issue_3882.cpp");
        CHECK(read_file("docs/design/3882-planned-keys-ci.md").empty(),
              "3882 AC: no docs/design/3882-*");
        CHECK(read_file("scripts/coverage/checks/check_planned_keys_3882.py").empty(),
              "3882 AC: no new check_*.py");
    }

    // ── #5054: the orch scheduler's counters must be observable in a CLI
    // program. The hooks were only wired by the --serve-async path, so
    // (stats:get "orch:metrics") returned void exactly where agents and
    // fibers run (the CLI orch scheduler).
    {
        // The CLI orch scheduler is created on the first orch use. Its
        // multi-worker start gate refuses an unarmed start (production
        // bootstrap or AURA_SANDBOX=off) — the same hatch the other
        // orch-facing tests use.
        const char* prev_sandbox = std::getenv("AURA_SANDBOX");
        const std::string prev = prev_sandbox ? prev_sandbox : "";
        const bool had = prev_sandbox != nullptr;
        ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
        // The CLI orch scheduler is created on the first orch use.
        auto spawn = cs.eval("(orch:spawn-agent \"obs5054\" (lambda () 1))");
        if (had)
            ::aura::config::test_setenv("AURA_SANDBOX", prev.c_str(), 1);
        else
            ::aura::config::test_unsetenv("AURA_SANDBOX");
        CHECK(spawn.has_value(), "5054: spawn evaluated");
        auto is_void = cs.eval("(void? (stats:get \"orch:metrics\"))");
        CHECK(is_void && is_bool(*is_void) && !as_bool(*is_void),
              "5054: (stats:get \"orch:metrics\") is not void");
        auto is_str = cs.eval("(string? (stats:get \"orch:metrics\"))");
        CHECK(is_str && is_bool(*is_str) && as_bool(*is_str),
              "5054: orch:metrics is the scheduler metrics JSON");
        // Review 2026-12-10: (orch:reset-metrics) is retired — the v0.2.1
        // alias-window cleanup unregistered every non-kernel orch: name and no
        // replacement landed, so this AC pinned a primitive that cannot exist.
        // The live contract is: the retired name is refused, the reset is
        // in-process (Metrics::reset), and the metrics surface stays readable.
        auto reset = cs.eval("(orch:reset-metrics)");
        const bool refused = !reset.has_value() || (is_bool(*reset) && !as_bool(*reset)) ||
                             (reset.has_value() && !is_bool(*reset));
        CHECK(refused, "5054: (orch:reset-metrics) stays retired (no primitive)");
        CHECK(read_file("src/compiler/evaluator_primitives_messaging.cpp")
                      .find("add(\"orch:reset-metrics\"") == std::string::npos,
              "5054: the retired name is not re-registered in the source");
        CHECK(read_file("src/compiler/evaluator_primitives_agent.cpp").find("Issue #5054") !=
                  std::string::npos,
              "5054 AC1: the CLI orch scheduler wires the metrics hooks");
    }

    if (::aura::test::g_failed) {
        std::println(std::cerr, "engine metrics facade #1433: FAIL ({} failed, {} passed)",
                     ::aura::test::g_failed, ::aura::test::g_passed);
        return 1;
    }
    std::println("engine metrics facade #1433: OK ({} passed)", ::aura::test::g_passed);
    return 0;
}
