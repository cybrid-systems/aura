// Issue #5885: `--grant mutate:rebind` admits that one op and nothing else.
//
// The allow is audited with reason "mutate:rebind". A wider effect mask,
// and every other op, still needs Effect::Mutate. Disarming the grant
// closes the op again.

#include "test_harness.hpp"

#include "core/capability_model.hh"
#include "core/sandbox.hh"
#include "core/security_event.hh"

#include <filesystem>
#include <fstream>
#include <string>

using aura::core::capability::arm_rebind_grant;
using aura::core::capability::check_and_record_effect;
using aura::core::capability::disarm_rebind_grant;
using aura::core::capability::Effect;
using aura::core::capability::EffectProvenance;
using aura::core::capability::g_capability_registry;
using aura::core::capability::kRebindGrantReason;
using aura::core::capability::rebind_grant_is_armed;
using aura::core::sandbox::SandboxMode;
using aura::core::sandbox::set_mode;
using aura::core::security_event::g_security_event_ring;
using aura::core::security_event::kSecurityEventRingSize;
using aura::core::security_event::reset_security_event_ring_for_test;
using aura::core::security_event::SecurityEventKind;

namespace {

EffectProvenance prov_at_one() {
    EffectProvenance prov;
    prov.mutation_id = 1;
    prov.epoch = 1;
    return prov;
}

bool admit(Effect required, std::string_view op) {
    const auto prov = prov_at_one();
    return check_and_record_effect(required, required, prov, /*tenant=*/0, op,
                                   /*wildcard_ok=*/false, /*sandbox_active=*/true);
}

} // namespace

int main() {
    g_capability_registry().clear_for_test();
    set_mode(SandboxMode::Restricted);
    reset_security_event_ring_for_test();
    CHECK(!rebind_grant_is_armed(), "grant starts disarmed");
    CHECK(!admit(Effect::Mutate, "mutate:rebind"), "ungranted rebind is denied");

    const auto epoch = aura::core::current_mutation_epoch();
    g_capability_registry().emit_rebind_grant(/*tenant=*/0, /*mid=*/1, epoch == 0 ? 1 : epoch);
    CHECK(rebind_grant_is_armed(), "emit_rebind_grant arms the process grant");
    {
        auto& ring = g_security_event_ring();
        const auto n = ring.seq.load(std::memory_order_acquire);
        CHECK(n >= 1, "mint writes a security event");
        const auto& minted = ring.ring[(n - 1) % kSecurityEventRingSize];
        CHECK(minted.kind == SecurityEventKind::PostureObserve, "mint is a posture observation");
        CHECK(std::string_view(minted.reason) == kRebindGrantReason,
              "mint reason is mutate:rebind");
        CHECK(!minted.denied, "mint is not a denial");
    }

    reset_security_event_ring_for_test();
    CHECK(admit(Effect::Mutate, "mutate:rebind"), "armed grant admits mutate:rebind");
    {
        auto& ring = g_security_event_ring();
        const auto n = ring.seq.load(std::memory_order_acquire);
        CHECK(n >= 1, "allow writes a security event");
        const auto& allowed = ring.ring[(n - 1) % kSecurityEventRingSize];
        CHECK(allowed.kind == SecurityEventKind::EffectAllow, "allow kind is EffectAllow");
        CHECK(std::string_view(allowed.op) == "mutate:rebind", "allow op is mutate:rebind");
        CHECK(std::string_view(allowed.reason) == kRebindGrantReason,
              "allow reason joins the grant");
        CHECK(!allowed.denied, "allow is not denied");
    }

    CHECK(!admit(Effect::Mutate, "mutate:set-body"), "set-body stays denied");
    CHECK(!admit(Effect::Mutate, "set-code"), "set-code stays denied");
    const auto wide = static_cast<Effect>(static_cast<std::uint16_t>(Effect::Mutate) |
                                          static_cast<std::uint16_t>(Effect::Write));
    CHECK(!admit(wide, "mutate:rebind"), "Mutate|Write is not covered");

    disarm_rebind_grant();
    CHECK(!admit(Effect::Mutate, "mutate:rebind"), "disarm closes rebind");

    {
        const auto path =
            std::filesystem::path(AURA_SOURCE_DIR) / "src/compiler/evaluator_security.cpp";
        std::ifstream in(path);
        std::string src((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        CHECK(src.find("rebind_self") != std::string::npos,
              "require_effect still names the narrow self-admission");
        CHECK(src.find("check_and_record_effect") != std::string::npos,
              "the effect audit call stays on the rebind path");
    }

    g_capability_registry().clear_for_test();
    std::println("\n=== rebind grant: {} passed, {} failed ===", aura::test::g_passed,
                 aura::test::g_failed);
    return aura::test::g_failed == 0 ? 0 : 1;
}
