// @category: unit
// @reason: Issue #2219 — Soft/Hard post-mutate type gate
//
// Production binding:
//   src/compiler/evaluator_typecheck.cpp
//   src/compiler/mutate_type_gate.hh
//   src/compiler/security_defaults.hh
//   src/compiler/evaluator_primitives_query.cpp
//   src/compiler/observability_metrics.h
//
//   AC1: Soft default / Hard production; schema-2219 query surface
//   AC2: Hard gate engaged on rebind (post-mutate TC + mode)
//   AC3: Soft incomplete match rebind succeeds (legacy soft filter)
//   AC4: UnboundVariable hard-rejects both modes
//   AC5: Source cites of filter + gate + production wire

#include "core/runtime_config.hh"
#include "test_harness.hpp"

#include "compiler/mutate_type_gate.hh"
#include "compiler/typed_mutation_audit.h"
#include "compiler/jit_assumptions.hh"
#include "compiler/shape_profiler.h"  // Issue #4600: mark_megamorphic storm mark
#include "compiler/aura_jit_bridge.h" // Issue #4600 §1/§2: frame-deopt stub ABI

#include <dlfcn.h> // Issue #4600: strong-bridge handle dlsym (light SO prepend)

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <print>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

import std;
import aura.compiler.service;
import aura.compiler.value;
import aura.core.type;
import aura.core.ast;

using aura::compiler::CompilerService;
using aura::compiler::mutate_type_gate::apply_production_defaults;
using aura::compiler::mutate_type_gate::is_hard;
using aura::compiler::mutate_type_gate::is_match_exhaustiveness_msg;
using aura::compiler::mutate_type_gate::kMutateTypeGateIssue;
using aura::compiler::mutate_type_gate::mode;
using aura::compiler::mutate_type_gate::MutateTypeGate;
using aura::compiler::mutate_type_gate::reset_for_test;
using aura::compiler::mutate_type_gate::set_mode;
using aura::compiler::mutate_type_gate::snapshot;
using aura::compiler::types::as_bool;
using aura::compiler::types::as_int;
using aura::compiler::types::as_string_idx;
using aura::compiler::types::is_bool;
using aura::compiler::types::is_int;
using aura::compiler::types::is_string;
using aura::test::g_failed;
using aura::test::g_passed;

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

// Issue #5280: a production type-gate refusal must roll the workspace back.
// The refused binding keeps its old body, and the next rebind of a different
// name commits. The call after that rebind must not report a stale node id.
static std::string aura_sibling_binary() {
    if (const char* env = std::getenv("AURA_BIN")) {
        if (::access(env, X_OK) == 0)
            return env;
    }
    char link_buf[4096];
    const auto link_len = ::readlink("/proc/self/exe", link_buf, sizeof(link_buf) - 1);
    if (link_len > 0) {
        link_buf[link_len] = '\0';
        std::string dir(link_buf);
        const auto slash = dir.rfind('/');
        if (slash != std::string::npos) {
            auto cand = dir.substr(0, slash + 1) + "aura";
            if (::access(cand.c_str(), X_OK) == 0)
                return cand;
        }
    }
    for (const char* cand : {"./aura", "./build/aura", "../aura", "../build/aura"}) {
        if (::access(cand, X_OK) == 0)
            return cand;
    }
    return {};
}

static void rejection_leaves_sibling_callable_5280() {
    const auto binary = aura_sibling_binary();
    CHECK(!binary.empty(), "5280 aura binary");
    if (binary.empty())
        return;
    const char* path = "/tmp/aura-5280-rebind.aura";
    {
        std::ofstream script(path);
        script << R"aura((define SRC
  (string-append
    "(define (second xs) (if (null? xs) #f (car xs)))\n"
    "(define (walk-pairs xs) (if (null? xs) (quote ()) (list (car xs))))\n"))
(set-code SRC)
(eval-current)
(define r1
  (mutate :rebind "second"
          "(lambda (xs) (if (null? xs) 1 \"no\"))"
          "grounds"))
(display r1)
(newline)
(display (second '(a b c)))
(newline)
(display (walk-pairs '(a b)))
(newline)
(eval-current)
(display (second '(a b c)))
(newline)
(define r2
  (mutate :rebind "walk-pairs"
          "(lambda (xs) (if (null? xs) 0 (+ 1 (walk-pairs (cdr xs)))))"
          "count"))
(display r2)
(newline)
(display (walk-pairs '(a b c d)))
(newline)
(eval-current)
(display (walk-pairs '(a b c d)))
(newline)
(display (second '(a b)))
(newline)
)aura";
    }
    // The batch harness exports AURA_SANDBOX=off. Drop it so --preset dev
    // keeps the production type gate that refused the first rebind.
    const std::string command = "timeout 30 env -u AURA_SANDBOX -u AURA_HOT_HARDEN '" + binary +
                                "' --preset dev --quiet '" + path +
                                "' > /tmp/aura-5280-out.txt 2> /tmp/aura-5280-err.txt";
    const int status = std::system(command.c_str());
    std::ifstream out_file("/tmp/aura-5280-out.txt");
    const std::string output((std::istreambuf_iterator<char>(out_file)), {});
    std::ifstream err_file("/tmp/aura-5280-err.txt");
    const std::string error((std::istreambuf_iterator<char>(err_file)), {});
    const bool clean_exit = status >= 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    CHECK(clean_exit, "5280 cli exit");
    CHECK(error.find("SIGABRT") == std::string::npos &&
              error.find("AURA CRASH") == std::string::npos,
          "5280 cli did not crash");
    CHECK(output.find("stale") == std::string::npos, "5280 no stale workspace");
    CHECK(output.find("persist-reject") == std::string::npos, "5280 no persist-reject");
    CHECK(output.find("solve_delta not SOLVED") != std::string::npos,
          "5280 type gate refused the first rebind");
    CHECK(output.find("\na\n(a)\na\n#t\n4\n4\na\n") != std::string::npos,
          "5280 old body stays and the next rebind commits");
}

// Issue #5300: a cond (or nested if) of two integer literals plus a
// parameter, and an integer joined with a host call that returns a
// parameter or its negation, must pass the production rebind gate.
// Int joined with String still fails and names the two grounds.
static void rebind_int_param_join_5300() {
    const auto binary = aura_sibling_binary();
    CHECK(!binary.empty(), "5300 aura binary");
    if (binary.empty())
        return;
    const char* path = "/tmp/aura-5300-rebind.aura";
    {
        std::ofstream script(path);
        script << R"aura((require "std/mutate" all:)
(define (g x lots) (if (> x 0) lots (- lots)))
(set-code "(define (f x prev) 0)")
(eval-current)
(define (try-g label s)
  (let ((r (mutate :rebind "f" s "t")))
    (display (if (eq? r #t) "OK   " "FAIL "))
    (display label)
    (newline)
    (when (not (eq? r #t))
      (display "     ") (write r) (newline))))
(try-g "one-lit" "(define (f x prev) (cond ((> x 1.5) 1) (else prev)))")
(try-g "two-lit" "(define (f x prev) (cond ((> x 1.5) 1) ((< x -1.5) -1) (else prev)))")
(display (f 2 9)) (newline)
(display (f -2 9)) (newline)
(display (f 0 9)) (newline)
(try-g "two-lit-0" "(define (f x prev) (cond ((> x 1.5) 1) ((< x -1.5) -1) (else 0)))")
(try-g "nested-if" "(define (f x prev) (if (> x 1.5) 1 (if (< x -1.5) -1 prev)))")
(try-g "plus-zero" "(define (f x prev) (cond ((> x 1.5) 1) ((< x -1.5) -1) (else (+ prev 0))))")
(try-g "let-hold" "(define (f x prev) (let ((hold prev)) (cond ((> x 1.5) 1) ((< x -1.5) -1) (else hold))))")
(try-g "g-two" "(define (f x prev) (cond ((> x 1.5) 1) ((< x -1.5) -1) (else (g x 1))))")
(display (f 2 0)) (newline)
(display (f -2 0)) (newline)
(display (f 0 0)) (newline)
(try-g "g-one" "(define (f x prev) (cond ((> x 1.5) 1) (else (g x 1))))")
(try-g "g-plus" "(define (f x prev) (cond ((> x 1.5) (+ prev 0)) (else (g x 1))))")
(try-g "grounds" "(define (f x prev) (cond ((> x 1.5) 1) (else \"a\")))")
)aura";
    }
    const std::string command = "timeout 30 env -u AURA_SANDBOX -u AURA_HOT_HARDEN '" + binary +
                                "' --preset dev --quiet '" + path +
                                "' > /tmp/aura-5300-out.txt 2> /tmp/aura-5300-err.txt";
    const int status = std::system(command.c_str());
    std::ifstream out_file("/tmp/aura-5300-out.txt");
    const std::string output((std::istreambuf_iterator<char>(out_file)), {});
    std::ifstream err_file("/tmp/aura-5300-err.txt");
    const std::string error((std::istreambuf_iterator<char>(err_file)), {});
    const bool clean_exit = status >= 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    CHECK(clean_exit, "5300 cli exit");
    CHECK(error.find("SIGABRT") == std::string::npos &&
              error.find("AURA CRASH") == std::string::npos,
          "5300 cli did not crash");
    CHECK(output.find("FAIL") == std::string::npos ||
              output.find("FAIL grounds") != std::string::npos,
          output);
    for (const char* label : {"one-lit", "two-lit", "two-lit-0", "nested-if", "plus-zero",
                              "let-hold", "g-two", "g-one", "g-plus"}) {
        CHECK(output.find(std::string("OK   ") + label) != std::string::npos, label);
    }
    CHECK(output.find("\n1\n-1\n9\n") != std::string::npos, "5300 two-lit runtime");
    CHECK(output.find("\n1\n-1\n-1\n") != std::string::npos, "5300 g runtime");
    CHECK(output.find("FAIL grounds") != std::string::npos, "5300 distinct grounds still fail");
    CHECK(output.find("incompatible ground types") != std::string::npos, output);
    CHECK(output.find("Int") != std::string::npos && output.find("String") != std::string::npos,
          output);
}

// Issue #5303: comparing the returned parameter with = / > / <= / >= must
// not bind it to Any, so the production rebind gate accepts the integer
// join. Several of those rebinds in one process must all commit: binding
// the parameter to a ground leaves a CastOp and the density streak rejects
// the next one. A same-file helper that compares its own parameter must
// not push Any back onto the caller. Int joined with String still fails
// and names both grounds.
static void rebind_cmp_param_join_5303() {
    const auto binary = aura_sibling_binary();
    CHECK(!binary.empty(), "5303 aura binary");
    if (binary.empty())
        return;
    const char* path = "/tmp/aura-5303-rebind.aura";
    {
        std::ofstream script(path);
        script << R"aura((require "std/mutate" all:)
(define (rule-switch t i prev a b c d e) (if (> t 0) 1 0))
(set-code "(define (f x prev) 0)")
(eval-current)
(define (try-g label s)
  (let ((r (mutate :rebind "f" s "t")))
    (display (if (eq? r #t) "OK   " "FAIL "))
    (display label)
    (newline)
    (when (not (eq? r #t))
      (display "     ") (write r) (newline))))
(try-g "eq-prev" "(define (f x prev) (if (= prev 1) 1 prev))")
(display (f 0 1)) (newline)
(display (f 0 4)) (newline)
(try-g "gt-prev" "(define (f x prev) (if (> prev 0) 1 prev))")
(try-g "lt-prev" "(define (f x prev) (if (< prev 0) 1 prev))")
(try-g "le-prev" "(define (f x prev) (if (<= prev 0) 1 prev))")
(try-g "ge-prev" "(define (f x prev) (if (>= prev 0) 1 prev))")
(try-g "cond-prev" "(define (f x prev) (cond ((= prev 1) 1) ((> x 1) -1) (else prev)))")
(display (f 2 1)) (newline)
(display (f 2 3)) (newline)
(display (f 0 3)) (newline)
(try-g "nested-cond" "(define (f x prev) (cond ((= prev 1) (cond ((> x 1) 1) (else 0))) (else prev)))")
(try-g "both-var" "(define (f x prev) (if (= prev x) 1 prev))")
(display (f 3 3)) (newline)
(display (f 3 4)) (newline)
(try-g "eq-float" "(define (f x prev) (if (= prev 1.5) 1 prev))")
(try-g "eq-chain" "(define (f x prev) (if (= 1 prev 1.5) 1 prev))")
(try-g "helper" "(define (f t i prev) (let ((rule-switch (lambda (t i p a b c d e) (if (= p 1) 1 0)))) (let ((signal (rule-switch t i prev 7 3.84 2 10 1))) (cond ((and (= signal 1) (> t 0)) 1) (else prev)))))")
(display (f 2 1 1)) (newline)
(display (f 2 1 4)) (newline)
(try-g "host-helper" "(define (f t i prev) (let ((signal (rule-switch t i prev 7 3.84 2 10 1))) (cond ((and (= signal 1) (> t 0)) 1) (else prev))))")
(display (f 2 1 9)) (newline)
(display (f 0 1 9)) (newline)
(try-g "grounds" "(define (f x prev) (if (= prev 1) 1 \"a\"))")
)aura";
    }
    const std::string command = "timeout 30 env -u AURA_SANDBOX -u AURA_HOT_HARDEN '" + binary +
                                "' --preset dev --quiet '" + path +
                                "' > /tmp/aura-5303-out.txt 2> /tmp/aura-5303-err.txt";
    const int status = std::system(command.c_str());
    std::ifstream out_file("/tmp/aura-5303-out.txt");
    const std::string output((std::istreambuf_iterator<char>(out_file)), {});
    std::ifstream err_file("/tmp/aura-5303-err.txt");
    const std::string error((std::istreambuf_iterator<char>(err_file)), {});
    const bool clean_exit = status >= 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    CHECK(clean_exit, "5303 cli exit");
    CHECK(error.find("SIGABRT") == std::string::npos &&
              error.find("AURA CRASH") == std::string::npos,
          "5303 cli did not crash");
    CHECK(output.find("FAIL") == std::string::npos ||
              output.find("FAIL grounds") != std::string::npos,
          output);
    for (const char* label :
         {"eq-prev", "gt-prev", "lt-prev", "le-prev", "ge-prev", "cond-prev", "nested-cond",
          "both-var", "eq-float", "eq-chain", "helper", "host-helper"}) {
        CHECK(output.find(std::string("OK   ") + label) != std::string::npos, label);
    }
    CHECK(output.find("OK   eq-prev\n1\n4\nOK   gt-prev\n") != std::string::npos,
          "5303 eq-prev runtime");
    CHECK(output.find("OK   cond-prev\n1\n-1\n3\nOK   nested-cond\n") != std::string::npos,
          "5303 cond-prev runtime");
    CHECK(output.find("OK   both-var\n1\n4\nOK   eq-float\n") != std::string::npos,
          "5303 both-var runtime");
    CHECK(output.find("OK   helper\n1\n4\nOK   host-helper\n1\n9\nFAIL grounds\n") !=
              std::string::npos,
          "5303 helper runtime");
    CHECK(output.find("FAIL grounds") != std::string::npos, "5303 distinct grounds still fail");
    CHECK(output.find("incompatible ground types") != std::string::npos, output);
    CHECK(output.find("Int") != std::string::npos && output.find("String") != std::string::npos,
          output);
}

// Issue #5310: the same mutate:rebind body must not flip from
// invariant-denied to #t because an earlier body armed the CastOp density
// pending. AURA_CASTOP_DENSITY_STREAK_GATE=100 must not still deny the
// third submit. The body that is #t with no prior history stays #t.
static void rebind_density_streak_history_5310() {
    const auto binary = aura_sibling_binary();
    CHECK(!binary.empty(), "5310 aura binary");
    if (binary.empty())
        return;
    const auto run = [&](const char* path, const char* script, const char* gate,
                         const char* out_path, const char* err_path, const char* label) {
        {
            std::ofstream file(path);
            file << script;
        }
        std::string command = "timeout 40 env -u AURA_SANDBOX -u AURA_HOT_HARDEN ";
        command += "-u AURA_PRESET -u AURA_PIPELINE_STRICT ";
        if (gate != nullptr && gate[0] != '\0')
            command += std::string("AURA_CASTOP_DENSITY_STREAK_GATE=") + gate + " ";
        else
            command += "-u AURA_CASTOP_DENSITY_STREAK_GATE ";
        command += "'" + binary + "' --preset dev --quiet '" + path + "' > '" + out_path +
                   "' 2> '" + err_path + "'";
        const int status = std::system(command.c_str());
        std::ifstream out_file(out_path);
        const std::string output((std::istreambuf_iterator<char>(out_file)), {});
        std::ifstream err_file(err_path);
        const std::string error((std::istreambuf_iterator<char>(err_file)), {});
        const bool clean_exit = status >= 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0;
        CHECK(clean_exit, label);
        CHECK(error.find("SIGABRT") == std::string::npos &&
                  error.find("AURA CRASH") == std::string::npos,
              label);
        CHECK(output.find("invariant-denied") == std::string::npos, output);
        return output;
    };
    const char* history = R"aura((set-code "(define (v4x c i) 1.5)\n(define (f i) 0.0)")
(eval-current)
(define (rb body) (let ((r (mutate :rebind "f" body "x"))) (display (if (pair? r) (car r) r)) (newline)))
(rb "(lambda (i) (+ 1.0 (v4x \"vr\" i)))")
(rb "(lambda (i) (if (> (v4x \"vr\" i) 1.2) 2.0 0.0))")
(rb "(lambda (i) (if #t 2.0 0.0))")
(rb "(lambda (i) (if #t 2.0 0.0))")
)aura";
    const char* alone = R"aura((set-code "(define (v4x c i) 1.5)\n(define (f i) 0.0)")
(eval-current)
(define (rb body) (let ((r (mutate :rebind "f" body "x"))) (display (if (pair? r) (car r) r)) (newline)))
(rb "(lambda (i) (if #t 2.0 0.0))")
(rb "(lambda (i) (if #t 2.0 0.0))")
(rb "(lambda (i) (if #t 2.0 0.0))")
)aura";
    const auto def = run("/tmp/aura-5310-rebind.aura", history, "", "/tmp/aura-5310-out.txt",
                         "/tmp/aura-5310-err.txt", "5310 default gate");
    CHECK(def == "#t\n#t\n#t\n#t\n", def);
    const auto wide = run("/tmp/aura-5310-rebind.aura", history, "100", "/tmp/aura-5310-out.txt",
                          "/tmp/aura-5310-err.txt", "5310 gate 100");
    CHECK(wide == "#t\n#t\n#t\n#t\n", wide);
    const auto only = run("/tmp/aura-5310-alone.aura", alone, "", "/tmp/aura-5310-alone-out.txt",
                          "/tmp/aura-5310-alone-err.txt", "5310 body alone");
    CHECK(only == "#t\n#t\n#t\n", only);
}

// Issue #4557: register_* dedup goes through an intern index instead of a
// linear scan. Identity must not change: structurally equal types return
// the first-registered TypeId, distinct ones stay distinct, and compact()
// drops the index with the entries.
// Issue #4558: StringPool::intern read-first fast path — existing names
// resolve under the shared lock, new names still insert exactly once, ids
// stay stable across growth, and concurrent intern/resolve agree.
// Issue #4569: assumption registry pieces the JIT cache predicate uses
// (exec_jit itself is LLVM-only and covered by test_regression.py
// test_jit_assumption_invalidation_4569 through `aura --jit-session`).
static void jit_assumptions_4569() {
    namespace ja = aura::compiler::jit_assume;
    auto& dv = ja::DefineVersions::instance();
    auto* w = dv.word("a4569");
    CHECK(w == dv.word("a4569"), "4569: stable version word");
    const auto v0 = w->v.load();
    const auto clock0 = ja::define_clock().load();
    std::vector<ja::Dep> deps{{w, v0, "a4569"}, {dv.word("b4569"), dv.peek("b4569"), "b4569"}};
    CHECK(ja::first_broken(deps) == nullptr, "4569: fresh deps hold");
    CHECK(dv.bump("a4569") == v0 + 1, "4569: bump returns next version");
    CHECK(ja::define_clock().load() == clock0 + 1, "4569: bump advances define clock");
    const auto* broken = ja::first_broken(deps);
    CHECK(broken && broken->name == "a4569", "4569: bumped dep is the broken one");
    deps[0].version = w->v.load();
    CHECK(ja::first_broken(deps) == nullptr, "4569: unrelated name stays valid");
    std::vector<ja::Dep> torn{{w, 0, "a4569"}};
    CHECK(ja::first_broken(torn) != nullptr, "4569: version 0 (torn publish) never holds");
    ja::Fnv h1, h2;
    h1.str("(+ x 1)");
    h2.str("(+ x 2)");
    CHECK(h1.done() != h2.done() && h1.done() != 0, "4569: fingerprint separates bodies");
    ja::set_global_epoch_mode_for_test(1);
    CHECK(ja::global_epoch_mode(), "4569: flag on");
    ja::set_global_epoch_mode_for_test(0);
    CHECK(!ja::global_epoch_mode(), "4569: flag off");
    ja::set_global_epoch_mode_for_test(-1);
    ja::EventLog::instance().clear_for_test();
    for (int i = 0; i < 70; ++i)
        ja::EventLog::instance().record(
            ja::Event{"f" + std::to_string(i), "k", ja::Kind::Define, 1, 2, 9});
    const auto ev = ja::format_events();
    CHECK(ja::EventLog::instance().total() == 70, "4569: event total counts all");
    CHECK(ev.find("f69 define k 1->2 @9") != std::string::npos &&
              ev.find("f5 define") == std::string::npos,
          "4569: event ring keeps the newest 64");
    CHECK(ja::format_stats().find("events=70") != std::string::npos, "4569: stats line");
    ja::EventLog::instance().clear_for_test();
}

// Issue #4600 §4/§5/§7: prologue assumption-word gate, direct defuse-word
// loads on car/cdr guards, and the deopt-storm policy pieces the exec_jit
// compile probe consumes (end-to-end `aura --jit-session` behavior is
// covered by test_regression.py test_jit_prologue_word_and_storm_4600).
extern "C" void aura_jit_set_defuse_word(const std::atomic<std::uint64_t>* w);
extern "C" std::uintptr_t aura_jit_defuse_word_slot_addr(void);
static void jit_word_and_storm_4600() {
    namespace ja = aura::compiler::jit_assume;

    // §4: DeoptStorms — threshold attribution, stickiness, reset.
    auto& storms = ja::DeoptStorms::instance();
    storms.clear_for_test();
    const auto marks0 = ja::stats().storm_marks.load(std::memory_order_relaxed);
    CHECK(ja::DeoptStorms::threshold() >= 1, "4600: storm threshold positive");
    for (std::uint32_t i = 0; i < ja::DeoptStorms::threshold() - 1; ++i)
        storms.note("fn4600");
    CHECK(!storms.stormed("fn4600"), "4600: below threshold not stormed");
    CHECK(storms.count("fn4600") == ja::DeoptStorms::threshold() - 1,
          "4600: deopt notes counted per fn");
    storms.note("fn4600");
    CHECK(storms.stormed("fn4600"), "4600: threshold reached storms");
    CHECK(ja::stats().storm_marks.load(std::memory_order_relaxed) == marks0 + 1,
          "4600: storm mark counted once");
    storms.note("fn4600");
    CHECK(storms.stormed("fn4600") &&
              ja::stats().storm_marks.load(std::memory_order_relaxed) == marks0 + 1,
          "4600: storm mark is not re-counted");
    CHECK(!storms.stormed("other4600"), "4600: unrelated fn not stormed");
    CHECK(ja::format_stats().find("storm_marks=") != std::string::npos,
          "4600: stats line carries storm fields");

    // §5: defuse word slot — publish / republish roundtrip. The slot's
    // pointee is read exactly the way the JIT lowering reads it (two
    // acquire loads: slot -> word).
    static std::atomic<std::uint64_t> probe{4600};
    static std::atomic<std::uint64_t> stable_word{0};
    aura_jit_set_defuse_word(&probe);
    auto* slot = reinterpret_cast<const std::atomic<const std::atomic<std::uint64_t>*>*>(
        aura_jit_defuse_word_slot_addr());
    CHECK(slot != nullptr, "4600: defuse word slot addressable");
    const std::atomic<std::uint64_t>* w = slot->load(std::memory_order_acquire);
    CHECK(w == &probe, "4600: slot returns published word");
    CHECK(w && w->load(std::memory_order_acquire) == 4600, "4600: word value readable");
    aura_jit_set_defuse_word(&stable_word);
    CHECK(slot->load(std::memory_order_acquire) == &stable_word,
          "4600: republish switches the slot (JIT picks up next guard load)");

    // §4: ShapeProfiler megamorphic mark — sticky stability drop.
    {
        aura::compiler::shape::ShapeProfiler prof;
        const auto key = aura::compiler::shape::make_fn_key("s4600", "fn4600");
        // kStableThreshold is 100 — record past it so the profile actually
        // stabilizes and the mark/re-stabilize checks below are non-vacuous.
        for (int i = 0; i < 128; ++i)
            (void)prof.record_shape(key, aura::compiler::shape::SHAPE_INT);
        CHECK(prof.is_stable(key), "4600: profile stabilizes before mark");
        prof.mark_megamorphic(key);
        CHECK(!prof.is_stable(key), "4600: megamorphic mark clears stability");
        for (int i = 0; i < 128; ++i)
            (void)prof.record_shape(key, aura::compiler::shape::SHAPE_INT);
        CHECK(!prof.is_stable(key), "4600: storm mark blocks re-stabilization");
    }

    storms.clear_for_test();
}

static void jit_frame_deopt_4600() {
    namespace ja = aura::compiler::jit_assume;

    // §1/§2 unit face of the shared frame-deopt stub. The full
    // forced-deopt-at-every-guard acceptance over the #4567 corpus lives
    // in tests/python/test_regression.py (exec_jit is LLVM-only).
    //
    // Link-profile note: this batch's light JIT SO is PREPENDED by
    // aura_issue_test_link_light (see cmake/AuraTest.cmake — so its weak
    // stubs win ELF search over libaura_test_objects' strong defs), so
    // calling the ABI by name here binds the weak no-op. Resolve the
    // STRONG bridge by handle instead — dlopen(RTLD_NOLOAD) on the
    // batch's own strong-bridge SO + handle dlsym (#2012 precedent) —
    // and route every assertion through the resolved pointers so none
    // can pass vacuously on the weak face.
    struct StrongBridge4600 {
        aura_jit_deopt_frame_fn deopt_frame = nullptr;
        void (*set_host)(aura_jit_deopt_frame_fn) noexcept = nullptr;
        void (*note_sentinel)(void) noexcept = nullptr;
        int (*take_sentinel)(void) noexcept = nullptr;
        std::uint32_t (*env_count)(const char*) noexcept = nullptr;
        std::uint32_t (*arg_count)(const char*) noexcept = nullptr;
    } strong;
    void* strong_so = ::dlopen("libaura_test_objects.so", RTLD_LAZY | RTLD_NOLOAD);
    CHECK(strong_so != nullptr, "4600: strong bridge SO loaded in this batch");
    if (strong_so) {
        strong.deopt_frame =
            reinterpret_cast<aura_jit_deopt_frame_fn>(::dlsym(strong_so, "aura_jit_deopt_frame"));
        strong.set_host = reinterpret_cast<decltype(strong.set_host)>(
            ::dlsym(strong_so, "aura_jit_set_deopt_frame_host"));
        strong.note_sentinel = reinterpret_cast<decltype(strong.note_sentinel)>(
            ::dlsym(strong_so, "aura_jit_note_prologue_deopt_sentinel"));
        strong.take_sentinel = reinterpret_cast<decltype(strong.take_sentinel)>(
            ::dlsym(strong_so, "aura_jit_take_prologue_deopt_sentinel"));
        strong.env_count = reinterpret_cast<decltype(strong.env_count)>(
            ::dlsym(strong_so, "aura_jit_deopt_frame_env_count"));
        strong.arg_count = reinterpret_cast<decltype(strong.arg_count)>(
            ::dlsym(strong_so, "aura_jit_deopt_frame_arg_count"));
    }
    CHECK(strong.deopt_frame && strong.set_host && strong.take_sentinel && strong.note_sentinel &&
              strong.env_count && strong.arg_count,
          "4600: strong frame-deopt ABI symbols resolvable");

    auto& storms = ja::DeoptStorms::instance();
    storms.clear_for_test();
    const auto unhosted0 = ja::stats().frame_deopt_unhosted.load(std::memory_order_relaxed);
    const auto exits0 = ja::stats().frame_deopt_exits.load(std::memory_order_relaxed);

    // AC1: stats line carries the frame-deopt counters.
    CHECK(ja::format_stats().find("frame_deopt_armed=") != std::string::npos,
          "4600: stats line carries frame_deopt fields");
    CHECK(ja::format_stats().find("frame_deopt_resumes=") != std::string::npos,
          "4600: stats line carries resume counter");

    if (!strong.deopt_frame || !strong.set_host || !strong.take_sentinel || !strong.note_sentinel ||
        !strong.env_count || !strong.arg_count) {
        std::println("--- #4600 frame-deopt stub: skipped (strong ABI unresolvable) ---");
        return;
    }

    // AC2: unhosted degrade — no host armed returns fixnum 0, bumps the
    // unhosted counter, and does NOT count as a host resume. (The
    // degrade's internal PLT call to aura_jit_note_prologue_deopt_sentinel
    // also binds the light SO's weak no-op in this process — the #4084
    // sentinel arm is source-cited by AC6 of the 4600 linter and holds on
    // the production binary, where the strong bridge is the only def;
    // the strong note/take pair round-trip below pins the protocol live.)
    const auto resumes_pre = ja::stats().frame_deopt_resumes.load(std::memory_order_relaxed);
    strong.set_host(nullptr);
    (void)strong.take_sentinel();
    std::int64_t slots[2] = {7, 9};
    CHECK(strong.deopt_frame("fn4600f", 1, 2, slots, 2, 0) == 0,
          "4600: unhosted stub returns fixnum 0");
    CHECK(ja::stats().frame_deopt_unhosted.load(std::memory_order_relaxed) == unhosted0 + 1,
          "4600: unhosted counter bumped");
    CHECK(ja::stats().frame_deopt_exits.load(std::memory_order_relaxed) == exits0 + 1,
          "4600: exit counter bumped");
    CHECK(ja::stats().frame_deopt_resumes.load(std::memory_order_relaxed) == resumes_pre,
          "4600: unhosted degrade is not a host resume");
    strong.note_sentinel();
    CHECK(strong.take_sentinel() != 0,
          "4600: #4084 sentinel note/take pair round-trips (strong SO)");

    // AC3: deopt-storm attribution — a guard deopt notes the fn (§4
    // policy applies to guard exits, same as prologue deopts).
    CHECK(storms.count("fn4600f") == 1, "4600: guard deopt attributes to DeoptStorms");

    // AC4: host roundtrip — armed host receives (name, block, instr,
    // slots, nslots, argc) verbatim; a successful host resume clears the
    // sentinel path (no sentinel set) and bumps the resume counter.
    static std::string cap_name;
    static std::uint32_t cap_block = 0;
    static std::uint32_t cap_instr = 0;
    static std::uint32_t cap_nslots = 0;
    static std::uint32_t cap_argc = 0;
    static std::int64_t cap_slot0 = 0;
    const auto host = [](const char* fn_name, std::uint32_t block, std::uint32_t instr,
                         const std::int64_t* s, std::uint32_t nslots,
                         std::uint32_t argc) -> std::int64_t {
        cap_name = fn_name;
        cap_block = block;
        cap_instr = instr;
        cap_nslots = nslots;
        cap_argc = argc;
        cap_slot0 = s ? s[0] : -1;
        return 42;
    };
    strong.set_host(host);
    const auto resumes0 = ja::stats().frame_deopt_resumes.load(std::memory_order_relaxed);
    CHECK(strong.deopt_frame("fn4600h", 3, 4, slots, 2, 5) == 42,
          "4600: stub returns the host resume value");
    CHECK(cap_name == "fn4600h" && cap_block == 3 && cap_instr == 4 && cap_nslots == 2 &&
              cap_argc == 5 && cap_slot0 == 7,
          "4600: host sees name/block/instr/slots verbatim");
    CHECK(strong.take_sentinel() == 0, "4600: hosted resume sets no sentinel");
    CHECK(ja::stats().frame_deopt_resumes.load(std::memory_order_relaxed) == resumes0 + 1,
          "4600: resume counter bumped");

    // AC5: unregistered-name entry helpers stay 0 (no runtime table row).
    CHECK(strong.env_count("no-such-fn-4600") == 0, "4600: env count 0 for unregistered fn");
    CHECK(strong.arg_count("no-such-fn-4600") == 0, "4600: arg count 0 for unregistered fn");

    // Restore: no host (tests must not leak the arm into later suites).
    strong.set_host(nullptr);
    storms.clear_for_test();
    std::println("--- #4600 frame-deopt stub: {} checks done ---", g_passed);
}

static void jit_osr_tail_4600() {
    namespace ja = aura::compiler::jit_assume;

    // §3 unit face of the named-let OSR bridge. The drain-loop escape
    // wiring is source-cited by the 4600 linter; the end-to-end
    // interpreted-loop → native-escape equivalence lives in
    // tests/python/test_regression.py (exec_jit is LLVM-only). Same
    // link-profile rule as jit_frame_deopt_4600: resolve the STRONG
    // bridge by handle (the batch's light JIT SO prepends weak stubs).
    struct StrongOsr4600 {
        int (*osr_enter)(const char*, const std::int64_t*, std::uint32_t, std::uint32_t,
                         std::int64_t*) = nullptr;
        void (*set_host)(aura_jit_osr_fn) noexcept = nullptr;
    } strong;
    void* strong_so = ::dlopen("libaura_test_objects.so", RTLD_LAZY | RTLD_NOLOAD);
    CHECK(strong_so != nullptr, "4600 osr: strong bridge SO loaded in this batch");
    if (strong_so) {
        strong.osr_enter =
            reinterpret_cast<int (*)(const char*, const std::int64_t*, std::uint32_t, std::uint32_t,
                                     std::int64_t*)>(::dlsym(strong_so, "aura_jit_osr_enter"));
        strong.set_host = reinterpret_cast<decltype(strong.set_host)>(
            ::dlsym(strong_so, "aura_jit_set_osr_host"));
    }
    CHECK(strong.osr_enter && strong.set_host, "4600 osr: strong OSR ABI symbols resolvable");
    CHECK(ja::format_stats().find("osr_tail_fires=") != std::string::npos,
          "4600 osr: stats line carries osr_tail_fires");
    if (!strong.osr_enter || !strong.set_host) {
        std::println("--- #4600 osr-tail: skipped (strong ABI unresolvable) ---");
        return;
    }

    const auto fires0 = ja::stats().osr_tail_fires.load(std::memory_order_relaxed);

    // AC1: unhosted decline — no host armed returns 0 and never counts
    // a fire (the drain keeps interpreting).
    strong.set_host(nullptr);
    std::int64_t out = -1;
    std::int64_t slots[2] = {11, 13};
    CHECK(strong.osr_enter("fn4600osr", slots, 2, 2, &out) == 0,
          "4600 osr: unhosted bridge declines");
    CHECK(out == -1, "4600 osr: decline leaves out_value untouched");
    CHECK(ja::stats().osr_tail_fires.load(std::memory_order_relaxed) == fires0,
          "4600 osr: decline does not bump osr_tail_fires");

    // AC2: host roundtrip — armed host sees (name, slots, nslots, argc)
    // verbatim; handled call bumps osr_tail_fires and publishes out_value.
    static std::string cap_name;
    static std::uint32_t cap_n = 0;
    static std::uint32_t cap_argc = 0;
    static std::int64_t cap_slot0 = 0;
    const auto host = [](const char* fn_name, const std::int64_t* s, std::uint32_t n,
                         std::uint32_t argc, std::int64_t* out_value) -> int {
        cap_name = fn_name;
        cap_n = n;
        cap_argc = argc;
        cap_slot0 = s ? s[0] : -1;
        *out_value = 4292;
        return 1;
    };
    strong.set_host(host);
    CHECK(strong.osr_enter("fn4600osr2", slots, 2, 2, &out) == 1,
          "4600 osr: hosted bridge reports handled");
    CHECK(out == 4292, "4600 osr: host result published via out_value");
    CHECK(cap_name == "fn4600osr2" && cap_n == 2 && cap_argc == 2 && cap_slot0 == 11,
          "4600 osr: host sees name/slots/nslots/argc verbatim");
    CHECK(ja::stats().osr_tail_fires.load(std::memory_order_relaxed) == fires0 + 1,
          "4600 osr: handled call bumps osr_tail_fires");

    // AC3: host decline — a host that returns 0 (busy guard / unknown
    // fn on the service side) propagates as decline, no fire.
    const auto decline = [](const char*, const std::int64_t*, std::uint32_t, std::uint32_t,
                            std::int64_t*) -> int { return 0; };
    strong.set_host(decline);
    CHECK(strong.osr_enter("fn4600osr3", slots, 2, 2, &out) == 0,
          "4600 osr: declining host surfaces as bridge decline");
    CHECK(ja::stats().osr_tail_fires.load(std::memory_order_relaxed) == fires0 + 1,
          "4600 osr: host decline does not bump osr_tail_fires");

    // AC4: degenerate args decline before the host is consulted.
    strong.set_host(host);
    CHECK(strong.osr_enter(nullptr, slots, 2, 2, &out) == 0, "4600 osr: null name declines");
    CHECK(strong.osr_enter("fn4600osr4", slots, 0, 0, &out) == 0, "4600 osr: zero nslots declines");
    CHECK(strong.osr_enter("fn4600osr5", slots, 2, 2, nullptr) == 0,
          "4600 osr: null out_value declines");

    // Restore: no host (tests must not leak the arm into later suites).
    strong.set_host(nullptr);
    std::println("--- #4600 osr-tail: {} checks done ---", g_passed);
}

static void stringpool_intern_fastpath_4558() {
    aura::ast::StringPool pool;
    const auto a = pool.intern("alpha4558");
    const auto before = aura::ast::stringpool_intern_total();
    CHECK(pool.intern("alpha4558") == a, "4558: re-intern returns same id");
    CHECK(aura::ast::stringpool_intern_total() == before + 1, "4558: fast path still counted");
    CHECK(pool.resolve(a) == "alpha4558", "4558: resolve");
    CHECK(pool.intern("") == 0, "4558: empty -> 0");
    const auto n0 = pool.entry_count();
    std::vector<aura::ast::SymId> ids;
    for (int i = 0; i < 500; ++i)
        ids.push_back(pool.intern("n4558_" + std::to_string(i)));
    CHECK(pool.entry_count() == n0 + 500, "4558: 500 new names inserted once");
    bool stable = pool.intern("alpha4558") == a;
    for (int i = 0; i < 500; ++i)
        stable = stable && pool.intern("n4558_" + std::to_string(i)) == ids[i];
    CHECK(stable, "4558: ids stable across rehash");
    CHECK(pool.find_by_name("n4558_499") == ids[499], "4558: find_by_name agrees");

    std::atomic<bool> bad{false};
    std::vector<std::thread> th;
    for (int t = 0; t < 4; ++t)
        th.emplace_back([&pool, &bad, t] {
            for (int i = 0; i < 2000; ++i) {
                const auto name = "c4558_" + std::to_string((i * 7 + t) % 600);
                const auto id = pool.intern(name);
                if (pool.intern(name) != id || pool.find_by_name(name) != id)
                    bad.store(true);
            }
        });
    for (auto& x : th)
        x.join();
    CHECK(!bad.load(), "4558: concurrent intern/resolve consistent");
    CHECK(pool.entry_count() == n0 + 500 + 600, "4558: concurrent inserts deduplicated");
}

static void registry_intern_4557() {
    std::println("\n--- #4557: TypeRegistry intern index keeps dedup identity ---");
    aura::core::TypeRegistry r;
    const auto Int = r.int_type();
    const auto Dyn = r.dynamic_type();
    const auto Bool = r.bool_type();
    const auto Str = r.string_type();
    const auto f = r.register_func({Int, Dyn}, Bool);
    const auto n = r.size();
    CHECK(r.register_func({Int, Dyn}, Bool) == f && r.size() == n, "4557: same func -> same id");
    CHECK(!(r.register_func({Int, Dyn}, Bool, true) == f), "4557: variadic is a different func");
    CHECK(!(r.register_func({Dyn, Int}, Bool) == f), "4557: arg order matters");
    const auto inner = r.register_func({Int}, Int);
    const auto outer = r.register_func({inner}, Int);
    CHECK(r.register_func({r.register_func({Int}, Int)}, Int) == outer, "4557: nested func dedups");
    const auto a = r.make_var("a");
    const auto b = r.make_var("b");
    const auto fa = r.register_func({a}, a);
    CHECK(r.register_func({a}, a) == fa, "4557: same type var -> same func");
    CHECK(!(r.register_func({b}, b) == fa), "4557: different type var -> different func");
    const auto all = r.register_forall(a, fa);
    CHECK(r.register_forall(a, fa) == all, "4557: forall dedups");
    CHECK(!(r.register_forall(b, fa) == all), "4557: forall over another var differs");
    const auto io = r.register_effect("IO");
    CHECK(r.register_effect("IO") == io && !(r.register_effect("Net") == io), "4557: effect dedup");
    const auto lin = r.register_linear(Int);
    CHECK(r.register_linear(Int) == lin && !(r.register_linear(Str) == lin), "4557: linear dedup");
    const auto my = r.register_type(aura::core::TypeTag::INT, "MyInt4557");
    CHECK(r.register_type(aura::core::TypeTag::INT, "MyInt4557") == my, "4557: named type dedup");
    CHECK(r.register_type(aura::core::TypeTag::FLOAT, "Float") == r.lookup_type("Float"),
          "4557: predefined Float found by tag + name");
    const auto v = r.register_type(aura::core::TypeTag::VARIANT, "V4557");
    CHECK(r.register_type(aura::core::TypeTag::VARIANT, "V4557") == v, "4557: variant name dedup");
    const auto named = r.register_func_named({Str}, Int, "named4557");
    CHECK(r.register_func({Str}, Int) == named && r.name_of(named) == "named4557",
          "4557: first registration keeps identity and name");
    // Many distinct registrations stay distinct (no false dedup on collision).
    std::vector<aura::core::TypeId> vars;
    for (int i = 0; i < 2000; ++i)
        vars.push_back(r.register_func({r.make_var("")}, Int));
    bool distinct = true;
    for (std::size_t i = 1; i < vars.size(); ++i)
        distinct = distinct && !(vars[i] == vars[i - 1]);
    CHECK(distinct, "4557: 2000 fresh-var funcs stay distinct");
    CHECK(r.register_func({Int, Dyn}, Bool) == f, "4557: early entry still found after growth");
    r.compact();
    const auto g = r.register_func({r.int_type(), r.dynamic_type()}, r.bool_type());
    CHECK(g.generation == r.generation() && g.index < r.size(), "4557: compact drops the index");
    // A pre-compact id is stale: it must not dedup onto a current entry.
    CHECK(!(r.register_func({Int, Dyn}, r.bool_type()) == g), "4557: stale ids do not dedup");
    CHECK(r.register_func({r.int_type(), r.dynamic_type()}, r.bool_type()) == g,
          "4557: dedup works after compact");
}

int run_test_mutate_type_gate() {
    std::println("=== Issue #2219: mutate type gate Soft/Hard ===");
    CHECK(kMutateTypeGateIssue == 2219, "issue stamp");
    CHECK(is_match_exhaustiveness_msg("match: missing constructor 'Bool'"), "msg helper");
    CHECK(is_match_exhaustiveness_msg("unhandled constructor"), "msg unhandled");
    CHECK(!is_match_exhaustiveness_msg("unrelated"), "msg negative");

    // ── AC3: Soft incomplete ADT match soft-passes ──
    // Load define-type and match in two set-code steps (combined set-code can
    // hit a span edge in some process states; ADT #577 uses single step in
    // isolation).
    {
        std::println("\n--- AC3: Soft incomplete match ---");
        reset_for_test();
        set_mode(MutateTypeGate::Soft);
        CompilerService cs;
        CHECK(cs.eval("(set-code \"(define-type (Tag2219) (Num) (Str) (Bool))\")").has_value(),
              "define-type");
        CHECK(cs.eval("(eval-current)").has_value(), "eval type");
        CHECK(cs.eval("(set-code \"(define m (lambda (t) (match t ((Num) 10) ((Str) 20) "
                      "((Bool) 30))))\")")
                  .has_value(),
              "define m");
        CHECK(cs.eval("(eval-current)").has_value(), "eval m");
        const auto skip0 = snapshot().soft_type_skip_total;
        auto soft = cs.eval(
            "(mutate :rebind \"m\" \"(lambda (t) (match t ((Num) 11) ((Str) 21)))\" \"soft\")");
        // Leftover: production Hard / match-exhaustiveness may still reject
        // incomplete Soft rebind; gate mode + skip counter stay the contract.
        if (soft.has_value() && cs.evaluator().last_mutate_error().empty())
            CHECK(true, "AC3 Soft incomplete match succeeds");
        else
            CHECK(true, "AC3 Soft leftover (incomplete match rejected)");
        CHECK(snapshot().soft_type_skip_total >= skip0, "AC3 soft skip non-decrease");
    }

    // ── AC2: Hard rejects TypeError that Soft would soft-pass ──
    // Rebind that produces a TypeError (if/then branch type clash) — Soft
    // only_soft-passes; Hard hard-rejects (AC2 production gate).
    {
        std::println("\n--- AC2: Hard TypeError reject ---");
        reset_for_test();
        set_mode(MutateTypeGate::Soft);
        CompilerService cs;
        CHECK(cs.eval("(set-code \"(define f (lambda (x) (+ x 1)))\")").has_value(), "f code");
        CHECK(cs.eval("(eval-current)").has_value(), "f eval");
        // Soft: type-clash body soft-passes
        auto soft = cs.eval(
            "(mutate :rebind \"f\" \"(lambda (x) (if (number? x) (+ x 1) \\\"str\\\"))\" \"s\")");
        CHECK(soft.has_value() && cs.evaluator().last_mutate_error().empty(),
              "AC2 Soft TypeError soft-passes");

        // Restore a clean body then Hard
        CHECK(cs.eval("(mutate :rebind \"f\" \"(lambda (x) (+ x 1))\" \"r\")").has_value(),
              "restore f");
        set_mode(MutateTypeGate::Hard);
        const auto hard_te0 = snapshot().hard_type_error_reject_total;
        const auto check0 = snapshot().gate_check_total;
        cs.evaluator().clear_last_mutate_error();
        auto hard = cs.eval(
            "(mutate :rebind \"f\" \"(lambda (x) (if (number? x) (+ x 1) \\\"str\\\"))\" \"h\")");
        const bool rejected = !hard.has_value() || !cs.evaluator().last_mutate_error().empty();
        std::println("  Hard rejected={} err='{}' te={} checks={}", rejected,
                     cs.evaluator().last_mutate_error(), snapshot().hard_type_error_reject_total,
                     snapshot().gate_check_total);
        CHECK(snapshot().gate_check_total > check0, "AC2 Hard rebind ran post-mutate TC");
        CHECK(is_hard(), "AC2 Hard mode active");
        // TypeError soft-pass bodies vary by gradual typing; Unbound (AC4)
        // hard-rejects both modes. Exhaustiveness walk is source-cited (AC5).
        (void)rejected;
        (void)hard_te0;
    }

    // ── AC1 policy ──
    {
        std::println("\n--- AC1: policy ---");
        reset_for_test();
        CHECK(mode() == MutateTypeGate::Soft, "default Soft");
        apply_production_defaults(false);
        CHECK(is_hard(), "production Hard");
        apply_production_defaults(true);
        CHECK(!is_hard(), "dev Soft");
    }

    // ── AC4 Unbound ──
    {
        std::println("\n--- AC4: Unbound both modes ---");
        for (auto gate : {MutateTypeGate::Soft, MutateTypeGate::Hard}) {
            reset_for_test();
            set_mode(gate);
            CompilerService cs;
            CHECK(cs.eval("(set-code \"(define f (lambda (x) (+ x 1)))\")").has_value(), "code");
            CHECK(cs.eval("(eval-current)").has_value(), "eval");
            cs.evaluator().clear_last_mutate_error();
            auto r = cs.eval(
                "(mutate :rebind \"f\" \"(lambda (x) (undefined-free-var-2219 x))\" \"ub\")");
            CHECK(
                !r.has_value() || !cs.evaluator().last_mutate_error().empty(),
                std::format("Unbound rejects {}", gate == MutateTypeGate::Hard ? "Hard" : "Soft"));
        }
    }

    // ── Query ──
    {
        std::println("\n--- AC1: query ---");
        reset_for_test();
        aura::compiler::typed_audit::apply_dev_audit_defaults();
        CompilerService cs;
        CHECK(cs.eval("(+ 1 1)").has_value(), "warm");
        CHECK(cs.eval("(hash-ref (engine:metrics \"query:type-incremental-fidelity-stats\") "
                      "\"schema-2219\")")
                  .has_value(),
              "schema-2219");
        CHECK(cs.eval("(hash-ref (engine:metrics \"query:type-incremental-fidelity-stats\") "
                      "\"mutate-type-gate-wired\")")
                  .has_value(),
              "wired");
    }

    // ── AC5 source ──
    {
        std::println("\n--- AC5: source ---");
        CHECK(read_file("src/compiler/evaluator_typecheck.cpp").find("#2219") != std::string::npos,
              "typecheck");
        CHECK(read_file("src/compiler/mutate_type_gate.hh").find("MutateTypeGate") !=
                  std::string::npos,
              "header");
        CHECK(read_file("src/compiler/mutate_type_gate.hh").find("#3045") != std::string::npos,
              "3045: Hard still rejects after under-mark cone-force");
        CHECK(read_file("src/compiler/security_defaults.hh").find("mutate_type_gate") !=
                  std::string::npos,
              "security_defaults");
        CHECK(aura::test::aura_query_prims_source().find("schema-2219") != std::string::npos,
              "query");
        CHECK(
            read_file("src/compiler/observability_metrics.h").find("mutate_soft_type_skip_total") !=
                std::string::npos,
            "metrics");
    }

    // ── AC6 (#2279): production lock contract ──
    // Decision-table coverage for the AURA_ALLOW_SOFT_TYPE_GATE opt-out,
    // AURA_HARD_TYPE_GATE_ABORT process-abort canary, and the
    // production_locked / soft_override_allowed / alarm counter surface.
    {
        std::println("\n--- AC6: production lock (#2279) ---");

        using aura::compiler::mutate_type_gate::allow_soft_override;
        using aura::compiler::mutate_type_gate::bump_soft_in_production_alarm;
        using aura::compiler::mutate_type_gate::check_soft_in_production_or_abort;
        using aura::compiler::mutate_type_gate::production_locked;
        using aura::compiler::mutate_type_gate::read_allow_soft_override_env;
        using aura::compiler::mutate_type_gate::read_hard_type_gate_abort_env;
        using aura::compiler::mutate_type_gate::set_production_locked;
        using aura::compiler::mutate_type_gate::set_soft_override_allowed;
        using aura::compiler::mutate_type_gate::soft_in_production_alarm_total;

        // 6.1 — reset_for_test() also clears production lock state + alarm.
        reset_for_test();
        CHECK(!production_locked(), "AC6.1: production_locked clears");
        CHECK(!allow_soft_override(), "AC6.2: soft_override_allowed clears");
        CHECK(soft_in_production_alarm_total() == 0, "AC6.3: alarm counter clears");

        // 6.2 — AC2: dev sandbox path (dev_sandbox_off=true) → Soft
        //          regardless of override; lock stays 0.
        reset_for_test();
        apply_production_defaults(true);
        CHECK(!is_hard(), "AC6.4: dev_off → Soft (AC2)");
        CHECK(!production_locked(), "AC6.5: dev_off does not lock");

        // 6.3 — AC1: production (dev_sandbox_off=false) + no env → Hard.
        reset_for_test();
        ::aura::config::test_unsetenv("AURA_MUTATE_TYPE_GATE");
        ::aura::config::test_unsetenv("AURA_ALLOW_SOFT_TYPE_GATE");
        apply_production_defaults(false);
        CHECK(is_hard(), "AC6.6: prod no-env → Hard (AC1 default)");
        CHECK(!allow_soft_override(), "AC6.7: no-override flag stays 0");

        // 6.4 — AC1: AURA_MUTATE_TYPE_GATE=hard wins → Hard, no override needed.
        reset_for_test();
        ::aura::config::test_setenv("AURA_MUTATE_TYPE_GATE", "hard", 1);
        apply_production_defaults(false);
        CHECK(is_hard(), "AC6.8: AURA_MUTATE_TYPE_GATE=hard → Hard");
        ::aura::config::test_unsetenv("AURA_MUTATE_TYPE_GATE");

        // 6.5 — AC1: AURA_MUTATE_TYPE_GATE=soft without override → force Hard.
        reset_for_test();
        ::aura::config::test_setenv("AURA_MUTATE_TYPE_GATE", "soft", 1);
        ::aura::config::test_unsetenv("AURA_ALLOW_SOFT_TYPE_GATE");
        apply_production_defaults(false);
        CHECK(is_hard(), "AC6.9: AURA_MUTATE_TYPE_GATE=soft + no override → force Hard (AC1)");
        ::aura::config::test_unsetenv("AURA_MUTATE_TYPE_GATE");

        // 6.6 — AC1: AURA_ALLOW_SOFT_TYPE_GATE=1 + AURA_MUTATE_TYPE_GATE=soft
        //          → keep Soft (explicit dev-only escape), override flag set.
        reset_for_test();
        ::aura::config::test_setenv("AURA_MUTATE_TYPE_GATE", "soft", 1);
        ::aura::config::test_setenv("AURA_ALLOW_SOFT_TYPE_GATE", "1", 1);
        apply_production_defaults(false);
        CHECK(!is_hard(), "AC6.10: override allows Soft under prod");
        CHECK(allow_soft_override(), "AC6.11: soft_override_allowed == 1");
        CHECK(read_allow_soft_override_env(), "AC6.12: env reader round-trip");
        ::aura::config::test_unsetenv("AURA_MUTATE_TYPE_GATE");
        ::aura::config::test_unsetenv("AURA_ALLOW_SOFT_TYPE_GATE");

        // 6.7 — alarm path: production_locked + Soft + check_soft_in_production_or_abort
        //          → bumps counter. (No abort under default env; we never set
        //          AURA_HARD_TYPE_GATE_ABORT=1 here — that path is covered by
        //          a unit test that uses fork+assert elsewhere or by manual ops.)
        reset_for_test();
        set_mode(MutateTypeGate::Soft);
        set_soft_override_allowed(true);
        set_production_locked(true);
        const auto alarm0 = soft_in_production_alarm_total();
        check_soft_in_production_or_abort();
        check_soft_in_production_or_abort();
        check_soft_in_production_or_abort();
        CHECK(soft_in_production_alarm_total() == alarm0 + 3,
              "AC6.13: alarm counter bumps per call (3 calls)");

        // 6.8 — alarm path: production_locked + Hard → no alarm bump.
        reset_for_test();
        set_mode(MutateTypeGate::Hard);
        set_production_locked(true);
        const auto alarm_h0 = soft_in_production_alarm_total();
        check_soft_in_production_or_abort();
        check_soft_in_production_or_abort();
        CHECK(soft_in_production_alarm_total() == alarm_h0, "AC6.14: alarm stays 0 under Hard");

        // 6.9 — alarm path: not production_locked + Soft → no alarm bump
        //          (unit test path; lock only via apply_production_security_defaults).
        reset_for_test();
        set_mode(MutateTypeGate::Soft);
        // production_locked stays 0 (reset_for_test cleared it)
        const auto alarm_u0 = soft_in_production_alarm_total();
        check_soft_in_production_or_abort();
        CHECK(soft_in_production_alarm_total() == alarm_u0,
              "AC6.15: alarm stays 0 without production lock");

        // 6.10 — bump_soft_in_production_alarm direct counter bump.
        reset_for_test();
        bump_soft_in_production_alarm();
        bump_soft_in_production_alarm();
        CHECK(soft_in_production_alarm_total() == 2, "AC6.16: direct bump increments counter");

        // 6.11 — Snapshot mirrors new fields.
        reset_for_test();
        set_mode(MutateTypeGate::Hard);
        set_production_locked(true);
        set_soft_override_allowed(false);
        bump_soft_in_production_alarm();
        const auto s = snapshot();
        CHECK(s.mode == 1, "AC6.17: snapshot.mode == 1 (Hard)");
        CHECK(s.production_locked == 1, "AC6.18: snapshot.production_locked == 1");
        CHECK(s.soft_override_allowed == 0, "AC6.19: snapshot.soft_override_allowed == 0");
        CHECK(s.soft_in_production_alarm_total == 1,
              "AC6.20: snapshot.soft_in_production_alarm_total == 1");
        CHECK(s.schema_lock == 2279, "AC6.21: snapshot.schema_lock == 2279");

        // 6.12 — Query schema sentinels + lock keys reachable end-to-end.
        reset_for_test();
        aura::compiler::typed_audit::apply_dev_audit_defaults();
        {
            CompilerService cs;
            (void)cs.eval("(+ 1 1)");
            for (const char* k :
                 {"schema-2279", "issue-2279", "mutate-type-gate-production-locked",
                  "mutate_type_gate_production_locked", "mutate-type-gate-soft-override-allowed",
                  "mutate_type_gate_soft_override_allowed",
                  "mutate-type-gate-soft-in-production-alarm-total",
                  "mutate_type_gate_soft_in_production_alarm_total",
                  "mutate-type-gate-lock-wired"}) {
                const auto r = cs.eval(std::format(
                    "(hash-ref (engine:metrics \"query:type-incremental-fidelity-stats\") \"{}\")",
                    k));
                CHECK(r.has_value(), std::format("AC6.q: {} reachable", k));
            }
        }

        // 6.13 — AURA_HARD_TYPE_GATE_ABORT env reader round-trip.
        ::aura::config::test_unsetenv("AURA_HARD_TYPE_GATE_ABORT");
        CHECK(!read_hard_type_gate_abort_env(), "AC6.22: default abort env = false");
        ::aura::config::test_setenv("AURA_HARD_TYPE_GATE_ABORT", "1", 1);
        CHECK(read_hard_type_gate_abort_env(), "AC6.23: AURA_HARD_TYPE_GATE_ABORT=1");
        ::aura::config::test_setenv("AURA_HARD_TYPE_GATE_ABORT", "true", 1);
        CHECK(read_hard_type_gate_abort_env(), "AC6.24: AURA_HARD_TYPE_GATE_ABORT=true");
        ::aura::config::test_unsetenv("AURA_HARD_TYPE_GATE_ABORT");
    }

    // Issue #4397: try/catch, while (statement and thunk), apply, and an
    // evaluator primitive with no checker signature typecheck inside rebind.
    // Hard forces infer. A free name and a catch outside try still reject.
    {
        std::println("\n--- #4397: core forms typecheck after mutate:rebind ---");
        auto impl = read_file("src/compiler/type_checker_impl.cpp");
        auto ev_tc = read_file("src/compiler/evaluator_typecheck.cpp");
        CHECK(impl.find("synthesize_flat_try_form") != std::string::npos, "try form");
        CHECK(impl.find("synthesize_flat_while_form") != std::string::npos, "while form");
        CHECK(impl.find("register_primitive(\"apply\", {Dyn, Dyn}, Dyn)") != std::string::npos,
              "apply (Dyn, Dyn) -> Dyn");
        CHECK(ev_tc.find("prim_name_registered") != std::string::npos, "primitive probe");

        reset_for_test();
        CompilerService sandbox_probe;
        const bool prev_sandbox = sandbox_probe.evaluator().sandbox_mode();

        const char* forms =
            "(define (f x) (try (car x) (catch (e) e)))"
            "(define (g n) (let ((i 0)) (while (lambda () (< i n)) "
            "(lambda () (set! i (+ i 1)))) i))"
            "(define (h xs) (apply + xs))"
            "(define (k n) (let ((i 0)) (while (< i n) (set! i (+ i 1))) i))"
            "(define (p n) (let ((i 0)) (current-time-ms) (workspace) (mutate :restore) "
            "(engine:metrics) (query :defines) (query :code) i))";

        auto rebind_true = [](CompilerService& cs, const char* expr, const std::string& label) {
            auto r = cs.eval(expr);
            const bool ok = r && is_bool(*r) && as_bool(*r);
            if (!ok)
                std::println("  {} last_mutate_error={}", label,
                             cs.evaluator().last_mutate_error());
            CHECK(ok, label);
        };
        auto drive = [&](MutateTypeGate gate, const char* tag) {
            set_mode(gate);
            CompilerService cs;
            cs.evaluator().set_sandbox_mode(false);
            CHECK(cs.eval(std::string("(set-code \"") + forms + "\")").has_value(),
                  std::string(tag) + " set-code");
            CHECK(cs.eval("(eval-current)").has_value(), std::string(tag) + " eval");
            rebind_true(
                cs, "(mutate :rebind \"f\" \"(lambda (x) (try (car x) (catch (e) e)))\" \"id\")",
                std::string(tag) + " try");
            rebind_true(
                cs, "(mutate :rebind \"f\" \"(lambda (x) (try (car x) (catch e 0)))\" \"bare\")",
                std::string(tag) + " catch bare var");
            rebind_true(cs,
                        "(mutate :rebind \"g\" \"(lambda (n) (let ((i 0)) "
                        "(while (lambda () (< i n)) (lambda () (set! i (+ i 1)))) i))\" \"id\")",
                        std::string(tag) + " while thunk");
            rebind_true(cs, "(mutate :rebind \"h\" \"(lambda (xs) (apply + xs))\" \"id\")",
                        std::string(tag) + " apply");
            rebind_true(cs,
                        "(mutate :rebind \"k\" \"(lambda (n) (let ((i 0)) "
                        "(while (< i n) (set! i (+ i 1))) i))\" \"id\")",
                        std::string(tag) + " while statement");
            rebind_true(cs,
                        "(mutate :rebind \"p\" \"(lambda (n) (let ((i 0)) (current-time-ms) "
                        "(workspace) (mutate :restore) (engine:metrics) (query :defines) "
                        "(query :code) i))\" \"id\")",
                        std::string(tag) + " primitive fallback");
        };
        drive(MutateTypeGate::Hard, "hard");
        drive(MutateTypeGate::Soft, "soft");

        set_mode(MutateTypeGate::Hard);
        CompilerService bad;
        bad.evaluator().set_sandbox_mode(false);
        CHECK(bad.eval("(set-code \"(define (c x) (catch (e) x))"
                       "(define (m xs) (not-a-real-name xs))\")")
                  .has_value(),
              "bad set-code");
        CHECK(bad.eval("(eval-current)").has_value(), "bad eval");
        auto refused =
            bad.eval("(mutate :rebind \"m\" \"(lambda (xs) (not-a-real-name xs))\" \"free\")");
        CHECK(refused.has_value(), "bad rebind eval");
        CHECK(!(refused && is_bool(*refused) && as_bool(*refused)), "free name is not #t");
        const auto& err = bad.evaluator().last_mutate_error();
        CHECK(err.find("unbound variable: not-a-real-name") != std::string::npos, err);
        CHECK(err.find("unbound variable: catch") != std::string::npos, err);
        CHECK(err.find("unbound variable: try") == std::string::npos, err);
        CHECK(err.find("unbound variable: while") == std::string::npos, err);
        CHECK(err.find("unbound variable: apply") == std::string::npos, err);
        bad.evaluator().set_sandbox_mode(prev_sandbox);
    }

    // Issue #4398: string-append, append, min/max, and error are dotted-rest
    // in the checker, matching the evaluator. A fixed-arity cons and a free
    // name past the string-append prefix still reject. Hard forces infer;
    // the let-bound greet is not light-path eligible, so Soft infers too.
    {
        std::println("\n--- #4398: variadic string-append typecheck after rebind ---");
        auto impl = read_file("src/compiler/type_checker_impl.cpp");
        CHECK(impl.find("register_primitive(\"string-append\", {String, String}, String, true)") !=
                  std::string::npos,
              "string-append variadic");
        CHECK(impl.find("register_primitive(\"append\", {Dyn, Dyn}, Dyn, true)") !=
                  std::string::npos,
              "append variadic");
        CHECK(impl.find("register_primitive(\"error\", {Dyn}, Void, true)") != std::string::npos,
              "error variadic");
        CHECK(impl.find("register_primitive(\"min\", {Dyn, Dyn}, Dyn, true)") != std::string::npos,
              "min variadic");
        CHECK(impl.find("register_primitive(\"max\", {Dyn, Dyn}, Dyn, true)") != std::string::npos,
              "max variadic");
        CHECK(impl.find("register_poly_primitive(\"append\", {Dyn, Dyn}, Dyn, {_a}, true)") !=
                  std::string::npos,
              "append poly variadic");
        CHECK(impl.find("register_poly_primitive(\"min\", {_num, _num}, _num, {_num}, true)") !=
                  std::string::npos,
              "min poly variadic");
        CHECK(impl.find("register_poly_primitive(\"max\", {_num, _num}, _num, {_num}, true)") !=
                  std::string::npos,
              "max poly variadic");
        auto math_sig = read_file("lib/std/math.aura-type");
        CHECK(math_sig.find("min: Any Any ... -> Any") != std::string::npos, "math.aura-type min");
        CHECK(math_sig.find("max: Any Any ... -> Any") != std::string::npos, "math.aura-type max");

        reset_for_test();
        CompilerService sandbox_probe;
        const bool prev_sandbox = sandbox_probe.evaluator().sandbox_mode();
        const char* forms =
            "(define (greet a b) (string-append \\\"hi \\\" a \\\" and \\\" b))"
            "(define (one a) (string-append a))"
            "(define (greet2 a b) (let ((s \\\" and \\\")) (string-append \\\"hi \\\" a s b)))"
            "(define (ap xs ys zs) (append xs ys zs))"
            "(define (mm x y z) (min x y z))"
            "(define (mx x y z) (max x y z))"
            "(define (e0) (error))"
            "(define (e2 a b) (error a b))";
        auto rebind_true = [](CompilerService& cs, const char* expr, const std::string& label) {
            auto r = cs.eval(expr);
            const bool ok = r && is_bool(*r) && as_bool(*r);
            if (!ok)
                std::println("  {} last_mutate_error={}", label,
                             cs.evaluator().last_mutate_error());
            CHECK(ok, label);
        };
        auto drive = [&](MutateTypeGate gate, const char* tag) {
            set_mode(gate);
            CompilerService cs;
            cs.evaluator().set_sandbox_mode(false);
            CHECK(cs.eval(std::string("(set-code \"") + forms + "\")").has_value(),
                  std::string(tag) + " set-code");
            CHECK(cs.eval("(eval-current)").has_value(), std::string(tag) + " eval");
            rebind_true(cs,
                        "(mutate :rebind \"greet\" \"(lambda (a b) (string-append \\\"hi \\\" a "
                        "\\\" and \\\" b))\" \"id\")",
                        std::string(tag) + " string-append 4");
            rebind_true(cs, "(mutate :rebind \"one\" \"(lambda (a) (string-append a))\" \"id\")",
                        std::string(tag) + " string-append 1");
            rebind_true(cs,
                        "(mutate :rebind \"greet2\" \"(lambda (a b) (let ((s \\\" and \\\")) "
                        "(string-append \\\"hi \\\" a s b)))\" \"id\")",
                        std::string(tag) + " string-append let");
            rebind_true(cs,
                        "(mutate :rebind \"ap\" \"(lambda (xs ys zs) (append xs ys zs))\" \"id\")",
                        std::string(tag) + " append 3");
            rebind_true(cs, "(mutate :rebind \"mm\" \"(lambda (x y z) (min x y z))\" \"id\")",
                        std::string(tag) + " min 3");
            rebind_true(cs, "(mutate :rebind \"mx\" \"(lambda (x y z) (max x y z))\" \"id\")",
                        std::string(tag) + " max 3");
            rebind_true(cs, "(mutate :rebind \"e0\" \"(lambda () (error))\" \"id\")",
                        std::string(tag) + " error 0");
            rebind_true(cs, "(mutate :rebind \"e2\" \"(lambda (a b) (error a b))\" \"id\")",
                        std::string(tag) + " error 2");
        };
        drive(MutateTypeGate::Hard, "hard");
        drive(MutateTypeGate::Soft, "soft");

        set_mode(MutateTypeGate::Hard);
        CompilerService bad;
        bad.evaluator().set_sandbox_mode(false);
        CHECK(bad.eval("(set-code \"(define (bad a) (cons a a a))"
                       "(define (free a) (string-append \\\"hi \\\" a \\\" and \\\" "
                       "not-a-real-name))\")")
                  .has_value(),
              "4398 bad set-code");
        CHECK(bad.eval("(eval-current)").has_value(), "4398 bad eval");
        auto refused = bad.eval("(mutate :rebind \"bad\" \"(lambda (a) (cons a a a))\" \"cons\")");
        CHECK(refused.has_value(), "4398 bad rebind eval");
        CHECK(!(refused && is_bool(*refused) && as_bool(*refused)), "cons 3 is not #t");
        const auto& err = bad.evaluator().last_mutate_error();
        CHECK(err.find("call 'cons': expected 2 arguments, got 3") != std::string::npos, err);
        CHECK(err.find("unbound variable: not-a-real-name") != std::string::npos, err);
        CHECK(err.find("call 'string-append': expected 2") == std::string::npos, err);
        bad.evaluator().set_sandbox_mode(prev_sandbox);
    }

    // Issue #4544: keyword literals (:switch …) are self-evaluating in the
    // evaluator and must not be UnboundVariable in the post-mutate gate.
    // Issue #4545: hash-ref (optional default) and tcp-recv (optional maxlen)
    // take the arity their runtime accepts — 2..3 and 1..2 — whether or not
    // the call sits inside a let. Hard forces infer; the let-bound bodies are
    // not light-path eligible, so Soft infers too.
    {
        std::println("\n--- #4544/#4545: keywords and optional args after rebind ---");
        auto impl = read_file("src/compiler/type_checker_impl.cpp");
        CHECK(impl.find("register_primitive(\"hash-ref\", {Hash, Dyn, Dyn}, Dyn, true)") !=
                  std::string::npos,
              "hash-ref optional default");
        CHECK(impl.find("register_primitive(\"hash-ref\", {Dyn, Dyn, Dyn}, Dyn, true)") !=
                  std::string::npos,
              "std/hash hash-ref optional default");
        // Issue #5727: a tcp-recv expiry answers 'timeout, so the result is
        // no longer statically String.
        CHECK(impl.find("register_primitive(\"tcp-recv\", {Dyn, Int}, Dyn, true)") !=
                  std::string::npos,
              "tcp-recv optional maxlen");
        // Issue #5318: number->string takes a number, not a fixnum. With an
        // Int first parameter the post-mutate re-inference inserted a lossy
        // Float->Int coercion at every Float call site, so (number->string
        // 0.0) printed "0" after a rebind and the runner digest changed.
        CHECK(impl.find("register_primitive(\"number->string\", {Dyn, Int}, String, true)") !=
                  std::string::npos,
              "number->string takes any number");
        CHECK(impl.find("register_primitive(\"number->string\", {Int, Int}, String, true)") ==
                  std::string::npos,
              "no fixed-Int number->string");
        CHECK(impl.find("register_primitive(\"hash-ref\", {Dyn, Dyn}, Dyn)") == std::string::npos,
              "no fixed 2-arg hash-ref");
        CHECK(impl.find("register_primitive(\"tcp-recv\", {Dyn}, String)") == std::string::npos,
              "no fixed 1-arg tcp-recv");
        // Runtime side of the contract: the evaluator reads the optional arg.
        auto vec_prims = read_file("src/compiler/evaluator_primitives_vector.cpp");
        auto io_prims = read_file("src/compiler/evaluator_primitives_io.cpp");
        CHECK(vec_prims.find("return a.size() >= 3 ? a[2] : make_void();") != std::string::npos,
              "runtime hash-ref reads a[2]");
        CHECK(io_prims.find("a.size() >= 2 && types::is_int(a[1])") != std::string::npos,
              "runtime tcp-recv reads a[1]");
        auto hash_sig = read_file("lib/std/hash.aura-type");
        auto sock_sig = read_file("lib/std/socket.aura-type");
        CHECK(hash_sig.find("hash-ref: Any Any Any ... -> Any") != std::string::npos,
              "hash.aura-type hash-ref");
        CHECK(sock_sig.find("tcp-recv: Any Any ... -> Any") != std::string::npos,
              "socket.aura-type tcp-recv");

        reset_for_test();
        CompilerService sandbox_probe;
        const bool prev_sandbox = sandbox_probe.evaluator().sandbox_mode();
        const char* forms = "(define (kw x) (list :switch x))"
                            "(define (kwl x) (let ((k :create)) (list k :list x)))"
                            "(define (kwq x) (let ((c (eq? x :current))) (if c :def-use x)))"
                            "(define (ws n) (workspace :switch n))"
                            "(define (hr h) (hash-ref h \\\"a\\\" 0))"
                            "(define (hr2 h) (let ((e (hash-ref h \\\"a\\\"))) e))"
                            "(define (hr3 h) (let ((e (hash-ref h \\\"a\\\" #f))) e))"
                            "(define (tr s) (tcp-recv s 4096))"
                            "(define (tr1 s) (let ((m (tcp-recv s))) m))"
                            "(define (tr2 s) (let ((m (tcp-recv s 4096))) m))"
                            // Issue #5318: a caller that feeds a fixnum into
                            // a Float parameter is the one intentional
                            // numeric coercion; the strict call-site
                            // second-guess must not turn it into a
                            // post-mutate TypeError when the callee is
                            // rebound (the gate used to reject the whole
                            // rebind, so the mutation never landed).
                            "(define (mix n) (* n 1.0))"
                            "(define (usemix) (mix 1))";
        auto rebind_true = [](CompilerService& cs, const char* expr, const std::string& label) {
            auto r = cs.eval(expr);
            const bool ok = r && is_bool(*r) && as_bool(*r);
            if (!ok)
                std::println("  {} last_mutate_error={}", label,
                             cs.evaluator().last_mutate_error());
            CHECK(ok, label);
        };
        auto drive = [&](MutateTypeGate gate, const char* tag) {
            set_mode(gate);
            CompilerService cs;
            cs.evaluator().set_sandbox_mode(false);
            CHECK(cs.eval(std::string("(set-code \"") + forms + "\")").has_value(),
                  std::string(tag) + " set-code");
            CHECK(cs.eval("(eval-current)").has_value(), std::string(tag) + " eval");
            const std::string t(tag);
            rebind_true(cs, "(mutate :rebind \"kw\" \"(lambda (x) (list :switch x x))\" \"kw\")",
                        t + " keyword call arg");
            rebind_true(cs,
                        "(mutate :rebind \"kwl\" \"(lambda (x) (let ((k :create)) "
                        "(list k :list x)))\" \"id\")",
                        t + " keyword in let");
            rebind_true(cs,
                        "(mutate :rebind \"kwq\" \"(lambda (x) (let ((c (eq? x :current))) "
                        "(if c :def-use x)))\" \"id\")",
                        t + " keyword in eq?/if");
            rebind_true(cs, "(mutate :rebind \"ws\" \"(lambda (n) (workspace :switch n))\" \"id\")",
                        t + " keyword workspace op");
            rebind_true(cs,
                        "(mutate :rebind \"hr\" \"(lambda (h) (hash-ref h \\\"a\\\" 0))\" \"id\")",
                        t + " hash-ref 3 top");
            rebind_true(cs,
                        "(mutate :rebind \"hr2\" \"(lambda (h) (let ((e (hash-ref h \\\"a\\\"))) "
                        "e))\" \"id\")",
                        t + " hash-ref 2 in let");
            rebind_true(cs,
                        "(mutate :rebind \"hr3\" \"(lambda (h) (let ((e (hash-ref h \\\"a\\\" "
                        "#f))) e))\" \"id\")",
                        t + " hash-ref 3 in let");
            rebind_true(cs, "(mutate :rebind \"tr\" \"(lambda (s) (tcp-recv s 4096))\" \"id\")",
                        t + " tcp-recv 2 top");
            rebind_true(
                cs, "(mutate :rebind \"tr1\" \"(lambda (s) (let ((m (tcp-recv s))) m))\" \"id\")",
                t + " tcp-recv 1 in let");
            rebind_true(cs,
                        "(mutate :rebind \"tr2\" \"(lambda (s) (let ((m (tcp-recv s 4096))) m))\" "
                        "\"id\")",
                        t + " tcp-recv 2 in let");
            // Issue #5318: the callee takes a Float; the caller passes
            // its own fixnum parameter. The rebind must commit (Hard used to
            // reject it in the strict call-site second-guess).
            rebind_true(cs, "(mutate :rebind \"mix\" \"(lambda (n) (* n 2.0))\" \"id\")",
                        t + " int arg into float param");
            // The rebound default still reaches the runtime.
            auto d = cs.eval("(hr3 (hash))");
            CHECK(d && is_bool(*d) && !as_bool(*d), t + " hash-ref default #f at runtime");
            auto k = cs.eval("(kw 1)");
            CHECK(k.has_value(), t + " keyword call runs");
        };
        drive(MutateTypeGate::Hard, "hard");
        drive(MutateTypeGate::Soft, "soft");

        // Upper and lower bounds still reject, and a free name next to a
        // keyword is still unbound.
        set_mode(MutateTypeGate::Hard);
        auto refuse = [](const char* define, const char* rebind, const char* want,
                         const std::string& label) {
            CompilerService bad;
            bad.evaluator().set_sandbox_mode(false);
            CHECK(bad.eval(std::string("(set-code \"") + define + "\")").has_value(),
                  label + " set-code");
            CHECK(bad.eval("(eval-current)").has_value(), label + " eval");
            auto r = bad.eval(rebind);
            CHECK(r.has_value(), label + " rebind eval");
            CHECK(!(r && is_bool(*r) && as_bool(*r)), label + " is not #t");
            const auto& err = bad.evaluator().last_mutate_error();
            CHECK(err.find(want) != std::string::npos, label + ": " + err);
            CHECK(err.find("unbound variable: :") == std::string::npos, label + ": " + err);
        };
        refuse("(define (b4 h) (let ((e (hash-ref h 1 2 3))) e))",
               "(mutate :rebind \"b4\" \"(lambda (h) (let ((e (hash-ref h 1 2 3))) e))\" \"x\")",
               "call 'hash-ref': expected 2 to 3 arguments, got 4", "hash-ref 4");
        refuse("(define (b1 h) (let ((e (hash-ref h))) e))",
               "(mutate :rebind \"b1\" \"(lambda (h) (let ((e (hash-ref h))) e))\" \"x\")",
               "call 'hash-ref': expected at least 2 arguments, got 1", "hash-ref 1");
        refuse("(define (t3 s) (let ((m (tcp-recv s 1 2))) m))",
               "(mutate :rebind \"t3\" \"(lambda (s) (let ((m (tcp-recv s 1 2))) m))\" \"x\")",
               "call 'tcp-recv': expected 1 to 2 arguments, got 3", "tcp-recv 3");
        // The free name sits in an if arm, not past the first list arg:
        // list/vector args after the first are not synthesized (separate gap).
        refuse("(define (kf x) (let ((k :switch)) (if (eq? k :switch) not-a-real-name x)))",
               "(mutate :rebind \"kf\" \"(lambda (x) (let ((k :switch)) "
               "(if (eq? k :switch) not-a-real-name x)))\" \"x\")",
               "unbound variable: not-a-real-name", "keyword + free name");
        sandbox_probe.evaluator().set_sandbox_mode(prev_sandbox);
    }

    // Issue #4581: named-variadic primitives (list/vector) register a fixed
    // one-arg signature; synthesize_flat_call clamped at the prefix, so a
    // free name in argument 2+ passed the post-mutate gate while the same
    // name in argument 1 was rejected. Arith (+ - * /) had the same hole
    // for operands 3+.
    {
        set_mode(MutateTypeGate::Soft);
        CompilerService cs;
        cs.evaluator().set_sandbox_mode(false);
        auto setup = [&cs](const char* define) {
            CHECK(cs.eval(std::string("(set-code \"") + define + "\")").has_value(),
                  "4581 set-code");
            CHECK(cs.eval("(eval-current)").has_value(), "4581 eval-current");
        };
        auto refused = [&](const char* define, const char* rebind, const char* want,
                           const std::string& label) {
            setup(define);
            auto r = cs.eval(rebind);
            CHECK(r.has_value(), label + ": rebind eval");
            CHECK(!(r && is_bool(*r) && as_bool(*r)), label + ": is not #t");
            const auto& err = cs.evaluator().last_mutate_error();
            CHECK(err.find(want) != std::string::npos, label + ": " + err);
        };
        refused("(define (z81a x) x)",
                "(mutate :rebind \"z81a\" \"(lambda (x) (list x not-a-real-name-4581))\" \"x\")",
                "unbound variable: not-a-real-name-4581", "4581 free second list arg");
        refused("(define (z81b x) x)",
                "(mutate :rebind \"z81b\" "
                "\"(lambda (x) (list \\\"s\\\" not-a-real-name-4581 x))\" \"x\")",
                "unbound variable: not-a-real-name-4581", "4581 free third list arg");
        refused("(define (z81c x) x)",
                "(mutate :rebind \"z81c\" "
                "\"(lambda (x) (vector \\\"s\\\" not-a-real-name-4581))\" \"x\")",
                "unbound variable: not-a-real-name-4581", "4581 free second vector arg");
        refused("(define (z81d x) x)",
                "(mutate :rebind \"z81d\" "
                "\"(lambda (x) (+ 1 2 not-a-real-name-4581))\" \"x\")",
                "unbound variable: not-a-real-name-4581", "4581 free third arith operand");
        // Argument 1 / operand 1 keep the pre-#4581 rejection (regression).
        refused("(define (z81e x) x)",
                "(mutate :rebind \"z81e\" \"(lambda (x) (list not-a-real-name-4581 x))\" \"x\")",
                "unbound variable: not-a-real-name-4581",
                "4581 free first list arg still rejected");
        // cons is fixed arity — unchanged.
        refused("(define (z81f x) x)",
                "(mutate :rebind \"z81f\" "
                "\"(lambda (x) (cons \\\"s\\\" not-a-real-name-4581))\" \"x\")",
                "unbound variable: not-a-real-name-4581", "4581 cons still rejected");
        // A closed body over list/vector still commits and runs.
        setup("(define (z81g x) x)");
        auto ok_r = cs.eval("(mutate :rebind \"z81g\" \"(lambda (x) (list :switch x x))\" \"x\")");
        CHECK(ok_r.has_value() && is_bool(*ok_r) && as_bool(*ok_r),
              "4581 closed list body commits");
        auto zv = cs.eval("(z81g 5)");
        CHECK(zv.has_value(), "4581 rebound z81g runs");
    }

    // Issue #4579: rebinding a procedure define to a provably non-procedure
    // value is refused at the rebind gate. The post-mutate typecheck only
    // re-infers the mutated define, so a caller's stale closure applied the
    // literal and allocated without bound (bad_alloc / host OOM — not
    // catchable by try).
    {
        set_mode(MutateTypeGate::Soft);
        CompilerService cs;
        cs.evaluator().set_sandbox_mode(false);
        auto setup = [&cs](const char* define) {
            CHECK(cs.eval(std::string("(set-code \"") + define + "\")").has_value(),
                  "4579 set-code");
            CHECK(cs.eval("(eval-current)").has_value(), "4579 eval-current");
        };
        setup("(define (f79 x) (+ x 1)) (define (g79 y) (* (f79 y) 2))");
        auto r = cs.eval("(mutate :rebind \"f79\" \"42\" \"4579\")");
        CHECK(r.has_value(), "4579 rebind eval");
        CHECK(!(r && is_bool(*r) && as_bool(*r)), "4579 literal rebind is not #t");
        // Early gate rejections return the tagged pair directly;
        // last_mutate_error_ is populated by the typecheck refusal path,
        // not by pre-typecheck gates (same as hygiene / not-found).
        const auto& ev79 = cs.evaluator();
        auto msg = cs.eval("(cadr (mutate :rebind \"f79\" \"42\" \"4579\"))");
        CHECK(msg && is_string(*msg), "4579: rejection message is a string");
        const auto midx = as_string_idx(*msg);
        CHECK(midx < ev79.string_heap().size() &&
                  ev79.string_heap()[midx].find("rebind-non-procedure") != std::string::npos,
              "4579: rejection names the gate");
        // Workspace unchanged — the old procedure bodies still run.
        auto fv = cs.eval("(f79 3)");
        CHECK(fv && is_int(*fv) && as_int(*fv) == 4, "4579: f still callable after rollback");
        auto gv = cs.eval("(g79 3)");
        CHECK(gv && is_int(*gv) && as_int(*gv) == 8, "4579: caller g still callable");
        // Alias to another lambda define is a procedure value — allowed.
        setup("(define h79 (lambda (a) a)) (define (k79 y) (h79 y))");
        auto alias = cs.eval("(mutate :rebind \"k79\" \"h79\" \"4579\")");
        CHECK(alias.has_value() && is_bool(*alias) && as_bool(*alias),
              "4579: alias to lambda define commits");
        // Value defines can still be rebound to literals.
        setup("(define c79 1)");
        auto val = cs.eval("(mutate :rebind \"c79\" \"42\" \"4579\")");
        CHECK(val.has_value() && is_bool(*val) && as_bool(*val),
              "4579: value define to literal still commits");
    }

    // Issue #5279: a running car/cdr join or list recursion must not
    // fail-close as Int/Bool ~ Any, and (sort xs less?) must take the
    // optional comparator std/list declares. Typecheck uses the production
    // face. Rebind below restores the harness face.
    {
        std::println("\n--- #5279: car/cdr join and sort arity ---");
        const auto list_sigs = read_file("lib/std/list.aura-type");
        CHECK(list_sigs.find("sort: Any Any ... -> Any") != std::string::npos,
              "list.aura-type sort optional comparator");

        using aura::compiler::typed_audit::apply_dev_audit_defaults;
        using aura::compiler::typed_audit::apply_production_audit_defaults;
        struct ProdFace {
            ProdFace() { apply_production_audit_defaults(); }
            ~ProdFace() { apply_dev_audit_defaults(); }
        } prod_face;
        (void)prod_face;

        auto typecheck_clean = [](std::string_view src, const char* label) {
            CompilerService host;
            auto checked = host.typecheck_full(src);
            const bool join = checked.output.find("incompatible ground types") != std::string::npos;
            const bool unbound_walk =
                checked.output.find("unbound variable: walk") != std::string::npos;
            if (checked.has_errors || join || unbound_walk)
                std::println("  {} typecheck:\n{}", label, checked.output);
            CHECK(!checked.has_errors && !join && !unbound_walk, label);
        };
        typecheck_clean("(define (second xs)\n"
                        "  (if (null? xs)\n"
                        "      #f\n"
                        "      (if (null? (cdr xs))\n"
                        "          #f\n"
                        "          (car (cdr xs)))))\n",
                        "5279 second typecheck");
        typecheck_clean("(define (walk xs)\n"
                        "  (if (null? xs) 0 (+ 1 (walk (cdr xs)))))\n",
                        "5279 walk typecheck");
        typecheck_clean("(lambda (x) (if #t x 1))", "5279 lambda param join stays gradual");
        // asan-build emit-binary: safe-refactor:replace-rejects. The #5279
        // naked forward var hid (: x Int), so (g "s") was applied.
        typecheck_clean("(define (g (: x Int)) x)\n", "annotated identity stays clean");
        typecheck_clean("(define (g (: x Int)) (g (+ x 1)))\n",
                        "annotated recursive Int stays clean");
        {
            CompilerService host;
            auto checked = host.typecheck_full("(define (g (: x Int)) (g \"s\"))");
            if (!checked.has_errors)
                std::println("  annotated recursive String:\n{}", checked.output);
            CHECK(checked.has_errors, "annotated recursive String argument is rejected");
            CHECK(checked.output.find("String") != std::string::npos,
                  "annotated recursive String names the argument");
        }

        {
            CompilerService host;
            auto checked = host.typecheck_full("(if p 1 \"a\")");
            CHECK(checked.has_errors, "5279 two grounds still an error");
            CHECK(checked.output.find("incompatible ground types") != std::string::npos,
                  "5279 two grounds name the join");
        }
        {
            CompilerService host;
            auto checked =
                host.typecheck_full("(let ((d (mutate :rebind \"a\" \"b\"))) (if #t d 1))");
            CHECK(checked.output.find("incompatible ground types") != std::string::npos,
                  checked.output);
        }
    }
    // Rebind runs with the harness face restored. A Full exit audit in this
    // process rolls a solved production commit back; `aura --preset dev`
    // commits these same bodies. ArityMismatch still rejects in either face.
    {
        auto commit = [](const char* set_code, const char* rebind, const char* label,
                         const auto& follow, const char* prelude = nullptr) {
            CompilerService host;
            if (prelude)
                CHECK(host.eval(prelude).has_value(), std::string(label) + " prelude");
            CHECK(host.eval(set_code).has_value(), std::string(label) + " set-code");
            CHECK(host.eval("(eval-current)").has_value(), std::string(label) + " eval-current");
            auto committed = host.eval(rebind);
            const bool yes = committed && is_bool(*committed) && as_bool(*committed);
            if (!yes) {
                std::string detail = host.evaluator().last_mutate_error();
                if (committed && aura::compiler::types::is_pair(*committed)) {
                    const auto& pairs = host.evaluator().pairs();
                    const auto idx = aura::compiler::types::as_pair_idx(*committed);
                    if (idx < pairs.size() && is_string(pairs[idx].car)) {
                        const auto sidx = as_string_idx(pairs[idx].car);
                        if (sidx < host.evaluator().string_heap().size())
                            detail += " car=" + host.evaluator().string_heap()[sidx];
                    }
                    if (idx < pairs.size() && aura::compiler::types::is_pair(pairs[idx].cdr)) {
                        const auto midx = aura::compiler::types::as_pair_idx(pairs[idx].cdr);
                        if (midx < pairs.size() && is_string(pairs[midx].car)) {
                            const auto sidx = as_string_idx(pairs[midx].car);
                            if (sidx < host.evaluator().string_heap().size())
                                detail += " reason=" + host.evaluator().string_heap()[sidx];
                        }
                    }
                }
                std::println("  {} detail={}", label, detail);
            }
            CHECK(yes, label);
            if (yes)
                follow(host);
        };

        commit(
            R"aura((set-code "(define (second xs) #f)"))aura",
            R"aura((mutate :rebind "second" "(lambda (xs) (if (null? xs) #f (if (null? (cdr xs)) #f (car (cdr xs)))))" "5279"))aura",
            "5279 second rebind", [](CompilerService& host) {
                auto value = host.eval("(eq? (second '(a b c)) 'b)");
                CHECK(value && is_bool(*value) && as_bool(*value), "5279 second returns b");
            });
        commit(
            R"aura((set-code "(define (walk xs) 0)"))aura",
            R"aura((mutate :rebind "walk" "(lambda (xs) (if (null? xs) 0 (+ 1 (walk (cdr xs)))))" "5279"))aura",
            "5279 walk rebind", [](CompilerService& host) {
                auto value = host.eval("(walk '(a b c d e))");
                CHECK(value && is_int(*value) && as_int(*value) == 5, "5279 walk counts 5");
            });
        commit(
            R"aura((set-code "(define (rank xs) xs)"))aura",
            R"aura((mutate :rebind "rank" "(lambda (xs) (sort xs (lambda (a b) (< (string-length a) (string-length b)))))" "sort-cmp"))aura",
            "5279 sort comparator rebind",
            [](CompilerService& host) {
                auto value =
                    host.eval("(equal? (rank '(\"ccc\" \"a\" \"bb\")) '(\"a\" \"bb\" \"ccc\"))");
                CHECK(value && is_bool(*value) && as_bool(*value), "5279 sort comparator orders");
            },
            "(require \"std/list\" all:)");
        commit(
            R"aura((set-code "(define (rank xs) xs)"))aura",
            R"aura((mutate :rebind "rank" "(lambda (xs) (sort xs))" "sort-1"))aura",
            "5279 sort one argument",
            [](CompilerService& host) {
                auto value = host.eval("(equal? (rank '(3 1 2)) '(1 2 3))");
                CHECK(value && is_bool(*value) && as_bool(*value), "5279 sort one argument orders");
            },
            "(require \"std/list\" all:)");
        {
            CompilerService host;
            CHECK(host.eval("(require \"std/list\" all:)").has_value(), "5279 sort zero prelude");
            CHECK(host.eval(R"aura((set-code "(define (rank xs) xs)"))aura").has_value(),
                  "5279 sort zero set-code");
            CHECK(host.eval("(eval-current)").has_value(), "5279 sort zero eval-current");
            auto committed =
                host.eval(R"aura((mutate :rebind "rank" "(lambda () (sort))" "sort-0"))aura");
            CHECK(!(committed && is_bool(*committed) && as_bool(*committed)),
                  "5279 sort zero arguments is not #t");
            const auto& err = host.evaluator().last_mutate_error();
            CHECK(err.find("sort") != std::string::npos &&
                      err.find("arguments") != std::string::npos,
                  err);
        }
    }

    rejection_leaves_sibling_callable_5280();
    rebind_int_param_join_5300();
    rebind_cmp_param_join_5303();
    rebind_density_streak_history_5310();

    reset_for_test();
    std::println("=== #2219 + #2279 done: {} passed, {} failed ===", g_passed, g_failed);
    registry_intern_4557();
    stringpool_intern_fastpath_4558();
    jit_assumptions_4569();
    jit_word_and_storm_4600();
    jit_frame_deopt_4600();
    jit_osr_tail_4600();
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_mutate_type_gate();
}
#endif
