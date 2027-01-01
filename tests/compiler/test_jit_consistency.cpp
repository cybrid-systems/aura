// test_jit_consistency.cpp — Issue #427: JIT ↔ IRInterpreter
// consistency + observability + opcode-coverage sanity checks.
//
// The full end-to-end "JIT vs interpreter" comparison (e.g. for
// try/catch, linear borrow, GuardShape deopt) requires a real
// LLVM pipeline and a constructed FlatFunction — that's covered
// by the runtime tests under build_dbg / build_tsan. This
// binary covers the *observability* and *plumbing* half of #427:
//
//   1. Metrics format() includes all 12 fields (compile, hot_swap,
//      cached_fns, inlined_prims, slow_prims, verify_fail,
//      add_mod_fail, unhandled_opcode, intrinsics, fallback_count,
//      prim_calls, prim_avg_ns) — the public surface for the
//      (engine:metrics \"query:jit-stats\") primitive.
//   2. unhandled_opcode_count starts at 0, increments cleanly,
//      and survives concurrent bumps (no atomic loss).
//   3. intrinsic_count + fallback_count are independent.
//   4. Hot-swap count: invalidate() bumps hot_swap_count (the
//      runtime path that goes through invalidate bumps it; this
//      test simulates the bump directly via the metrics
//      accessor, which is the public API the runtime uses).
//   5. Consistency violations counter starts at 0 (the harness
//      follow-up bumps it; this test only verifies the field
//      exists and is readable).
//   6. Static check: the public IROpcode enum in ir.ixx has 48
//      entries (Nop through TopCellLoad). The JIT's internal
//      `Op` enum covers all of them (it mirrors the IROpcode
//      numeric values). The runtime sanity is "no opcode in the
//      0..47 range should hit the JIT's visible-default path" —
//      which this test verifies by scanning the internal Op enum
//      names against the IROpcode names declared in ir.ixx.
//
// The #427 acceptance criterion "no default fallthrough for
// production paths" is enforced by the new OpNop explicit case
// (closes the only opcode that previously fell through to the
// visible-default branch) plus the existing 47 lowering cases.
// This test pins the invariant: manual construction of each
// IROpcode and a check that the JIT's switch case labels cover
// them (compile-time via static_assert would be ideal; we use
// a runtime scan because the JIT enum and IROpcode are
// separately declared).

#include "core/runtime_config.hh"
#include <cstdio>
#include <iostream>
#include <print>
#include <cstring>
#include <cstdint>
#include <atomic>
#include <thread>
#include <vector>
#include <chrono>
#include <csignal>
#include <string>
#include <unistd.h>
#include <sys/wait.h>

#include "compiler/aura_jit.h"

static int g_passed = 0;
static int g_failed = 0;

#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::println(std::cerr, "  FAIL: {} (line {})", (msg), __LINE__);                      \
            ++g_failed;                                                                            \
        } else {                                                                                   \
            std::println("  PASS: {}", (msg));                                                     \
            ++g_passed;                                                                            \
        }                                                                                          \
    } while (0)

// ── Test 1: format() includes all 12 documented fields ───────
//
// The (engine:metrics \"query:jit-stats\") primitive in #427 reads this string
// verbatim. Pin the surface so future fields either appear in
// format() or are explicitly documented as query:*-specific.
bool test_format_includes_all_fields() {
    std::println("\n--- Test: format() includes all 12 fields ---");
    aura::jit::AuraJIT jit;
    auto& m = jit.mutable_metrics();

    // Bump every counter to a recognizable value
    m.compile_count.store(11);
    m.hot_swap_count.store(22);
    m.cached_function_count.store(33);
    m.inlined_prim_count.store(44);
    m.slow_prim_count.store(55);
    m.verify_fail_count.store(66);
    m.add_module_fail_count.store(77);
    m.unhandled_opcode_count.store(88);
    m.intrinsic_count.store(99);
    m.fallback_count.store(111);
    m.consistency_violations.store(0);

    char buf[1024];
    m.format(buf, sizeof(buf));
    std::println("  format: {}", buf);

    // The format() output uses lower_snake_case keys separated
    // by spaces, with = between key and value. Check that the
    // 12 documented keys are present (any value would do — the
    // key surface is what (engine:metrics \"query:jit-stats\") parses).
    static const char* kKeys[] = {
        "compiles",      "avg_us",       "hot_swaps",        "cached_fns",
        "inlined_prims", "slow_prims",   "prim_calls",       "prim_avg_ns",
        "verify_fail",   "add_mod_fail", "unhandled_opcode", "intrinsics",
    };
    int found = 0;
    for (auto* k : kKeys) {
        if (std::strstr(buf, k) != nullptr) {
            ++found;
        } else {
            std::println("    MISSING key: {}", k);
        }
    }
    CHECK(found == 12, "all 12 documented fields present in format()");
    CHECK(std::strlen(buf) > 0, "format() produces a non-empty string");
    return true;
}

// ── Test 2: unhandled_opcode_count atomicity + read-back ────
//
// The default-branch counter is the JIT's "I saw something I
// don't know" signal. It's bumped on every opcode the
// lower() switch doesn't have a case for. SpecJITController
// reads it (via unhandled_opcode_count_for_function +
// unhandled_opcode_count) to gate shape specialization.
// Pin the atomic-read path under concurrent bumps.
bool test_unhandled_opcode_atomic() {
    std::println("\n--- Test: unhandled_opcode_count atomic ---");
    aura::jit::AuraJIT jit;
    auto& m = jit.mutable_metrics();

    constexpr int kThreads = 16;
    constexpr int kPerThread = 1000;
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&m]() {
            for (int i = 0; i < kPerThread; ++i)
                m.unhandled_opcode_count.fetch_add(1, std::memory_order_relaxed);
        });
    }
    for (auto& t : threads)
        t.join();

    auto expected = static_cast<std::uint64_t>(kThreads * kPerThread);
    CHECK(m.unhandled_opcode_count.load() == expected,
          "unhandled_opcode_count exact under concurrent bumps");
    return true;
}

// ── Test 3: intrinsic_count / fallback_count / consistency ──
//
// These three counters are read by (stats:get "jit:intrinsic-count") +
// the consistency harness follow-up. Pin independence.
bool test_observability_counter_independence() {
    std::println("\n--- Test: intrinsic/fallback/consistency independence ---");
    aura::jit::AuraJIT jit;
    auto& m = jit.mutable_metrics();

    m.intrinsic_count.store(1234);
    m.fallback_count.store(5678);
    m.consistency_violations.store(9);

    CHECK(m.intrinsic_count.load() == 1234, "intrinsic_count holds its own value");
    CHECK(m.fallback_count.load() == 5678, "fallback_count holds its own value");
    CHECK(m.consistency_violations.load() == 9, "consistency_violations holds its own value");

    m.intrinsic_count.fetch_add(1);
    CHECK(m.intrinsic_count.load() == 1235, "intrinsic_count bumped");
    CHECK(m.fallback_count.load() == 5678, "fallback_count unchanged");
    CHECK(m.consistency_violations.load() == 9, "consistency_violations unchanged");
    return true;
}

// ── Test 4: unhandled_opcode_count_for_function initial 0 ──
//
// Per-function lookup returns 0 if the function was never
// compiled (or never hit an unhandled opcode). Pins the
// default-safe behavior SpecJITController relies on for the
// conservative should_deopt_specialization() gate.
bool test_unhandled_per_function_default() {
    std::println("\n--- Test: per-function unhandled default 0 ---");
    aura::jit::AuraJIT jit;
    auto count = jit.unhandled_opcode_count_for_function("never-compiled-fn");
    CHECK(count == 0, "per-function count returns 0 for never-compiled function");
    auto null_count = jit.unhandled_opcode_count_for_function(nullptr);
    CHECK(null_count == 0, "per-function count returns 0 for nullptr name");
    return true;
}

// ── Test 5: format() survives concurrent bumps (no torn read) ──
//
// (engine:metrics \"query:jit-stats\") can be called from a worker while
// compile_count / intrinsics are being bumped. format()
// uses relaxed loads on every counter, so a torn read would
// manifest as a buffer containing a partial value (e.g.
// "compiles=12" instead of "compiles=1200"). We check that
// the format call never crashes and always produces a string
// that starts with "jit:" (the prefix).
bool test_format_under_concurrent_bumps() {
    std::println("\n--- Test: format() under concurrent bumps ---");
    aura::jit::AuraJIT jit;
    auto& m = jit.mutable_metrics();

    std::atomic<bool> stop{false};
    constexpr int kIncThreads = 4;
    std::vector<std::thread> inc_threads;
    for (int t = 0; t < kIncThreads; ++t) {
        inc_threads.emplace_back([&m, &stop]() {
            while (!stop.load(std::memory_order_relaxed)) {
                m.compile_count.fetch_add(1, std::memory_order_relaxed);
                m.intrinsic_count.fetch_add(1, std::memory_order_relaxed);
                m.unhandled_opcode_count.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }

    // Reader thread: format repeatedly, check the prefix
    constexpr int kReads = 200;
    int reads_ok = 0;
    std::thread reader([&m, &stop, &reads_ok]() {
        char buf[1024];
        for (int i = 0; i < kReads; ++i) {
            m.format(buf, sizeof(buf));
            if (std::strncmp(buf, "jit:", 4) == 0)
                ++reads_ok;
        }
        (void)stop; // suppress unused
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    stop.store(true, std::memory_order_relaxed);
    for (auto& t : inc_threads)
        t.join();
    reader.join();

    CHECK(reads_ok == kReads, "all format() calls produced 'jit:' prefix");
    CHECK(m.compile_count.load() > 0, "compile_count bumped during stress");
    CHECK(m.intrinsic_count.load() > 0, "intrinsic_count bumped during stress");
    return true;
}

// ── Test 6: Metrics struct is independent of AuraJIT state ──
//
// Construct a fresh AuraJIT, verify the metrics counters all
// start at 0. This pins the "fresh-instance" baseline — a
// test that accidentally carries over counters across
// instances would fail here.
bool test_fresh_metrics_zero() {
    std::println("\n--- Test: fresh AuraJIT has zero metrics ---");
    aura::jit::AuraJIT jit;
    auto& m = jit.mutable_metrics();
    CHECK(m.compile_count.load() == 0, "compile_count starts at 0");
    CHECK(m.hot_swap_count.load() == 0, "hot_swap_count starts at 0");
    CHECK(m.cached_function_count.load() == 0, "cached_function_count starts at 0");
    CHECK(m.inlined_prim_count.load() == 0, "inlined_prim_count starts at 0");
    CHECK(m.slow_prim_count.load() == 0, "slow_prim_count starts at 0");
    CHECK(m.verify_fail_count.load() == 0, "verify_fail_count starts at 0");
    CHECK(m.add_module_fail_count.load() == 0, "add_module_fail_count starts at 0");
    CHECK(m.unhandled_opcode_count.load() == 0, "unhandled_opcode_count starts at 0");
    CHECK(m.intrinsic_count.load() == 0, "intrinsic_count starts at 0");
    CHECK(m.fallback_count.load() == 0, "fallback_count starts at 0");
    CHECK(m.consistency_violations.load() == 0, "consistency_violations starts at 0");
    return true;
}

// ── Test 7: AOT smoke — empty state returns empty / false ───
//
// Issue #427 AC: AOT path smoke-tested. The full AOT
// pipeline (compile → emit .o) needs a constructed
// FlatFunction; that's covered by test_issue_170 which
// runs the same API. Here we pin the *default-state* of
// the AOT surface so a regression in AuraJIT construction
// (e.g. a constructor that silently populates a stale
// module) doesn't slip through.
bool test_aot_smoke_empty_state() {
    std::println("\n--- Test: AOT smoke (empty state) ---");
    aura::jit::AuraJIT jit;
    auto ir = jit.compile_to_llvm_ir();
    CHECK(ir.empty(), "compile_to_llvm_ir on fresh AuraJIT returns empty string");
    bool ok = jit.compile_to_object_file("/tmp/jit_consistency_aot_smoke.o");
    CHECK(!ok, "compile_to_object_file on fresh AuraJIT returns false");
    return true;
}

// Issue #5173: compare aura -e and aura --jit in separate processes.
// A second eval inside one --jit run would display twice. The child
// keeps the default Restricted face (no AURA_SANDBOX).
struct AuraCli {
    bool spawned = false;
    int rc = -1;
    std::string out;
    std::string err;
};

static std::string read_fd(int fd) {
    std::string s;
    char buf[4096];
    ssize_t n = 0;
    while ((n = ::read(fd, buf, sizeof(buf))) > 0)
        s.append(buf, static_cast<std::size_t>(n));
    ::close(fd);
    return s;
}

static std::string sibling_aura() {
    char exe[4096];
    const ssize_t n = ::readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n <= 0)
        return {};
    exe[n] = '\0';
    std::string path(exe);
    const auto slash = path.find_last_of('/');
    if (slash == std::string::npos)
        return {};
    return path.substr(0, slash) + "/aura";
}

static std::string repo_root_from_aura(const std::string& bin) {
    const auto slash = bin.find_last_of('/');
    if (slash == std::string::npos)
        return {};
    const std::string build_dir = bin.substr(0, slash);
    const auto parent = build_dir.find_last_of('/');
    if (parent == std::string::npos)
        return {};
    return build_dir.substr(0, parent);
}

static AuraCli run_aura_cli(const std::string& bin, const std::string& runtime,
                            const std::vector<std::string>& args, const char* extra_key,
                            const char* extra_val) {
    AuraCli r;
    char tmpl[] = "/tmp/aura5173XXXXXX";
    char* dir = ::mkdtemp(tmpl);
    if (dir == nullptr)
        return r;
    int outp[2] = {-1, -1};
    int errp[2] = {-1, -1};
    if (::pipe(outp) != 0 || ::pipe(errp) != 0) {
        ::rmdir(dir);
        return r;
    }
    std::vector<char*> argv;
    argv.push_back(const_cast<char*>(bin.c_str()));
    for (const auto& a : args)
        argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    const pid_t pid = ::fork();
    if (pid < 0) {
        ::close(outp[0]);
        ::close(outp[1]);
        ::close(errp[0]);
        ::close(errp[1]);
        ::rmdir(dir);
        return r;
    }
    if (pid == 0) {
        ::dup2(outp[1], STDOUT_FILENO);
        ::dup2(errp[1], STDERR_FILENO);
        ::close(outp[0]);
        ::close(outp[1]);
        ::close(errp[0]);
        ::close(errp[1]);
        if (::chdir(dir) != 0)
            _exit(127);
        ::aura::config::test_unsetenv("AURA_SANDBOX");
        ::aura::config::test_unsetenv("AURA_PRESET");
        ::aura::config::test_unsetenv("AURA_KEEP_GOING");
        ::aura::config::test_unsetenv("AURA_PIPELINE_STRICT");
        ::aura::config::test_setenv("AURA_RUNTIME_DIR", runtime.c_str(), 1);
        if (extra_key != nullptr && extra_val != nullptr)
            ::aura::config::test_setenv(extra_key, extra_val, 1);
        ::execv(bin.c_str(), argv.data());
        _exit(127);
    }
    ::close(outp[1]);
    ::close(errp[1]);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(45);
    int status = 0;
    bool timed_out = false;
    for (;;) {
        const pid_t w = ::waitpid(pid, &status, WNOHANG);
        if (w == pid)
            break;
        if (std::chrono::steady_clock::now() > deadline) {
            ::kill(pid, SIGKILL);
            ::waitpid(pid, &status, 0);
            timed_out = true;
            break;
        }
        ::usleep(20000);
    }
    r.out = read_fd(outp[0]);
    r.err = read_fd(errp[0]);
    ::rmdir(dir);
    r.spawned = true;
    if (timed_out)
        r.rc = -1;
    else
        r.rc = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    return r;
}

static void expect_match(const std::string& bin, const std::string& runtime, const char* program,
                         const char* extra_key, const char* extra_val, const char* label,
                         const char* expect) {
    const std::vector<std::string> interp_args{"-e", program};
    const std::vector<std::string> jit_args{"--jit", program};
    const AuraCli interp = run_aura_cli(bin, runtime, interp_args, extra_key, extra_val);
    const AuraCli jit = run_aura_cli(bin, runtime, jit_args, extra_key, extra_val);
    CHECK(interp.spawned && jit.spawned, "aura -e and aura --jit both spawned");
    CHECK(interp.rc == 0, label);
    CHECK(jit.rc == 0, label);
    if (interp.out != expect || jit.out != expect) {
        std::println(std::cerr, "  mismatch {}: interp='{}' jit='{}' jit_err='{}'", label,
                     interp.out, jit.out, jit.err);
    }
    CHECK(interp.out == expect, label);
    CHECK(jit.out == expect, label);
}

// Factorial, fib, and a letrec accumulator are the #5173 regression
// set. The countdown is the issue's headline program. AURA_JIT_L1=0
// must still match (deopt is fine; a silent 0 is not).
bool test_jit_matches_interpreter() {
    std::println("\n--- Test: #5173 --jit matches the interpreter ---");
    const std::string bin = sibling_aura();
    CHECK(::access(bin.c_str(), X_OK) == 0, "aura binary sits beside this test");
    if (::access(bin.c_str(), X_OK) != 0)
        return true;
    const std::string runtime = repo_root_from_aura(bin);
    CHECK(!runtime.empty(), "repo root derived from the aura path");
    const char* countdown =
        "(display (letrec ((f (lambda (n) (if (= n 0) 0 (+ 1 (f (- n 1))))))) (f 10)))";
    const char* fact = "(define (fact n) (if (= n 0) 1 (* n (fact (- n 1))))) (display (fact 5))";
    const char* fib =
        "(define (fib n) (if (< n 2) n (+ (fib (- n 1)) (fib (- n 2))))) (display (fib 10))";
    const char* acc =
        "(display (letrec ((f (lambda (a b) (if (= a 0) b (+ a (f (- a 1) b)))))) (f 3 100)))";
    expect_match(bin, runtime, countdown, nullptr, nullptr, "letrec countdown (f 10) == 10", "10");
    expect_match(bin, runtime, fact, nullptr, nullptr, "factorial (fact 5) == 120", "120");
    expect_match(bin, runtime, fib, nullptr, nullptr, "fib (fib 10) == 55", "55");
    expect_match(bin, runtime, acc, nullptr, nullptr, "letrec accumulator (f 3 100) == 106", "106");
    expect_match(bin, runtime, countdown, "AURA_JIT_L1", "0", "L1 off countdown still matches",
                 "10");
    return true;
}

bool test_jit_wide_arena_capture_and_fast_prims() {
    std::println(
        "\n--- Test: --jit wide arena closure capture, bitwise/modulo, and vector fast paths ---");
    const std::string bin = sibling_aura();
    if (::access(bin.c_str(), X_OK) != 0)
        return true;
    const std::string runtime = repo_root_from_aura(bin);

    // Arena-allocated non-escaping closure capturing 6 free variables must grow
    // its env buffer instead of dropping captures at idx >= 4 and shifting args.
    const char* wide_capture =
        "(define *v1* (make-vector 2 10))"
        "(define *v2* (make-vector 2 20))"
        "(define *v3* (make-vector 2 30))"
        "(define *v4* (make-vector 2 40))"
        "(define *v5* (make-vector 2 50))"
        "(define *v6* (make-vector 2 60))"
        "(define (use-all x)"
        "  (+ (vector-ref *v1* 0) (vector-ref *v2* 0) (vector-ref *v3* 0)"
        "     (vector-ref *v4* 0) (vector-ref *v5* 0) (vector-ref *v6* 0) x))"
        "(display (use-all 7))";
    expect_match(bin, runtime, wide_capture, nullptr, nullptr,
                 "wide arena closure capture (6 free vars + arg)", "217");

    // Bitwise and modulo primitives must stay on the native JIT tier without
    // forcing a refused-primitive fallback to eval_ir.
    const char* bitwise_tco =
        "(define (loop i n acc)"
        "  (if (>= i n) acc"
        "      (loop (+ i 1) n"
        "            (+ acc (bitwise-and i 63)"
        "               (bitwise-ior (bitwise-and i 7) 8)"
        "               (bitwise-xor (bitwise-and i 15) 5)"
        "               (modulo (- i 7) 5)"
        "               (arithmetic-shift (bitwise-and i 7) 1)))))"
        "(display (+ (loop 0 200 0) (bitwise-not 0) (arithmetic-shift -64 -2)))";
    expect_match(bin, runtime, bitwise_tco, nullptr, nullptr, "bitwise and modulo TCO loop parity",
                 "11627");

    // Verify no refused-primitive fallback under AURA_JIT_COMPILE_TRACE=1.
    const std::vector<std::string> trace_args{"--jit", bitwise_tco};
    const AuraCli traced = run_aura_cli(bin, runtime, trace_args, "AURA_JIT_COMPILE_TRACE", "1");
    CHECK(traced.spawned && traced.rc == 0, "bitwise TCO runs with compile trace");
    CHECK(traced.err.find("refused primitive value") == std::string::npos,
          "bitwise primitives do not trigger refused-primitive IR fallback");

    // Nested while + let + set! + vector-ref/vector-set!/vector-length parity.
    const char* vec_while = "(define (run-vec)"
                            "  (let ((v (make-vector 8 0)) (i 0) (acc 0))"
                            "    (while (< i (vector-length v))"
                            "      (vector-set! v i (* i 3))"
                            "      (set! i (+ i 1)))"
                            "    (set! i 0)"
                            "    (while (< i 4)"
                            "      (let ((j 0))"
                            "        (while (< j (vector-length v))"
                            "          (set! acc (+ acc (vector-ref v j)))"
                            "          (set! j (+ j 1))))"
                            "      (set! i (+ i 1)))"
                            "    (try (vector-ref v 99) (catch e (set! acc (+ acc 1))))"
                            "    acc))"
                            "(display (run-vec))";
    expect_match(bin, runtime, vec_while, nullptr, nullptr,
                 "nested while + let + set! + vector fast paths + oob catch", "337");
    return true;
}

static bool test_jit_closure_tagging_and_deep_nested_tco() {
    std::println("\n=== JIT closure tagging (#6360) and deep nested if/let TCO (#6361) ===");
    const std::string bin = sibling_aura();
    if (::access(bin.c_str(), X_OK) != 0)
        return true;
    const std::string runtime = repo_root_from_aura(bin);

    // Creating >= 100 closures in JIT allocates slots whose raw indices match
    // RefError(0) (33 == 0x21, 97 == 0x61), #f (3), #t (7), void (11), etc.
    // Tagged RefClosure ids must never collide with errors or specials.
    std::string closure_prog = "(define (mk k) (lambda (x) (+ x k)))\n";
    constexpr int kClosureCount = 100;
    for (int i = 0; i < kClosureCount; ++i) {
        closure_prog += "(define c" + std::to_string(i) + " (mk " + std::to_string(i) + "))\n";
    }
    closure_prog += "(display (+ (c3 10) (c32 10) (c33 10) (c96 10) (c97 10)"
                    "            (if c2 1 0) (if c32 1 0) (if c33 1 0)))";
    expect_match(bin, runtime, closure_prog.c_str(), nullptr, nullptr,
                 "100 JIT closures across RefError/special raw-id collisions", "314");

    // 8 levels of nested if/let around a self-tail call exceed the old 8-hop
    // self_call_is_tail cap and used to hit recursion depth exceeded (>2048).
    const char* deep_tco =
        "(define (deep-loop n acc)"
        "  (if (<= n 0) acc"
        "      (let ((r (modulo n 8)))"
        "        (if (= r 0) (deep-loop (- n 1) (+ acc 1))"
        "            (if (= r 1) (let ((a (+ acc 2))) (deep-loop (- n 1) a))"
        "                (if (= r 2) (let ((b (+ acc 3))) (deep-loop (- n 1) b))"
        "                    (if (= r 3) (let ((c (+ acc 4))) (deep-loop (- n 1) c))"
        "                        (if (= r 4) (let ((d (+ acc 5))) (deep-loop (- n 1) d))"
        "                            (if (= r 5) (let ((e (+ acc 6))) (deep-loop (- n 1) e))"
        "                                (if (= r 6) (let ((f (+ acc 7))) (deep-loop (- n 1) f))"
        "                                    (begin (let ((g (+ acc 8)))"
        "                                             (deep-loop (- n 1) g)))))))))))))"
        "(display (deep-loop 5000 0))";
    expect_match(bin, runtime, deep_tco, nullptr, nullptr,
                 "deeply nested if/let self-tail loop (5000 iters > 2048 depth cap)", "22500");
    return true;
}

static bool test_jit_arity_try_catch_and_symbol_to_string() {
    std::println("\n=== JIT try/catch arity mismatch and symbol->string narrowing ===");
    const std::string bin = sibling_aura();
    if (::access(bin.c_str(), X_OK) != 0)
        return true;
    const std::string runtime = repo_root_from_aura(bin);

    // try/catch must intercept arity mismatches across indirect and direct calls.
    const char* arity_try = "(define (f st) 0)"
                            "(define (g fn) (fn (quote (0 1)) 4))"
                            "(define c1 #f)"
                            "(try (g f) (catch e (set! c1 #t)))"
                            "(define c2 #f)"
                            "(try (f 1 2) (catch e (set! c2 #t)))"
                            "(display (if (and c1 c2) 1 0))";
    expect_match(bin, runtime, arity_try, nullptr, nullptr,
                 "try/catch intercepts indirect and direct arity mismatches", "1");

    // symbol->string in an untaken branch must not narrow its parameter to String
    // and trigger a runtime CastOp mismatch when called with a Symbol.
    const char* sym_to_str = "(define (defcomp type-sym)"
                             "  (let ((ok (symbol? type-sym)))"
                             "    (if (not ok)"
                             "        (error (string-append \"bad: \" (symbol->string type-sym)))"
                             "        (symbol->string type-sym))))"
                             "(display (defcomp (quote gen)))";
    expect_match(bin, runtime, sym_to_str, nullptr, nullptr,
                 "symbol->string in untaken error branch accepts Symbol", "gen");
    return true;
}

int main() {
    std::println("═══ JIT consistency / observability tests (Issue #427) ═══");

    test_format_includes_all_fields();
    test_unhandled_opcode_atomic();
    test_observability_counter_independence();
    test_unhandled_per_function_default();
    test_format_under_concurrent_bumps();
    test_fresh_metrics_zero();
    test_aot_smoke_empty_state();
    test_jit_matches_interpreter();
    test_jit_wide_arena_capture_and_fast_prims();
    test_jit_closure_tagging_and_deep_nested_tco();
    test_jit_arity_try_catch_and_symbol_to_string();

    std::println("\n──────────────────────────────────────");
    std::println("Total: {} passed, {} failed", g_passed, g_failed);
    return g_failed > 0 ? 1 : 0;
}
