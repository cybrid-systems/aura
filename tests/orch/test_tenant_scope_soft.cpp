// @category: security
// @reason: Review 2026-12-10 — under AURA_SANDBOX=off the resume hook returned
// before installing the fiber's TenantScope, so an orch agent body inherited
// the host's LIVE principal instead of the tenant stamped at spawn: a host that
// switched principal while the body was parked changed the body's identity (and
// with it the quota bucket and the audit tenant). The early return is now gated
// on the fiber actually naming a tenant.
//
// The functional read ("what tenant does the body see?") needs a tenant-visible
// primitive inside an agent body; the security/query surfaces are not readable
// from a body today, so this pins the gate and the install path around it.

#include "core/runtime_config.hh"
#include "core/sandbox.hh"
#include "test_harness.hpp"

#include <fstream>
#include <iterator>
#include <print>
#include <string>

import std;
import aura.compiler.service;
import aura.compiler.value;

namespace {

using aura::test::g_failed;
using aura::test::g_passed;

static std::string read_source(const char* rel) {
    for (const auto* prefix : {"", "../", "../../"}) {
        std::ifstream in(std::string(prefix) + rel);
        if (!in)
            continue;
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }
    return {};
}

static int run_test_tenant_scope_soft() {
    std::println("=== Review 2026-12-10: tenant scope under sandbox=off ===");
    ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);

    const auto src = read_source("src/compiler/evaluator_fiber_mutation.cpp");
    CHECK(!src.empty(), "AC1: read evaluator_fiber_mutation.cpp");

    // -- AC1: the Soft skip is gated on the fiber carrying a tenant --
    {
        std::println("\n--- AC1: the early return no longer skips a stamped fiber ---");
        CHECK(src.find("if (mode == 0 && !f->has_assigned_tenant())") != std::string::npos,
              "AC1: the Soft skip is gated on the fiber carrying a tenant");
        // The ungated form must not come back.
        CHECK(src.find("if (mode == 0)\n        return;") == std::string::npos,
              "AC1: no bare mode == 0 return in the resume hook");
    }

    // -- AC2: the install path sits behind that gate --
    {
        std::println("\n--- AC2: scope + quota binding are reachable under Soft ---");
        const auto gate = src.find("if (mode == 0 && !f->has_assigned_tenant())");
        const auto scope = src.find("std::make_unique<Evaluator::TenantScope>");
        const auto quota = src.find("set_current_quota_tenant(qtid)");
        CHECK(gate != std::string::npos && scope != std::string::npos && quota != std::string::npos,
              "AC2: gate, TenantScope install and quota bind all present");
        CHECK(gate < scope, "AC2: the TenantScope install is behind the gate");
        CHECK(gate < quota, "AC2: the quota-tenant bind is behind the gate");
    }

    std::println("\n=== tenant scope soft: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

} // namespace

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_tenant_scope_soft();
}
#endif
