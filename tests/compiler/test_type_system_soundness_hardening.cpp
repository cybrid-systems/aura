// @category: unit
// @reason: Issues #6303, #6304, #6305, #6306 — type system soundness hardening
// redline tests: cross-thread & >4K closure param contracts, TypeRegistry::compact()
// generation-aware runtime checks, (: name T val) check-before-bind + composite
// guards + Float->Int UB guard, and sound FORALL polymorphic subtyping.

#include "test_harness.hpp"

#include "compiler/typed_mutation_audit.h"
#include <cmath>
#include <cstdint>
#include <print>
#include <string>

import std;
import aura.compiler.evaluator;
import aura.compiler.ir_executor;
import aura.compiler.service;
import aura.compiler.type_checker;
import aura.compiler.type_concepts;
import aura.core;
import aura.diag;
import aura.compiler.value;
import aura.core.type;
import aura.compiler.ir;

namespace {

using aura::compiler::CompilerService;
using aura::compiler::IRInterpreter;
using aura::compiler::types::as_float;
using aura::compiler::types::as_int;
using aura::compiler::types::is_error;
using aura::compiler::types::is_float;
using aura::compiler::types::is_int;
using aura::compiler::types::make_int;
using aura::compiler::types::make_string;
using aura::core::TypeId;
using aura::core::TypeRegistry;
using aura::core::TypeTag;
using aura::test::g_failed;
using aura::test::g_passed;

bool is_type_error_result(const aura::compiler::EvalResult& r) {
    return !r.has_value() || is_error(*r);
}

} // namespace

int main() {
    // ── #6303 (P0-1): Closure parameter contracts survive >4096 closures & cross-thread fiber ──
    {
        CompilerService svc;
        auto def = svc.eval("(define first-typed (lambda ((: x Int)) (+ x 1)))");
        CHECK(def.has_value(), "#6303 define first-typed");

        auto ok1 = svc.eval("(first-typed 41)");
        CHECK(ok1.has_value() && is_int(*ok1) && as_int(*ok1) == 42, "#6303 valid call returns 42");

        // Create >4096 typed closures on the same thread; first-typed must retain its contract.
        auto spam = svc.eval(R"(
            (let loop ((i 0))
              (if (< i 4200)
                  (begin
                    (lambda ((: y Int)) y)
                    (loop (+ i 1)))
                  i))
        )");
        CHECK(spam.has_value() && is_int(*spam) && as_int(*spam) == 4200,
              "#6303 created 4200 typed closures");

        auto bad_after_4k = svc.eval(R"((first-typed "bad"))");
        CHECK(is_type_error_result(bad_after_4k),
              "#6303 first-typed still rejects String after >4096 closures");

        // Cross-thread fiber:spawn calling parent-created typed closure with bad arg.
        auto cross_thread = svc.eval(R"(
            (let ((f (fiber:spawn (lambda () (first-typed "cross-thread-bad")))))
              (fiber:join f))
        )");
        CHECK(is_type_error_result(cross_thread),
              "#6303 cross-thread fiber call still enforces Int parameter contract");

        svc.quiesce_background_workers();
    }

    // ── #6304 (P0-2): TypeRegistry::compact() generation-aware runtime checks ──
    {
        TypeRegistry treg;
        const auto custom_fn = treg.register_func({treg.int_type()}, treg.string_type());
        CHECK(custom_fn.valid() && custom_fn.index >= 10, "#6304 custom type registered");

        const auto gen_before = treg.generation();
        treg.compact();
        const auto gen_after = treg.generation();
        CHECK(gen_after > gen_before, "#6304 compact() bumps generation");

        const auto resolved_int = treg.resolve_runtime_type_id(1);
        CHECK(resolved_int.valid() && resolved_int.generation == gen_after &&
                  treg.tag_of(resolved_int) == TypeTag::INT,
              "#6304 resolve_runtime_type_id(1) resolves INT at new generation");

        const auto resolved_reclaimed = treg.resolve_runtime_type_id(custom_fn.index);
        CHECK(!resolved_reclaimed.valid(),
              "#6304 resolve_runtime_type_id rejects reclaimed index after compact()");

        // End-to-end IRInterpreter strict-mode check after compact() (generation >= 2):
        //   - Dynamic (type_id=0) must NOT falsely reject Int
        //   - Int (type_id=1) must accept Int and reject Bool
        aura::compiler::Evaluator eval_for_prims;
        auto run_strict = [&](aura::ir::IROpcode op, std::uint32_t imm, std::uint32_t tid) {
            aura::ir::IRModule mod;
            mod.functions.push_back(aura::ir::IRFunction{.name = "strict_check", .local_count = 4});
            auto& fn = mod.functions.back();
            fn.blocks.push_back({0});
            fn.blocks.back().instructions = {
                {op, {0, imm, 0, 0}, 0, tid},
                {aura::ir::IROpcode::Return, {0, 0, 0, 0}, 0, 0},
            };
            aura::compiler::IRContext ctx(eval_for_prims.primitives(), &treg);
            IRInterpreter interp(mod, ctx);
            interp.set_strict_mode(true);
            return interp.execute();
        };

        auto dyn_res = run_strict(aura::ir::IROpcode::ConstI64, 7, 0);
        CHECK(dyn_res.has_value() && is_int(*dyn_res) && as_int(*dyn_res) == 7,
              "#6304 strict IRInterpreter skips Dynamic expected type after compact()");

        auto int_ok = run_strict(aura::ir::IROpcode::ConstI64, 7, 1);
        CHECK(int_ok.has_value() && is_int(*int_ok) && as_int(*int_ok) == 7,
              "#6304 strict IRInterpreter accepts Int after compact()");

        auto int_bad = run_strict(aura::ir::IROpcode::ConstBool, 1, 1);
        CHECK(!int_bad.has_value(),
              "#6304 strict IRInterpreter rejects Bool for Int after compact()");
    }

    // ── #6305 (P0-3): (: name T val) check-before-bind, composite guards, Float->Int UB ──
    {
        CompilerService svc;

        // 1. Failed (: x Int "bad") must NOT bind x into eval_env.
        auto fail_bind = svc.eval(R"((: bad_var Int "not-an-int"))");
        CHECK(is_type_error_result(fail_bind), "#6305 (: bad_var Int \"not-an-int\") fails");
        auto lookup_bad = svc.eval("bad_var");
        CHECK(!lookup_bad.has_value(), "#6305 failed annotation does not leak binding bad_var");

        // 2. (: wf Float 1) widens 1 to Float and binds Float 1.0 (not Int 1).
        auto widen_ok = svc.eval("(begin (: wf Float 1) wf)");
        CHECK(widen_ok.has_value() && is_float(*widen_ok) && as_float(*widen_ok) == 1.0,
              "#6305 (: wf Float 1) binds widened Float 1.0");

        // 3. Composite values must NOT bypass Int check via DYNAMIC exemption.
        CHECK(is_type_error_result(svc.eval("(: vi Int (vector 1 2))")),
              "#6305 (: vi Int (vector 1 2)) rejected");
        CHECK(is_type_error_result(svc.eval("(: ni Int '())")), "#6305 (: ni Int '()) rejected");

        // 4. Composite runtime guards (Vector / Hash / Pair / Closure).
        CHECK(is_type_error_result(svc.eval("(: v Vector 42)")), "#6305 Vector rejects Int");
        CHECK(svc.eval("(: v2 Vector (vector 1 2))").has_value(), "#6305 Vector accepts vector");
        CHECK(is_type_error_result(svc.eval("(: h Hash 42)")), "#6305 Hash rejects Int");
        CHECK(svc.eval(R"((: h2 Hash (hash "a" 1)))").has_value(), "#6305 Hash accepts hash");
        CHECK(is_type_error_result(svc.eval("(: p Pair 42)")), "#6305 Pair rejects Int");
        CHECK(svc.eval("(: p2 Pair (cons 1 2))").has_value(), "#6305 Pair accepts pair");
        CHECK(is_type_error_result(svc.eval("(: f Closure 42)")), "#6305 Closure rejects Int");
        CHECK(svc.eval("(: f2 Closure (lambda (x) x))").has_value(),
              "#6305 Closure accepts lambda");

        // 5. Float -> Int coercion on NaN / +Inf / -Inf / overflow must fail cleanly (no UB).
        CHECK(is_type_error_result(svc.eval("(cast (/ 0.0 0.0) Int)")),
              "#6305 cast NaN to Int fails cleanly");
        CHECK(is_type_error_result(svc.eval("(cast (/ 1.0 0.0) Int)")),
              "#6305 cast +Inf to Int fails cleanly");
        CHECK(is_type_error_result(svc.eval("(cast (/ -1.0 0.0) Int)")),
              "#6305 cast -Inf to Int fails cleanly");
        CHECK(is_type_error_result(svc.eval("(cast 1e30 Int)")),
              "#6305 cast 1e30 to Int fails cleanly");

        svc.quiesce_background_workers();
    }

    // ── #6306 (P0-4): Sound FORALL polymorphic subtyping without registry leak ──
    {
        TypeRegistry treg;
        const auto a = treg.make_var("a");
        const auto b = treg.make_var("b");
        const auto int_t = treg.int_type();
        const auto str_t = treg.string_type();

        const auto poly_id = treg.register_forall(a, treg.register_func({a}, a));
        const auto poly_id_b = treg.register_forall(b, treg.register_func({b}, b));
        const auto mono_ii = treg.register_forall(b, treg.register_func({int_t}, int_t));
        const auto mono_ii_same_var = treg.register_forall(a, treg.register_func({int_t}, int_t));
        const auto mono_is = treg.register_forall(b, treg.register_func({int_t}, str_t));
        const auto curried_ab =
            treg.register_forall(a, treg.register_forall(b, treg.register_func({a}, b)));
        const auto curried_aa =
            treg.register_forall(a, treg.register_forall(b, treg.register_func({a}, a)));

        const auto size_before = treg.size();

        CHECK(treg.is_subtype(poly_id, poly_id_b), "#6306 ∀a.a->a <: ∀b.b->b");
        CHECK(treg.is_subtype(poly_id, mono_ii), "#6306 ∀a.a->a <: ∀b.Int->Int");
        CHECK(!treg.is_subtype(poly_id, mono_is), "#6306 ∀a.a->a NOT <: ∀b.Int->String");
        CHECK(!treg.is_subtype(mono_ii, poly_id), "#6306 ∀b.Int->Int NOT <: ∀a.a->a");
        CHECK(!treg.is_subtype(mono_ii_same_var, poly_id),
              "#6306 ∀a.Int->Int NOT <: ∀a.a->a (shared binder id)");
        CHECK(treg.is_subtype(curried_ab, curried_ab), "#6306 ∀a.∀b.a->b <: ∀a.∀b.a->b");
        CHECK(!treg.is_subtype(curried_aa, curried_ab), "#6306 ∀a.∀b.a->a NOT <: ∀a.∀b.a->b");
        // Higher-rank contravariant FORALL subtyping:
        // ((∀a. a->a) -> Int) vs ((∀b. Int->Int) -> Int) and ((∀b. b->Int) -> Int)
        const auto ho_poly_id = treg.register_func({poly_id}, int_t);
        const auto ho_poly_id_b = treg.register_func({poly_id_b}, int_t);
        const auto ho_mono_ii = treg.register_func({mono_ii}, int_t);
        const auto poly_b_to_int = treg.register_forall(b, treg.register_func({b}, int_t));
        const auto ho_b_to_int = treg.register_func({poly_b_to_int}, int_t);
        const auto size_after_ho = treg.size();

        CHECK(treg.is_subtype(ho_poly_id, ho_poly_id_b),
              "#6306 ((∀a.a->a)->Int) <: ((∀b.b->b)->Int)");
        CHECK(treg.is_subtype(ho_mono_ii, ho_poly_id),
              "#6306 ((∀b.Int->Int)->Int) <: ((∀a.a->a)->Int) (contravariant)");
        CHECK(!treg.is_subtype(ho_poly_id, ho_mono_ii),
              "#6306 ((∀a.a->a)->Int) NOT <: ((∀b.Int->Int)->Int) (contravariant)");
        CHECK(!treg.is_subtype(ho_poly_id, ho_b_to_int),
              "#6306 ((∀a.a->a)->Int) NOT <: ((∀b.b->Int)->Int) (contravariant)");
        CHECK(treg.size() == size_after_ho,
              "#6306 is_subtype does not leak TypeRegistry entries (incl. higher-rank)");
    }


    // ── #6307 (P0-5): Narrowing + set! / closure escape must NOT elide runtime type checks ──
    {
        CompilerService svc;

        // Direct set! inside (if (integer? x) ...) invalidates narrowing; (+ x 1) must fail.
        auto def1 = svc.eval(R"(
            (define f-set-narrow
              (lambda (x)
                (if (integer? x)
                    (begin
                      (set! x "bad")
                      (+ x 1))
                    0)))
        )");
        CHECK(def1.has_value(), "#6307 define f-set-narrow");
        auto res1 = svc.eval("(f-set-narrow 10)");
        CHECK(is_type_error_result(res1),
              "#6307 (if (integer? x) (begin (set! x \"bad\") (+ x 1)) 0) triggers runtime error");

        // Closure-captured set! mutating a let-cell x after (integer? x) must also trigger runtime
        // error.
        auto def2 = svc.eval(R"(
            (define f-escape-narrow
              (lambda (init)
                (let ((x init))
                  (let ((clobber (lambda () (set! x "bad"))))
                    (if (integer? x)
                        (begin
                          (clobber)
                          (+ x 1))
                        0)))))
        )");
        CHECK(def2.has_value(), "#6307 define f-escape-narrow");
        auto res2 = svc.eval("(f-escape-narrow 10)");
        CHECK(is_type_error_result(res2),
              "#6307 closure-escaped set! after (integer? x) triggers runtime error");

        // Safe immutable narrowing still works cleanly.
        auto def3 = svc.eval(R"(
            (define f-safe-narrow
              (lambda (x)
                (if (integer? x) (+ x 1) 0)))
        )");
        CHECK(def3.has_value(), "#6307 define f-safe-narrow");
        auto res3 = svc.eval("(f-safe-narrow 41)");
        CHECK(res3.has_value() && is_int(*res3) && as_int(*res3) == 42,
              "#6307 safe unmutated (if (integer? x) (+ x 1) 0) returns 42");

        svc.quiesce_background_workers();
    }

    // ── #6308 (P1): Mutable container invariance, no side-table pollution, index & fallback ──
    {
        CompilerService svc;

        // 1. Two independent empty (vector) instances must not pollute each other.
        auto r_vec_iso = svc.typecheck_full(R"(
            (let ((a (vector)) (b (vector)))
              (vector-set! a 0 1)
              (vector-set! b 0 "hi")
              0)
        )");
        CHECK(!r_vec_iso.has_errors, "#6308 independent empty (vector) instances do not pollute");

        // 2. Two independent empty (hash) instances must not pollute each other.
        auto r_hash_iso = svc.typecheck_full(R"(
            (let ((h1 (hash)) (h2 (hash)))
              (hash-set! h1 "k" 1)
              (hash-set! h2 "k" "v")
              0)
        )");
        CHECK(!r_hash_iso.has_errors, "#6308 independent empty (hash) instances do not pollute");

        // 3. vector-ref / vector-set! must reject non-Int index.
        auto r_vec_ref_bad = svc.typecheck_full(R"(
            (let ((v (vector 1 2 3)))
              (vector-ref v "bad"))
        )");
        CHECK(r_vec_ref_bad.has_errors, "#6308 vector-ref bad index reports TypeError");

        auto r_vec_set_bad = svc.typecheck_full(R"(
            (let ((v (vector 1 2 3)))
              (vector-set! v "bad" 9))
        )");
        CHECK(r_vec_set_bad.has_errors, "#6308 vector-set! bad index reports TypeError");

        // 4. hash-ref with conflicting fallback must not mis-type result as pure Int.
        auto r_hash_fb = svc.typecheck_full(R"(
            (let ((h (hash "k" 1)))
              (string-append (hash-ref h "k" "fallback") "!"))
        )");
        CHECK(r_hash_fb.output.find("got Int") == std::string::npos,
              "#6308 hash-ref fallback does not mis-type as pure Int");

        // 5. Mutable container invariance: Vector<Int> must not silently unify with bare Vector.
        auto r_inv = svc.typecheck_full(R"(
            (define (clobber-vec (v Vector))
              (vector-set! v 0 "bad"))
            (clobber-vec (vector 1 2 3))
        )");
        CHECK(r_inv.has_errors,
              "#6308 Vector<Int> rejected for bare Vector parameter (invariance)");

        // 6. Read-only container primitives still accept typed containers.
        auto r_ro = svc.typecheck_full(R"(
            (+ (vector-length (vector 1 2 3))
               (hash-length (hash "a" 1 "b" 2)))
        )");
        CHECK(!r_ro.has_errors, "#6308 vector-length/hash-length accept typed containers");

        svc.quiesce_background_workers();
    }

    // ── #6309 (P1): --typecheck / --strict-types macro expansion + call-site SourceLocation ──
    {
        CompilerService svc;

        auto r_macro_ok =
            svc.typecheck_full("(define-hygienic-macro (inc-one x)\n  (+ x 1))\n(inc-one 41)\n");
        CHECK(!r_macro_ok.has_errors,
              "#6309 valid hygienic macro expands cleanly without UnboundVariable");

        auto r_macro_err = svc.typecheck_full(
            "(define-hygienic-macro (bad-add x)\n  (+ x \"oops\"))\n(bad-add 1)\n");
        CHECK(r_macro_err.has_errors && r_macro_err.output.find("Unbound") == std::string::npos,
              "#6309 type error inside hygienic macro expansion is caught (not UnboundVariable)");
        bool has_call_site_line = false;
        for (const auto& d : r_macro_err.diagnostics) {
            if (d.location.line == 3U)
                has_call_site_line = true;
        }
        CHECK(has_call_site_line,
              "#6309 macro expansion diagnostic points to macro call site (line 3)");

        svc.quiesce_background_workers();
    }

    // ── #6310 (P1): Primitive dedup fail-fast & cross-Fiber linear ownership (#5947) ──
    {
        CompilerService svc;

        // o11: (define x (Linear ...)) + fiber:spawn moves x -> second (move x) is error.
        auto r_o11 = svc.typecheck_full(R"(
            (define x (Linear (vector 1 2)))
            (define t (fiber:spawn (lambda () (move x))))
            (move x)
        )");
        CHECK(r_o11.has_errors && r_o11.output.find("use-after-move") != std::string::npos,
              "#6310 o11 fiber:spawn linear move rejects parent use-after-move");

        // channel:send consumes linear payload -> later (move x) is use-after-move.
        auto r_chan = svc.typecheck_full(R"(
            (define ch (channel:make 1))
            (define x (Linear (vector 1 2)))
            (channel:send ch x)
            (move x)
        )");
        CHECK(r_chan.has_errors && r_chan.output.find("use-after-move") != std::string::npos,
              "#6310 channel:send consumes linear payload and rejects later move");

        // Borrowing outer linear inside fiber:spawn is rejected.
        auto r_borrow_fiber = svc.typecheck_full(R"(
            (define x (Linear (vector 1 2)))
            (define t (fiber:spawn (lambda () (borrow x))))
            t
        )");
        CHECK(r_borrow_fiber.has_errors &&
                  r_borrow_fiber.output.find("borrow-across-fiber") != std::string::npos,
              "#6310 borrow of outer linear inside fiber:spawn is rejected");

        svc.quiesce_background_workers();
    }

    // ── #6311 (P2): Recursion depth guards for AST & type unification ──
    {
        CompilerService svc;

        // 1. Deeply nested source AST returns error gracefully without stack overflow.
        std::string deep_if;
        constexpr std::size_t kDeepIfDepth = 700U;
        deep_if.reserve(kDeepIfDepth * 12U);
        for (std::size_t i = 0; i < kDeepIfDepth; ++i)
            deep_if += "(if #t ";
        deep_if += "1";
        for (std::size_t i = 0; i < kDeepIfDepth; ++i)
            deep_if += " 0)";
        auto r_deep_if = svc.typecheck_full(deep_if);
        CHECK(r_deep_if.has_errors,
              "#6311 deeply nested if source returns diagnostic without stack overflow");

        // 2. Direct 600-deep FlatAST triggers synthesize_flat kMaxAstRecursionDepth guard.
        {
            aura::ast::ASTArena arena;
            auto alloc = arena.allocator();
            aura::ast::StringPool pool(alloc);
            aura::ast::FlatAST flat(alloc);
            auto cur = flat.add_literal(1);
            auto zero = flat.add_literal(0);
            auto cond = flat.add_literal(1);
            flat.set_marker(cond, aura::ast::SyntaxMarker::BoolLiteral);
            constexpr std::size_t kFlatDepth = 600U;
            for (std::size_t i = 0; i < kFlatDepth; ++i)
                cur = flat.add_if(cond, cur, zero);
            flat.root = cur;
            aura::core::TypeRegistry treg;
            aura::compiler::TypeChecker tc(treg);
            aura::diag::DiagnosticCollector diag;
            (void)tc.infer_flat(flat, pool, flat.root, diag);
            bool found_depth_diag = false;
            for (const auto& d : diag.diagnostics()) {
                if (d.message.find("recursion depth") != std::string::npos)
                    found_depth_diag = true;
            }
            CHECK(diag.has_errors() && found_depth_diag,
                  "#6311 direct 600-deep FlatAST triggers AST recursion depth guard");
        }

        // 3. Deeply nested function types hit kMaxTypeRecursionDepth gracefully.
        aura::core::TypeRegistry treg;
        aura::compiler::ConstraintSystem cs(treg);
        aura::core::TypeId t_a = treg.int_type();
        aura::core::TypeId t_b = treg.int_type();
        constexpr std::size_t kDeepTypeDepth = 320U;
        for (std::size_t i = 0; i < kDeepTypeDepth; ++i) {
            t_a = treg.register_func({treg.int_type()}, t_a);
            t_b = treg.register_func({treg.int_type()}, t_b);
        }
        t_b = treg.register_func({treg.int_type()}, treg.register_func({treg.int_type()}, t_b));
        const bool u_res = cs.unify(t_a, t_b);
        const bool cu_res = cs.consistent_unify(t_a, t_b);
        CHECK(!u_res && !cu_res,
              "#6311 deeply nested function types fail gracefully without stack overflow");

        svc.quiesce_background_workers();
    }

    // ── #6312 (P2): Modular split, C++26 concepts & const_cast elimination ──
    {
        static_assert(aura::compiler::ConstraintSolver<aura::compiler::ConstraintSystem>,
                      "#6312 ConstraintSystem satisfies ConstraintSolver");
        static_assert(aura::compiler::TypeQueryRegistry<aura::core::TypeRegistry>,
                      "#6312 TypeRegistry satisfies TypeQueryRegistry");

        aura::core::TypeRegistry treg;
        aura::compiler::ConstraintSystem cs(treg);
        const auto v1 = cs.fresh_var();
        const auto v2 = cs.fresh_var();
        CHECK(cs.unify(v1, v2), "#6312 unify fresh vars v1 and v2");
        CHECK(cs.unify(v2, treg.int_type()), "#6312 unify v2 with Int");
        const auto& ccs = cs;
        CHECK(ccs.find_const(v1) == treg.int_type(),
              "#6312 find_const resolves chained union-find var to Int without const_cast");
        CHECK(ccs.find_var_const(v1) == treg.int_type(),
              "#6312 find_var_const resolves chained union-find var to Int");

        const auto before = aura::compiler::typed_audit::g_typed_mutation_audit_counters
                                .aot_hotupdate_attempts.load(std::memory_order_relaxed);
        aura::compiler::typed_audit::capture_aot_hotupdate_audit(true, 1, 2, "test-6312");
        const auto after = aura::compiler::typed_audit::g_typed_mutation_audit_counters
                               .aot_hotupdate_attempts.load(std::memory_order_relaxed);
        CHECK(after == before + 1,
              "#6312 out-of-line capture_aot_hotupdate_audit links and increments counter");
    }

    std::println("test_type_system_soundness_hardening: {}/{} passed", g_passed,
                 g_passed + g_failed);
    return g_failed == 0 ? 0 : 1;
}
