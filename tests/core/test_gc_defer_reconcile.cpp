// Issue #5722: a stale GcDeferReason bit with a zero depth must not gate
// destructive GC forever. reconcile_stale_gc_defer_bits() clears exactly the
// bits whose per-reason depth is zero and leaves a live arm alone.

#include "test_harness.hpp"
#include "core/gc_hooks.h"

#include <print>

int main() {
    using namespace aura::gc_hooks;

    // Stale Panic: bit set, process depth zero.
    (void)arm_defer(GcDeferReason::Panic);
    CHECK(should_defer_destructive_gc(), "stale Panic bit arms the gate");
    CHECK(reconcile_stale_gc_defer_bits() > 0, "stale Panic bit reconciled");
    CHECK(!should_defer_destructive_gc(), "stale Panic bit cleared");

    // Live Panic: depth and bit set; reconciliation must not clear it.
    arm_gc_defer_pending_panic();
    CHECK(should_defer_destructive_gc(), "live Panic arms the gate");
    (void)reconcile_stale_gc_defer_bits();
    CHECK(should_defer_destructive_gc(), "live Panic survives reconcile");
    release_gc_defer_pending_panic();
    CHECK(!should_defer_destructive_gc(), "live Panic release clears the gate");

    // Stale MutationHold: bit set, hold depth zero.
    (void)arm_defer(GcDeferReason::MutationHold);
    CHECK(should_defer_destructive_gc(), "stale MutationHold arms the gate");
    CHECK(reconcile_stale_gc_defer_bits() > 0, "stale MutationHold reconciled");
    CHECK(!should_defer_destructive_gc(), "stale MutationHold cleared");

    // Live MutationHold: depth and bit set; must survive.
    arm_mutation_hold_defer();
    CHECK(should_defer_destructive_gc(), "live MutationHold arms the gate");
    (void)reconcile_stale_gc_defer_bits();
    CHECK(should_defer_destructive_gc(), "live MutationHold survives reconcile");
    release_mutation_hold_defer();
    CHECK(!should_defer_destructive_gc(), "live MutationHold release clears the gate");

    return aura::test::g_failed == 0 ? 0 : 1;
}
