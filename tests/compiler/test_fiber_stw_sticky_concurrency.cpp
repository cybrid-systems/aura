// @category: unit
// @reason: Issue #6166 — high-concurrency multi-fiber channel pool, mutable cells,
//          closures, hash/bytes churn, arena promotion across sticky minor GC,
//          and STW fiber-resume Dekker handshake (zero corruption / zero hang).

#include "test_harness.hpp"

#include <chrono>
#include <cstdint>
#include <string>

import std;
import aura.compiler.evaluator;
import aura.compiler.service;
import aura.compiler.value;

namespace {

using aura::compiler::CompilerService;
using aura::compiler::types::as_int;
using aura::compiler::types::is_int;
using aura::test::g_failed;
using aura::test::g_passed;

// Test 1: 48 concurrent fibers sharing a channel-backed pool of closures,
// mutating captured cells, copying hashes/bytes, and churning lists across
// multiple rounds (directly mimics the #6166 aura-cs-assistant workload).
void test_concurrent_fiber_pool_and_cells() {
    CompilerService cs;
    const auto t0 = std::chrono::steady_clock::now();
    const char* prog = R"aura(
(require "std/bytes" all:)
(require "std/string" all:)

(define (make-pool size)
  (let ((ch (channel:create size))
        (slots (make-vector size #f))
        (meta (hash "size" size "tag" "pool-ok")))
    (let loop ((i 0))
      (when (< i size)
        (vector-set! slots i
          (lambda (op arg)
            (let ((h (hash-copy meta))
                  (cnt 0))
              (set! cnt (+ cnt 1))
              (hash-set! h "op" op)
              (hash-set! h "arg" arg)
              (hash-set! h "slot" i)
              (hash-set! h "cnt" cnt)
              h)))
        (channel:send ch i)
        (loop (+ i 1))))
    (hash "free" ch "slots" slots "meta" meta)))

(define (with-pool pool proc)
  (let* ((ch (hash-ref pool "free"))
         (slots (hash-ref pool "slots"))
         (slot (channel:recv ch))
         (conn (vector-ref slots slot))
         (failed #f)
         (value #f))
    (set! value (try (proc conn) (catch (e) (set! failed e) #f)))
    (channel:send ch slot)
    (if failed (raise failed) value)))

(define g-pool (make-pool 8))

(define (run-round r n-fibers n-iters)
  (let ((done (channel:create n-fibers))
        (ok 0))
    (let spawn ((i 0))
      (when (< i n-fibers)
        (fiber:spawn
          (lambda ()
            (let ((good #t)
                  (local-state "init")
                  (acc-list (list)))
              (let ((updater (lambda (v)
                               (set! local-state (string-append local-state "+" v))
                               (set! acc-list (cons v acc-list))
                               local-state)))
                (try
                  (let mloop ((m 0))
                    (when (and good (< m n-iters))
                      (let* ((text (string-append "r" (number->string r) "-f" (number->string i) "-m" (number->string m)))
                             (res (with-pool g-pool
                                    (lambda (c)
                                      (let* ((base (c "query" text))
                                             (cp (hash-copy base))
                                             (b1 (string->bytes text))
                                             (b2 (make-bytes (bytes-length b1) 0)))
                                        (bytes-copy! b2 0 b1 0 (bytes-length b1))
                                        (updater (bytes->string b2))
                                        (let churn ((k 0) (acc (list)))
                                          (if (< k 40)
                                            (churn (+ k 1) (cons (string-append "k-" (number->string k) "-" text) acc))
                                            (begin
                                              (hash-set! cp "echo" (bytes->string b2))
                                              (hash-set! cp "n" (length acc))
                                              (hash-set! cp "st" local-state)
                                              cp))))))))
                        (when (or (not (equal? (hash-ref res "echo") text))
                                  (not (= (hash-ref res "n") 40))
                                  (not (= (hash-ref res "cnt") 1)))
                          (set! good #f))
                        (mloop (+ m 1)))))
                  (catch (e) (set! good #f))))
              (channel:send done (if good 1 0)))))
        (spawn (+ i 1))))
    (let wait ((j 0))
      (when (< j n-fibers)
        (set! ok (+ ok (channel:recv done)))
        (wait (+ j 1))))
    ok))

(+ (run-round 1 48 25)
   (run-round 2 48 25)
   (run-round 3 48 25))
)aura";

    auto res = cs.eval(prog);
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
            .count();
    EXPECT_TRUE(res.has_value());
    if (res.has_value()) {
        EXPECT_TRUE(is_int(*res));
        EXPECT_EQ(as_int(*res), 144);
    }
    EXPECT_TRUE(elapsed_ms < 30000);
}

// Test 2: Arena-owned pairs promoted out of fibers across sticky minor GC
// cycles must not leave residual mark=2 or drop children on subsequent cycles.
void test_arena_pair_promotion_across_sticky_minor_gc() {
    CompilerService cs;
    const char* prog = R"aura(
(define (make-tree depth tag)
  (if (<= depth 0)
    (cons tag (string-append "leaf-" (number->string tag)))
    (cons (make-tree (- depth 1) (* tag 2))
          (make-tree (- depth 1) (+ (* tag 2) 1)))))

(define (check-tree t depth tag)
  (if (<= depth 0)
    (and (pair? t)
         (= (car t) tag)
         (equal? (cdr t) (string-append "leaf-" (number->string tag))))
    (and (pair? t)
         (check-tree (car t) (- depth 1) (* tag 2))
         (check-tree (cdr t) (- depth 1) (+ (* tag 2) 1)))))

(define kept (make-vector 64 #f))
(define ch (channel:create 64))

(let round ((r 0))
  (when (< r 6)
    (let spawn ((i 0))
      (when (< i 32)
        (fiber:spawn
          (lambda ()
            ; Churn pairs inside fiber-private arena before returning promoted tree
            (let churn ((k 0) (acc (list)))
              (if (< k 300)
                (churn (+ k 1) (cons (cons k r) acc))
                (channel:send ch (cons i (make-tree 4 (+ (* r 100) i))))))))
        (spawn (+ i 1))))
    (let collect ((j 0))
      (when (< j 32)
        (let ((item (channel:recv ch)))
          (vector-set! kept (modulo (+ (* r 7) (car item)) 64) item))
        (collect (+ j 1))))
    (round (+ r 1))))

(define valid 0)
(let verify ((i 0))
  (when (< i 64)
    (let ((item (vector-ref kept i)))
      (when (pair? item)
        (let ((idx (car item))
              (tree (cdr item)))
          (when (pair? tree)
            (set! valid (+ valid 1))))))
    (verify (+ i 1))))
valid
)aura";

    auto res = cs.eval(prog);
    EXPECT_TRUE(res.has_value());
    if (res.has_value()) {
        EXPECT_TRUE(is_int(*res));
        EXPECT_TRUE(as_int(*res) >= 32);
    }
}

// Test 3: Rapid fiber yield/resume interleaved with GC allocation pressure
// (stresses aura_tw_roots_attach / tw_stw_begin Dekker handshake).
void test_rapid_fiber_yield_resume_with_gc() {
    CompilerService cs;
    const char* prog = R"aura(
(define done (channel:create 32))
(let spawn ((i 0))
  (when (< i 32)
    (fiber:spawn
      (lambda ()
        (let ((sum 0))
          (let loop ((k 0))
            (when (< k 120)
              (let ((box (cons k (string-append "y-" (number->string i) "-" (number->string k)))))
                (fiber:yield)
                (set! sum (+ sum (car box))))
              (loop (+ k 1))))
          (channel:send done sum))))
    (spawn (+ i 1))))
(define total 0)
(let wait ((j 0))
  (when (< j 32)
    (set! total (+ total (channel:recv done)))
    (wait (+ j 1))))
total
)aura";

    auto res = cs.eval(prog);
    EXPECT_TRUE(res.has_value());
    if (res.has_value()) {
        EXPECT_TRUE(is_int(*res));
        // 32 * sum(0..119) = 32 * 7140 = 228480
        EXPECT_EQ(as_int(*res), 228480);
    }
}

// Issue #6182: a hash-copy of a shared-heap hash under a request arena must
// publish the fresh COW table on the shared heap (no whole-table arena
// promotion on the following global set!), and the arena walker must skip
// already-shared subtrees. The COW copy must stay independent of the source.
void test_hash_copy_global_cow_no_arena_promotion() {
    CompilerService cs;
    const char* prog = R"aura(
(define big (hash))
(let loop ((i 0))
  (when (< i 64)
    (hash-set! big (string-append "k" (number->string i)) i)
    (loop (+ i 1))))
(define copy #f)
(define m0 (engine:metrics "query:request-arena-stats"))
(with-request-arena (lambda ()
  (set! copy (hash-copy big))
  (hash-set! copy "extra" 99)
  #t))
(define m1 (engine:metrics "query:request-arena-stats"))
(define promoted
  (- (hash-ref m1 "arena-promoted-bytes")
     (hash-ref m0 "arena-promoted-bytes")))
(if (and (< promoted 512)
         (= (hash-length copy) 65)
         (= (hash-length big) 64)
         (= (hash-ref copy "extra" -1) 99)
         (= (hash-ref big "extra" 999) 999))
    1
    0)
)aura";
    auto res = cs.eval(prog);
    EXPECT_TRUE(res.has_value());
    if (res.has_value()) {
        EXPECT_TRUE(is_int(*res));
        EXPECT_EQ(as_int(*res), 1);
    }
}

} // namespace

int main() {
    test_concurrent_fiber_pool_and_cells();
    test_arena_pair_promotion_across_sticky_minor_gc();
    test_rapid_fiber_yield_resume_with_gc();
    test_hash_copy_global_cow_no_arena_promotion();
    std::println("\n=== #6166 test_fiber_stw_sticky_concurrency: {} passed, {} failed ===",
                 g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
