// @category: unit
// @reason: Issues #5894 #5893 #5897 #5901 — file rebind workspace,
// nested-literal commit, hash data mutation, rebind add-path install.
//
//   #5894: with only mutate:rebind granted, a source program is the live
//          rebind workspace (audited). set-code and mutate:set-body stay denied.
//   #5893: rebinding a large nested list literal must leave the workspace
//          commitable. The next rebind is not commit-not-ready.
//   #5897: hash-set! on a published table is ordinary data, not code
//          mutation, for a single-tenant kernel. Multi-tenant still needs Mutate.
//   #5901: mutate:rebind of a missing name adds a define and installs it
//          (bound + source), instead of returning #t with the name unbound
//          or persist-rejecting the boundary under Production/Full.

#include "test_harness.hpp"

#include "compiler/runtime_shared.h"
#include "compiler/security_capabilities.h"
#include "compiler/typed_mutation_audit.h"
#include "core/capability_model.hh"
#include "core/allocator_reclaim.hh"
#include "core/provenance_tracker.hh"
#include "core/sandbox.hh"
#include "core/security_event.hh"

#include <print>
#include <string>
#include <string_view>

import std;
import aura.core.ast;
import aura.compiler.service;
import aura.compiler.value;

using aura::compiler::CompilerService;
using aura::compiler::types::as_bool;
using aura::compiler::types::as_int;
using aura::compiler::types::is_bool;
using aura::compiler::types::is_error;
using aura::compiler::types::is_int;
using aura::core::capability::g_capability_registry;
using aura::core::capability::kRebindGrantReason;
using aura::core::sandbox::SandboxMode;
using aura::core::sandbox::set_mode;
using aura::core::security_event::g_security_event_ring;
using aura::core::security_event::kSecurityEventRingSize;
using aura::core::security_event::reset_security_event_ring_for_test;
using aura::core::security_event::SecurityEventKind;

namespace {

std::string failure_text(CompilerService& cs, const auto& r) {
    if (!r)
        return r.error().message;
    if (is_error(*r))
        return cs.evaluator().soft_error_message(*r);
    return {};
}

bool ring_has(SecurityEventKind kind, std::string_view op, std::string_view reason) {
    auto& ring = g_security_event_ring();
    const auto n = ring.seq.load(std::memory_order_acquire);
    const auto limit = n < kSecurityEventRingSize ? n : kSecurityEventRingSize;
    for (std::uint64_t i = 0; i < limit; ++i) {
        const auto& ev = ring.ring[(n - 1 - i) % kSecurityEventRingSize];
        if (ev.kind != kind)
            continue;
        if (std::string_view(ev.op) != op)
            continue;
        if (std::string_view(ev.reason) != reason)
            continue;
        if (ev.denied)
            continue;
        return true;
    }
    return false;
}

void prod_face(CompilerService& cs, bool with_mutate) {
    auto& ev = cs.evaluator();
    ev.set_effect_sandbox_mode(1);
    set_mode(SandboxMode::Restricted);
    ev.set_capability_tenant_id(0);
    if (::aura::core::current_mutation_epoch() == 0)
        ::aura::core::bump_mutation_epoch();
    const auto epoch = ::aura::core::current_mutation_epoch();
    g_capability_registry().emit_rebind_grant(/*tenant=*/0, epoch, epoch);
    const auto st = ev.enter_soft_session(/*extra=*/0, with_mutate);
    CHECK(st.active && !st.refused, "soft session active without a full mutate bit");
    CHECK(ev.kernel_self_single_tenant(), "prod face is a single-tenant kernel");
}

void test_file_workspace() {
    std::println("\n--- #5894: file source is the rebind workspace ---");
    g_capability_registry().clear_for_test();
    reset_security_event_ring_for_test();
    CompilerService cs;
    prod_face(cs, /*with_mutate=*/false);
    const char* src = "(define (n5894) 1)\n";
    CHECK(cs.evaluator().adopt_loaded_source_workspace(src), "entry source installs a workspace");
    CHECK(cs.evaluator().workspace_flat() != nullptr, "workspace flat is live");
    CHECK(ring_has(SecurityEventKind::PostureObserve, "workspace-from-source", kRebindGrantReason),
          "install is audited under mutate:rebind");
    auto defined = cs.eval(src);
    CHECK(defined.has_value() && !is_error(*defined), "entry source still evaluates");
    auto reb = cs.eval("(mutate :rebind \"n5894\" \"(define (n5894) 2)\" \"5894\")");
    CHECK(reb.has_value() && is_bool(*reb) && as_bool(*reb),
          std::format("rebind of a file define: {}", failure_text(cs, reb)));
    CHECK(ring_has(SecurityEventKind::EffectAllow, "mutate:rebind", kRebindGrantReason),
          "rebind allow joins the grant");
    auto n = cs.eval("(n5894)");
    CHECK(n.has_value() && is_int(*n) && as_int(*n) == 2,
          std::format("rebound define returns 2: {}", failure_text(cs, n)));
    auto set_code = cs.eval("(set-code \"(define (n5894) 3)\")");
    CHECK(set_code.has_value() && is_error(*set_code), "set-code stays denied");
    if (set_code.has_value() && is_error(*set_code)) {
        const auto msg = cs.evaluator().soft_error_message(*set_code);
        CHECK(msg.find("op=set-code") != std::string::npos, "set-code deny names the op");
    }
    const auto heap_before = cs.evaluator().string_heap().size();
    auto set_body = cs.eval("(mutate :set-body \"n5894\" \"(lambda () 9)\")");
    CHECK(set_body.has_value(), "set-body returns a value");
    CHECK(!(set_body.has_value() && is_bool(*set_body) && as_bool(*set_body)),
          "mutate:set-body is not a success");
    bool set_body_named = false;
    const auto& heap = cs.evaluator().string_heap();
    for (std::size_t i = heap_before; i < heap.size(); ++i) {
        if (heap[i].find("op=mutate:set-body") != std::string::npos)
            set_body_named = true;
    }
    CHECK(set_body_named, "set-body deny names the op");
    auto after = cs.eval("(n5894)");
    CHECK(after.has_value() && is_int(*after) && as_int(*after) == 2,
          "mutate:set-body does not change the definition");
    g_capability_registry().clear_for_test();
}

void test_nested_literal() {
    std::println("\n--- #5893: nested literal rebind stays commitable ---");
    aura::compiler::typed_audit::apply_production_audit_defaults();
    CompilerService cs;
    auto installed = cs.eval("(set-code \"(define (cfg) '(a))\")");
    CHECK(installed.has_value() && !is_error(*installed),
          std::format("set-code small define: {}", failure_text(cs, installed)));
    CHECK(cs.eval("(eval-current)").has_value(), "eval-current");
    std::string huge = "(define (cfg) '(";
    for (int i = 0; i < 400; ++i)
        huge += " a";
    huge += "))";
    const auto first = std::format("(mutate :rebind \"cfg\" \"{}\" \"5893-literal\")", huge);
    auto r1 = cs.eval(first);
    CHECK(r1.has_value() && is_bool(*r1) && as_bool(*r1),
          std::format("large nested literal rebind: {}", failure_text(cs, r1)));
    CHECK(!aura::compiler::typed_audit::last_partial_cone_truncated(),
          "literal did not leave the partial cone truncated");
    auto r2 = cs.eval("(mutate :rebind \"cfg\" \"(define (cfg) 'z)\" \"5893-next\")");
    const auto why = failure_text(cs, r2);
    CHECK(r2.has_value() && is_bool(*r2) && as_bool(*r2),
          std::format("next rebind after the literal: {}", why));
    CHECK(why.find("commit-not-ready") == std::string::npos, "next rebind is not commit-not-ready");
    CHECK(cs.eval("(eval-current)").has_value(), "eval-current after the second rebind");
    auto z = cs.eval("(eq? (cfg) 'z)");
    CHECK(z.has_value() && is_bool(*z) && as_bool(*z),
          std::format("cfg is the second body: {}", failure_text(cs, z)));
    aura::compiler::typed_audit::reset_production_audit_defaults_for_test();
}

void test_hash_data() {
    std::println("\n--- #5897: hash-set! is data, not code mutation ---");
    g_capability_registry().clear_for_test();
    CompilerService cs;
    prod_face(cs, /*with_mutate=*/false);
    auto defined =
        cs.eval("(define box5897 (hash)) (define (fill5897) (hash-set! box5897 \"m\" 2))");
    CHECK(defined.has_value() && !is_error(*defined),
          std::format("published hash and filler: {}", failure_text(cs, defined)));
    auto direct = cs.eval("(hash-set! box5897 \"k\" 1)");
    CHECK(direct.has_value() && !is_error(*direct),
          std::format("hash-set! on a published table: {}", failure_text(cs, direct)));
    auto k = cs.eval("(hash-ref box5897 \"k\" 0)");
    CHECK(k.has_value() && is_int(*k) && as_int(*k) == 1,
          std::format("direct hash-set! stored 1: {}", failure_text(cs, k)));
    auto filled = cs.eval("(fill5897)");
    CHECK(filled.has_value() && !is_error(*filled),
          std::format("hash-set! from another procedure: {}", failure_text(cs, filled)));
    auto m = cs.eval("(hash-ref box5897 \"m\" 0)");
    CHECK(m.has_value() && is_int(*m) && as_int(*m) == 2,
          std::format("cross-procedure hash-set! stored 2: {}", failure_text(cs, m)));

    aura::core::provenance::set_multi_tenant_env_active(true);
    CompilerService mt;
    auto& ev = mt.evaluator();
    ev.set_effect_sandbox_mode(1);
    set_mode(SandboxMode::Restricted);
    ev.set_capability_tenant_id(5897);
    auto hv = mt.eval("(hash)");
    CHECK(hv.has_value() && !is_error(*hv), "multi-tenant table builds");
    if (hv.has_value() && !is_error(*hv)) {
        const auto hidx = static_cast<std::uint64_t>((*hv).val) >> 6;
        aura_hash_mark_workspace_reachable(hidx);
        aura_hash_mutate_operand_push((*hv).val);
        const bool published =
            ev.require_effect(aura::compiler::security::kEffectMutate, "hash-set!", 0);
        aura_hash_mutate_operand_pop();
        CHECK(!published, "multi-tenant published hash still requires Mutate");
    }
    aura::core::provenance::set_multi_tenant_env_active(false);
    g_capability_registry().clear_for_test();
}

// Issue #5901: a rebind of a name with no existing Define was a silent
// no-op. The add path returned #t before copying the existing-name
// pipeline's post-link work, so the new name never bound into top_env and
// Production/Full persist-rejected the boundary at the outermost
// post-mutate-typecheck gate. The add path now runs the same gates and
// env refresh, and appends the form to the workspace source.
void test_rebind_add_path() {
    std::println("\n--- #5901: rebind add-path installs the new define ---");
    g_capability_registry().clear_for_test();
    aura::compiler::typed_audit::apply_production_audit_defaults();
    {
        CompilerService cs;
        auto& ev = cs.evaluator();
        ev.set_effect_sandbox_mode(1);
        set_mode(SandboxMode::Restricted);
        ev.set_capability_tenant_id(0);
        if (::aura::core::current_mutation_epoch() == 0)
            ::aura::core::bump_mutation_epoch();
        const auto epoch = ::aura::core::current_mutation_epoch();
        g_capability_registry().emit_rebind_grant(/*tenant=*/0, epoch, epoch);
        const auto st = ev.enter_soft_session(/*extra=*/0, /*with_mutate=*/false);
        CHECK(st.active && !st.refused, "prod add-path session active");
        const char* src = "(define (anchor5901) 1)\n";
        CHECK(ev.adopt_loaded_source_workspace(src), "entry source installs a workspace");
        auto defined = cs.eval(src);
        CHECK(defined.has_value() && !is_error(*defined), "entry source evaluates");

        auto add_scalar = cs.eval(R"aura((mutate :rebind "fresh5901" "42" "add-scalar"))aura");
        CHECK(add_scalar.has_value() && is_bool(*add_scalar) && as_bool(*add_scalar),
              std::format("prod add of a scalar: {}", failure_text(cs, add_scalar)));
        auto scalar = cs.eval("fresh5901");
        CHECK(scalar.has_value() && is_int(*scalar) && as_int(*scalar) == 42,
              std::format("added scalar binds: {}", failure_text(cs, scalar)));

        auto add_fn =
            cs.eval(R"aura((mutate :rebind "freshfn5901" "(lambda (x) (+ x 1))" "add-fn"))aura");
        CHECK(add_fn.has_value() && is_bool(*add_fn) && as_bool(*add_fn),
              std::format("prod add of a lambda: {}", failure_text(cs, add_fn)));
        auto call = cs.eval("(freshfn5901 41)");
        CHECK(call.has_value() && is_int(*call) && as_int(*call) == 42,
              std::format("added lambda calls: {}", failure_text(cs, call)));

        auto anchor = cs.eval("(anchor5901)");
        CHECK(anchor.has_value() && is_int(*anchor) && as_int(*anchor) == 1,
              std::format("sibling define still evaluates: {}", failure_text(cs, anchor)));

        // The #5412 source append keeps the new form across eval-current.
        CHECK(cs.eval("(eval-current)").has_value(), "eval-current after an add");
        auto scalar_after = cs.eval("fresh5901");
        CHECK(
            scalar_after.has_value() && is_int(*scalar_after) && as_int(*scalar_after) == 42,
            std::format("added scalar survives eval-current: {}", failure_text(cs, scalar_after)));
        auto call_after = cs.eval("(freshfn5901 41)");
        CHECK(call_after.has_value() && is_int(*call_after) && as_int(*call_after) == 42,
              std::format("added lambda survives eval-current: {}", failure_text(cs, call_after)));
        g_capability_registry().clear_for_test();
    }
    aura::compiler::typed_audit::reset_production_audit_defaults_for_test();

    // Soft/Off face: the same add must bind without the Production gates.
    {
        CompilerService cs;
        auto installed = cs.eval(R"aura((set-code "(define (anchor5901b) 1)"))aura");
        CHECK(installed.has_value() && !is_error(*installed),
              std::format("soft set-code: {}", failure_text(cs, installed)));
        CHECK(cs.eval("(eval-current)").has_value(), "soft eval-current");
        auto add = cs.eval(R"aura((mutate :rebind "soft5901" "7" "soft-add"))aura");
        CHECK(add.has_value() && is_bool(*add) && as_bool(*add),
              std::format("soft add: {}", failure_text(cs, add)));
        auto v = cs.eval("soft5901");
        CHECK(v.has_value() && is_int(*v) && as_int(*v) == 7,
              std::format("soft added name binds: {}", failure_text(cs, v)));
        CHECK(cs.eval("(eval-current)").has_value(), "soft eval-current after add");
        auto v2 = cs.eval("soft5901");
        CHECK(v2.has_value() && is_int(*v2) && as_int(*v2) == 7,
              std::format("soft added name survives eval-current: {}", failure_text(cs, v2)));
    }
}

// Issue #6238: a narrow mutate:rebind grant must authorize every atomic-batch
// sub-op by its own operation name. mutate:set-body inside the batch is denied
// and leaves the live definition unchanged; a batch of rebinds still succeeds.
void test_batch_narrow_rebind() {
    std::println("\n--- #6238: atomic-batch authorizes each sub-op name ---");
    g_capability_registry().clear_for_test();
    CompilerService cs;
    prod_face(cs, /*with_mutate=*/false);
    const char* src = "(define (batch_subop_target x) (+ x 1))\n";
    CHECK(cs.evaluator().adopt_loaded_source_workspace(src), "6238: source workspace installed");
    auto defined = cs.eval(src);
    CHECK(defined.has_value() && !is_error(*defined), "6238: source evaluates");
    auto before = cs.eval("(batch_subop_target 0)");
    CHECK(before.has_value() && is_int(*before) && as_int(*before) == 1, "6238: initial value 1");

    auto bad =
        cs.eval("(mutate :atomic-batch (list (list \"mutate:set-body\" \"batch_subop_target\" "
                "\"(lambda (x) (+ x 9))\" \"evil\")))");
    const bool bad_ok = bad.has_value() && !is_error(*bad) && is_bool(*bad) && as_bool(*bad);
    CHECK(!bad_ok, "6238: set-body sub-op is denied under mutate:rebind grant");
    auto unchanged = cs.eval("(batch_subop_target 0)");
    CHECK(unchanged.has_value() && is_int(*unchanged) && as_int(*unchanged) == 1,
          "6238: denied batch leaves live definition value unchanged");

    auto good =
        cs.eval("(mutate :atomic-batch (list (list \"mutate:rebind\" \"batch_subop_target\" "
                "\"(lambda (x) (+ x 2))\" \"good\")))");
    CHECK(good.has_value() && is_bool(*good) && as_bool(*good),
          std::format("6238: all-rebind batch succeeds: {}", failure_text(cs, good)));
    auto after = cs.eval("(batch_subop_target 0)");
    CHECK(after.has_value() && is_int(*after) && as_int(*after) == 2,
          std::format("6238: rebind batch value is 2: {}", failure_text(cs, after)));
    g_capability_registry().clear_for_test();
}

// Issue #6239: a failed mutate:atomic-batch must restore the live definition
// value, not only claim topology was restored. The set-body lockless helper
// used to log the wrong parent/index, so rollback force-marked the record and
// left the new body live; rebind failures must restore too, with or without a
// sub-op summary.
void test_failed_batch_restores_value() {
    std::println("\n--- #6239: failed atomic-batch restores definition value ---");
    aura::compiler::typed_audit::apply_production_audit_defaults();
    g_capability_registry().clear_for_test();
    CompilerService cs;
    prod_face(cs, /*with_mutate=*/false);
    const char* src = "(define (batch_rollback_target x) (+ x 1))\n";
    CHECK(cs.evaluator().adopt_loaded_source_workspace(src), "6239: source workspace installed");
    auto defined = cs.eval(src);
    CHECK(defined.has_value() && !is_error(*defined), "6239: source evaluates");

    auto bad_set_body =
        cs.eval("(mutate :atomic-batch (list (list \"mutate:set-body\" \"batch_rollback_target\" "
                "\"(lambda (x) (+ x badvar))\")))");
    const bool set_body_ok = bad_set_body.has_value() && !is_error(*bad_set_body) &&
                             is_bool(*bad_set_body) && as_bool(*bad_set_body);
    CHECK(!set_body_ok, "6239: failing set-body batch does not report success");
    auto after_set_body = cs.eval("(batch_rollback_target 0)");
    CHECK(after_set_body.has_value() && is_int(*after_set_body) && as_int(*after_set_body) == 1,
          std::format("6239: set-body failure restores value to 1: {}",
                      failure_text(cs, after_set_body)));

    auto bad_rebind =
        cs.eval("(mutate :atomic-batch (list (list \"mutate:rebind\" \"batch_rollback_target\" "
                "\"(lambda (x) (+ x badvar))\")))");
    const bool rebind_ok = bad_rebind.has_value() && !is_error(*bad_rebind) &&
                           is_bool(*bad_rebind) && as_bool(*bad_rebind);
    CHECK(!rebind_ok, "6239: failing rebind batch without summary does not report success");
    auto after_rebind = cs.eval("(batch_rollback_target 0)");
    CHECK(after_rebind.has_value() && is_int(*after_rebind) && as_int(*after_rebind) == 1,
          std::format("6239: rebind failure restores value to 1: {}",
                      failure_text(cs, after_rebind)));
    g_capability_registry().clear_for_test();
    aura::compiler::typed_audit::reset_production_audit_defaults_for_test();
}

// Issue #6242: prod preset rejects stale stable refs (FailOnStale) instead of
// auto-refreshing them; non-prod Restricted keeps auto-refresh.
void test_prod_fail_on_stale() {
    std::println("\n--- #6242: prod preset rejects stale stable refs ---");
    aura::memory::set_prod_preset_active(true);
    g_capability_registry().clear_for_test();
    CompilerService cs;
    prod_face(cs, /*with_mutate=*/false);
    const char* src = "(define (stale_ref_target x) (+ x 1))\n";
    CHECK(cs.evaluator().adopt_loaded_source_workspace(src), "6242: source workspace installed");
    auto defined = cs.eval(src);
    CHECK(defined.has_value() && !is_error(*defined), "6242: source evaluates");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "6242: workspace exists");
    if (ws != nullptr) {
        aura::ast::NodeId node = aura::ast::NULL_NODE;
        for (aura::ast::NodeId id = 1; id < ws->size(); ++id) {
            if (!ws->is_free_slot(id) && ws->is_live_node(id)) {
                node = id;
                break;
            }
        }
        CHECK(node != aura::ast::NULL_NODE, "6242: live node found");
        if (node != aura::ast::NULL_NODE) {
            auto ref = cs.evaluator().make_stamped_ref(node);
            ref.gen = static_cast<std::uint16_t>(ref.gen + 1);
            CHECK(!cs.evaluator().ensure_valid_or_refresh(ref, /*auto_refresh=*/true).has_value(),
                  "6242: prod rejects stale ref instead of refreshing");
            aura::memory::set_prod_preset_active(false);
            auto ref2 = cs.evaluator().make_stamped_ref(node);
            ref2.gen = static_cast<std::uint16_t>(ref2.gen + 1);
            CHECK(cs.evaluator().ensure_valid_or_refresh(ref2, /*auto_refresh=*/true).has_value(),
                  "6242: non-prod Restricted keeps auto-refresh");
        }
    }
    aura::memory::set_prod_preset_active(false);
    g_capability_registry().clear_for_test();
}

} // namespace

int main() {
    test_file_workspace();
    test_nested_literal();
    test_hash_data();
    test_rebind_add_path();
    test_batch_narrow_rebind();
    test_failed_batch_restores_value();
    test_prod_fail_on_stale();
    std::println("\n=== prod rebind/hash: {} passed, {} failed ===", aura::test::g_passed,
                 aura::test::g_failed);
    return aura::test::g_failed == 0 ? 0 : 1;
}
