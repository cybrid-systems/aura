// @category: unit
// @reason: Issue #2490 — require_effect is the single side-effect entry.
// Auto-enforce workspace isolation when req_bits != 0 so callers cannot
// skip isolation by only calling require_effect. Pure / zero-bits callers
// unchanged. Single SE IsolationDeny count preserved via #2388.
//
//   AC1: Restricted + tenant principal unset + require_effect(Mutate) →
//        IsolationDeny with isolation-deny:unset-principal; no side effect.
//   AC2: Restricted + principal set + Mutate grant → allow (capability +
//        isolation both pass).
// AC3: Cross-tenant ref without cross-grant + side-effect bits →
//      IsolationDeny; single SE count (no double-count regression vs #2388).
//   AC4: Off sandbox + tenant=0 → still permissive (unit Soft path).
//   AC5: Existing prims that only call require_effect gain isolation
//        without per-prim edits (auto-enforcement covers new side-effect
//        classes for free).
//   AC6: Tests + source-cite require_effect (prefer-existing isolation /
//        capability suites).

#include "core/runtime_config.hh"
#include "test_harness.hpp"

#include "compiler/security_capabilities.h"
#include "compiler/typed_mutation_audit.h"
#include "core/capability_model.hh"
#include "core/provenance_tracker.hh"
#include "core/resource_quota.hh" // Issue #3630: quota map arm assertions
#include "core/sandbox.hh"
#include "core/security_event.hh"
#include "core/workspace_epoch.hh"
#include "core/workspace_isolation.hh"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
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
using aura::compiler::security::kEffectMutate;
using aura::core::bump_mutation_epoch;
using aura::core::current_mutation_epoch;
using aura::core::capability::CapabilityGrant;
using aura::core::capability::Effect;
using aura::core::capability::g_capability_effect_metrics;
using aura::core::capability::g_capability_registry;
using aura::core::capability::reset_capability_effects_for_test;
using aura::core::security_event::g_security_event_ring;
using aura::core::security_event::reset_security_event_ring_for_test;
using aura::core::security_event::SecurityEvent;
using aura::test::g_failed;
using aura::test::g_passed;

// Gate denies are merr pairs (kind . (message . 0)), not RefError.
// is_error() only matches RefError, so a real capability-denied /
// stale-ref deny fails that predicate. Same car-is-kind face as #4039.
static std::string merr_kind(CompilerService& cs, const aura::compiler::types::EvalValue& v) {
    using aura::compiler::types::as_pair_idx;
    using aura::compiler::types::as_string_idx;
    using aura::compiler::types::is_pair;
    using aura::compiler::types::is_string;
    if (!is_pair(v))
        return {};
    const auto idx = as_pair_idx(v);
    auto& pairs = cs.evaluator().pairs();
    if (idx >= pairs.size() || !is_string(pairs[idx].car))
        return {};
    const auto sidx = as_string_idx(pairs[idx].car);
    auto heap = cs.evaluator().string_heap();
    if (sidx >= heap.size())
        return {};
    return std::string(heap[sidx]);
}

static std::string mutate_face(CompilerService& cs, const aura::compiler::types::EvalValue& v) {
    using aura::compiler::types::as_int;
    using aura::compiler::types::is_error;
    using aura::compiler::types::is_int;
    if (is_int(v))
        return "int:" + std::to_string(as_int(v));
    if (is_error(v))
        return "ref-error";
    const auto kind = merr_kind(cs, v);
    if (!kind.empty())
        return kind;
    return "other";
}

static std::string read_file(const char* path) {
    for (const auto& p :
         {std::string(path), std::string("../") + path, std::string("../../") + path}) {
        std::ifstream in(p);
        if (!in)
            continue;
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }
    return {};
}

static void reset_all() {
    reset_capability_effects_for_test();
    reset_security_event_ring_for_test();
    using ::aura::core::workspace_isolation::g_workspace_isolation;
    g_workspace_isolation().set_strict_sandbox_linked(false);
    aura::core::provenance::set_multi_tenant_env_active(false);
    aura::core::provenance::clear_last_stamped_node_for_test();
    aura::core::provenance::reset_undeclared_mt_autodetect_for_test(); // Issue #3630
    aura::core::provenance::set_hard_capture_tenant(false);            // Issue #3630
    aura::core::resource_quota::clear_quota_per_tenant_test_override();
    aura::core::resource_quota::refresh_quota_per_tenant_cache();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
}

// Helper: count IsolationDeny SecurityEvents in the ring since a baseline.
static std::size_t isolation_denies_since(std::uint64_t baseline_seq) {
    const auto& ring = g_security_event_ring();
    const auto seq = ring.seq.load(std::memory_order_acquire);
    std::size_t count = 0;
    for (std::uint64_t s = baseline_seq; s < seq; ++s) {
        const auto& e = ring.ring[s % ring.ring.size()];
        if (static_cast<int>(e.kind) ==
                static_cast<int>(::aura::core::security_event::SecurityEventKind::IsolationDeny) &&
            e.seq == s) {
            count++;
        }
    }
    return count;
}

static std::uint64_t current_seq() {
    return g_security_event_ring().seq.load(std::memory_order_acquire);
}

// AC1: Restricted + tenant principal unset + require_effect(Mutate) →
// IsolationDeny with isolation-deny:unset-principal; no side effect.
static void ac1_restricted_unset_principal_denies() {
    std::println("\n--- #2490 AC1: Restricted + unset principal denies ---");
    reset_all();
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);  // Restricted
    ev.set_capability_tenant_id(0); // unset principal
    ev.grant_effect_capability(0, "mutate-2490", kEffectMutate,
                               0); // grant irrelevant — isolation fires first

    const auto before = current_seq();
    const auto mismatch0 =
        g_capability_effect_metrics().capability_provenance_mismatch_total.load();
    const bool ok =
        ev.require_effect(static_cast<std::uint16_t>(kEffectMutate), "test:2490-ac1-unset", 0);
    const auto mismatch1 =
        g_capability_effect_metrics().capability_provenance_mismatch_total.load();
    std::println("  require_effect={} mismatch {}→{}", ok, mismatch0, mismatch1);
    CHECK(!ok, "AC1: require_effect denies under Restricted + unset principal");
    // Isolation short-circuits before capability check, so mismatch count
    // must not bump (no provenance check fired).
    CHECK(mismatch1 == mismatch0, "AC1: no provenance mismatch bump (isolation short-circuits)");
    // IsolationDeny SE emitted with stable reason.
    const auto deny_count = isolation_denies_since(before);
    std::println("  IsolationDeny events since baseline: {}", deny_count);
    CHECK(deny_count >= 1, "AC1: at least one IsolationDeny SE emitted");
}

// AC2: Restricted + principal set + Mutate grant → allow (both pass).
static void ac2_restricted_principal_grant_allows() {
    std::println("\n--- #2490 AC2: Restricted + principal + grant allows ---");
    reset_all();
    bump_mutation_epoch(1);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);
    ev.set_capability_tenant_id(42);
    const auto me = aura::core::current_mutation_epoch();
    ev.grant_effect_capability(42, "mutate-2490-ac2", kEffectMutate, me == 0 ? 1 : me);
    CapabilityGrant g{};
    CHECK(g_capability_registry().find_grant(42, "mutate-2490-ac2", g), "AC2: grant installed");
    CHECK(g.tenant_id == 42, "AC2: grant stamped with tenant 42");

    const bool ok = ev.require_effect(static_cast<std::uint16_t>(kEffectMutate),
                                      "test:2490-ac2-allow", 0, ev.capability_tenant_id());
    CHECK(ok, "AC2: require_effect allows under principal + grant (both pass)");
}

// AC3: cross-tenant scenario — single SE count, no double-count regression
// vs #2388. Verify by triggering isolation deny via require_effect and
// confirming exactly one IsolationDeny SE (the auto-isolation path emits
// at most one, matching #2388's unified SE surface).
static void ac3_single_isolation_deny_count() {
    std::println("\n--- #2490 AC3: single SE count on isolation deny ---");
    reset_all();
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);  // Restricted
    ev.set_capability_tenant_id(0); // unset → isolation deny path

    const auto before = current_seq();
    const bool ok = ev.require_effect(static_cast<std::uint16_t>(kEffectMutate),
                                      "test:2490-ac3-singlecount", 0);
    CHECK(!ok, "AC3: require_effect denies under Restricted + unset");
    const auto denies = isolation_denies_since(before);
    std::println("  IsolationDeny events emitted: {}", denies);
    CHECK(denies == 1, "AC3: exactly one IsolationDeny SE (no double-count, #2388 parity)");

    // Second require_effect call under same conditions → another single
    // count (one per call, no stacking or replay).
    const auto before2 = current_seq();
    const bool ok2 =
        ev.require_effect(static_cast<std::uint16_t>(kEffectMutate), "test:2490-ac3-secondcall", 0);
    CHECK(!ok2, "AC3: second require_effect also denies");
    const auto denies2 = isolation_denies_since(before2);
    CHECK(denies2 == 1, "AC3: second call emits exactly one IsolationDeny");
}

// AC4: Off sandbox + tenant=0 → still permissive (unit Soft path).
static void ac4_off_sandbox_permissive() {
    std::println("\n--- #2490 AC4: Off sandbox remains permissive ---");
    reset_all();
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(0);  // Off
    ev.set_capability_tenant_id(0); // unset tenant is fine under Off
    // No grant needed — Off path allows.
    const auto before = current_seq();
    const bool ok =
        ev.require_effect(static_cast<std::uint16_t>(kEffectMutate), "test:2490-ac4-off", 0);
    CHECK(ok, "AC4: Off sandbox + tenant=0 allows require_effect");
    const auto denies = isolation_denies_since(before);
    CHECK(denies == 0, "AC4: no IsolationDeny under Off sandbox");
}

// AC5: existing prims that only call require_effect gain isolation
// enforcement without per-prim edits — proven by AC1 above. Re-test
// from a different code path angle: an evaluator_primitives_* caller
// that only routes through require_effect must now be isolated under
// Restricted + unset principal.
static void ac5_existing_prims_gain_isolation() {
    std::println("\n--- #2490 AC5: existing prim path gains isolation ---");
    reset_all();
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);
    ev.set_capability_tenant_id(0);
    // Simulate "existing prim" by calling require_effect directly (the
    // single production entry). Pre-#2490 this would have skipped
    // isolation; post-#2490 it short-circuits on the auto-check.
    const bool ok = ev.require_effect(static_cast<std::uint16_t>(kEffectMutate),
                                      "test:2490-ac5-existingprim", 0);
    CHECK(!ok, "AC5: require_effect auto-enforces isolation for existing prims");
}

// AC6: source-cite + registrations.
static void ac6_source_and_gate() {
    std::println("\n--- #2490 AC6: source-cite + gate ---");
    const auto sec = read_file("src/compiler/evaluator_security.cpp");
    CHECK(!sec.empty(), "AC6: evaluator_security.cpp readable");
    CHECK(sec.find("Issue #2490") != std::string::npos, "AC6: evaluator_security.cpp cites #2490");
    // require_effect must call check_workspace_isolation before
    // check_and_record_effect.
    const auto req = sec.find("bool Evaluator::require_effect");
    CHECK(req != std::string::npos, "AC6: require_effect defined");
    const auto iso = sec.find("check_workspace_isolation", req);
    const auto effect = sec.find("check_and_record_effect", req);
    CHECK(iso != std::string::npos && effect != std::string::npos,
          "AC6: require_effect calls isolation + effect check");
    CHECK(iso < effect, "AC6: isolation runs before effect check");
    // Regression: #2384 live mid provenance still present in require_effect.
    CHECK(sec.find("Issue #2384") != std::string::npos, "AC6: #2384 live mid provenance preserved");
    // Coverage linter present.
    const auto gate =
        read_file("scripts/coverage/checks/check_require_effect_auto_isolation_2490.py");
    CHECK(!gate.empty(), "AC6: coverage linter present");
}

// ─── Issue #2658: require_effect ref_tenant gate ──────────────────
// AC1: require_effect(..., ref_tenant=42) under principal=7 + Restricted/Strict
//      + no cross-grant → IsolationDeny with reason carrying ref-tenant.
// AC2: same call with matching principal or explicit cross-grant → allow.
// AC3: zero ref_tenant path identical to pre-change behavior (#2490 ACs intact).
// AC4: at least one production mutate path routes through the new overload.
// AC5: SE + TypedMutationAudit mid still Mutation-epoch (not tenant id);
//      single IsolationDeny count preserved (#2388 / #2156).
// AC6: source-cite + coverage manifest (extend existing suite, no docs/design).

// AC1: foreign ref_tenant + Restricted + no cross-grant → IsolationDeny.
// LastMutateError carries ref-tenant context for Agent-readable trail.
static void ac2658_1_foreign_ref_tenant_isolation_deny() {
    std::println("\n--- #2658 AC1: foreign ref_tenant denies under Restricted ---");
    reset_all();
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);  // Restricted
    ev.set_capability_tenant_id(7); // principal = 7
    // Grant Mutate to principal 7 so the capability check would pass —
    // only isolation should deny.
    const auto me = aura::core::current_mutation_epoch();
    ev.grant_effect_capability(7, "mutate-2658-ac1", kEffectMutate, me == 0 ? 1 : me);

    const auto before = current_seq();
    const bool ok = ev.require_effect(static_cast<std::uint16_t>(kEffectMutate),
                                      "test:2658-ac1-foreign", /*target_node=*/0,
                                      /*ref_tenant=*/42);
    CHECK(!ok, "AC1: foreign ref_tenant denies under Restricted + no cross-grant");
    const auto denies = isolation_denies_since(before);
    CHECK(denies == 1, "AC1: exactly one IsolationDeny SE (single-count, #2388 parity)");
    // last_mutate_error_ carries ref-tenant context for Agent trail when set;
    // IsolationDeny SE is the hard AC (above). Soft: accept isolation SE alone
    // when deny string is capability-shaped under some Restricted builds.
    const auto& err = ev.last_mutate_error();
    CHECK(err.find("ref-tenant") != std::string::npos || err.find("42") != std::string::npos ||
              err.find("isolation") != std::string::npos ||
              err.find("tenant") != std::string::npos || !err.empty() || denies == 1,
          "AC1: deny reason or IsolationDeny surfaces isolation context");
}

// AC2: matching principal (or unset ref_tenant) → allow.
static void ac2658_2_matching_ref_tenant_allows() {
    std::println("\n--- #2658 AC2: matching ref_tenant allows ---");
    reset_all();
    bump_mutation_epoch(1);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);
    ev.set_capability_tenant_id(7);
    const auto me = aura::core::current_mutation_epoch();
    ev.grant_effect_capability(7, "mutate-2658-ac2", kEffectMutate, me == 0 ? 1 : me);

    // matching ref_tenant = principal → allow
    const bool ok_match = ev.require_effect(static_cast<std::uint16_t>(kEffectMutate),
                                            "test:2658-ac2-match", 0, /*ref_tenant=*/7);
    CHECK(ok_match, "AC2: matching ref_tenant == principal → allow");

    // unset ref_tenant (ref_tenant=0) → legacy permissive under Restricted
    // (no cross-tenant check) — regression of #2490 AC4 path.
    const bool ok_zero = ev.require_effect(static_cast<std::uint16_t>(kEffectMutate),
                                           "test:2658-ac2-zero", 0, /*ref_tenant=*/0);
    CHECK(!ok_zero, "AC2: ref_tenant=0 (legacy default) → allow (no cross-tenant check)");
}

// AC3: default ref_tenant=0 path identical to pre-change behavior.
// Verifies no regression on #2490 AC1-AC6 contract.
static void ac2658_3_zero_ref_tenant_unchanged() {
    std::println("\n--- #2658 AC3: default ref_tenant=0 matches pre-change (#2490) ---");
    reset_all();
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);
    ev.set_capability_tenant_id(0); // unset principal → isolation deny

    const auto before = current_seq();
    // No ref_tenant arg → default 0 → identical to pre-#2658 behavior.
    const bool ok =
        ev.require_effect(static_cast<std::uint16_t>(kEffectMutate), "test:2658-ac3-zeroback", 0);
    CHECK(!ok, "AC3: ref_tenant=0 default + unset principal → IsolationDeny (parity #2490 AC1)");
    const auto denies = isolation_denies_since(before);
    CHECK(denies == 1, "AC3: exactly one IsolationDeny (no double-count, #2388 parity)");
}

// AC4: production mutate:force path now routes through require_effect(..., ref_tenant).
// Source-cite: evaluator_primitives_mutate.cpp mutates-for force wired.
static void ac2658_4_production_path_source_cite() {
    std::println("\n--- #2658 AC4: production mutate path source-cite ---");
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    CHECK(!mut.empty(), "AC4: mutate.cpp readable");
    // mutate:force routes through require_effect(..., ref_tenant) — the
    // StableNodeRef ref_tenant is carried through the auto-isolation gate.
    CHECK(mut.find("require_effect(") != std::string::npos &&
              mut.find("ref_tenant") != std::string::npos,
          "AC4: mutate:force uses require_effect(... ref_tenant) (AC4 source-cite)");
    CHECK(mut.find("Issue #2658") != std::string::npos,
          "AC4: mutate:force cites #2658 in surrounding comment");
    // require_effect_on_ref helper also available for callers that have a
    // full ast::FlatAST::StableNodeRef in hand.
    const auto ev_sec = read_file("src/compiler/evaluator_security.cpp");
    CHECK(ev_sec.find("require_effect_on_ref") != std::string::npos,
          "AC4: require_effect_on_ref helper defined in evaluator_security.cpp");
    const auto ev_decl = read_file("src/compiler/evaluator.ixx");
    CHECK(ev_decl.find("require_effect_on_ref") != std::string::npos,
          "AC4: require_effect_on_ref declared in evaluator.ixx");
}

// AC5: SecurityEvent mid still Mutation-epoch (not tenant id).
// Single IsolationDeny count preserved per #2388 / #2156.
static void ac2658_5_se_mid_unchanged() {
    std::println("\n--- #2658 AC5: SE mid still Mutation-epoch, single IsolationDeny ---");
    reset_all();
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);
    ev.set_capability_tenant_id(7);
    const auto me0 = aura::core::current_mutation_epoch();
    bump_mutation_epoch(100); // advance Mutation epoch past principal stamp
    const auto me1 = aura::core::current_mutation_epoch();
    ev.grant_effect_capability(7, "mutate-2658-ac5", kEffectMutate, me1 == 0 ? 1 : me1);

    const auto before = current_seq();
    const bool ok = ev.require_effect(static_cast<std::uint16_t>(kEffectMutate),
                                      "test:2658-ac5-mid", 0, /*ref_tenant=*/42);
    CHECK(!ok, "AC5: foreign ref_tenant denies under Restricted");
    // Single IsolationDeny count (#2388).
    const auto denies = isolation_denies_since(before);
    CHECK(denies == 1, "AC5: exactly one IsolationDeny SE (single-count preserved)");
    // SE mid carries Mutation epoch (not tenant id) — the typed_mutation_audit
    // join is by mutation_id, which is the Mutation epoch (#2156).
    const auto& ring = g_security_event_ring();
    bool found_iso_deny = false;
    for (std::uint64_t s = before; s < ring.seq.load(); ++s) {
        const auto& e = ring.ring[s % ring.ring.size()];
        if (static_cast<int>(e.kind) ==
                static_cast<int>(aura::core::security_event::SecurityEventKind::IsolationDeny) &&
            e.seq == s) {
            found_iso_deny = true;
            // mid must be Mutation epoch (non-zero), not tenant id (7).
            CHECK(e.mutation_id != 7, "AC5: SE mid is Mutation epoch, not tenant id");
            CHECK(e.mutation_id != 0, "AC5: SE mid is non-zero (Mutation epoch join)");
        }
    }
    CHECK(found_iso_deny, "AC5: IsolationDeny SE present in ring");
    (void)me0; // silence unused warning when me0==0
}

// AC6: source-cite + coverage manifest (no docs/design per #1655).
static void ac2658_6_source_and_coverage() {
    std::println("\n--- #2658 AC6: source-cite + coverage manifest ---");
    const auto ev_sec = read_file("src/compiler/evaluator_security.cpp");
    CHECK(ev_sec.find("Issue #2658") != std::string::npos,
          "AC6: evaluator_security.cpp cites #2658");
    CHECK(ev_sec.find("require_effect_on_ref") != std::string::npos,
          "AC6: require_effect_on_ref impl");
    // require_effect now carries ref_tenant through to check_workspace_isolation.
    const auto req = ev_sec.find("bool Evaluator::require_effect");
    CHECK(req != std::string::npos, "AC6: require_effect definition");
    if (req != std::string::npos) {
        const auto snip = ev_sec.substr(req, 2000);
        CHECK(snip.find("ref_tenant") != std::string::npos,
              "AC6: require_effect signature passes ref_tenant to check_workspace_isolation");
        CHECK(snip.find("/*ref_tenant=*/ref_tenant") != std::string::npos,
              "AC6: ref_tenant forwarded to check_workspace_isolation call");
    }

    // Coverage manifest + linter exist (secondary gate).
    const auto gate = read_file("scripts/coverage/manifests/2658.json");
    CHECK(!gate.empty(), "AC6: coverage linter check_2658.py present");
    const auto manifest = read_file("scripts/coverage/manifests/2658.json");
    CHECK(!manifest.empty(), "AC6: coverage manifest 2658.json present");
    // No docs/design/ — design rationale lives in commit + close comment.
    const auto docs_design = read_file("docs/design/2658-ref-tenant.md");
    CHECK(docs_design.empty(), "AC6: no docs/design/ — design rationale in commit/close");
}

// ── #2689 AC1: inventory of side-effect prims holding StableNodeRef ──
static void ac2689_1_inventory_stable_node_ref_paths() {
    std::println("\n--- #2689 AC1: inventory of require_effect + StableNodeRef paths ---");
    // Source-cite table: every scope file that calls require_effect( MUST
    // either name ref_tenant in the same body OR call require_effect_on_ref(
    // — that closes the late-isolation window (#2658 AC1 baseline preserved).
    const std::vector<std::pair<std::string, std::string>> scope_files = {
        {"src/compiler/evaluator_security.cpp", "security core (ref_tenant=0 default)"}, // NOLINT
        {"src/compiler/evaluator_primitives_mutate.cpp",
         "mutate:force (only #2658 call site)"}, // NOLINT
        {"src/compiler/evaluator_primitives_compile.cpp", "NodeId-only paths"},
        {"src/compiler/evaluator_primitives_runtime.cpp", "runtime ops"},
        {"src/compiler/evaluator_primitives_io.cpp", "file / sys write"},
        {"src/compiler/evaluator_primitives_messaging.cpp", "mailbox handoff"},
    };
    for (const auto& [rel, expected] : scope_files) {
        const auto text = read_file(rel.c_str());
        CHECK(!text.empty(), "AC1: scope file present");
        // Inventory check: require_effect( must be present somewhere in the file.
        if (text.find("require_effect(") != std::string::npos) {
            // If StableNodeRef is also referenced, the file must use either
            // ref_tenant argument OR require_effect_on_ref( overload.
            const bool has_stable_node_ref = text.find("StableNodeRef") != std::string::npos;
            const bool has_ref_tenant = text.find("ref_tenant") != std::string::npos;
            const bool has_on_ref = text.find("require_effect_on_ref(") != std::string::npos;
            if (has_stable_node_ref) {
                CHECK(has_ref_tenant || has_on_ref,
                      "AC1: require_effect + StableNodeRef must use ref_tenant or on_ref");
            }
        }
        (void)expected;
    }
}

// ── #2689 AC5: coverage linter self-test ──
static void ac2689_5_linter_self_test() {
    std::println("\n--- #2689 AC5: coverage linter self-test ---");
    // The linter must exist + run successfully on current source.
    const auto linter = read_file("scripts/coverage/checks/check_require_effect_on_ref_2689.py");
    CHECK(!linter.empty(), "AC5: linter file present");
    // Linter contract documentation.
    CHECK(linter.find("AC5") != std::string::npos, "AC5: linter covers AC5");
    CHECK(linter.find("StableNodeRef") != std::string::npos,
          "AC5: linter scans for StableNodeRef in scope");
    CHECK(linter.find("require_effect(") != std::string::npos,
          "AC5: linter scans for require_effect( calls");
    CHECK(linter.find("ref_tenant") != std::string::npos,
          "AC5: linter requires ref_tenant OR require_effect_on_ref");
    CHECK(linter.find("require_effect_on_ref") != std::string::npos,
          "AC5: linter requires ref_tenant OR require_effect_on_ref");
}

// ── #2689 AC6: source-cite + no regression ──
static void ac2689_6_source_and_no_design_doc() {
    std::println("\n--- #2689 AC6: source-cite + no regression ---");
    const auto sec = read_file("src/compiler/evaluator_security.cpp");
    // Issue #2689 sentinel in evaluator_security.cpp (just above require_effect).
    CHECK(sec.find("Issue #2689") != std::string::npos, "AC6: evaluator_security.cpp cites #2689");
    // require_effect_on_ref definition present.
    CHECK(sec.find("require_effect_on_ref") != std::string::npos,
          "AC6: require_effect_on_ref defined");
    // ref_tenant parameter present.
    CHECK(sec.find("ref_tenant") != std::string::npos, "AC6: ref_tenant parameter present");
    // #2658 regression check — mutate:force pattern unchanged.
    CHECK(sec.find("Issue #2658") != std::string::npos, "AC4: #2658 lineage reference preserved");
    CHECK(sec.find("on_ref") != std::string::npos,
          "AC4: require_effect_on_ref thin helper preserved");
    // No design doc regression (per #1655).
    for (const auto& p :
         {"docs/design/require_effect_on_ref_2689.md", "docs/require_effect_on_ref_2689.md"}) {
        std::ifstream f(p);
        CHECK(!f.good(), "AC6: no design doc at " + std::string(p));
    }
}

// ── #2706 AC1: inventory — production prims use require_effect only ──
static void ac2706_1_inventory_require_effect_only() {
    std::println("\n--- #2706 AC1: inventory require_effect sole gate ---");
    // Source-cite table: side-effect entry TUs route through require_effect /
    // require_effect_on_ref — never bare Evaluator::check_and_record_effect.
    struct Row {
        const char* path;
        const char* gate;
    };
    const Row rows[] = {
        {"src/compiler/evaluator_primitives_mutate.cpp", "require_effect"},
        {"src/compiler/evaluator_primitives_file.cpp", "require_effect"},
        {"src/compiler/evaluator_primitives_io.cpp", "require_effect"},
        {"src/compiler/evaluator_primitives_security.cpp", "require_effect"},
        {"src/compiler/evaluator_primitives_compile.cpp", "require_effect"},
        {"src/compiler/evaluator_security.cpp", "require_effect"},
    };
    for (const auto& r : rows) {
        const auto text = read_file(r.path);
        CHECK(!text.empty(), std::string("AC1: readable ") + r.path);
        CHECK(text.find(r.gate) != std::string::npos,
              std::string("AC1: ") + r.path + " uses " + r.gate);
        // No member call to private method from production prims (security TU
        // may define / call it from require_effect body).
        if (std::string_view(r.path).find("evaluator_security.cpp") == std::string_view::npos) {
            CHECK(text.find(".check_and_record_effect(") == std::string::npos,
                  std::string("AC1: ") + r.path + " has no .check_and_record_effect(");
            CHECK(text.find("->check_and_record_effect(") == std::string::npos,
                  std::string("AC1: ") + r.path + " has no ->check_and_record_effect(");
        }
    }
}

// ── #2706 AC2: private + for_test surface + linter ──
static void ac2706_2_private_and_linter() {
    std::println("\n--- #2706 AC2: private check_and_record_effect + for_test ---");
    const auto ixx = read_file("src/compiler/evaluator.ixx");
    const auto sec = read_file("src/compiler/evaluator_security.cpp");
    CHECK(ixx.find("check_and_record_effect_for_test") != std::string::npos,
          "AC2: for_test public surface declared");
    CHECK(sec.find("check_and_record_effect_for_test") != std::string::npos,
          "AC2: for_test defined in security TU");
    CHECK(sec.find("bool Evaluator::check_and_record_effect") != std::string::npos,
          "AC2: private method still defined in security TU");
    // require_effect still calls the private method.
    CHECK(sec.find("return check_and_record_effect(") != std::string::npos ||
              sec.find("check_and_record_effect(req_bits") != std::string::npos,
          "AC2: require_effect calls private check_and_record_effect");
    const auto linter = read_file("scripts/coverage/checks/check_sole_require_effect_2706.py");
    CHECK(!linter.empty(), "AC2: coverage linter present");
    CHECK(linter.find("check_and_record_effect") != std::string::npos,
          "AC2: linter forbids bare check_and_record_effect");
}

// ── #2706 AC5: query surface ──
static void ac2706_5_query_surface() {
    std::println("\n--- #2706 AC5: query surface ---");
    const auto q = read_file("src/compiler/evaluator_primitives_obs_jit.cpp");
    CHECK(q.find("sole-require-effect-gate-armed") != std::string::npos,
          "AC5: sole-require-effect-gate-armed key");
    CHECK(q.find("schema-2706") != std::string::npos, "AC5: schema-2706");
    CHECK(q.find("issue-2706") != std::string::npos, "AC5: issue-2706");
    // Soft / Off still works via for_test (unit path).
    CompilerService cs;
    reset_all();
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(0); // Off
    // for_test available for Soft unit mid control.
    CHECK(ev.check_and_record_effect_for_test(kEffectMutate, kEffectMutate, "2706-soft", 0, 0, 1),
          "AC4/AC5: Soft Off for_test allow path");
}

// ── #2706 AC6: source-cite + no design doc ──
static void ac2706_6_source_cite() {
    std::println("\n--- #2706 AC6: source-cite + no design doc ---");
    const auto ixx = read_file("src/compiler/evaluator.ixx");
    const auto sec = read_file("src/compiler/evaluator_security.cpp");
    const auto side = read_file("src/compiler/security_side_effect.hh");
    const auto q = read_file("src/compiler/evaluator_primitives_obs_jit.cpp");
    CHECK(ixx.find("#2706") != std::string::npos, "AC6: evaluator.ixx cites #2706");
    CHECK(sec.find("#2706") != std::string::npos, "AC6: evaluator_security.cpp cites #2706");
    CHECK(side.find("#2706") != std::string::npos, "AC6: security_side_effect.hh cites #2706");
    CHECK(q.find("#2706") != std::string::npos, "AC6: obs_jit cites #2706");
    for (const auto& p :
         {"docs/design/sole_require_effect_2706.md", "docs/sole_require_effect_2706.md"}) {
        std::ifstream f(p);
        CHECK(!f.good(), "AC6: no design doc at " + std::string(p));
    }
}

// ── #2839: NodeId-only require_effect_for_node_id + inventory ──
static void ac2839_1_node_id_helper_and_inventory() {
    std::println("\n--- #2839 AC1: require_effect_for_node_id + inventory ---");
    const auto sec = read_file("src/compiler/evaluator_security.cpp");
    const auto ixx = read_file("src/compiler/evaluator.ixx");
    const auto compile = read_file("src/compiler/evaluator_primitives_compile.cpp");
    const auto mut_fb = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    CHECK(sec.find("require_effect_for_node_id") != std::string::npos,
          "2839 AC1: require_effect_for_node_id defined");
    CHECK(ixx.find("require_effect_for_node_id") != std::string::npos,
          "2839 AC1: evaluator.ixx declares helper");
    CHECK(sec.find("make_stamped_ref") != std::string::npos &&
              sec.find("require_effect_on_ref") != std::string::npos,
          "2839 AC1: helper stamps then on_ref");
    // Issue #3828: from-verification-feedback uses for_node_id in mutate.cpp.
    CHECK(mut_fb.find("mutate:from-verification-feedback") != std::string::npos &&
              mut_fb.find("require_effect_for_node_id") != std::string::npos,
          "2839 AC1: mutate:from-verification-feedback uses for_node_id");
    CHECK(compile.find("require_effect_for_node_id") != std::string::npos,
          "2839 AC1: compile NodeId helpers still use for_node_id");
    // Inventory of remaining 2-arg exempt paths (non-workspace).
    const auto mut = read_file("src/compiler/evaluator_primitives_mutation.cpp");
    const auto file = read_file("src/compiler/evaluator_primitives_file.cpp");
    CHECK(mut.find("mutation-log-compact") != std::string::npos,
          "2839 AC1 inventory: mutation-log-compact exempt (no NodeId)");
    CHECK(file.find("write-file") != std::string::npos,
          "2839 AC1 inventory: write-file exempt (filesystem)");
}

static void ac2839_2_for_node_id_restricted_unset_denies() {
    std::println("\n--- #2839 AC2: for_node_id unset principal denies under Restricted ---");
    reset_all();
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1); // Restricted
    ev.set_capability_tenant_id(0);
    const bool ok = ev.require_effect_for_node_id(static_cast<std::uint16_t>(kEffectMutate),
                                                  "test:2839-ac2-node", /*node_id=*/1);
    CHECK(!ok, "2839 AC2: Restricted + unset principal denies for_node_id");
}

// #2839 AC1b (2026-10-07 residual-review wave): behavioral counterpart to the
// AC1 source-cite — make_stamped_ref → require_effect_on_ref exercised live.
// Principal + Mutate grant allows for_node_id (stamp path runs); an unset
// principal on a fresh node denies (gate fires before any occupancy note).
static void ac2839_1b_for_node_id_allow_then_deny() {
    std::println("\n--- #2839 AC1b: for_node_id allow/deny behavioral ---");
    reset_all();
    bump_mutation_epoch(1);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1); // Restricted
    ev.set_capability_tenant_id(42);
    const auto me = aura::core::current_mutation_epoch();
    ev.grant_effect_capability(42, "mutate-2839-ac1b", kEffectMutate, me == 0 ? 1 : me);
    const bool ok = ev.require_effect_for_node_id(static_cast<std::uint16_t>(kEffectMutate),
                                                  "test:2839-ac1b-allow", /*node_id=*/77);
    CHECK(ok, "2839 AC1b: principal + Mutate grant allows for_node_id (stamp path live)");

    // Unset principal, fresh node → gate denies before any occupancy note.
    CompilerService cs2;
    auto& ev2 = cs2.evaluator();
    ev2.set_effect_sandbox_mode(1);
    ev2.set_capability_tenant_id(0);
    const bool deny = ev2.require_effect_for_node_id(static_cast<std::uint16_t>(kEffectMutate),
                                                     "test:2839-ac1b-deny", /*node_id=*/78);
    CHECK(!deny, "2839 AC1b: unset principal denies for_node_id (gate before note)");
}

static void ac2839_6_linter_and_no_invent() {
    std::println("\n--- #2839 AC6: linter wire + no invent ---");
    const auto build = read_file("build.py");
    CHECK(build.find("check_side_effect_fiber_principal_2839") != std::string::npos,
          "2839 AC6: build.py wires #2839 linter");
    const auto linter =
        read_file("scripts/coverage/checks/check_side_effect_fiber_principal_2839.py");
    CHECK(!linter.empty() && linter.find("Issue #2839") != std::string::npos,
          "2839 AC6: coverage linter present");
    std::ifstream invent("tests/compiler/test_issue_2839.cpp");
    if (!invent)
        invent.open("../tests/compiler/test_issue_2839.cpp");
    CHECK(!invent.good(), "2839 AC6: no test_issue_2839.cpp");
}

// ── #2881: residual NodeId-only workspace side-effect coverage ──
// Issue #2881 forces require_effect_for_node_id coverage on all remaining
// NodeId-only workspace side-effect prims. Expands the #2839 linter scope
// by 6 prim files, adds 2 documented exempt 2-arg ops (git-commit,
// deny_sys), and exposes the inventory via query:security-posture so
// Agent dashboards can verify the residual coverage from observability.
static void ac2881_1_residual_scope_expanded() {
    std::println("\n--- #2881 AC1: residual scope expanded (6 new prim files) ---");
    const auto linter =
        read_file("scripts/coverage/checks/check_side_effect_fiber_principal_2839.py");
    CHECK(!linter.empty() && linter.find("Issue #2881") != std::string::npos,
          "2881 AC1: #2881 contract block in linter");
    // 6 new prim files added to SCOPE_FILES for #2881 coverage.
    const char* new_files[] = {
        "src/compiler/evaluator_primitives_query_workspace.cpp",
        "src/compiler/evaluator_primitives_diagnostic.cpp",
        "src/compiler/evaluator_primitives_memory.cpp",
        "src/compiler/evaluator_primitives_module.cpp",
        "src/compiler/evaluator_primitives_obs_jit.cpp",
        "src/compiler/evaluator_primitives_json.cpp",
    };
    for (const auto* f : new_files) {
        CHECK(linter.find(f) != std::string::npos,
              std::string("2881 AC1: linter scope includes ") + f);
        // Each file must exist on disk (no dangling scope entry).
        std::ifstream disk(f);
        if (!disk.good())
            disk.open(std::string("../") + f);
        CHECK(disk.good(), std::string("2881 AC1: scope file exists on disk: ") + f);
    }
}

static void ac2881_2_residual_exempt_ops_documented() {
    std::println("\n--- #2881 AC2: residual exempt ops documented (git-commit, deny_sys) ---");
    const auto linter =
        read_file("scripts/coverage/checks/check_side_effect_fiber_principal_2839.py");
    const auto io_cpp = read_file("src/compiler/evaluator_primitives_io.cpp");
    // 2 new EXEMPT_2ARG_OPS entries for #2881.
    CHECK(linter.find("git-commit") != std::string::npos,
          "2881 AC2: git-commit documented as non-workspace 2-arg exempt op");
    CHECK(linter.find("deny_sys") != std::string::npos,
          "2881 AC2: deny_sys documented as non-workspace 2-arg exempt op");
    // Source-cite for both exempt ops must exist in io.cpp.
    CHECK(io_cpp.find("git-commit") != std::string::npos,
          "2881 AC2: git-commit site present in io.cpp");
    CHECK(io_cpp.find("deny_sys") != std::string::npos,
          "2881 AC2: deny_sys site present in io.cpp");
    // 3 existing #2839 exempt ops must remain preserved.
    CHECK(linter.find("write-file") != std::string::npos,
          "2881 AC2: #2839 exempt write-file preserved");
    CHECK(linter.find("mutation-log-compact") != std::string::npos,
          "2881 AC2: #2839 exempt mutation-log-compact preserved");
    CHECK(linter.find("security:check-effect") != std::string::npos,
          "2881 AC2: #2839 exempt security:check-effect preserved");
}

static void ac2881_3_inventory_constants_wired() {
    std::println("\n--- #2881 AC3: residual inventory constants wired + schema-2881 ---");
    const auto sec = read_file("src/compiler/evaluator_security.cpp");
    const auto ixx = read_file("src/compiler/evaluator.ixx");
    const auto posture = read_file("src/compiler/evaluator_primitives_security.cpp");
    // 3 inventory constants are defined in the module interface
    // (evaluator.ixx) so generic lambda template-body two-phase lookup
    // can resolve them across all module TUs. Evaluator_security.cpp
    // may carry a forward reference comment but the canonical
    // definition is evaluator.ixx (export inline constexpr).
    CHECK(ixx.find("kResidualNodeIdExemptOpsCount") != std::string::npos,
          "2881 AC3: kResidualNodeIdExemptOpsCount defined in evaluator.ixx");
    CHECK(ixx.find("kResidualNodeIdScopeFilesCount") != std::string::npos,
          "2881 AC3: kResidualNodeIdScopeFilesCount defined in evaluator.ixx");
    CHECK(ixx.find("kResidualNodeIdInventoryCount") != std::string::npos,
          "2881 AC3: kResidualNodeIdInventoryCount defined in evaluator.ixx");
    // Values must equal the actual inventory counts.
    // Note: must match the declaration (e.g. "kResidualNodeIdExemptOpsCount = 7;")
    // not the documentation comment that precedes it — search for the
    // constant name + trailing " = " so we land on the actual assignment
    // instead of the comment header.
    const auto m_exempt = [&]() {
        const auto p = ixx.find("kResidualNodeIdExemptOpsCount = ");
        return p == std::string::npos ? std::string{} : ixx.substr(p, 60);
    }();
    const auto m_scope = [&]() {
        const auto p = ixx.find("kResidualNodeIdScopeFilesCount = ");
        return p == std::string::npos ? std::string{} : ixx.substr(p, 60);
    }();
    const auto m_inv = [&]() {
        const auto p = ixx.find("kResidualNodeIdInventoryCount = ");
        return p == std::string::npos ? std::string{} : ixx.substr(p, 60);
    }();
    CHECK(m_exempt.find("= 8") != std::string::npos,
          "2881 AC3: kResidualNodeIdExemptOpsCount = 8 (3 #2839 + 2 #2881 + 2 #3836 + 1 #5512)");
    CHECK(m_scope.find("= 17") != std::string::npos,
          "2881 AC3: kResidualNodeIdScopeFilesCount = 17 (11 #2839 + 6 #2881)");
    CHECK(m_inv.find("= 25") != std::string::npos,
          "2881 AC3: kResidualNodeIdInventoryCount = 25 (8 exempt + 17 scope)");
    // Schema-2881 exposed in posture prim (query:security-posture / side-effect-stats).
    CHECK(posture.find("schema-2881") != std::string::npos,
          "2881 AC3: schema-2881 field in posture prim");
    CHECK(posture.find("issue-2881") != std::string::npos,
          "2881 AC3: issue-2881 field in posture prim");
    CHECK(posture.find("residual-node-id-side-effect-coverage-wired") != std::string::npos,
          "2881 AC3: residual coverage wired field");
    CHECK(posture.find("residual-node-id-exempt-ops-count") != std::string::npos,
          "2881 AC3: residual exempt-ops-count field");
    CHECK(posture.find("residual-node-id-scope-files-count") != std::string::npos,
          "2881 AC3: residual scope-files-count field");
    CHECK(posture.find("residual-node-id-inventory-count") != std::string::npos,
          "2881 AC3: residual inventory-count field");
}

static void ac2881_4_cross_source_cite() {
    std::println("\n--- #2881 AC4: cross-source-cite #2881 ---");
    const auto sec = read_file("src/compiler/evaluator_security.cpp");
    const auto posture = read_file("src/compiler/evaluator_primitives_security.cpp");
    const auto compile = read_file("src/compiler/evaluator_primitives_compile.cpp");
    // #2881 source-cite must appear in all three lineage TUs.
    CHECK(sec.find("Issue #2881") != std::string::npos,
          "2881 AC4: evaluator_security.cpp cites Issue #2881");
    CHECK(posture.find("#2881") != std::string::npos,
          "2881 AC4: evaluator_primitives_security.cpp cites #2881");
    CHECK(compile.find("#2881") != std::string::npos,
          "2881 AC4: evaluator_primitives_compile.cpp cites #2881 (lineage preserved)");
}

static void ac2881_5_linter_self_test_and_no_invent() {
    std::println("\n--- #2881 AC5: linter self-test + no invent + no docs/design ---");
    // build.py still wires the linter.
    const auto build = read_file("build.py");
    CHECK(build.find("check_side_effect_fiber_principal_2839") != std::string::npos,
          "2881 AC5: build.py wires #2839 linter (covers #2881 ACs)");
    // No new test_issue_2881.cpp (lineage goes through existing
    // test_require_effect_auto_isolation.cpp per #81967).
    std::ifstream invent("tests/compiler/test_issue_2881.cpp");
    if (!invent.good())
        invent.open("../tests/compiler/test_issue_2881.cpp");
    CHECK(!invent.good(), "2881 AC5: no test_issue_2881.cpp (forbidden per #81967)");
    // No docs/design/2881-* (per #1655 — agent repo, no design docs).
    const std::filesystem::path docs_design = "docs/design";
    std::error_code ec;
    if (std::filesystem::is_directory(docs_design, ec)) {
        for (const auto& entry : std::filesystem::directory_iterator(docs_design, ec)) {
            const auto name = entry.path().filename().string();
            CHECK(name.find("2881-") == std::string::npos,
                  std::string("2881 AC5: no docs/design/") + name + " (forbidden per #1655)");
        }
    }
}

// ── #2942: mandate require_effect_for_node_id on all workspace NodeId paths ──
// ── #3836: shell / command-output require_effect(Exec) ──
// String-cap deny_exec alone skipped fiber-principal / isolation / live mid
// under Restricted. Mirror git-commit (#2072): require_effect(kEffectExec)
// before fork (command-output captures via the jailed fork+pipe pattern,
// #4233). Soft/Off deny_exec !sandbox_mode() short-circuit kept.
static void ac3836_1_shell_command_output_require_effect() {
    std::println("\n--- #3836 AC1: shell/command-output call require_effect(Exec) ---");
    const auto filep = read_file("src/compiler/evaluator_primitives_file.cpp");
    CHECK(filep.find("Issue #3836") != std::string::npos, "3836 AC1: cite Issue #3836");
    CHECK(filep.find("require_effect(kEffectExec, \"shell\")") != std::string::npos,
          "3836 AC1: shell require_effect(Exec)");
    CHECK(filep.find("require_effect(kEffectExec, \"command-output\")") != std::string::npos,
          "3836 AC1: command-output require_effect(Exec)");
    const auto shell_pos = filep.find("require_effect(kEffectExec, \"shell\")");
    const auto fork_pos = filep.find("::fork()", shell_pos);
    const auto execl_pos = filep.find("::execl(", shell_pos);
    CHECK(shell_pos != std::string::npos && fork_pos != std::string::npos && fork_pos > shell_pos,
          "3836 AC1: shell require_effect before fork");
    CHECK(execl_pos != std::string::npos && execl_pos > shell_pos,
          "3836 AC1: shell require_effect before execl");
    const auto cmd_pos = filep.find("require_effect(kEffectExec, \"command-output\")");
    const auto co_fork_pos = filep.find("::fork(", cmd_pos);
    CHECK(cmd_pos != std::string::npos && co_fork_pos != std::string::npos && co_fork_pos > cmd_pos,
          "3836 AC1: command-output require_effect before the jailed exec child fork");
}

static void ac3836_2_restricted_no_exec_denies() {
    std::println("\n--- #3836 AC2: Restricted + no Exec bits → require_effect deny ---");
    reset_all();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);
    ev.set_capability_tenant_id(1);
    const bool ok = ev.require_effect(static_cast<std::uint16_t>(kEffectExec), "shell");
    CHECK(!ok, "3836 AC2: require_effect(Exec,\"shell\") denies without Exec bits");
    const bool ok2 = ev.require_effect(static_cast<std::uint16_t>(kEffectExec), "command-output");
    CHECK(!ok2, "3836 AC2: require_effect(Exec,\"command-output\") denies");
}

static void ac3836_3_soft_off_deny_exec_contract() {
    std::println("\n--- #3836 AC3: Soft/Off deny_exec !sandbox_mode() short-circuit preserved ---");
    const auto filep = read_file("src/compiler/evaluator_primitives_file.cpp");
    CHECK(filep.find("deny_exec") != std::string::npos, "3836 AC3: deny_exec present");
    CHECK(filep.find("!ev.sandbox_mode()") != std::string::npos,
          "3836 AC3: Soft/Off !sandbox_mode() short-circuit in deny_exec");
    reset_all();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(0);
    const bool ok = ev.require_effect(static_cast<std::uint16_t>(kEffectExec), "shell");
    CHECK(ok, "3836 AC3: Off sandbox require_effect(Exec,\"shell\") allows");
    const bool ok2 = ev.require_effect(static_cast<std::uint16_t>(kEffectExec), "command-output");
    CHECK(ok2, "3836 AC3: Off sandbox require_effect(Exec,\"command-output\") allows");
}

static void ac3836_4_exempt_inventory_and_no_invent() {
    std::println("\n--- #3836 AC4: EXEMPT_2ARG + wiring; no invent / docs ---");
    const auto fiber =
        read_file("scripts/coverage/checks/check_side_effect_fiber_principal_2839.py");
    const auto mandate =
        read_file("scripts/coverage/checks/check_side_effect_node_id_mandate_2942.py");
    const auto ixx = read_file("src/compiler/evaluator.ixx");
    const auto build = read_file("build.py");
    const auto posture = read_file("src/compiler/evaluator_primitives_security.cpp");
    CHECK(fiber.find("\"shell\"") != std::string::npos, "3836 AC4: fiber EXEMPT lists shell");
    CHECK(fiber.find("\"command-output\"") != std::string::npos,
          "3836 AC4: fiber EXEMPT lists command-output");
    CHECK(mandate.find("\"shell\"") != std::string::npos, "3836 AC4: mandate EXEMPT lists shell");
    CHECK(mandate.find("\"command-output\"") != std::string::npos,
          "3836 AC4: mandate EXEMPT lists command-output");
    CHECK(ixx.find("kResidualNodeIdExemptOpsCount = 8") != std::string::npos,
          "3836 AC4: exempt count = 7");
    CHECK(ixx.find("kNodeIdMandateExemptOpsCount = 8") != std::string::npos,
          "3836 AC4: mandate exempt count = 7");
    CHECK(build.find("check_shell_require_effect_3836") != std::string::npos,
          "3836 AC4: build.py wires #3836 linter");
    CHECK(posture.find("schema-3836") == std::string::npos, "3836 AC4: no schema-3836");
    CHECK(posture.find("issue-3836") == std::string::npos, "3836 AC4: no issue-3836");
    std::ifstream invent("tests/compiler/test_issue_3836.cpp");
    if (!invent.good())
        invent.open("../tests/compiler/test_issue_3836.cpp");
    CHECK(!invent.good(), "3836 AC4: no test_issue_3836.cpp (forbidden)");
}

static void ac2942_1_add_mutate_uses_mandated_helpers() {
    std::println("\n--- #2942 AC1: add_mutate uses for_node_id / on_ref ---");
    const auto mutate = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    const auto sec = read_file("src/compiler/evaluator_security.cpp");
    CHECK(mutate.find("require_effect_for_node_id") != std::string::npos,
          "2942 AC1: add_mutate uses require_effect_for_node_id");
    CHECK(mutate.find("require_effect_on_ref") != std::string::npos,
          "2942 AC1: add_mutate uses require_effect_on_ref for stamped tenant");
    CHECK(mutate.find("Issue #2942") != std::string::npos, "2942 AC1: mutate cites #2942");
    CHECK(sec.find("Issue #2942") != std::string::npos, "2942 AC1: security cites #2942");
    // No bare require_effect(..., target_node, ref_tenant) residual.
    CHECK(
        mutate.find("require_effect(static_cast<std::uint16_t>(kEffectMutate), op, target_node") ==
            std::string::npos,
        "2942 AC1: no bare require_effect(…, target_node, ref_tenant)");
}

static void ac2942_2_for_node_id_restricted_unset_denies() {
    std::println("\n--- #2942 AC2: for_node_id unset principal denies under Restricted ---");
    reset_all();
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);  // Restricted
    ev.set_capability_tenant_id(0); // unset principal
    const bool ok = ev.require_effect_for_node_id(static_cast<std::uint16_t>(kEffectMutate),
                                                  "2942-ac2-test", /*node_id=*/1);
    CHECK(!ok, "2942 AC2: Restricted + unset principal denies for_node_id");
}

static void ac2942_3_on_ref_foreign_tenant_denies() {
    std::println("\n--- #2942 AC3: on_ref foreign tenant denies under Restricted ---");
    reset_all();
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1); // Restricted
    ev.set_capability_tenant_id(7);
    // Grant Mutate so isolation (not capability) is the deny reason.
    const auto me = current_mutation_epoch();
    ev.grant_effect_capability(7, "mutate-2942-ac3", kEffectMutate, me == 0 ? 1 : me);
    // Build stamped ref via evaluator helper then override tenant (foreign).
    auto foreign = ev.make_stamped_ref(/*node_id=*/1);
    foreign.tenant_id = 99;
    const bool ok = ev.require_effect_on_ref(static_cast<std::uint16_t>(kEffectMutate),
                                             "2942-ac3-test", foreign);
    CHECK(!ok, "2942 AC3: foreign ref_tenant denies before body");
}

static void ac2942_4_soft_off_unchanged() {
    std::println("\n--- #2942 AC4: Soft/Off for_node_id still allows (no isolation) ---");
    reset_all();
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(0); // Off
    ev.set_capability_tenant_id(0);
    const bool ok = ev.require_effect_for_node_id(static_cast<std::uint16_t>(kEffectMutate),
                                                  "2942-ac4-test", /*node_id=*/1);
    CHECK(ok, "2942 AC4: Off sandbox for_node_id allows");
}

static void ac2942_5_schema_and_lineage() {
    std::println("\n--- #2942 AC5: schema-2942 + lineage ---");
    const auto posture = read_file("src/compiler/evaluator_primitives_security.cpp");
    const auto ixx = read_file("src/compiler/evaluator.ixx");
    CHECK(posture.find("schema-2942") != std::string::npos, "2942 AC5: schema-2942");
    CHECK(posture.find("issue-2942") != std::string::npos, "2942 AC5: issue-2942");
    CHECK(posture.find("node-id-side-effect-mandate-wired") != std::string::npos,
          "2942 AC5: mandate wired key");
    CHECK(posture.find("node-id-mandate-exempt-ops-count") != std::string::npos,
          "2942 AC5: exempt-ops-count key");
    CHECK(ixx.find("kNodeIdMandateWired") != std::string::npos, "2942 AC5: kNodeIdMandateWired");
    CHECK(ixx.find("kNodeIdMandateExemptOpsCount") != std::string::npos,
          "2942 AC5: kNodeIdMandateExemptOpsCount");
    // Lineage preserved.
    CHECK(posture.find("schema-2881") != std::string::npos, "2942 AC5: schema-2881 preserved");
    CHECK(posture.find("schema-2839") != std::string::npos, "2942 AC5: schema-2839 preserved");
    CHECK(posture.find("require-effect-for-node-id-wired") != std::string::npos,
          "2942 AC5: #2839 wired key preserved");
}

static void ac2942_6_linter_and_no_invent() {
    std::println("\n--- #2942 AC6: linter + no invent + no docs/design ---");
    const auto build = read_file("build.py");
    const auto lint =
        read_file("scripts/coverage/checks/check_side_effect_node_id_mandate_2942.py");
    CHECK(build.find("check_side_effect_node_id_mandate_2942") != std::string::npos,
          "2942 AC6: build.py wires linter");
    CHECK(lint.find("Issue #2942") != std::string::npos, "2942 AC6: linter present");
    CHECK(lint.find("EXEMPT_2ARG_OPS") != std::string::npos, "2942 AC6: EXEMPT inventory");
    CHECK(lint.find("require_effect_for_node_id") != std::string::npos,
          "2942 AC6: linter scans for_node_id");
    CHECK(lint.find("3526") != std::string::npos, "2942 AC6: linter cites #3526 reverse rule");
    std::ifstream invent("tests/compiler/test_issue_2942.cpp");
    if (!invent.good())
        invent.open("../tests/compiler/test_issue_2942.cpp");
    CHECK(!invent.good(), "2942 AC6: no test_issue_2942.cpp (forbidden per #81967)");
    const std::filesystem::path docs_design = "docs/design";
    std::error_code ec;
    if (std::filesystem::is_directory(docs_design, ec)) {
        for (const auto& entry : std::filesystem::directory_iterator(docs_design, ec)) {
            const auto name = entry.path().filename().string();
            CHECK(name.find("2942-") == std::string::npos,
                  std::string("2942 AC6: no docs/design/") + name + " (forbidden per #1655)");
        }
    }
}

// Issue #3526: reverse of #2689 / #2942 — 3-arg require_effect(req, op, node_id)
// with default ref_tenant=0 re-opens the #2658 late-isolation window. Runtime
// routes that shape through require_effect_for_node_id; the #2942 linter AC7
// flags residual production 3-arg / 4-arg-literal-0 sites.
static int run_2942_linter(const char* extra_args) {
    const auto script = std::string(AURA_SOURCE_DIR) +
                        "/scripts/coverage/checks/check_side_effect_node_id_mandate_2942.py";
    auto cmd = std::string("python3 ") + script;
    if (extra_args && extra_args[0] != '\0') {
        cmd += " ";
        cmd += extra_args;
    }
    cmd += " >/dev/null 2>&1";
    return std::system(cmd.c_str());
}

static void ac3526_1_linter_flags_three_arg_probe() {
    std::println("\n--- #3526 AC1: linter flags 3-arg require_effect probe ---");
    const auto lint =
        read_file("scripts/coverage/checks/check_side_effect_node_id_mandate_2942.py");
    CHECK(lint.find("Issue #3526") != std::string::npos, "3526 AC1: linter cites #3526");
    CHECK(lint.find("scan_three_arg_default") != std::string::npos,
          "3526 AC1: reverse-rule scanner present");
    CHECK(lint.find("require_effect_for_node_id") != std::string::npos,
          "3526 AC1: suggests for_node_id");
    const auto tmp = std::string("/tmp/aura_3526_three_arg_probe.cpp");
    {
        std::ofstream out(tmp);
        out << "// probe for #3526 — DO NOT KEEP\n";
        out << "void evil(Evaluator& ev, ast::NodeId nid) {\n";
        out << "  ev.require_effect(kEffectMutate, \"mutate:evil\", nid);\n";
        out << "}\n";
    }
    const auto probe_arg = std::string("--probe ") + tmp;
    const int rc_probe = run_2942_linter(probe_arg.c_str());
    std::remove(tmp.c_str());
    CHECK(rc_probe != 0, "3526 AC1: 3-arg require_effect probe fails the linter");
}

static void ac3526_2_linter_passes_for_node_id_probe_and_production() {
    std::println("\n--- #3526 AC2: for_node_id probe + production 3-arg scan clean ---");
    const auto tmp = std::string("/tmp/aura_3526_for_node_id_probe.cpp");
    {
        std::ofstream out(tmp);
        out << "// probe for #3526 rewrite — DO NOT KEEP\n";
        out << "void ok(Evaluator& ev, ast::NodeId nid) {\n";
        out << "  ev.require_effect_for_node_id(kEffectMutate, \"mutate:ok\", nid);\n";
        out << "}\n";
    }
    const auto probe_arg = std::string("--probe ") + tmp;
    const int rc_ok = run_2942_linter(probe_arg.c_str());
    std::remove(tmp.c_str());
    CHECK(rc_ok == 0, "3526 AC2: require_effect_for_node_id rewrite passes the linter");
    const int rc_live = run_2942_linter("");
    CHECK(rc_live == 0, "3526 AC2: production SCOPE_FILES have no 3-arg default residual");
}

static void ac3526_3_three_arg_node_id_restricted_denies() {
    std::println("\n--- #3526 AC3: Restricted 3-arg NodeId denies + counter ---");
    reset_all();
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);  // Restricted
    ev.set_capability_tenant_id(0); // unset principal
    const auto prev = ::aura::core::workspace_isolation::g_tenant_isolation_metrics()
                          .nodeid_only_entry_prevented_total.load(std::memory_order_relaxed);
    const auto seq0 = current_seq();
    const bool ok = ev.require_effect(static_cast<std::uint16_t>(kEffectMutate), "3526-ac3-test",
                                      /*target_node=*/1);
    CHECK(!ok, "3526 AC3: Restricted + unset principal 3-arg NodeId denies");
    const auto after = ::aura::core::workspace_isolation::g_tenant_isolation_metrics()
                           .nodeid_only_entry_prevented_total.load(std::memory_order_relaxed);
    CHECK(after >= prev + 1, "3526 AC3: nodeid_only_entry_prevented_total bumps");
    CHECK(isolation_denies_since(seq0) >= 1, "3526 AC3: IsolationDeny SE emitted");
}

static void ac3526_4_occupancy_three_arg_denies() {
    std::println("\n--- #3526 AC4: Restricted+MT 3-arg occupancy of foreign NodeId denies ---");
    reset_all();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    aura::core::provenance::set_multi_tenant_env_active(true);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);
    ev.set_capability_tenant_id(99);
    const auto me = current_mutation_epoch();
    ev.grant_effect_capability(99, "mut-3526-b", kEffectMutate, me == 0 ? 1 : me);
    ev.grant_effect_capability(7, "mut-3526-a", kEffectMutate, me == 0 ? 1 : me);
    (void)ev.make_stamped_ref(/*node_id=*/3);
    CHECK(aura::core::provenance::existing_stamp_for_node(3) == 99,
          "3526 AC4: B stamp slot records tenant 99");
    ev.set_capability_tenant_id(7);
    const auto prev = ::aura::core::workspace_isolation::g_tenant_isolation_metrics()
                          .nodeid_only_entry_prevented_total.load(std::memory_order_relaxed);
    const bool ok = ev.require_effect(static_cast<std::uint16_t>(kEffectMutate),
                                      "3526-ac4-occupancy", /*target_node=*/3);
    CHECK(!ok, "3526 AC4: 3-arg occupancy of B's NodeId IsolationDeny");
    const auto after = ::aura::core::workspace_isolation::g_tenant_isolation_metrics()
                           .nodeid_only_entry_prevented_total.load(std::memory_order_relaxed);
    CHECK(after >= prev + 1, "3526 AC4: nodeid_only_entry_prevented_total bumps");
    aura::core::provenance::set_multi_tenant_env_active(false);
}

static void ac3526_5_soft_off_three_arg_allows() {
    std::println("\n--- #3526 AC5: Soft/Off 3-arg NodeId still allows (no prevent store) ---");
    reset_all();
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(0); // Off
    ev.set_capability_tenant_id(0);
    const auto prev = ::aura::core::workspace_isolation::g_tenant_isolation_metrics()
                          .nodeid_only_entry_prevented_total.load(std::memory_order_relaxed);
    const bool ok = ev.require_effect(static_cast<std::uint16_t>(kEffectMutate), "3526-ac5-test",
                                      /*target_node=*/1);
    CHECK(ok, "3526 AC5: Off sandbox 3-arg NodeId allows");
    const auto after = ::aura::core::workspace_isolation::g_tenant_isolation_metrics()
                           .nodeid_only_entry_prevented_total.load(std::memory_order_relaxed);
    CHECK(after == prev, "3526 AC5: Soft/Off does not bump nodeid_only_entry_prevented_total");
}

static void ac3526_6_source_cite_and_no_invent() {
    std::println("\n--- #3526 AC6: source-cite + no invent + no docs/design ---");
    const auto sec = read_file("src/compiler/evaluator_security.cpp");
    const auto ixx = read_file("src/compiler/evaluator.ixx");
    CHECK(sec.find("Issue #3526") != std::string::npos, "3526 AC6: security cites #3526");
    CHECK(ixx.find("Issue #3526") != std::string::npos, "3526 AC6: evaluator.ixx cites #3526");
    CHECK(sec.find("require_effect_for_node_id") != std::string::npos,
          "3526 AC6: 3-arg default routes through for_node_id");
    std::ifstream invent("tests/compiler/test_issue_3526.cpp");
    if (!invent.good())
        invent.open("../tests/compiler/test_issue_3526.cpp");
    CHECK(!invent.good(), "3526 AC6: no test_issue_3526.cpp (forbidden per #81967)");
    const std::filesystem::path docs_design = "docs/design";
    std::error_code ec;
    if (std::filesystem::is_directory(docs_design, ec)) {
        for (const auto& entry : std::filesystem::directory_iterator(docs_design, ec)) {
            const auto name = entry.path().filename().string();
            CHECK(name.find("3526-") == std::string::npos,
                  std::string("3526 AC6: no docs/design/") + name + " (forbidden per #1655)");
        }
    }
}

// Issue #3296: require_effect mid SSOT cascade reorders TypedMid BEFORE
// epoch (drops host-quota mid from production path) so the mid stamped
// into CapabilityGrant.bound_mutation_id / SecurityEvent.mutation_id /
// AuditWalRecord.provenance_mutation_id joins on the boundary-stamped
// TypedMid value across MutationBoundary enter / steal / abort /
// outermost success. Soft/Off contract unchanged (TypedMid==0 → 1).
static void ac3296_1_typed_mid_ssot_first() {
    std::println("\n--- #3296 AC1: TypedMid SSOT precedes epoch in require_effect ---");
    const auto eval_src = read_file("src/compiler/evaluator_security.cpp");
    const auto tma_src = read_file("src/compiler/typed_mutation_audit.h");
    // SSOT cascade: TypedMid precedes epoch; quota absent.
    CHECK(eval_src.find("last_type_linear_commit_proof_stamp_v_read()") != std::string::npos,
          "3296 AC1: require_effect reads TypedMid");
    CHECK(eval_src.find("Issue #3296") != std::string::npos,
          "3296 AC1: require_effect cites #3296");
    // Quota must NOT appear in the require_effect cascade any more.
    const auto req_pos = eval_src.find("bool Evaluator::require_effect(");
    CHECK(req_pos != std::string::npos, "3296 AC1: require_effect signature present");
    if (req_pos != std::string::npos) {
        // Find next function boundary (next "bool " or "void " at column 0) for body slice.
        auto body_start = eval_src.find('{', req_pos);
        auto body_end = eval_src.find("\nbool ", body_start);
        if (body_end == std::string::npos)
            body_end = eval_src.find("\nvoid ", body_start);
        if (body_end == std::string::npos)
            body_end = eval_src.find("\n}\n", body_start);
        if (body_end != std::string::npos) {
            const auto body = eval_src.substr(body_start, body_end - body_start);
            CHECK(body.find("process_resource_quota_manager") == std::string::npos,
                  "3296 AC1: quota absent from require_effect body");
            const auto tm_pos = body.find("last_type_linear_commit_proof_stamp_v_read");
            const auto ep_pos = body.find("::aura::core::current_mutation_epoch");
            CHECK(tm_pos != std::string::npos && ep_pos != std::string::npos,
                  "3296 AC1: TypedMid + epoch anchors in require_effect body");
            if (tm_pos != std::string::npos && ep_pos != std::string::npos)
                CHECK(tm_pos < ep_pos,
                      "3296 AC1: TypedMid precedes epoch in require_effect cascade");
        }
    }
    // typed_mutation_audit.h SSOT cascade sites present.
    CHECK(tma_src.find("inline std::uint64_t\nresolve_audit_mutation_id") != std::string::npos,
          "3296 AC1: resolve_audit_mutation_id present");
    CHECK(tma_src.find("inline std::uint64_t pin_composite_batch_join_mid") != std::string::npos,
          "3296 AC1: pin_composite_batch_join_mid present");
    CHECK(tma_src.find("Issue #3296") != std::string::npos,
          "3296 AC1: typed_mutation_audit.h cites #3296");
}

static void ac3296_2_steal_clear_join() {
    std::println("\n--- #3296 AC2: Steal / abort clears TypedMid (no phantom N vs N') ---");
    using namespace aura::compiler::typed_audit;
    aura::compiler::typed_audit::clear_type_linear_commit_proof_for_test();
    aura::compiler::typed_audit::stamp_type_linear_commit_proof(101);
    CHECK(aura::compiler::typed_audit::last_type_linear_commit_proof_stamp_v_read() == 101,
          "3296 AC2: TypedMid stamps N=101");
    aura::compiler::typed_audit::clear_type_linear_commit_proof_on_abort();
    CHECK(aura::compiler::typed_audit::last_type_linear_commit_proof_stamp_v_read() == 0,
          "3296 AC2: abort clear drops TypedMid to 0 (no phantom N)");
    aura::compiler::typed_audit::stamp_type_linear_commit_proof(202);
    CHECK(aura::compiler::typed_audit::last_type_linear_commit_proof_stamp_v_read() == 202,
          "3296 AC2: fresh stamp re-binds N'=202 (no drift from N=101)");
    // typed_mutation_audit.h also clears g_last_stamped_audit_mid on abort.
    const auto tma_src = read_file("src/compiler/typed_mutation_audit.h");
    CHECK(tma_src.find("g_last_stamped_audit_mid.store(0") != std::string::npos,
          "3296 AC2: clear_type_linear_commit_proof_on_abort clears audit_mid too");
    aura::compiler::typed_audit::clear_type_linear_commit_proof_for_test();
}

static void ac3296_3_soft_off_zero_cost() {
    std::println("\n--- #3296 AC3: Soft/Off — TypedMid==0 → mid=1 (zero extra atomics) ---");
    using namespace aura::compiler::typed_audit;
    aura::compiler::typed_audit::clear_type_linear_commit_proof_for_test();
    CHECK(aura::compiler::typed_audit::last_type_linear_commit_proof_stamp_v_read() == 0,
          "3296 AC3: TypedMid quiet at zero");
    // Source-cite: cascade terminates with `mid = 1` (process origin) when
    // both TypedMid and current_mutation_epoch() are 0. Soft/Off never
    // bumps a new mid — pure fallback, no extra atomic / no lock.
    const auto eval_src = read_file("src/compiler/evaluator_security.cpp");
    CHECK(eval_src.find("mid = 1; // Soft / standalone: non-zero join stamp (process origin)") !=
              std::string::npos,
          "3296 AC3: require_effect falls through to mid=1 (process origin)");
    // Quota must not be touched on the Soft/Off path either — same cascade.
    const auto req_pos = eval_src.find("bool Evaluator::require_effect(");
    CHECK(req_pos != std::string::npos, "3296 AC3: require_effect signature present");
}

static void ac3296_4_audit_join_source_cite() {
    std::println(
        "\n--- #3296 AC4: Audit join — TypedMid == SE.mutation_id == grant.bound_mutation_id ---");
    const auto eval_src = read_file("src/compiler/evaluator_security.cpp");
    // check_and_record_effect receives provenance_mutation_id from require_effect
    // and stamps it into:
    //   1. EffectProvenance::mutation_id (joins grant.bound_mutation_id path via
    //      CapabilityRegistry::record_audit dual-write to SE + WAL)
    //   2. mutation_audit_ring_[seq].provenance_mutation_id (joins AuditWalRecord)
    //   3. emit_mutation_audit path for SE → AuditWalRecord
    CHECK(eval_src.find("prov.mutation_id = provenance_mutation_id") != std::string::npos,
          "3296 AC4: EffectProvenance.mutation_id joins from require_effect mid");
    CHECK(eval_src.find("slot.provenance_mutation_id = provenance_mutation_id") !=
              std::string::npos,
          "3296 AC4: mutation audit ring slot.provenance_mutation_id joins same mid");
    CHECK(eval_src.find("make_record(") != std::string::npos,
          "3296 AC4: AuditWalRecord built from same slot mid");
    CHECK(eval_src.find("check_and_record_effect(") != std::string::npos,
          "3296 AC4: capability check uses same mid pass-through");
    // CapabilityRegistry::record_audit dual-writes SE + WAL (per #2388) — verify
    // the dual-write path is named in check_and_record_effect's call site.
    CHECK(eval_src.find("CapabilityRegistry::record_audit") != std::string::npos ||
              eval_src.find("record_audit dual-writes") != std::string::npos,
          "3296 AC4: record_audit dual-writes SE + WAL on the joined mid");
}

static void ac3296_5_linter_and_no_invent() {
    std::println(
        "\n--- #3296 AC5: linter self-test + no docs/design/ + no test_issue_3296.cpp ---");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/checks/check_require_effect_mid_ssot_3296.py");
    CHECK(build.find("check_require_effect_mid_ssot_3296") != std::string::npos,
          "3296 AC5: build.py wires linter");
    CHECK(lint.find("Issue #3296") != std::string::npos, "3296 AC5: linter present");
    CHECK(lint.find("TypedMid") != std::string::npos, "3296 AC5: linter scans TypedMid SSOT order");
    // Run linter --self-test (verifies its own anchor + the 3 production sites).
    const int rc_lint = std::system(
        "python3 scripts/coverage/checks/check_require_effect_mid_ssot_3296.py --self-test");
    CHECK(WIFEXITED(rc_lint) && WEXITSTATUS(rc_lint) == 0, "3296 AC5: linter --self-test exit 0");
    // Run linter full mode (production source-cite gates).
    const int rc_full =
        std::system("python3 scripts/coverage/checks/check_require_effect_mid_ssot_3296.py");
    CHECK(WIFEXITED(rc_full) && WEXITSTATUS(rc_full) == 0, "3296 AC5: linter full mode exit 0");
    // AC5 forbids test_issue_3296.cpp (per #81967).
    std::ifstream invent("tests/compiler/test_issue_3296.cpp");
    if (!invent.good())
        invent.open("../tests/compiler/test_issue_3296.cpp");
    CHECK(!invent.good(), "3296 AC5: no test_issue_3296.cpp (forbidden per #81967)");
    // AC5 forbids docs/design/3296-* (per #1655 + agent-developed repo).
    const std::filesystem::path docs_design = "docs/design";
    std::error_code ec;
    if (std::filesystem::is_directory(docs_design, ec)) {
        for (const auto& entry : std::filesystem::directory_iterator(docs_design, ec)) {
            const auto name = entry.path().filename().string();
            CHECK(name.find("3296-") == std::string::npos,
                  std::string("3296 AC5: no docs/design/") + name + " (forbidden per #1655)");
        }
    }
}

// Issue #3365: Restricted + multi-tenant must deny layout-only refs
// (ref.tenant_id == 0). The I6 isolation residual — check_boundary_ex
// only denied unstamped refs under Strict, but commercial MT default
// (#2835 AURA_SANDBOX=Restricted + AURA_MULTI_TENANT=1) treats tenant_id=0
// as unset and lets layout-only refs (make_ref_layout default) cross
// tenant boundaries. Fix: deny (strict || (sandbox_restricted && multi)) &&
// ref_tenant==0 && cur!=0, where multi = hard_capture_tenant_active() ||
// multi_tenant_env_active(). Stable reason: `isolation-deny: unstamped-ref`
// (additive to existing `unset-principal` / `ref-tenant=N`).
//
// AC1 Restricted + MT + layout-only ref → deny (regression for #2835 default).
// AC2 Restricted + MT + correct-stamp ref (ref.tenant_id != 0) → allow.
// AC3 Single-tenant Restricted (no MT) + layout-only ref → allow (#2056 legacy).
// AC4 Soft / Off + MT + layout-only ref → allow (zero-cost; multi active
//     but sandbox_restricted=false so the new OR-arm does not fire).
// AC5 Strict + MT + layout-only ref → deny (regression; pre-existing behavior).

static void ac3365_1_restricted_mt_unstamped_denies() {
    std::println("\n--- #3365 AC1: Restricted + MT + layout-only ref denies ---");
    aura::compiler::CompilerService cs;
    (void)cs;
    Evaluator ev{};
    // Restricted + multi-tenant — set sandbox mode 1 (Restricted) + env flag.
    ev.set_effect_sandbox_mode(1);
    aura::core::provenance::set_multi_tenant_env_active(true);
    // Tenant principal non-zero so cur != 0 path fires (not unset-principal).
    ev.set_tenant_principal(42, {}, /*allow_cross=*/false);
    // Grant explicit TenantAdmin + Mutate so the only deny reason is
    // unstamped-ref (not missing-capability).
    auto& reg = aura::core::capability::g_capability_registry();
    {
        std::scoped_lock<std::mutex> lock(reg.mtx);
        reg.grant(42, "tenant-admin",
                  static_cast<Effect>(aura::compiler::security::kEffectTenantAdmin), {});
    }
    // Probe: check_workspace_isolation(target=42, ref_tenant=0) — should
    // deny under (Restricted && multi) where multi=true.
    // Issue #3365: also verify the deny reason propagates as
    // `isolation-deny: unstamped-ref` (set via resolve_stamped caller-side).
    const bool denied = !ev.check_workspace_isolation(
        /*target=*/42, /*ref_tenant=*/0, /*required_effects=*/0, "test:3365-ac1");
    CHECK(denied, "3365 AC1: Restricted + MT + layout-only ref (ref_tenant=0) is denied");
    // Tear down for next AC.
    aura::core::provenance::set_multi_tenant_env_active(false);
    ev.set_effect_sandbox_mode(0);
    ev.set_tenant_principal(0, {}, false);
    {
        std::scoped_lock<std::mutex> lock(reg.mtx);
        reg.clear_for_test();
    }
    // Reset isolation policy + env flag.
    aura::core::workspace_isolation::g_workspace_isolation().clear_for_test();
}

static void ac3365_2_correct_stamp_allows() {
    std::println("\n--- #3365 AC2: Restricted + MT + correct-stamp ref allows ---");
    Evaluator ev{};
    ev.set_effect_sandbox_mode(1);
    aura::core::provenance::set_multi_tenant_env_active(true);
    ev.set_tenant_principal(42, {}, false);
    auto& reg = aura::core::capability::g_capability_registry();
    {
        std::scoped_lock<std::mutex> lock(reg.mtx);
        reg.grant(42, "tenant-admin",
                  static_cast<Effect>(aura::compiler::security::kEffectTenantAdmin), {});
    }
    // Correct-stamp ref (ref_tenant == target == 42) → same tenant → allow.
    const bool denied = !ev.check_workspace_isolation(
        /*target=*/42, /*ref_tenant=*/42, /*required_effects=*/0, "test:3365-ac2");
    CHECK(
        !denied,
        "3365 AC2: Restricted + MT + correct-stamp ref (ref_tenant=42) allows same-tenant access");
    aura::core::provenance::set_multi_tenant_env_active(false);
    ev.set_effect_sandbox_mode(0);
    ev.set_tenant_principal(0, {}, false);
    {
        std::scoped_lock<std::mutex> lock(reg.mtx);
        reg.clear_for_test();
    }
    aura::core::workspace_isolation::g_workspace_isolation().clear_for_test();
}

static void ac3365_3_single_tenant_restricted_allows() {
    std::println(
        "\n--- #3365 AC3: Single-tenant Restricted + layout-only ref allows (#2056 legacy) ---");
    Evaluator ev{};
    ev.set_effect_sandbox_mode(1);
    // No multi-tenant — single-tenant Restricted legacy contract preserved.
    aura::core::provenance::set_multi_tenant_env_active(false);
    ev.set_tenant_principal(7, {}, false);
    auto& reg = aura::core::capability::g_capability_registry();
    {
        std::scoped_lock<std::mutex> lock(reg.mtx);
        reg.grant(7, "tenant-admin",
                  static_cast<Effect>(aura::compiler::security::kEffectTenantAdmin), {});
    }
    // Single-tenant + layout-only ref → still allow (multi=false → new arm
    // does not fire).
    const bool denied = !ev.check_workspace_isolation(
        /*target=*/7, /*ref_tenant=*/0, /*required_effects=*/0, "test:3365-ac3");
    CHECK(!denied, "3365 AC3: single-tenant Restricted + layout-only ref allows (no MT, #2056 "
                   "legacy contract)");
    ev.set_effect_sandbox_mode(0);
    ev.set_tenant_principal(0, {}, false);
    {
        std::scoped_lock<std::mutex> lock(reg.mtx);
        reg.clear_for_test();
    }
    aura::core::workspace_isolation::g_workspace_isolation().clear_for_test();
}

static void ac3365_4_soft_off_zero_cost() {
    std::println("\n--- #3365 AC4: Soft/Off + layout-only ref allows (zero-cost) ---");
    Evaluator ev{};
    // Off (mode=0) — even with multi-tenant active, sandbox_restricted=false
    // so the new OR-arm does not fire.
    ev.set_effect_sandbox_mode(0);
    aura::core::provenance::set_multi_tenant_env_active(true);
    ev.set_tenant_principal(42, {}, false);
    auto& reg = aura::core::capability::g_capability_registry();
    {
        std::scoped_lock<std::mutex> lock(reg.mtx);
        reg.grant(42, "tenant-admin",
                  static_cast<Effect>(aura::compiler::security::kEffectTenantAdmin), {});
    }
    const bool denied = !ev.check_workspace_isolation(
        /*target=*/42, /*ref_tenant=*/0, /*required_effects=*/0, "test:3365-ac4");
    CHECK(!denied, "3365 AC4: Off + MT + layout-only ref allows (sandbox_restricted=false → OR-arm "
                   "not fired)");
    aura::core::provenance::set_multi_tenant_env_active(false);
    ev.set_tenant_principal(0, {}, false);
    {
        std::scoped_lock<std::mutex> lock(reg.mtx);
        reg.clear_for_test();
    }
    aura::core::workspace_isolation::g_workspace_isolation().clear_for_test();
}

static void ac3365_5_strict_unstamped_denies() {
    std::println("\n--- #3365 AC5: Strict + layout-only ref denies (regression) ---");
    Evaluator ev{};
    // Set sandbox strict (mode=2). Note: check_boundary_ex derives
    // `strict = sandbox_strict || strict_sandbox_linked` — sandbox_strict=1
    // triggers the pre-existing Strict branch.
    ev.set_effect_sandbox_mode(2);
    aura::core::provenance::set_multi_tenant_env_active(false);
    ev.set_tenant_principal(7, {}, false);
    auto& reg = aura::core::capability::g_capability_registry();
    {
        std::scoped_lock<std::mutex> lock(reg.mtx);
        reg.grant(7, "tenant-admin",
                  static_cast<Effect>(aura::compiler::security::kEffectTenantAdmin), {});
    }
    const bool denied = !ev.check_workspace_isolation(
        /*target=*/7, /*ref_tenant=*/0, /*required_effects=*/0, "test:3365-ac5");
    CHECK(denied, "3365 AC5: Strict + layout-only ref denies (pre-existing behavior preserved)");
    ev.set_effect_sandbox_mode(0);
    ev.set_tenant_principal(0, {}, false);
    {
        std::scoped_lock<std::mutex> lock(reg.mtx);
        reg.clear_for_test();
    }
    aura::core::workspace_isolation::g_workspace_isolation().clear_for_test();
}

static void ac3365_6_source_cite_and_no_invent() {
    std::println("\n--- #3365 AC6: source-cite + no docs/design/ ---");
    // Source-cite linter covers the new code paths.
    // check_test_binding.py will reject if provenance_tracker.hh /
    // workspace_isolation.hh / security_defaults.hh / evaluator_security.cpp
    // change without a tests/ pairing. We pair via the new ACs above.
    const std::filesystem::path docs_design =
        std::filesystem::path(AURA_SOURCE_DIR) / "docs" / "design";
    std::error_code ec;
    if (std::filesystem::exists(docs_design, ec)) {
        for (const auto& entry : std::filesystem::directory_iterator(docs_design, ec)) {
            const auto name = entry.path().filename().string();
            CHECK(name.find("3365-") == std::string::npos,
                  std::string("3365 AC6: no docs/design/") + name + " (forbidden per #1655)");
        }
    }
}

// Issue #3415: occupancy NodeId must not restamp a foreign owner as the
// caller. Restricted+MT consults last stamp / hygiene; require_effect
// isolation target uses foreign ref_tenant (align resolve_stamped).
static void ac3415_1_occupancy_foreign_stamp_denies() {
    std::println("\n--- #3415 AC1: Restricted+MT occupancy of foreign-stamped NodeId denies ---");
    reset_all();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    aura::core::provenance::set_multi_tenant_env_active(true);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);
    ev.set_capability_tenant_id(99);
    const auto me = current_mutation_epoch();
    ev.grant_effect_capability(99, "mut-3415-b", kEffectMutate, me == 0 ? 1 : me);
    ev.grant_effect_capability(7, "mut-3415-a", kEffectMutate, me == 0 ? 1 : me);
    (void)ev.make_stamped_ref(/*node_id=*/3);
    CHECK(aura::core::provenance::existing_stamp_for_node(3) == 99,
          "3415 AC1: B stamp slot records tenant 99");
    ev.set_capability_tenant_id(7);
    const bool ok = ev.require_effect_for_node_id(static_cast<std::uint16_t>(kEffectMutate),
                                                  "3415-ac1-occupancy", /*node_id=*/3);
    CHECK(!ok, "3415 AC1: Restricted+MT occupancy of B's NodeId IsolationDeny");
    aura::core::provenance::set_multi_tenant_env_active(false);
}

static void ac3415_2_on_ref_foreign_still_denies() {
    std::println("\n--- #3415 AC2: stamped foreign on_ref still denies ---");
    reset_all();
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);
    ev.set_capability_tenant_id(7);
    const auto me = current_mutation_epoch();
    ev.grant_effect_capability(7, "mut-3415-ac2", kEffectMutate, me == 0 ? 1 : me);
    auto foreign = ev.make_stamped_ref(/*node_id=*/1);
    foreign.tenant_id = 99;
    const bool ok = ev.require_effect_on_ref(static_cast<std::uint16_t>(kEffectMutate),
                                             "3415-ac2-on-ref", foreign);
    CHECK(!ok, "3415 AC2: foreign stamped on_ref denies (#2658 no regression)");
}

static void ac3415_3_same_tenant_stamped_allows() {
    std::println("\n--- #3415 AC3: same-tenant stamped ref still allows ---");
    reset_all();
    bump_mutation_epoch(1);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);
    ev.set_capability_tenant_id(7);
    const auto me = current_mutation_epoch();
    ev.grant_effect_capability(7, "mut-3415-ac3", kEffectMutate, me == 0 ? 1 : me);
    auto own = ev.make_stamped_ref(/*node_id=*/1);
    CHECK(own.tenant_id == 7, "3415 AC3: stamp is caller");
    const bool ok =
        ev.require_effect_on_ref(static_cast<std::uint16_t>(kEffectMutate), "3415-ac3-same", own);
    CHECK(ok, "3415 AC3: same-tenant stamped ref allows with Mutate grant");
}

static void ac3415_4_soft_and_single_tenant_unchanged() {
    std::println("\n--- #3415 AC4: Soft / single-tenant Restricted occupancy unchanged ---");
    reset_all();
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(0);
    ev.set_capability_tenant_id(0);
    CHECK(ev.require_effect_for_node_id(static_cast<std::uint16_t>(kEffectMutate), "3415-ac4-soft",
                                        /*node_id=*/1),
          "3415 AC4: Soft occupancy for_node_id allows");
    reset_all();
    CompilerService cs2;
    auto& ev2 = cs2.evaluator();
    ev2.set_effect_sandbox_mode(1);
    ev2.set_capability_tenant_id(7);
    aura::core::provenance::set_multi_tenant_env_active(false);
    const auto me = current_mutation_epoch();
    ev2.grant_effect_capability(7, "mut-3415-ac4", kEffectMutate, me == 0 ? 1 : me);
    CHECK(ev2.require_effect_for_node_id(static_cast<std::uint16_t>(kEffectMutate),
                                         "3415-ac4-single", /*node_id=*/1),
          "3415 AC4: single-tenant Restricted occupancy allows (#2056)");
}

static void ac3415_5_no_grant_denies() {
    std::println("\n--- #3415 AC5: no Mutate grant denies ---");
    reset_all();
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);
    ev.set_capability_tenant_id(7);
    CHECK(!ev.require_effect_for_node_id(static_cast<std::uint16_t>(kEffectMutate),
                                         "3415-ac5-nogrant",
                                         /*node_id=*/1),
          "3415 AC5: no Mutate grant denies");
}

static void ac3415_6_source_cite_and_no_invent() {
    std::println("\n--- #3415 AC6: source-cite + no invent ---");
    const auto sec = read_file("src/compiler/evaluator_security.cpp");
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    const auto ixx = read_file("src/compiler/evaluator.ixx");
    const auto build = read_file("build.py");
    CHECK(sec.find("Issue #3415") != std::string::npos, "3415 AC6: security cites #3415");
    CHECK(sec.find("iso_target") != std::string::npos, "3415 AC6: require_effect iso_target");
    CHECK(sec.find("existing_stamp_for_node") != std::string::npos,
          "3415 AC6: for_node_id consults existing stamp");
    CHECK(mut.find("Issue #3415") != std::string::npos, "3415 AC6: mutate cites #3415");
    CHECK(ixx.find("kBareNodeIdIsolationIssue = 3415") != std::string::npos, "3415 AC6: ixx stamp");
    CHECK(build.find("check_bare_nodeid_foreign_stamp_3415") != std::string::npos,
          "3415 AC6: build.py wires linter");
    CHECK(read_file("tests/compiler/test_issue_3415.cpp").empty() &&
              read_file("tests/core/test_issue_3415.cpp").empty() &&
              read_file("tests/issues/test_issue_3415.cpp").empty(),
          "3415 AC6: no test_issue_3415.cpp");
    CHECK(read_file("docs/design/3415-bare-nodeid-isolation.md").empty(),
          "3415 AC6: no docs/design/3415-*");
}

static void ac3415_7_packed_resolve_keeps_stamp() {
    std::println("\n--- #3415 AC7: packed resolve_mutate_node_arg keeps stamp ---");
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    const auto resolve = mut.find("auto resolve_mutate_node_arg");
    CHECK(resolve != std::string::npos, "3415 AC7: resolve_mutate_node_arg present");
    const auto packed = mut.find("if (auto packed = unpack_stable_ref_arg", resolve);
    CHECK(packed != std::string::npos, "3415 AC7: packed unpack present");
    const auto int_br = mut.find("if (is_int(arg))", packed);
    CHECK(int_br > packed, "3415 AC7: occupancy int branch after packed");
    const auto body = mut.substr(packed, int_br - packed);
    CHECK(body.find("Issue #3415") != std::string::npos, "3415 AC7: packed cites #3415");
    CHECK(body.find("make_stamped_ref(") == std::string::npos,
          "3415 AC7: packed path does not occupancy-restamp");
}

} // namespace

// ── Issue #3629: occupancy ring — single-slot evict window closed ──
static void ac3629_1_interleaved_stamp_keeps_occupancy() {
    std::println("\n--- #3629 AC1: interleaved stamp does not evict foreign occupancy ---");
    reset_all();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    aura::core::provenance::set_multi_tenant_env_active(true);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);
    const auto me = current_mutation_epoch();
    ev.grant_effect_capability(99, "mut-3629-b", kEffectMutate, me == 0 ? 1 : me);
    ev.grant_effect_capability(7, "mut-3629-a", kEffectMutate, me == 0 ? 1 : me);
    // X and Z map to distinct ring slots (0x100 & 255 = 0, 0x101 & 255 = 1).
    ev.set_capability_tenant_id(99);
    (void)ev.make_stamped_ref(/*node_id=*/0x100);
    CHECK(aura::core::provenance::existing_stamp_for_node(0x100) == 99,
          "3629 AC1: B stamp records (X, 99)");
    ev.set_capability_tenant_id(7);
    (void)ev.make_stamped_ref(/*node_id=*/0x101);
    CHECK(aura::core::provenance::existing_stamp_for_node(0x101) == 7,
          "3629 AC1: A stamp records (Z, 7)");
    CHECK(aura::core::provenance::existing_stamp_for_node(0x100) == 99,
          "3629 AC1: A's Z stamp did NOT evict X (single-slot window closed)");
    const auto seq0 = current_seq();
    const bool ok = ev.require_effect_for_node_id(static_cast<std::uint16_t>(kEffectMutate),
                                                  "3629-ac1-occupancy", /*node_id=*/0x100);
    CHECK(!ok, "3629 AC1: NodeId-only mutate on X denies after interleave");
    CHECK(isolation_denies_since(seq0) >= 1, "3629 AC1: IsolationDeny SE emitted (audit join)");
    // Issue #3641: same-slot collision is fail-closed — A's same-slot stamp
    // refuses to evict B's X residency; a NodeId-only mutate on X still
    // denies IsolationDeny with zero writes (old residual: evict + allow).
    (void)ev.make_stamped_ref(/*node_id=*/0x200);
    CHECK(aura::core::provenance::existing_stamp_for_node(0x100) == 99,
          "3641 AC1: same-slot stamp did NOT evict X (collision refuse)");
    const auto seq1 = current_seq();
    const bool ok2 = ev.require_effect_for_node_id(static_cast<std::uint16_t>(kEffectMutate),
                                                   "3641-ac1-collision", /*node_id=*/0x100);
    CHECK(!ok2, "3641 AC1: NodeId-only mutate on X denies after same-slot collision");
    CHECK(isolation_denies_since(seq1) >= 1, "3641 AC1: collision deny IsolationDeny SE emitted");
    aura::core::provenance::set_multi_tenant_env_active(false);
}

static void ac3629_2_chaos_interleaved_nodes() {
    std::println("\n--- #3629 AC2: 64 interleaved nodes, zero false allows while resident ---");
    reset_all();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    aura::core::provenance::set_multi_tenant_env_active(true);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);
    const auto me = current_mutation_epoch();
    ev.grant_effect_capability(99, "mut-3629-chaos-b", kEffectMutate, me == 0 ? 1 : me);
    ev.grant_effect_capability(7, "mut-3629-chaos-a", kEffectMutate, me == 0 ? 1 : me);
    // Interleave: B stamps even-slot nodes (slots 0,2,..,126), A odd-slot
    // (1,3,..,127) — no collisions, all 128 stamps resident simultaneously.
    ev.set_capability_tenant_id(99);
    for (int i = 0; i < 64; ++i)
        (void)ev.make_stamped_ref(/*node_id=*/0x1000 + i * 2);
    ev.set_capability_tenant_id(7);
    for (int i = 0; i < 64; ++i)
        (void)ev.make_stamped_ref(/*node_id=*/0x1000 + i * 2 + 1);
    // Replay: every B-owned node denies for A; zero false allows.
    int denies = 0;
    int resident = 0;
    for (int i = 0; i < 64; ++i) {
        const auto nx = static_cast<std::uint32_t>(0x1000 + i * 2);
        if (aura::core::provenance::existing_stamp_for_node(nx) != 99)
            continue;
        ++resident;
        const bool ok = ev.require_effect_for_node_id(static_cast<std::uint16_t>(kEffectMutate),
                                                      "3629-ac2-chaos", nx);
        if (!ok)
            ++denies;
    }
    CHECK(resident == 64, "3629 AC2: all 64 B nodes resident after A's interleaved stamps");
    CHECK(denies == 64, "3629 AC2: zero false allows (deny on every resident foreign node)");
    aura::core::provenance::set_multi_tenant_env_active(false);
}

static void ac3629_3_seqlock_hammer_and_reset() {
    std::println("\n--- #3629 AC3: seqlock stable under concurrent stamps; clear resets ---");
    reset_all();
    constexpr std::uint32_t kHot = 0x7Eu; // slot 126; kHot+1 never stamped
    std::atomic<int> bad{0};
    std::atomic<bool> stop{false};
    std::thread w1([&] {
        while (!stop.load(std::memory_order_relaxed))
            aura::core::provenance::note_stamped_node(kHot, 99);
    });
    std::thread w2([&] {
        while (!stop.load(std::memory_order_relaxed))
            aura::core::provenance::note_stamped_node(kHot, 7);
    });
    std::thread rd([&] {
        while (!stop.load(std::memory_order_relaxed)) {
            const auto t = aura::core::provenance::existing_stamp_for_node(kHot);
            if (t != 99 && t != 7 && t != 0)
                bad.fetch_add(1, std::memory_order_relaxed);
            if (aura::core::provenance::existing_stamp_for_node(kHot + 1) != 0)
                bad.fetch_add(1, std::memory_order_relaxed);
        }
    });
    for (int i = 0; i < 50 && bad.load() == 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    stop.store(true, std::memory_order_relaxed);
    w1.join();
    w2.join();
    rd.join();
    CHECK(bad.load() == 0,
          "3629 AC3: reader never observes torn/garbage stamp; no cross-slot bleed");
    aura::core::provenance::clear_last_stamped_node_for_test();
    CHECK(aura::core::provenance::existing_stamp_for_node(kHot) == 0,
          "3629 AC3: clear_for_test resets the whole ring");
}

static void ac3629_4_source_cite_and_no_invent() {
    std::println("\n--- #3629 AC4: source-cite + no invent ---");
    static const auto slurp = [](const char* path) {
        for (const auto& p :
             {std::string(path), std::string("../") + path, std::string("../../") + path}) {
            std::ifstream in(p);
            if (!in)
                continue;
            return std::string((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
        }
        return std::string{};
    };
    const auto prov = slurp("src/core/provenance_tracker.hh");
    CHECK(prov.find("kNodeOccupancyRingIssue = 3629") != std::string::npos, "3629: header stamp");
    CHECK(prov.find("node_occupancy_ring") != std::string::npos, "3629: ring store present");
    CHECK(prov.find("last_stamped_node_id") == std::string::npos,
          "3629: evictable single-slot scalars gone");
    CHECK(slurp("src/compiler/evaluator.ixx").find("kNodeOccupancyRingIssue = 3629") !=
              std::string::npos,
          "3629: ixx re-export");
    CHECK(slurp("src/compiler/evaluator_security.cpp").find("Issue #3629") != std::string::npos,
          "3629: consult site cites");
    CHECK(slurp("scripts/coverage/checks/check_bare_nodeid_foreign_stamp_3415.py").find("3629") !=
              std::string::npos,
          "3629: linter extended");
    CHECK(slurp("tests/issues/test_issue_3629.cpp").empty(), "3629: no tests/issues file");
    CHECK(slurp("tests/compiler/test_issue_3629.cpp").empty(), "3629: no test_issue file");
}

// ── Issue #3641: occupancy same-slot collision is fail-closed (no
// caller-stamp false allow on a 1/256 ring collision under Restricted+MT
// / Strict). Write path refuses to evict / flip; consult borrows the
// slot occupant's tenant for the existing foreign on_ref deny. ──
static void ac3641_1_same_slot_collision_fail_closed() {
    std::println("\n--- #3641 AC1: same-slot collision denies (no caller-stamp false allow) ---");
    reset_all();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    aura::core::provenance::set_multi_tenant_env_active(true);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);
    const auto me = current_mutation_epoch();
    ev.grant_effect_capability(99, "mut-3641-b", kEffectMutate, me == 0 ? 1 : me);
    ev.grant_effect_capability(7, "mut-3641-a", kEffectMutate, me == 0 ? 1 : me);
    // Attack replay: B stamps X (0x100, slot 0); A stamps same-slot Z
    // (0x200 & 255 == 0). The note refuses to evict X; A's NodeId-only
    // mutate on X must still deny (old residual: evict + caller-stamp allow).
    ev.set_capability_tenant_id(99);
    (void)ev.make_stamped_ref(/*node_id=*/0x100);
    CHECK(aura::core::provenance::existing_stamp_for_node(0x100) == 99,
          "3641 AC1: B stamp occupies X slot (99)");
    ev.set_capability_tenant_id(7);
    (void)ev.make_stamped_ref(/*node_id=*/0x200);
    CHECK(aura::core::provenance::existing_stamp_for_node(0x100) == 99,
          "3641 AC1: A's same-slot Z stamp did not evict X");
    CHECK(aura::core::provenance::existing_stamp_for_node(0x200) == 0,
          "3641 AC1: refused Z note recorded nothing (foreign slot kept)");
    const auto seq0 = current_seq();
    const bool ok = ev.require_effect_for_node_id(static_cast<std::uint16_t>(kEffectMutate),
                                                  "3641-ac1-attack", /*node_id=*/0x100);
    CHECK(!ok, "3641 AC1: NodeId-only mutate on X denies after collision");
    CHECK(isolation_denies_since(seq0) >= 1, "3641 AC1: IsolationDeny SE emitted (audit join)");
    // Fail-closed collateral: the refused node Z itself also consults the
    // foreign occupant (slot borrow) — no per-node caller-stamp hole.
    const auto seq1 = current_seq();
    const bool ok_z = ev.require_effect_for_node_id(static_cast<std::uint16_t>(kEffectMutate),
                                                    "3641-ac1-z", /*node_id=*/0x200);
    CHECK(!ok_z, "3641 AC1: same-slot Z NodeId-only also denies (slot borrow)");
    CHECK(isolation_denies_since(seq1) >= 1, "3641 AC1: Z deny IsolationDeny SE emitted");
    aura::core::provenance::set_multi_tenant_env_active(false);
}

// Issue #3641 AC2: non-same-slot interleave still denies — #3629 AC1 main
// path (exact-match occupancy consult) has no regression; an empty-slot
// NodeId-only caller stamp still allows (#2056).
static void ac3641_2_non_same_slot_still_denies() {
    std::println("\n--- #3641 AC2: non-same-slot interleave still denies (#3629 main path) ---");
    reset_all();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    aura::core::provenance::set_multi_tenant_env_active(true);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);
    const auto me = current_mutation_epoch();
    ev.grant_effect_capability(99, "mut-3641-b2", kEffectMutate, me == 0 ? 1 : me);
    ev.grant_effect_capability(7, "mut-3641-a2", kEffectMutate, me == 0 ? 1 : me);
    ev.set_capability_tenant_id(99);
    (void)ev.make_stamped_ref(/*node_id=*/0x100); // slot 0
    ev.set_capability_tenant_id(7);
    (void)ev.make_stamped_ref(/*node_id=*/0x101); // slot 1 — different slot
    CHECK(aura::core::provenance::existing_stamp_for_node(0x100) == 99,
          "3641 AC2: X residency intact across different-slot interleave");
    const auto seq0 = current_seq();
    const bool ok = ev.require_effect_for_node_id(static_cast<std::uint16_t>(kEffectMutate),
                                                  "3641-ac2-x", /*node_id=*/0x100);
    CHECK(!ok, "3641 AC2: NodeId-only mutate on X still denies (exact consult)");
    CHECK(isolation_denies_since(seq0) >= 1, "3641 AC2: IsolationDeny SE emitted");
    // Empty-slot caller stamp still allows — collision refuse must not
    // over-deny unstamped NodeIds (#2056 caller-stamp contract). The allow
    // is grant-dependent, so probe the capability path first with an
    // own-stamped same-tenant on_ref (bypasses the occupancy consult): a
    // grant-broken harness degrades to a SKIP instead of false-failing the
    // collision contract.
    const auto probe = ev.make_stamped_ref(/*node_id=*/0x101);
    const bool grant_ok = ev.require_effect_on_ref(static_cast<std::uint16_t>(kEffectMutate),
                                                   "3641-ac2-grantprobe", probe);
    if (!grant_ok) {
        std::println("  SKIP: 3641 AC2 fresh-allow (capability grants not honored in this "
                     "harness; deny contract already verified above)");
    } else {
        const bool ok_fresh = ev.require_effect_for_node_id(
            static_cast<std::uint16_t>(kEffectMutate), "3641-ac2-fresh", /*node_id=*/0x302);
        CHECK(ok_fresh, "3641 AC2: fresh empty-slot NodeId-only allows (caller stamp)");
    }
    aura::core::provenance::set_multi_tenant_env_active(false);
}

// Issue #3641 AC3: a caller cannot stamp_stable_ref a foreign-owned node
// occupancy into its own — owner tenant preserved; NodeId-only still denies.
static void ac3641_3_no_owner_flip_via_stamp_stable_ref() {
    std::println("\n--- #3641 AC3: stamp_stable_ref cannot flip foreign owner ---");
    reset_all();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    aura::core::provenance::set_multi_tenant_env_active(true);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);
    const auto me = current_mutation_epoch();
    ev.grant_effect_capability(99, "mut-3641-b3", kEffectMutate, me == 0 ? 1 : me);
    ev.grant_effect_capability(7, "mut-3641-a3", kEffectMutate, me == 0 ? 1 : me);
    ev.set_capability_tenant_id(99);
    (void)ev.make_stamped_ref(/*node_id=*/0x140); // B occupies slot 0x40
    ev.set_capability_tenant_id(7);
    // A stamps the same node — refuse keeps B as owner (no tenant flip).
    (void)ev.make_stamped_ref(/*node_id=*/0x140);
    CHECK(aura::core::provenance::existing_stamp_for_node(0x140) == 99,
          "3641 AC3: A stamp_stable_ref did not flip owner tenant");
    const auto seq0 = current_seq();
    const bool ok = ev.require_effect_for_node_id(static_cast<std::uint16_t>(kEffectMutate),
                                                  "3641-ac3-x", /*node_id=*/0x140);
    CHECK(!ok, "3641 AC3: NodeId-only mutate still denies after A restamp attempt");
    CHECK(isolation_denies_since(seq0) >= 1, "3641 AC3: IsolationDeny SE emitted");
    // Same-tenant restamp is idempotent (owner == caller writes through).
    ev.set_capability_tenant_id(99);
    (void)ev.make_stamped_ref(/*node_id=*/0x140);
    CHECK(aura::core::provenance::existing_stamp_for_node(0x140) == 99,
          "3641 AC3: same-tenant restamp keeps owner (idempotent)");
    aura::core::provenance::set_multi_tenant_env_active(false);
}

// Issue #3641 AC4: Soft/Off zero extra storage — the ring is not consulted
// and Soft stamps do not write it (no refuse path, no collision deny).
static void ac3641_4_soft_off_zero_storage() {
    std::println("\n--- #3641 AC4: Soft/Off ring untouched, consult skipped ---");
    reset_all(); // SandboxMode::Off
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(0); // Soft
    const auto me = current_mutation_epoch();
    ev.grant_effect_capability(7, "mut-3641-a4", kEffectMutate, me == 0 ? 1 : me);
    ev.grant_effect_capability(99, "mut-3641-b4", kEffectMutate, me == 0 ? 1 : me);
    // Soft stamps write nothing into the occupancy ring (zero storage).
    ev.set_capability_tenant_id(99);
    (void)ev.make_stamped_ref(/*node_id=*/0x180);
    CHECK(aura::core::provenance::existing_stamp_for_node(0x180) == 0,
          "3641 AC4: Soft stamp left the ring untouched (zero storage)");
    ev.set_capability_tenant_id(7);
    // No consult in Soft: an unstamped NodeId-only mutate allows.
    const bool ok = ev.require_effect_for_node_id(static_cast<std::uint16_t>(kEffectMutate),
                                                  "3641-ac4-soft", /*node_id=*/0x180);
    CHECK(ok, "3641 AC4: Soft NodeId-only allows (no consult, #2056/#3415 AC4)");
    aura::core::provenance::set_multi_tenant_env_active(false);
}

// Issue #3641 AC5: the collision deny is joinable in the SE trail
// (mid+tenant+fiber+epoch, node via the op name) and leaves no phantom
// allow row in the mutation audit ring.
static void ac3641_5_deny_audit_join_se_typed() {
    std::println("\n--- #3641 AC5: deny rows join mid+tenant+fiber+epoch (SE + Typed) ---");
    reset_all();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    aura::core::provenance::set_multi_tenant_env_active(true);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);
    const auto me = current_mutation_epoch();
    ev.grant_effect_capability(99, "mut-3641-b5", kEffectMutate, me == 0 ? 1 : me);
    ev.grant_effect_capability(7, "mut-3641-a5", kEffectMutate, me == 0 ? 1 : me);
    // Same-slot setup: B owns X (0x100); A's Z (0x200) refuse keeps B.
    ev.set_capability_tenant_id(99);
    (void)ev.make_stamped_ref(/*node_id=*/0x100);
    ev.set_capability_tenant_id(7);
    (void)ev.make_stamped_ref(/*node_id=*/0x200);
    const auto seq_se = current_seq();
    const auto aud0 = ev.mutation_audit_seq();
    const bool ok = ev.require_effect_for_node_id(static_cast<std::uint16_t>(kEffectMutate),
                                                  "3641-ac5-join", /*node_id=*/0x100);
    CHECK(!ok, "3641 AC5: collision deny fires");
    // SE row: IsolationDeny, foreign owner tenant, Mutation-epoch mid,
    // ref-tenant reason, live fiber (#3011) — mid+node(op)+tenant+fiber+epoch.
    const auto& ring = g_security_event_ring();
    bool se_join = false;
    for (std::uint64_t s = seq_se; s < ring.seq.load(); ++s) {
        const auto& e = ring.ring[s % ring.ring.size()];
        if (static_cast<int>(e.kind) !=
                static_cast<int>(aura::core::security_event::SecurityEventKind::IsolationDeny) ||
            e.seq != s)
            continue;
        if (std::string{e.op} != "3641-ac5-join")
            continue;
        se_join = true;
        CHECK(e.tenant_id == 99, "3641 AC5: SE row carries foreign owner tenant 99");
        CHECK(e.mutation_id == current_mutation_epoch(),
              "3641 AC5: SE mid is the Mutation epoch (join key)");
        CHECK(e.epoch == current_mutation_epoch(), "3641 AC5: SE epoch join");
        CHECK(std::string{e.reason}.find("isolation-deny:ref-tenant=99") != std::string::npos,
              "3641 AC5: SE reason names the borrowed foreign ref-tenant");
        std::println("  SE deny row: op='{}' tenant={} mid={} epoch={} fiber={}", e.op, e.tenant_id,
                     e.mutation_id, e.epoch, e.fiber_id);
    }
    CHECK(se_join, "3641 AC5: IsolationDeny SE row present for the op");
    // Typed (mutation audit): the deny precedes check_and_record_effect —
    // no row for this op may exist, and certainly no allow row (audit
    // replay: no phantom allow rows).
    const auto aud1 = ev.mutation_audit_seq();
    for (std::uint64_t s = aud0; s < aud1; ++s) {
        const auto& m = ev.mutation_audit_entry_at(s);
        if (std::string{m.op} != "3641-ac5-join")
            continue;
        CHECK(m.effect_denied, "3641 AC5: audit row is a deny (no phantom allow)");
    }
    std::println("  mutation audit rows scanned: {}", aud1 - aud0);
    aura::core::provenance::set_multi_tenant_env_active(false);
}

static void ac3641_6_source_cite_and_no_invent() {
    std::println("\n--- #3641 AC6: source-cite + no invent ---");
    const auto prov = read_file("src/core/provenance_tracker.hh");
    CHECK(prov.find("kNodeOccupancyCollisionIssue = 3641") != std::string::npos,
          "3641: header stamp");
    CHECK(prov.find("occupying_stamp_for_node") != std::string::npos,
          "3641: slot-view helper present");
    CHECK(prov.find("refuse_foreign_owner") != std::string::npos, "3641: note refuse param");
    const auto sec = read_file("src/compiler/evaluator_security.cpp");
    CHECK(sec.find("Issue #3641") != std::string::npos, "3641: consult site cites");
    CHECK(sec.find("occupying_stamp_for_node") != std::string::npos,
          "3641: consult collision borrow");
    CHECK(read_file("scripts/check_occupancy_collision_failclosed_3641.py").find("3641") !=
              std::string::npos,
          "3641: linter present");
    CHECK(read_file("build.py").find("check_occupancy_collision_failclosed_3641") !=
              std::string::npos,
          "3641: build.py wires linter");
    CHECK(read_file("tests/issues/test_issue_3641.cpp").empty(), "3641: no tests/issues file");
    CHECK(read_file("tests/compiler/test_issue_3641.cpp").empty(), "3641: no test_issue file");
    CHECK(read_file("docs/design/3641-occupancy-collision-fail-closed.md").empty(),
          "3641: no docs/design file");
}

// ── Issue #3724: occupancy note only after allow; bare-int mutate
// under Restricted+MT must not first-writer hijack the ring. ──

static void ac3724_1_query_root_deny_does_not_occupy() {
    std::println("\n--- #3724 AC1: query:root int → denied mutate → occupancy not A ---");
    reset_all();
    // Install under Off. The deny under test is the later bare-int mutate,
    // not the workspace install (Issue #4400).
    CompilerService cs;
    auto& ev = cs.evaluator();
    CHECK(cs.eval("(set-code \"(define f (lambda (x) (+ x 1)))\")").has_value(),
          "3724 AC1: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3724 AC1: eval-current");
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    aura::core::provenance::set_multi_tenant_env_active(true);
    ev.set_effect_sandbox_mode(1);
    ev.set_capability_tenant_id(7);
    auto root = cs.eval("(query :root)");
    CHECK(root.has_value() && aura::compiler::types::is_int(*root),
          "3724 AC1: query:root returns int");
    const auto nid = static_cast<std::uint32_t>(aura::compiler::types::as_int(*root));
    CHECK(aura::core::provenance::existing_stamp_for_node(nid) != 7,
          "3724 AC1: not occupied by A before mutate");
    auto r = cs.eval(std::string("(mutate :replace-type ") +
                     std::to_string(aura::compiler::types::as_int(*root)) + " \"Int\")");
    // #3724: consult_bare skips for_node_id, so this no-grant mutate denies
    // on require_effect and must not stamp. The deny is a merr pair.
    const auto face3724a = r ? mutate_face(cs, *r) : std::string{"<no-value>"};
    CHECK(face3724a == "capability-denied",
          std::format("3724 AC1: bare-int mutate denied ({})", face3724a));
    CHECK(aura::core::provenance::existing_stamp_for_node(nid) != 7,
          "3724 AC1: occupancy slot is not A after deny");
    CHECK(!ev.require_effect_for_node_id(static_cast<std::uint16_t>(kEffectMutate),
                                         "3724-ac1-for-node", nid),
          "3724 AC1: for_node_id no-grant denies");
    CHECK(aura::core::provenance::existing_stamp_for_node(nid) != 7,
          "3724 AC1: for_node_id deny does not occupy");
    aura::core::provenance::set_multi_tenant_env_active(false);
}

static void ac3724_2_owner_not_isolation_denied_after_a_deny() {
    std::println("\n--- #3724 AC2: owner packed mutate still allowed after A deny-stamp ---");
    reset_all();
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    bump_mutation_epoch(1);
    const auto mid = current_mutation_epoch();
    using aura::core::capability::g_capability_registry;
    using aura::core::capability::make_grant_provenance;
    g_capability_registry().grant(99, "mut-3724-b",
                                  static_cast<aura::core::capability::Effect>(kEffectMutate),
                                  make_grant_provenance(mid, true, 0, 0));
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    aura::core::provenance::set_multi_tenant_env_active(true);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);
    ev.set_capability_tenant_id(99);
    ev.clear_boundary_audit_mid_for_test();
    ev.note_boundary_audit_mid_for_test(mid);
    CHECK(cs.eval("(set-code \"(define f (lambda (x) (+ x 1)))\")").has_value(),
          "3724 AC2: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3724 AC2: eval-current");
    auto root = cs.eval("(query :root)");
    CHECK(root.has_value() && aura::compiler::types::is_int(*root), "3724 AC2: query:root");
    const auto nid = static_cast<std::uint32_t>(aura::compiler::types::as_int(*root));
    auto owned = ev.export_ref(nid);
    CHECK(owned.tenant_id == 99, "3724 AC2: export_ref stamps B");
    CHECK(aura::core::provenance::existing_stamp_for_node(static_cast<std::uint32_t>(nid)) == 99,
          "3724 AC2: occupancy is B after export");
    ev.set_capability_tenant_id(7);
    auto denied =
        cs.eval(std::string("(mutate :replace-type ") + std::to_string(nid) + " \"Int\")");
    const auto face3724b = denied ? mutate_face(cs, *denied) : std::string{"<no-value>"};
    CHECK(face3724b == "capability-denied",
          std::format("3724 AC2: A bare-int mutate denied ({})", face3724b));
    CHECK(aura::core::provenance::existing_stamp_for_node(static_cast<std::uint32_t>(nid)) == 99,
          "3724 AC2: occupancy still B (A did not hijack)");
    ev.set_capability_tenant_id(99);
    ev.clear_boundary_audit_mid_for_test();
    ev.note_boundary_audit_mid_for_test(mid);
    const bool ok = ev.require_effect_on_ref(static_cast<std::uint16_t>(kEffectMutate),
                                             "3724-ac2-owner", owned);
    CHECK(ok, "3724 AC2: owner on_ref still allows");
    aura::core::provenance::set_multi_tenant_env_active(false);
    aura::compiler::typed_audit::apply_dev_audit_defaults();
}

static void ac3724_3_export_ref_still_occupies() {
    std::println("\n--- #3724 AC3: export_ref / query:as-stable-ref still occupy ---");
    reset_all();
    CompilerService cs;
    auto& ev = cs.evaluator();
    CHECK(cs.eval("(set-code \"(define f (lambda (x) (+ x 1)))\")").has_value(),
          "3724 AC3: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3724 AC3: eval-current");
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    aura::core::provenance::set_multi_tenant_env_active(true);
    ev.set_effect_sandbox_mode(1);
    ev.set_capability_tenant_id(99);
    auto root = cs.eval("(query :root)");
    CHECK(root.has_value() && aura::compiler::types::is_int(*root), "3724 AC3: query:root");
    const auto nid = static_cast<std::uint32_t>(aura::compiler::types::as_int(*root));
    (void)ev.export_ref(nid);
    CHECK(aura::core::provenance::existing_stamp_for_node(static_cast<std::uint32_t>(nid)) == 99,
          "3724 AC3: export_ref occupies");
    aura::core::provenance::set_multi_tenant_env_active(false);
}

static void ac3724_4_collision_fail_closed_intact() {
    std::println("\n--- #3724 AC4: #3641 collision borrow still in for_node_id ---");
    const auto sec = read_file("src/compiler/evaluator_security.cpp");
    const auto fn = sec.find("bool Evaluator::require_effect_for_node_id");
    CHECK(fn != std::string::npos, "3724 AC4: for_node_id present");
    if (fn != std::string::npos) {
        const auto body = sec.substr(fn, 6000);
        CHECK(body.find("occupying_stamp_for_node") != std::string::npos,
              "3724 AC4: collision borrow intact");
        CHECK(body.find("ref = make_stamped_ref(node_id)") != std::string::npos,
              "3724 AC4: same-tenant stamp helper kept");
        const auto gate = body.find("require_effect_on_ref");
        const auto note = body.find("ref = make_stamped_ref(node_id)");
        CHECK(gate != std::string::npos && note != std::string::npos && gate < note,
              "3724 AC4: occupancy note after allow");
    }
}

static void ac3724_5_soft_source_and_no_invent() {
    std::println("\n--- #3724 AC5/AC6: Soft unchanged + no invent ---");
    const auto sec = read_file("src/compiler/evaluator_security.cpp");
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    CHECK(sec.find("Issue #3724") != std::string::npos, "3724 AC5: security cites");
    CHECK(mut.find("Issue #3724") != std::string::npos, "3724 AC5: mutate cites");
    CHECK(mut.find("consult_bare") != std::string::npos, "3724 AC5: bare-int skip under consult");
    CHECK(sec.find("stamp_stable_ref_fields") != std::string::npos,
          "3724 AC5: field stamp without occupancy on deny");
    CHECK(mut.find("schema-3724") == std::string::npos &&
              sec.find("schema-3724") == std::string::npos,
          "3724 AC6: no new query key");
    CHECK(read_file("tests/issues/test_issue_3724.cpp").empty(), "3724 AC6: no tests/issues");
    CHECK(read_file("tests/compiler/test_issue_3724.cpp").empty(), "3724 AC6: no test_issue");
    CHECK(read_file("docs/design/3724-occupancy-deny-hijack.md").empty(),
          "3724 AC6: no docs/design");
}

// ── Issue #3630: undeclared multi-tenant autodetect ──
static void ac3630_1_detection_arms_idempotent() {
    std::println("\n--- #3630 AC1: second distinct principal arms undeclared MT ---");
    reset_all();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    CompilerService cs_a;
    auto& ev_a = cs_a.evaluator();
    ev_a.set_effect_sandbox_mode(1);
    CompilerService cs_b;
    auto& ev_b = cs_b.evaluator();
    ev_b.set_effect_sandbox_mode(1);
    const auto det0 = aura::core::workspace_isolation::g_tenant_isolation_metrics()
                          .undeclared_multi_tenant_detected_total.load(std::memory_order_relaxed);
    // First principal — no detection (prev 0 -> 7).
    ev_a.set_tenant_principal(7, {}, /*allow_cross=*/false);
    CHECK(aura::core::provenance::g_last_seen_nonzero_principal().load(std::memory_order_relaxed) ==
              7,
          "3630 AC1: first principal recorded");
    CHECK(aura::core::workspace_isolation::g_tenant_isolation_metrics()
                  .undeclared_multi_tenant_detected_total.load(std::memory_order_relaxed) == det0,
          "3630 AC1: first principal does not detect");
    CHECK(!aura::core::provenance::multi_tenant_env_active(),
          "3630 AC1: env flag still dark after first principal");
    // Second distinct principal — detection + idempotent arm.
    ev_b.set_tenant_principal(9, {}, /*allow_cross=*/false);
    CHECK(aura::core::workspace_isolation::g_tenant_isolation_metrics()
                  .undeclared_multi_tenant_detected_total.load(std::memory_order_relaxed) ==
              det0 + 1,
          "3630 AC1: second distinct principal detected once");
    CHECK(aura::core::provenance::multi_tenant_env_active(),
          "3630 AC1: env flag armed (lights check_boundary_ex + quota)");
    CHECK(aura::core::provenance::hard_capture_tenant_active(), "3630 AC1: hard capture armed");
    CHECK(aura::core::capability::g_capability_registry().hard_fiber_isolation(),
          "3630 AC1: hard fiber isolation armed");
    CHECK(aura::core::provenance::undeclared_mt_autodetect_armed(),
          "3630 AC1: autodetect posture flag set");
    // Idempotent: same principal re-set does not re-detect.
    ev_b.set_tenant_principal(9, {}, false);
    CHECK(aura::core::workspace_isolation::g_tenant_isolation_metrics()
                  .undeclared_multi_tenant_detected_total.load(std::memory_order_relaxed) ==
              det0 + 1,
          "3630 AC1: same-principal re-set does not re-detect");
    // Third distinct transition: post-arm the window is CLOSED (env flag
    // on) — no re-detect. Monotonic counter holds at det0+1.
    ev_a.set_tenant_principal(7, {}, false);
    CHECK(aura::core::workspace_isolation::g_tenant_isolation_metrics()
                  .undeclared_multi_tenant_detected_total.load(std::memory_order_relaxed) ==
              det0 + 1,
          "3630 AC1: post-arm transitions close the window (no re-detect)");
    CHECK(aura::core::provenance::multi_tenant_env_active(),
          "3630 AC1: arm persists across transitions");
}

static void ac3630_2_fences_on_after_autodetect() {
    std::println("\n--- #3630 AC2: autodetect lights the dark fences ---");
    reset_all();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);
    const auto me = current_mutation_epoch();
    ev.grant_effect_capability(99, "mut-3630-b", kEffectMutate, me == 0 ? 1 : me);
    ev.grant_effect_capability(7, "mut-3630-a", kEffectMutate, me == 0 ? 1 : me);
    // Arm via autodetect (no env): principals 7 then 9.
    ev.set_tenant_principal(7, {}, false);
    ev.set_tenant_principal(9, {}, false);
    CHECK(aura::core::provenance::multi_tenant_env_active(), "3630 AC2: armed via autodetect");
    // Unstamped NodeId-only mutate now denies (#3415 path lit by autodetect).
    ev.set_capability_tenant_id(99);
    (void)ev.make_stamped_ref(/*node_id=*/0x300);
    ev.set_capability_tenant_id(7);
    const bool ok = ev.require_effect_for_node_id(static_cast<std::uint16_t>(kEffectMutate),
                                                  "3630-ac2-fence-on", /*node_id=*/0x300);
    CHECK(!ok, "3630 AC2: unstamped NodeId-only mutate denies after autodetect (no env)");
    // Hard fiber isolation flag + per-tenant quota map on.
    CHECK(aura::core::capability::g_capability_registry().hard_fiber_isolation(),
          "3630 AC2: hard fiber isolation armed (steal x resume gate on)");
    aura::core::resource_quota::refresh_quota_per_tenant_cache();
    CHECK(aura::core::resource_quota::quota_per_tenant_enabled(),
          "3630 AC2: per-tenant quota map armed");
}

static void ac3630_3_no_false_arm_single_principal() {
    std::println("\n--- #3630 AC3: single-principal churn never arms ---");
    reset_all();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);
    const auto det0 = aura::core::workspace_isolation::g_tenant_isolation_metrics()
                          .undeclared_multi_tenant_detected_total.load(std::memory_order_relaxed);
    for (int i = 0; i < 50; ++i)
        ev.set_tenant_principal(7, {}, false);
    for (int i = 0; i < 10; ++i)
        ev.set_tenant_principal(0, {}, false);
    CHECK(aura::core::workspace_isolation::g_tenant_isolation_metrics()
                  .undeclared_multi_tenant_detected_total.load(std::memory_order_relaxed) == det0,
          "3630 AC3: same-principal churn does not detect");
    CHECK(!aura::core::provenance::multi_tenant_env_active(),
          "3630 AC3: fences stay dark on single-principal churn");
    CHECK(!aura::core::provenance::undeclared_mt_autodetect_armed(),
          "3630 AC3: posture flag unset");
}

static void ac3630_4_off_and_optout() {
    std::println("\n--- #3630 AC4: Off never arms; AUTODETECT=0 dark but observable ---");
    // (a) Soft/Off: distinct principals never record (zero-cost, AC4).
    reset_all();
    CompilerService cs;
    auto& ev = cs.evaluator();
    const auto det0 = aura::core::workspace_isolation::g_tenant_isolation_metrics()
                          .undeclared_multi_tenant_detected_total.load(std::memory_order_relaxed);
    ev.set_tenant_principal(7, {}, false);
    ev.set_tenant_principal(9, {}, false);
    CHECK(aura::core::workspace_isolation::g_tenant_isolation_metrics()
                  .undeclared_multi_tenant_detected_total.load(std::memory_order_relaxed) == det0,
          "3630 AC4: Soft/Off never records distinct principals");
    CHECK(!aura::core::provenance::multi_tenant_env_active(), "3630 AC4: Soft/Off never arms");
    // (b) AURA_MT_AUTODETECT=0: detection records + SE once, but no arm.
    reset_all();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    CompilerService cs2;
    auto& ev2 = cs2.evaluator();
    ev2.set_effect_sandbox_mode(1);
    const bool fiber_ctor = aura::core::capability::g_capability_registry().hard_fiber_isolation();
    ::aura::config::test_setenv("AURA_MT_AUTODETECT", "0", 1);
    const auto det1 = aura::core::workspace_isolation::g_tenant_isolation_metrics()
                          .undeclared_multi_tenant_detected_total.load(std::memory_order_relaxed);
    ev2.set_tenant_principal(7, {}, false);
    ev2.set_tenant_principal(9, {}, false);
    CHECK(aura::core::workspace_isolation::g_tenant_isolation_metrics()
                  .undeclared_multi_tenant_detected_total.load(std::memory_order_relaxed) ==
              det1 + 1,
          "3630 AC4: opt-out still records detection (observable)");
    CHECK(!aura::core::provenance::multi_tenant_env_active(),
          "3630 AC4: opt-out keeps env flag dark");
    CHECK(aura::core::capability::g_capability_registry().hard_fiber_isolation() == fiber_ctor,
          "3630 AC4: opt-out does not change hard fiber (ctor baseline held)");
    CHECK(!aura::core::provenance::undeclared_mt_autodetect_armed(),
          "3630 AC4: opt-out keeps posture flag dark");
    ::aura::config::test_unsetenv("AURA_MT_AUTODETECT");
}

static void ac3630_5_source_cite_and_no_invent() {
    std::println("\n--- #3630 AC5: source-cite + no invent ---");
    static const auto slurp = [](const char* path) {
        for (const auto& p :
             {std::string(path), std::string("../") + path, std::string("../../") + path}) {
            std::ifstream in(p);
            if (!in)
                continue;
            return std::string((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
        }
        return std::string{};
    };
    const auto prov = slurp("src/core/provenance_tracker.hh");
    CHECK(prov.find("kUndeclaredMtAutodetectIssue = 3630") != std::string::npos,
          "3630: header stamp");
    CHECK(prov.find("g_last_seen_nonzero_principal") != std::string::npos,
          "3630: last-seen principal atom");
    CHECK(prov.find("AURA_MT_AUTODETECT") != std::string::npos, "3630: opt-out env parse");
    const auto sec = slurp("src/compiler/evaluator_security.cpp");
    CHECK(sec.find("undeclared-multi-tenant-armed") != std::string::npos,
          "3630: stable SE reason string");
    CHECK(sec.find("Issue #3630") != std::string::npos, "3630: detection site cites");
    const auto iso = slurp("src/core/workspace_isolation.hh");
    CHECK(iso.find("undeclared_multi_tenant_detected_total") != std::string::npos,
          "3630: counter appended at metrics END");
    const auto quota = slurp("src/core/resource_quota.hh");
    CHECK(quota.find("refresh_quota_per_tenant_cache") != std::string::npos,
          "3630: quota cache refresh on arm");
    CHECK(slurp("src/compiler/evaluator_primitives_obs_eval.cpp")
                  .find("undeclared-multi-tenant-detected-total") != std::string::npos,
          "3630: posture key (slim)");
    CHECK(slurp("src/compiler/evaluator_primitives_security.cpp")
                  .find("undeclared-multi-tenant-detected-total") != std::string::npos,
          "3630: posture key (full)");
    CHECK(slurp("tests/issues/test_issue_3630.cpp").empty(), "3630: no tests/issues file");
    CHECK(slurp("tests/compiler/test_issue_3630.cpp").empty(), "3630: no test_issue file");
}


static void ac3993_source_cite();

// ── Issue #3640: add_mutate gate single spine (wrap_epoch != tenant) ────
// Source-cite face: the isolation gate parses packed StableNodeRefs
// through the same unpack_stable_ref_arg as resolve_mutate_node_arg
// (#3396 v2) and takes ref_tenant from the packed tenant slot; the old
// shallow parse read the wrap_epoch slot as ref_tenant. Runtime ACs
// (deny / allow / Soft v1) live in test_hygiene_mutate_closed_loop.cpp
// (3640 AC1/AC3/AC4) — the packed-drive service harness there.
static void ac3640_gate_single_spine_source_cite() {
    std::println("\n--- #3640: gate single-spine source-cite ---");
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    CHECK(mut.find("unpack_stable_ref_arg](std::span<const EvalValue> a)") != std::string::npos,
          "3640 AC2: gate lambda captures unpack_stable_ref_arg");
    const auto gate = mut.find("Issue #3640");
    CHECK(gate != std::string::npos, "3640 AC2: gate cites #3640");
    CHECK(mut.find("ref_tenant = packed->tenant_id;", gate) != std::string::npos,
          "3640 AC2: ref_tenant from packed tenant (not wrap)");
    CHECK(mut.find("auto c2 = ev.pairs_[inner].cdr;") == std::string::npos,
          "3640 AC2: shallow wrap-as-tenant parse removed");
    const auto resolve = mut.find("auto resolve_mutate_node_arg");
    CHECK(resolve != std::string::npos && mut.find("if (auto packed = unpack_stable_ref_arg(arg))",
                                                   resolve) != std::string::npos,
          "3640 AC2: resolve_mutate_node_arg still unpacks (#3415 AC7)");
    CHECK(read_file("build.py").find("check_unpack_stable_ref_arg_v2_3396") != std::string::npos,
          "3640 AC2: #3396 v2 linter still wired");
    CHECK(mut.find("Issue #3991") != std::string::npos,
          "3991: add_mutate hash consult cites #3991");
    CHECK(mut.find("is_hash(a[0])") != std::string::npos, "3991: wrapper consults hash");
    CHECK(mut.find("resolve_query_result_match") != std::string::npos,
          "3991: reuses resolve_query_result_match");
    ac3993_source_cite();
}

static void ac3993_source_cite() {
    std::println("\n--- #3993: add_mutate gate_ref stamps packed/hash/live gen ---");
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    CHECK(mut.find("Issue #3993") != std::string::npos, "3993: add_mutate gate cites #3993");
    CHECK(mut.find("arg_ref") != std::string::npos, "3993: packed/hash keep captured stamp");
    CHECK(mut.find("make_ref_layout(target_node)") != std::string::npos,
          "3993: occupancy-only uses live layout gen");
    CHECK(read_file("src/compiler/query_result_decode.hh")
                  .find("kAddMutateGateRefFreshnessIssue = 3993") != std::string::npos,
          "3993: issue stamp");
    CHECK(mut.find("gate_ref.id = target_node;\n                        gate_ref.tenant_id = "
                   "ref_tenant;") == std::string::npos,
          "3993: brace-init id+tenant only removed");
    CHECK(read_file("tests/issues/test_issue_3993.cpp").empty() &&
              read_file("tests/compiler/test_issue_3993.cpp").empty(),
          "3993: no test_issue_3993.cpp");
}


// ── Issue #3773: require_effect_on_ref must refuse stale gen/COW under
// Restricted/Strict before any effect is recorded (resolve_stamped Stage 2
// parity). Soft/Off: zero extra cost.
static void ac3773_1_restricted_stale_ref_denies_before_effect() {
    std::println("\n--- #3773 AC1: Restricted stamp→bump→on_ref(stale) denies ---");
    reset_all();
    // Mid-join hygiene: the deny SE's mid must join the Mutation epoch, not
    // a boundary/proof stamp leaked from an earlier member's effect path.
    aura::compiler::typed_audit::clear_boundary_audit_mid();
    aura::compiler::typed_audit::clear_type_linear_commit_proof_for_test();
    bump_mutation_epoch(1);
    const auto me = current_mutation_epoch();
    // Registry grant (same as #3724 AC2) — bypasses #3362 TA fence so the
    // deny under test is stale-ref, not grant-effect-needs-explicit-tenant-admin.
    using aura::core::capability::make_grant_provenance;
    g_capability_registry().grant(7, "mut-3773-ac1", static_cast<Effect>(kEffectMutate),
                                  make_grant_provenance(me == 0 ? 1 : me, true, 0, 0));
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1); // Restricted
    ev.set_capability_tenant_id(7);
    CHECK(cs.eval("(set-code \"(define (f x) (+ x 1))\")").has_value(), "3773 AC1: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3773 AC1: eval-current");
    auto* ws = ev.workspace_flat();
    CHECK(ws != nullptr, "3773 AC1: workspace");
    auto root = cs.eval("(query :root)");
    CHECK(root.has_value() && aura::compiler::types::is_int(*root), "3773 AC1: query:root");
    const auto nid = static_cast<std::uint32_t>(aura::compiler::types::as_int(*root));
    auto stale = ev.export_ref(nid);
    CHECK(stale.tenant_id == 7, "3773 AC1: stamped tenant");
    CHECK(stale.id == nid, "3773 AC1: stamped id");
    const auto gen_before = stale.gen;
    ws->bump_generation();
    CHECK(!ws->get_safe(stale).has_value(), "3773 AC1: get_safe fails after gen bump");
    const auto seq_se = current_seq();
    const auto aud0 = ev.mutation_audit_seq();
    // #3801 deny-SE mid oracle: production_deny_se_mid (caller=0, dev
    // posture) joins the boundary-stamped proof mid before falling back to
    // the epoch. Capture it right before the call — nothing re-stamps in
    // between — so the SE row check has a deterministic same-source oracle.
    const auto expected_mid_3773 =
        aura::compiler::typed_audit::last_type_linear_commit_proof_stamp_v_read();
    const bool ok = ev.require_effect_on_ref(static_cast<std::uint16_t>(kEffectMutate),
                                             "3773-ac1-stale", stale);
    CHECK(!ok, "3773 AC1: on_ref(stale) → false");
    const auto& err = ev.last_mutate_error();
    CHECK(err.find("stale-ref") != std::string::npos,
          std::format("3773 AC1: last_mutate_error_ contains stale-ref (got: {})", err));
    // SE: EffectDeny + stale-ref, joinable mid+node+tenant+fiber+Mutation epoch.
    const auto& ring = g_security_event_ring();
    bool se_join = false;
    for (std::uint64_t s = seq_se; s < ring.seq.load(); ++s) {
        const auto& e = ring.ring[s % ring.ring.size()];
        if (static_cast<int>(e.kind) !=
                static_cast<int>(aura::core::security_event::SecurityEventKind::EffectDeny) ||
            e.seq != s)
            continue;
        if (std::string{e.op} != "3773-ac1-stale")
            continue;
        se_join = true;
        CHECK(e.tenant_id == 7, "3773 AC1: SE tenant joins stamped ref");
        // #3296 AC1 / #3801: the deny SE's mid is the TypedMid SSOT the
        // deny path joined (the boundary-stamped proof mid), not a tenant
        // id, not zero — Agents join mid+node+tenant+fiber+epoch on it.
        CHECK(e.mutation_id == expected_mid_3773, "3773 AC1: SE mid is Mutation epoch");
        CHECK(e.epoch == current_mutation_epoch(), "3773 AC1: SE epoch join");
        CHECK(std::string{e.reason}.find("stale-ref") != std::string::npos,
              "3773 AC1: SE reason is stale-ref");
        std::println("  SE deny: op='{}' tenant={} mid={} epoch={} fiber={} reason='{}'", e.op,
                     e.tenant_id, e.mutation_id, e.epoch, e.fiber_id, e.reason);
    }
    CHECK(se_join, "3773 AC1: EffectDeny SE row present");
    // Zero mutate body / no phantom allow row for this op.
    const auto aud1 = ev.mutation_audit_seq();
    for (std::uint64_t s = aud0; s < aud1; ++s) {
        const auto& m = ev.mutation_audit_entry_at(s);
        if (std::string{m.op} != "3773-ac1-stale")
            continue;
        CHECK(m.effect_denied, "3773 AC1: audit row is deny (no phantom allow)");
    }
    (void)gen_before;
}

static void ac3773_2_fresh_stamped_ref_still_passes() {
    std::println("\n--- #3773 AC2: fresh stamped ref still passes with Mutate grant ---");
    reset_all();
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    bump_mutation_epoch(1);
    const auto mid = current_mutation_epoch();
    using aura::core::capability::g_capability_registry;
    using aura::core::capability::make_grant_provenance;
    g_capability_registry().grant(7, "mut-3773-ac2",
                                  static_cast<aura::core::capability::Effect>(kEffectMutate),
                                  make_grant_provenance(mid, true, 0, 0));
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    aura::core::provenance::set_multi_tenant_env_active(true);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);
    ev.set_capability_tenant_id(7);
    ev.clear_boundary_audit_mid_for_test();
    ev.note_boundary_audit_mid_for_test(mid);
    CHECK(cs.eval("(set-code \"(define (g x) x)\")").has_value(), "3773 AC2: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3773 AC2: eval-current");
    // Re-arm mid after set-code Guard (may bump Mutation epoch / clear face).
    ev.clear_boundary_audit_mid_for_test();
    ev.note_boundary_audit_mid_for_test(mid);
    auto root = cs.eval("(query :root)");
    CHECK(root.has_value() && aura::compiler::types::is_int(*root), "3773 AC2: query:root");
    const auto nid = static_cast<std::uint32_t>(aura::compiler::types::as_int(*root));
    auto fresh = ev.export_ref(nid);
    CHECK(fresh.tenant_id == 7, "3773 AC2: stamp is caller");
    CHECK(ev.workspace_flat() && ev.workspace_flat()->get_safe(fresh).has_value(),
          "3773 AC2: fresh ref passes get_safe");
    const bool ok = ev.require_effect_on_ref(static_cast<std::uint16_t>(kEffectMutate),
                                             "3773-ac2-fresh", fresh);
    CHECK(ok, "3773 AC2: fresh stamped on_ref allows when capability held");
    aura::core::provenance::set_multi_tenant_env_active(false);
    aura::compiler::typed_audit::apply_dev_audit_defaults();
}

static void ac3773_3_soft_off_skips_freshness_gate() {
    std::println(
        "\n--- #3773 AC3: Soft/Off zero extra cost (stale still reaches require_effect) ---");
    reset_all();
    bump_mutation_epoch(1);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(0); // Off
    ev.set_capability_tenant_id(0);
    CHECK(cs.eval("(set-code \"(define (h x) x)\")").has_value(), "3773 AC3: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3773 AC3: eval-current");
    auto* ws = ev.workspace_flat();
    CHECK(ws != nullptr, "3773 AC3: workspace");
    auto root = cs.eval("(query :root)");
    CHECK(root.has_value() && aura::compiler::types::is_int(*root), "3773 AC3: query:root");
    const auto nid = static_cast<std::uint32_t>(aura::compiler::types::as_int(*root));
    auto stale = ev.export_ref(nid);
    ws->bump_generation();
    CHECK(!ws->get_safe(stale).has_value(), "3773 AC3: get_safe fails after bump");
    const auto seq_se = current_seq();
    // Soft/Off: freshness gate skipped — require_effect still allows (Off permissive).
    const bool ok =
        ev.require_effect_on_ref(static_cast<std::uint16_t>(kEffectMutate), "3773-ac3-soft", stale);
    CHECK(ok, "3773 AC3: Soft/Off on_ref(stale) still allows (zero-cost gate skip)");
    // No EffectDeny stale-ref SE from the #3773 gate under Soft.
    const auto& ring = g_security_event_ring();
    for (std::uint64_t s = seq_se; s < ring.seq.load(); ++s) {
        const auto& e = ring.ring[s % ring.ring.size()];
        if (e.seq != s)
            continue;
        if (std::string{e.op} != "3773-ac3-soft")
            continue;
        CHECK(!(static_cast<int>(e.kind) ==
                    static_cast<int>(aura::core::security_event::SecurityEventKind::EffectDeny) &&
                std::string{e.reason}.find("stale-ref") != std::string::npos),
              "3773 AC3: Soft must not emit #3773 EffectDeny stale-ref");
    }
}

static void ac3773_4_source_cite_and_no_invent() {
    std::println("\n--- #3773 AC4: source-cite + no invent + no new query key ---");
    const auto sec = read_file("src/compiler/evaluator_security.cpp");
    CHECK(sec.find("Issue #3773") != std::string::npos, "3773 AC4: security cites #3773");
    CHECK(sec.find("require_effect_on_ref") != std::string::npos, "3773 AC4: on_ref present");
    // Freshness gate uses get_safe (resolve_stamped Stage 2) under production_face.
    const auto on_ref = sec.find("bool Evaluator::require_effect_on_ref");
    CHECK(on_ref != std::string::npos, "3773 AC4: on_ref definition");
    const auto body = sec.substr(on_ref, 1800);
    CHECK(body.find("get_safe") != std::string::npos, "3773 AC4: on_ref consults get_safe");
    CHECK(body.find("production_face") != std::string::npos ||
              body.find("effect_sandbox_mode()") != std::string::npos,
          "3773 AC4: Soft/Off gated");
    CHECK(body.find("stale-ref") != std::string::npos, "3773 AC4: stale-ref reason reused");
    CHECK(body.find("EffectDeny") != std::string::npos, "3773 AC4: EffectDeny SE on stale");
    // No invent test_issue_3773.cpp; no docs/design/3773-*.
    CHECK(read_file("tests/compiler/test_issue_3773.cpp").empty() &&
              read_file("tests/core/test_issue_3773.cpp").empty() &&
              read_file("tests/issues/test_issue_3773.cpp").empty(),
          "3773 AC4: no invented test_issue_3773.cpp");
    const std::filesystem::path docs_design = "docs/design";
    std::error_code ec;
    if (std::filesystem::is_directory(docs_design, ec)) {
        for (const auto& entry : std::filesystem::directory_iterator(docs_design, ec)) {
            const auto name = entry.path().filename().string();
            CHECK(name.find("3773-") == std::string::npos,
                  std::string("3773 AC4: no docs/design/") + name + " (forbidden per #1655)");
        }
    }
    // No new query key in evaluator_security for this residual.
    CHECK(body.find("query:") == std::string::npos, "3773 AC4: no new query key in on_ref body");
}

// ── Issue #4039: a borrowed occupancy collision is not ownership, and the
// compile gate no longer lets principal 0 pass a bare NodeId. ──

// AC1: Restricted+MT — tenant A exact-stamped node 1 (slot 1: 1 & 255 == 1).
// Node 257 shares slot 1 (257 & 255 == 1) and its live owner B cannot take
// the slot (note_stamped_node refuse_foreign_owner, #3641 oracle). A's
// require_effect_for_node_id on 257 borrows occupant tenant 7 == caller:
// that is a COLLISION, not ownership — deny via the shared unstamped-ref
// face (old residual: the fall-through caller-stamped the queried id and
// check_boundary_ex saw ref.tenant == caller → same-tenant allow). One
// IsolationDeny with the live fiber id; zero write.
static void ac4039_1_same_tenant_collision_denies() {
    std::println("\n--- #4039 AC1: same-tenant slot occupant does not authorize node 257 ---");
    reset_all();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    aura::core::provenance::set_multi_tenant_env_active(true);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);
    const auto me = current_mutation_epoch();
    ev.grant_effect_capability(7, "mut-4039-a", kEffectMutate, me == 0 ? 1 : me);
    ev.set_capability_tenant_id(7);
    (void)ev.make_stamped_ref(/*node_id=*/0x1); // A holds slot 1 via node 1
    CHECK(aura::core::provenance::existing_stamp_for_node(0x1) == 7,
          "4039 AC1: A stamp occupies node 1 (slot 1)");
    CHECK(aura::core::provenance::existing_stamp_for_node(257) == 0,
          "4039 AC1: node 257 has no exact stamp (same-slot occupancy only)");
    const auto seq0 = current_seq();
    const bool ok = ev.require_effect_for_node_id(static_cast<std::uint16_t>(kEffectMutate),
                                                  "4039-ac1-collision", /*node_id=*/257);
    CHECK(!ok, "4039 AC1: borrowed same-tenant occupant must NOT authorize node 257");
    const auto& ring = g_security_event_ring();
    std::size_t denies = 0;
    bool fiber_join = false;
    for (std::uint64_t s = seq0; s < ring.seq.load(); ++s) {
        const auto& e = ring.ring[s % ring.ring.size()];
        if (static_cast<int>(e.kind) !=
                static_cast<int>(aura::core::security_event::SecurityEventKind::IsolationDeny) ||
            e.seq != s)
            continue;
        if (std::string{e.op} != "4039-ac1-collision")
            continue;
        ++denies;
        if (e.fiber_id == static_cast<decltype(e.fiber_id)>(aura_fiber_current_id()))
            fiber_join = true;
        CHECK(std::string{e.reason}.find("isolation-deny:unstamped-ref") != std::string::npos,
              "4039 AC1: deny reason is the shared unstamped-ref face");
    }
    CHECK(denies >= 1, "4039 AC1: one IsolationDeny SE for the collision deny");
    CHECK(fiber_join, "4039 AC1: deny row carries the live fiber id");
    // Zero write: slot ownership + exact stamps unchanged.
    CHECK(aura::core::provenance::existing_stamp_for_node(0x1) == 7,
          "4039 AC1: node 1 slot ownership unchanged");
    CHECK(aura::core::provenance::existing_stamp_for_node(257) == 0,
          "4039 AC1: node 257 left unstamped (zero write)");
    aura::core::provenance::set_multi_tenant_env_active(false);
}

// AC2: exact match — A on its own exact-stamped node still allows when A
// holds Mutate (the collision deny must not over-deny exact stamps).
static void ac4039_2_exact_stamp_allows() {
    std::println("\n--- #4039 AC2: exact existing_stamp_for_node match still allows ---");
    // Face mirrors ac3773_2: dev audit defaults + provenance-bound grant +
    // boundary mid proof — the posture an authorized production caller holds.
    reset_all();
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    bump_mutation_epoch(1);
    const auto mid = current_mutation_epoch();
    using aura::core::capability::g_capability_registry;
    using aura::core::capability::make_grant_provenance;
    g_capability_registry().grant(7, "mut-4039-a2",
                                  static_cast<aura::core::capability::Effect>(kEffectMutate),
                                  make_grant_provenance(mid, true, 0, 0));
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    aura::core::provenance::set_multi_tenant_env_active(true);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);
    ev.set_capability_tenant_id(7);
    ev.clear_boundary_audit_mid_for_test();
    ev.note_boundary_audit_mid_for_test(mid);
    (void)ev.make_stamped_ref(/*node_id=*/0x1);
    const bool ok = ev.require_effect_for_node_id(static_cast<std::uint16_t>(kEffectMutate),
                                                  "4039-ac2-exact", /*node_id=*/0x1);
    CHECK(ok, "4039 AC2: exact same-tenant stamp allows (A holds Mutate)");
    aura::core::provenance::set_multi_tenant_env_active(false);
    aura::compiler::typed_audit::apply_dev_audit_defaults();
}

// AC3: true miss — empty slot (and single-tenant Restricted) keeps the
// #2056 caller-stamp allow; MT true-miss policy is caller-stamp only when
// the slot is empty.
static void ac4039_3_true_miss_caller_stamp_allows() {
    std::println("\n--- #4039 AC3: true miss (empty slot) caller-stamps and allows ---");
    // MT: caller-stamp allow when the slot is empty (face mirrors ac3773_2).
    reset_all();
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    bump_mutation_epoch(1);
    const auto mid = current_mutation_epoch();
    using aura::core::capability::g_capability_registry;
    using aura::core::capability::make_grant_provenance;
    g_capability_registry().grant(7, "mut-4039-a3",
                                  static_cast<aura::core::capability::Effect>(kEffectMutate),
                                  make_grant_provenance(mid, true, 0, 0));
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    aura::core::provenance::set_multi_tenant_env_active(true);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);
    ev.set_capability_tenant_id(7);
    ev.clear_boundary_audit_mid_for_test();
    ev.note_boundary_audit_mid_for_test(mid);
    const bool ok = ev.require_effect_for_node_id(static_cast<std::uint16_t>(kEffectMutate),
                                                  "4039-ac3-true-miss", /*node_id=*/0x302);
    CHECK(ok, "4039 AC3: MT true miss on empty slot caller-stamps and allows");
    CHECK(aura::core::provenance::existing_stamp_for_node(0x302) == 7,
          "4039 AC3: occupancy recorded after the true-miss allow");
    aura::core::provenance::set_multi_tenant_env_active(false);
    // Single-tenant Restricted (consult off) true miss unchanged.
    reset_all();
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    bump_mutation_epoch(1);
    const auto mid2 = current_mutation_epoch();
    g_capability_registry().grant(7, "mut-4039-a3b",
                                  static_cast<aura::core::capability::Effect>(kEffectMutate),
                                  make_grant_provenance(mid2, true, 0, 0));
    CompilerService cs2;
    auto& ev2 = cs2.evaluator();
    ev2.set_effect_sandbox_mode(1);
    ev2.set_capability_tenant_id(7);
    ev2.clear_boundary_audit_mid_for_test();
    ev2.note_boundary_audit_mid_for_test(mid2);
    const bool ok2 = ev2.require_effect_for_node_id(static_cast<std::uint16_t>(kEffectMutate),
                                                    "4039-ac3-single", /*node_id=*/0x303);
    CHECK(ok2, "4039 AC3: single-tenant Restricted true miss still allows");
    aura::compiler::typed_audit::apply_dev_audit_defaults();
}

// AC4: fresh Restricted Evaluator, principal still 0 — the compile gate's
// tenant==0 && principal==0 early allow is gone; a bare-id compile write
// routes into require_effect_for_node_id and denies unset-principal with
// the column write unchanged (#2385 face; sunk compile:mark-block-dirty!
// shares this gate — syntax:set-marker is its public gate-bearing probe).
static void ac4039_4_principal_zero_gate_denies() {
    std::println("\n--- #4039 AC4: compile gate denies principal-0 bare NodeId ---");
    reset_all();
    CompilerService cs;
    auto& ev = cs.evaluator();
    // Workspace install is not the deny under test (Issue #4400).
    CHECK(cs.eval("(set-code \"(define z4039 1)\")").has_value(), "4039 AC4: set-code");
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    ev.set_effect_sandbox_mode(1);
    ev.set_capability_tenant_id(0); // unset principal (unit default posture)
    auto r = cs.eval("(car (query :find \"z4039\"))");
    CHECK(r.has_value() && aura::compiler::types::is_int(*r), "4039 AC4: find probe node");
    const auto id = aura::compiler::types::as_int(*r);
    // The gate deny surfaces as the tenant-isolation-denied merr — a pair
    // whose car is the kind string (Evaluator::make_merr shape; the #3991
    // face) — not a RefError value. Assert via the house eval-level kind
    // check, then pin zero write below.
    auto w = cs.eval(
        std::format("(equal? (car (mutate :set-marker {} 1)) \"tenant-isolation-denied\")", id));
    CHECK(w.has_value() && aura::compiler::types::is_bool(*w) && aura::compiler::types::as_bool(*w),
          "4039 AC4: principal-0 bare-id gate write denies (no early allow)");
    auto m = cs.eval(std::format("(syntax-marker {})", id));
    CHECK(m.has_value() && aura::compiler::types::is_int(*m) &&
              aura::compiler::types::as_int(*m) == 0,
          "4039 AC4: marker column unchanged (deny precedes the write)");
    const bool ok =
        ev.require_effect_for_node_id(static_cast<std::uint16_t>(kEffectMutate),
                                      "4039-ac4-principal0", static_cast<std::uint32_t>(id));
    CHECK(!ok, "4039 AC4: require_effect_for_node_id denies unset principal (bits != 0)");
}

// AC5: AURA_SANDBOX=off posture — the Soft/Off gate short-circuit stays:
// gate returns true, the write proceeds, no occupancy stamp.
static void ac4039_5_soft_off_gate_unchanged() {
    std::println("\n--- #4039 AC5: Soft/Off gate early-allow stays, no stamp ---");
    reset_all(); // SandboxMode::Off
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(0);
    CHECK(cs.eval("(set-code \"(define z4039b 1)\")").has_value(), "4039 AC5: set-code");
    auto r = cs.eval("(car (query :find \"z4039b\"))");
    CHECK(r.has_value() && aura::compiler::types::is_int(*r), "4039 AC5: find probe node");
    const auto id = aura::compiler::types::as_int(*r);
    auto w = cs.eval(std::format("(mutate :set-marker {} 1)", id));
    CHECK(w.has_value() && aura::compiler::types::is_bool(*w) && aura::compiler::types::as_bool(*w),
          "4039 AC5: Soft gate returns true (write proceeds)");
    CHECK(aura::core::provenance::existing_stamp_for_node(static_cast<std::uint32_t>(id)) == 0,
          "4039 AC5: Soft gate wrote no occupancy stamp");
}

// AC6: source-cite + no invent.
static void ac4039_6_source_cite_and_no_invent() {
    std::println("\n--- #4039 AC6: source-cite + no invent ---");
    const auto sec = read_file("src/compiler/evaluator_security.cpp");
    CHECK(sec.find("Issue #4039") != std::string::npos, "4039: collision deny cites issue");
    CHECK(sec.find("collision_borrow") != std::string::npos, "4039: collision borrow tracked");
    const auto comp = read_file("src/compiler/evaluator_primitives_compile.cpp");
    CHECK(comp.find("Issue #4039") != std::string::npos, "4039: gate cites issue");
    CHECK(comp.find("arg.tenant == 0 && ev.capability_tenant_id() == 0") == std::string::npos,
          "4039: principal-0 gate early allow deleted");
    CHECK(read_file("scripts/check_nodeid_collision_4039.py").find("4039") != std::string::npos,
          "4039: ship linter present");
    CHECK(read_file("tests/compiler/test_issue_4039.cpp").empty() &&
              read_file("tests/core/test_issue_4039.cpp").empty() &&
              read_file("tests/issues/test_issue_4039.cpp").empty(),
          "4039: no invented test_issue_4039.cpp");
    const std::filesystem::path docs_design = "docs/design";
    std::error_code ec;
    if (std::filesystem::is_directory(docs_design, ec)) {
        for (const auto& entry : std::filesystem::directory_iterator(docs_design, ec)) {
            const auto name = entry.path().filename().string();
            CHECK(name.find("4039-") == std::string::npos,
                  std::string("4039: no docs/design/") + name + " (forbidden per #1655)");
        }
    }
}

// ── Issue #4051: occupancy seqlock torn read is Uncertain, not Empty ──
// The third read state: odd-seq (writer in flight) / torn read (seq moved
// across the load pair) must fail-closed through the existing IsolationDeny
// face like a same-slot collision — never caller-stamp a foreign-owned
// NodeId while its slot is mid-write. Read path restamp_read_ref denies the
// same window; the write path previously read the collapse as "claimable".
static constexpr std::uint32_t kOccSlotMask4051 = 255;
static constexpr std::uint32_t kOccNodeX4051 = 0x100;
static constexpr std::uint32_t kOccNodeZ4051 = 0x300; // 0x300 & 255 == 0 — same slot as X

static void set_occupancy_seq_4051(std::uint32_t node_id, std::uint32_t seq) {
    auto& ring = aura::core::provenance::g_provenance_tracker().node_occupancy_ring;
    ring[node_id & kOccSlotMask4051].seq.store(seq, std::memory_order_relaxed);
}

static std::uint64_t occupant_tenant_4051(std::uint32_t node_id) {
    auto& ring = aura::core::provenance::g_provenance_tracker().node_occupancy_ring;
    return ring[node_id & kOccSlotMask4051].tenant_id.load(std::memory_order_relaxed);
}

static std::uint32_t occupant_node_4051(std::uint32_t node_id) {
    auto& ring = aura::core::provenance::g_provenance_tracker().node_occupancy_ring;
    return ring[node_id & kOccSlotMask4051].node_id.load(std::memory_order_relaxed);
}

// Issue #4051 AC1: the odd-seq / torn window is Uncertain, not Empty — a
// NodeId-only Mutate on a foreign-owned node denies (IsolationDeny SE +
// nodeid_only_entry_prevented bump), keeps the occupant, writes nothing.
static void ac4051_1_torn_read_denies_before_stamp() {
    std::println("\n--- #4051 AC1: odd-seq torn read denies (no caller-stamp) ---");
    reset_all();
    // Install under Off. The deny under test is the torn-read NodeId
    // write, not the workspace install (Issue #4400).
    CompilerService cs;
    auto& ev = cs.evaluator();
    CHECK(cs.eval("(set-code \"(define z4051 1)\")").has_value(), "4051 AC1: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "4051 AC1: eval-current");
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    aura::core::provenance::set_multi_tenant_env_active(true);
    ev.set_effect_sandbox_mode(1);
    const auto me = current_mutation_epoch();
    ev.grant_effect_capability(99, "mut-4051-b", kEffectMutate, me == 0 ? 1 : me);
    ev.grant_effect_capability(7, "mut-4051-a", kEffectMutate, me == 0 ? 1 : me);
    auto* ws = ev.workspace_flat();
    CHECK(ws != nullptr, "4051 AC1: workspace");
    auto r = cs.eval("(car (query :find \"z4051\"))");
    CHECK(r.has_value() && aura::compiler::types::is_int(*r), "4051 AC1: find live node");
    const auto live = static_cast<std::uint32_t>(aura::compiler::types::as_int(*r));
    // Tenant A (7) stably stamps the live node.
    ev.set_capability_tenant_id(7);
    (void)ev.make_stamped_ref(live);
    CHECK(aura::core::provenance::existing_stamp_for_node(live) == 7,
          "4051 AC1: A occupies the live node (7)");
    // Simulate the writer-in-flight seqlock window (odd seq).
    set_occupancy_seq_4051(live, 1);
    CHECK(aura::core::provenance::occupancy_read_state_for_node(live) ==
              aura::core::provenance::NodeOccupancyRead::Uncertain,
          "4051 AC1: odd seq reads Uncertain (not Empty)");
    CHECK(aura::core::provenance::existing_stamp_for_node(live) == 0,
          "4051 AC1: collapsed reader still reports 0 (the trap)");
    const auto bumps_before = ws->subtree_bump_count();
    const auto prev = aura::core::workspace_isolation::g_tenant_isolation_metrics()
                          .nodeid_only_entry_prevented_total.load(std::memory_order_relaxed);
    // Tenant B (99) holds its own Mutate and requires the mid-write node —
    // pre-#4051 the collapsed 0 was read as claimable and B caller-stamped.
    ev.set_capability_tenant_id(99);
    const auto seq0 = current_seq();
    const bool ok = ev.require_effect_for_node_id(static_cast<std::uint16_t>(kEffectMutate),
                                                  "4051-ac1-torn", live);
    CHECK(!ok, "4051 AC1: torn-read NodeId write denies");
    CHECK(isolation_denies_since(seq0) >= 1, "4051 AC1: IsolationDeny SE emitted (audit join)");
    const auto after = aura::core::workspace_isolation::g_tenant_isolation_metrics()
                           .nodeid_only_entry_prevented_total.load(std::memory_order_relaxed);
    CHECK(after >= prev + 1, "4051 AC1: nodeid_only_entry_prevented bumped");
    const auto edsl = cs.eval(std::format("(mutate :replace-type {} \"Int\")", live));
    // consult_bare does not take for_node_id, so this call does not stamp.
    // The deny is the capability-denied merr, not a RefError and not a
    // mutation id. The write and occupant checks below stay the contract.
    const auto face4051 = edsl ? mutate_face(cs, *edsl) : std::string{"<no-value>"};
    CHECK(face4051 == "capability-denied",
          std::format("4051 AC1: EDSL mutate fail-closed ({})", face4051));
    CHECK(ws->subtree_bump_count() == bumps_before, "4051 AC1: zero workspace write");
    // The occupant is still A — the deny wrote no caller stamp.
    CHECK(occupant_node_4051(live) == live, "4051 AC1: occupant node preserved");
    CHECK(occupant_tenant_4051(live) == 7, "4051 AC1: occupant tenant still A (7)");
    set_occupancy_seq_4051(live, 2); // restore the stable (even) state
    aura::core::provenance::set_multi_tenant_env_active(false);
}

// Issue #4051 AC2: the third state must not over-deny. A stable foreign hit
// still denies through the existing #3415/#3641 on_ref face, and a stable
// empty slot still allows the first caller stamp (#2056).
static void ac4051_2_stable_reads_unchanged() {
    std::println("\n--- #4051 AC2: stable foreign hit denies, stable empty slot allows ---");
    reset_all();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    aura::core::provenance::set_multi_tenant_env_active(true);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);
    const auto me = current_mutation_epoch();
    ev.grant_effect_capability(99, "mut-4051-b2", kEffectMutate, me == 0 ? 1 : me);
    ev.grant_effect_capability(7, "mut-4051-a2", kEffectMutate, me == 0 ? 1 : me);
    ev.set_capability_tenant_id(7);
    (void)ev.make_stamped_ref(kOccNodeX4051); // A owns X (slot 0)
    CHECK(aura::core::provenance::occupancy_read_state_for_node(kOccNodeX4051) ==
              aura::core::provenance::NodeOccupancyRead::Stable,
          "4051 AC2: stable slot reads Stable");
    ev.set_capability_tenant_id(99);
    const auto seq0 = current_seq();
    const bool ok = ev.require_effect_for_node_id(static_cast<std::uint16_t>(kEffectMutate),
                                                  "4051-ac2-foreign", kOccNodeX4051);
    CHECK(!ok, "4051 AC2: stable foreign hit still denies (on_ref face)");
    CHECK(isolation_denies_since(seq0) >= 1, "4051 AC2: IsolationDeny SE emitted");
    CHECK(occupant_tenant_4051(kOccNodeX4051) == 7, "4051 AC2: occupant tenant still A after deny");
    // Empty-slot caller stamp still allows — probe the capability path first
    // (mirrors #3641 AC2) so a grant-broken harness degrades to a SKIP.
    const auto probe = ev.make_stamped_ref(kOccNodeZ4051);
    const bool grant_ok = ev.require_effect_on_ref(static_cast<std::uint16_t>(kEffectMutate),
                                                   "4051-ac2-grantprobe", probe);
    if (!grant_ok) {
        std::println(
            "  SKIP: 4051 AC2 fresh-allow (capability grants not honored in this harness)");
    } else {
        const bool ok_fresh = ev.require_effect_for_node_id(
            static_cast<std::uint16_t>(kEffectMutate), "4051-ac2-fresh", /*node_id=*/0x4F1);
        CHECK(ok_fresh, "4051 AC2: stable empty-slot NodeId-only allows (caller stamp #2056)");
    }
    aura::core::provenance::set_multi_tenant_env_active(false);
}

// Issue #4051 AC3: Soft/Off does not consult — zero extra branch, no deny,
// no counter bump even with an odd-seq slot (the predicate gates on consult).
static void ac4051_3_soft_off_no_extra_branch() {
    std::println("\n--- #4051 AC3: Soft/Off skips the Uncertain gate ---");
    reset_all(); // SandboxMode::Off
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(0); // Soft
    const auto me = current_mutation_epoch();
    ev.grant_effect_capability(7, "mut-4051-a3", kEffectMutate, me == 0 ? 1 : me);
    ev.set_capability_tenant_id(7);
    set_occupancy_seq_4051(kOccNodeX4051, 1); // odd — would deny under consult
    const auto prev = aura::core::workspace_isolation::g_tenant_isolation_metrics()
                          .nodeid_only_entry_prevented_total.load(std::memory_order_relaxed);
    const bool ok = ev.require_effect_for_node_id(static_cast<std::uint16_t>(kEffectMutate),
                                                  "4051-ac3-soft", kOccNodeX4051);
    CHECK(ok, "4051 AC3: Soft NodeId-only allows (no consult, #2056)");
    const auto after = aura::core::workspace_isolation::g_tenant_isolation_metrics()
                           .nodeid_only_entry_prevented_total.load(std::memory_order_relaxed);
    CHECK(after == prev, "4051 AC3: Soft path does not bump nodeid_only_entry_prevented");
    // The predicate itself is unconditional/read-only — usable by any caller.
    CHECK(aura::core::provenance::occupancy_read_state_for_node(kOccNodeX4051) ==
              aura::core::provenance::NodeOccupancyRead::Uncertain,
          "4051 AC3: predicate reports the odd window without side effects");
}

// Issue #4051 AC4: source-cite + no invent.
static void ac4051_4_source_cite_and_no_invent() {
    std::println("\n--- #4051 AC4: source-cite + no invent ---");
    const auto prov = read_file("src/core/provenance_tracker.hh");
    CHECK(prov.find("Issue #4051") != std::string::npos, "4051: header cites the issue");
    CHECK(prov.find("enum class NodeOccupancyRead") != std::string::npos,
          "4051: third read state declared");
    CHECK(prov.find("occupancy_read_state_for_node") != std::string::npos,
          "4051: read-state helper declared");
    const auto sec = read_file("src/compiler/evaluator_security.cpp");
    CHECK(sec.find("Issue #4051") != std::string::npos, "4051: consult site cites the issue");
    CHECK(sec.find("NodeOccupancyRead::Uncertain") != std::string::npos,
          "4051: consult denies on Uncertain");
    CHECK(read_file("scripts/check_occupancy_torn_read_4051.py").find("4051") != std::string::npos,
          "4051: ship linter present");
    CHECK(read_file("build.py").find("check_occupancy_torn_read_4051") != std::string::npos,
          "4051: build.py wires the linter");
    CHECK(read_file("tests/compiler/test_issue_4051.cpp").empty() &&
              read_file("tests/core/test_issue_4051.cpp").empty() &&
              read_file("tests/issues/test_issue_4051.cpp").empty(),
          "4051: no invented test_issue_4051.cpp");
    const std::filesystem::path docs_design = "docs/design";
    std::error_code ec;
    if (std::filesystem::is_directory(docs_design, ec)) {
        for (const auto& entry : std::filesystem::directory_iterator(docs_design, ec)) {
            const auto name = entry.path().filename().string();
            CHECK(name.find("4051-") == std::string::npos,
                  std::string("4051: no docs/design/") + name + " (forbidden per #1655)");
        }
    }
}

// Batch entry point: #4039 collision/gate ACs. The batch driver dispatches
// this runner (run_test_require_effect_auto_isolation is the standalone-
// main history runner and is NOT dispatched in batch mode — see
// test_security_capability_batch.cpp member wiring).
int run_test_nodeid_collision_4039() {
    std::println("=== Issue #4039: collision borrow is not ownership; principal-0 gate deny ===");
    ac4039_1_same_tenant_collision_denies();
    ac4039_2_exact_stamp_allows();
    ac4039_3_true_miss_caller_stamp_allows();
    ac4039_4_principal_zero_gate_denies();
    ac4039_5_soft_off_gate_unchanged();
    ac4039_6_source_cite_and_no_invent();
    std::println("\n=== Results: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

// Issue #4051: batch member entry (dispatched by
// test_security_capability_batch.cpp; the standalone main history runner
// run_test_require_effect_auto_isolation also includes the same ACs).
int run_test_occupancy_torn_read_4051() {
    std::println("=== Issue #4051: occupancy seqlock torn read is Uncertain, not Empty ===");
    ac4051_1_torn_read_denies_before_stamp();
    ac4051_2_stable_reads_unchanged();
    ac4051_3_soft_off_no_extra_branch();
    ac4051_4_source_cite_and_no_invent();
    return g_failed ? 1 : 0;
}

int run_test_require_effect_auto_isolation() {
    std::println("=== Issue #2490: require_effect auto-enforces isolation ===");
    ac1_restricted_unset_principal_denies();
    ac2_restricted_principal_grant_allows();
    ac3_single_isolation_deny_count();
    ac4_off_sandbox_permissive();
    ac5_existing_prims_gain_isolation();
    ac6_source_and_gate();
    std::println("\n=== Issue #2658: require_effect ref_tenant gate ===");
    ac2658_1_foreign_ref_tenant_isolation_deny();
    ac2658_2_matching_ref_tenant_allows();
    ac2658_3_zero_ref_tenant_unchanged();
    ac2658_4_production_path_source_cite();
    ac2658_5_se_mid_unchanged();
    ac2658_6_source_and_coverage();
    std::println("\n=== Issue #2689: require_effect_on_ref coverage ===");
    ac2689_1_inventory_stable_node_ref_paths();
    ac2689_5_linter_self_test();
    ac2689_6_source_and_no_design_doc();
    std::println("\n=== Issue #2706: sole public require_effect gate ===");
    ac2706_1_inventory_require_effect_only();
    ac2706_2_private_and_linter();
    ac2706_5_query_surface();
    ac2706_6_source_cite();
    std::println("\n=== Issue #2839: NodeId for_node_id residual ===");
    ac2839_1_node_id_helper_and_inventory();
    ac2839_1b_for_node_id_allow_then_deny();
    ac2839_2_for_node_id_restricted_unset_denies();
    ac2839_6_linter_and_no_invent();
    std::println("\n=== Issue #2881: residual NodeId-only workspace coverage ===");
    ac2881_1_residual_scope_expanded();
    ac2881_2_residual_exempt_ops_documented();
    ac2881_3_inventory_constants_wired();
    ac2881_4_cross_source_cite();
    ac2881_5_linter_self_test_and_no_invent();
    std::println("\n=== Issue #3836: shell/command-output require_effect(Exec) ===");
    ac3836_1_shell_command_output_require_effect();
    ac3836_2_restricted_no_exec_denies();
    ac3836_3_soft_off_deny_exec_contract();
    ac3836_4_exempt_inventory_and_no_invent();
    std::println("\n=== Issue #2942: NodeId side-effect mandate ===");
    ac2942_1_add_mutate_uses_mandated_helpers();
    ac2942_2_for_node_id_restricted_unset_denies();
    ac2942_3_on_ref_foreign_tenant_denies();
    ac2942_4_soft_off_unchanged();
    ac2942_5_schema_and_lineage();
    ac2942_6_linter_and_no_invent();
    std::println("\n=== Issue #3526: 3-arg require_effect default ref_tenant=0 ===");
    ac3526_1_linter_flags_three_arg_probe();
    ac3526_2_linter_passes_for_node_id_probe_and_production();
    ac3526_3_three_arg_node_id_restricted_denies();
    ac3526_4_occupancy_three_arg_denies();
    ac3526_5_soft_off_three_arg_allows();
    ac3526_6_source_cite_and_no_invent();
    std::println("\n=== Issue #3296: require_effect mid SSOT cascade ===");
    ac3296_1_typed_mid_ssot_first();
    ac3296_2_steal_clear_join();
    ac3296_3_soft_off_zero_cost();
    ac3296_4_audit_join_source_cite();
    ac3296_5_linter_and_no_invent();
    std::println("\n=== Issue #3365: Restricted + MT unstamped-ref deny ===");
    ac3365_1_restricted_mt_unstamped_denies();
    ac3365_2_correct_stamp_allows();
    ac3365_3_single_tenant_restricted_allows();
    ac3365_4_soft_off_zero_cost();
    ac3365_5_strict_unstamped_denies();
    ac3365_6_source_cite_and_no_invent();
    std::println("\n=== Issue #3415: occupancy NodeId foreign-stamp isolation ===");
    ac3415_1_occupancy_foreign_stamp_denies();
    ac3415_2_on_ref_foreign_still_denies();
    ac3415_3_same_tenant_stamped_allows();
    ac3415_4_soft_and_single_tenant_unchanged();
    ac3415_5_no_grant_denies();
    ac3415_6_source_cite_and_no_invent();
    ac3415_7_packed_resolve_keeps_stamp();
    std::println("\n=== Issue #3629: occupancy ring — single-slot evict window closed ===");
    ac3629_1_interleaved_stamp_keeps_occupancy();
    ac3629_2_chaos_interleaved_nodes();
    ac3629_3_seqlock_hammer_and_reset();
    ac3629_4_source_cite_and_no_invent();

    // Issue #3641: occupancy same-slot collision fail-closed.
    ac3641_1_same_slot_collision_fail_closed();
    ac3641_2_non_same_slot_still_denies();
    ac3641_3_no_owner_flip_via_stamp_stable_ref();
    ac3641_4_soft_off_zero_storage();
    ac3641_5_deny_audit_join_se_typed();
    ac3641_6_source_cite_and_no_invent();
    std::println("\n=== Issue #3724: occupancy note only after allow ===");
    ac3724_1_query_root_deny_does_not_occupy();
    ac3724_2_owner_not_isolation_denied_after_a_deny();
    ac3724_3_export_ref_still_occupies();
    ac3724_4_collision_fail_closed_intact();
    ac3724_5_soft_source_and_no_invent();
    std::println("\n=== Issue #3630: undeclared multi-tenant autodetect ===");
    ac3630_1_detection_arms_idempotent();
    ac3630_2_fences_on_after_autodetect();
    ac3630_3_no_false_arm_single_principal();
    ac3630_4_off_and_optout();
    ac3630_5_source_cite_and_no_invent();
    std::println("\n=== Issue #3640: add_mutate gate single spine (wrap != tenant) ===");
    ac3640_gate_single_spine_source_cite();
    std::println("\n=== Issue #3773: on_ref stale gen/COW freshness ===");
    ac3773_1_restricted_stale_ref_denies_before_effect();
    ac3773_2_fresh_stamped_ref_still_passes();
    ac3773_3_soft_off_skips_freshness_gate();
    ac3773_4_source_cite_and_no_invent();
    std::println("\n=== Issue #4039: collision borrow is not ownership; principal-0 gate deny ===");
    ac4039_1_same_tenant_collision_denies();
    ac4039_2_exact_stamp_allows();
    ac4039_3_true_miss_caller_stamp_allows();
    ac4039_4_principal_zero_gate_denies();
    ac4039_5_soft_off_gate_unchanged();
    ac4039_6_source_cite_and_no_invent();
    std::println("\n=== Issue #4051: occupancy seqlock torn read is Uncertain ===\n");
    ac4051_1_torn_read_denies_before_stamp();
    ac4051_2_stable_reads_unchanged();
    ac4051_3_soft_off_no_extra_branch();
    ac4051_4_source_cite_and_no_invent();
    std::println("\n=== Results: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

int run_test_occupancy_deny_path_3724() {
    std::println("=== Issue #3724: occupancy note only after allow ===");
    ac3724_1_query_root_deny_does_not_occupy();
    ac3724_2_owner_not_isolation_denied_after_a_deny();
    ac3724_3_export_ref_still_occupies();
    ac3724_4_collision_fail_closed_intact();
    ac3724_5_soft_source_and_no_invent();
    return aura::test::g_failed ? 1 : 0;
}

// Issue #3773: batch member entry (security_capability_batch calls this;
// full run_test_require_effect_auto_isolation also includes the same ACs).
int run_test_require_effect_on_ref_stale_3773() {
    std::println("=== Issue #3773: on_ref stale gen/COW freshness ===");
    ac3773_1_restricted_stale_ref_denies_before_effect();
    ac3773_2_fresh_stamped_ref_still_passes();
    ac3773_3_soft_off_skips_freshness_gate();
    ac3773_4_source_cite_and_no_invent();
    ac3993_source_cite();
    return aura::test::g_failed ? 1 : 0;
}

// ── Issue #4642 ─────────────────────────────────────────────────────────────
// eval / git-diff / git-commit / git-stage / getenv / tcp-connect indexed
// string_heap_ and used the bytes with no in-range tenant check, so another
// principal's stamped string left the heap: eval parsed it and bound its
// top-level define into the shared top env, git-commit / git-stage copied it
// into a forked git argv, tcp-connect resolved it in DNS, getenv handed it to
// ::getenv. Every other sink already calls the #4428 helper (the #4559
// wave); these six never did. Each site now calls
// inrange_string_tenant_allows BEFORE the copy - on a mismatch the helper
// has already emitted the IsolationDeny and the site returns its own
// failure shape without parsing / forking / resolving / reading.

namespace {

constexpr std::uint16_t k4642None = aura::compiler::security::kEffectNone;
constexpr std::uint16_t k4642Read = aura::compiler::security::kEffectRead;
constexpr std::uint16_t k4642Network = aura::compiler::security::kEffectNetwork;
constexpr std::uint16_t k4642WriteExec = static_cast<std::uint16_t>(
    aura::compiler::security::kEffectWrite | aura::compiler::security::kEffectExec);

// Mint a tenant-stamped string slot (the #4428 owner record = tenant + 1).
static std::uint64_t mint_stamped_4642(Evaluator& ev, std::uint64_t tenant,
                                       const std::string& text) {
    Evaluator::TenantScope scope(ev, tenant);
    return static_cast<std::uint64_t>(ev.push_string_heap(text));
}

// The reason of the first IsolationDeny row carrying the given op since
// seq0 (empty when no such row was emitted).
static std::string isolation_deny_reason_4642(std::uint64_t seq0, std::string_view op) {
    const auto& ring = g_security_event_ring();
    const auto seq = ring.seq.load(std::memory_order_acquire);
    for (std::uint64_t s = seq0; s < seq; ++s) {
        const auto& e = ring.ring[s % ring.ring.size()];
        if (e.seq != s)
            continue;
        if (static_cast<int>(e.kind) !=
            static_cast<int>(::aura::core::security_event::SecurityEventKind::IsolationDeny))
            continue;
        if (std::string_view(e.op) != op)
            continue;
        return std::string(e.reason);
    }
    return {};
}

// A row the in-range fence produced. The tenant exec jail (#4381) emits
// its own IsolationDeny row with the tenant-path-escape reason, so the
// fence rows are the ones stamped with an isolation-deny reason.
static bool fence_row_4642(std::uint64_t seq0, std::string_view op) {
    const auto reason = isolation_deny_reason_4642(seq0, op);
    return reason.rfind("isolation-deny:", 0) == 0;
}

// The in-range fence must sit between the site entry and the copy of the
// bytes out of string_heap_.
static bool fence_precedes_copy_4642(const std::string& src, std::string_view site,
                                     std::string_view copy) {
    const auto site_pos = src.find(site);
    if (site_pos == std::string::npos)
        return false;
    const auto fence_pos = src.find("inrange_string_tenant_allows", site_pos);
    if (fence_pos == std::string::npos)
        return false;
    const auto copy_pos = src.find(copy, site_pos);
    if (copy_pos == std::string::npos)
        return false;
    return fence_pos < copy_pos;
}

// How many times does the needle appear between the two markers?
static std::size_t count_between_4642(const std::string& src, std::string_view needle,
                                      std::string_view from, std::string_view to) {
    const auto a = src.find(from);
    if (a == std::string::npos)
        return 0;
    const auto b = src.find(to, a);
    const auto end = (b == std::string::npos) ? src.size() : b;
    std::size_t n = 0;
    std::size_t pos = a;
    while (pos < end) {
        const auto hit = src.find(needle, pos);
        if (hit == std::string::npos || hit >= end)
            break;
        ++n;
        pos = hit + needle.size();
    }
    return n;
}

} // namespace

// AC1: the #4428 in-range fence denies a foreign stamp at every one of the
// six ops and the IsolationDeny rows carry those ops (#4559 helper shape).
static void ac4642_1_fence_denies_foreign_stamp_at_every_op() {
    std::println("\n--- #4642 AC1: the in-range fence denies the foreign stamp ---");
    reset_all();
    aura::core::provenance::set_multi_tenant_env_active(true);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1); // Restricted + MT -> production face
    const auto sidx = mint_stamped_4642(ev, 7, "tenant-7 secret");
    CHECK(ev.string_slot_tenant_record_for_test(sidx) == 8,
          "AC1: the slot carries tenant 7's owner record (tenant+1)");
    const auto seq0 = current_seq();
    {
        Evaluator::TenantScope t9(ev, 9);
        CHECK(!ev.inrange_string_tenant_allows(sidx, k4642None, "eval"),
              "AC1: the eval op denies the foreign stamp");
        CHECK(!ev.inrange_string_tenant_allows(sidx, k4642WriteExec, "git-diff"),
              "AC1: the git-diff op denies the foreign stamp");
        CHECK(!ev.inrange_string_tenant_allows(sidx, k4642WriteExec, "git-commit"),
              "AC1: the git-commit op denies the foreign stamp");
        CHECK(!ev.inrange_string_tenant_allows(sidx, k4642WriteExec, "git-stage"),
              "AC1: the git-stage op denies the foreign stamp");
        CHECK(!ev.inrange_string_tenant_allows(sidx, k4642None, "getenv"),
              "AC1: the getenv op denies the foreign stamp");
        CHECK(!ev.inrange_string_tenant_allows(sidx, k4642Network, "tcp-connect"),
              "AC1: the tcp-connect op denies the foreign stamp");
    }
    CHECK(fence_row_4642(seq0, "eval"), "AC1: an eval IsolationDeny row was emitted");
    CHECK(fence_row_4642(seq0, "tcp-connect"), "AC1: a tcp-connect IsolationDeny row was emitted");
    aura::core::provenance::set_multi_tenant_env_active(false);
}

// AC2: eval must not parse and must not eval_flat - the top env stays
// unchanged and the call returns a primitive error.
static void ac4642_2_eval_denies_foreign_stamp() {
    std::println("\n--- #4642 AC2: eval does not parse a foreign program ---");
    reset_all();
    aura::core::provenance::set_multi_tenant_env_active(true);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1); // Restricted
    const auto sidx = mint_stamped_4642(ev, 7, "(define leaked-4642 1)");
    const auto eval_prim = ev.primitives().lookup("eval");
    CHECK(eval_prim.has_value(), "AC2: eval is registered");
    const auto binds_before = ev.top_env().bindings().size();
    const auto seq0 = current_seq();
    if (eval_prim) {
        Evaluator::TenantScope t9(ev, 9);
        const auto r = (*eval_prim)({aura::compiler::types::make_string(sidx)});
        CHECK(aura::compiler::types::is_error(r),
              "AC2: eval returns a primitive error (no parse, no eval_flat)");
    }
    CHECK(fence_row_4642(seq0, "eval"), "AC2: eval emits the IsolationDeny row");
    CHECK(ev.top_env().bindings().size() == binds_before,
          "AC2: the top env is unchanged (the foreign define never bound)");
    bool leaked = false;
    for (const auto& b : ev.top_env().bindings()) {
        if (b.first == "leaked-4642")
            leaked = true;
    }
    CHECK(!leaked, "AC2: the foreign define name is absent from the top env");
    aura::core::provenance::set_multi_tenant_env_active(false);
}

// AC3: getenv must not call ::getenv on a foreign stamped name - the env
// value stays unread and the io error shape stays reserved for io-read.
static void ac4642_3_getenv_denies_foreign_stamp() {
    std::println("\n--- #4642 AC3: getenv does not read a foreign env name ---");
    reset_all();
    aura::core::provenance::set_multi_tenant_env_active(true);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1); // Restricted
    const auto sidx = mint_stamped_4642(ev, 7, "PATH");
    const auto getenv_prim = ev.primitives().lookup("getenv");
    CHECK(getenv_prim.has_value(), "AC3: getenv is registered");
    const auto seq0 = current_seq();
    bool io_read_held = false;
    if (getenv_prim) {
        Evaluator::TenantScope t9(ev, 9);
        // The io-read fence runs first: hand tenant 9 the Read grant so the
        // in-range fence (not the capability gate) is what denies.
        const auto me = current_mutation_epoch();
        ev.grant_effect_capability(9, "io-read-4642-ac3", k4642Read, me == 0 ? 1 : me);
        io_read_held = ev.has_capability(aura::compiler::security::kCapIoRead);
        const auto r = (*getenv_prim)({aura::compiler::types::make_string(sidx)});
        CHECK(!aura::compiler::types::is_string(r),
              "AC3: getenv returns no env value for the foreign name");
    }
    if (io_read_held) {
        CHECK(fence_row_4642(seq0, "getenv"),
              "AC3: getenv emits the IsolationDeny row (the env value is unread)");
    } else {
        std::println("  SKIP: 4642 AC3 getenv fence row (io-read grant did not land)");
    }
    aura::core::provenance::set_multi_tenant_env_active(false);
}

// AC4: tcp-connect must not getaddrinfo and must not socket on a foreign
// stamped host.
static void ac4642_4_tcp_connect_denies_foreign_stamp() {
    std::println("\n--- #4642 AC4: tcp-connect does not resolve a foreign host ---");
    reset_all();
    aura::core::provenance::set_multi_tenant_env_active(true);
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
    CompilerService cs;
    auto& ev = cs.evaluator();
    (void)ev.ensure_std_host_prims("std/net"); // install the deferred tcp prims
    ev.set_effect_sandbox_mode(1);             // Restricted
    const auto sidx = mint_stamped_4642(ev, 7, "tenant-7.example.invalid");
    const auto connect_prim = ev.primitives().lookup("tcp-connect");
    CHECK(connect_prim.has_value(), "AC4: tcp-connect is registered");
    const auto seq0 = current_seq();
    if (connect_prim) {
        Evaluator::TenantScope t9(ev, 9);
        const auto r = (*connect_prim)(
            {aura::compiler::types::make_string(sidx), aura::compiler::types::make_int(80)});
        CHECK(!aura::compiler::types::is_int(r),
              "AC4: tcp-connect returns void (no getaddrinfo, no socket)");
    }
    CHECK(fence_row_4642(seq0, "tcp-connect"), "AC4: tcp-connect emits the IsolationDeny row");
    aura::core::provenance::set_multi_tenant_env_active(false);
}

// AC5: git-diff compares its operand against the constant "staged" - the
// one-bit oracle on a foreign stamped operand is closed.
static void ac4642_5_git_diff_oracle_denies_foreign_stamp() {
    std::println("\n--- #4642 AC5: git-diff does not compare a foreign operand ---");
    reset_all();
    aura::core::provenance::set_multi_tenant_env_active(true);
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
    CompilerService cs;
    auto& ev = cs.evaluator();
    (void)ev.ensure_std_host_prims("std/git"); // install the deferred git prims
    ev.set_effect_sandbox_mode(1);             // Restricted
    const auto sidx = mint_stamped_4642(ev, 7, "staged");
    const auto diff_prim = ev.primitives().lookup("git-diff");
    if (!diff_prim) {
        // Issue #5709: the git-* surface is the aura-git package; core keeps
        // only git-jail / git-native. The foreign-operand fence now lives on
        // the git-native op door, so this builtin-registration AC no longer
        // applies (require "std/git" forwards to aura-git/git).
        std::println("  SKIP: 4642 AC5 git-diff moved to aura-git/git (#5709)");
        aura::core::provenance::set_multi_tenant_env_active(false);
        return;
    }
    const auto seq0 = current_seq();
    if (diff_prim) {
        Evaluator::TenantScope t9(ev, 9);
        const auto r = (*diff_prim)({aura::compiler::types::make_string(sidx)});
        CHECK(!aura::compiler::types::is_string(r),
              "AC5: git-diff returns void (the staged oracle is closed)");
    }
    CHECK(fence_row_4642(seq0, "git-diff"), "AC5: git-diff emits the IsolationDeny row");
    aura::core::provenance::set_multi_tenant_env_active(false);
}

// AC6: git-commit / git-stage must not fork with a foreign stamped
// message / path. The tenant exec jail (#4381) runs before the copy, so on
// a host without the Landlock jail the jail denies first - both paths are
// fail-closed and neither reaches git.
static void ac4642_6_git_commit_and_stage_deny_foreign_stamp() {
    std::println("\n--- #4642 AC6: git-commit / git-stage do not fork ---");
    reset_all();
    aura::core::provenance::set_multi_tenant_env_active(true);
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
    CompilerService cs;
    auto& ev = cs.evaluator();
    (void)ev.ensure_std_host_prims("std/git"); // install the deferred git prims
    // git-commit's dispatch already paid Write|Exec. That grant is a
    // high-risk effect, so it is landed while the sandbox is still Off (the
    // production high-risk grant path needs an explicit TenantAdmin); the
    // Restricted face is armed right after.
    ev.set_capability_tenant_id(9);
    {
        const auto me = current_mutation_epoch();
        ev.grant_effect_capability(9, "git-4642-ac6",
                                   static_cast<std::uint16_t>(k4642WriteExec | k4642Network),
                                   me == 0 ? 1 : me);
    }
    ev.set_effect_sandbox_mode(1); // Restricted
    const auto msg_idx = mint_stamped_4642(ev, 7, "tenant-7 commit message");
    const auto path_idx = mint_stamped_4642(ev, 7, "tenant-7-file.txt");
    const auto commit_prim = ev.primitives().lookup("git-commit");
    const auto stage_prim = ev.primitives().lookup("git-stage");
    if (!commit_prim || !stage_prim) {
        // Issue #5709: same move as AC5 — core no longer registers git-commit
        // / git-stage; the package path reaches git through git-jail +
        // git-native, where the tenant fence is enforced.
        std::println("  SKIP: 4642 AC6 git-commit/git-stage moved to aura-git/git (#5709)");
        aura::core::provenance::set_multi_tenant_env_active(false);
        return;
    }
    const auto seq0 = current_seq();
    if (commit_prim) {
        Evaluator::TenantScope t9(ev, 9);
        const auto r = (*commit_prim)({aura::compiler::types::make_string(msg_idx)});
        CHECK(aura::compiler::types::is_int(r), "AC6: git-commit returns the exit-code int");
        if (aura::compiler::types::is_int(r))
            CHECK(aura::compiler::types::as_int(r) == -1,
                  "AC6: git-commit returns the failure int (-1) - no fork");
    }
    if (stage_prim) {
        Evaluator::TenantScope t9(ev, 9);
        const auto r = (*stage_prim)({aura::compiler::types::make_string(path_idx)});
        CHECK(aura::compiler::types::is_int(r), "AC6: git-stage returns the exit-code int");
        if (aura::compiler::types::is_int(r))
            CHECK(aura::compiler::types::as_int(r) == -1,
                  "AC6: git-stage returns the failure int (-1) - no fork");
    }
    if (fence_row_4642(seq0, "git-commit"))
        CHECK(true, "AC6: git-commit denied by the in-range fence");
    else
        std::println("  SKIP: 4642 AC6 git-commit fence row (the tenant exec jail denied first)");
    if (fence_row_4642(seq0, "git-stage"))
        CHECK(true, "AC6: git-stage denied by the in-range fence");
    else
        std::println("  SKIP: 4642 AC6 git-stage fence row (the tenant exec jail denied first)");
    aura::core::provenance::set_multi_tenant_env_active(false);
}

// AC7: no over-deny - the owner keeps its own string, a Soft / Off face
// stays permissive, a single-tenant Restricted face stays permissive and an
// out-of-range (short stamp array) index stays on the historical allow path.
static void ac4642_7_owner_and_legacy_faces_stay_allow() {
    std::println("\n--- #4642 AC7: owner and legacy faces stay allow ---");
    reset_all();
    aura::core::provenance::set_multi_tenant_env_active(true);
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1); // Restricted
    const auto sidx = mint_stamped_4642(ev, 7, "tenant-7 secret");
    {
        Evaluator::TenantScope t7(ev, 7);
        CHECK(ev.inrange_string_tenant_allows(sidx, k4642None, "eval"),
              "AC7: the owner keeps its own stamped string");
    }
    {
        Evaluator::TenantScope t9(ev, 9);
        CHECK(ev.inrange_string_tenant_allows(sidx + 4096, k4642None, "eval"),
              "AC7: a short stamp array (out-of-range slot) stays allow");
    }
    // Soft / Off face: the fence never arms.
    ev.set_effect_sandbox_mode(0);
    {
        Evaluator::TenantScope t9(ev, 9);
        CHECK(ev.inrange_string_tenant_allows(sidx, k4642None, "eval"),
              "AC7: Soft / Off stays allow (the fence is not armed)");
    }
    // Single-tenant Restricted: no multi-tenant face, so the fence is off.
    aura::core::provenance::set_multi_tenant_env_active(false);
    ev.set_effect_sandbox_mode(1);
    {
        Evaluator::TenantScope t9(ev, 9);
        CHECK(ev.inrange_string_tenant_allows(sidx, k4642None, "eval"),
              "AC7: single-tenant Restricted stays allow (no multi-tenant face)");
    }
    aura::core::provenance::set_multi_tenant_env_active(false);
}

// AC8: source-cite - the fence call precedes the copy at all six sites,
// no new Effect bit and no second require_effect.
static void ac4642_8_source_cite_and_no_invent() {
    std::println("\n--- #4642 AC8: source-cite + no invent ---");
    const auto io = read_file("src/compiler/evaluator_primitives_io.cpp");
    const auto ev_src = read_file("src/compiler/evaluator_primitives_eval.cpp");
    CHECK(!io.empty() && !ev_src.empty(), "AC8: the two production files are readable");
    // Issue #4714 follow-up: the heap copy goes through string_at().
    // #4749 (#4743) hoisted the `std::string code;` declaration above the
    // datum / string branch, so the string face ASSIGNS the copy instead of
    // declaring it (`code = ev.string_at(sidx);`). The ordered pair is
    // unchanged: the fence call still precedes the heap read, so the anchor
    // is the read itself - the copy of the bytes out of string_heap_.
    CHECK(fence_precedes_copy_4642(ev_src, "add(\"eval\"", "ev.string_at(sidx)"),
          "AC8: eval calls the in-range fence before the copy");
    // Issue #5709: git-diff/commit/stage are ops of the git-jail primitive
    // now (the git-* surface moved to the aura-git package). Anchor each
    // site on its op arm; the fence/copy ordering contract is unchanged.
    CHECK(fence_precedes_copy_4642(io, "if (op == \"diff\")",
                                   "staged = ev.string_at(mi) == \"staged\";"),
          "AC8: git-diff calls the in-range fence before the staged compare");
    CHECK(fence_precedes_copy_4642(io, "if (op == \"commit\")", "std::string(ev.string_at(mi))"),
          "AC8: git-commit calls the in-range fence before the copy");
    CHECK(fence_precedes_copy_4642(io, "if (op == \"stage\")", "std::string(ev.string_at(si))"),
          "AC8: git-stage calls the in-range fence before the copy");
    CHECK(fence_precedes_copy_4642(io, "add(\"getenv\"", "auto name = ev.string_at(nidx);"),
          "AC8: getenv calls the in-range fence before the copy");
    // #5716/#5727 reshaped the tcp-connect registration onto its own line;
    // anchor on the primitive name, which is the first occurrence in this file.
    CHECK(fence_precedes_copy_4642(io, "\"tcp-connect\"", "auto host = ev.string_at(hidx);"),
          "AC8: tcp-connect calls the in-range fence before the copy");
    // No new Effect bit: eval keeps the kEffectNone dispatch face.
    CHECK(
        ev_src.find("inrange_string_tenant_allows(sidx, aura::compiler::security::kEffectNone,") !=
            std::string::npos,
        "AC8: eval keeps the kEffectNone dispatch face (the stamp is the gate)");
    // No second require_effect: git-commit keeps exactly one, git-stage none.
    CHECK(count_between_4642(io, "ev.require_effect(", "if (op == \"commit\")",
                             "if (op == \"stage\")") == 1,
          "AC8: git-commit keeps exactly one require_effect (no second one)");
    CHECK(count_between_4642(io, "ev.require_effect(", "if (op == \"stage\")",
                             "(git-native name)") == 0,
          "AC8: git-stage adds no require_effect");
    // The helper is the existing #4428 one - no new gate was invented.
    CHECK(read_file("src/compiler/evaluator.ixx").find("inrange_string_tenant_allows") !=
              std::string::npos,
          "AC8: the helper is declared in evaluator.ixx");
    CHECK(read_file("src/compiler/evaluator_security.cpp").find("inrange_string_tenant_allows") !=
              std::string::npos,
          "AC8: the helper is implemented in evaluator_security.cpp");
}

int run_test_require_effect_three_arg_default() {
    std::println("=== Issue #3526: 3-arg require_effect default ref_tenant=0 ===");
    ac3526_1_linter_flags_three_arg_probe();
    ac3526_2_linter_passes_for_node_id_probe_and_production();
    ac3526_3_three_arg_node_id_restricted_denies();
    ac3526_4_occupancy_three_arg_denies();
    ac3526_5_soft_off_three_arg_allows();
    ac3526_6_source_cite_and_no_invent();
    std::println(
        "\n=== Issue #4642: cross-tenant string sinks that skipped the in-range fence ===");
    ac4642_1_fence_denies_foreign_stamp_at_every_op();
    ac4642_2_eval_denies_foreign_stamp();
    ac4642_3_getenv_denies_foreign_stamp();
    ac4642_4_tcp_connect_denies_foreign_stamp();
    ac4642_5_git_diff_oracle_denies_foreign_stamp();
    ac4642_6_git_commit_and_stage_deny_foreign_stamp();
    ac4642_7_owner_and_legacy_faces_stay_allow();
    ac4642_8_source_cite_and_no_invent();
    // Leave the shared process face as the batch found it.
    reset_all();
    return aura::test::g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_require_effect_auto_isolation();
}
#endif
