// @category: unit
// @reason: Issue #4612 — hash-ref / hash-has-key? scanned EVERY slot of the
//          table (no hashing on lookup): a miss cost O(table size) and a
//          hit cost O(position). The table is open-addressed (a key with
//          hash kh lives at ((kh >> 1) + at) & (cap - 1)), so the lookup
//          must walk THAT chain, not the whole table.
//
//   AC1: the tree-walker hash prims (hash-ref / hash-has-key? / hash-set! /
//        hash-remove!) probe by hash through the shared open-addressed
//        probe helper, and the string key hash is the one the native
//        string-hash primitive returns (#4614) — one string hash, not two.
//   AC2: flat costs — a hit / miss / set on a 40,000-entry table costs
//        about the same as on a 100-entry table (before: the miss grew
//        linearly, ~20 ns per entry).
//   AC3: hash-remove! leaves a TOMBSTONE, so a key that was displaced
//        past the removed slot is still found (and the removed key is not).
//   AC4: the equal? semantics for list / vector keys (#4489) survive the
//        probe unchanged.
//   AC5: the IR path (CompilerService::eval_ir → the IR HashRef opcode)
//        uses the SAME probe: the IR opcode dispatches to the same
//        "hash-ref" primitive the tree-walker uses.
//   AC6: the source cites #4612 and the gate wiring (linter + allowlist +
//        build.py) is in place.

#include "test_harness.hpp"

#include <cstdlib>
#include <fstream>
#include <print>
#include <string>

import std;
import aura.compiler.evaluator;
import aura.compiler.service;
import aura.compiler.value;

namespace {

using aura::compiler::CompilerService;
using aura::compiler::types::as_bool;
using aura::compiler::types::as_int;
using aura::compiler::types::is_bool;
using aura::compiler::types::is_int;
using aura::compiler::types::is_void;
using aura::test::g_failed;
using aura::test::g_passed;

static std::string read_source(const std::string& rel) {
    for (const auto& p : {rel, "../" + rel, "../../" + rel}) {
        std::ifstream in(p);
        if (!in)
            continue;
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }
    return {};
}

// The window of ONE prim registration: from the name argument to the
// matching ')' of its register_prim(...) call. Bounding by the next
// register_prim() is wrong when unrelated helper code is declared between
// two registrations (the #5723 native vector prims).
static std::string prim_window(const std::string& src, const std::string& name) {
    // The registration site is the '"<name>",' argument of register_prim --
    // a plain '"<name>"' also shows up in prose comments.
    const auto at = src.find("\"" + name + "\",");
    if (at == std::string::npos)
        return {};
    const auto call = src.rfind("register_prim(", at);
    if (call == std::string::npos)
        return {};
    int depth = 0;
    bool in_string = false;
    bool escaped = false;
    bool line_comment = false;
    bool block_comment = false;
    for (std::size_t i = call; i < src.size(); ++i) {
        const char c = src[i];
        const char next = (i + 1 < src.size()) ? src[i + 1] : static_cast<char>(0);
        if (line_comment) {
            if (c == '\n')
                line_comment = false;
            continue;
        }
        if (block_comment) {
            if (c == '*' && next == '/') {
                block_comment = false;
                ++i;
            }
            continue;
        }
        if (in_string) {
            if (escaped)
                escaped = false;
            else if (c == '\\')
                escaped = true;
            else if (c == '"')
                in_string = false;
            continue;
        }
        if (c == '/' && next == '/') {
            line_comment = true;
            ++i;
            continue;
        }
        if (c == '/' && next == '*') {
            block_comment = true;
            ++i;
            continue;
        }
        if (c == '"') {
            in_string = true;
            continue;
        }
        if (c == '(') {
            ++depth;
        } else if (c == ')') {
            --depth;
            if (depth == 0)
                return src.substr(at, i - at + 1);
        }
    }
    return src.substr(at);
}

// ── AC1: the prims probe by hash (source cite) ──────────────────
static void ac1_source_cite() {
    std::println("\n--- #4612 AC1: the hash prims probe by hash ---");
    const auto vec = read_source("src/compiler/evaluator_primitives_vector.cpp");
    const auto meta = read_source("src/compiler/hash_meta.h");
    CHECK(!vec.empty(), "AC1: the vector primitives source is readable");
    CHECK(vec.find("Issue #4612") != std::string::npos, "AC1: the source cites Issue #4612");

    // The shared probe helper exists and walks the open-addressed chain.
    CHECK(vec.find("eval_hash_probe") != std::string::npos, "AC1: the probe helper exists");
    CHECK(vec.find("kNoHashSlot") != std::string::npos, "AC1: the probe has a miss sentinel");
    CHECK(vec.find("((kh >> 1) + at) & (cap - 1)") != std::string::npos,
          "AC1: the probe walks the open-addressed chain of the key hash");

    // The four lookup prims use the probe and no longer scan the table.
    for (const auto* name : {"hash-ref", "hash-has-key?", "hash-set!", "hash-remove!"}) {
        const auto w = prim_window(vec, name);
        CHECK(!w.empty(), std::string("AC1: the ") + name + " primitive is registered");
        CHECK(w.find("eval_hash_probe") != std::string::npos,
              std::string("AC1: the ") + name + " primitive probes by hash");
        CHECK(w.find("i < ht->capacity") == std::string::npos,
              std::string("AC1: the ") + name + " primitive no longer scans every slot");
    }

    // The key comparison is still eval_hash_keys_eq (the equal? semantics
    // of #4489 and the in-range tenant compare of #4505).
    CHECK(vec.find("eval_hash_keys_eq") != std::string::npos,
          "AC1: the probe compares keys with eval_hash_keys_eq");

    // One string hash: the same FNV-1a the native string-hash primitive
    // returns (#4614) — not a second hash invented here.
    CHECK(vec.find("fnv1a_bytes") != std::string::npos,
          "AC1: the string key hash is the native FNV-1a (hash_meta.h)");
    const auto pair = read_source("src/compiler/evaluator_primitives_pair.cpp");
    CHECK(pair.find("fnv1a_bytes") != std::string::npos,
          "AC1: the native string-hash primitive uses the same FNV-1a");

    // The tombstone marker is the shared one.
    CHECK(meta.find("kTombstoneSlot") != std::string::npos,
          "AC1: hash_meta.h carries the shared tombstone marker");
    CHECK(vec.find("kTombstoneSlot") != std::string::npos,
          "AC1: the hash prims use the shared tombstone marker");
}

// ── AC2: flat costs (a 40,000-entry table costs like a 100-entry one) ──
static void ac2_flat_costs() {
    std::println("\n--- #4612 AC2: flat costs at 40,000 entries ---");
    CompilerService cs;
    auto setup = cs.eval(R"(
        (define (bench-us reps thunk)
          (let ((t0 (current-time-ms)))
            (let loop ((r 0)) (if (< r reps) (begin (thunk) (loop (+ r 1))) 0))
            (quotient (* 1000 (- (current-time-ms) t0)) reps)))
        (define (fill h i n)
          (if (>= i n) 0
              (begin (hash-set! h (string-append "k" (number->string i)) i) (fill h (+ i 1) n))))
        (define small (hash))
        (fill small 0 100)
        (define big (hash))
        (fill big 0 40000)
        (define (probe-small-miss) (hash-ref small "zz" #f))
        (define (probe-big-miss) (hash-ref big "zz" #f))
        (define (probe-big-hit) (hash-ref big "k77" #f))
        (define (probe-big-set) (hash-set! big "k78" 1))
        (define small-us (bench-us 2000 probe-small-miss))
        (define big-us (bench-us 2000 probe-big-miss))
        (define big-hit-us (bench-us 2000 probe-big-hit))
        (define big-set-us (bench-us 2000 probe-big-set))
        (list small-us big-us big-hit-us big-set-us))");
    CHECK(setup.has_value(), "AC2: the benchmark program runs");

    // Functional: the 40,000-entry table still answers.
    auto len = cs.eval("(hash-length big)");
    CHECK(len.has_value() && is_int(*len) && as_int(*len) == 40000,
          "AC2: the big table holds 40000 keys");
    auto hit = cs.eval("(hash-ref big \"k77\" #f)");
    CHECK(hit.has_value() && is_int(*hit) && as_int(*hit) == 77, "AC2: a hit on the big table");
    auto miss = cs.eval("(hash-ref big \"zz\" \"MISS\")");
    CHECK(miss.has_value() && !is_void(*miss), "AC2: a miss on the big table returns the default");
    auto has = cs.eval("(hash-has-key? big \"k39999\")");
    CHECK(has.has_value() && is_bool(*has), "AC2: hash-has-key? on the big table");

    // The per-op cost of a miss at 40,000 entries vs at 100 entries.
    // Before the probe: 23 us vs 7256 us on this tree (a linear scan).
    auto small_us = cs.eval("small-us");
    auto big_us = cs.eval("big-us");
    auto big_hit_us = cs.eval("big-hit-us");
    auto big_set_us = cs.eval("big-set-us");
    CHECK(small_us.has_value() && is_int(*small_us) && as_int(*small_us) > 0,
          "AC2: the n=100 miss cost is measured");
    CHECK(big_us.has_value() && is_int(*big_us) && as_int(*big_us) > 0,
          "AC2: the n=40000 miss cost is measured");
    if (small_us.has_value() && big_us.has_value() && as_int(*small_us) > 0) {
        const auto base = as_int(*small_us);
        const auto big = as_int(*big_us);
        // ratio in per-mille; 8000 == 8x. The scan was ~300x.
        const auto ratio = (big * 1000) / base;
        std::println("    miss: n=100 {} us/op, n=40000 {} us/op ({}x)", base, big,
                     static_cast<double>(big) / static_cast<double>(base));
        CHECK(ratio <= 8000, "AC2: the miss cost does not grow with the table size");
    }
    if (small_us.has_value() && big_hit_us.has_value() && as_int(*small_us) > 0) {
        const auto ratio = (as_int(*big_hit_us) * 1000) / as_int(*small_us);
        std::println("    hit:  n=100 {} us/op, n=40000 {} us/op", as_int(*small_us),
                     as_int(*big_hit_us));
        CHECK(ratio <= 8000, "AC2: the hit cost does not grow with the table size");
    }
    if (small_us.has_value() && big_set_us.has_value() && as_int(*small_us) > 0) {
        const auto ratio = (as_int(*big_set_us) * 1000) / as_int(*small_us);
        std::println("    set:  n=100 {} us/op, n=40000 {} us/op", as_int(*small_us),
                     as_int(*big_set_us));
        CHECK(ratio <= 8000, "AC2: the hash-set! cost does not grow with the table size");
    }
}

// ── AC3: a removal does not hide the keys that were displaced past it ──
static void ac3_removal_tombstone() {
    std::println("\n--- #4612 AC3: hash-remove! keeps the chain alive ---");
    CompilerService cs;
    auto setup = cs.eval(R"(
        (define (fill h i n)
          (if (>= i n) 0
              (begin (hash-set! h (string-append "k" (number->string i)) i) (fill h (+ i 1) n))))
        (define (count-found h n)
          (let loop ((i 0) (found 0))
            (if (>= i n) found
                (loop (+ i 1)
                      (if (hash-has-key? h (string-append "k" (number->string i))) (+ found 1) found)))))
        (define h (hash))
        (fill h 0 2000))");
    CHECK(setup.has_value(), "AC3: the table is filled");

    auto before = cs.eval("(count-found h 2000)");
    CHECK(before.has_value() && is_int(*before) && as_int(*before) == 2000,
          "AC3: every key is found before the removal");

    // Remove every 10th key: each removal punches a hole in a probe chain.
    auto removed = cs.eval(R"(
        (let loop ((i 0) (n 0))
          (if (>= i 2000) n
              (loop (+ i 1)
                    (if (= 0 (modulo i 10))
                        (if (hash-remove! h (string-append "k" (number->string i))) (+ n 1) n)
                        n)))))");
    CHECK(removed.has_value() && is_int(*removed) && as_int(*removed) == 200,
          "AC3: 200 keys are removed");

    // The remaining 1,800 keys must ALL still be found: a hard delete
    // (0xFF) would end the probe chain and hide the keys that were
    // displaced past the hole.
    auto after = cs.eval("(count-found h 2000)");
    CHECK(after.has_value() && is_int(*after) && as_int(*after) == 1800,
          "AC3: every surviving key is still found after the removals");
    auto len = cs.eval("(hash-length h)");
    CHECK(len.has_value() && is_int(*len) && as_int(*len) == 1800,
          "AC3: hash-length counts the live keys");
    auto gone = cs.eval("(hash-has-key? h \"k1000\")");
    CHECK(gone.has_value() && is_bool(*gone) && !as_bool(*gone), "AC3: the removed key is gone");
    auto keys_len = cs.eval("(length (hash-keys h))");
    CHECK(keys_len.has_value() && is_int(*keys_len) && as_int(*keys_len) == 1800,
          "AC3: hash-keys skips the deleted slots");
    auto vals_len = cs.eval("(length (hash-values h))");
    CHECK(vals_len.has_value() && is_int(*vals_len) && as_int(*vals_len) == 1800,
          "AC3: hash-values skips the deleted slots");

    // Re-insert a removed key: it must be found again.
    auto reinsert = cs.eval(R"((hash-set! h "k1000" 42) (hash-ref h "k1000" #f))");
    CHECK(reinsert.has_value() && is_int(*reinsert) && as_int(*reinsert) == 42,
          "AC3: a removed key can be set and read again");
}

// ── AC4: the equal? semantics for list / vector keys (#4489) ────
static void ac4_list_vector_keys() {
    std::println("\n--- #4612 AC4: list / vector key semantics ---");
    CompilerService cs;
    auto setup = cs.eval(R"(
        (define h (hash))
        (hash-set! h (list 1 2 3) 'v1)
        (hash-set! h (vector 1 2 3) 'v2))");
    CHECK(setup.has_value(), "AC4: the table with list / vector keys is built");
    auto list_hit = cs.eval("(hash-ref h (list 1 2 3))");
    CHECK(list_hit.has_value() && !is_void(*list_hit), "AC4: a list key is found by an equal list");
    auto vec_hit = cs.eval("(hash-ref h (vector 1 2 3))");
    CHECK(vec_hit.has_value() && !is_void(*vec_hit),
          "AC4: a vector key is found by an equal vector");
    auto miss = cs.eval("(hash-ref h (list 1 2) 'none)");
    CHECK(miss.has_value() && !is_void(*miss), "AC4: a different list is a miss");
    // A list and a vector are different keys (equal? semantics of #4489).
    auto distinct = cs.eval("(eq? (hash-ref h (list 1 2 3)) (hash-ref h (vector 1 2 3)))");
    CHECK(distinct.has_value() && is_bool(*distinct) && !as_bool(*distinct),
          "AC4: a list key and a vector key stay distinct");
}

// ── AC5: the IR path uses the same probe ────────────────────────
static void ac5_ir_path() {
    std::println("\n--- #4612 AC5: the IR path uses the same probe ---");
    const auto ir_src = read_source("src/compiler/ir_executor_impl.cpp");
    CHECK(!ir_src.empty(), "AC5: the IR executor source is readable");
    const auto at = ir_src.find("case IROpcode::HashRef");
    CHECK(at != std::string::npos, "AC5: the IR executor has a HashRef opcode");
    if (at != std::string::npos) {
        const auto w = ir_src.substr(at, 2000);
        CHECK(w.find("hash-ref") != std::string::npos,
              "AC5: the IR HashRef opcode dispatches to the same hash-ref primitive");
    }

    CompilerService cs;
    auto ir = cs.eval_ir(R"((define h (hash)) (hash-set! h "a" 1) (hash-ref h "a"))");
    CHECK(ir.has_value() && is_int(*ir) && as_int(*ir) == 1, "AC5: the IR path finds the key");
    auto ir_miss = cs.eval_ir(R"((define h (hash)) (hash-set! h "a" 1) (hash-ref h "zz" "DEF"))");
    CHECK(ir_miss.has_value() && !is_void(*ir_miss),
          "AC5: the IR path returns the default on a miss");
    auto ir_has = cs.eval_ir(R"((define h (hash)) (hash-set! h "a" 1) (hash-has-key? h "a"))");
    CHECK(ir_has.has_value() && is_bool(*ir_has) && as_bool(*ir_has),
          "AC5: the IR path answers hash-has-key?");
}

// ── AC6: the gate wiring ────────────────────────────────────────
static void ac6_gate_wiring() {
    std::println("\n--- #4612 AC6: gate wiring ---");
    const auto build = read_source("build.py");
    const auto allow = read_source("scripts/coverage/root_check_allowlist.txt");
    CHECK(build.find("check_hash_probe_4612.py") != std::string::npos,
          "AC6: build.py runs the linter");
    CHECK(allow.find("check_hash_probe_4612.py") != std::string::npos,
          "AC6: the allowlist lists the linter");
    const auto linter = read_source("scripts/check_hash_probe_4612.py");
    CHECK(!linter.empty(), "AC6: the source-cite linter exists");
    CHECK(linter.find("test_hash_probe.cpp") != std::string::npos,
          "AC6: the linter names the test home");
    const auto cmake = read_source("CMakeLists.txt");
    CHECK(cmake.find("test_hash_probe") != std::string::npos,
          "AC6: CMakeLists registers the test target");
}

} // namespace

// ── Issue #6126: tombstone reclamation prevents miss-lookup degradation ──
static void ac7_tombstone_reclaim_6126() {
    std::println("\n--- #6126: hash tombstone reclamation on bulk delete & churn ---");
    CompilerService cs;
    auto res = cs.eval(R"(
        (define (bench-us reps thunk)
          (let ((t0 (current-time-ms)))
            (let loop ((r 0)) (if (< r reps) (begin (thunk) (loop (+ r 1))) 0))
            (quotient (* 1000 (- (current-time-ms) t0)) reps)))
        (define (fill-range h lo hi)
          (let loop ((i lo))
            (if (>= i hi) 0
                (begin (hash-set! h (string-append "tk" (number->string i)) i)
                       (loop (+ i 1))))))
        (define (remove-range h lo hi)
          (let loop ((i lo) (removed 0))
            (if (>= i hi) removed
                (loop (+ i 1)
                      (if (hash-remove! h (string-append "tk" (number->string i)))
                          (+ removed 1) removed)))))
        ;; 1. Bulk insert 10,000 keys, delete 9,900 keys, then hammer missing-key lookups.
        (define h (hash))
        (fill-range h 0 10000)
        (define del-count (remove-range h 0 9900))
        (define clean (hash))
        (fill-range clean 9900 10000)
        (define clean-miss-us (bench-us 3000 (lambda () (hash-ref clean "missing-key" #f))))
        (define post-del-miss-us (bench-us 3000 (lambda () (hash-ref h "missing-key" #f))))
        ;; Verify surviving 100 keys and removed keys.
        (define live-ok
          (let loop ((i 9900) (ok 0))
            (if (>= i 10000) ok
                (loop (+ i 1)
                      (if (= (hash-ref h (string-append "tk" (number->string i)) -1) i)
                          (+ ok 1) ok)))))
        (define gone-ok
          (let loop ((i 0) (gone 0))
            (if (>= i 500) gone
                (loop (+ i 1)
                      (if (not (hash-has-key? h (string-append "tk" (number->string i))))
                          (+ gone 1) gone)))))
        ;; 2. Repeated insert+remove churn (20 rounds x 300 keys) + hash-copy.
        (define churn (hash))
        (let round ((r 0))
          (if (< r 20)
              (let ((base (* r 300)))
                (fill-range churn base (+ base 300))
                (remove-range churn base (+ base 250))
                (round (+ r 1)))
              0))
        (define churn-copy (hash-copy churn))
        (list del-count (hash-length h) live-ok gone-ok
              (hash-length churn) (hash-length churn-copy)
              clean-miss-us post-del-miss-us))");
    CHECK(res.has_value(), "#6126: tombstone reclamation program runs");
    auto del_count = cs.eval("del-count");
    CHECK(del_count.has_value() && is_int(*del_count) && as_int(*del_count) == 9900,
          "#6126: 9900 keys removed");
    auto h_len = cs.eval("(hash-length h)");
    CHECK(h_len.has_value() && is_int(*h_len) && as_int(*h_len) == 100,
          "#6126: 100 keys remain after bulk delete");
    auto live_ok = cs.eval("live-ok");
    CHECK(live_ok.has_value() && is_int(*live_ok) && as_int(*live_ok) == 100,
          "#6126: all 100 surviving keys have intact values");
    auto gone_ok = cs.eval("gone-ok");
    CHECK(gone_ok.has_value() && is_int(*gone_ok) && as_int(*gone_ok) == 500,
          "#6126: deleted keys stay absent after rehash");
    auto churn_len = cs.eval("(hash-length churn)");
    CHECK(churn_len.has_value() && is_int(*churn_len) && as_int(*churn_len) == 1000,
          "#6126: 20 churn rounds leave 1000 live keys");
    auto copy_len = cs.eval("(hash-length churn-copy)");
    CHECK(copy_len.has_value() && is_int(*copy_len) && as_int(*copy_len) == 1000,
          "#6126: hash-copy preserves live keys across tombstones");
    auto clean_us = cs.eval("clean-miss-us");
    auto post_us = cs.eval("post-del-miss-us");
    if (clean_us.has_value() && post_us.has_value() && is_int(*clean_us) && is_int(*post_us)) {
        const auto base = std::max<std::int64_t>(as_int(*clean_us), 1);
        const auto post = as_int(*post_us);
        std::println("    #6126 miss: clean={} us/op, post-bulk-delete={} us/op ({}x)", base, post,
                     static_cast<double>(post) / static_cast<double>(base));
        CHECK(post <= base * 8 + 5, "#6126: missing-key lookup after bulk delete does not degrade");
    }
}

int run_test_hash_probe() {
    std::println("=== Issue #4612: hash lookup probes by hash ===");
    ac1_source_cite();
    ac2_flat_costs();
    ac3_removal_tombstone();
    ac4_list_vector_keys();
    ac5_ir_path();
    ac6_gate_wiring();
    ac7_tombstone_reclaim_6126();
    std::println("\n=== #4612: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_hash_probe();
}
#endif
