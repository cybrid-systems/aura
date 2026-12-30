// @category: unit
// @reason: Issue #6332 — FlatAST scalar columns (int_val_, float_val_, sym_id_)
// use cow::AtomicPagedColumn with acquire/release synchronization so concurrent
// reader fibers calling FlatAST::get() / get_core() while writers execute
// set_int() / set_float() / set_sym() or scalar rollback never experience a
// C++ data race or torn scalar value.

#include "test_harness.hpp"

#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <print>
#include <sstream>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

import aura.core.ast;

namespace {

int g_pass = 0;
int g_fail = 0;

void check_case(const char* name, bool ok) {
    if (ok) {
        ++g_pass;
        std::println("  [PASS] {}", name);
    } else {
        ++g_fail;
        std::println("  [FAIL] {}", name);
    }
}

std::string find_aura_binary() {
    std::array<char, 4096> buf{};
    const ssize_t n = ::readlink("/proc/self/exe", buf.data(), buf.size() - 1);
    if (n > 0) {
        buf[static_cast<std::size_t>(n)] = '\0';
        const auto dir = std::filesystem::path(buf.data()).parent_path();
        const auto candidate = dir / "aura";
        if (std::filesystem::exists(candidate))
            return candidate.string();
    }
    if (std::filesystem::exists("./build/aura"))
        return "./build/aura";
    return {};
}

// Test 1: Direct multi-thread FlatAST::get() + get_core() concurrent with
// set_int / set_float / set_sym and scalar rollback.
void test_direct_flatast_scalar_concurrency() {
    std::println(
        "\n--- #6332 Test 1: Direct FlatAST scalar columns concurrent read x write/rollback ---");
    aura::ast::FlatAST flat;
    constexpr std::int64_t kIntA = 0x1122334455667788LL;
    constexpr std::int64_t kIntB = 0x5566778811223344LL;
    constexpr double kFltA = 3.141592653589793;
    constexpr double kFltB = -2.718281828459045;
    constexpr aura::ast::SymId kSymA = 101u;
    constexpr aura::ast::SymId kSymB = 202u;

    const auto int_node = flat.add_literal(kIntA);
    const auto flt_node = flat.add_literal_float(kFltA);
    const auto sym_node = flat.add_variable(kSymA);

    std::atomic<bool> stop{false};
    std::atomic<int> readers_ready{0};
    std::atomic<std::uint64_t> reads{0};
    std::atomic<std::uint64_t> bad_int{0};
    std::atomic<std::uint64_t> bad_flt{0};
    std::atomic<std::uint64_t> bad_sym{0};

    constexpr int kReaders = 4;
    std::vector<std::thread> readers;
    readers.reserve(kReaders);
    for (int r = 0; r < kReaders; ++r) {
        readers.emplace_back([&, r]() {
            readers_ready.fetch_add(1, std::memory_order_release);
            std::uint64_t local_reads = 0;
            while (!stop.load(std::memory_order_acquire) || local_reads < 500) {
                const auto iv = (r & 1) == 0 ? flat.get(int_node) : flat.get_core(int_node);
                const auto fv = (r & 1) == 0 ? flat.get(flt_node) : flat.get_core(flt_node);
                const auto sv = (r & 1) == 0 ? flat.get(sym_node) : flat.get_core(sym_node);
                if (iv.int_value != kIntA && iv.int_value != kIntB)
                    bad_int.fetch_add(1, std::memory_order_relaxed);
                if (fv.float_value != kFltA && fv.float_value != kFltB)
                    bad_flt.fetch_add(1, std::memory_order_relaxed);
                if (sv.sym_id != kSymA && sv.sym_id != kSymB)
                    bad_sym.fetch_add(1, std::memory_order_relaxed);
                ++local_reads;
            }
            reads.fetch_add(local_reads, std::memory_order_relaxed);
        });
    }

    while (readers_ready.load(std::memory_order_acquire) < kReaders)
        std::this_thread::yield();

    constexpr int kIters = 15000;
    for (int i = 0; i < kIters; ++i) {
        const bool flip = (i & 1) != 0;
        flat.set_int(int_node, flip ? kIntB : kIntA);
        flat.set_float(flt_node, flip ? kFltB : kFltA);
        flat.set_sym(sym_node, flip ? kSymB : kSymA);
    }

    stop.store(true, std::memory_order_release);
    for (auto& t : readers)
        t.join();

    std::println("  [info] reads={} bad_int={} bad_flt={} bad_sym={}", reads.load(), bad_int.load(),
                 bad_flt.load(), bad_sym.load());
    check_case("6332: direct concurrent FlatAST reads executed", reads.load() > 1000);
    check_case("6332: zero torn or unexpected int_val_ reads", bad_int.load() == 0);
    check_case("6332: zero torn or unexpected float_val_ reads", bad_flt.load() == 0);
    check_case("6332: zero torn or unexpected sym_id_ reads", bad_sym.load() == 0);
}

// Test 2: Multi-fiber Aura execution concurrent with mutate:rebind and
// failed rollback — verifies only complete old or new version semantics.
void test_multifiber_rebind_scalar_consistency() {
    std::println("\n--- #6332 Test 2: Multi-fiber FlatAST eval x mutate:rebind ---");
    const std::string aura_bin = find_aura_binary();
    check_case("6332: aura binary available", !aura_bin.empty());
    if (aura_bin.empty())
        return;

    const auto tmp_path = std::filesystem::temp_directory_path() /
                          ("aura_6332_test_" + std::to_string(::getpid()) + ".aura");
    {
        std::ofstream ofs(tmp_path);
        ofs << R"AURA(
(define (compute-scalar x)
  (let ((i 1000)
        (f 1.5))
    (+ (+ i x) (if (> f 1.0) 10 0))))

(define bad-count 0)
(define ok-count 0)

(define readers
  (let loop ((k 0) (acc '()))
    (if (= k 3)
        acc
        (loop (+ k 1)
              (cons (fiber:spawn
                      (lambda ()
                        (let inner ((n 0) (local-ok 0) (local-bad 0))
                          (if (= n 400)
                              (cons local-ok local-bad)
                              (let ((v (compute-scalar 5)))
                                (if (or (= v 1015) (= v 2025))
                                    (inner (+ n 1) (+ local-ok 1) local-bad)
                                    (inner (+ n 1) local-ok (+ local-bad 1))))))))
                    acc)))))

(define writer
  (fiber:spawn
    (lambda ()
      (let loop ((i 0))
        (if (= i 40)
            #t
            (begin
              (if (= (modulo i 2) 0)
                  (mutate:rebind 'compute-scalar
                                 '(lambda (x)
                                    (let ((i 2000)
                                          (f 2.5))
                                      (+ (+ i x) (if (> f 2.0) 20 0)))))
                  (mutate:rebind 'compute-scalar
                                 '(lambda (x)
                                    (let ((i 1000)
                                          (f 1.5))
                                      (+ (+ i x) (if (> f 1.0) 10 0))))))
              (if (= (modulo i 3) 0)
                  (try
                    (mutate:rebind 'compute-scalar '(lambda (x) (+ x nonexistent-unbound-var-6332)))
                    (catch e #f))
                  #f)
              (loop (+ i 1))))))))

(fiber:join writer)
(for-each (lambda (fb)
            (let ((res (fiber:join fb)))
              (set! ok-count (+ ok-count (car res)))
              (set! bad-count (+ bad-count (cdr res)))))
          readers)
(display "SCALAR_6332 ok=") (display ok-count) (display " bad=") (display bad-count) (newline)
(if (= bad-count 0) #t (exit 1))
)AURA";
    }

    const std::string cmd = "AURA_SANDBOX=off AURA_FIBER_WORKERS=4 \"" + aura_bin + "\" \"" +
                            tmp_path.string() + "\" 2>&1";
    FILE* pipe = ::popen(cmd.c_str(), "r");
    std::string output;
    if (pipe != nullptr) {
        std::array<char, 512> buf{};
        while (std::fgets(buf.data(), static_cast<int>(buf.size()), pipe) != nullptr)
            output += buf.data();
    }
    const int status = pipe != nullptr ? ::pclose(pipe) : -1;
    const int rc = (status != -1 && WIFEXITED(status)) ? WEXITSTATUS(status) : -1;
    std::error_code ec;
    std::filesystem::remove(tmp_path, ec);

    std::println("  [info] rc={} output={}", rc, output);
    check_case("6332: multi-fiber eval x rebind exited cleanly", rc == 0);
    check_case("6332: multi-fiber eval x rebind observed zero mixed/torn results",
               output.find("bad=0") != std::string::npos);
}

} // namespace

int main() {
    test_direct_flatast_scalar_concurrency();
    test_multifiber_rebind_scalar_consistency();
    std::println("\n=== test_flatast_scalar_concurrent_read: {} passed, {} failed ===", g_pass,
                 g_fail);
    return g_fail == 0 ? 0 : 1;
}
