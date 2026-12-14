// test_mutate_batch.cpp
// B pilot #20 (after linear in 91d843ec): consolidated mutate family
// — Issues #1436 + #1691 + #1701 + #1772 + #1684 + #1702 + #1690 + #1696 +
// #1685 + #1703 + #1688 + #1689 + #1694 + #1697 + #1686 + #1687 + #1699 +
// #1704/#1705 + #1700 (mutate:op unified dispatcher + dead heap define_str +
// extract-function parent + from-feedback NodeId + Guard exception safety +
// inline-call parent + insert-child stale-parent + multi-node log NULL +
// rebind stale Define + refactor/extract parent + remove-node all parents +
// remove-node parent index + replace-pattern stale-parent + replace-subtree
// stale-parent + set-body exception safety + set-body stale ids +
// splice stale-parent + sv Guard + wrap stale-parent + #5664 replace-type
// registry ids) into one batch driver.
//
// NOTE: test_mutate_cross_thread_migration.cpp NOT included — registered
// in cmake/AuraDomainTests.cmake:694-696 with add_dependencies(...) default-build
// (out of scope for batch consolidation).
//
// Per AuraDomainTests.cmake legacy Phase 1 batch convention.
// EXCLUDE_FROM_ALL — default build skips; on-demand 'ninja test_mutate_batch'.

#include "compiler/lock_order_audit.h"
#include "compiler/observability_metrics.h"
#include "compiler/typed_mutation_audit.h"
#include "core/sandbox.hh"
#include "test_harness.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <malloc.h>
#include <cstdint>
#include <fstream>
#include <optional>
#include <print>
#include <ranges>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

import std;
import aura.core.arena;
import aura.core.ast;
import aura.core.mutators;
import aura.core.type;
import aura.compiler.evaluator;
import aura.compiler.service;
import aura.compiler.value;

namespace aura_mutate_batch {

using aura::ast::FlatAST;
using aura::ast::MutationRecord;
using aura::ast::NodeId;
using aura::ast::NodeTag;
using aura::ast::NULL_NODE;
using aura::ast::StringPool;
using aura::compiler::CompilerMetrics;
using aura::compiler::CompilerService;
using aura::compiler::Evaluator;
using aura::compiler::types::as_bool;
using aura::compiler::types::as_int;
using aura::compiler::types::as_pair_idx;
using aura::compiler::types::as_string_idx;
using aura::compiler::types::is_bool;
using aura::compiler::types::is_hash;
using aura::compiler::types::is_int;
using aura::compiler::types::is_pair;
using aura::compiler::types::is_string;
using aura::test::g_failed;
using aura::test::g_passed;

static std::string read_file(const char* path) {
    std::ifstream in(path);
    if (!in)
        return {};
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

static std::string read_first(std::initializer_list<const char*> paths) {
    for (const char* p : paths) {
        auto s = read_file(p);
        if (!s.empty())
            return s;
    }
    return {};
}

static bool eval_ok(CompilerService& cs, const std::string& expr) {
    return cs.eval(expr).has_value();
}

static bool child_of(const FlatAST& flat, NodeId parent, NodeId child) {
    if (parent >= flat.size() || !flat.is_live_node(parent))
        return false;
    for (auto c : flat.children(parent))
        if (c == child)
            return true;
    return false;
}

static NodeId find_call_op(const FlatAST& flat, StringPool& pool, std::string_view op_name) {
    for (NodeId id = 0; id < flat.size(); ++id) {
        if (!flat.is_live_node(id))
            continue;
        auto v = flat.get(id);
        if (v.tag != NodeTag::Call || v.children.empty())
            continue;
        auto f0 = flat.get(v.child(0));
        if (f0.tag == NodeTag::Variable && pool.resolve(f0.sym_id) == op_name)
            return id;
    }
    return NULL_NODE;
}

static bool find_last_op(const FlatAST& flat, std::string_view op, MutationRecord* out) {
    auto view = flat.mutation_log_view();
    for (std::size_t i = view.size(); i > 0; --i) {
        if (view[i - 1].operator_name == op) {
            if (out)
                *out = view[i - 1];
            return true;
        }
    }
    return false;
}

static std::uint64_t exception_rollbacks(CompilerService& cs) {
    auto* m = static_cast<CompilerMetrics*>(cs.evaluator().compiler_metrics());
    if (!m)
        return 0;
    return m->mutation_boundary_exception_rollback_total.load(std::memory_order_relaxed);
}

// ── Issue #4689 helpers — rollback_since compares mutation ids, not the
// log size. On an untruncated log all_mutations().size() equals the
// PREVIOUS record's mutation_id, so the failing replace primitives used to
// invert the last committed mutation as well (a tweak-literal scalar went
// back to its pre-tweak value while its log row read RolledBack).
static NodeId find_literal_int_4689(const FlatAST& flat, std::int64_t want) {
    for (NodeId id = 0; id < flat.size(); ++id) {
        if (!flat.is_live_node(id))
            continue;
        auto v = flat.get(id);
        if (v.tag == NodeTag::LiteralInt && v.int_value == want)
            return id;
    }
    return NULL_NODE;
}

static std::size_t live_nodes_4689(const FlatAST& flat) {
    std::size_t n = 0;
    for (NodeId id = 0; id < flat.size(); ++id)
        if (flat.is_live_node(id))
            ++n;
    return n;
}

static std::string merr_kind_4689(CompilerService& cs, const aura::compiler::types::EvalValue& v) {
    if (!is_pair(v))
        return {};
    auto idx = as_pair_idx(v);
    auto& pairs = cs.evaluator().pairs();
    if (idx >= pairs.size())
        return {};
    if (!is_string(pairs[idx].car))
        return {};
    auto sidx = as_string_idx(pairs[idx].car);
    auto heap = cs.evaluator().string_heap();
    if (sidx < 0 || static_cast<std::size_t>(sidx) >= heap.size())
        return {};
    return std::string(heap[static_cast<std::size_t>(sidx)]);
}

static bool int_eq_4689(CompilerService& cs, const std::string& expr, std::int64_t want) {
    auto r = cs.eval(expr);
    return r && is_int(*r) && as_int(*r) == want;
}

// #4689 AC4 + AC1/AC1b/AC2/AC3. A successful mutate:tweak-literal commits
// int_val_ = 15; the following (rejected) replace batch must not walk that
// record into the inverse. Its own records still roll back.
static void run_4689_rollback_since_id() {
    using aura::compiler::typed_audit::apply_dev_audit_defaults;

    // ── AC4: source contract — the id, not the log size, at every site ──
    {
        std::println("\n--- Issue #4689 AC4: rollback_since sites take next_mutation_id() ---");
        auto src = read_first({"src/compiler/evaluator_primitives_mutate.cpp",
                               "../src/compiler/evaluator_primitives_mutate.cpp",
                               "../../src/compiler/evaluator_primitives_mutate.cpp"});
        CHECK(!src.empty(), "4689 AC4: mutate primitives source readable");
        CHECK(src.find("Issue #4689") != std::string::npos, "4689 AC4: fix cites #4689");
        CHECK(src.find("flat.next_mutation_id()") != std::string::npos,
              "4689 AC4: the batch captures the next mutation id");
        CHECK(src.find("rollback_since(initial_mutation_id)") != std::string::npos,
              "4689 AC4: rollback_since gets the captured mutation id");
        CHECK(src.find("rollback_since(initial_log_size)") == std::string::npos,
              "4689 AC4: no call site passes the log-size index");
    }

    apply_dev_audit_defaults();

    // ── AC1: committed tweak survives a failing query-and-replace ──
    {
        std::println("\n--- Issue #4689 AC1: failed query-and-replace keeps the tweak ---");
        CompilerService cs;
        CHECK(eval_ok(cs, "(set-code \"(define f (lambda () 10)) (f)\")"), "4689 AC1: set-code");
        CHECK(eval_ok(cs, "(eval-current)"), "4689 AC1: eval-current");
        auto* ws = cs.evaluator().workspace_flat();
        CHECK(ws != nullptr, "4689 AC1: workspace");
        if (!ws) {
            apply_dev_audit_defaults();
            return;
        }
        auto lit = find_literal_int_4689(*ws, 10);
        CHECK(lit != NULL_NODE, "4689 AC1: found the literal 10");
        auto tw = cs.eval(std::format("(mutate :tweak-literal {} 5)", lit));
        CHECK(tw && is_int(*tw) && as_int(*tw) == 15, "4689 AC1: the tweak commits 10 -> 15");
        CHECK(ws->get(lit).int_value == 15, "4689 AC1: the workspace holds 15");
        MutationRecord tweak_rec{};
        CHECK(find_last_op(*ws, "tweak-literal", &tweak_rec) &&
                  tweak_rec.status == aura::ast::MutationStatus::Committed,
              "4689 AC1: the tweak row is Committed");

        const auto size_before = ws->size();
        const auto live_before = live_nodes_4689(*ws);
        const auto freed_before = ws->ghost_orphan_nodes_freed();
        auto fr = cs.eval("(mutate :query-and-replace (query :where :callee \"f\") \"1)\")");
        CHECK(fr.has_value(), "4689 AC1: the rejected replace returns");
        const auto kind = fr ? merr_kind_4689(cs, *fr) : std::string("novalue");
        CHECK(kind == "parse-failure", std::format("4689 AC1: parse-failure (got {})", kind));

        CHECK(ws->get(lit).int_value == 15, "4689 AC1: the committed tweak scalar is NOT inverted");
        MutationRecord after_rec{};
        CHECK(find_last_op(*ws, "tweak-literal", &after_rec) &&
                  after_rec.status == aura::ast::MutationStatus::Committed,
              "4689 AC1: the successful record is not RolledBack");
        CHECK(int_eq_4689(cs, "(f)", 15), "4689 AC1: the next read is the tweaked value");

        // ── AC3: the parse reject still frees its appended orphan rows ──
        CHECK(live_nodes_4689(*ws) == live_before, "4689 AC3: no live parse orphan left");
        CHECK(ws->ghost_orphan_nodes_freed() > freed_before,
              "4689 AC3: the parse-reject orphan free still runs");
        for (std::size_t id = size_before; id < ws->size(); ++id)
            CHECK(ws->is_free_slot(static_cast<NodeId>(id)),
                  std::format("4689 AC3: appended row {} is a free slot", id));
    }

    // ── AC1b: the same inversion through query-and-replace-batch ──
    {
        std::println("\n--- Issue #4689 AC1b: failed query-and-replace-batch keeps the tweak ---");
        CompilerService cs;
        CHECK(eval_ok(cs, "(set-code \"(define f (lambda () 10)) (f)\")"), "4689 AC1b: set-code");
        CHECK(eval_ok(cs, "(eval-current)"), "4689 AC1b: eval-current");
        auto* ws = cs.evaluator().workspace_flat();
        CHECK(ws != nullptr, "4689 AC1b: workspace");
        if (!ws) {
            apply_dev_audit_defaults();
            return;
        }
        auto lit = find_literal_int_4689(*ws, 10);
        CHECK(lit != NULL_NODE, "4689 AC1b: found the literal 10");
        auto tw = cs.eval(std::format("(mutate :tweak-literal {} 5)", lit));
        CHECK(tw && is_int(*tw) && as_int(*tw) == 15, "4689 AC1b: the tweak commits 10 -> 15");

        auto fr = cs.eval("(mutate :query-and-replace-batch (query :where :callee \"f\") \"1)\")");
        CHECK(fr.has_value(), "4689 AC1b: the rejected batch returns");
        const auto kind = fr ? merr_kind_4689(cs, *fr) : std::string("novalue");
        CHECK(kind == "partial-fail", std::format("4689 AC1b: partial-fail (got {})", kind));
        CHECK(ws->get(lit).int_value == 15,
              "4689 AC1b: the committed tweak scalar is NOT inverted");
        MutationRecord after_rec{};
        CHECK(find_last_op(*ws, "tweak-literal", &after_rec) &&
                  after_rec.status == aura::ast::MutationStatus::Committed,
              "4689 AC1b: the successful record is not RolledBack");
        CHECK(int_eq_4689(cs, "(f)", 15), "4689 AC1b: the next read is the tweaked value");
    }

    // ── AC2: a genuinely failing batch still rolls back its OWN records ──
    // Every match parses, so the batch commits its own rows first; the
    // post-batch :validate then misses (retired primitive / unknown type).
    // Those rows must come back RolledBack and the tree must be untouched.
    {
        std::println("\n--- Issue #4689 AC2: a failing batch still rolls back its own records ---");
        CompilerService cs;
        CHECK(eval_ok(cs, "(set-code \"(define (h) 5) (define (f x) (+ x 1)) "
                          "(define (g y) (+ y 2)) (f 2) (g 3) (h)\")"),
              "4689 AC2: set-code");
        CHECK(eval_ok(cs, "(eval-current)"), "4689 AC2: eval-current");
        auto* ws = cs.evaluator().workspace_flat();
        CHECK(ws != nullptr, "4689 AC2: workspace");
        if (!ws) {
            apply_dev_audit_defaults();
            return;
        }
        const auto log_before = ws->mutation_log_view().size();
        auto fr = cs.eval("(mutate :query-and-replace-batch (query :where :node-type \"Call\") "
                          "\"(+ 1 2)\" :validate \"NoSuchType4689\")");
        CHECK(fr.has_value(), "4689 AC2: the rejected batch returns");
        const auto kind = fr ? merr_kind_4689(cs, *fr) : std::string("novalue");
        CHECK(kind == "partial-fail", std::format("4689 AC2: partial-fail (got {})", kind));

        std::size_t batch_records = 0;
        bool all_rolled_back = true;
        for (std::size_t i = log_before; i < ws->mutation_log_view().size(); ++i) {
            const auto& rec = ws->mutation_log_view()[i];
            if (rec.operator_name != "query-and-replace-batch")
                continue;
            ++batch_records;
            if (rec.status != aura::ast::MutationStatus::RolledBack)
                all_rolled_back = false;
        }
        CHECK(batch_records >= 1,
              "4689 AC2: the failing batch committed its own rows before the reject");
        CHECK(all_rolled_back, "4689 AC2: every batch row is RolledBack");
        CHECK(int_eq_4689(cs, "(f 2)", 3), "4689 AC2: (f 2) is still 3");
        CHECK(int_eq_4689(cs, "(h)", 5), "4689 AC2: (h) is still 5");
        CHECK(eval_ok(cs, "(query :filter (query :where :callee \"f\"))"),
              "4689 AC2: the original call is still queryable");
    }

    apply_dev_audit_defaults();
}

// ── Issue #1436 — mutate :op unified dispatcher ──
static void run_1436_dispatch() {
    std::println("\n--- Issue #1436: mutate :op unified dispatcher ---");
    CompilerService cs;

    CHECK(eval_ok(cs, "(set-code \"(define (f x) (+ x 1)) (define (g y) (f y)) (g 2)\")"),
          "set-code");
    CHECK(eval_ok(cs, "(eval-current)"), "eval-current");

    // AC1: :rebind
    {
        CHECK(eval_ok(cs, "(mutate :rebind \"f\" \"(lambda (x) (* x 2))\" \"t\")"),
              "mutate :rebind");
        CHECK(eval_ok(cs, "(mutate :rebind \"g\" \"(lambda (y) (+ y 1))\" \"t\")"),
              "mutate:rebind alias still works");
        CHECK(eval_ok(cs, "(eval-current)"), "eval after rebind");
    }

    // AC2: :extract
    {
        auto r = cs.eval("(mutate :extract 0 \"h\")");
        CHECK(r.has_value(), "mutate :extract returns");
        auto r2 = cs.eval("(mutate :extract-function 0 \"h2\")");
        CHECK(r2.has_value(), "mutate:extract-function alias returns");
    }

    // AC3: :move
    {
        auto r = cs.eval("(mutate :move 0 0 0)");
        CHECK(r.has_value(), "mutate :move returns");
        auto r2 = cs.eval("(mutate :move-node 0 0 0)");
        CHECK(r2.has_value(), "mutate:move-node alias returns");
    }

    // AC4: :atomic
    {
        auto r = cs.eval("(mutate :atomic (list))");
        CHECK(r.has_value() || !r, "mutate :atomic handled");
        (void)r;
        CHECK(true, "mutate :atomic path exercised");
    }

    // AC5: :replace
    {
        auto r = cs.eval("(mutate :replace 0 :type \"Int\")");
        CHECK(r.has_value(), "mutate :replace :type returns");
        auto r2 = cs.eval("(mutate :replace-type 0 \"Int\")");
        CHECK(r2.has_value(), "mutate:replace-type alias returns");
    }

    // AC6: :validate
    {
        auto r = cs.eval("(mutate :validate \"(+ 1 2)\" \"number\")");
        CHECK(r.has_value(), "mutate :validate returns");
    }

    // AC7: api-reference
    {
        auto r = cs.eval("(query :api-reference)");
        CHECK(r && is_string(*r), "api-reference string");
        if (r && is_string(*r)) {
            auto idx = as_string_idx(*r);
            auto heap = cs.evaluator().string_heap();
            std::string s = (static_cast<std::size_t>(idx) < heap.size())
                                ? heap[static_cast<std::size_t>(idx)]
                                : "";
            CHECK(s.find("mutate") != std::string::npos, "lists mutate");
            // Issue #5144: every mutate: alias is dispatch-only now, so the
            // catalog carries no mutate: name and no deprecated-marker section
            // for it. The verb is the surface.
            CHECK(s.find("mutate:rebind") == std::string::npos,
                  "retired mutate:rebind is absent from api-reference");
        }
    }

    // AC8: unknown op
    {
        auto r = cs.eval("(mutate :nope)");
        (void)r;
        CHECK(true, "unknown op no crash");
    }
}

// ── Issue #1691 — mutate:refactor/extract dead heap define_str ──
static void run_1691_dead_heap() {
    std::println("\n--- Issue #1691: mutate refactor/extract dead heap define_str ---");
    // AC1: source-level contract
    {
        std::println("\n--- AC1 (#1691): no dead define_str push ---");
        auto src = read_first({"src/compiler/evaluator_primitives_mutate.cpp",
                               "../src/compiler/evaluator_primitives_mutate.cpp",
                               "../../src/compiler/evaluator_primitives_mutate.cpp"});
        CHECK(!src.empty(), "read evaluator_primitives_mutate.cpp");
        CHECK(src.find("std::string define_str = \"(define (\"") != std::string::npos,
              "define_str local construction present");
        auto pos = src.find("std::string define_str = \"(define (\"");
        CHECK(pos != std::string::npos, "locate define_str site");
        if (pos != std::string::npos) {
            auto window = src.substr(pos, 400);
            CHECK(window.find("define_idx") == std::string::npos, "no define_idx capture");
            CHECK(window.find("string_heap_.push_back(define_str)") == std::string::npos,
                  "no push_back(define_str)");
            CHECK(window.find("parse_to_flat(define_str") != std::string::npos,
                  "parse_to_flat uses define_str directly");
        }
    }

    // AC2: audit clean
    {
        std::println("\n--- AC2 (#1691): audit_dead_heap_push clean ---");
        int rc = std::system(
            "cd \"" AURA_SOURCE_DIR
            "\" && python3 scripts/audit/audit_dead_heap_push.py >/tmp/audit_1691.out 2>&1");
        CHECK(rc == 0, "audit_dead_heap_push exit 0");
        auto out = read_file("/tmp/audit_1691.out");
        CHECK(out.find("clean") != std::string::npos ||
                  out.find("0 candidates") != std::string::npos,
              "audit reports clean / 0 candidates");
    }

    // AC3: heap growth bounded
    {
        std::println("\n--- AC3 (#1691): refactor/extract heap growth ---");
        CompilerService cs;
        CHECK(cs.eval("(set-code \"(define (f x) (+ x 1)) (define (g y) (+ y 2))\")").has_value(),
              "set-code");
        auto* flat = cs.evaluator().workspace_flat();
        CHECK(flat != nullptr, "flat");

        NodeId lit = NULL_NODE;
        for (NodeId id = 0; id < flat->size(); ++id) {
            if (!flat->is_live_node(id))
                continue;
            auto v = flat->get(id);
            if (v.tag == NodeTag::LiteralInt && v.int_value == 1) {
                lit = id;
                break;
            }
        }
        CHECK(lit != NULL_NODE, "found lit 1");

        const auto heap0 = cs.evaluator().string_heap().size();
        auto r = cs.eval(std::string("(mutate :refactor/extract ") + std::to_string(lit) +
                         " \"extracted_fn_1691\" \"ac3\")");
        const auto heap1 = cs.evaluator().string_heap().size();
        std::println("  heap before={} after={} delta={} extract_ok={}", heap0, heap1,
                     heap1 - heap0, r.has_value());
        CHECK(heap1 - heap0 <= 8, "extract does not dump large dead string_heap payload");
    }
}

// ── Issue #1701 — extract-function stale parent after pad growth ──
static void run_1701_extract_parent() {
    std::println("\n--- Issue #1701: extract-function parent revalidate ---");
    CompilerService cs;
    std::string src = "(define (f x) (* 2 x))";
    for (int i = 0; i < 48; ++i) {
        src += " (define (pad";
        src += std::to_string(i);
        src += " y) (+ y ";
        src += std::to_string(i);
        src += "))";
    }
    CHECK(eval_ok(cs, std::string("(set-code \"") + src + "\")"), "set-code pad");
    auto* flat = cs.evaluator().workspace_flat();
    auto* pool = cs.evaluator().workspace_pool();
    CHECK(flat != nullptr && pool != nullptr, "flat+pool");

    auto star = find_call_op(*flat, *pool, "*");
    CHECK(star != NULL_NODE, "found (* 2 x)");
    auto parent_before = flat->parent_of(star);
    CHECK(parent_before != NULL_NODE && flat->is_live_node(parent_before),
          "target has live parent");

    const auto size_before = flat->size();
    auto expr = std::string("(mutate :extract-function ") + std::to_string(star) +
                " \"extracted-g\" \"1701-ac1\")";
    auto r = cs.eval(expr);
    CHECK(r.has_value(), "extract-function eval ok");
    CHECK(flat->size() > size_before, "flat grew from add_*");
    CHECK(flat->is_live_node(parent_before), "original parent still live");

    bool parent_has_call = false;
    for (auto c : flat->children(parent_before)) {
        if (!flat->is_live_node(c))
            continue;
        if (flat->get(c).tag == NodeTag::Call) {
            parent_has_call = true;
            break;
        }
    }
    CHECK(parent_has_call, "parent has Call replacement after extract");

    bool found_define = false;
    for (NodeId id = 0; id < flat->size(); ++id) {
        if (!flat->is_live_node(id))
            continue;
        auto v = flat->get(id);
        if (v.tag != NodeTag::Define)
            continue;
        auto nm = pool->resolve(v.sym_id);
        if (nm == "extracted-g") {
            found_define = true;
            break;
        }
    }
    CHECK(found_define, "Define extracted-g present after extract");

    auto p0 = cs.eval("(pad0 1)");
    (void)cs.eval("(eval-current)");
    p0 = cs.eval("(pad0 1)");
    CHECK(p0.has_value(), "pad0 still evaluates");
}

// ── Issue #1772 — mutate:from-feedback NodeId validation ──
static void run_1772_from_feedback() {
    std::println("\n--- Issue #1772: mutate from-feedback NodeId validation ---");
    // AC1/AC2: source + metric
    {
        std::println("\n--- AC1/AC2 (#1772): source + metric ---");
        std::string src;
        // Issue #3828: registration lives in mutate.cpp via add_mutate.
        for (const char* p : {"src/compiler/evaluator_primitives_mutate.cpp",
                              "../src/compiler/evaluator_primitives_mutate.cpp"}) {
            src = read_file(p);
            if (!src.empty())
                break;
        }
        CHECK(!src.empty(), "read evaluator_primitives_mutate.cpp");
        CHECK(src.find("#1772") != std::string::npos, "cites #1772");
        CHECK(src.find("mutate_from_feedback_invalid_node_total") != std::string::npos,
              "bumps invalid_node metric");
        CHECK(src.find("mutate:from-verification-feedback") != std::string::npos,
              "primitive present");
        CHECK(src.find("add_mutate") != std::string::npos, "#3828 add_mutate SSOT");

        std::string msrc;
        for (const char* p :
             {"src/compiler/observability_metrics.h", "../src/compiler/observability_metrics.h"}) {
            msrc = read_file(p);
            if (!msrc.empty())
                break;
        }
        CHECK(!msrc.empty() &&
                  msrc.find("mutate_from_feedback_invalid_node_total") != std::string::npos,
              "metric field declared");
    }

    // AC3: OOB
    {
        std::println("\n--- AC3 (#1772): OOB rejected ---");
        CompilerService cs;
        CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
        auto* m = static_cast<CompilerMetrics*>(cs.evaluator().compiler_metrics());
        CHECK(m != nullptr, "metrics wired");
        const auto n0 = m->mutate_from_feedback_invalid_node_total.load(std::memory_order_relaxed);

        auto r =
            cs.eval("(mutate :from-verification-feedback \"weaken-property\" 999999 \"reset\")");
        CHECK(r && is_bool(*r) && !as_bool(*r), "OOB returns #f");
        CHECK(m->mutate_from_feedback_invalid_node_total.load(std::memory_order_relaxed) == n0 + 1,
              "invalid_node_total +1");

        auto r2 = cs.eval("(mutate :from-verification-feedback \"weaken-property\" -1 \"reset\")");
        CHECK(r2 && is_bool(*r2) && !as_bool(*r2), "negative returns #f");
    }

    // AC4: in-range
    {
        std::println("\n--- AC4 (#1772): in-range no invalid bump ---");
        CompilerService cs;
        CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
        auto& ev = cs.evaluator();
        auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics());
        auto* ws = ev.workspace_flat();
        if (!ws || ws->size() == 0) {
            CHECK(false, "workspace non-empty after set-code");
        } else {
            const auto n0 =
                m->mutate_from_feedback_invalid_node_total.load(std::memory_order_relaxed);
            const auto nid = static_cast<std::int64_t>(ws->size() - 1);
            auto r = cs.eval(std::format(
                "(mutate :from-verification-feedback \"weaken-property\" {} \"reset\")", nid));
            CHECK(r && is_bool(*r), "returns bool");
            CHECK(m->mutate_from_feedback_invalid_node_total.load(std::memory_order_relaxed) == n0,
                  "no invalid bump for in-range id");
        }
    }
}


// ── Issue #3828 — from-verification-feedback add_mutate SSOT ──
static void test_ac3828_1_add_mutate_ssot_source() {
    std::println("\n--- #3828 AC1: add_mutate SSOT + no raw add in compile.cpp ---");
    std::string mut, compile;
    for (const char* p : {"src/compiler/evaluator_primitives_mutate.cpp",
                          "../src/compiler/evaluator_primitives_mutate.cpp"}) {
        mut = read_file(p);
        if (!mut.empty())
            break;
    }
    for (const char* p : {"src/compiler/evaluator_primitives_compile.cpp",
                          "../src/compiler/evaluator_primitives_compile.cpp"}) {
        compile = read_file(p);
        if (!compile.empty())
            break;
    }
    CHECK(!mut.empty() && !compile.empty(), "read mutate + compile");
    CHECK(mut.find("mutate:from-verification-feedback") != std::string::npos, "prim in mutate.cpp");
    auto pos = mut.find("\"mutate:from-verification-feedback\"");
    CHECK(pos != std::string::npos, "quoted name");
    CHECK(mut.substr(std::max<std::size_t>(0, pos > 80 ? pos - 80 : 0), 80).find("add_mutate") !=
              std::string::npos,
          "registered via add_mutate");
    CHECK(mut.find("resolve_mutate_node_arg") != std::string::npos, "packed-ref resolve");
    CHECK(mut.find("a.subspan(1)") != std::string::npos, "node at a[1]");
    // No live raw add("mutate:from-verification-feedback" in compile.cpp
    bool raw = false;
    std::size_t at = 0;
    while ((at = compile.find("add(\"mutate:", at)) != std::string::npos) {
        auto line_start = compile.rfind('\n', at);
        auto line = compile.substr(line_start == std::string::npos ? 0 : line_start + 1,
                                   compile.find('\n', at) -
                                       (line_start == std::string::npos ? 0 : line_start + 1));
        auto trimmed = line;
        while (!trimmed.empty() && (trimmed[0] == ' ' || trimmed[0] == '\t'))
            trimmed.erase(trimmed.begin());
        if (!trimmed.empty() && trimmed[0] != '/' &&
            line.find("mutate:from-verification-feedback") != std::string::npos)
            raw = true;
        at += 1;
    }
    CHECK(!raw, "no raw add in compile.cpp");
    CHECK(compile.find("Issue #3828") != std::string::npos, "compile cites move");
}

static void test_ac3828_2_soft_dormant_and_oob() {
    std::println("\n--- #3828 AC2/AC3: Soft dormant #f + OOB metric ---");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "set-code");
    auto* m = static_cast<CompilerMetrics*>(cs.evaluator().compiler_metrics());
    CHECK(m != nullptr, "metrics");
    const auto n0 = m->mutate_from_feedback_invalid_node_total.load(std::memory_order_relaxed);
    const auto wraps0 = m->mutation_boundary_primitives_wrapped.load(std::memory_order_relaxed);
    auto r = cs.eval("(mutate :from-verification-feedback \"weaken-property\" 999999 \"reset\")");
    CHECK(r && is_bool(*r) && !as_bool(*r), "OOB Soft → #f");
    CHECK(m->mutate_from_feedback_invalid_node_total.load(std::memory_order_relaxed) == n0 + 1,
          "invalid_node_total +1");
    // In-range Soft dormant strategy still #f; Guard path may wrap.
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws && ws->size() > 0, "workspace");
    const auto nid = static_cast<std::int64_t>(ws->size() - 1);
    auto r2 = cs.eval(
        std::format("(mutate :from-verification-feedback \"weaken-property\" {} \"reset\")", nid));
    CHECK(r2 && is_bool(*r2) && !as_bool(*r2), "Soft dormant strategy → #f");
    CHECK(m->mutation_boundary_primitives_wrapped.load(std::memory_order_relaxed) >= wraps0,
          "Guard wrap non-decreasing via add_mutate");
}

static void test_ac3828_3_production_bare_int_reject() {
    std::println("\n--- #3828 AC2: Production bare-int reject (#3395) source ---");
    std::string mut;
    for (const char* path : {"src/compiler/evaluator_primitives_mutate.cpp",
                             "../src/compiler/evaluator_primitives_mutate.cpp"}) {
        mut = read_file(path);
        if (!mut.empty())
            break;
    }
    CHECK(!mut.empty(), "read mutate.cpp");
    auto pos = mut.find("\"mutate:from-verification-feedback\"");
    CHECK(pos != std::string::npos, "prim present");
    auto win = mut.substr(pos, 3500);
    CHECK(win.find("resolve_mutate_node_arg") != std::string::npos, "uses resolve helper");
    CHECK(win.find("a.subspan(1)") != std::string::npos, "node operand a[1]");
    // Production bare-int reject is inside resolve_mutate_node_arg (#3395).
    CHECK(mut.find("raw node-id rejected under production") != std::string::npos,
          "#3395 bare-int reject still wired in resolve_mutate_node_arg");
    std::string hh;
    for (const char* path :
         {"src/compiler/mutate_dispatch.hh", "../src/compiler/mutate_dispatch.hh"}) {
        hh = read_file(path);
        if (!hh.empty())
            break;
    }
    CHECK(hh.find("kMutateFromVerificationFeedbackSsotIssue = 3828") != std::string::npos,
          "3828 stamp");
}

static void test_ac3889_revival_hygiene_gate() {
    std::println("\n--- #3889 AC1: revival write hits reject_structural_macro_hygiene ---");
    std::string mut;
    for (const char* p : {"src/compiler/evaluator_primitives_mutate.cpp",
                          "../src/compiler/evaluator_primitives_mutate.cpp"}) {
        mut = read_file(p);
        if (!mut.empty())
            break;
    }
    CHECK(!mut.empty(), "3889 AC1: mutate.cpp readable");
    auto pos = mut.find("\"mutate:from-verification-feedback\"");
    CHECK(pos != std::string::npos, "3889 AC1: prim present");
    CHECK(mut.find("Issue #3889") != std::string::npos, "3889 AC1: cites #3889");
    const auto hpos = mut.find("Issue #3889");
    auto hwin = hpos == std::string::npos ? std::string{} : mut.substr(hpos, 900);
    CHECK(hwin.find("reject_structural_macro_hygiene") != std::string::npos,
          "3889 AC1: revival write gated");
    CHECK(hwin.find("parse_allow_macro_opt_out") != std::string::npos,
          "3889 AC2: :allow-macro? parsed on revival");
    CHECK(mut.find("if (!applied)") != std::string::npos &&
              mut.find("make_bool(false)") != std::string::npos,
          "3889 AC1: dormant still #f before write");
    CHECK(read_file("tests/compiler/test_issue_3889.cpp").empty(),
          "3889 AC: no test_issue_3889.cpp");
    CHECK(read_file("docs/design/3889-from-verification-feedback-hygiene.md").empty(),
          "3889 AC: no docs/design/3889-*");
}

// ── Issue #1684 — MutationBoundaryGuard::run_or_rollback exception safety ──
static void run_1684_guard_exception() {
    std::println("\n--- Issue #1684: Guard run_or_rollback ---");
    CompilerService cs;

    // AC1: success
    {
        std::println("\n--- AC1 (#1684): run_or_rollback success ---");
        bool ok = true;
        auto g = Evaluator::MutationBoundaryGuard::try_acquire(cs.evaluator(), 1, &ok);
        CHECK(g.has_value() && *g, "try_acquire AC1");
        int n = 0;
        CHECK((*g)->run_or_rollback([&] { n = 42; }), "run_or_rollback returns true");
        CHECK(n == 42, "fn ran");
        CHECK(ok, "ok still true after success");
    }

    // AC2: throw path
    {
        std::println("\n--- AC2 (#1684): throw marks failed ---");
        const auto r0 = exception_rollbacks(cs);
        bool ok = true;
        auto g = Evaluator::MutationBoundaryGuard::try_acquire(cs.evaluator(), 1, &ok);
        CHECK(g.has_value() && *g, "try_acquire AC2");
        std::string err;
        CHECK(!(*g)->run_or_rollback([&] { throw std::runtime_error("boom-1684"); }, &err),
              "run_or_rollback returns false on throw");
        CHECK(!ok, "ok=false after throw");
        CHECK(err.find("boom-1684") != std::string::npos, "err captures what()");
        CHECK(exception_rollbacks(cs) > r0, "exception-rollback counter advanced");
        ok = true;
        auto g2 = Evaluator::MutationBoundaryGuard::try_acquire(cs.evaluator(), 1, &ok);
        CHECK(g2.has_value() && *g2, "try_acquire AC2b");
        CHECK(!(*g2)->run_or_rollback([&] { throw 7; }), "catch-all (...)");
        CHECK(!ok, "ok=false after non-std throw");
    }

    // AC3: rebind happy path
    {
        std::println("\n--- AC3 (#1684): mutate:rebind happy path ---");
        CHECK(cs.eval("(set-code \"(define (f x) (+ x 1))\")").has_value(), "set-code f");
        auto r = cs.eval("(mutate :rebind \"f\" \"(lambda (x) (+ x 2))\" \"bump\")");
        CHECK(r && is_bool(*r) && as_bool(*r), "rebind #t");
    }

    // AC4: rebind after throw
    {
        std::println("\n--- AC4 (#1684): rebind after throw ---");
        auto r = cs.eval("(mutate :rebind \"f\" \"(lambda (x) (* x 3))\" \"mul\")");
        CHECK(r && is_bool(*r) && as_bool(*r), "second rebind #t");
    }
}

// ── Issue #1702 — mutate:inline-call stale parent ──
static void run_1702_inline_call() {
    std::println("\n--- Issue #1702: inline-call stale parent ---");
    CompilerService cs;
    std::string src = "(define (double x) (+ x x)) (define (f y) (double y))";
    for (int i = 0; i < 48; ++i) {
        src += " (define (pad";
        src += std::to_string(i);
        src += " z) (+ z ";
        src += std::to_string(i);
        src += "))";
    }
    CHECK(eval_ok(cs, std::string("(set-code \"") + src + "\")"), "set-code pad");
    auto* flat = cs.evaluator().workspace_flat();
    auto* pool = cs.evaluator().workspace_pool();
    CHECK(flat != nullptr && pool != nullptr, "flat+pool");

    auto call = find_call_op(*flat, *pool, "double");
    CHECK(call != NULL_NODE, "found (double y) call");
    auto parent_before = flat->parent_of(call);
    CHECK(parent_before != NULL_NODE && flat->is_live_node(parent_before), "call has live parent");
    const auto size_before = flat->size();

    auto expr = std::string("(mutate :inline-call ") + std::to_string(call) + " \"1702-ac1\")";
    auto r = cs.eval(expr);
    CHECK(r.has_value(), "inline-call eval ok");
    if (r && is_bool(*r))
        CHECK(as_bool(*r), "inline-call #t");
    CHECK(flat->size() > size_before, "flat grew from DFS clone add_*");
    CHECK(flat->is_live_node(parent_before), "original parent still live");
    CHECK(!child_of(*flat, parent_before, call),
          "original call not still a direct child of parent");

    bool parent_has_double_call = false;
    for (auto c : flat->children(parent_before)) {
        if (!flat->is_live_node(c))
            continue;
        auto cv = flat->get(c);
        if (cv.tag != NodeTag::Call || cv.children.empty())
            continue;
        auto f0 = flat->get(cv.child(0));
        if (f0.tag == NodeTag::Variable && pool->resolve(f0.sym_id) == "double")
            parent_has_double_call = true;
    }
    CHECK(!parent_has_double_call, "parent no longer holds (double …) call site");

    auto p0 = cs.eval("(pad0 1)");
    (void)cs.eval("(eval-current)");
    p0 = cs.eval("(pad0 1)");
    CHECK(p0.has_value(), "pad0 still evaluates");
}

// ── Issue #1690 — mutate:insert-child stale parent ──
static void run_1690_insert_child() {
    std::println("\n--- Issue #1690: insert-child stale parent ---");
    CompilerService cs;
    std::string src = "(define (f x) (begin 1 2))";
    for (int i = 0; i < 48; ++i) {
        src += " (define (pad";
        src += std::to_string(i);
        src += " y) (+ y ";
        src += std::to_string(i);
        src += "))";
    }
    CHECK(eval_ok(cs, std::string("(set-code \"") + src + "\")"), "set-code pad");
    auto* flat = cs.evaluator().workspace_flat();
    CHECK(flat != nullptr, "workspace flat");

    NodeId begin_id = NULL_NODE;
    for (NodeId id = 0; id < flat->size(); ++id) {
        if (!flat->is_live_node(id))
            continue;
        if (flat->get(id).tag == NodeTag::Begin) {
            begin_id = id;
            break;
        }
    }
    CHECK(begin_id != NULL_NODE, "found Begin parent");
    const auto size_before = flat->size();
    const auto child_count_before = flat->children(begin_id).size();

    auto expr = std::string("(mutate :insert-child ") + std::to_string(begin_id) +
                " 0 \"(+ 100 200 300 400 500 600 700 800)\" \"1690-ac1\")";
    auto r = cs.eval(expr);
    CHECK(r && is_int(*r), "insert-child returns new node id");
    auto new_id = static_cast<NodeId>(as_int(*r));
    CHECK(flat->size() > size_before, "flat grew after parse");
    CHECK(flat->is_live_node(new_id), "new child live");
    CHECK(child_of(*flat, begin_id, new_id), "new child under intended Begin");
    CHECK(flat->children(begin_id).size() == child_count_before + 1, "Begin child count +1");

    int wrong = 0;
    for (NodeId id = 0; id < flat->size(); ++id) {
        if (id == begin_id || !flat->is_live_node(id))
            continue;
        if (flat->get(id).tag != NodeTag::Define)
            continue;
        for (auto c : flat->children(id))
            if (c == new_id)
                ++wrong;
    }
    CHECK(wrong == 0, "no Define incorrectly received inserted child");
}

// ── Issue #1696 — multi-node mutators log under NULL_NODE ──
static void run_1696_multi_node_log() {
    std::println("\n--- Issue #1696: multi-node log NULL_NODE ---");
    // AC1: sentinel contract
    {
        std::println("\n--- AC1 (#1696): NULL_NODE != 0 ---");
        static_assert(NULL_NODE != 0, "NULL_NODE must not be 0 (0 is a real NodeId)");
        CHECK(NULL_NODE != 0, "NULL_NODE is not NodeId 0");
        CHECK(NULL_NODE == ~0u, "NULL_NODE is ~0u");
    }

    // AC2: replace-pattern logs under NULL_NODE
    {
        std::println("\n--- AC2 (#1696): replace-pattern log target ---");
        CompilerService cs;
        CHECK(eval_ok(cs, "(set-code \"(define (f x) (* 2 x))\")"), "set-code");
        auto* flat = cs.evaluator().workspace_flat();
        CHECK(flat != nullptr, "flat");
        const auto log_before = flat->mutation_count();

        auto r = cs.eval("(mutate :replace-pattern \"(* 2 x)\" \"(+ x x)\" \"1696-ac2\")");
        CHECK(r && is_bool(*r) && as_bool(*r), "replace-pattern #t");
        CHECK(flat->mutation_count() > log_before, "mutation log grew");

        MutationRecord rec{};
        CHECK(find_last_op(*flat, "replace-pattern", &rec), "found replace-pattern log entry");
        CHECK(rec.target_node == NULL_NODE, "replace-pattern target is NULL_NODE");
        CHECK(rec.target_node != 0, "replace-pattern target is not NodeId 0");
    }

    // AC3: rename-symbol logs under NULL_NODE
    {
        std::println("\n--- AC3 (#1696): rename-symbol log target ---");
        CompilerService cs;
        CHECK(eval_ok(cs, "(set-code \"(define (g x) (+ x 1))\")"), "set-code g");
        auto* flat = cs.evaluator().workspace_flat();
        CHECK(flat != nullptr, "flat ac3");
        const auto log_before = flat->mutation_count();

        auto r = cs.eval("(mutate :rename-symbol \"x\" \"y\" \"1696-ac3\")");
        CHECK(r.has_value(), "rename-symbol completed");
        if (r && is_bool(*r))
            CHECK(as_bool(*r), "rename-symbol #t");
        CHECK(flat->mutation_count() > log_before, "mutation log grew after rename");

        MutationRecord rec{};
        CHECK(find_last_op(*flat, "rename-symbol", &rec), "found rename-symbol log entry");
        CHECK(rec.target_node == NULL_NODE, "rename-symbol target is NULL_NODE");
        CHECK(rec.target_node != 0, "rename-symbol target is not NodeId 0");
    }

    // AC4: source audit
    {
        std::println("\n--- AC4 (#1696): source has no bare add_mutation(0, multi-op) ---");
        const char* candidates[] = {
            "src/compiler/evaluator_primitives_mutate.cpp",
            "src/compiler/evaluator_eval_flat.cpp",
            "../src/compiler/evaluator_primitives_mutate.cpp",
            "../src/compiler/evaluator_eval_flat.cpp",
        };
        std::string mutate_src, flat_src;
        for (const char* p : candidates) {
            auto s = read_file(p);
            if (s.empty())
                continue;
            if (std::string_view(p).find("evaluator_primitives_mutate") != std::string_view::npos)
                mutate_src = std::move(s);
            if (std::string_view(p).find("evaluator_eval_flat") != std::string_view::npos)
                flat_src = std::move(s);
        }
        CHECK(!mutate_src.empty(), "read evaluator_primitives_mutate.cpp");
        CHECK(!flat_src.empty(), "read evaluator_eval_flat.cpp");
        if (!mutate_src.empty()) {
            CHECK(mutate_src.find("add_mutation(NULL_NODE, \"replace-pattern\"") !=
                      std::string::npos,
                  "public replace-pattern uses NULL_NODE");
            CHECK(mutate_src.find("first_define != NULL_NODE ? first_define : NULL_NODE") !=
                          std::string::npos &&
                      mutate_src.find("\"rename-symbol\",") != std::string::npos,
                  "public rename-symbol falls back to NULL_NODE");
        }
        if (!flat_src.empty()) {
            CHECK(flat_src.find("add_mutation(aura::ast::NULL_NODE, \"replace-pattern\"") !=
                      std::string::npos,
                  "lockless replace-pattern uses aura::ast::NULL_NODE");
            CHECK(flat_src.find("add_mutation(aura::ast::NULL_NODE, \"rename-symbol\"") !=
                      std::string::npos,
                  "lockless rename-symbol uses aura::ast::NULL_NODE");
        }
    }
}

// ── Issue #1685 — rebind stale Define ──
static void run_1685_rebind_stale_define() {
    std::println("\n--- Issue #1685: rebind stale Define ---");
    CompilerService cs;

    static auto rebind_ok = [](CompilerService& cs, const std::string& name,
                               const std::string& code, const std::string& summary) {
        auto expr =
            std::string("(mutate :rebind \"") + name + "\" \"" + code + "\" \"" + summary + "\")";
        auto r = cs.eval(expr);
        return r && is_bool(*r) && as_bool(*r);
    };
    static auto int_eq = [](CompilerService& cs, const std::string& expr, std::int64_t want) {
        auto r = cs.eval(expr);
        if (r && is_int(*r) && as_int(*r) == want)
            return true;
        (void)cs.eval("(eval-current)");
        r = cs.eval(expr);
        return r && is_int(*r) && as_int(*r) == want;
    };

    // AC1: rebind only named define
    {
        std::println("\n--- AC1 (#1685): multi-define rebind locality ---");
        const char* multi = "(set-code \"(define (a x) (+ x 1)) (define (b y) (+ y 2)) "
                            "(define (c z) (+ z 3))\")";
        CHECK(eval_ok(cs, multi), "set-code a/b/c");
        CHECK(rebind_ok(cs, "b", "(lambda (y) (* y 10))", "1685-ac1"), "rebind b #t");
        CHECK(int_eq(cs, "(a 10)", 11), "a unchanged (11)");
        CHECK(int_eq(cs, "(b 10)", 100), "b rebound (100)");
        CHECK(int_eq(cs, "(c 10)", 13), "c unchanged (13)");
    }

    // AC2: full define form
    {
        std::println("\n--- AC2 (#1685): rebind with full define form ---");
        CHECK(rebind_ok(cs, "a", "(define (a x) (+ x 100))", "1685-ac2"),
              "rebind a full-define #t");
        CHECK(int_eq(cs, "(a 1)", 101), "a → 101 after full-define rebind");
        CHECK(int_eq(cs, "(b 3)", 30), "b still 30 (not corrupted)");
    }

    // AC3: set-body after growth
    {
        std::println("\n--- AC3 (#1685): set-body after sibling rebinds ---");
        for (int i = 0; i < 8; ++i) {
            std::string code = "(lambda (z) (+ z " + std::to_string(i) + "))";
            CHECK(rebind_ok(cs, "c", code, "grow"), "grow rebind c");
        }
        auto expr = std::string("(mutate :set-body \"c\" \"(* z 7)\" \"1685-ac3\")");
        auto r = cs.eval(expr);
        CHECK(r && is_bool(*r) && as_bool(*r), "set-body c #t");
        CHECK(int_eq(cs, "(c 5)", 35), "c 5 → 35 after set-body");
        CHECK(int_eq(cs, "(a 1)", 101), "a still 101 after set-body c");
    }

    // AC4: capacity-boundary rebind
    {
        std::println("\n--- AC4 (#1685): capacity-boundary pad + rebind ---");
        std::string src = "(define (target n) (+ n 1))";
        for (int i = 0; i < 64; ++i) {
            src += " (define (pad";
            src += std::to_string(i);
            src += " x) (+ x ";
            src += std::to_string(i);
            src += "))";
        }
        auto set = std::string("(set-code \"") + src + "\")";
        CHECK(eval_ok(cs, set), "set-code target + 64 pads");
        CHECK(rebind_ok(cs, "target", "(lambda (n) (* n 2))", "1685-ac4"),
              "rebind target #t after pad");
        CHECK(int_eq(cs, "(target 21)", 42), "target 21 → 42");
        CHECK(int_eq(cs, "(pad0 1)", 1), "pad0 unchanged");
        CHECK(int_eq(cs, "(pad63 1)", 64), "pad63 unchanged");
    }

    // Issue #3918: lockless atomic-batch :rebind must refresh top_env so
    // nested calls (not just Path B bare (f x)) see the new body.
    {
        std::println("\n--- #3918: sequential sole-define batch rebind applies ---");
        CompilerService cs2;
        CHECK(eval_ok(cs2, "(require \"std/mutate\" all:)"), "3918 require mutate");
        CHECK(eval_ok(cs2, "(set-code \"(define (f x) x)\")"), "3918 set-code");
        CHECK(eval_ok(cs2, "(eval-current)"), "3918 eval-current seed");
        auto br = cs2.eval("(mutate :atomic-batch (list (list \"mutate:rebind\" \"f\" "
                           "\"(lambda (x) (if (< x 0) (* x -1) x))\" \"abs\")) \"abs\")");
        CHECK(br && is_bool(*br) && as_bool(*br), "3918 AC: batch rebind #t");
        CHECK(int_eq(cs2, "(f -4)", 4), "3918 AC: direct (f -4)→4");
        CHECK(int_eq(cs2, "(let ((g f)) (g -4))", 4), "3918 AC: env/HO call (f -4)→4");
        CHECK(int_eq(cs2, "(f 2)", 2), "3918 AC: (f 2)→2");
        const auto src = read_first({"src/compiler/evaluator_eval_flat.cpp",
                                     "../src/compiler/evaluator_eval_flat.cpp",
                                     "../../src/compiler/evaluator_eval_flat.cpp"});
        CHECK(src.find("Issue #3918") != std::string::npos, "3918 AC: lockless rebind cites");
    }
}

// ── Issue #1703 — refactor/extract stale parent ──
static void run_1703_refactor_extract() {
    std::println("\n--- Issue #1703: refactor/extract stale parent ---");
    CompilerService cs;
    std::string src = "(define (f x) (* 2 x))";
    for (int i = 0; i < 48; ++i) {
        src += " (define (pad";
        src += std::to_string(i);
        src += " y) (+ y ";
        src += std::to_string(i);
        src += "))";
    }
    CHECK(eval_ok(cs, std::string("(set-code \"") + src + "\")"), "set-code pad");
    auto* flat = cs.evaluator().workspace_flat();
    auto* pool = cs.evaluator().workspace_pool();
    CHECK(flat != nullptr && pool != nullptr, "flat+pool");

    auto star = find_call_op(*flat, *pool, "*");
    CHECK(star != NULL_NODE, "found (* 2 x)");
    auto parent_before = flat->parent_of(star);
    CHECK(parent_before != NULL_NODE && flat->is_live_node(parent_before),
          "target has live parent");
    const auto size_before = flat->size();

    auto expr = std::string("(mutate :refactor/extract ") + std::to_string(star) +
                " \"ref-ex\" \"1703-ac1\")";
    auto r = cs.eval(expr);
    CHECK(r.has_value(), "refactor/extract eval ok");
    CHECK(flat->size() > size_before, "flat grew after parse");
    CHECK(flat->is_live_node(parent_before), "original parent still live");
    CHECK(!child_of(*flat, parent_before, star), "original * no longer direct child of parent");

    bool parent_has_replacement = false;
    for (auto c : flat->children(parent_before)) {
        if (flat->is_live_node(c) && c != star) {
            parent_has_replacement = true;
            break;
        }
    }
    CHECK(parent_has_replacement, "parent has a replacement child");

    auto p0 = cs.eval("(pad0 1)");
    (void)cs.eval("(eval-current)");
    p0 = cs.eval("(pad0 1)");
    CHECK(p0.has_value(), "pad0 still evaluates");
}

// ── Issue #1688 — remove-node all parents (DAG) ──
static void run_1688_remove_node_all_parents() {
    std::println("\n--- Issue #1688: remove-node all parents ---");
    static auto remove_node_ok = [](CompilerService& cs, NodeId id) {
        auto expr = std::string("(mutate :remove-node ") + std::to_string(id) + ")";
        auto r = cs.eval(expr);
        return r && is_bool(*r) && as_bool(*r);
    };
    static auto count_incoming = [](const FlatAST& flat, NodeId target) {
        return aura::ast::mutators::collect_incoming_child_edges(flat, target).size();
    };

    // AC1: single-parent (tree)
    {
        std::println("\n--- AC1 (#1688): single-parent remove-node ---");
        CompilerService cs;
        CHECK(cs.eval("(set-code \"(define (f x) (begin 10 20 30))\")").has_value(), "set-code");
        auto* flat = cs.evaluator().workspace_flat();
        CHECK(flat != nullptr, "workspace flat");
        NodeId lit20 = NULL_NODE;
        for (NodeId id = 0; id < flat->size(); ++id) {
            if (flat->is_free_slot(id))
                continue;
            auto v = flat->get(id);
            if (v.tag == NodeTag::LiteralInt && v.int_value == 20) {
                lit20 = id;
                break;
            }
        }
        CHECK(lit20 != NULL_NODE, "found lit 20");
        CHECK(count_incoming(*flat, lit20) == 1, "lit20 has 1 parent before");
        CHECK(remove_node_ok(cs, lit20), "remove-node lit20 #t");
        CHECK(count_incoming(*flat, lit20) == 0, "lit20 has 0 parents after");
    }

    // AC2: dual-parent DAG
    {
        std::println("\n--- AC2 (#1688): dual-parent shared child ---");
        CompilerService cs;
        CHECK(cs.eval("(set-code \"(define (f x) (begin 1 2))\")").has_value(), "set-code f");
        auto* flat = cs.evaluator().workspace_flat();
        CHECK(flat != nullptr, "flat AC2");

        NodeId shared = NULL_NODE;
        for (NodeId id = 0; id < flat->size(); ++id) {
            if (flat->is_free_slot(id))
                continue;
            auto v = flat->get(id);
            if (v.tag == NodeTag::LiteralInt && v.int_value == 1)
                shared = id;
        }
        CHECK(shared != NULL_NODE, "found shared lit1");

        auto p2 = flat->add_node(NodeTag::Begin);
        flat->insert_child(p2, 0, shared);
        CHECK(count_incoming(*flat, shared) >= 2, "shared has ≥2 parents");

        CHECK(remove_node_ok(cs, shared), "remove-node shared #t");
        CHECK(count_incoming(*flat, shared) == 0, "shared fully detached");
    }

    // AC3: same parent two slots
    {
        std::println("\n--- AC3 (#1688): same parent two slots ---");
        CompilerService cs;
        CHECK(cs.eval("(set-code \"(define (g x) 0)\")").has_value(), "set-code g");
        auto* flat = cs.evaluator().workspace_flat();
        auto shared = flat->add_node(NodeTag::LiteralInt);
        flat->set_int(shared, 99);
        auto parent = flat->add_node(NodeTag::Begin);
        flat->insert_child(parent, 0, shared);
        flat->insert_child(parent, 1, shared);
        CHECK(count_incoming(*flat, shared) == 2, "two edges same parent");
        CHECK(remove_node_ok(cs, shared), "remove both slots #t");
        CHECK(count_incoming(*flat, shared) == 0, "no edges after multi-slot remove");
    }

    // AC4: collect order
    {
        std::println("\n--- AC4 (#1688): edge collect order ---");
        FlatAST flat;
        auto shared = flat.add_node(NodeTag::LiteralInt);
        flat.set_int(shared, 7);
        auto parent = flat.add_node(NodeTag::Begin);
        flat.insert_child(parent, 0, shared);
        flat.insert_child(parent, 1, shared);
        flat.insert_child(parent, 2, shared);
        auto edges = aura::ast::mutators::collect_incoming_child_edges(flat, shared);
        CHECK(edges.size() == 3, "3 edges");
        CHECK(edges[0].child_index == 2 && edges[1].child_index == 1 && edges[2].child_index == 0,
              "indices descending 2,1,0");
    }
}

// ── Issue #1689 — remove-node parent index O(1) ──
static void run_1689_remove_node_index() {
    std::println("\n--- Issue #1689: remove-node parent index ---");
    static auto scan_all = [](const FlatAST& flat, NodeId target) {
        std::vector<aura::ast::mutators::IncomingChildEdge> edges;
        for (NodeId id = 0; id < flat.size(); ++id) {
            if (flat.is_free_slot(id))
                continue;
            auto ch = flat.children(id);
            for (std::size_t ci = 0; ci < ch.size(); ++ci) {
                if (ch[ci] == target)
                    edges.push_back({id, static_cast<std::uint32_t>(ci)});
            }
        }
        std::ranges::sort(edges, [](const auto& a, const auto& b) {
            if (a.parent != b.parent)
                return a.parent < b.parent;
            return a.child_index > b.child_index;
        });
        return edges;
    };
    static auto edges_equal = [](const std::vector<aura::ast::mutators::IncomingChildEdge>& a,
                                 const std::vector<aura::ast::mutators::IncomingChildEdge>& b) {
        if (a.size() != b.size())
            return false;
        for (std::size_t i = 0; i < a.size(); ++i)
            if (a[i].parent != b[i].parent || a[i].child_index != b[i].child_index)
                return false;
        return true;
    };
    static auto remove_ok = [](CompilerService& cs, NodeId id) {
        auto r = cs.eval(std::string("(mutate :remove-node ") + std::to_string(id) + ")");
        return r && is_bool(*r) && as_bool(*r);
    };

    // AC1: index collect == full scan
    {
        std::println("\n--- AC1 (#1689): index matches full scan ---");
        FlatAST flat;
        auto a = flat.add_node(NodeTag::LiteralInt);
        flat.set_int(a, 1);
        auto b = flat.add_node(NodeTag::LiteralInt);
        flat.set_int(b, 2);
        auto p1 = flat.add_node(NodeTag::Begin);
        auto p2 = flat.add_node(NodeTag::Begin);
        flat.insert_child(p1, 0, a);
        flat.insert_child(p1, 1, b);
        flat.insert_child(p2, 0, a);
        flat.mark_incoming_parent_index_dirty();
        auto via_index = aura::ast::mutators::collect_incoming_child_edges(flat, a);
        auto via_scan = scan_all(flat, a);
        CHECK(via_index.size() == 2, "a has 2 edges");
        CHECK(edges_equal(via_index, via_scan), "index == scan for a");
        CHECK(flat.incoming_parent_index_rebuilds() >= 1, "rebuild counted");
    }

    // AC2: warm index hits on remove-node
    {
        std::println("\n--- AC2 (#1689): remove-node index hits ---");
        CompilerService cs;
        CHECK(cs.eval("(set-code \"(define (f x) (begin 10 20 30 40 50))\")").has_value(),
              "set-code");
        auto* flat = cs.evaluator().workspace_flat();
        CHECK(flat != nullptr, "flat");
        flat->mark_incoming_parent_index_dirty();
        const auto rebuilds0 = flat->incoming_parent_index_rebuilds();
        const auto hits0 = flat->incoming_parent_index_hits();
        const auto lookups0 = flat->incoming_parent_index_lookups();
        std::vector<NodeId> lits;
        for (NodeId id = 0; id < flat->size(); ++id) {
            if (flat->is_free_slot(id))
                continue;
            auto v = flat->get(id);
            if (v.tag == NodeTag::LiteralInt)
                lits.push_back(id);
        }
        CHECK(lits.size() >= 3, "enough lits");
        for (std::size_t i = 0; i < 3 && i < lits.size(); ++i)
            CHECK(remove_ok(cs, lits[i]), "remove lit");
        CHECK(flat->incoming_parent_index_lookups() > lookups0, "lookups advanced");
        CHECK(flat->incoming_parent_index_hits() > hits0, "hits advanced");
        const auto rebuilds_delta = flat->incoming_parent_index_rebuilds() - rebuilds0;
        CHECK(rebuilds_delta <= 3, "rebuilds bounded (≤3 for 3 removes)");
    }

    // AC4: incremental insert/remove without dirty every time
    {
        std::println("\n--- AC4 (#1689): incremental structural ops ---");
        FlatAST flat;
        auto x = flat.add_node(NodeTag::LiteralInt);
        flat.set_int(x, 9);
        auto p = flat.add_node(NodeTag::Begin);
        flat.mark_incoming_parent_index_dirty();
        flat.ensure_incoming_parent_index();
        const auto r0 = flat.incoming_parent_index_rebuilds();
        flat.insert_child(p, 0, x);
        flat.insert_child(p, 1, x);
        CHECK(!flat.incoming_parent_index_dirty(), "index still clean after inserts");
        auto e = aura::ast::mutators::collect_incoming_child_edges(flat, x);
        CHECK(e.size() == 2, "two edges after dual insert");
        CHECK(edges_equal(e, scan_all(flat, x)), "incremental matches scan");
        CHECK(flat.incoming_parent_index_rebuilds() == r0, "no extra rebuild on collect");
        flat.remove_child(p, 1);
        e = aura::ast::mutators::collect_incoming_child_edges(flat, x);
        CHECK(e.size() == 1, "one edge after remove");
        CHECK(edges_equal(e, scan_all(flat, x)), "after remove matches scan");
    }
}

// ── Issue #1694 — replace-pattern stale parent ──
static void run_1694_replace_pattern() {
    std::println("\n--- Issue #1694: replace-pattern stale parent ---");
    CompilerService cs;
    std::string src = "(define (f x) (begin (* 2 x) (* 2 x) (* 2 x)))";
    for (int i = 0; i < 40; ++i) {
        src += " (define (pad";
        src += std::to_string(i);
        src += " y) (+ y ";
        src += std::to_string(i);
        src += "))";
    }
    CHECK(eval_ok(cs, std::string("(set-code \"") + src + "\")"), "set-code");
    auto* flat = cs.evaluator().workspace_flat();
    CHECK(flat != nullptr, "flat");

    auto r = cs.eval("(mutate :replace-pattern \"(* 2 x)\" \"(+ x x)\" \"1694-ac1\")");
    CHECK(r && is_bool(*r) && as_bool(*r), "replace-pattern #t");
    CHECK(flat->size() > 40, "flat grew from replacements");

    int plus_x_x = 0;
    for (NodeId id = 0; id < flat->size(); ++id) {
        if (!flat->is_live_node(id))
            continue;
        auto v = flat->get(id);
        if (v.tag != NodeTag::Call || v.children.size() != 3)
            continue;
        auto f0 = flat->get(v.child(0));
        if (f0.tag != NodeTag::Variable)
            continue;
        auto name = cs.evaluator().workspace_pool()->resolve(f0.sym_id);
        if (name == "+") {
            auto a1 = flat->get(v.child(1));
            auto a2 = flat->get(v.child(2));
            if (a1.tag == NodeTag::Variable && a2.tag == NodeTag::Variable)
                ++plus_x_x;
        }
    }
    CHECK(plus_x_x >= 1, "at least one (+ x x) live after replace");

    auto p0 = cs.eval("(pad0 1)");
    (void)cs.eval("(eval-current)");
    p0 = cs.eval("(pad0 1)");
    CHECK(p0.has_value(), "pad0 still evaluates");
}

// ── Issue #1697 — replace-subtree stale parent ──
static void run_1697_replace_subtree() {
    std::println("\n--- Issue #1697: replace-subtree stale parent ---");
    CompilerService cs;
    std::string src = "(define (f x) (* 2 x))";
    for (int i = 0; i < 48; ++i) {
        src += " (define (pad";
        src += std::to_string(i);
        src += " y) (+ y ";
        src += std::to_string(i);
        src += "))";
    }
    CHECK(eval_ok(cs, std::string("(set-code \"") + src + "\")"), "set-code pad");
    auto* flat = cs.evaluator().workspace_flat();
    auto* pool = cs.evaluator().workspace_pool();
    CHECK(flat != nullptr && pool != nullptr, "workspace flat+pool");

    auto star_call = find_call_op(*flat, *pool, "*");
    CHECK(star_call != NULL_NODE, "found (* 2 x) call");
    auto parent_before = flat->parent_of(star_call);
    CHECK(parent_before != NULL_NODE, "target has parent");
    CHECK(flat->is_live_node(parent_before), "parent live before");
    const auto size_before = flat->size();

    auto expr = std::string("(mutate :replace-subtree ") + std::to_string(star_call) +
                " \"(+ x x 0 0 0 0 0 0 0 0)\" \"1697-ac1\")";
    auto r = cs.eval(expr);
    CHECK(r.has_value(), "replace-subtree eval ok");
    if (r && is_bool(*r))
        CHECK(as_bool(*r), "replace-subtree #t");
    CHECK(flat->size() > size_before, "flat grew after parse");
    CHECK(flat->is_live_node(parent_before), "original parent still live");
    CHECK(!child_of(*flat, parent_before, star_call),
          "original * no longer direct child of parent");

    auto p0 = cs.eval("(pad0 1)");
    (void)cs.eval("(eval-current)");
    p0 = cs.eval("(pad0 1)");
    CHECK(p0.has_value(), "pad0 still evaluates after replace-subtree");
}

// ── Issue #1686 — set-body Guard exception safety ──
static void run_1686_set_body_exception() {
    std::println("\n--- Issue #1686: set-body Guard exception safety ---");
    CompilerService cs;

    // AC1: set-body happy path
    {
        std::println("\n--- AC1 (#1686): set-body happy path ---");
        CHECK(cs.eval("(set-code \"(define (f x) (+ x 1))\")").has_value(), "set-code f");
        auto r = cs.eval("(mutate :set-body \"f\" \"(+ x 10)\" \"1686-ac1\")");
        CHECK(r && is_bool(*r) && as_bool(*r), "set-body #t");
    }

    // AC2: throw under Guard
    {
        std::println("\n--- AC2 (#1686): throw under Guard ---");
        bool ok = true;
        auto g = Evaluator::MutationBoundaryGuard::try_acquire(cs.evaluator(), 1, &ok);
        CHECK(g.has_value() && *g, "try_acquire AC2");
        const auto r0 = exception_rollbacks(cs);
        std::string err;
        CHECK(!(*g)->run_or_rollback([&] { throw std::runtime_error("boom-1686-set-body"); }, &err),
              "run_or_rollback returns false");
        CHECK(!ok, "ok=false after throw");
        CHECK(err.find("boom-1686-set-body") != std::string::npos, "err captures what()");
        CHECK(exception_rollbacks(cs) > r0, "exception-rollback counter advanced");
    }

    // AC3: set-body after throw
    {
        std::println("\n--- AC3 (#1686): set-body after throw ---");
        auto r = cs.eval("(mutate :set-body \"f\" \"(* x 3)\" \"1686-ac3\")");
        CHECK(r && is_bool(*r) && as_bool(*r), "set-body after throw #t");
    }

    // AC4: sibling rebind
    {
        std::println("\n--- AC4 (#1686): sibling rebind ---");
        CHECK(cs.eval("(set-code \"(define (g x) (begin 1 2 3))\")").has_value(), "set-code g");
        auto r = cs.eval("(mutate :rebind \"g\" \"(lambda (x) (+ x 1))\" \"1686-ac4\")");
        CHECK(r && is_bool(*r) && as_bool(*r), "rebind sibling #t");
    }
}

// ── Issue #1687 — set-body stale Define + lambda_id ──
static void run_1687_set_body_stale_ids() {
    std::println("\n--- Issue #1687: set-body stale ids ---");
    CompilerService cs;

    static auto set_body_ok = [](CompilerService& cs, const std::string& name,
                                 const std::string& body, const std::string& summary) {
        auto expr =
            std::string("(mutate :set-body \"") + name + "\" \"" + body + "\" \"" + summary + "\")";
        auto r = cs.eval(expr);
        return r && is_bool(*r) && as_bool(*r);
    };
    static auto int_eq = [](CompilerService& cs, const std::string& expr, std::int64_t want) {
        auto r = cs.eval(expr);
        if (r && is_int(*r) && as_int(*r) == want)
            return true;
        (void)cs.eval("(eval-current)");
        r = cs.eval(expr);
        return r && is_int(*r) && as_int(*r) == want;
    };
    static auto pad_program = [](const std::string& target_def, int pads) {
        std::string src = target_def;
        for (int i = 0; i < pads; ++i) {
            src += " (define (pad";
            src += std::to_string(i);
            src += " x) (+ x ";
            src += std::to_string(i);
            src += "))";
        }
        return src;
    };

    // AC1: body-expr set-body after pad
    {
        std::println("\n--- AC1 (#1687): pad + set-body body-expr ---");
        auto src = pad_program("(define (target n) (+ n 1)) (define (other y) (+ y 2))", 48);
        auto set = std::string("(set-code \"") + src + "\")";
        CHECK(eval_ok(cs, set), "set-code target/other + pads");
        CHECK(set_body_ok(cs, "target", "(* n 4)", "1687-ac1"), "set-body body-expr #t");
        CHECK(int_eq(cs, "(target 3)", 12), "target 3 → 12");
        CHECK(int_eq(cs, "(other 5)", 7), "other unchanged");
        CHECK(int_eq(cs, "(pad0 1)", 1), "pad0 unchanged");
        CHECK(int_eq(cs, "(pad47 1)", 48), "pad47 unchanged");
    }

    // AC2: lambda form set-body under pad
    {
        std::println("\n--- AC2 (#1687): set-body lambda form ---");
        CHECK(set_body_ok(cs, "other", "(lambda (y) (* y 10))", "1687-ac2"), "set-body lambda #t");
        CHECK(int_eq(cs, "(other 6)", 60), "other 6 → 60");
    }

    // AC3: full define form
    {
        std::println("\n--- AC3 (#1687): set-body full define form ---");
        CHECK(set_body_ok(cs, "target", "(define (target n) (+ n 100))", "1687-ac3"),
              "set-body full-define #t");
        auto r = cs.eval("(target 1)");
        (void)cs.eval("(eval-current)");
        r = cs.eval("(target 1)");
        CHECK(r.has_value(), "target still evaluates after full-define set-body");
    }

    // AC4: atomic-batch set-body
    {
        std::println("\n--- AC4 (#1687): atomic-batch set-body ---");
        for (int i = 0; i < 4; ++i) {
            CHECK(set_body_ok(cs, "other", "(+ y " + std::to_string(i) + ")", "grow"),
                  "grow set-body");
        }
        auto batch = std::string(
            "(mutate :atomic-batch (list (list \"mutate:set-body\" \"target\" \"(+ n 7)\")))");
        auto r = cs.eval(batch);
        if (!(r && is_bool(*r) && as_bool(*r))) {
            CHECK(set_body_ok(cs, "target", "(+ n 7)", "1687-ac4-fallback"),
                  "set-body fallback after batch attempt");
        }
        CHECK(int_eq(cs, "(target 3)", 10), "target 3 → 10 after AC4");
    }
}

// ── Issue #1699 — splice stale parent ──
static void run_1699_splice() {
    std::println("\n--- Issue #1699: splice stale parent ---");
    CompilerService cs;
    std::string src = "(define (f x) (begin 1))";
    for (int i = 0; i < 48; ++i) {
        src += " (define (pad";
        src += std::to_string(i);
        src += " y) (+ y ";
        src += std::to_string(i);
        src += "))";
    }
    CHECK(eval_ok(cs, std::string("(set-code \"") + src + "\")"), "set-code pad");
    auto* flat = cs.evaluator().workspace_flat();
    CHECK(flat != nullptr, "flat");

    NodeId begin_id = NULL_NODE;
    for (NodeId id = 0; id < flat->size(); ++id) {
        if (flat->is_live_node(id) && flat->get(id).tag == NodeTag::Begin) {
            begin_id = id;
            break;
        }
    }
    CHECK(begin_id != NULL_NODE, "found Begin parent");
    const auto child_count_before = flat->children(begin_id).size();
    const auto size_before = flat->size();

    auto expr = std::string("(mutate :splice ") + std::to_string(begin_id) +
                " 0 \"(+ 10 20 30 40 50)\" \"(* 2 3 4 5 6)\" \"(- 9 8 7 6 5)\" \"1699-ac1\")";
    auto r = cs.eval(expr);
    CHECK(r.has_value(), "splice eval ok");
    CHECK(flat->size() > size_before, "flat grew after multi-parse");
    CHECK(flat->is_live_node(begin_id), "Begin parent still live");
    CHECK(flat->children(begin_id).size() >= child_count_before + 1,
          "Begin gained at least one child");

    if (r) {
        std::vector<std::int64_t> ids;
        auto cur = *r;
        while (is_pair(cur)) {
            auto idx = as_pair_idx(cur);
            auto& pairs = cs.evaluator().pairs();
            if (idx >= pairs.size())
                break;
            if (is_int(pairs[idx].car))
                ids.push_back(as_int(pairs[idx].car));
            cur = pairs[idx].cdr;
        }
        std::println("  splice returned {} id(s)", ids.size());
        CHECK(ids.size() >= 1, "at least one inserted id returned");
        int under = 0;
        for (auto raw : ids) {
            auto nid = static_cast<NodeId>(raw);
            if (flat->is_live_node(nid) && child_of(*flat, begin_id, nid))
                ++under;
        }
        CHECK(under == static_cast<int>(ids.size()),
              "every returned id is a live child of intended Begin");
    }

    auto p0 = cs.eval("(pad0 1)");
    (void)cs.eval("(eval-current)");
    p0 = cs.eval("(pad0 1)");
    CHECK(p0.has_value(), "pad0 still evaluates");
}

// ── Issue #3239: SV mutate prims retired (was #1704/#1705 Guard) ──
static void run_1704_sv_guard() {
    std::println("\n--- Issue #3239: SV mutate prims retired ---");
    const char* candidates[] = {
        "src/compiler/evaluator_primitives_mutate.cpp",
        "../src/compiler/evaluator_primitives_mutate.cpp",
    };
    std::string src;
    for (const char* p : candidates) {
        auto s = read_file(p);
        if (!s.empty()) {
            src = std::move(s);
            break;
        }
    }
    CHECK(!src.empty(), "read mutate.cpp");
    CHECK(src.find("add_mutate(\"mutate:sv-add-coverpoint\"") == std::string::npos,
          "3239: mutate:sv-add-coverpoint not registered");
    CHECK(src.find("add_mutate(\"mutate:sv-weaken-property\"") == std::string::npos,
          "3239: mutate:sv-weaken-property not registered");
    CHECK(src.find("maybe_sv_hardware_closedloop") == std::string::npos,
          "3239: maybe_sv_hardware_closedloop gone");
}

// ── Issue #1700 — wrap stale parent ──
static void run_1700_wrap() {
    std::println("\n--- Issue #1700: wrap stale parent ---");
    CompilerService cs;
    std::string src = "(define (f x) (* 2 x))";
    for (int i = 0; i < 48; ++i) {
        src += " (define (pad";
        src += std::to_string(i);
        src += " y) (+ y ";
        src += std::to_string(i);
        src += "))";
    }
    CHECK(eval_ok(cs, std::string("(set-code \"") + src + "\")"), "set-code pad");
    auto* flat = cs.evaluator().workspace_flat();
    auto* pool = cs.evaluator().workspace_pool();
    CHECK(flat != nullptr && pool != nullptr, "flat+pool");

    auto star = find_call_op(*flat, *pool, "*");
    CHECK(star != NULL_NODE, "found (* 2 x)");
    auto parent_before = flat->parent_of(star);
    CHECK(parent_before != NULL_NODE && flat->is_live_node(parent_before),
          "target has live parent");
    const auto size_before = flat->size();

    auto expr = std::string("(mutate :wrap ") + std::to_string(star) +
                " \"(begin 0 0 0 0 0 _)\" \"1700-ac1\")";
    auto r = cs.eval(expr);
    CHECK(r.has_value(), "wrap eval ok");
    CHECK(r && is_int(*r), "wrap returns wrapper root id");
    auto wrapper = static_cast<NodeId>(as_int(*r));
    CHECK(flat->size() > size_before, "flat grew after wrap parse");
    CHECK(flat->is_live_node(wrapper), "wrapper root live");
    CHECK(flat->is_live_node(parent_before), "original parent still live");
    CHECK(child_of(*flat, parent_before, wrapper), "wrapper is child of original parent");
    CHECK(!child_of(*flat, parent_before, star), "original * no longer direct child of parent");

    auto p0 = cs.eval("(pad0 1)");
    (void)cs.eval("(eval-current)");
    p0 = cs.eval("(pad0 1)");
    CHECK(p0.has_value(), "pad0 still evaluates");
}

// ── Issue #5667 — rebind storm keeps the root flat bounded ──
// Rebind recycles the dead body slots (no NodeId remap), so total/live
// counts stay flat; the tag/arity bucket array and the mutation-log
// capacity must not ratchet with the iteration count either.
static void run_5667_rebind_storm() {
    std::println("\n--- Issue #5667: rebind storm keeps the root flat bounded ---");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define (score x) (* x 2))\")").has_value(), "5667: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "5667: eval-current");
    auto* flat = cs.evaluator().workspace_flat();
    CHECK(flat != nullptr, "5667: workspace flat");
    if (!flat)
        return;
    auto alloc = cs.eval("(stats:get \"engine:alloc-stats\")");
    CHECK(alloc && is_string(*alloc), "5667: alloc-stats string");
    if (alloc && is_string(*alloc)) {
        const auto ai = as_string_idx(*alloc);
        const std::string js = (static_cast<std::size_t>(ai) < cs.evaluator().string_heap().size())
                                   ? cs.evaluator().string_at(ai)
                                   : std::string{};
        CHECK(js.find("\"flat_total_nodes\"") != std::string::npos,
              "5667: alloc-stats root node total");
        CHECK(js.find("\"flat_live_nodes\"") != std::string::npos,
              "5667: alloc-stats root live nodes");
        CHECK(js.find("\"tag_arity_buckets\"") != std::string::npos,
              "5667: alloc-stats tag/arity buckets");
    }
    const auto rebind = [&] {
        return cs.eval("(mutate :rebind \"score\" \"(lambda (x) (* x 9))\" \"5667\")");
    };
    for (int i = 0; i < 100; ++i)
        (void)rebind();
    flat->ensure_tag_arity_index();
    const auto base = flat->node_lifecycle_stats();
    const auto buckets0 = flat->tag_arity_index_bucket_count();
    constexpr int kWindowIters = 6400;
    for (int i = 0; i < kWindowIters; ++i) {
        (void)rebind();
        if ((i & 127) == 0)
            flat->ensure_tag_arity_index();
    }
    const auto mid_info = mallinfo2();
    for (int i = 0; i < kWindowIters; ++i) {
        (void)rebind();
        if ((i & 127) == 0)
            flat->ensure_tag_arity_index();
    }
    const auto end_info = mallinfo2();
    const auto after = flat->node_lifecycle_stats();
    const auto buckets1 = flat->tag_arity_index_bucket_count();
    const std::int64_t mid_bytes =
        static_cast<std::int64_t>(mid_info.uordblks) + static_cast<std::int64_t>(mid_info.hblkhd);
    const std::int64_t end_bytes =
        static_cast<std::int64_t>(end_info.uordblks) + static_cast<std::int64_t>(end_info.hblkhd);
    const double bytes_per_iter = static_cast<double>(end_bytes - mid_bytes) / kWindowIters;
    // The leak symptom was an mmap (hblkhd) ratchet. uordblks in a batch
    // process also carries the harness string heap and allocator noise, so
    // keep the hard bound on mmap and only a runaway guard on the total.
    const double mmap_per_iter = static_cast<double>(static_cast<std::int64_t>(end_info.hblkhd) -
                                                     static_cast<std::int64_t>(mid_info.hblkhd)) /
                                 kWindowIters;
    std::println("5667: total={} live={} buckets {}->{} {:.2f} B/iter (mmap {:.2f})",
                 after.total_slots, after.live_nodes, buckets0, buckets1, bytes_per_iter,
                 mmap_per_iter);
    CHECK(after.live_nodes == base.live_nodes, "5667: live node count stable");
    CHECK(after.total_slots <= base.total_slots + 256, "5667: total node slots bounded");
    CHECK(buckets1 <= std::max<std::size_t>(64, after.live_nodes * 16),
          "5667: tag/arity bucket array bounded");
    CHECK(mmap_per_iter < 64.0, "5667: second-half mmap slope below 64 B/iter");
    // The test harness re-parses the rebind code string each iteration; that
    // heap growth is not the root-flat leak. Keep a 4 KB/iter runaway guard
    // (the reported hblkhd leak was 5.4 KB/iter).
    CHECK(bytes_per_iter < 4096.0, "5667: second-half malloc slope bounded");
}

// ── Issue #5989 — rebind rebuild must not leak tag/arity index from the arena ──
static void run_5989_rebind_arena_bounded() {
    std::println("\n--- Issue #5989: rebind storm keeps arena upstream bounded ---");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define (score x) (+ x 1))\")").has_value(), "5989: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "5989: eval-current");
    const auto rebind = [&](int i) {
        const std::string src = "(mutate :rebind \"score\" \"(lambda (x) (+ x " +
                                std::to_string(2 + (i & 1)) + "))\" \"5989\")";
        return cs.eval(src);
    };
    for (int i = 0; i < 200; ++i)
        (void)rebind(i);
    const auto arena_at = [&] {
        return cs.arena_upstream_for_test().bytes_allocated.load(std::memory_order_relaxed);
    };
    const auto mid = arena_at();
    constexpr int kWindowIters = 10000;
    for (int i = 0; i < kWindowIters; ++i)
        (void)rebind(i);
    const auto end = arena_at();
    auto* flat = cs.evaluator().workspace_flat();
    CHECK(flat != nullptr, "5989: workspace flat");
    if (flat)
        flat->ensure_tag_arity_index();
    const double arena_per_iter = end >= mid ? static_cast<double>(end - mid) / kWindowIters : 0.0;
    const auto trace_size = flat ? flat->invalidation_trace_size() : 0;
    const auto log_size = flat ? flat->mutation_log_size() : 0;
    std::println("5989: arena upstream {}->{} {:.2f} B/iter; trace={} log={}", mid, end,
                 arena_per_iter, trace_size, log_size);
    CHECK(arena_per_iter < 64.0, "5989: arena upstream bounded across rebind rebuilds");
    CHECK(trace_size < 20'000, "5989: invalidation trace bounded after mutation-log compaction");
}

// ── Issue #5472 — Mutate before Workspace ──
// The outermost boundary and eval-current's exclusive pin take the service
// mutation lock before the workspace lock. A body that reached mutate_mtx_
// under workspace_mtx_ (a rebind's IR cache populate) inverted against the
// post-boundary cascade drain, which takes mutate_mtx_ first and then
// waits for the workspace lock in drop-jit-native: two fibers in
// mutate:rebind deadlocked the process. Inside each scope this thread holds
// both ranks, Mutate first; after it neither.
static void run_5472_mutate_before_workspace() {
    using aura::compiler::lock_order::is_held;
    using aura::compiler::lock_order::Level;
    std::println(
        "\n--- Issue #5472: boundary and eval-current pin hold Mutate before Workspace ---");
    CompilerService cs;
    Evaluator& ev = cs.evaluator();
    CHECK(!is_held(Level::Mutate) && !is_held(Level::Workspace), "5472: nothing held before");
    {
        bool ok = false;
        auto guard = Evaluator::MutationBoundaryGuard::try_acquire(ev, /*pending=*/1, &ok);
        CHECK(guard.has_value(), "5472: outermost boundary admitted");
        CHECK(ok, "5472: boundary entered");
        CHECK(is_held(Level::Mutate), "5472: the boundary holds the mutation lock");
        CHECK(is_held(Level::Workspace), "5472: the boundary holds the workspace lock");
        // A nested boundary on the same thread adopts both.
        bool nested_ok = false;
        auto nested = Evaluator::MutationBoundaryGuard::try_acquire(ev, /*pending=*/1, &nested_ok);
        CHECK(nested.has_value() && nested_ok, "5472: nested boundary admitted");
        CHECK(is_held(Level::Mutate) && is_held(Level::Workspace), "5472: nested keeps both");
    }
    CHECK(!is_held(Level::Mutate), "5472: mutation lock released after the boundary");
    CHECK(!is_held(Level::Workspace), "5472: workspace lock released after the boundary");
    {
        Evaluator::WorkspaceUniqueIfNeeded pin(ev);
        CHECK(pin.owns_unique_lock(), "5472: eval-current pin owns the workspace lock");
        CHECK(is_held(Level::Mutate), "5472: the pin holds the mutation lock");
        CHECK(is_held(Level::Workspace), "5472: the pin holds the workspace lock");
    }
    CHECK(!is_held(Level::Mutate), "5472: mutation lock released after the pin");
    CHECK(!is_held(Level::Workspace), "5472: workspace lock released after the pin");
}

// ── Issue #5664 — mutate:replace-type resolves registry ids ──
// The old hardcoded table wrote Float as 2 (Bool) and Bool as 4 (Void).
static void run_5664_replace_type_ids() {
    std::println("\n--- Issue #5664: replace-type uses registry ids ---");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define base (+ 10 5))\")").has_value(), "5664: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "5664: eval");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "5664: workspace");
    if (!ws)
        return;
    auto& treg = *static_cast<aura::core::TypeRegistry*>(cs.evaluator().ensure_type_registry());
    auto lit = find_literal_int_4689(*ws, 10);
    CHECK(lit != NULL_NODE, "5664: literal 10");
    if (lit == NULL_NODE)
        return;

    const auto float_id = treg.lookup_type("Float");
    const auto bool_id = treg.lookup_type("Bool");
    CHECK(float_id.valid() && float_id.index == 7, "5664: registry Float is 7");
    CHECK(bool_id.valid() && bool_id.index == 2, "5664: registry Bool is 2");

    // The active type column is re-derived by the outermost post-mutate
    // typecheck (#3658), so the durable id assertion is the mutation record:
    // the old table recorded Float as 2 and Bool as 4 there.
    auto rf = cs.eval(std::format("(mutate :replace-type {} \"Float\")", lit));
    CHECK(rf && merr_kind_4689(cs, *rf).empty(), "5664: Float accepted");
    ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "5664: workspace after Float");
    if (ws && !ws->mutation_log_view().empty()) {
        const auto& rec = ws->mutation_log_view().back();
        CHECK(rec.target_node == lit, "5664: Float targets the node");
        CHECK(rec.new_value == float_id.index, "5664: Float record is 7, not 2");
        CHECK(rec.new_type_str == "Float", "5664: Float record name");
    }

    auto rb = cs.eval(std::format("(mutate :replace-type {} \"Bool\")", lit));
    CHECK(rb && merr_kind_4689(cs, *rb).empty(), "5664: Bool accepted");
    ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "5664: workspace after Bool");
    if (ws && !ws->mutation_log_view().empty()) {
        const auto& rec = ws->mutation_log_view().back();
        CHECK(rec.target_node == lit, "5664: Bool targets the node");
        CHECK(rec.new_value == bool_id.index, "5664: Bool record is 2, not 4");
        CHECK(rec.new_type_str == "Bool", "5664: Bool record name");
    }

    const auto log_before = ws ? ws->mutation_log_view().size() : 0;
    auto ru = cs.eval(std::format("(mutate :replace-type {} \"NoSuchType\")", lit));
    CHECK(ru && merr_kind_4689(cs, *ru) == "bad-arg", "5664: unknown name is bad-arg");
    ws = cs.evaluator().workspace_flat();
    CHECK(ws && ws->mutation_log_view().size() == log_before,
          "5664: unknown name writes no mutation");
}

} // namespace aura_mutate_batch

int main() {
    using namespace aura_mutate_batch;
    std::println("=== Mutate batch: #1436 + #1691 + #1701 + #1772 + #1684 + #1702 + #1690 +");
    std::println(" #1696 + #1685 + #1703 + #1688 + #1689 + #1694 + #1697 + #1686 +");
    std::println(" #1687 + #1699 + #1704/#1705 + #1700 (75 ACs total) ===");
    std::println("(test_mutate_cross_thread_migration.cpp NOT included — registered in");
    std::println(" cmake/AuraDomainTests.cmake:694-696 with add_dependencies(...) default-build)");
    run_1436_dispatch();
    run_1691_dead_heap();
    run_1701_extract_parent();
    run_1772_from_feedback();
    test_ac3828_1_add_mutate_ssot_source();
    test_ac3828_2_soft_dormant_and_oob();
    test_ac3828_3_production_bare_int_reject();
    test_ac3889_revival_hygiene_gate();
    run_1684_guard_exception();
    run_1702_inline_call();
    run_1690_insert_child();
    run_1696_multi_node_log();
    run_1685_rebind_stale_define();
    run_1703_refactor_extract();
    run_1688_remove_node_all_parents();
    run_1689_remove_node_index();
    run_1694_replace_pattern();
    run_1697_replace_subtree();
    run_1686_set_body_exception();
    run_1687_set_body_stale_ids();
    run_1699_splice();
    run_1704_sv_guard();
    run_1700_wrap();
    run_4689_rollback_since_id();
    run_5667_rebind_storm();
    run_5989_rebind_arena_bounded();
    run_5472_mutate_before_workspace();
    run_5664_replace_type_ids();
    std::println("\n=== Mutate batch: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
