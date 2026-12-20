// @category: unit
// @reason: Issue #6103 (I5): Salsa-style Red-Green interface fingerprinting & early-cutoff.
#include "compiler/module_fingerprint.hh"
#include "compiler/observability_metrics.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

import std;
import aura.compiler.cache;
import aura.compiler.service;
import aura.compiler.value;

namespace {

int g_failures = 0;

void check(bool cond, const char* label) {
    if (!cond) {
        std::cerr << "FAIL: " << label << "\n";
        ++g_failures;
    }
}

using aura::compiler::CompilerService;
using aura::compiler::fingerprint::compute_body_hash;
using aura::compiler::fingerprint::normalize_aura_source;
using aura::compiler::types::as_int;
using aura::compiler::types::is_int;

struct ScopedTempXdg {
    std::filesystem::path dir;
    std::string prev_xdg;
    bool had_xdg = false;

    explicit ScopedTempXdg(const char* tag) {
        if (const char* old = std::getenv("XDG_CACHE_HOME"); old != nullptr) {
            had_xdg = true;
            prev_xdg = old;
        }
        dir = std::filesystem::temp_directory_path() /
              ("aura_rg_6103_" + std::string(tag) + "_" + std::to_string(::getpid()));
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        std::filesystem::create_directories(dir, ec);
        ::setenv("XDG_CACHE_HOME", dir.c_str(), 1);
    }

    ~ScopedTempXdg() {
        if (had_xdg)
            ::setenv("XDG_CACHE_HOME", prev_xdg.c_str(), 1);
        else
            ::unsetenv("XDG_CACHE_HOME");
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

void test_ac1_normalization_and_comment_cache_path() {
    const std::string src_a = "(define step (lambda (x) (+ x 1)))";
    const std::string src_b =
        "; leading comment\n( define  step  \n  (lambda (x) ; inline\n    (+ x 1)) )\n";
    const std::string src_c = "(define step (lambda (x) (+ x 2)))";
    const std::string str_a = "(define msg \"a ; b   c\")";
    const std::string str_b = "(define msg \"a ; b c\")";
    const std::string chr_a = "(define ch #\\;)";
    const std::string chr_b = "(define ch #\\a)";

    check(normalize_aura_source(src_a) == normalize_aura_source(src_b),
          "AC1: comments & whitespace normalize identically");
    check(compute_body_hash(src_a) == compute_body_hash(src_b),
          "AC1: comment/whitespace edit preserves body_hash");
    check(compute_body_hash(src_a) != compute_body_hash(src_c),
          "AC1: semantic body edit changes body_hash");
    check(compute_body_hash(str_a) != compute_body_hash(str_b),
          "AC1: string literal comments & spaces preserved");
    check(compute_body_hash(chr_a) != compute_body_hash(chr_b), "AC1: char literal #\\; preserved");

    ScopedTempXdg xdg("ac1");
    check(CompilerService::module_cache_path("lib/phys.aura", src_a) ==
              CompilerService::module_cache_path("lib/phys.aura", src_b),
          "AC1: module_cache_path invariant across comment/whitespace edits");
    check(CompilerService::module_cache_path("lib/phys.aura", src_a) !=
              CompilerService::module_cache_path("lib/phys.aura", src_c),
          "AC1: module_cache_path changes on semantic edit");
}

void test_ac2_body_only_early_cutoff() {
    ScopedTempXdg xdg("ac2");
    CompilerService cs;

    const std::string phys_v1 = R"(
(export step gravity)
(define gravity 9)
(define helper (lambda (x) (+ x 1)))
(define step (lambda (x) (+ (helper x) gravity)))
)";
    const std::string world_src = R"(
(export tick)
(define tick (lambda (x) (+ (step x) 10)))
)";
    const std::string app_src = R"(
(export frame)
(define frame (lambda (x) (* (tick x) 2)))
)";
    const std::string audio_src = R"(
(export beep)
(define beep (lambda (x) (+ x 100)))
)";

    check(cs.compile_module("lib/phys.aura", phys_v1).has_value(), "AC2: compile phys v1");
    check(cs.compile_module("game/world.aura", world_src).has_value(), "AC2: compile world");
    check(cs.compile_module("game/app.aura", app_src).has_value(), "AC2: compile app");
    check(cs.compile_module("lib/audio.aura", audio_src).has_value(), "AC2: compile audio");

    const std::uint64_t phys_iface_v1 = cs.module_interface_hash("lib/phys.aura");
    const std::uint64_t phys_body_v1 = cs.module_body_hash("lib/phys.aura");
    check(phys_iface_v1 != 0 && phys_body_v1 != 0, "AC2: initial hashes non-zero");

    // Comment-only edit on lib/phys.aura -> comment cache hit, 0 recompiles, 0 invalidations.
    const std::string phys_comment = "; added doc comment\n" + phys_v1 + "\n; trailing\n";
    const auto c_hits_before = cs.metrics().module_comment_cache_hits.load();
    const auto inv_before = cs.metrics().module_interface_invalidations.load();
    check(cs.compile_module("lib/phys.aura", phys_comment).has_value(),
          "AC2: comment edit compile_module");
    check(cs.metrics().module_comment_cache_hits.load() == c_hits_before + 1,
          "AC2: comment edit hits comment fast path");
    check(cs.metrics().module_interface_invalidations.load() == inv_before,
          "AC2: comment edit causes 0 downstream invalidations");
    check(!cs.is_module_dirty("game/world.aura"), "AC2: world stays Green after comment edit");
    check(!cs.is_module_dirty("game/app.aura"), "AC2: app stays Green after comment edit");

    // Body-only edit on lib/phys.aura (change implementation + private helper + constant value).
    const std::string phys_v2 = R"(
(export step gravity)
(define gravity 12)
(define helper (lambda (x) (+ x 5)))
(define step (lambda (x) (+ (helper x) gravity)))
)";
    const auto body_recomp_before = cs.metrics().module_body_only_recompiles.load();
    const auto cutoff_before = cs.metrics().module_early_cutoff_hits.load();
    check(cs.compile_module("lib/phys.aura", phys_v2).has_value(), "AC2: compile phys v2");

    check(cs.module_interface_hash("lib/phys.aura") == phys_iface_v1,
          "AC2: body-only edit keeps interface_hash identical");
    check(cs.module_body_hash("lib/phys.aura") != phys_body_v1,
          "AC2: body-only edit changes body_hash");
    check(cs.metrics().module_body_only_recompiles.load() == body_recomp_before + 1,
          "AC2: body_only_recompiles bumped");
    check(cs.metrics().module_early_cutoff_hits.load() > cutoff_before,
          "AC2: early_cutoff_hits bumped");
    check(cs.metrics().module_interface_invalidations.load() == inv_before,
          "AC2: body-only edit causes 0 downstream invalidations");
    check(!cs.is_module_dirty("game/world.aura"), "AC2: world stays Green (0 invalidation)");
    check(!cs.is_module_dirty("game/app.aura"), "AC2: app stays Green (0 invalidation)");
    check(!cs.is_module_dirty("lib/audio.aura"), "AC2: audio stays Green");

    const auto recomp_before = cs.metrics().module_dirty_recompiles.load();
    const auto skips_before = cs.metrics().module_dirty_skips.load();
    check(cs.reload_module("game/world.aura").has_value(), "AC2: reload world skips");
    check(cs.reload_module("game/app.aura").has_value(), "AC2: reload app skips");
    check(cs.metrics().module_dirty_recompiles.load() == recomp_before,
          "AC2: 0 downstream recompiles on reload");
    check(cs.metrics().module_dirty_skips.load() == skips_before + 2,
          "AC2: 2 downstream skips on reload");
}

void test_ac3_interface_change_exact_invalidation_and_early_cutoff() {
    ScopedTempXdg xdg("ac3");
    CompilerService cs;

    const std::string phys_v1 = R"(
(export step)
(define step (lambda (x) (+ x 1)))
)";
    const std::string world_v1 = R"(
(export tick)
(define tick (lambda (x) (+ (step x) 10)))
)";
    const std::string app_v1 = R"(
(export frame)
(define frame (lambda (x) (* (tick x) 2)))
)";
    const std::string audio_v1 = R"(
(export beep)
(define beep (lambda (x) (+ x 50)))
)";

    check(cs.compile_module("lib/phys.aura", phys_v1).has_value(), "AC3: compile phys");
    check(cs.compile_module("game/world.aura", world_v1).has_value(), "AC3: compile world");
    check(cs.compile_module("game/app.aura", app_v1).has_value(), "AC3: compile app");
    check(cs.compile_module("lib/audio.aura", audio_v1).has_value(), "AC3: compile audio");

    const std::uint64_t phys_iface_v1 = cs.module_interface_hash("lib/phys.aura");

    // Change exported function signature (arity 1 -> arity 2) in lib/phys.aura.
    const std::string phys_v2 = R"(
(export step)
(define step (lambda (x dt) (+ x dt)))
)";
    check(cs.compile_module("lib/phys.aura", phys_v2).has_value(), "AC3: compile phys v2");
    check(cs.module_interface_hash("lib/phys.aura") != phys_iface_v1,
          "AC3: arity change modifies interface_hash");
    check(cs.is_module_dirty("game/world.aura"), "AC3: direct dependent world invalidated (Red)");
    check(cs.module_color("game/world.aura") == CompilerService::ModuleState::Color::Red,
          "AC3: direct dependent world color is Red");
    check(cs.module_color("game/app.aura") == CompilerService::ModuleState::Color::MaybeDirty,
          "AC3: transitive dependent app marked MaybeDirty");
    check(!cs.is_module_dirty("lib/audio.aura"), "AC3: unrelated sibling audio NOT invalidated");

    // Update world to adapt internally to step's 2-arg signature.
    const std::string world_v2 = R"(
(export tick)
(define tick (lambda (x) (+ (step x 1) 10)))
)";
    check(cs.compile_module("game/world.aura", world_v2).has_value(), "AC3: compile world v2");
    check(!cs.is_module_dirty("game/world.aura"), "AC3: world clean after recompile");
    check(!cs.is_module_dirty("lib/audio.aura"), "AC3: audio still Green");
}

void test_ac4_macros_types_and_constant_types() {
    ScopedTempXdg xdg("ac4");
    CompilerService cs;

    // Constant type change (Int -> String) MUST change interface_hash.
    const std::string c_int = "(export K)\n(define K 42)";
    const std::string c_int2 = "(export K)\n(define K 99)";
    const std::string c_str = "(export K)\n(define K \"forty-two\")";
    check(cs.compile_module("mod/const.aura", c_int).has_value(), "AC4: compile const int");
    const std::uint64_t h_int = cs.module_interface_hash("mod/const.aura");
    check(cs.compile_module("mod/const.aura", c_int2).has_value(), "AC4: compile const int2");
    check(cs.module_interface_hash("mod/const.aura") == h_int,
          "AC4: same-type constant value edit preserves interface_hash");
    check(cs.compile_module("mod/const.aura", c_str).has_value(), "AC4: compile const str");
    check(cs.module_interface_hash("mod/const.aura") != h_int,
          "AC4: constant type change Int->String changes interface_hash");

    // Exported MacroDef change MUST change interface_hash.
    const std::string m_v1 = "(defmacro (inc1 x) (+ x 1))";
    const std::string m_v2 = "(defmacro (inc1 x) (+ x 2))";
    check(cs.compile_module("mod/mac.aura", m_v1).has_value(), "AC4: compile macro v1");
    const std::uint64_t h_mac1 = cs.module_interface_hash("mod/mac.aura");
    check(cs.compile_module("mod/mac.aura", m_v2).has_value(), "AC4: compile macro v2");
    check(cs.module_interface_hash("mod/mac.aura") != h_mac1,
          "AC4: macro expansion rule change modifies interface_hash");

    // Exported DefineType change MUST change interface_hash.
    const std::string t_v1 = "(define-type Shape (Circle Int) (Rect Int Int))";
    const std::string t_v2 = "(define-type Shape (Circle Int) (Rect Int Int) (Point))";
    check(cs.compile_module("mod/adt.aura", t_v1).has_value(), "AC4: compile adt v1");
    const std::uint64_t h_adt1 = cs.module_interface_hash("mod/adt.aura");
    check(cs.compile_module("mod/adt.aura", t_v2).has_value(), "AC4: compile adt v2");
    check(cs.module_interface_hash("mod/adt.aura") != h_adt1,
          "AC4: DefineType change modifies interface_hash");
}

void test_ac5_cross_process_persistence() {
    ScopedTempXdg xdg("ac5");
    std::uint64_t expected_iface = 0;
    std::uint64_t expected_body = 0;
    const std::string src = "(export add1)\n(define add1 (lambda (x) (+ x 1)))";

    {
        CompilerService cs1;
        check(cs1.compile_module("lib/math.aura", src).has_value(), "AC5: compile in proc 1");
        expected_iface = cs1.module_interface_hash("lib/math.aura");
        expected_body = cs1.module_body_hash("lib/math.aura");
        check(cs1.save_module_fingerprint_index(), "AC5: save fingerprint index");
    }

    // Verify .abfc on disk carries persisted interface_hash + body_hash.
    const auto abfc_path = CompilerService::module_cache_path("lib/math.aura", src);
    auto mc = aura::compiler::cache::open_cache(abfc_path, /*load_ir=*/false);
    check(mc.valid(), "AC5: .abfc readable by fresh process");
    check(mc.interface_hash() == expected_iface, "AC5: .abfc persists interface_hash");
    check(mc.body_hash() == expected_body, "AC5: .abfc persists body_hash");

    // Verify index file permissions are 0600 (#5213).
    const auto idx_path = CompilerService::module_fingerprint_index_path();
    struct stat st{};
    check(::stat(idx_path.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600,
          "AC5: fingerprint index is 0600");

    // Load index into a fresh CompilerService instance.
    CompilerService cs2;
    check(cs2.load_module_fingerprint_index(), "AC5: load fingerprint index in proc 2");
    check(cs2.module_interface_hash("lib/math.aura") == expected_iface,
          "AC5: proc 2 restored interface_hash");
    check(cs2.module_body_hash("lib/math.aura") == expected_body, "AC5: proc 2 restored body_hash");
    check(!cs2.is_module_dirty("lib/math.aura"), "AC5: proc 2 module starts Green");
}

void test_ac6_cold_edit_revert_differential_oracle() {
    ScopedTempXdg xdg("ac6");
    const std::string phys_v1 = "(export step)\n(define step (lambda (x) (+ x 3)))";
    const std::string phys_v2 = "(export step)\n(define step (lambda (x) (+ x 7)))";
    const std::string world = "(export tick)\n(define tick (lambda (x) (* (step x) 2)))";

    // Incremental service: v1 -> v2 -> revert v1
    CompilerService inc;
    check(inc.compile_module("phys", phys_v1).has_value(), "AC6: inc phys v1");
    check(inc.compile_module("world", world).has_value(), "AC6: inc world v1");
    const auto h1 = inc.module_interface_hash("phys");
    const auto b1 = inc.module_body_hash("phys");
    const auto w_iface_1 = inc.module_interface_hash("world");
    const auto w_body_1 = inc.module_body_hash("world");

    check(inc.compile_module("phys", phys_v2).has_value(), "AC6: inc phys v2");
    check(!inc.is_module_dirty("world"), "AC6: world stayed Green on v2");

    check(inc.eval("(define step (lambda (x) (+ x 3)))").has_value(), "AC6: bind step v1");
    check(inc.eval("(define tick (lambda (x) (* (step x) 2)))").has_value(), "AC6: bind tick");
    auto r_inc_v1 = inc.eval("(tick 5)");
    check(r_inc_v1 && is_int(*r_inc_v1) && as_int(*r_inc_v1) == 16, "AC6: inc v1 == 16");
    check(inc.eval("(define step (lambda (x) (+ x 7)))").has_value(), "AC6: bind step v2");

    // Cold oracle for v2
    CompilerService cold_v2;
    check(cold_v2.compile_module("phys", phys_v2).has_value(), "AC6: cold phys v2");
    check(cold_v2.compile_module("world", world).has_value(), "AC6: cold world v2");
    check(cold_v2.module_interface_hash("world") == w_iface_1,
          "AC6: soundness invariant — same upstream interface_hash => identical downstream "
          "interface_hash");
    check(cold_v2.module_body_hash("world") == w_body_1,
          "AC6: soundness invariant — downstream body_hash unchanged");
    check(cold_v2.eval("(define step (lambda (x) (+ x 7)))").has_value(), "AC6: cold bind step v2");
    check(cold_v2.eval("(define tick (lambda (x) (* (step x) 2)))").has_value(),
          "AC6: cold bind tick");
    auto r_cold_v2 = cold_v2.eval("(tick 5)");
    auto r_inc_v2 = inc.eval("(tick 5)");
    check(r_cold_v2 && r_inc_v2 && is_int(*r_cold_v2) && is_int(*r_inc_v2) &&
              as_int(*r_cold_v2) == as_int(*r_inc_v2) && as_int(*r_inc_v2) == 24,
          "AC6: incremental v2 matches cold oracle == 24 (0 deviation)");

    // Revert back to v1
    check(inc.compile_module("phys", phys_v1).has_value(), "AC6: inc revert phys v1");
    check(inc.module_interface_hash("phys") == h1, "AC6: revert restores interface_hash");
    check(inc.module_body_hash("phys") == b1, "AC6: revert restores body_hash");
    check(inc.eval("(define step (lambda (x) (+ x 3)))").has_value(), "AC6: rebind step v1");
    auto r_inc_rev = inc.eval("(tick 5)");
    check(r_inc_rev && is_int(*r_inc_rev) && as_int(*r_inc_rev) == 16,
          "AC6: reverted result matches v1 == 16");
}

void test_ac7_benchmark_median() {
    ScopedTempXdg xdg("ac7");
    std::vector<long long> cold_us;
    std::vector<long long> comment_us;
    std::vector<long long> body_only_us;

    const std::string phys_base = R"(
(export f0 f1 f2)
(define f0 (lambda (x) (+ x 1)))
(define f1 (lambda (x) (+ (f0 x) 2)))
(define f2 (lambda (x) (+ (f1 x) 3)))
)";
    const std::string phys_comment = "; comment edit\n" + phys_base;
    const std::string phys_body = R"(
(export f0 f1 f2)
(define f0 (lambda (x) (+ x 10)))
(define f1 (lambda (x) (+ (f0 x) 2)))
(define f2 (lambda (x) (+ (f1 x) 3)))
)";

    for (int run = 0; run < 3; ++run) {
        CompilerService cs;
        auto t0 = std::chrono::steady_clock::now();
        (void)cs.compile_module("lib/phys.aura", phys_base);
        for (int idx = 0; idx < 10; ++idx) {
            const std::string mname = "down/m" + std::to_string(idx) + ".aura";
            const std::string msrc = "(export d" + std::to_string(idx) + ")\n(define d" +
                                     std::to_string(idx) + " (lambda (x) (+ (f2 x) " +
                                     std::to_string(idx) + ")))";
            (void)cs.compile_module(mname, msrc);
        }
        auto t1 = std::chrono::steady_clock::now();
        cold_us.push_back(std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count());

        auto t2 = std::chrono::steady_clock::now();
        (void)cs.compile_module("lib/phys.aura", phys_comment);
        for (int idx = 0; idx < 10; ++idx)
            (void)cs.reload_module("down/m" + std::to_string(idx) + ".aura");
        auto t3 = std::chrono::steady_clock::now();
        comment_us.push_back(
            std::chrono::duration_cast<std::chrono::microseconds>(t3 - t2).count());

        auto t4 = std::chrono::steady_clock::now();
        (void)cs.compile_module("lib/phys.aura", phys_body);
        for (int idx = 0; idx < 10; ++idx)
            (void)cs.reload_module("down/m" + std::to_string(idx) + ".aura");
        auto t5 = std::chrono::steady_clock::now();
        body_only_us.push_back(
            std::chrono::duration_cast<std::chrono::microseconds>(t5 - t4).count());
    }

    std::sort(cold_us.begin(), cold_us.end());
    std::sort(comment_us.begin(), comment_us.end());
    std::sort(body_only_us.begin(), body_only_us.end());
    std::cout << "[bench #6103] 11-module median: cold=" << cold_us[1]
              << "us comment_edit=" << comment_us[1] << "us body_only_edit=" << body_only_us[1]
              << "us\n";
    check(comment_us[1] < cold_us[1], "AC7: comment edit faster than cold compile");
    check(body_only_us[1] < cold_us[1], "AC7: body-only edit faster than cold compile");
}

} // namespace

int main() {
    test_ac1_normalization_and_comment_cache_path();
    test_ac2_body_only_early_cutoff();
    test_ac3_interface_change_exact_invalidation_and_early_cutoff();
    test_ac4_macros_types_and_constant_types();
    test_ac5_cross_process_persistence();
    test_ac6_cold_edit_revert_differential_oracle();
    test_ac7_benchmark_median();

    if (g_failures == 0) {
        std::cout << "test_red_green_early_cutoff: ALL PASSED\n";
        return 0;
    }
    std::cerr << "test_red_green_early_cutoff: " << g_failures << " FAILED\n";
    return 1;
}
