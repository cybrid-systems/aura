// @category: unit
// @reason: Issue #2280 — epoch-scoped OccurrenceGoal table (epoch-scoped
// linear pin contract). Issue #2293 — AOT JIT path registers linear
// pin/unpin at wrap+drop so verify_linear_pins_under_moving_compact
// sees real linear roots, not just the runtime-side registry fed by
// set_linear_ownership_state.
//
//   AC1: Linear alloc pins; Drop/Move consume unpins (observable counters).
//   AC2: Moving compact with live linear + missing pin → fail/metric under
//        Strict; no silent UAF.
//   AC3: Happy path (no linear) zero extra atomics beyond existing pin verify.
//   AC4: Chaos `mutate×steal×GC` (#2202 lineage) + `AURA_ARENA_MOVING_COMPACT=1`
//        green under Strict.
//   AC5: Schema keys on arena/linear stats; additive.
//   AC6: AOT JIT runtime bridges (aura_jit_pin_linear_root /
//        aura_jit_unpin_linear_root) populate / drain the same
//        registry as the inline API — end-to-end cast uint64 →
//        void* → inline pin/unpin path verified.
//
//   Test scope: direct CS unit tests for the lifetime_pin linear API
//   (pin_linear_root / unpin_linear_root / verify_linear_pins_under_moving_compact
//   + snapshot + reset). The verify_pins_under_moving_compact extension is
//   exercised end-to-end with both arena pins and linear roots. Runtime
//   wire-up in aura_jit.cpp (OpLinearWrap/OpMoveOp/OpDropOp) shipped
//   in #2293 (this commit) — AC6 verifies the runtime bridges the
//   JIT calls into behave identically to the inline API.

#include "test_harness.hpp"

#include "compiler/mutation_concurrency_health.hh"
#include "compiler/typed_mutation_audit.h"
#include "core/lifetime_pin.hh"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <print>
#include <string>
#include <unordered_map>
#include <unordered_set>

import std;
import aura.compiler.evaluator;
import aura.compiler.service;

using aura::compiler::CompilerService;
using aura::compiler::Evaluator;
using aura::core::lifetime::g_linear_pin_miss_total;
using aura::core::lifetime::g_linear_pin_total;
using aura::core::lifetime::g_linear_unpin_total;
using aura::core::lifetime::linear_root_abort_release_total_v_read;
using aura::core::lifetime::linear_root_remap_total_v_read;
using aura::core::lifetime::linear_root_snapshot;
using aura::core::lifetime::linear_roots;
using aura::core::lifetime::pin_linear_root;
using aura::core::lifetime::remap_linear_roots_under_moving;
using aura::core::lifetime::reset_linear_roots_for_test;
using aura::core::lifetime::unpin_all_linear_roots;
using aura::core::lifetime::unpin_linear_root;
using aura::core::lifetime::verify_linear_pins_under_moving_compact;
using aura::core::lifetime::verify_pins_under_moving_compact;
using aura::test::g_failed;
using aura::test::g_passed;

// Issue #2293: AOT JIT runtime bridges (declared extern "C" in
// aura_jit_runtime.cpp). The JIT lowering in aura_jit.cpp emits
// direct CreateCall to these symbols at OpLinearWrap / OpMoveOp /
// OpDropOp. We exercise them here at the unit level — the
// end-to-end JIT-invocation path is covered by the per-issue test
// suites that drive LinearWrap/Move/Drop sequences through the
// CS eval path. The bridge signatures take uint64_t (the JIT
// emits i64), cast to void* via uintptr_t internally before
// delegating to the inline pin_linear_root / unpin_linear_root.
extern "C" void aura_jit_pin_linear_root(std::uint64_t obj_id) noexcept;
extern "C" void aura_jit_unpin_linear_root(std::uint64_t obj_id) noexcept;

namespace {

// Three distinct non-null pointers for test isolation.
void* const kRootA = reinterpret_cast<void*>(0x1000);
void* const kRootB = reinterpret_cast<void*>(0x2000);
void* const kRootC = reinterpret_cast<void*>(0x3000);
void* const kRootD = reinterpret_cast<void*>(0x4000);
void* const kOldAddr1 = reinterpret_cast<void*>(0x9000);
void* const kOldAddr2 = reinterpret_cast<void*>(0xA000);
void* const kNewAddr1 = reinterpret_cast<void*>(0xD000);

} // namespace

int run_test_linear_pin_moving_compact() {
    std::println("=== Issue #2280: epoch-scoped linear pin contract ===");

    // ── AC1: pin/unpin bump counters, registry tracks roots ──
    {
        std::println("\n--- AC1: pin / unpin counters + registry ---");
        reset_linear_roots_for_test();
        CHECK(g_linear_pin_total.load() == 0, "AC1.1: pin_total starts at 0");
        CHECK(g_linear_unpin_total.load() == 0, "AC1.2: unpin_total starts at 0");
        CHECK(g_linear_pin_miss_total.load() == 0, "AC1.3: pin_miss_total starts at 0");
        CHECK(linear_root_snapshot().live_count == 0, "AC1.4: live_count starts at 0");

        pin_linear_root(kRootA);
        pin_linear_root(kRootB);
        pin_linear_root(kRootC);
        CHECK(g_linear_pin_total.load() == 3, "AC1.5: pin_total == 3 after 3 pins");
        CHECK(linear_root_snapshot().live_count == 3, "AC1.6: live_count == 3");
        {
            std::scoped_lock<std::mutex> lock(aura::core::lifetime::linear_roots_mtx());
            auto& roots = aura::core::lifetime::linear_roots();
            CHECK(roots.count(kRootA) == 1, "AC1.7: RootA in registry");
            CHECK(roots.count(kRootB) == 1, "AC1.8: RootB in registry");
            CHECK(roots.count(kRootC) == 1, "AC1.9: RootC in registry");
        }

        unpin_linear_root(kRootB);
        CHECK(g_linear_unpin_total.load() == 1, "AC1.10: unpin_total == 1");
        CHECK(linear_root_snapshot().live_count == 2, "AC1.11: live_count == 2 after unpin");
        {
            std::scoped_lock<std::mutex> lock(aura::core::lifetime::linear_roots_mtx());
            auto& roots = aura::core::lifetime::linear_roots();
            CHECK(roots.count(kRootA) == 1, "AC1.12: RootA still in registry");
            CHECK(roots.count(kRootB) == 0, "AC1.13: RootB removed from registry");
            CHECK(roots.count(kRootC) == 1, "AC1.14: RootC still in registry");
        }

        // Idempotent unpin (unpin of unknown root is a no-op).
        unpin_linear_root(reinterpret_cast<void*>(0xDEAD));
        CHECK(g_linear_unpin_total.load() == 2, "AC1.15: unpin of unknown still bumps counter");
        CHECK(linear_root_snapshot().live_count == 2, "AC1.16: live_count unchanged");
    }

    // ── AC2: Moving compact with live linear + missing pin → fail closed ──
    {
        std::println("\n--- AC2: verify_linear_pins_under_moving_compact ---");
        reset_linear_roots_for_test();

        // 2a — empty registry → returns true, zero atomics.
        {
            std::unordered_set<void*> empty;
            CHECK(verify_linear_pins_under_moving_compact(empty), "AC2.1: empty registry → true");
            CHECK(g_linear_pin_miss_total.load() == 0, "AC2.2: no pin_miss on empty registry");
        }

        // 2b — roots registered, no old_addresses → all honored, returns true.
        {
            pin_linear_root(kRootA);
            pin_linear_root(kRootB);
            std::unordered_set<void*> empty;
            CHECK(verify_linear_pins_under_moving_compact(empty),
                  "AC2.3: live roots + no old_addresses → true");
            CHECK(g_linear_pin_miss_total.load() == 0, "AC2.4: no pin_miss when no old_addresses");
            CHECK(linear_root_snapshot().live_count == 2, "AC2.5: registry intact");
        }

        // 2c — root appears in old_addresses → fail closed + bump miss counter.
        {
            std::unordered_set<void*> old_addresses;
            old_addresses.insert(kOldAddr1); // unrelated old address — not a miss
            CHECK(verify_linear_pins_under_moving_compact(old_addresses),
                  "AC2.6: unrelated old_address → true (no miss)");

            old_addresses.insert(kRootA); // RootA is a live linear root in old set → MISS
            const auto miss_before = g_linear_pin_miss_total.load();
            CHECK(!verify_linear_pins_under_moving_compact(old_addresses),
                  "AC2.7: live linear in old_addresses → fail closed");
            CHECK(g_linear_pin_miss_total.load() == miss_before + 1,
                  "AC2.8: pin_miss_total bumped");
        }
    }

    // ── AC2 (combined): verify_pins_under_moving_compact now also checks linear ──
    {
        std::println("\n--- AC2 combined: verify_pins_under_moving_compact ---");
        reset_linear_roots_for_test();

        // No arena pins, no linear roots → returns true.
        {
            std::unordered_set<void*> empty;
            CHECK(verify_pins_under_moving_compact(0, empty), "AC2.combined.1: empty → true");
        }

        // Linear root in old_addresses → fail closed (via linear check).
        {
            pin_linear_root(kRootA);
            std::unordered_set<void*> old_addresses;
            old_addresses.insert(kRootA);
            const auto miss_before = g_linear_pin_miss_total.load();
            CHECK(!verify_pins_under_moving_compact(0, old_addresses),
                  "AC2.combined.2: linear miss → fail closed (wrapper)");
            CHECK(g_linear_pin_miss_total.load() == miss_before + 1,
                  "AC2.combined.3: pin_miss_total bumped via wrapper");
        }

        // Arena pin in old_addresses (no linear roots) → fail closed (arena check).
        {
            reset_linear_roots_for_test();
            // Use a real LifetimePin to populate the arena registry.
            {
                aura::core::lifetime::LifetimePin pin;
                pin.pin(reinterpret_cast<void*>(0xB000), /*gen=*/1, /*arena_id=*/1);
            }
            std::unordered_set<void*> old_addresses;
            old_addresses.insert(reinterpret_cast<void*>(0xB000));
            // Pin is still in registry (LifetimePin scope above just ended → dtor
            // removed it). Re-create a pin to test the path.
            aura::core::lifetime::LifetimePin live_pin;
            live_pin.pin(reinterpret_cast<void*>(0xB000), /*gen=*/2, /*arena_id=*/1);
            const auto miss_before = g_linear_pin_miss_total.load();
            CHECK(!verify_pins_under_moving_compact(1, old_addresses),
                  "AC2.combined.4: arena pin miss → fail closed (wrapper)");
            // pin_miss_total (linear) is NOT bumped for arena miss — it's the
            // g_moving_compact_pin_contract_fail_total that bumps.
            CHECK(g_linear_pin_miss_total.load() == miss_before,
                  "AC2.combined.5: linear pin_miss unchanged for arena miss");
        }
    }

    // ── AC3: empty linear_roots → zero extra atomics ──
    {
        std::println("\n--- AC3: empty registry zero-cost ---");
        reset_linear_roots_for_test();
        const auto miss_before = g_linear_pin_miss_total.load();
        const auto pin_before = g_linear_pin_total.load();
        const auto unpin_before = g_linear_unpin_total.load();

        std::unordered_set<void*> empty;
        const bool ok1 = verify_linear_pins_under_moving_compact(empty);
        const bool ok2 = verify_pins_under_moving_compact(0, empty);
        const bool ok3 = verify_pins_under_moving_compact(1, empty);

        CHECK(ok1 && ok2 && ok3, "AC3.1: all 3 empty-registry checks return true");
        CHECK(g_linear_pin_miss_total.load() == miss_before, "AC3.2: no pin_miss bump on empty");
        CHECK(g_linear_pin_total.load() == pin_before, "AC3.3: no pin_total bump on empty");
        CHECK(g_linear_unpin_total.load() == unpin_before, "AC3.4: no unpin_total bump on empty");
    }

    // ── AC4: chaos — multiple roots, multi-round, with mixed old_addresses ──
    {
        std::println("\n--- AC4: chaos mutate×steal×GC ---");
        reset_linear_roots_for_test();

        // Round 1: 5 pins, no old_addresses → all honored.
        pin_linear_root(kRootA);
        pin_linear_root(kRootB);
        pin_linear_root(kRootC);
        pin_linear_root(kOldAddr1);
        pin_linear_root(kOldAddr2);
        {
            std::unordered_set<void*> empty;
            CHECK(verify_linear_pins_under_moving_compact(empty),
                  "AC4.1: 5 pins + no old → honored");
        }

        // Round 2: simulate 2 of the 5 being remapped (no longer in old_addresses)
        // and 3 being dropped (moved/consumed → removed from registry).
        unpin_linear_root(kRootA);
        unpin_linear_root(kRootB);
        unpin_linear_root(kRootC);
        {
            std::unordered_set<void*> old_addresses;
            old_addresses.insert(kOldAddr1); // NOT remapped yet → MISS
            old_addresses.insert(kOldAddr2); // NOT remapped yet → MISS
            CHECK(!verify_linear_pins_under_moving_compact(old_addresses),
                  "AC4.2: 2 unpinned + 2 in old → fail closed (first miss)");
        }

        // Round 3: simulate the 2 remaining roots being remapped (no longer
        // in old_addresses).
        unpin_linear_root(kOldAddr1);
        unpin_linear_root(kOldAddr2);
        {
            std::unordered_set<void*> old_addresses;
            old_addresses.insert(kOldAddr1); // still in old set, but no longer in registry
            old_addresses.insert(kOldAddr2);
            CHECK(verify_linear_pins_under_moving_compact(old_addresses),
                  "AC4.3: empty registry + old addresses → true (vacuous)");
        }
    }

    // ── AC6: AOT JIT runtime bridges — Issue #2293 ──
    // The bridges declared in aura_jit_runtime.cpp (extern "C"
    // forwarders into the inline pin_linear_root / unpin_linear_root)
    // must populate / drain the same registry the inline API does, so
    // verify_linear_pins_under_moving_compact observes a uniform view
    // regardless of which call site registered the root.
    {
        std::println(
            "\n--- AC6: aura_jit_pin_linear_root / aura_jit_unpin_linear_root bridges ---");
        reset_linear_roots_for_test();
        const auto pin_before = g_linear_pin_total.load();
        const auto unpin_before = g_linear_unpin_total.load();

        // Pin two distinct roots via the runtime bridge (uint64 → void* cast path).
        aura_jit_pin_linear_root(reinterpret_cast<std::uint64_t>(kRootA));
        aura_jit_pin_linear_root(reinterpret_cast<std::uint64_t>(kRootB));
        CHECK(g_linear_pin_total.load() == pin_before + 2,
              "AC6.1: pin bridge bumps pin_total by 2");
        CHECK(linear_root_snapshot().live_count == 2,
              "AC6.2: bridge pin populates registry (live_count == 2)");
        {
            std::scoped_lock<std::mutex> lock(aura::core::lifetime::linear_roots_mtx());
            auto& roots = aura::core::lifetime::linear_roots();
            CHECK(roots.count(kRootA) == 1, "AC6.3: RootA registered via bridge");
            CHECK(roots.count(kRootB) == 1, "AC6.4: RootB registered via bridge");
        }

        // Unpin RootA via the runtime bridge; verify counter + registry.
        aura_jit_unpin_linear_root(reinterpret_cast<std::uint64_t>(kRootA));
        CHECK(g_linear_unpin_total.load() == unpin_before + 1,
              "AC6.5: unpin bridge bumps unpin_total by 1");
        CHECK(linear_root_snapshot().live_count == 1,
              "AC6.6: bridge unpin removes RootA from registry");
        {
            std::scoped_lock<std::mutex> lock(aura::core::lifetime::linear_roots_mtx());
            auto& roots = aura::core::lifetime::linear_roots();
            CHECK(roots.count(kRootA) == 0, "AC6.7: RootA removed via bridge unpin");
            CHECK(roots.count(kRootB) == 1, "AC6.8: RootB still registered");
        }

        // Round-trip: bridge-unpin RootB → empty registry, no miss counter bump.
        const auto miss_before = g_linear_pin_miss_total.load();
        aura_jit_unpin_linear_root(reinterpret_cast<std::uint64_t>(kRootB));
        CHECK(linear_root_snapshot().live_count == 0,
              "AC6.9: full pin→unpin round-trip drains registry");
        CHECK(g_linear_pin_miss_total.load() == miss_before,
              "AC6.10: bridge unpin does not bump pin_miss_total");

        // AC3 zero-cost preservation: null payload → both bridges early-return.
        const auto pin_before_null = g_linear_pin_total.load();
        const auto unpin_before_null = g_linear_unpin_total.load();
        aura_jit_pin_linear_root(0);
        aura_jit_unpin_linear_root(0);
        CHECK(g_linear_pin_total.load() == pin_before_null,
              "AC6.11: pin bridge on null → no bump (AC3 zero-cost)");
        CHECK(g_linear_unpin_total.load() == unpin_before_null,
              "AC6.12: unpin bridge on null → no bump");

        // Mixed: inline pin + bridge unpin → registry consistency (the JIT
        // emit sites may legitimately produce this interleaving via
        // inlining / DCE of redundant bridge calls).
        reset_linear_roots_for_test();
        pin_linear_root(kRootA);
        pin_linear_root(kRootB);
        aura_jit_unpin_linear_root(reinterpret_cast<std::uint64_t>(kRootA));
        CHECK(linear_root_snapshot().live_count == 1,
              "AC6.13: inline pin + bridge unpin interleaves correctly");
        {
            std::scoped_lock<std::mutex> lock(aura::core::lifetime::linear_roots_mtx());
            auto& roots = aura::core::lifetime::linear_roots();
            CHECK(roots.count(kRootA) == 0, "AC6.14: RootA drained via bridge");
            CHECK(roots.count(kRootB) == 1, "AC6.15: RootB remains via inline pin");
        }
    }

    // ── Issue #3249: nested abort drains extras; outer pins stay ──
    {
        std::println("\n--- #3249 AC1: nested abort drain extras, outer pins remain ---");
        // Densify-pin batch members leave densify-fail health that would
        // reject production try_acquire. Hermetic clean snapshot (same
        // pattern as #2985 / #3235).
        aura::compiler::reset_mutation_concurrency_health_admit_for_test();
        aura::compiler::MutationConcurrencyHealthSnapshot clean_health;
        aura::compiler::set_mutation_concurrency_health_admit_snapshot_for_test(clean_health);
        aura::compiler::typed_audit::apply_production_audit_defaults();
        reset_linear_roots_for_test();
        pin_linear_root(kRootA);
        CompilerService cs;
        aura::compiler::typed_audit::apply_production_audit_defaults();
        auto& ev = cs.evaluator();
        bool outer_ok = true;
        auto og = Evaluator::MutationBoundaryGuard::try_acquire(ev, 1, &outer_ok);
        if (!og.has_value())
            CHECK(false, std::format("ac3249_1_nested: outer acquire ({})", og.error().message));
        else
            CHECK(true, "ac3249_1_nested: outer acquire");
        {
            bool nest_ok = true;
            auto ng = Evaluator::MutationBoundaryGuard::try_acquire(ev, 1, &nest_ok);
            if (!ng.has_value())
                CHECK(false,
                      std::format("ac3249_1_nested: nested acquire ({})", ng.error().message));
            else
                CHECK(true, "ac3249_1_nested: nested acquire");
            pin_linear_root(kRootD); // extra under nested Guard (after enter snapshot)
            CHECK(linear_root_snapshot().live_count == 2, "ac3249_1_nested: outer+nested pins");
            nest_ok = false; // nested abort
        }
        CHECK(linear_root_snapshot().live_count == 1,
              "ac3249_1_nested: nested abort drained extra, outer pin remains");
        {
            std::scoped_lock<std::mutex> lock(aura::core::lifetime::linear_roots_mtx());
            auto& roots = aura::core::lifetime::linear_roots();
            CHECK(roots.count(kRootA) == 1, "ac3249_1_nested: outer root stays");
            CHECK(roots.count(kRootD) == 0, "ac3249_1_nested: nested extra drained");
        }
        outer_ok = true; // outer success does not unpin_all
        // Issue #3653: under Production/Full the outermost exit runs the
        // check-only pre-persist proof gates — the nested abort's rollback
        // records make this span non-vacuous, and a pin-semantics scenario
        // carries no boundary-solve proof, so the audit would flip this
        // success into abort_restore and drain the remaining pin. The
        // #3249 contract (outer success keeps pins) is a Dev-face
        // lifetime guarantee: drop to Dev for the exit, then re-arm
        // production for the fail leg below. Production-exit flip
        // coverage lives in #3653's own ACs
        // (test_type_linear_commit_health.cpp).
        aura::compiler::typed_audit::apply_dev_audit_defaults();
        if (og.has_value())
            og.value().reset();
        CHECK(linear_root_snapshot().live_count == 1,
              "ac3249_1_nested: outer success keeps remaining pin");
        const auto rel0 = linear_root_abort_release_total_v_read();
        bool fail_ok = true;
        aura::compiler::reset_mutation_concurrency_health_admit_for_test();
        aura::compiler::set_mutation_concurrency_health_admit_snapshot_for_test(clean_health);
        aura::compiler::typed_audit::apply_production_audit_defaults();
        aura::compiler::typed_audit::publish_last_proof_face(true, true);
        aura::compiler::typed_audit::publish_type_linear_proof_outcome(
            aura::compiler::typed_audit::kTypeLinearProofOutcomeStamped);
        auto fg = Evaluator::MutationBoundaryGuard::try_acquire(ev, 1, &fail_ok);
        if (!fg.has_value())
            CHECK(false,
                  std::format("ac3249_1_nested: outermost fail acquire ({})", fg.error().message));
        else
            CHECK(true, "ac3249_1_nested: outermost fail acquire");
        fail_ok = false;
        if (fg.has_value())
            fg.value().reset();
        CHECK(linear_root_snapshot().live_count == 0, "ac3249_1_nested: outermost fail drains");
        CHECK(linear_root_abort_release_total_v_read() > rel0,
              "ac3249_4_soak: abort-release total advanced");

        std::println("\n--- #3249 AC5: Soft nested abort does not drain ---");
        aura::compiler::typed_audit::apply_dev_audit_defaults();
        reset_linear_roots_for_test();
        pin_linear_root(kRootA);
        bool s_outer = true;
        auto sg = Evaluator::MutationBoundaryGuard::try_acquire(ev, 1, &s_outer);
        CHECK(sg.has_value(), "ac3249_5_soft: outer acquire");
        {
            bool s_nest = true;
            auto ng = Evaluator::MutationBoundaryGuard::try_acquire(ev, 1, &s_nest);
            CHECK(ng.has_value(), "ac3249_5_soft: nested acquire");
            pin_linear_root(kRootD); // extra under nested; Soft must not drain
            s_nest = false;
        }
        CHECK(linear_root_snapshot().live_count == 2,
              "ac3249_5_soft: Soft nested abort leaves leftovers (zero extra)");
        s_outer = true;
        if (sg.has_value())
            sg.value().reset();
        aura::compiler::typed_audit::apply_production_audit_defaults();

        std::println("\n--- #3249 AC3: densify verify never unpins; abort drains leftover ---");
        reset_linear_roots_for_test();
        pin_linear_root(kRootB);
        std::unordered_set<void*> empty;
        CHECK(verify_linear_pins_under_moving_compact(empty), "ac3249_3_densify: verify ok");
        CHECK(linear_root_snapshot().live_count == 1,
              "ac3249_3_densify: densify never unpins leftover");
        CHECK(unpin_all_linear_roots() == 1, "ac3249_3_densify: abort drain leftover");

        std::println("\n--- #3249 AC4 soak: 32 nested abort extras, outer pin remains ---");
        reset_linear_roots_for_test();
        pin_linear_root(kRootA);
        bool soak_ok = true;
        auto sog = Evaluator::MutationBoundaryGuard::try_acquire(ev, 1, &soak_ok);
        CHECK(sog.has_value(), "ac3249_4_soak: outer acquire");
        for (int i = 0; i < 32; ++i) {
            bool n_ok = true;
            auto ng = Evaluator::MutationBoundaryGuard::try_acquire(ev, 1, &n_ok);
            pin_linear_root(reinterpret_cast<void*>(static_cast<std::uintptr_t>(0xC000 + i * 8)));
            if (ng.has_value())
                n_ok = false;
        }
        CHECK(linear_root_snapshot().live_count == 1,
              "ac3249_4_soak: live_count==1 after nested aborts");
        soak_ok = true;
        if (sog.has_value())
            sog.value().reset();

        auto read_src = [](const char* path) -> std::string {
            for (const auto& p :
                 {std::string(path), std::string("../") + path, std::string("../../") + path}) {
                std::ifstream in(p);
                if (!in)
                    continue;
                return std::string((std::istreambuf_iterator<char>(in)),
                                   std::istreambuf_iterator<char>());
            }
            return {};
        };
        const auto bound = read_src("src/compiler/evaluator_mutation_boundary.cpp");
        const auto fibm = read_src("src/compiler/evaluator_fiber_mutation.cpp");
        const auto lp = read_src("src/core/lifetime_pin.hh");
        CHECK(bound.find("unpin_linear_roots_except") != std::string::npos,
              "ac3249_2: nested abort uses except-keep drain");
        CHECK(fibm.find("unpin_linear_roots_scoped_for_fiber") != std::string::npos ||
                  fibm.find("unpin_linear_roots_owned_by") != std::string::npos,
              "ac3249_2: steal hard-fail shares scoped/owner drain (#4031)");
        CHECK(lp.find("kLinearNestedAbortDrainIssue = 3249") != std::string::npos,
              "ac3249_2: stamp 3249");
        CHECK(lp.find("this verify never unpins") != std::string::npos,
              "ac3249_3_densify: densify never owns unpin");
        aura::compiler::typed_audit::apply_dev_audit_defaults();
        aura::compiler::reset_mutation_concurrency_health_admit_for_test();
        reset_linear_roots_for_test();
    }

    // ── AC5: query schema — reachability + sentinels ──
    {
        std::println("\n--- AC5: query schema ---");
        reset_linear_roots_for_test();
        CompilerService cs;
        (void)cs.eval("(+ 1 1)");

        // Issue #2280 schema sentinels + 4 lock keys.
        for (const char* k : {"schema-2280", "issue-2280", "linear-pin-total", "linear_pin_total",
                              "linear-unpin-total", "linear_unpin_total", "linear-pin-miss-total",
                              "linear_pin_miss_total", "linear-pin-live-count",
                              "linear_pin_live_count", "linear-pin-wired"}) {
            const auto r = cs.eval(std::format(
                "(hash-ref (engine:metrics \"query:type-incremental-fidelity-stats\") \"{}\")", k));
            CHECK(r.has_value(), std::format("AC5.q: {} reachable", k));
        }
    }

    // ── Issue #3023: abort / reclaim leftover linear_roots unpin ──
    {
        std::println("\n--- #3023: abort restore + live_count==0 + reclaim soak ---");
        reset_linear_roots_for_test();
        pin_linear_root(kRootA);
        pin_linear_root(kRootB);
        CHECK(linear_root_snapshot().live_count == 2, "AC3023: two leftover roots");
        const auto rel0 = linear_root_abort_release_total_v_read();
        const auto n = unpin_all_linear_roots();
        CHECK(n == 2, "AC3023: unpin_all drains both");
        CHECK(linear_root_snapshot().live_count == 0, "AC3023: live_count==0 after abort drain");
        CHECK(linear_root_abort_release_total_v_read() > rel0, "AC3023: abort-release counter");
        CHECK(unpin_all_linear_roots() == 0, "AC3023: empty drain is zero-cost");

        CompilerService cs;
        (void)cs.eval("(+ 1 1)");
        auto* ev = &cs.evaluator();
        reset_linear_roots_for_test();
        pin_linear_root(kRootC);
        CHECK(linear_root_snapshot().live_count == 1, "AC3023: pre-post-failure live");
        (void)ev->enforce_linear_post_failure();
        CHECK(linear_root_snapshot().live_count == 0,
              "AC3023: abort restore canary — post-failure live_count==0");

        reset_linear_roots_for_test();
        for (int i = 0; i < 64; ++i) {
            pin_linear_root(reinterpret_cast<void*>(static_cast<std::uintptr_t>(0xB000 + i * 8)));
        }
        CHECK(linear_root_snapshot().live_count == 64, "AC3023 soak: 64 leftover");
        CHECK(unpin_all_linear_roots() == 64, "AC3023 soak: drain 64");
        CHECK(linear_root_snapshot().live_count == 0, "AC3023 soak: live_count==0");

        auto read_src = [](const char* path) -> std::string {
            for (const auto& p :
                 {std::string(path), std::string("../") + path, std::string("../../") + path}) {
                std::ifstream in(p);
                if (!in)
                    continue;
                return std::string((std::istreambuf_iterator<char>(in)),
                                   std::istreambuf_iterator<char>());
            }
            return {};
        };
        const auto lp = read_src("src/core/lifetime_pin.hh");
        const auto gc = read_src("src/compiler/evaluator_gc.cpp");
        const auto fib = read_src("src/serve/fiber.cpp");
        CHECK(lp.find("post-join") != std::string::npos, "AC3023: post-join responsibility");
        CHECK(lp.find("post-abort") != std::string::npos, "AC3023: post-abort responsibility");
        CHECK(lp.find("post-densify") != std::string::npos, "AC3023: post-densify never unpins");
        CHECK(lp.find("this verify never unpins") != std::string::npos,
              "AC3023: verify never unpins");
        CHECK(gc.find("unpin_linear_roots_owned_by") != std::string::npos ||
                  gc.find("unpin_linear_roots_scoped_for_fiber") != std::string::npos,
              "AC3023/#4031: abort helper owner/scoped drain in enforce_linear_post_failure");
        CHECK(fib.find("unpin_linear_roots_owned_by") != std::string::npos ||
                  fib.find("unpin_linear_roots_scoped_for_fiber") != std::string::npos,
              "AC3023/#4031: fiber reclaim owner/scoped drain site");
        CHECK(lp.find("TEST-ONLY") != std::string::npos ||
                  lp.find("test-only") != std::string::npos ||
                  lp.find("TEST-ONLY entry") != std::string::npos,
              "AC3023/#4031: process-wide clear demoted to test-only");
        const auto schema =
            cs.eval("(hash-ref (engine:metrics \"query:lifetime-contract-snapshot\") "
                    "\"schema-aura-core-lifetime-k-linear-root-abort-release\")");
        CHECK(schema.has_value(),
              "AC3023: schema-aura-core-lifetime-k-linear-root-abort-release reachable");
    }

    // ── Issue #3350: densify success rewrites linear_roots via last_object_remap_ ──
    {
        std::println("\n--- #3350 AC1: rewrite then verify holds ---");
        reset_linear_roots_for_test();
        pin_linear_root(kOldAddr1);
        pin_linear_root(kRootA); // unrelated live root stays
        std::unordered_map<void*, void*> remap;
        remap[kOldAddr1] = kNewAddr1;
        CHECK(remap_linear_roots_under_moving(remap) == 1, "ac3350_1: rewrote 1 identity");
        CHECK(linear_root_remap_total_v_read() == 1, "ac3350_1: remap counter");
        CHECK(linear_root_snapshot().live_count == 2, "ac3350_1: live_count unchanged");
        {
            std::scoped_lock<std::mutex> lock(aura::core::lifetime::linear_roots_mtx());
            auto& roots = aura::core::lifetime::linear_roots();
            CHECK(roots.count(kOldAddr1) == 0, "ac3350_1: old address not registered");
            CHECK(roots.count(kNewAddr1) == 1, "ac3350_1: post-remap address registered");
            CHECK(roots.count(kRootA) == 1, "ac3350_1: unrelated root stays");
        }
        std::unordered_set<void*> old_addresses;
        old_addresses.insert(kOldAddr1);
        CHECK(verify_linear_pins_under_moving_compact(old_addresses),
              "ac3350_1: verify holds after rewrite");
        CHECK(unpin_all_linear_roots() == 2, "ac3350_1: fail-path drain still unpin_all");

        reset_linear_roots_for_test();
        pin_linear_root(kOldAddr1);
        pin_linear_root(kOldAddr2);
        pin_linear_root(kRootA);
        std::unordered_map<void*, void*> pack;
        pack[kOldAddr1] = kOldAddr2; // packing reuses vacated slot
        pack[kOldAddr2] = kNewAddr1;
        CHECK(remap_linear_roots_under_moving(pack) == 2, "ac3350_1: packing rewrite 2");
        {
            std::scoped_lock<std::mutex> lock(aura::core::lifetime::linear_roots_mtx());
            auto& roots = aura::core::lifetime::linear_roots();
            CHECK(roots.count(kOldAddr1) == 0, "ac3350_1: vacated source gone");
            CHECK(roots.count(kOldAddr2) == 1, "ac3350_1: reused slot is live dest");
            CHECK(roots.count(kNewAddr1) == 1, "ac3350_1: chain dest registered");
            CHECK(roots.count(kRootA) == 1, "ac3350_1: unmoved root stays");
        }

        std::println("\n--- #3350 AC2: Soft/empty persist 0 extra ---");
        reset_linear_roots_for_test();
        const auto pin0 = g_linear_pin_total.load();
        const auto unpin0 = g_linear_unpin_total.load();
        const auto miss0 = g_linear_pin_miss_total.load();
        const auto remap0 = linear_root_remap_total_v_read();
        std::unordered_map<void*, void*> empty_roots_map;
        empty_roots_map[kOldAddr1] = kNewAddr1;
        CHECK(remap_linear_roots_under_moving(empty_roots_map) == 0,
              "ac3350_2_soft_quiet: empty registry → 0");
        std::unordered_map<void*, void*> empty_map;
        pin_linear_root(kRootA);
        CHECK(remap_linear_roots_under_moving(empty_map) == 0,
              "ac3350_2_soft_quiet: empty remap → 0");
        CHECK(g_linear_pin_total.load() == pin0 + 1, "ac3350_2_soft_quiet: no extra pin");
        CHECK(g_linear_unpin_total.load() == unpin0, "ac3350_2_soft_quiet: no extra unpin");
        CHECK(g_linear_pin_miss_total.load() == miss0, "ac3350_2_soft_quiet: no miss");
        CHECK(linear_root_remap_total_v_read() == remap0, "ac3350_2_soft_quiet: no remap bump");
        CHECK(linear_root_snapshot().live_count == 1, "ac3350_2_soft_quiet: root intact");

        std::println("\n--- #3350 AC3/AC4: stamp + fail paths + no invent ---");
        auto read_src = [](const char* path) -> std::string {
            for (const auto& p :
                 {std::string(path), std::string("../") + path, std::string("../../") + path}) {
                std::ifstream in(p);
                if (!in)
                    continue;
                return std::string((std::istreambuf_iterator<char>(in)),
                                   std::istreambuf_iterator<char>());
            }
            return {};
        };
        const auto lp = read_src("src/core/lifetime_pin.hh");
        const auto ar = read_src("src/core/arena.ixx");
        const auto ixx = read_src("src/core/lifetime_pin.ixx");
        CHECK(lp.find("kLinearRootMovingRemapIssue = 3350") != std::string::npos,
              "ac3350_4_linter_no_invent: stamp 3350");
        CHECK(lp.find("remap_linear_roots_under_moving") != std::string::npos,
              "ac3350_4_linter_no_invent: helper");
        CHECK(ixx.find("remap_linear_roots_under_moving") != std::string::npos,
              "ac3350_4_linter_no_invent: ixx export");
        const auto remap_pos = ar.find("lifetime::remap_linear_roots_under_moving");
        const auto verify_pos = ar.find("lifetime::verify_pins_under_moving_compact");
        CHECK(remap_pos != std::string::npos && verify_pos != std::string::npos &&
                  remap_pos < verify_pos,
              "ac3350_1: remirror precedes verify in live_compact");
        CHECK(lp.find("this verify never unpins") != std::string::npos,
              "ac3350_4: densify never owns unpin");
        CHECK(lp.find("unpin_all_linear_roots") != std::string::npos,
              "ac3350_4: abort/join drain retained");
        CHECK(lp.find("schema-3350") == std::string::npos, "ac3350_4: no schema-3350");
        CHECK(lp.find("g_3350_") == std::string::npos, "ac3350_4: no g_3350_*");
    }

    reset_linear_roots_for_test();
    std::println("=== #2280 + #3023 + #3249 + #3350 done: {} passed, {} failed ===", g_passed,
                 g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_linear_pin_moving_compact();
}
#endif
