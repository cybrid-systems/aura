// @category: unit
// @reason: Issue #6331 (AC1, AC2, AC3, AC4): Unified JIT + interpreter hash
//          shard-lock domain regression test. Verifies zero data races, zero
//          lock-order inversions, no lost keys, and no torn values when JIT
//          hash probes/mutations run concurrently with interpreter hash-set!
//          and rehashes on the same table.
#include "compiler/dual_version_table.hh"
#include "compiler/runtime_shared.h"
#include "compiler/hash_meta.h"
#include "compiler/value_tags.h"
#include "core/runtime_config.hh"
#include "core/sandbox.hh"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <print>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

extern "C" {
std::int64_t aura_hash_alloc_tenant(std::int64_t owner_tenant);
std::uint64_t aura_hash_splitmix64(std::int64_t key);
std::uint64_t aura_hash_probe_slot(std::uint64_t hash, std::uint64_t idx, std::uint64_t cap);
}

namespace {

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

constexpr std::int64_t make_fixnum(std::int64_t v) noexcept {
    return v << 1;
}

void test_direct_jit_vs_shard_locked_rehash() {
    std::println("\n--- #6331 Test 1: Direct JIT C-ABI x shard-locked interpreter rehash ---");
    // Allocate a fresh hash table through the JIT runtime (small initial cap=8
    // so concurrent inserts trigger multiple rehashes).
    const std::int64_t raw_hv = aura_hash_alloc_tenant(0);
    const auto hidx = static_cast<std::size_t>(static_cast<std::uint64_t>(raw_hv) >> 6);
    const std::int64_t hv =
        static_cast<std::int64_t>((static_cast<std::uint64_t>(hidx) << 6) |
                                  (static_cast<std::uint64_t>(aura::compiler::types::RefHash)
                                   << aura::compiler::types::kRefTypeShift) |
                                  aura::compiler::types::kRefLowTag);
    check_case("6331: allocated shared hash table", raw_hv >= 0 && hv != 0);

    constexpr int kKeysPerWriter = 120;
    std::atomic<bool> writers_done{false};
    std::atomic<std::uint64_t> probe_hits{0};
    std::atomic<std::uint64_t> torn_reads{0};

    // Thread A: simulates interpreter hash-set! holding ONLY aura_hash_shard_mutex(hidx)
    // (no workspace write lock, matching #6227/#5274) and triggering repeated rehashes.
    std::thread interp_writer([&]() {
        for (int i = 1; i <= kKeysPerWriter; ++i) {
            const std::int64_t k = make_fixnum(i);
            const std::int64_t v = make_fixnum(i * 10);
            {
                const std::scoped_lock hlock(aura_hash_shard_mutex(hidx));
                auto* ht = g_hash_tables[hidx];
                const std::uint64_t used = ht->size + ht->tombstones();
                if (used * 10 > ht->capacity * 7) {
                    const std::uint64_t new_cap =
                        (ht->size * 10 > ht->capacity * 7) ? (ht->capacity * 2) : ht->capacity;
                    if (auto* grown = ht->rebuild(new_cap < 8 ? 8 : new_cap)) {
                        aura_retire_hash_table(ht);
                        g_hash_tables[hidx] = grown;
                        ht = grown;
                    }
                }
                auto meta = ht->metadata();
                auto keys = ht->keys();
                auto vals = ht->values();
                const std::uint64_t cap = ht->capacity;
                const std::uint64_t h = aura_hash_splitmix64(k);
                for (std::uint64_t step = 0; step < cap; ++step) {
                    const std::uint64_t slot = aura_hash_probe_slot(h, step, cap);
                    if (meta[slot] == aura::compiler::hash::kEmptySlot ||
                        (meta[slot] == 0x80 && keys[slot] == k)) {
                        if (meta[slot] == aura::compiler::hash::kEmptySlot)
                            ++ht->size;
                        meta[slot] = 0x80;
                        keys[slot] = k;
                        vals[slot] = v;
                        break;
                    }
                }
            }
            if ((i & 7) == 0)
                std::this_thread::yield();
        }
    });

    // Thread B: JIT aura_hash_set_checked on disjoint key range [1001..1000+kKeysPerWriter].
    std::thread jit_writer([&]() {
        for (int i = 1; i <= kKeysPerWriter; ++i) {
            const std::int64_t k = make_fixnum(1000 + i);
            const std::int64_t v = make_fixnum((1000 + i) * 10);
            const std::int64_t pair = aura_alloc_pair(k, v);
            (void)aura_hash_set_checked(hv, pair, 0, 0);
            if ((i & 7) == 0)
                std::this_thread::yield();
        }
    });

    // Threads C & D: JIT readers using BOTH aura_hash_ref_checked AND the
    // OpHashRef protocol (aura_hash_get_flat_table_locked -> probe -> aura_hash_shard_unlock).
    std::vector<std::thread> readers;
    for (int r = 0; r < 2; ++r) {
        readers.emplace_back([&, r]() {
            int iter = 0;
            while (!writers_done.load(std::memory_order_acquire) || iter < 64) {
                const int key_num = ((iter + r * 37) % kKeysPerWriter) + 1;
                const int target = (iter & 1) ? key_num : (1000 + key_num);
                const std::int64_t k = make_fixnum(target);
                const std::int64_t expect = make_fixnum(target * 10);

                if ((iter & 2) == 0) {
                    const std::int64_t got = aura_hash_ref_checked(hv, k, 0, 0);
                    if (got != 11) {
                        if (got == expect)
                            probe_hits.fetch_add(1, std::memory_order_relaxed);
                        else
                            torn_reads.fetch_add(1, std::memory_order_relaxed);
                    }
                } else {
                    const FlatHashTable* ht = aura_hash_get_flat_table_locked(hv);
                    if (ht != nullptr) {
                        const auto* meta = ht->metadata();
                        const auto* keys = ht->keys();
                        const auto* vals = ht->values();
                        const std::uint64_t cap = ht->capacity;
                        const std::uint64_t h = aura_hash_splitmix64(k);
                        for (std::uint64_t step = 0; step < cap; ++step) {
                            const std::uint64_t slot = aura_hash_probe_slot(h, step, cap);
                            const std::uint8_t m = meta[slot];
                            if (m == aura::compiler::hash::kEmptySlot)
                                break;
                            if (m == 0x80 && keys[slot] == k) {
                                if (vals[slot] == expect)
                                    probe_hits.fetch_add(1, std::memory_order_relaxed);
                                else
                                    torn_reads.fetch_add(1, std::memory_order_relaxed);
                                break;
                            }
                        }
                        aura_hash_shard_unlock(hv);
                    }
                }
                ++iter;
            }
        });
    }

    interp_writer.join();
    jit_writer.join();
    writers_done.store(true, std::memory_order_release);
    for (auto& t : readers)
        t.join();

    // Verify all 2*kKeysPerWriter keys are present with exact values and exact count.
    int missing = 0, miss_lo = 0, miss_hi = 0;
    int wrong = 0;
    for (int i = 1; i <= kKeysPerWriter; ++i) {
        for (int target : {i, 1000 + i}) {
            const std::int64_t got = aura_hash_ref_checked(hv, make_fixnum(target), 0, 0);
            if (got == 11) {
                ++missing;
                if (target < 1000)
                    ++miss_lo;
                else
                    ++miss_hi;
            } else if (got != make_fixnum(target * 10))
                ++wrong;
        }
    }
    std::uint64_t final_size = 0;
    {
        const std::scoped_lock rlock(aura_hash_registry_mutex());
        const std::scoped_lock slock(aura_hash_shard_mutex(hidx));
        final_size = g_hash_tables[hidx]->size;
    }
    std::println("  [info] hits={} torn={} missing={} (lo={} hi={}) wrong={} final_size={}",
                 probe_hits.load(), torn_reads.load(), missing, miss_lo, miss_hi, wrong,
                 final_size);
    check_case("6331: concurrent JIT x shard-locked rehash had zero torn reads",
               torn_reads.load() == 0 && probe_hits.load() > 0);
    check_case("6331: zero lost keys and exact final size",
               missing == 0 && wrong == 0 &&
                   final_size == static_cast<std::uint64_t>(2 * kKeysPerWriter));
}

void test_fiber_jit_and_interpreter_hash_concurrent(const char* argv0) {
    std::println("\n--- #6331 Test 2: Multi-fiber JIT x interpreter hash-set!/hash-ref ---");
    const auto bin = find_aura_bin(argv0);
    check_case("6331: aura binary with LLVM JIT available", !bin.empty());
    if (bin.empty())
        return;

    const auto dir = std::filesystem::temp_directory_path() /
                     ("aura-6331-hash-lock-" +
                      std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(dir);
    const auto prog = dir / "hash_stress.aura";
    {
        std::ofstream f(prog);
        f << R"aura(
(define shared-h (hash))

;; Pre-populate keys 0..63 so 2-arg hash-ref compiles to inline OpHashRef
;; and executes natively under concurrent rehashes.
(let init ((i 0))
  (if (< i 64)
      (begin (hash-set! shared-h i (* i 2)) (init (+ i 1)))
      0))

;; Hot recursive function compiled by Tier JIT (2-arg hash-ref -> OpHashRef).
(define (jit-probe-sum k n acc)
  (if (<= n 0)
      acc
      (let ((v (hash-ref shared-h (modulo (+ k n) 64))))
        (jit-probe-sum k (- n 1) (+ acc v)))))

;; Warm up native JIT before concurrent writes/rehashes begin.
(let warm ((i 0))
  (if (and (< i 4000)
           (= (hash-ref (engine:metrics "query:jit-stats-hash") "compiles" 0) 0))
      (begin
        (jit-probe-sum 0 4 0)
        (if (= (modulo i 32) 0) (fiber:yield))
        (warm (+ i 1)))
      0))

(define (writer-fiber base count)
  (let loop ((i 0))
    (if (< i count)
        (let ((k (+ base i)))
          (hash-set! shared-h k (* k 3))
          (if (= (modulo i 8) 0) (fiber:yield))
          (loop (+ i 1)))
        0)))

(define (reader-fiber base rounds)
  (let loop ((i 0) (bad 0))
    (if (< i rounds)
        (let* ((s (jit-probe-sum base 20 0))
               (ok (and (number? s) (>= s 0))))
          (fiber:yield)
          (loop (+ i 1) (if ok bad (+ bad 1))))
        bad)))

(let ((w1 (fiber:spawn (lambda () (writer-fiber 100 120))))
      (w2 (fiber:spawn (lambda () (writer-fiber 500 120))))
      (r1 (fiber:spawn (lambda () (reader-fiber 100 40))))
      (r2 (fiber:spawn (lambda () (reader-fiber 500 40)))))
  (let ((a (fiber:join w1))
        (b (fiber:join w2))
        (c (fiber:join r1))
        (d (fiber:join r2)))
    ;; Verify all inserted keys exist with exact values.
    (define (verify-range base count)
      (let loop ((i 0) (miss 0))
        (if (< i count)
            (let* ((k (+ base i))
                   (v (hash-ref shared-h k -1)))
              (loop (+ i 1) (if (= v (* k 3)) miss (+ miss 1))))
            miss)))
    (let ((miss (+ (verify-range 100 120) (verify-range 500 120)))
          (jm (engine:metrics "query:jit-stats-hash")))
      (display "RESULT bad=")
      (display (+ c d))
      (display " miss=")
      (display miss)
      (display " size=")
      (display (hash-length shared-h))
      (display " compiles=")
      (display (hash-ref jm "compiles" 0))
      (newline))))
)aura";
    }

    auto parse_metric = [](const std::string& text, std::string_view key) -> long long {
        const auto pos = text.find(key);
        if (pos == std::string::npos)
            return -1;
        return std::atoll(text.c_str() + pos + key.size());
    };

    const auto res = run_aura(bin, prog,
                              "AURA_TIER_JIT=1 AURA_TIER_JIT_SYNC=1 "
                              "AURA_TIER_JIT_HOT=2 AURA_TIER_JIT_TRACE=1");
    const long long bad = parse_metric(res.out, "bad=");
    const long long miss = parse_metric(res.out, "miss=");
    const long long sz = parse_metric(res.out, "size=");
    const long long compiles = parse_metric(res.out, "compiles=");
    const bool has_native = res.err.find("native call ok") != std::string::npos;
    std::println("  [info] rc={} bad={} miss={} size={} compiles={} native={}", res.rc, bad, miss,
                 sz, compiles, has_native);
    check_case("6331: multi-fiber JIT x interpreter hash ran real native JIT",
               res.rc == 0 && compiles > 0 && has_native);
    check_case("6331: multi-fiber JIT x interpreter hash had 0 bad, 0 miss, exact size 304",
               bad == 0 && miss == 0 && sz == 304);

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

} // namespace

int main(int argc, char** argv) {
    (void)argc;
    ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
    (void)&aura::compiler::rebind_rt::DualVersionTable::global();

    test_direct_jit_vs_shard_locked_rehash();
    test_fiber_jit_and_interpreter_hash_concurrent(argv[0]);

    std::println("\n=== test_hash_jit_interpreter_lock_domain: {} passed, {} failed ===", g_passed,
                 g_failed);
    return g_failed == 0 ? 0 : 1;
}
