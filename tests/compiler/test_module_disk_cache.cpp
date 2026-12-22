// @category: unit
// @reason: Issue #5374 — the require path (cache_module) gets the same
//          content-keyed disk IR cache compile_module already uses. A warm
//          require must behave exactly like a cold one; a source change
//          must invalidate; the cache file is keyed by content + build SHA.
//
//   AC1: cold require writes a cache file under XDG_CACHE_HOME/aura/modules
//   AC2: warm require (fresh service, same content) reads it — same behavior
//   AC3: changed source invalidates — new behavior, new cache file
//   AC4: string literals survive the warm path (ir_cache_strings_ remap)
//   AC5: distinct literals in separate defines survive the warm path
//        (the written module merges per-define string pools)

#include "core/runtime_config.hh"
#include "test_harness.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <print>
#include <string>
#include <unistd.h>

import std;
import aura.compiler.service;
import aura.compiler.value;

namespace {

using aura::compiler::CompilerService;
using aura::compiler::types::is_error;
using aura::compiler::types::is_string;
using aura::test::g_failed;
using aura::test::g_passed;

static bool write_mod(const std::string& dir, const std::string& name, const std::string& body) {
    std::filesystem::create_directories(dir);
    std::ofstream out(dir + "/" + name);
    if (!out)
        return false;
    out << body;
    return true;
}

template <typename F> static std::string with_stdout_capture(F&& fn) {
    int pipefd[2];
    if (::pipe(pipefd) != 0)
        return {};
    int saved = ::dup(STDOUT_FILENO);
    if (saved < 0) {
        ::close(pipefd[0]);
        ::close(pipefd[1]);
        return {};
    }
    ::fflush(stdout);
    if (::dup2(pipefd[1], STDOUT_FILENO) < 0) {
        ::close(pipefd[0]);
        ::close(pipefd[1]);
        ::close(saved);
        return {};
    }
    ::close(pipefd[1]);
    fn();
    ::fflush(stdout);
    ::dup2(saved, STDOUT_FILENO);
    ::close(saved);
    std::string out;
    char buf[512];
    ssize_t n;
    while ((n = ::read(pipefd[0], buf, sizeof(buf))) > 0)
        out.append(buf, static_cast<std::size_t>(n));
    ::close(pipefd[0]);
    return out;
}

static std::size_t count_cache_files(const std::string& dir) {
    std::size_t n = 0;
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(dir, ec))
        if (e.is_regular_file() && e.path().extension() == ".abfc")
            ++n;
    return n;
}

// One require + call in a fresh service; returns the captured stdout.
static std::string load_named_and_call(const std::string& mod_dir, const std::string& name,
                                       const std::string& call) {
    ::aura::config::test_setenv("AURA_PATH", mod_dir.c_str(), 1);
    CompilerService cs;
    std::string out = with_stdout_capture([&] {
        auto req = cs.eval("(require \"" + name + "\" all:)");
        if (!req || (is_error(*req) && !is_string(*req)))
            return;
        (void)cs.eval(call);
    });
    ::aura::config::test_unsetenv("AURA_PATH");
    return out;
}

static std::string load_and_call(const std::string& mod_dir, const std::string& call) {
    return load_named_and_call(mod_dir, "diskmod", call);
}

static const char* kBodyV1 = R"((export dm-helper dm-add)
(define (dm-helper msg)
  (display "[disk] ")
  (display msg)
  (newline)
  #t)
(define (dm-add a b) (+ a b))
)";

static const char* kBodyV2 = R"((export dm-helper dm-add)
(define (dm-helper msg)
  (display "[disk-v2] ")
  (display msg)
  (newline)
  #t)
(define (dm-add a b) (+ a b 100))
)";

// Two defines with DISTINCT literals: each bundle's ConstString operands
// index its own lowering pool, so the disk write must merge the pools and
// remap. dm-total also calls dm-add — a cross-define call on the warm path.
static const char* kBodyMulti = R"((export dm-a dm-b dm-total)
(define (dm-a) (display "alpha-1") (newline) 11)
(define (dm-b) (display "beta-2") (newline) 22)
(define (dm-add a b) (+ a b))
(define (dm-total) (dm-add (dm-a) (dm-b)))
)";

static void ac1_cold_writes_cache(const std::string& cache_dir, const std::string& mod_dir) {
    std::println("\n--- #5374 AC1: cold require writes the disk cache ---");
    CHECK(write_mod(mod_dir, "diskmod.aura", kBodyV1), "write diskmod v1");
    const std::string out = load_and_call(mod_dir, "(dm-helper \"cold\")");
    CHECK(out.find("[disk] cold") != std::string::npos, "AC1: cold call correct");
    CHECK(count_cache_files(cache_dir) >= 1, "AC1: cache file written");
}

static void ac2_warm_same_behavior(const std::string& cache_dir, const std::string& mod_dir) {
    std::println("\n--- #5374 AC2: warm require reads the cache, same behavior ---");
    const std::size_t before = count_cache_files(cache_dir);
    const std::string out =
        load_and_call(mod_dir, "(begin (dm-helper \"warm\") (display (dm-add 2 3)) (newline))");
    CHECK(out.find("[disk] warm") != std::string::npos, "AC2: warm string literal correct");
    CHECK(out.find("5") != std::string::npos, "AC2: warm arithmetic correct");
    CHECK(count_cache_files(cache_dir) == before, "AC2: hit does not rewrite the cache");
}

static void ac3_source_change_invalidates(const std::string& cache_dir,
                                          const std::string& mod_dir) {
    std::println("\n--- #5374 AC3: changed source invalidates the cache ---");
    CHECK(write_mod(mod_dir, "diskmod.aura", kBodyV2), "write diskmod v2");
    const std::string out =
        load_and_call(mod_dir, "(begin (dm-helper \"changed\") (display (dm-add 2 3)) (newline))");
    CHECK(out.find("[disk-v2] changed") != std::string::npos, "AC3: new body runs");
    CHECK(out.find("105") != std::string::npos, "AC3: new arithmetic runs");
    CHECK(out.find("[disk] changed") == std::string::npos, "AC3: no stale body");
    CHECK(count_cache_files(cache_dir) >= 2, "AC3: new content, new cache file");
    // back to v1: the original cache entry must still serve the old behavior
    CHECK(write_mod(mod_dir, "diskmod.aura", kBodyV1), "restore diskmod v1");
    const std::string back = load_and_call(mod_dir, "(begin (display (dm-add 2 3)) (newline))");
    CHECK(back.find("5") != std::string::npos, "AC3: v1 cache still valid after v2");
}

static void ac4_warm_literals(const std::string& mod_dir) {
    std::println("\n--- #5374 AC4: warm multi-display literals stay ungarbled ---");
    const std::string out = load_and_call(mod_dir, "(dm-helper \"once\")");
    CHECK(out.find("[disk] once") != std::string::npos, "AC4: prefix + arg");
    CHECK(out.find("onceonce") == std::string::npos, "AC4: no duplicated arg");
}

static void ac5_multi_define_pools(const std::string& mod_dir) {
    std::println("\n--- #5374 AC5: distinct literals across defines stay correct ---");
    CHECK(write_mod(mod_dir, "diskmod.aura", kBodyMulti), "write multi-define module");
    const std::string cold = load_and_call(mod_dir, "(begin (display (dm-total)) (newline))");
    CHECK(cold.find("alpha-1") != std::string::npos, "AC5: cold first literal");
    CHECK(cold.find("beta-2") != std::string::npos, "AC5: cold second literal");
    const std::string warm = load_and_call(mod_dir, "(begin (display (dm-total)) (newline))");
    CHECK(warm.find("alpha-1") != std::string::npos, "AC5: warm first literal ungarbled");
    CHECK(warm.find("beta-2") != std::string::npos, "AC5: warm second literal ungarbled");
    CHECK(warm.find("33") != std::string::npos, "AC5: warm cross-define call correct");
    // Restore the single-literal module so later members see the original shape.
    CHECK(write_mod(mod_dir, "diskmod.aura", kBodyV1), "restore diskmod v1");
}

// Issue #5539: a module path long enough that the old sanitized filename
// plus the mkstemp suffix exceeded NAME_MAX must still write and hit.
static void ac_deep_path_hits_cache(const std::string& cache_dir) {
    std::println("\n--- #5539: deep module path hits the disk cache ---");
    char tmpl[] = "/tmp/aura_test_deep5539_XXXXXX";
    const char* root = ::mkdtemp(tmpl);
    CHECK(root != nullptr, "deep root");
    if (root == nullptr)
        return;
    std::string dir(root);
    for (int i = 0; i < 12; ++i)
        dir += "/nest" + std::to_string(i) + "________";
    CHECK(dir.size() > 180, "path is past the old NAME_MAX budget");
    const char* body = "(export deep-add)\n(define (deep-add a b) (+ a b 7))\n";
    CHECK(write_mod(dir, "deepmod.aura", body), "write deep module");
    ::aura::config::test_setenv("AURA_PATH", dir.c_str(), 1);
    auto load = [] {
        CompilerService cs;
        return with_stdout_capture([&] {
            auto req = cs.eval("(require \"deepmod\" all:)");
            if (!req || (is_error(*req) && !is_string(*req)))
                return;
            (void)cs.eval("(display (deep-add 1 2))");
        });
    };
    const std::size_t before = count_cache_files(cache_dir);
    const std::string cold = load();
    CHECK(cold.find("10") != std::string::npos, "deep cold returns 10");
    const std::size_t mid = count_cache_files(cache_dir);
    CHECK(mid == before + 1, "deep cold writes one cache file");
    bool name_ok = true;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(cache_dir, ec)) {
        if (!entry.is_regular_file() || entry.path().extension() != ".abfc")
            continue;
        if (entry.path().filename().string().size() + 7 > 255)
            name_ok = false;
    }
    CHECK(name_ok, "cache entry fits NAME_MAX with the mkstemp suffix");
    const std::string warm = load();
    CHECK(warm.find("10") != std::string::npos, "deep warm returns 10");
    CHECK(count_cache_files(cache_dir) == mid, "deep warm hits and does not rewrite");
    ::aura::config::test_unsetenv("AURA_PATH");
    std::filesystem::remove_all(root, ec);
}

// Issue #6100 (I2): zero-function modules (value-only / re-export) must also
// write .abfc v7 and hit on warm require, preserving float literals.
static void ac_i2_zero_function_module_caches(const std::string& cache_dir,
                                              const std::string& mod_dir) {
    std::println("\n--- #6100 I2: zero-function module writes and hits .abfc v7 ---");
    const char* zf_body = "(export zf-val zf-pi)\n(define zf-val 42)\n(define zf-pi 3.5)\n";
    CHECK(write_mod(mod_dir, "zfmod.aura", zf_body), "write zero-function module");
    auto load_zf = [&]() {
        ::aura::config::test_setenv("AURA_PATH", mod_dir.c_str(), 1);
        CompilerService cs;
        std::string out = with_stdout_capture([&] {
            auto req = cs.eval("(require \"zfmod\" all:)");
            if (!req || (is_error(*req) && !is_string(*req)))
                return;
            (void)cs.eval("(begin (display zf-val) (display \":\") (display zf-pi) (newline))");
        });
        ::aura::config::test_unsetenv("AURA_PATH");
        return out;
    };
    const std::size_t before = count_cache_files(cache_dir);
    const std::string cold = load_zf();
    CHECK(cold.find("42:3.5") != std::string::npos, "I2 zf cold prints 42:3.5");
    const std::size_t mid = count_cache_files(cache_dir);
    CHECK(mid == before + 1, "I2 zf cold writes .abfc for zero-function module");
    const std::string warm = load_zf();
    CHECK(warm.find("42:3.5") != std::string::npos, "I2 zf warm prints 42:3.5");
    CHECK(count_cache_files(cache_dir) == mid, "I2 zf warm hits without rewriting");
}

// Issue #6100 (I2): expanded hygienic macro AST round-trip + corrupted/v6
// cache safe fallback to source parse.
static void ac_i2_macro_and_corrupt_fallback(const std::string& cache_dir,
                                             const std::string& mod_dir) {
    std::println("\n--- #6100 I2: expanded macro AST + corrupt/old-version fallback ---");
    const char* mac_body = R"((export mac-twice)
(define-hygienic-macro (add-twice x) (+ x x))
(define (mac-twice n) (add-twice (+ n 1)))
)";
    CHECK(write_mod(mod_dir, "macmod.aura", mac_body), "write macro module");
    auto load_mac = [&]() {
        ::aura::config::test_setenv("AURA_PATH", mod_dir.c_str(), 1);
        CompilerService cs;
        std::string out = with_stdout_capture([&] {
            auto req = cs.eval("(require \"macmod\" all:)");
            if (!req || (is_error(*req) && !is_string(*req)))
                return;
            (void)cs.eval("(begin (display (mac-twice 20)) (newline))");
        });
        ::aura::config::test_unsetenv("AURA_PATH");
        return out;
    };
    const std::string cold = load_mac();
    CHECK(cold.find("42") != std::string::npos, "I2 macro cold returns 42");
    const std::string warm = load_mac();
    CHECK(warm.find("42") != std::string::npos, "I2 macro warm returns 42");

    // Corrupt all macmod .abfc files with truncated bytes -> must safely fall back & rewrite.
    std::error_code ec;
    int corrupted = 0;
    for (const auto& entry : std::filesystem::directory_iterator(cache_dir, ec)) {
        if (!entry.is_regular_file() || entry.path().extension() != ".abfc")
            continue;
        if (entry.path().filename().string().find("macmod") != std::string::npos) {
            std::ofstream out(entry.path(), std::ios::binary | std::ios::trunc);
            out.write("AURACACH\x06\x00\x00\x00truncated", 21);
            ++corrupted;
        }
    }
    CHECK(corrupted >= 1, "I2 found macmod .abfc to corrupt");
    const std::string recovered = load_mac();
    CHECK(recovered.find("42") != std::string::npos, "I2 corrupt cache safely falls back to 42");
    const std::string post_warm = load_mac();
    CHECK(post_warm.find("42") != std::string::npos, "I2 rewritten v7 cache hits cleanly");
}

// Issue #6138: trailing content checksum. Any byte flip, tail truncation,
// partial overwrite or old-version header must be rejected as corrupt and
// fall back to the source parse path, then rewrite a valid v8 cache.
static std::string find_mod_cache_file(const std::string& cache_dir, const std::string& needle) {
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(cache_dir, ec)) {
        if (!e.is_regular_file() || e.path().extension() != ".abfc")
            continue;
        const auto name = e.path().filename().string();
        if (name.find(needle) != std::string::npos)
            return e.path().string();
    }
    return {};
}

static std::string read_bytes(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

static bool write_bytes(const std::string& path, const std::string& bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out)
        return false;
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return out.good();
}

static void ac_6138_checksum_corruption_fallback(const std::string& cache_dir,
                                                 const std::string& mod_dir) {
    std::println("\n--- #6138: .abfc checksum corruption / old-version fallback ---");
    const char* body = R"((export cs-add cs-msg)
(define (cs-add a b) (+ a b 9))
(define (cs-msg) "checksum-ok")
)";
    CHECK(write_mod(mod_dir, "csmod.aura", body), "6138: write checksum module");
    const std::string call =
        "(begin (display (cs-add 2 3)) (display \":\") (display (cs-msg)) (newline))";
    const std::string expected = "14:checksum-ok";

    const std::size_t before = count_cache_files(cache_dir);
    const std::string cold = load_named_and_call(mod_dir, "csmod", call);
    CHECK(cold.find(expected) != std::string::npos, "6138: cold module output");
    const std::size_t after_cold = count_cache_files(cache_dir);
    CHECK(after_cold == before + 1, "6138: cold require writes one .abfc");
    const std::string path = find_mod_cache_file(cache_dir, "csmod");
    CHECK(!path.empty(), "6138: located csmod .abfc");
    if (path.empty())
        return;
    const std::string valid_bytes = read_bytes(path);
    CHECK(valid_bytes.size() > 80, "6138: cache file has v8 payload + checksum trailer");
    if (valid_bytes.size() <= 80)
        return;

    auto assert_recovered = [&](const char* label) {
        const std::string recovered = load_named_and_call(mod_dir, "csmod", call);
        CHECK(recovered.find(expected) != std::string::npos,
              std::string("6138: ") + label + " falls back to source");
        const std::string rewritten = read_bytes(path);
        CHECK(rewritten.size() > 80, std::string("6138: ") + label + " rewrites cache");
        std::uint32_t ver = 0;
        if (rewritten.size() >= 52) {
            std::memcpy(&ver, rewritten.data() + 48, sizeof(ver));
        }
        CHECK(ver == 8, std::string("6138: ") + label + " rewritten cache is v8");
        const std::size_t warm_before = count_cache_files(cache_dir);
        const std::string warm = load_named_and_call(mod_dir, "csmod", call);
        CHECK(warm.find(expected) != std::string::npos,
              std::string("6138: ") + label + " warm load after rewrite");
        CHECK(count_cache_files(cache_dir) == warm_before,
              std::string("6138: ") + label + " warm hit does not rewrite");
    };

    // 1) Random byte flip (deterministic PRNG, inside the file payload).
    {
        std::string bad = valid_bytes;
        std::uint32_t rng = 0x6138u;
        rng = rng * 1664525u + 1013904223u;
        const std::size_t lo = 72;
        const std::size_t hi = bad.size() > 9 ? bad.size() - 9 : lo;
        const std::size_t idx = lo + (rng % (hi > lo ? (hi - lo + 1) : 1));
        bad[idx] = static_cast<char>(static_cast<unsigned char>(bad[idx]) ^ 0x5Au);
        CHECK(write_bytes(path, bad), "6138: write flipped-byte cache");
        assert_recovered("byte flip");
    }
    // 2) Tail truncation.
    {
        std::string bad = valid_bytes.substr(0, valid_bytes.size() - 16);
        CHECK(write_bytes(path, bad), "6138: write truncated cache");
        assert_recovered("tail truncation");
    }
    // 3) Partial overwrite in the middle.
    {
        std::string bad = valid_bytes;
        const std::size_t off = std::max<std::size_t>(72, bad.size() / 3);
        if (off < bad.size()) {
            const std::size_t n = std::min<std::size_t>(24, bad.size() - off);
            for (std::size_t i = 0; i < n; ++i)
                bad[off + i] = static_cast<char>(0xAA);
        }
        CHECK(write_bytes(path, bad), "6138: write partially overwritten cache");
        assert_recovered("partial overwrite");
    }
    // 4) Old v7 header invalidates and rebuilds.
    {
        std::string old = valid_bytes;
        const std::uint32_t old_version = 7;
        std::memcpy(old.data() + 48, &old_version, sizeof(old_version));
        CHECK(write_bytes(path, old), "6138: write old-version cache");
        assert_recovered("old version");
    }
}

} // namespace

int run_test_module_disk_cache() {
    std::println("=== Issue #5374: require-path content-keyed disk IR cache ===");
    char cache_tmpl[] = "/tmp/aura_test_modcache5374_XXXXXX";
    char mod_tmpl[] = "/tmp/aura_test_modsrc5374_XXXXXX";
    const char* cache_dir = ::mkdtemp(cache_tmpl);
    const char* mod_dir = ::mkdtemp(mod_tmpl);
    if (!cache_dir || !mod_dir) {
        std::println(stderr, "mkdtemp failed");
        return 1;
    }
    ::aura::config::test_setenv("XDG_CACHE_HOME", cache_dir, 1);
    const std::string modules_dir = std::string(cache_dir) + "/aura/modules";
    ac1_cold_writes_cache(modules_dir, mod_dir);
    ac2_warm_same_behavior(modules_dir, mod_dir);
    ac3_source_change_invalidates(modules_dir, mod_dir);
    ac4_warm_literals(mod_dir);
    ac5_multi_define_pools(mod_dir);
    ac_deep_path_hits_cache(modules_dir);
    ac_i2_zero_function_module_caches(modules_dir, mod_dir);
    ac_i2_macro_and_corrupt_fallback(modules_dir, mod_dir);
    // Issue #6138: exercise loose .abfc directly (the .abfb super-bundle
    // otherwise serves a valid co-load slice and masks loose-cache damage).
    ::aura::config::test_setenv("AURA_SUPER_BUNDLE", "0", 1);
    ac_6138_checksum_corruption_fallback(modules_dir, mod_dir);
    ::aura::config::test_unsetenv("AURA_SUPER_BUNDLE");
    ::aura::config::test_unsetenv("XDG_CACHE_HOME");
    std::error_code ec;
    std::filesystem::remove_all(cache_dir, ec);
    std::filesystem::remove_all(mod_dir, ec);
    std::println("\n=== #5374: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_module_disk_cache();
}
#endif
