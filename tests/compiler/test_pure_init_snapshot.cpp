// test_pure_init_snapshot.cpp - Issue #6102 (I4): Pure-Init value snapshot
// codec, #5213 trust boundary, conservative purity analysis, end-to-end
// module cold/warm equivalence & speedup, impure counterexamples, and
// unified #6037 profile seed prewarm.

#include "compiler/jit_disk_cache.hh"
#include "compiler/pure_init_snapshot.hh"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

import aura.compiler.service;
import aura.compiler.value;

namespace {

int g_failures = 0;

void check(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++g_failures;
    }
}

std::filesystem::path make_temp_dir(const char* prefix) {
    static int seq = 0;
    const auto base =
        std::filesystem::temp_directory_path() /
        (std::string(prefix) + "-" + std::to_string(::getpid()) + "-" + std::to_string(++seq));
    std::error_code ec_val;
    std::filesystem::remove_all(base, ec_val);
    std::filesystem::create_directories(base, ec_val);
    return base;
}

void write_text_file(const std::filesystem::path& path, std::string_view text) {
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    ofs.write(text.data(), static_cast<std::streamsize>(text.size()));
    ofs.flush();
}

void test_codec_and_security() {
    namespace pi = aura::compiler::pure_init;

    std::vector<pi::SnapshotEntry> entries;
    {
        pi::SnapshotEntry e0;
        e0.form_index = 1;
        e0.name = "const-int";
        e0.value.data = static_cast<std::int64_t>(42);
        entries.push_back(std::move(e0));
    }
    {
        pi::SnapshotEntry e1;
        e1.form_index = 2;
        e1.name = "const-list";
        pi::ListVal lv;
        lv.elements.push_back(pi::SerializedValue{pi::StringVal{"alpha"}});
        lv.elements.push_back(pi::SerializedValue{pi::KeywordVal{"beta"}});
        lv.elements.push_back(pi::SerializedValue{true});
        e1.value.data = std::move(lv);
        entries.push_back(std::move(e1));
    }
    {
        pi::SnapshotEntry e2;
        e2.form_index = 3;
        e2.name = "const-hash";
        pi::HashVal hv;
        hv.keys.push_back(pi::SerializedValue{pi::StringVal{"k1"}});
        hv.values.push_back(pi::SerializedValue{static_cast<std::int64_t>(100)});
        hv.keys.push_back(pi::SerializedValue{pi::StringVal{"k2"}});
        hv.values.push_back(pi::SerializedValue{3.5});
        e2.value.data = std::move(hv);
        entries.push_back(std::move(e2));
    }

    const std::uint64_t src_hash = pi::hash_bytes("module-source-v1");
    const std::uint64_t dep_hash = 0x123456789abcdef0ull;
    const std::uint32_t cfg_bits = 0x5u;
    const pi::KeyInputs expected_key{"/tmp/m.aura", src_hash, dep_hash, cfg_bits};

    std::string encoded;
    check(pi::encode_snapshot(expected_key, entries, encoded), "encode_snapshot succeeds");

    std::vector<pi::SnapshotEntry> decoded;
    check(pi::decode_snapshot(encoded, expected_key, decoded),
          "decode_snapshot succeeds on valid bytes");
    check(decoded.size() == 3, "decoded entry count matches");
    check(decoded[0].name == "const-int" && std::get<std::int64_t>(decoded[0].value.data) == 42,
          "decoded int matches");

    // Corrupt checksum, magic, config_bits, source_hash, deps_hash all fail safely.
    {
        std::string bad = encoded;
        bad.back() ^= static_cast<char>(0x5a);
        check(!pi::decode_snapshot(bad, expected_key, decoded), "corrupt payload rejected");
    }
    {
        std::string bad = encoded;
        bad[0] = 'X';
        check(!pi::decode_snapshot(bad, expected_key, decoded), "bad magic rejected");
    }
    check(!pi::decode_snapshot(encoded, {"/tmp/m.aura", src_hash, dep_hash, cfg_bits ^ 0x10u},
                               decoded),
          "config_bits mismatch rejected");
    check(!pi::decode_snapshot(encoded, {"/tmp/m.aura", src_hash + 1, dep_hash, cfg_bits}, decoded),
          "source_hash mismatch rejected");
    check(!pi::decode_snapshot(encoded, {"/tmp/m.aura", src_hash, dep_hash + 1, cfg_bits}, decoded),
          "deps_hash mismatch rejected");

    // Disk cache #5213 permissions (0700 dir, 0600 file).
    const auto dir = make_temp_dir("aura-pure-init-unit");
    pi::SnapshotDiskCache cache(dir, 1ull * 1024ull * 1024ull);
    pi::KeyInputs ki{"/tmp/m.aura", src_hash, dep_hash, cfg_bits};
    check(cache.store(ki, entries), "disk store succeeds");

    struct stat dir_st{};
    check(::stat(dir.c_str(), &dir_st) == 0 && (dir_st.st_mode & 0777u) == 0700u,
          "snapshot dir is 0700");

    std::vector<pi::SnapshotEntry> disk_out;
    check(cache.lookup(ki, disk_out) && disk_out.size() == 3, "disk lookup hits");
    check(cache.stats().hits == 1 && cache.stats().writes == 1, "disk stats track hit/write");

    std::error_code ec_val;
    std::filesystem::remove_all(dir, ec_val);
}

void test_hot_profile_seed_prewarm() {
    namespace jc = aura::compiler::jit_cache;
    const auto dir = make_temp_dir("aura-jit-prewarm");
    jc::DiskCache cache(dir, 1ull * 1024ull * 1024ull);
    const std::uint32_t cfg_a = 0x1u;
    const std::uint32_t cfg_b = 0x11u;

    check(!cache.has_hot_profile_seed("evolve-pso", cfg_a), "seed absent before record");
    check(cache.record_hot_profile_seed("evolve-pso", cfg_a, "profile=i64"),
          "record_hot_profile_seed succeeds");
    check(cache.has_hot_profile_seed("evolve-pso", cfg_a), "seed hits for matching config_bits");
    check(!cache.has_hot_profile_seed("evolve-pso", cfg_b),
          "seed isolated across tenant config_bits");

    // Fresh DiskCache instance pointing to the same dir (simulating cross-process warm start).
    jc::DiskCache warm_cache(dir, 1ull * 1024ull * 1024ull);
    std::vector<std::string> mod_fns = {"evolve-pso", "never-compiled"};
    const std::size_t loaded = warm_cache.prewarm_module_seeds(mod_fns, cfg_a);
    check(loaded == 1, "prewarm_module_seeds loads 1 persisted hot seed");
    check(warm_cache.stats().prewarm_seed_hits >= 1, "prewarm_seed_hits incremented");

    std::error_code ec_val;
    std::filesystem::remove_all(dir, ec_val);
}

void test_e2e_module_pure_init_and_impure_counterexamples() {
    namespace pi = aura::compiler::pure_init;

    const auto work_dir = make_temp_dir("aura-pure-init-e2e");
    const auto snap_dir = work_dir / "snapshots";
    ::setenv("AURA_PURE_INIT_DIR", snap_dir.c_str(), 1);
    ::unsetenv("AURA_PURE_INIT");

    // 1. Heavy pure-init module: computes table, vector, list, hash via pure local recursion.
    const auto pure_mod = work_dir / "heavy_pure.aura";
    const std::string pure_src_v1 = R"AURA(
(define (sum-squares n acc)
  (if (<= n 0) acc (sum-squares (- n 1) (+ acc (* n n)))))

(define heavy-total (sum-squares 18000 0))
(define heavy-vec (vector heavy-total (+ heavy-total 1) (+ heavy-total 2)))
(define heavy-map (hash "total" heavy-total "tag" "v1"))
(define heavy-list (list 1 2 3 heavy-total))
(export heavy-total heavy-vec heavy-map heavy-list)
)AURA";
    write_text_file(pure_mod, pure_src_v1);

    auto& gcache = pi::global_snapshot_cache();
    gcache.reset_stats_for_test();

    // Cold load: evaluates pure body and writes snapshot.
    std::int64_t cold_total = 0;
    long long cold_us = 0;
    {
        aura::compiler::CompilerService svc;
        const auto t0 = std::chrono::steady_clock::now();
        auto r = svc.eval("(require \"" + pure_mod.string() + "\")");
        const auto t1 = std::chrono::steady_clock::now();
        cold_us = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
        check(r.has_value(), "cold require heavy_pure succeeds");
        auto v_tot = svc.eval("heavy-total");
        auto v_vec = svc.eval("(vector-ref heavy-vec 2)");
        auto v_map = svc.eval("(hash-ref heavy-map \"total\")");
        auto v_tag = svc.eval("(hash-ref heavy-map \"tag\")");
        check(v_tot.has_value() && aura::compiler::types::is_int(*v_tot),
              "cold heavy-total is int");
        cold_total = aura::compiler::types::as_int(*v_tot);
        check(cold_total > 0, "cold heavy-total > 0");
        check(v_vec.has_value() && aura::compiler::types::as_int(*v_vec) == cold_total + 2,
              "cold heavy-vec matches");
        check(v_map.has_value() && aura::compiler::types::as_int(*v_map) == cold_total,
              "cold heavy-map total matches");
        check(v_tag.has_value() && aura::compiler::types::is_string(*v_tag),
              "cold heavy-map tag is string");
    }
    check(gcache.stats().writes >= 1, "cold load wrote pure-init snapshot");

    // Warm load (fresh CompilerService): hits snapshot, skips sum-squares 18000!
    long long warm_us = 0;
    {
        aura::compiler::CompilerService svc;
        const auto t0 = std::chrono::steady_clock::now();
        auto r = svc.eval("(require \"" + pure_mod.string() + "\")");
        const auto t1 = std::chrono::steady_clock::now();
        warm_us = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
        check(r.has_value(), "warm require heavy_pure succeeds");
        auto v_tot = svc.eval("heavy-total");
        auto v_vec = svc.eval("(vector-ref heavy-vec 2)");
        auto v_map = svc.eval("(hash-ref heavy-map \"total\")");
        check(v_tot.has_value() && aura::compiler::types::as_int(*v_tot) == cold_total,
              "warm heavy-total equals cold");
        check(v_vec.has_value() && aura::compiler::types::as_int(*v_vec) == cold_total + 2,
              "warm heavy-vec equals cold");
        check(v_map.has_value() && aura::compiler::types::as_int(*v_map) == cold_total,
              "warm heavy-map equals cold");

        // Mutate the restored hash in this instance; verify next instance gets a clean private
        // copy.
        auto m = svc.eval("(hash-set! heavy-map \"total\" 999)");
        check(m.has_value(), "hash-set! on restored private copy succeeds");
    }
    check(gcache.stats().hits >= 1, "warm load hit pure-init snapshot");
    std::cout << "[bench] heavy_pure cold=" << cold_us << "us warm=" << warm_us << "us\n";
    check(warm_us * 5 < cold_us || warm_us + 500 < cold_us,
          "warm pure-init load significantly faster than cold");

    // Verify private copy isolation in a third fresh CompilerService.
    {
        aura::compiler::CompilerService svc;
        auto r = svc.eval("(require \"" + pure_mod.string() + "\")");
        check(r.has_value(), "3rd require heavy_pure succeeds");
        auto v_map = svc.eval("(hash-ref heavy-map \"total\")");
        check(v_map.has_value() && aura::compiler::types::as_int(*v_map) == cold_total,
              "3rd load gets unmutated private hash copy");
    }

    // Modify source -> snapshot must miss and recompute; revert -> hits v1 snapshot.
    const std::string pure_src_v2 = R"AURA(
(define (sum-squares n acc)
  (if (<= n 0) acc (sum-squares (- n 1) (+ acc (* n n)))))

(define heavy-total (+ (sum-squares 100 0) 7))
(export heavy-total)
)AURA";
    write_text_file(pure_mod, pure_src_v2);
    {
        aura::compiler::CompilerService svc;
        auto r = svc.eval("(require \"" + pure_mod.string() + "\")");
        check(r.has_value(), "modified require succeeds");
        auto v_tot = svc.eval("heavy-total");
        check(v_tot.has_value() && aura::compiler::types::as_int(*v_tot) == 338357,
              "modified module recomputed exact value");
    }
    write_text_file(pure_mod, pure_src_v1);
    {
        aura::compiler::CompilerService svc;
        auto r = svc.eval("(require \"" + pure_mod.string() + "\")");
        check(r.has_value(), "reverted require succeeds");
        auto v_tot = svc.eval("heavy-total");
        check(v_tot.has_value() && aura::compiler::types::as_int(*v_tot) == cold_total,
              "reverted module matches original value");
    }

    // 2. Impure counterexamples: IO / env / clock / set! must NEVER be snapshotted (0 writes).
    const auto impure_mod = work_dir / "impure_side_effects.aura";
    const std::string impure_src = "(define counter 0)\n"
                                   "(set! counter (+ counter 1))\n"
                                   "(define env-val (getenv \"AURA_TEST_IMPURE_ENV\"))\n"
                                   "(define io-val (begin (display \"\") (+ counter 100)))\n"
                                   "(export counter env-val io-val)\n";
    write_text_file(impure_mod, impure_src);

    const auto writes_before_impure = gcache.stats().writes;
    ::setenv("AURA_TEST_IMPURE_ENV", "first-run", 1);
    {
        aura::compiler::CompilerService svc;
        auto r = svc.eval("(require \"" + impure_mod.string() + "\")");
        check(r.has_value(), "impure module 1st load succeeds");
        auto ev = svc.eval("(string=? env-val \"first-run\")");
        check(ev.has_value() && aura::compiler::types::is_bool(*ev) &&
                  aura::compiler::types::as_bool(*ev),
              "impure env-val 1st run");
        auto iv = svc.eval("io-val");
        check(iv.has_value() && aura::compiler::types::as_int(*iv) == 101, "impure io-val 1st run");
    }
    check(gcache.stats().writes == writes_before_impure,
          "impure module produces 0 snapshot writes");

    ::setenv("AURA_TEST_IMPURE_ENV", "second-run", 1);
    {
        aura::compiler::CompilerService svc;
        auto r = svc.eval("(require \"" + impure_mod.string() + "\")");
        check(r.has_value(), "impure module 2nd load succeeds");
        auto ev = svc.eval("(string=? env-val \"second-run\")");
        check(ev.has_value() && aura::compiler::types::is_bool(*ev) &&
                  aura::compiler::types::as_bool(*ev),
              "impure env-val re-evaluated on 2nd load");
        auto iv = svc.eval("io-val");
        check(iv.has_value() && aura::compiler::types::as_int(*iv) == 101,
              "impure io-val re-evaluated on 2nd load");
    }
    check(gcache.stats().writes == writes_before_impure,
          "impure module still 0 snapshot writes after 2nd load");

    // 3. AURA_PURE_INIT=0 fallback switch disables snapshots.
    ::setenv("AURA_PURE_INIT", "0", 1);
    const auto hits_before_off = gcache.stats().hits;
    {
        aura::compiler::CompilerService svc;
        auto r = svc.eval("(require \"" + pure_mod.string() + "\")");
        check(r.has_value(), "AURA_PURE_INIT=0 load succeeds");
    }
    check(gcache.stats().hits == hits_before_off, "AURA_PURE_INIT=0 bypasses snapshot lookup");
    ::unsetenv("AURA_PURE_INIT");

    std::error_code ec_val;
    std::filesystem::remove_all(work_dir, ec_val);
}

} // namespace

int main() {
    test_codec_and_security();
    test_hot_profile_seed_prewarm();
    test_e2e_module_pure_init_and_impure_counterexamples();
    if (g_failures == 0) {
        std::cout << "test_pure_init_snapshot: ALL PASSED\n";
        return 0;
    }
    std::cerr << "test_pure_init_snapshot: " << g_failures << " FAILED\n";
    return 1;
}
