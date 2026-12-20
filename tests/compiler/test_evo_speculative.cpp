// test_evo_speculative.cpp - Issue #6108 (I10): Agent/EDSL evolution canonical
// AST diff fingerprinting, semantic memoization (#5621), offload:* speculative
// parallel precompilation (#6028 cancellation), short-lived candidate routing
// (#6106), 100% ROLLBACK reclamation (#6034 + RequestArena), and 1/2/4/8-thread
// scaling benchmarks.
#include "compiler/dual_version_table.hh"
#include "compiler/evo_speculative.hh"
#include "compiler/tier_bandit.hh"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

using namespace aura::compiler::evo_spec;

namespace {

int g_passed = 0;
int g_failed = 0;

void check(bool cond, const char* msg) {
    if (cond) {
        ++g_passed;
        std::printf("  PASS: %s\n", msg);
    } else {
        ++g_failed;
        std::printf("  FAIL: %s\n", msg);
    }
}

std::uint64_t read_rss_kb() {
    std::ifstream ifs("/proc/self/status");
    std::string line;
    while (std::getline(ifs, line)) {
        if (line.starts_with("VmRSS:")) {
            const std::size_t pos = line.find_first_of("0123456789");
            if (pos != std::string::npos)
                return std::strtoull(line.c_str() + pos, nullptr, 10);
        }
    }
    return 0;
}

std::string build_worldline_source(int num_defs, int mutated_idx, int variant_id,
                                   bool alpha_rename_only) {
    std::string src;
    src.reserve(static_cast<std::size_t>(num_defs) * 96u);
    for (int idx = 0; idx < num_defs; ++idx) {
        if (idx == mutated_idx) {
            if (alpha_rename_only) {
                src += "; alpha-renamed variant " + std::to_string(variant_id) + "\n";
                src += "(define (fn-" + std::to_string(idx) + " alpha_" +
                       std::to_string(variant_id) + " beta_" + std::to_string(variant_id) +
                       ") (let ((tmp_" + std::to_string(variant_id) + " (+ alpha_" +
                       std::to_string(variant_id) + " " + std::to_string(idx + 1) + "))) (+ tmp_" +
                       std::to_string(variant_id) + " beta_" + std::to_string(variant_id) + ")))\n";
            } else {
                src += "(define (fn-" + std::to_string(idx) + " x y) (let ((tmp (+ x " +
                       std::to_string(idx + 100 + variant_id) + "))) (+ tmp (* y " +
                       std::to_string(2 + (variant_id % 7)) + "))))\n";
            }
        } else {
            src += "(define (fn-" + std::to_string(idx) + " x y) (let ((tmp (+ x " +
                   std::to_string(idx + 1) + "))) (+ tmp y)))\n";
        }
    }
    return src;
}

void test_canonical_ast_and_purity() {
    const std::string src_a = "(define (score x y) (let ((s (+ x y))) (* s 2)))";
    const std::string src_b = "; comment ignored\n(define (score arg1 arg2)\n  (let ((sum (+ arg1 "
                              "arg2)))\n    (* sum 2)))";
    const std::string src_c = "(define (score x y) (let ((s (+ x y))) (* s 3)))";

    const std::string can_a = canonicalize_sexpr(src_a);
    const std::string can_b = canonicalize_sexpr(src_b);
    const std::string can_c = canonicalize_sexpr(src_c);

    check(can_a == can_b, "alpha-renamed + comment/whitespace variants match canonical AST");
    check(canonical_ast_fingerprint(src_a) == canonical_ast_fingerprint(src_b),
          "alpha-renamed variants produce identical 64-bit fingerprint");
    check(can_a != can_c, "semantically different body produces different canonical AST");

    const std::string lam_a = "(lambda (u v) (+ u (* v 2)))";
    const std::string lam_b = "(lambda (p q) (+ p (* q 2)))";
    check(canonicalize_sexpr(lam_a) == canonicalize_sexpr(lam_b),
          "lambda parameter alpha-renaming is canonical");

    const auto pure_units = extract_definition_units(src_a);
    const auto impure_units =
        extract_definition_units("(define (mut-fn x) (begin (set! x (+ x 1)) x))");
    check(pure_units.size() == 1 && pure_units.at(0).is_pure, "pure function detected as pure");
    check(impure_units.size() == 1 && !impure_units.at(0).is_pure,
          "set! function detected as impure (never memoized)");
}

void test_diff_equivalence_and_memo_presets() {
    SpeculativeEngine engine(
        EngineConfig{.worker_threads = 2, .queue_cap = 128, .memo_capacity = 2048});
    constexpr std::uint64_t kCfgA = 0x1001ull;
    constexpr std::uint64_t kCfgB = 0x2002ull;

    // 29 built-in presets seeded & hit in sub-ms.
    const std::size_t seeded = engine.memo_cache().seed_builtin_presets(kCfgA);
    check(seeded == kBuiltinPresetCount, "29 built-in EDSL presets seeded");

    const auto preset_fp =
        canonical_ast_fingerprint("(define (preset-09 val low_b high_b) "
                                  "(if (< val low_b) low_b (if (> val high_b) high_b val)))");
    const auto t0 = std::chrono::steady_clock::now();
    const auto hit_a = engine.memo_cache().lookup(MemoKey{preset_fp, 0, kCfgA});
    const auto lookup_us =
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
            .count();
    const auto miss_b = engine.memo_cache().lookup(MemoKey{preset_fp, 0, kCfgB});
    check(hit_a.has_value(), "alpha-renamed preset hits content-addressed memo cache");
    check(lookup_us < 1000, "preset memo hit is sub-millisecond");
    check(!miss_b.has_value(), "config_bits isolates memo entries across tenants/configs");

    // Impure entries rejected by SemanticMemoCache.
    engine.memo_cache().store(MemoKey{0xdeadbeefull, 0, kCfgA},
                              MemoValue{1, 2, 3, 10, 0, /*pure_verified=*/false});
    check(!engine.memo_cache().lookup(MemoKey{0xdeadbeefull, 0, kCfgA}).has_value(),
          "impure memo value is never stored");

    // Differential reuse vs full recompile: 0 deviation.
    const std::string parent_src = build_worldline_source(20, -1, 0, false);
    const std::string cand_src = build_worldline_source(20, 7, 3, false);
    const auto parent_wl = engine.compile_full_worldline(1, parent_src, kCfgA);
    const auto full_cand_wl = engine.compile_full_worldline(2, cand_src, kCfgA);

    CandidateSpec spec;
    spec.candidate_id = 2;
    spec.source = cand_src;
    spec.config_bits = kCfgA;
    spec.short_lived_trial = true;
    spec.expected_trial_calls = 1;

    auto handle = engine.submit_candidate(parent_wl, std::move(spec));
    check(engine.wait_candidate(handle), "differential candidate compiled cleanly");

    bool zero_deviation = (handle->result.artifacts.size() == full_cand_wl.definitions.size());
    for (const auto& [name, full_art] : full_cand_wl.definitions) {
        const auto found = handle->result.artifacts.find(name);
        if (found == handle->result.artifacts.end() ||
            found->second.ir_digest != full_art.ir_digest ||
            found->second.type_proof_hash != full_art.type_proof_hash ||
            found->second.eval_digest != full_art.eval_digest) {
            zero_deviation = false;
            break;
        }
    }
    check(zero_deviation, "differential reuse has 0 deviation from full recompile");
    check(handle->result.defs_reused == 19 && handle->result.defs_recompiled == 1,
          "19/20 unchanged definitions reused from parent worldline");
    check(handle->result.routed_baseline_only,
          "short-lived trial candidate stays on FastBaseline (no costly LLVM)");

    engine.rollback_candidate(handle);
}

void test_hot_promotion_and_cancellation() {
    SpeculativeEngine engine(
        EngineConfig{.worker_threads = 2, .queue_cap = 128, .memo_capacity = 512});
    constexpr std::uint64_t kCfg = 0x3003ull;
    const auto parent_wl = engine.compile_full_worldline(1, "(define (base x) (+ x 1))", kCfg);

    // Hot candidate with loop promotes to LLVM.
    CandidateSpec hot_spec;
    hot_spec.candidate_id = 10;
    hot_spec.source = "(define (base x) (+ x 1))\n(define (hot-loop n acc) (if (= n 0) acc "
                      "(hot-loop (- n 1) (+ acc n))))";
    hot_spec.config_bits = kCfg;
    hot_spec.short_lived_trial = false;
    hot_spec.expected_trial_calls = 5000;
    auto hot_h = engine.submit_candidate(parent_wl, std::move(hot_spec));
    check(engine.wait_candidate(hot_h), "hot candidate compiled");
    check(!hot_h->result.routed_baseline_only,
          "retained hot candidate with loops upgrades to AsyncLlvmOffload");

    WorldlineSnapshot live_wl = parent_wl;
    aura::compiler::rebind_rt::DualVersionTable dvt;
    check(engine.commit_candidate(hot_h, live_wl, &dvt),
          "commit_candidate publishes to worldline & DualVersionTable");
    check(live_wl.definitions.contains("hot-loop"), "committed definition visible in worldline");

    // Cancellation safety: cancelled task must never publish half-baked artifacts.
    std::atomic<bool> worker_entered{false};
    CandidateSpec slow_spec;
    slow_spec.candidate_id = 11;
    slow_spec.source = "(define (base x) (+ x 1))\n(define (slow-cand x) (+ x 99))";
    slow_spec.config_bits = kCfg;
    slow_spec.custom_lower_fn = [&](const DefinitionUnit& unit,
                                    std::stop_token st) -> CompiledDefArtifact {
        worker_entered.store(true, std::memory_order_release);
        for (int iter = 0; iter < 200 && !st.stop_requested(); ++iter)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return lower_definition_unit(unit, LowerContext{0, kCfg});
    };
    auto slow_h = engine.submit_candidate(parent_wl, std::move(slow_spec));
    while (!worker_entered.load(std::memory_order_acquire))
        std::this_thread::yield();
    engine.cancel_candidate(slow_h);
    (void)engine.wait_candidate(slow_h, std::chrono::milliseconds{500});
    check(slow_h->state.load(std::memory_order_acquire) == CandidateState::Cancelled,
          "eliminated candidate cancelled promptly via offload:* stop_token");
    check(!slow_h->result.published, "cancelled candidate never publishes half-baked artifacts");
    check(!engine.commit_candidate(slow_h, live_wl, &dvt),
          "commit_candidate refuses cancelled candidate");
}

void test_rollback_reclamation_10k_generations() {
    SpeculativeEngine engine(
        EngineConfig{.worker_threads = 2, .queue_cap = 256, .memo_capacity = 512});
    constexpr std::uint64_t kCfg = 0x4004ull;
    const auto parent_wl =
        engine.compile_full_worldline(1, build_worldline_source(10, -1, 0, false), kCfg);
    aura::compiler::rebind_rt::DualVersionTable dvt;

    std::uint64_t rss_at_1k = 0;
    std::uint64_t rss_at_10k = 0;
    constexpr int kGenerations = 10000;
    for (int gen = 1; gen <= kGenerations; ++gen) {
        CandidateSpec spec;
        spec.candidate_id = static_cast<std::uint64_t>(gen);
        spec.source = build_worldline_source(10, gen % 10, gen % 50, (gen % 2) == 0);
        spec.config_bits = kCfg;
        spec.short_lived_trial = true;
        auto h = engine.submit_candidate(parent_wl, std::move(spec));
        (void)engine.wait_candidate(h);
        engine.rollback_candidate(h, &dvt);
        if (gen == 1000)
            rss_at_1k = read_rss_kb();
        if (gen == kGenerations)
            rss_at_10k = read_rss_kb();
    }

    const auto st = engine.stats();
    check(st.candidates_rolled_back == static_cast<std::uint64_t>(kGenerations),
          "10,000 evolution rollback generations completed");
    check(st.rollback_bytes_allocated > 0 &&
              st.rollback_bytes_reclaimed == st.rollback_bytes_allocated,
          "ROLLBACK candidate memory 100% reclaimed");
    check(st.live_candidate_bytes == 0, "live_candidate_bytes == 0 after all rollbacks");

    const std::int64_t rss_delta_kb =
        static_cast<std::int64_t>(rss_at_10k) - static_cast<std::int64_t>(rss_at_1k);
    std::printf("  10k-gen RSS: at_1k=%llu KB, at_10k=%llu KB, delta=%lld KB\n",
                static_cast<unsigned long long>(rss_at_1k),
                static_cast<unsigned long long>(rss_at_10k), static_cast<long long>(rss_delta_kb));
    check(rss_delta_kb < 8192, "10,000-generation evolution RSS has no sustained growth (< 8 MB)");
}

void benchmark_incremental_and_scaling() {
    constexpr std::uint64_t kCfg = 0x5005ull;
    constexpr int kNumDefs = 25;
    constexpr int kNumCandidates = 100;
    const std::string parent_src = build_worldline_source(kNumDefs, -1, 0, false);

    // Prepare 100 evolution candidates: 50% alpha/comment equivalent or repeated
    // variants (exercises canonical AST fingerprint hit rate >= 40%), 50% novel.
    std::vector<std::string> candidate_sources;
    candidate_sources.reserve(kNumCandidates);
    for (int idx = 0; idx < kNumCandidates; ++idx) {
        const bool alpha_equiv = (idx % 2 == 0);
        candidate_sources.push_back(
            build_worldline_source(kNumDefs, idx % kNumDefs, idx % 15, alpha_equiv));
    }

    // Simulated realistic per-definition lowering work (pure CPU hash loop)
    // so both baseline and speculative paths measure true compilation compute & scaling.
    auto heavy_lower = [&](const DefinitionUnit& unit, std::stop_token st) -> CompiledDefArtifact {
        std::uint64_t work = unit.body_fingerprint;
        for (int rep = 0; rep < 3000; ++rep) {
            if ((rep & 255) == 0 && st.stop_requested())
                break;
            work = (work ^ (work >> 13u)) * 1099511628211ull + static_cast<std::uint64_t>(rep);
        }
        auto art = lower_definition_unit(unit, LowerContext{0, kCfg});
        art.eval_digest ^= (work & 0u); // keep work live without altering deterministic digest
        return art;
    };

    // 1. Single-candidate incremental compile + mount latency (3 runs -> median <= 3 ms).
    std::vector<double> single_ms;
    {
        SpeculativeEngine eng(
            EngineConfig{.worker_threads = 4, .queue_cap = 256, .memo_capacity = 2048});
        const auto parent_wl = eng.compile_full_worldline(1, parent_src, kCfg);
        aura::compiler::rebind_rt::DualVersionTable dvt;
        for (int run = 0; run < 3; ++run) {
            WorldlineSnapshot target_wl = parent_wl;
            CandidateSpec spec;
            spec.candidate_id = static_cast<std::uint64_t>(100 + run);
            spec.source = build_worldline_source(kNumDefs, 3, 50 + run, false);
            spec.config_bits = kCfg;
            spec.short_lived_trial = true;
            const auto t0 = std::chrono::steady_clock::now();
            auto h = eng.submit_candidate(parent_wl, std::move(spec));
            (void)eng.wait_candidate(h);
            (void)eng.commit_candidate(h, target_wl, &dvt);
            const double elapsed_ms =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0)
                    .count();
            single_ms.push_back(elapsed_ms);
        }
    }
    std::sort(single_ms.begin(), single_ms.end());
    const double single_median_ms = single_ms.at(1);
    std::printf(
        "  single-candidate incremental+mount: runs=[%.3f, %.3f, %.3f] ms, median=%.3f ms\n",
        single_ms.at(0), single_ms.at(1), single_ms.at(2), single_median_ms);
    check(single_median_ms <= 3.0, "single candidate incremental compile + mount <= 3 ms (median)");

    // 2. Full sequential baseline (100 candidates x 25 defs, no diff/memo/parallel).
    std::vector<double> baseline_ms;
    for (int run = 0; run < 3; ++run) {
        const auto t0 = std::chrono::steady_clock::now();
        std::stop_source dummy_stop;
        for (const auto& src : candidate_sources) {
            const auto units = extract_definition_units(src);
            for (const auto& unit : units) {
                volatile auto digest = heavy_lower(unit, dummy_stop.get_token()).eval_digest;
                (void)digest;
            }
        }
        baseline_ms.push_back(
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0)
                .count());
    }
    std::sort(baseline_ms.begin(), baseline_ms.end());
    const double baseline_median_ms = baseline_ms.at(1);

    // 3. Speculative parallel incremental (1 / 2 / 4 / 8 threads, 3 runs each).
    double hit_rate = 0.0;
    double spec_4t_median_ms = 0.0;
    double t1_median_ms = 0.0;
    for (const std::size_t threads :
         {std::size_t{1}, std::size_t{2}, std::size_t{4}, std::size_t{8}}) {
        std::vector<double> run_ms;
        for (int run = 0; run < 3; ++run) {
            SpeculativeEngine eng(
                EngineConfig{.worker_threads = threads, .queue_cap = 256, .memo_capacity = 2048});
            const auto parent_wl = eng.compile_full_worldline(1, parent_src, kCfg);
            const auto t0 = std::chrono::steady_clock::now();
            std::vector<std::shared_ptr<CandidateHandle>> handles;
            handles.reserve(kNumCandidates);
            for (int idx = 0; idx < kNumCandidates; ++idx) {
                CandidateSpec spec;
                spec.candidate_id = static_cast<std::uint64_t>(idx + 1);
                spec.source = candidate_sources.at(static_cast<std::size_t>(idx));
                spec.config_bits = kCfg;
                spec.short_lived_trial = true;
                spec.custom_lower_fn = heavy_lower;
                handles.push_back(eng.submit_candidate(parent_wl, std::move(spec)));
            }
            for (auto& handle : handles) {
                (void)eng.wait_candidate(handle);
                eng.rollback_candidate(handle);
            }
            run_ms.push_back(
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0)
                    .count());
            if (threads == 4 && run == 0) {
                const auto st = eng.stats();
                const auto hits = st.defs_reused_from_parent + st.defs_memo_hits;
                hit_rate = st.defs_total > 0
                               ? static_cast<double>(hits) / static_cast<double>(st.defs_total)
                               : 0.0;
            }
        }
        std::sort(run_ms.begin(), run_ms.end());
        const double med = run_ms.at(1);
        if (threads == 1)
            t1_median_ms = med;
        if (threads == 4)
            spec_4t_median_ms = med;
        const double speedup_vs_1t = med > 0.0 ? t1_median_ms / med : 1.0;
        const double reduction_pct =
            baseline_median_ms > 0.0 ? (1.0 - med / baseline_median_ms) * 100.0 : 0.0;
        std::printf(
            "  100-cand threads=%zu: median=%.2f ms (vs 1T=%.2fx, vs full-seq=%.1f%% reduction)\n",
            threads, med, speedup_vs_1t, reduction_pct);
    }

    std::printf("  canonical AST fingerprint hit rate: %.1f%% (baseline full-seq median=%.2f ms)\n",
                hit_rate * 100.0, baseline_median_ms);
    check(hit_rate >= 0.40, "canonical AST fingerprint hit rate >= 40%");
    const double reduction_4t =
        baseline_median_ms > 0.0 ? (1.0 - spec_4t_median_ms / baseline_median_ms) : 0.0;
    check(reduction_4t >= 0.60, "100-candidate parallel trial total compile time reduced >= 60%");
}

} // namespace

int main() {
    test_canonical_ast_and_purity();
    test_diff_equivalence_and_memo_presets();
    test_hot_promotion_and_cancellation();
    test_rollback_reclamation_10k_generations();
    benchmark_incremental_and_scaling();
    std::printf("test_evo_speculative_6108: %d/%d passed\n", g_passed, g_passed + g_failed);
    return g_failed == 0 ? 0 : 1;
}
