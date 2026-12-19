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

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::remove_all(small_dir, ec);
    std::println("test_jit_disk_cache_6036: {}/{} passed", aura::test::g_passed,
                 aura::test::g_passed + aura::test::g_failed);
    return aura::test::g_failed == 0 ? 0 : 1;
}
