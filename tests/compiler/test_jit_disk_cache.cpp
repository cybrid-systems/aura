// @category: unit
// @reason: Issues #6036/#6037 - persistent JIT cache key sensitivity,
// format/checksum validation, atomic concurrent writes, 0600/0700 perms,
// LRU size limit, uncacheable refusal and profile-seed records.

#include "test_harness.hpp"

#include "compiler/jit_disk_cache.hh"

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace jc = aura::compiler::jit_cache;

namespace {
std::filesystem::path make_temp_dir() {
    static std::atomic<int> seq{0};
    auto p = std::filesystem::temp_directory_path() /
             ("aura-jit-cache-test-" + std::to_string(::getpid()) + "-" +
              std::to_string(seq.fetch_add(1)));
    std::error_code ec;
    std::filesystem::remove_all(p, ec);
    std::filesystem::create_directories(p);
    return p;
}
} // namespace

int main() {
    // Normalized AST: comments/whitespace do not affect the key.
    const auto a = jc::normalize_ast("(define (f x) ; note\n  (+ x 1))");
    const auto b = jc::normalize_ast("(define (f x)\n\t(+ x 1))");
    CHECK(a == b, "comment/whitespace normalize identically");
    jc::KeyInputs base;
    base.ast_canonical = a;
    base.dependency_fingerprint = "deps-1";
    base.profile_summary = "arg0=fixnum";
    base.tier = 1;
    base.target_triple = "aarch64-linux-gnu";
    base.cpu_features = "fp,asimd";
    base.build_id = "build-1";
    base.llvm_version = "23.1.7";
    base.abi_version = 3;
    base.config_bits = 0x55;
    const auto k0 = jc::compute_key(base);
    {
        auto other = base;
        other.ast_canonical = "(define (f x) (+ x 2))";
        CHECK(jc::compute_key(other) != k0, "AST changes the key");
        other = base;
        other.dependency_fingerprint = "deps-2";
        CHECK(jc::compute_key(other) != k0, "dependency fingerprint changes the key");
        other = base;
        other.profile_summary = "arg0={fixnum,float}";
        CHECK(jc::compute_key(other) != k0, "profile summary changes the key");
        other = base;
        other.tier = 2;
        CHECK(jc::compute_key(other) != k0, "tier changes the key");
        other = base;
        other.target_triple = "x86_64-linux-gnu";
        CHECK(jc::compute_key(other) != k0, "target triple changes the key");
        other = base;
        other.cpu_features = "avx2";
        CHECK(jc::compute_key(other) != k0, "cpu features change the key");
        other = base;
        other.build_id = "build-2";
        CHECK(jc::compute_key(other) != k0, "build id changes the key");
        other = base;
        other.llvm_version = "23.1.8";
        CHECK(jc::compute_key(other) != k0, "llvm version changes the key");
        other = base;
        other.abi_version = 4;
        CHECK(jc::compute_key(other) != k0, "ABI version changes the key");
        other = base;
        other.config_bits = 0x56;
        CHECK(jc::compute_key(other) != k0, "config bits change the key");
    }

    const auto dir = make_temp_dir();
    jc::DiskCache cache(dir, 1ull * 1024ull * 1024ull);
    CHECK(cache.store(k0, "payload-v1"), "store artifact");
    std::string got;
    CHECK(cache.lookup(k0, got) && got == "payload-v1", "lookup stored artifact");
    CHECK(cache.stats().hits == 1, "hit counter");
    struct stat st{};
    CHECK(::stat(dir.c_str(), &st) == 0 && (st.st_mode & 0777) == 0700, "cache dir is 0700");
    // Find the stored file and check 0600.
    bool found_regular = false;
    for (const auto& de : std::filesystem::directory_iterator(dir)) {
        if (de.is_regular_file()) {
            found_regular = true;
            stat(de.path().c_str(), &st);
            CHECK((st.st_mode & 0777) == 0600, "cache file is 0600");
        }
    }
    CHECK(found_regular, "artifact file exists");

    // Corrupt one byte: validation fails, file is deleted and counted.
    auto target = dir / "corrupt-target";
    {
        const auto k = jc::compute_key(base) ^ 0x1234ull;
        CHECK(cache.store(k, "artifact-body"), "store corrupt probe");
        std::filesystem::path stored;
        for (const auto& de : std::filesystem::directory_iterator(dir)) {
            if (de.is_regular_file() && de.file_size() > 20 &&
                de.path().filename().string().find("000000000000") != 0) {
                const auto s = de.file_size();
                (void)s;
                if (de.path().filename().string().starts_with([&] {
                        char buf[17];
                        std::snprintf(buf, sizeof(buf), "%016llx",
                                      static_cast<unsigned long long>(k));
                        return std::string(buf);
                    }())) {
                    stored = de.path();
                    break;
                }
            }
        }
        CHECK(!stored.empty(), "located stored file");
        if (!stored.empty()) {
            std::FILE* f = std::fopen(stored.c_str(), "r+b");
            CHECK(f != nullptr, "open for corruption");
            if (f != nullptr) {
                std::fseek(f, 12, SEEK_SET);
                const int byte = 0x7f;
                std::fwrite(&byte, 1, 1, f);
                std::fclose(f);
            }
            std::string out;
            CHECK(!cache.lookup(k, out), "corrupt artifact rejected");
            CHECK(cache.stats().corrupt >= 1, "corruption counter");
            CHECK(!std::filesystem::exists(stored), "corrupt file deleted");
        }
    }
    target.clear();

    // Uncacheable units are refused and never written.
    const auto k_uncache = jc::compute_key(base) ^ 0x5555ull;
    CHECK(!cache.store(k_uncache, "abs", false), "uncacheable store refused");
    CHECK(cache.stats().not_cacheable >= 1, "not-cacheable counter");
    std::string miss;
    CHECK(!cache.lookup(k_uncache, miss), "uncacheable artifact absent");

    // Concurrent writers for one key: atomic rename leaves complete content.
    const auto k_conc = jc::compute_key(base) ^ 0x7777ull;
    std::vector<std::thread> writers;
    for (int t = 0; t < 4; ++t) {
        writers.emplace_back(
            [&cache, k_conc, t] { cache.store(k_conc, "complete-payload-" + std::to_string(t)); });
    }
    for (auto& th : writers)
        th.join();
    std::string conc;
    CHECK(cache.lookup(k_conc, conc), "concurrent result readable");
    CHECK(conc.starts_with("complete-payload-"), "concurrent write fully valid");

    // Profile seed round trip (P13).
    const auto k_seed = jc::compute_key(base) ^ 0x8888ull;
    CHECK(cache.store_profile_seed(k_seed, "seed=8;x=fixnum"), "store seed");
    std::string seed;
    CHECK(cache.lookup_profile_seed(k_seed, seed) && seed == "seed=8;x=fixnum", "lookup seed");

    // LRU size limit: storing many 2 KiB artifacts under a 6 KiB cap evicts.
    const auto small_dir = make_temp_dir();
    jc::DiskCache small(small_dir, 6000);
    std::string payload(2000, 'x');
    for (std::uint64_t i = 0; i < 8; ++i) {
        const auto k = jc::compute_key(base) ^ (0x9000ull + i);
        CHECK(small.store(k, payload), "store under lru");
    }
    CHECK(small.stats().evictions > 0, "lru evictions");
    CHECK(small.stats().bytes <= 6000, "lru bytes bounded");

    // Issue #6158: 6,000+ files under cap must perform 0 directory scans on writes.
    const auto big_dir = make_temp_dir();
    {
        std::error_code mk_ec;
        std::filesystem::create_directories(big_dir, mk_ec);
        for (int i = 0; i < 6100; ++i) {
            std::ofstream out(big_dir / ("dummy_" + std::to_string(i) + ".auc"),
                              std::ios::binary | std::ios::out | std::ios::trunc);
            out << "x";
        }
        jc::DiskCache big_cache(big_dir, 64ull * 1024ull * 1024ull);
        // First write initializes the in-memory byte ledger off-lock.
        const auto k_init = jc::compute_key(base) ^ 0xA000ull;
        CHECK(big_cache.store(k_init, "init-payload"), "6158 initial store");
        big_cache.reset_stats_for_test();
        for (std::uint64_t i = 0; i < 32; ++i) {
            const auto k = jc::compute_key(base) ^ (0xA100ull + i);
            CHECK(big_cache.store(k, "under-cap-payload"), "6158 under-cap store");
            CHECK(big_cache.store_profile_seed(k ^ 0xFFull, "profile=1:2"),
                  "6158 under-cap seed store");
        }
        const auto st = big_cache.stats();
        CHECK(st.dir_scans == 0, "6158 zero dir scans under cap with 6100 files");
        CHECK(st.locked_scan_ns == 0, "6158 zero locked scan time");
    }

    // Issue #6158: hot-seed deduplication skips redundant disk writes.
    {
        const auto dedup_dir = make_temp_dir();
        jc::DiskCache dedup_cache(dedup_dir, 4ull * 1024ull * 1024ull);
        CHECK(dedup_cache.record_hot_profile_seed("fn-hot", 7u, "profile=1:2"),
              "6158 first hot seed write");
        const auto writes_after_first = dedup_cache.stats().writes;
        CHECK(dedup_cache.record_hot_profile_seed("fn-hot", 7u, "profile=1:2"),
              "6158 duplicate hot seed dedup");
        CHECK(dedup_cache.stats().writes == writes_after_first,
              "6158 duplicate hot seed skips disk write");
        CHECK(dedup_cache.stats().seed_dedup_skips >= 1, "6158 dedup skip counter incremented");
        CHECK(dedup_cache.record_hot_profile_seed("fn-hot", 7u, "profile=1:3"),
              "6158 changed hot seed writes again");
        CHECK(dedup_cache.stats().writes == writes_after_first + 1,
              "6158 changed hot seed updates disk");
        std::error_code rm_ec;
        std::filesystem::remove_all(dedup_dir, rm_ec);
    }

    // Issue #6158: async .seed persistence writes off main thread with zero sync seed writes.
    {
        const auto async_dir = make_temp_dir();
        jc::DiskCache async_cache(async_dir, 4ull * 1024ull * 1024ull);
        const auto k_async = jc::compute_key(base) ^ 0xB000ull;
        CHECK(async_cache.enqueue_profile_seed(k_async, "profile=10:20"),
              "6158 enqueue profile seed");
        CHECK(async_cache.enqueue_profile_seed(k_async, "profile=10:20"),
              "6158 enqueue duplicate profile seed deduped");
        CHECK(async_cache.enqueue_hot_profile_seed("fn-async", 9u, "profile=10:20"),
              "6158 enqueue hot profile seed");
        async_cache.flush_async_writes();
        const auto st = async_cache.stats();
        CHECK(st.seed_sync_writes == 0, "6158 zero sync seed writes on async path");
        CHECK(st.seed_async_writes == 2, "6158 two async seed writes completed");
        CHECK(st.seed_dedup_skips >= 1, "6158 async dedup skip counted");
        std::string loaded_seed;
        CHECK(async_cache.lookup_profile_seed(k_async, loaded_seed) &&
                  loaded_seed == "profile=10:20",
              "6158 async profile seed readable");
        std::string loaded_hot;
        CHECK(async_cache.lookup_hot_profile_seed("fn-async", 9u, loaded_hot) &&
                  loaded_hot == "profile=10:20",
              "6158 async hot seed readable");
        std::error_code rm_ec;
        std::filesystem::remove_all(async_dir, rm_ec);
    }

    // Issue #6158: concurrent readers, writers, eviction, and async seed writes.
    {
        const auto stress_dir = make_temp_dir();
        jc::DiskCache stress_cache(stress_dir, 8192);
        std::string big_val(1800, 'z');
        std::vector<std::thread> threads;
        for (int t = 0; t < 4; ++t) {
            threads.emplace_back([&stress_cache, &base, &big_val, t] {
                for (std::uint64_t i = 0; i < 12; ++i) {
                    const auto k = jc::compute_key(base) ^ (0xC000ull + (t * 32ull) + i);
                    (void)stress_cache.store(k, big_val);
                    (void)stress_cache.enqueue_hot_profile_seed("fn-stress-" + std::to_string(t),
                                                                1u, "profile=" + std::to_string(i));
                    std::string out;
                    (void)stress_cache.lookup(k, out);
                }
            });
        }
        for (auto& th : threads)
            th.join();
        stress_cache.flush_async_writes();
        CHECK(stress_cache.stats().locked_scan_ns == 0, "6158 concurrent zero locked scan time");
        CHECK(stress_cache.stats().evictions > 0, "6158 concurrent evictions triggered");
        std::error_code rm_ec;
        std::filesystem::remove_all(stress_dir, rm_ec);
    }

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::remove_all(small_dir, ec);
    std::filesystem::remove_all(big_dir, ec);
    std::println("test_jit_disk_cache_6036: {}/{} passed", aura::test::g_passed,
                 aura::test::g_passed + aura::test::g_failed);
    return aura::test::g_failed == 0 ? 0 : 1;
}
