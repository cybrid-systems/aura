// @category: unit
// @reason: Issue #6104 (I6): Co-Load Super-Bundle (.abfb single-file mmap) + offload:*
// wave-parallel pre-decoding & read-only deploy.
#include "compiler/module_fingerprint.hh"
#include "compiler/observability_metrics.h"
#include "compiler/pure_init_snapshot.hh"
#include "compiler/super_bundle.hh"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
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
using aura::compiler::bundle::CoLoadRecord;
using aura::compiler::bundle::CoLoadTracker;
using aura::compiler::bundle::load_coload_profile;
using aura::compiler::bundle::save_coload_profile;
using aura::compiler::types::as_int;
using aura::compiler::types::is_int;

struct ScopedEnvVar {
    std::string name;
    std::string prev;
    bool had_prev = false;

    ScopedEnvVar(const char* k, const char* val)
        : name(k) {
        if (const char* old = std::getenv(k)) {
            prev = old;
            had_prev = true;
        }
        if (val != nullptr)
            ::setenv(k, val, 1);
        else
            ::unsetenv(k);
    }

    ~ScopedEnvVar() {
        if (had_prev)
            ::setenv(name.c_str(), prev.c_str(), 1);
        else
            ::unsetenv(name.c_str());
    }

    ScopedEnvVar(const ScopedEnvVar&) = delete;
    ScopedEnvVar& operator=(const ScopedEnvVar&) = delete;
};

struct ScopedTempDir {
    std::filesystem::path dir;

    explicit ScopedTempDir(const char* tag) {
        const auto ns = std::chrono::steady_clock::now().time_since_epoch().count();
        dir = std::filesystem::temp_directory_path() /
              ("aura_sb_" + std::string(tag) + "_" + std::to_string(::getpid()) + "_" +
               std::to_string(ns));
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        ::chmod(dir.c_str(), 0700);
    }

    ~ScopedTempDir() {
        std::error_code ec;
        // Restore write permissions in case a read-only deploy test chmod'd a subdir.
        for (auto it = std::filesystem::recursive_directory_iterator(dir, ec);
             !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
            ::chmod(it->path().c_str(), 0700);
        }
        ::chmod(dir.c_str(), 0700);
        std::filesystem::remove_all(dir, ec);
    }

    ScopedTempDir(const ScopedTempDir&) = delete;
    ScopedTempDir& operator=(const ScopedTempDir&) = delete;
};

void write_text(const std::filesystem::path& p, const std::string& content) {
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out << content;
}

void test_coload_tracker_and_profile() {
    ScopedTempDir tmp("profile");
    CoLoadTracker tracker;
    // Simulate: top -> requires mid -> requires leaf
    tracker.enter_module(); // top
    tracker.enter_module(); // mid
    tracker.enter_module(); // leaf
    tracker.record("/tmp/leaf.aura", "/tmp/leaf.abfc", 111, 222);
    tracker.leave_module(); // leaf
    tracker.record("/tmp/mid.aura", "/tmp/mid.abfc", 333, 444);
    tracker.leave_module(); // mid
    tracker.record("/tmp/top.aura", "/tmp/top.abfc", 555, 666);
    tracker.leave_module(); // top

    const auto snap = tracker.snapshot();
    check(snap.size() == 3, "tracker recorded 3 modules");
    check(snap[0].module_path == "/tmp/leaf.aura" && snap[0].wave == 0, "leaf is wave 0");
    check(snap[1].module_path == "/tmp/mid.aura" && snap[1].wave == 1, "mid is wave 1");
    check(snap[2].module_path == "/tmp/top.aura" && snap[2].wave == 2, "top is wave 2");

    const auto prof = (tmp.dir / "coload.prof").string();
    check(save_coload_profile(prof, snap), "save_coload_profile succeeds");
    std::vector<CoLoadRecord> loaded;
    check(load_coload_profile(prof, loaded), "load_coload_profile succeeds");
    check(loaded.size() == 3, "loaded 3 profile records");
    if (loaded.size() == 3) {
        check(loaded[0].wave == 0 && loaded[0].body_hash == 111, "record 0 round-trip");
        check(loaded[1].wave == 1 && loaded[1].interface_hash == 444, "record 1 round-trip");
        check(loaded[2].wave == 2 && loaded[2].module_path == "/tmp/top.aura",
              "record 2 round-trip");
    }
}

void test_super_bundle_warm_load_edit_corrupt_and_readonly() {
    ScopedTempDir tmp("e2e");
    const auto xdg = tmp.dir / "xdg";
    const auto mods = tmp.dir / "mods";
    std::error_code ec;
    std::filesystem::create_directories(xdg, ec);
    std::filesystem::create_directories(mods, ec);
    ::chmod(xdg.c_str(), 0700);
    ::chmod(mods.c_str(), 0700);

    const auto leaf_path = mods / "leaf.aura";
    const auto mid_path = mods / "mid.aura";
    const auto top_path = mods / "top.aura";

    write_text(leaf_path, "(define (leaf-val x) (+ x 10))\n"
                          "(export leaf-val)\n");
    write_text(mid_path, "(require \"" + leaf_path.string() +
                             "\")\n"
                             "(define (mid-val x) (* (leaf-val x) 2))\n"
                             "(export mid-val)\n");
    write_text(top_path, "(require \"" + mid_path.string() +
                             "\")\n"
                             "(define (top-val x) (+ (mid-val x) 5))\n"
                             "(export top-val)\n");

    const std::string eval_expr = "(begin (require \"" + top_path.string() + "\") (top-val 7))";

    ScopedEnvVar env_xdg("XDG_CACHE_HOME", xdg.c_str());
    ScopedEnvVar env_sb("AURA_SUPER_BUNDLE", nullptr);
    ScopedEnvVar env_sb_path("AURA_SUPER_BUNDLE_PATH", nullptr);

    // 1. Cold run: populates loose .abfc v7 caches and builds .abfb super-bundle on flush/exit.
    {
        CompilerService svc;
        auto r = svc.eval(eval_expr);
        check(r.has_value() && is_int(*r) && as_int(*r) == 39, "cold run returns 39");
        check(svc.flush_super_bundle(/*read_only_deploy=*/false), "flush_super_bundle succeeds");
    }

    const auto bundle_path = CompilerService::super_bundle_path();
    check(!bundle_path.empty() && std::filesystem::exists(bundle_path),
          "super_bundle .abfb file created");

    // 2. Warm run: single-mmap .abfb hits all 3 modules + offload:* predecode.
    {
        CompilerService svc;
        auto r = svc.eval(eval_expr);
        check(r.has_value() && is_int(*r) && as_int(*r) == 39, "warm super-bundle run returns 39");
        svc.wait_super_bundle_predecode();
        const auto st = svc.super_bundle_stats();
        check(st.open, "super-bundle is open");
        check(!st.read_only, "writable super-bundle is not marked read-only");
        check(st.mmap_count == 1, "exactly 1 mmap for entire super-bundle");
        check(st.entry_count == 3, "super-bundle has 3 entries");
        check(st.wave_count >= 3, "super-bundle has >= 3 topological waves");
        check(st.hits == 3, "all 3 modules hit super-bundle");
        check(st.misses == 0, "0 super-bundle misses on warm run");
        check(st.predecoded_ready + st.hits >= 3, "all modules decoded");
        check(svc.metrics().super_bundle_hits.load() == 3, "metrics super_bundle_hits == 3");
    }

    // 3. Single-file edit: modify leaf.aura only -> leaf misses, mid & top still hit super-bundle!
    write_text(leaf_path, "(define (leaf-val x) (+ x 20))\n"
                          "(export leaf-val)\n");
    {
        CompilerService svc;
        auto r = svc.eval(eval_expr);
        check(r.has_value() && is_int(*r) && as_int(*r) == 59,
              "single-file edit returns updated 59");
        const auto st = svc.super_bundle_stats();
        check(st.open, "super-bundle stayed open after single-file edit");
        check(st.hits == 2, "unmodified 2 modules still hit super-bundle");
        check(st.misses == 1, "only modified leaf module missed super-bundle");
    }
    // After destructor auto-rebuild, next warm run should hit all 3 again!
    {
        CompilerService svc;
        auto r = svc.eval(eval_expr);
        check(r.has_value() && is_int(*r) && as_int(*r) == 59, "post-rebuild warm run returns 59");
        const auto st = svc.super_bundle_stats();
        check(st.hits == 3 && st.misses == 0, "post-rebuild warm run hits all 3 modules");
    }

    // 4. Corrupt .abfb: flip a byte in the bundle -> safely falls back to loose .abfc/source.
    {
        std::fstream f(bundle_path, std::ios::in | std::ios::out | std::ios::binary);
        check(f.is_open(), "open bundle for corruption test");
        f.seekg(0, std::ios::end);
        const auto len = f.tellg();
        if (len > 160) {
            const auto pos = len - std::streamoff{16};
            f.seekg(pos, std::ios::beg);
            char b = 0;
            f.read(&b, 1);
            b = static_cast<char>(b ^ 0x5A);
            f.seekp(pos, std::ios::beg);
            f.write(&b, 1);
        }
    }
    {
        CompilerService svc;
        auto r = svc.eval(eval_expr);
        check(r.has_value() && is_int(*r) && as_int(*r) == 59,
              "corrupt super-bundle safely falls back and returns 59");
        const auto st = svc.super_bundle_stats();
        check(!st.open, "corrupt super-bundle rejected by checksum");
        check(st.checksum_failures >= 1, "checksum failure recorded");
    }

    // 5. Read-only deploy: build read-only .abfb, chmod dir 0500, unset writable cache,
    // point AURA_SUPER_BUNDLE_PATH at it, and verify clean read-only hits with zero writes.
    const auto ro_dir = tmp.dir / "ro_deploy";
    const auto ro_xdg = tmp.dir / "ro_xdg";
    std::filesystem::create_directories(ro_dir, ec);
    std::filesystem::create_directories(ro_xdg, ec);
    ::chmod(ro_dir.c_str(), 0700);
    ::chmod(ro_xdg.c_str(), 0500);
    const auto ro_bundle = (ro_dir / "deploy.abfb").string();
    {
        CompilerService svc;
        auto r = svc.eval(eval_expr);
        check(r.has_value() && is_int(*r) && as_int(*r) == 59, "prep run for ro deploy");
        check(svc.flush_super_bundle(/*read_only_deploy=*/true, ro_bundle),
              "build read-only deploy .abfb");
    }
    ::chmod(ro_dir.c_str(), 0500);
    {
        ScopedEnvVar ro_env_xdg("XDG_CACHE_HOME", ro_xdg.c_str());
        ScopedEnvVar ro_env_path("AURA_SUPER_BUNDLE_PATH", ro_bundle.c_str());
        CompilerService svc;
        auto r = svc.eval(eval_expr);
        check(r.has_value() && is_int(*r) && as_int(*r) == 59,
              "read-only deploy super-bundle returns 59");
        const auto st = svc.super_bundle_stats();
        check(st.open, "read-only deploy super-bundle opened");
        check(st.read_only, "read-only deploy flag detected");
        check(st.mmap_count == 1, "read-only deploy uses 1 mmap");
        check(st.hits == 3 && st.misses == 0, "read-only deploy hits all 3 modules");
    }
}


void test_super_bundle_delta_overlay_reuse_corrupt_and_compact() {
    ScopedTempDir tmp("delta");
    const auto xdg = tmp.dir / "xdg";
    const auto mods = tmp.dir / "mods";
    std::error_code ec;
    std::filesystem::create_directories(xdg, ec);
    std::filesystem::create_directories(mods, ec);
    ::chmod(xdg.c_str(), 0700);
    ::chmod(mods.c_str(), 0700);

    const auto leaf_path = mods / "leaf.aura";
    const auto mid_path = mods / "mid.aura";
    const auto top_path = mods / "top.aura";

    write_text(leaf_path, "(define (leaf-val x) (+ x 10))\n"
                          "(export leaf-val)\n");
    write_text(mid_path, "(require \"" + leaf_path.string() +
                             "\")\n"
                             "(define (mid-val x) (* (leaf-val x) 2))\n"
                             "(export mid-val)\n");
    write_text(top_path, "(require \"" + mid_path.string() +
                             "\")\n"
                             "(define (top-val x) (+ (mid-val x) 5))\n"
                             "(export top-val)\n");

    const std::string eval_expr = "(begin (require \"" + top_path.string() + "\") (top-val 7))";

    ScopedEnvVar env_xdg("XDG_CACHE_HOME", xdg.c_str());
    ScopedEnvVar env_sb("AURA_SUPER_BUNDLE", nullptr);
    ScopedEnvVar env_sb_path("AURA_SUPER_BUNDLE_PATH", nullptr);

    // 1. Build base .abfb via cold run + explicit flush.
    {
        CompilerService svc;
        auto res = svc.eval(eval_expr);
        check(res.has_value() && is_int(*res) && as_int(*res) == 39, "delta base cold run == 39");
        check(svc.flush_super_bundle(/*read_only_deploy=*/false), "delta base flush succeeds");
    }

    const auto bundle_path = CompilerService::super_bundle_path();
    const auto prof_path = CompilerService::coload_profile_path();
    const auto delta_path = aura::compiler::bundle::delta_bundle_path(bundle_path);
    check(!std::filesystem::exists(delta_path), "no delta after full flush");

    // 2. Edit leaf.aura, run with AURA_SUPER_BUNDLE=0 to produce updated loose .abfc
    //    without rebuilding base .abfb, then emit a delta overlay directly.
    write_text(leaf_path, "(define (leaf-val x) (+ x 30))\n"
                          "(export leaf-val)\n");
    {
        ScopedEnvVar disable_sb("AURA_SUPER_BUNDLE", "0");
        CompilerService svc;
        auto res = svc.eval(eval_expr);
        check(res.has_value() && is_int(*res) && as_int(*res) == 79,
              "loose rebuild for delta == 79");
    }

    std::vector<CoLoadRecord> base_recs;
    check(load_coload_profile(prof_path, base_recs) && base_recs.size() == 3,
          "loaded 3 base coload records");

    // Read base .abfb with SuperBundleReader to get base_checksum and test reuse/delta.
    const std::string build_sha = []() {
        const auto bpath = CompilerService::super_bundle_path();
        const auto fname = std::filesystem::path(bpath).filename().string();
        const std::string prefix = "super_bundle_";
        const std::string suffix = ".abfb";
        if (fname.size() <= prefix.size() + suffix.size())
            return std::string{};
        return fname.substr(prefix.size(), fname.size() - prefix.size() - suffix.size());
    }();
    const auto cfg_bits = ::aura::compiler::pure_init::current_config_bits();

    aura::compiler::bundle::SuperBundleReader reader;
    check(reader.open(bundle_path, build_sha, cfg_bits, /*allow_readonly_deploy=*/true),
          "open base bundle for delta test");
    const std::uint64_t base_cksum = reader.base_checksum();
    check(base_cksum != 0, "base_checksum is non-zero");

    // Compute updated leaf record with new body hash & loose .abfc path.
    std::string leaf_src;
    {
        std::ifstream ifs(leaf_path, std::ios::binary);
        leaf_src.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
    }
    const auto new_body_hash = aura::compiler::fingerprint::compute_body_hash(leaf_src);
    CoLoadRecord leaf_delta;
    for (const auto& rec : base_recs) {
        if (rec.module_path == leaf_path.string()) {
            leaf_delta = rec;
            break;
        }
    }
    leaf_delta.body_hash = new_body_hash;
    // Locate the newly written loose .abfc file for the edited leaf.aura.
    for (const auto& entry : std::filesystem::directory_iterator(xdg / "aura" / "modules")) {
        if (entry.path().extension() != ".abfc")
            continue;
        const std::string pstr = entry.path().string();
        bool in_base = false;
        for (const auto& rec : base_recs) {
            if (rec.abfc_path == pstr) {
                in_base = true;
                break;
            }
        }
        if (!in_base) {
            leaf_delta.abfc_path = pstr;
            break;
        }
    }
    check(!reader.matches_base_entry(leaf_delta), "edited leaf does not match base");

    // Verify zero-copy slice reuse works for unmodified entries.
    aura::compiler::bundle::ReusableSlice reused;
    for (const auto& rec : base_recs) {
        if (rec.module_path != leaf_path.string()) {
            check(reader.matches_base_entry(rec), "unmodified module matches base");
            check(reader.find_reusable_slice(rec, reused) && reused.data != nullptr &&
                      reused.size > 0,
                  "unmodified module provides reusable slice");
        }
    }

    check(aura::compiler::bundle::build_super_bundle_delta(bundle_path, {leaf_delta}, build_sha,
                                                           cfg_bits, base_cksum, &reader),
          "build_super_bundle_delta succeeds");
    check(std::filesystem::exists(delta_path), "delta file created");
    reader.close();

    // 3. Warm run with base + delta overlay: all 3 modules hit, 0 misses!
    {
        CompilerService svc;
        auto res = svc.eval(eval_expr);
        check(res.has_value() && is_int(*res) && as_int(*res) == 79,
              "warm run with delta overlay returns 79");
        const auto st = svc.super_bundle_stats();
        check(st.open, "base+delta bundle is open");
        check(st.hits == 3 && st.misses == 0, "base+delta warm run hits all 3 modules");
        check(st.mmap_count == 2, "base+delta uses 2 mmaps");
    }

    // 4. Corrupt delta overlay: base stays open (2 hits), edited leaf falls back (1 miss).
    {
        std::fstream df(delta_path, std::ios::in | std::ios::out | std::ios::binary);
        check(df.is_open(), "open delta for corruption test");
        df.seekg(0, std::ios::end);
        const auto len = df.tellg();
        if (len > 160) {
            const auto pos = len - std::streamoff{16};
            df.seekg(pos, std::ios::beg);
            char byte = 0;
            df.read(&byte, 1);
            byte = static_cast<char>(byte ^ 0xA5);
            df.seekp(pos, std::ios::beg);
            df.write(&byte, 1);
        }
    }
    {
        CompilerService svc;
        auto res = svc.eval(eval_expr);
        check(res.has_value() && is_int(*res) && as_int(*res) == 79,
              "corrupt delta safely falls back and returns 79");
        const auto st = svc.super_bundle_stats();
        check(st.open, "base bundle stays open despite corrupt delta");
        check(st.checksum_failures >= 1, "corrupt delta records checksum failure");
        check(st.hits == 2 && st.misses == 1, "base serves 2 unmodified modules, 1 miss");
    }

    // 5. Explicit compaction via flush_super_bundle removes delta and returns to 1 mmap.
    {
        CompilerService svc;
        auto res = svc.eval(eval_expr);
        check(res.has_value() && is_int(*res) && as_int(*res) == 79, "pre-compact run == 79");
        check(svc.flush_super_bundle(/*read_only_deploy=*/false), "compaction flush succeeds");
    }
    check(!std::filesystem::exists(delta_path), "compaction removes companion delta file");
    {
        CompilerService svc;
        auto res = svc.eval(eval_expr);
        check(res.has_value() && is_int(*res) && as_int(*res) == 79, "post-compact run == 79");
        const auto st = svc.super_bundle_stats();
        check(st.open && st.mmap_count == 1 && st.hits == 3 && st.misses == 0,
              "post-compact warm run uses 1 mmap and hits all 3 modules");
    }
}

} // namespace

int main() {
    test_coload_tracker_and_profile();
    test_super_bundle_warm_load_edit_corrupt_and_readonly();
    test_super_bundle_delta_overlay_reuse_corrupt_and_compact();
    if (g_failures == 0) {
        std::cout << "test_super_bundle: ALL PASSED\n";
        return 0;
    }
    std::cerr << "test_super_bundle: " << g_failures << " FAILED\n";
    return 1;
}
