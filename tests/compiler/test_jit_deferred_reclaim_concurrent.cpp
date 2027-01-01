// @category: unit
// @reason: Issue #6330 (AC1, AC2, AC3, AC5): Multi-worker concurrent JIT hot execution
//          x mutate:rebind / hot-swap recompilation / invalidate x GC stress
//          regression test for deferred quiescent JIT code-page reclamation.
#include "compiler/aura_jit.h"
#include "compiler/aura_jit_bridge.h"
#include "compiler/runtime_shared.h"
#include "compiler/dual_version_table.hh"
#include "core/runtime_config.hh"
#include "core/sandbox.hh"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <print>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

import std;

extern "C" void aura_jit_frame_enter();
extern "C" void aura_jit_frame_leave();

namespace {

using JitFnPtr = std::int64_t (*)(std::int64_t*, std::uint32_t);

int g_passed = 0;
int g_failed = 0;

void check_case(const char* name, bool ok) {
    if (ok) {
        ++g_passed;
        std::println("  [PASS] {}", name);
    } else {
        ++g_failed;
        std::println("  [FAIL] {}", name);
    }
}

int standalone_linear_enforce_ok(void*, std::uint32_t) {
    return 0;
}

std::string shell_quote(const std::filesystem::path& p) {
    std::string s = p.string();
    std::string out = "'";
    for (char c : s) {
        if (c == '\'')
            out += "'\\''";
        else
            out += c;
    }
    out += "'";
    return out;
}

std::string read_text_file(const std::filesystem::path& p) {
    std::ifstream f(p);
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

std::filesystem::path find_aura_bin(const char* argv0) {
    if (const char* env = std::getenv("AURA_BIN"); env != nullptr && *env != '\0')
        return std::filesystem::path(env);
    std::vector<std::filesystem::path> candidates;
    // #6334: prefer the sibling aura binary in the same build directory
    // (e.g. build_tsan/aura for build_tsan/test_*) before falling back to
    // Release build/aura, avoiding TSAN/non-TSAN shared-library mismatch.
    if (argv0 != nullptr && *argv0 != '\0') {
        std::error_code ec;
        const auto self = std::filesystem::weakly_canonical(argv0, ec);
        if (!ec)
            candidates.push_back(self.parent_path() / "aura");
    }
    candidates.emplace_back("aura");
    candidates.emplace_back("build/aura");
    for (const auto& c : candidates) {
        std::error_code ec;
        if (std::filesystem::is_regular_file(c, ec))
            return std::filesystem::weakly_canonical(c, ec);
    }
    return {};
}

struct SubprocessResult {
    int rc = -1;
    std::string out;
    std::string err;
};

SubprocessResult run_aura(const std::filesystem::path& bin, const std::filesystem::path& prog,
                          std::string_view extra_env) {
    const auto dir = prog.parent_path();
    const auto out_path = dir / "out.txt";
    const auto err_path = dir / "err.txt";
    std::string cmd = "env " + std::string(extra_env) + " " + shell_quote(bin) +
                      " --quiet --preset ci " + shell_quote(prog) + " > " + shell_quote(out_path) +
                      " 2> " + shell_quote(err_path);
    SubprocessResult r;
    r.rc = std::system(cmd.c_str());
    r.out = read_text_file(out_path);
    r.err = read_text_file(err_path);
    return r;
}

JitFnPtr compile_const_fn(aura::jit::AuraJIT& jit, const char* name, std::int64_t val) {
    aura::jit::FlatInstruction insts[2] = {};
    constexpr std::uint32_t kOpConstI64Local = 1;
    constexpr std::uint32_t kOpReturnLocal = 20;
    insts[0].opcode = kOpConstI64Local;
    insts[0].ops[0] = 0;
    insts[0].ops[1] = static_cast<std::uint32_t>(val);
    insts[1].opcode = kOpReturnLocal;
    insts[1].ops[0] = 0;
    aura::jit::FlatBlock blk{0, insts, 2};
    std::uint8_t tags[1] = {0};
    aura::jit::FlatFunction fn{};
    fn.name = name;
    fn.entry_block = 0;
    fn.local_count = 1;
    fn.arg_count = 0;
    fn.blocks = &blk;
    fn.num_blocks = 1;
    fn.const_tags = tags;
    return jit.compile(fn);
}

void test_concurrent_jit_hotswap_and_invalidate() {
    std::println("\n--- #6330 Test 1: Multi-worker AuraJIT hot-swap + invalidate ---");
    aura_set_linear_post_mutate_enforce_fn(&standalone_linear_enforce_ok, nullptr);
    aura_jit_set_linear_env_none();

    aura::jit::AuraJIT jit;

    constexpr std::int64_t kBaseVal = 100;
    constexpr int kMutIters = 40;
    constexpr int kReaders = 4;

    auto init0 = compile_const_fn(jit, "hot_fn_0", kBaseVal);
    auto init1 = compile_const_fn(jit, "hot_fn_1", kBaseVal);
    auto initp = compile_const_fn(jit, "pref_fn_0", kBaseVal);
    check_case("6330: initial compile hot_fn_0/1/pref_fn_0",
               init0 != nullptr && init1 != nullptr && initp != nullptr);

    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> total_calls{0};
    std::atomic<std::uint64_t> bad_values{0};

    std::vector<std::thread> readers;
    readers.reserve(kReaders);
    for (int r = 0; r < kReaders; ++r) {
        readers.emplace_back([&, r]() {
            const char* names[3] = {"hot_fn_0", "hot_fn_1", "pref_fn_0"};
            std::int64_t dummy = 0;
            std::uint64_t local_calls = 0;
            while (!stop.load(std::memory_order_acquire) || local_calls < 64) {
                const char* target = names[(local_calls + static_cast<std::uint64_t>(r)) % 3];
                {
                    const AuraJitHostCodeGuard guard;
                    void* raw = jit.get_function_ptr(target);
                    if (raw != nullptr) {
                        auto fn = reinterpret_cast<JitFnPtr>(raw);
                        aura_jit_frame_enter();
                        const std::int64_t tagged = fn(&dummy, 0);
                        aura_jit_frame_leave();
                        const std::int64_t val = tagged >> 1;
                        if ((tagged & 1) != 0 || val < kBaseVal ||
                            val > kBaseVal + kMutIters + 10) {
                            bad_values.fetch_add(1, std::memory_order_relaxed);
                        }
                        ++local_calls;
                    }
                }
                if ((local_calls & 31u) == 0u)
                    std::this_thread::yield();
            }
            total_calls.fetch_add(local_calls, std::memory_order_relaxed);
        });
    }

    std::thread writer0([&]() {
        for (int i = 1; i <= kMutIters; ++i) {
            auto fn0 = compile_const_fn(jit, "hot_fn_0", kBaseVal + i);
            if (fn0 == nullptr)
                bad_values.fetch_add(1, std::memory_order_relaxed);
            if ((i % 4) == 0) {
                jit.invalidate("hot_fn_0");
                auto fn0b = compile_const_fn(jit, "hot_fn_0", kBaseVal + i);
                if (fn0b == nullptr)
                    bad_values.fetch_add(1, std::memory_order_relaxed);
            }
            std::this_thread::yield();
        }
    });

    std::thread writer1([&]() {
        for (int i = 1; i <= kMutIters; ++i) {
            auto fn1 = compile_const_fn(jit, "hot_fn_1", kBaseVal + i);
            auto fnp = compile_const_fn(jit, "pref_fn_0", kBaseVal + i);
            if (fn1 == nullptr || fnp == nullptr)
                bad_values.fetch_add(1, std::memory_order_relaxed);
            if ((i % 5) == 0) {
                jit.invalidate_prefix("pref_");
                auto fnpb = compile_const_fn(jit, "pref_fn_0", kBaseVal + i);
                if (fnpb == nullptr)
                    bad_values.fetch_add(1, std::memory_order_relaxed);
            }
            std::this_thread::yield();
        }
    });

    writer0.join();
    writer1.join();
    stop.store(true, std::memory_order_release);
    for (auto& t : readers)
        t.join();

    (void)jit.drain_retired_if_quiescent();
    check_case("6330: concurrent hot-swap executed calls with zero bad values",
               total_calls.load() > 0 && bad_values.load() == 0);
    check_case("6330: retired queue fully drained after quiescence",
               jit.retired_tracker_count() == 0 && jit.reclaimed_tracker_count() > 0);
    std::println("  [info] calls={} reclaimed={}", total_calls.load(),
                 jit.reclaimed_tracker_count());

    aura_set_linear_post_mutate_enforce_fn(nullptr, nullptr);
}

void test_bounded_retired_queue_high_freq() {
    std::println("\n--- #6330 Test 2: Bounded retired queue under high-freq rebind ---");
    aura_set_linear_post_mutate_enforce_fn(&standalone_linear_enforce_ok, nullptr);
    aura_jit_set_linear_env_none();

    aura::jit::AuraJIT jit;
    // Explicit AC1 check: while an AuraJitHostCodeGuard is active, invalidate
    // must defer reclamation instead of removing the tracker immediately.
    {
        auto pinned_fn = compile_const_fn(jit, "pinned_rebind_fn", 4242);
        check_case("6330: pinned fn compiled", pinned_fn != nullptr);
        std::size_t retired_while_pinned = 0;
        bool quiescent_while_pinned = true;
        {
            const AuraJitHostCodeGuard pin_guard;
            quiescent_while_pinned = aura_jit_code_quiescent();
            jit.invalidate("pinned_rebind_fn");
            retired_while_pinned = jit.retired_tracker_count();
            std::int64_t dummy = 0;
            const std::int64_t res = pinned_fn(&dummy, 0);
            check_case("6330: pinned retired fn remains callable until unpin", res == (4242 << 1));
        }
        check_case("6330: invalidate defers reclaim while host guard is held",
                   !quiescent_while_pinned && retired_while_pinned == 1);
        check_case("6330: unpin drains deferred tracker at quiescence",
                   aura_jit_code_quiescent() && jit.retired_tracker_count() == 0);
    }

    constexpr int kCycles = 48;
    std::size_t max_retired = 0;
    for (int i = 0; i < kCycles; ++i) {
        auto fn = compile_const_fn(jit, "bounded_rebind_fn", 1000 + i);
        if (fn == nullptr) {
            check_case("6330: bounded cycle compile", false);
            return;
        }
        std::int64_t dummy = 0;
        {
            const AuraJitHostCodeGuard guard;
            const std::int64_t res = fn(&dummy, 0);
            if (res != ((1000 + i) << 1)) {
                check_case("6330: bounded cycle result", false);
                return;
            }
        }
        jit.invalidate("bounded_rebind_fn");
        const std::size_t cur_retired = jit.retired_tracker_count();
        if (cur_retired > max_retired)
            max_retired = cur_retired;
    }
    jit.invalidate_all();
    (void)jit.drain_retired_if_quiescent();
    check_case("6330: retired queue bounded at quiescence (max_retired == 0)", max_retired == 0);
    check_case("6330: all high-freq cycles reclaimed",
               jit.retired_tracker_count() == 0 &&
                   jit.reclaimed_tracker_count() >= static_cast<std::size_t>(kCycles));

    aura_set_linear_post_mutate_enforce_fn(nullptr, nullptr);
}

void test_multiworker_fiber_jit_rebind_gc(const char* argv0) {
    std::println("\n--- #6330 Test 3: Multi-worker Fiber JIT x mutate:rebind x GC ---");
    const auto bin = find_aura_bin(argv0);
    check_case("6330: aura binary with LLVM JIT available", !bin.empty());
    if (bin.empty())
        return;

    const auto dir = std::filesystem::temp_directory_path() /
                     ("aura-6330-jit-rebind-" +
                      std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(dir);
    const auto prog = dir / "stress.aura";
    {
        std::ofstream f(prog);
        f << R"aura(
(set-code "(define (f n) (if (<= n 0) 1 (+ 1 (f (- n 1)))))
(define (caller n) (+ (f n) 10))")
(eval-current)
(typecheck-current)

;; Warm up native JIT before concurrent rebind + GC begins.
(let warm ((i 0))
  (if (and (< i 4000)
           (= (hash-ref (engine:metrics "query:jit-stats-hash") "compiles" 0) 0))
      (begin
        (caller 10)
        (if (= (modulo i 32) 0) (fiber:yield))
        (warm (+ i 1)))
      0))

(define (reader-loop base iters)
  (let loop ((i 0) (bad 0) (errs 0))
    (if (< i iters)
        (let* ((arg (+ 8 (modulo (+ base i) 12)))
               (v (try (caller arg) (catch (e) -999999)))
               (is-err (and (number? v) (= v -999999)))
               (ok (and (not is-err) (number? v) (>= v (+ arg 11)) (<= v (+ arg 60)))))
          (fiber:yield)
          (loop (+ i 1)
                (if (or ok is-err) bad (+ bad 1))
                (if is-err (+ errs 1) errs)))
        (list bad errs))))

(define (writer-loop n)
  (let loop ((i 2))
    (if (<= i (+ n 1))
        (begin
          (mutate :rebind "f"
                  (string-append "(lambda (n) (if (<= n 0) " (number->string i) " (+ 1 (f (- n 1)))))")
                  "rebind")
          (fiber:yield)
          (loop (+ i 1)))
        0)))

(define (gc-loop n)
  (let loop ((i 0))
    (if (< i n)
        (begin
          (gc-heap)
          (fiber:yield)
          (loop (+ i 1)))
        0)))

(let ((r1 (fiber:spawn (lambda () (reader-loop 0 100))))
      (r2 (fiber:spawn (lambda () (reader-loop 100 100))))
      (r3 (fiber:spawn (lambda () (reader-loop 200 100))))
      (r4 (fiber:spawn (lambda () (reader-loop 300 100))))
      (w1 (fiber:spawn (lambda () (writer-loop 16))))
      (g1 (fiber:spawn (lambda () (gc-loop 12)))))
  (let ((a (fiber:join r1))
        (b (fiber:join r2))
        (c (fiber:join r3))
        (d (fiber:join r4))
        (w (fiber:join w1))
        (g (fiber:join g1))
        (jm (engine:metrics "query:jit-stats-hash")))
    (display "RESULT bad=")
    (display (+ (car a) (car b) (car c) (car d)))
    (display " errs=")
    (display (+ (car (cdr a)) (car (cdr b)) (car (cdr c)) (car (cdr d))))
    (display " compiles=")
    (display (hash-ref jm "compiles" 0))
    (newline)))
)aura";
    }

    auto parse_metric = [](const std::string& text, std::string_view key) -> long long {
        const auto pos = text.find(key);
        if (pos == std::string::npos)
            return -1;
        return std::atoll(text.c_str() + pos + key.size());
    };

    const auto async_res = run_aura(
        bin, prog, "AURA_SANDBOX=off AURA_TIER_JIT=1 AURA_TIER_JIT_HOT=2 AURA_TIER_JIT_TRACE=1");
    const long long async_bad = parse_metric(async_res.out, "bad=");
    const long long async_errs = parse_metric(async_res.out, "errs=");
    const long long async_compiles = parse_metric(async_res.out, "compiles=");
    const bool async_has_native = async_res.err.find("native call ok") != std::string::npos;
    const bool async_no_stub = async_res.err.find("LLVM not linked") == std::string::npos;
    std::println("  [info] async rc={} bad={} errs={} compiles={} native={}", async_res.rc,
                 async_bad, async_errs, async_compiles, async_has_native);

    check_case("6330: async Fiber JIT x rebind x GC exited cleanly with real LLVM JIT",
               async_res.rc == 0 && async_no_stub && async_compiles > 0 && async_has_native);
    check_case("6330: async Fiber JIT x rebind x GC had zero reader errors and zero bad values",
               async_bad == 0 && async_errs == 0);

    const auto sync_res = run_aura(bin, prog,
                                   "AURA_SANDBOX=off AURA_TIER_JIT=1 AURA_TIER_JIT_SYNC=1 "
                                   "AURA_TIER_JIT_HOT=2 AURA_TIER_JIT_TRACE=1");
    const long long sync_bad = parse_metric(sync_res.out, "bad=");
    const long long sync_errs = parse_metric(sync_res.out, "errs=");
    const long long sync_compiles = parse_metric(sync_res.out, "compiles=");
    const bool sync_has_native = sync_res.err.find("native call ok") != std::string::npos;
    const bool sync_no_stub = sync_res.err.find("LLVM not linked") == std::string::npos;
    std::println("  [info] sync rc={} bad={} errs={} compiles={} native={}", sync_res.rc, sync_bad,
                 sync_errs, sync_compiles, sync_has_native);

    check_case("6330: sync Fiber JIT x rebind x GC exited cleanly with real LLVM JIT",
               sync_res.rc == 0 && sync_no_stub && sync_compiles > 0 && sync_has_native);
    check_case("6330: sync Fiber JIT x rebind x GC had zero reader errors and zero bad values",
               sync_bad == 0 && sync_errs == 0);

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

} // namespace

int main(int argc, char** argv) {
    (void)argc;
    ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
    (void)&aura::compiler::rebind_rt::DualVersionTable::global();
    test_concurrent_jit_hotswap_and_invalidate();
    test_bounded_retired_queue_high_freq();
    test_multiworker_fiber_jit_rebind_gc(argv[0]);

    std::println("\n=== test_jit_deferred_reclaim_concurrent: {} passed, {} failed ===", g_passed,
                 g_failed);
    return g_failed == 0 ? 0 : 1;
}
