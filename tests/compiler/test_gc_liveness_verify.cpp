// @category: unit
// @reason: Issue #6129 — AURA_GC_LIVENESS_VERIFY runs an independent full
// reference mark at every completed GC cycle while leaving sticky-minor / full
// scheduling decisions untouched, and fails on a missed or residual mark.
// The default invocation drives the GC matrix (slice 1/0 x sticky 0/1 x
// request-arena 0/1 x fibers 1/4); a curated env invocation runs one child
// workload directly for the local verification loop.

#include "compiler/gc_heap_registry.hh"
#include "test_harness.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <print>
#include <string>
#include <system_error>
#include <vector>

import std;
import aura.core.ast;
import aura.compiler.evaluator;
import aura.compiler.service;
import aura.compiler.value;

extern "C" std::int64_t aura_alloc_string_len(const char* bytes, std::size_t len);
extern "C" std::uint64_t aura_float_pool_high_water();
extern "C" std::uint64_t aura_jit_pool_size();

namespace {

using aura::compiler::CompilerService;
using aura::compiler::Evaluator;
using aura::compiler::types::as_int;
using aura::compiler::types::EvalValue;
using aura::compiler::types::is_error;
using aura::compiler::types::is_int;
using aura::compiler::types::is_pair;
using aura::compiler::types::is_string;
using aura::compiler::types::make_cell;
using aura::compiler::types::make_float;
using aura::compiler::types::make_int;
using aura::compiler::types::make_pair;
using aura::compiler::types::make_string;
using aura::compiler::types::make_vector;
using aura::compiler::types::make_void;
using aura::test::g_failed;
using aura::test::g_passed;

constexpr const char* kMixedWorkload = R"AURA(
(define lv-rules (hash "speed" 8.0 "worth" 1.5 "magnet" 0.3 "slide" 2.0 "pw" 0.08
                         "slide-buffer" 0.1 "jump" 3.3 "forgive" 0.25 "g" 9.8 "ph" 1.2))
(define lv-keys '("speed" "worth" "magnet" "slide" "pw" "slide-buffer" "jump" "forgive" "g" "ph"))
(define (lv-num j) (exact->inexact (+ 1.0 (/ j 7.0))))
(define (lv-churn n)
  (let loop ((i 0) (acc (list)))
    (if (= i n) (length acc)
      (loop (+ i 1)
            (cons (cons (string-append "t" (number->string i)) (lv-num i)) acc)))))
(define (lv-rules-ok?)
  (let loop ((ks lv-keys))
    (cond ((null? ks) #t)
          ((not (hash-ref lv-rules (car ks) #f)) #f)
          (else (loop (cdr ks))))))
(let loop ((i 0) (bad 0) (held (list)))
  (if (= i 60)
    (begin (display "lv-bad=") (display bad) (newline) bad)
    (let* ((form (lv-churn 20))
           (ok (and (lv-rules-ok?) (= form 20)))
           (fresh (string-append "keep-" (number->string i)))
           (keep (if (< (length held) 32) (cons (cons form fresh) held) (cdr held))))
      (if (and (= (remainder i 5) 0) (< (length (hash-keys lv-rules)) 22))
          (hash-set! lv-rules (string-append "extra" (number->string i)) (lv-num (+ i 3))))
      (loop (+ i 1) (if ok bad (+ bad 1)) keep))))
)AURA";

bool env_enabled(const char* name, bool fallback) {
    const char* raw = std::getenv(name);
    if (raw == nullptr || raw[0] == '\0')
        return fallback;
    return !(raw[0] == '0' || std::string_view(raw) == "off" || std::string_view(raw) == "false");
}

int env_int(const char* name, int fallback) {
    const char* raw = std::getenv(name);
    if (raw == nullptr || raw[0] == '\0')
        return fallback;
    char* end = nullptr;
    const long v = std::strtol(raw, &end, 10);
    return end == raw ? fallback : static_cast<int>(v);
}

void run_manifest_checks() {
    std::println("\n--- #6129 AC2: managed-heap manifest matches seen_* arrays ---");
    const auto manifest = Evaluator::gc_liveness_manifest();
    const auto seen_names = Evaluator::gc_liveness_seen_bitmap_names();
    const std::string gc = aura::test::aura_read_repo_file("src/compiler/evaluator_gc.cpp");
    CHECK(!gc.empty(), "6129: evaluator_gc.cpp readable");
    const auto struct_pos = gc.find("struct Evaluator::IncGcState {");
    CHECK(struct_pos != std::string::npos, "6129: IncGcState located");
    const auto struct_end = gc.find("\n};", struct_pos);
    CHECK(struct_end != std::string::npos, "6129: IncGcState ends");
    std::size_t raw_seen_fields = 0;
    const std::string marker = "std::vector<std::uint8_t> seen_";
    for (std::size_t pos = gc.find(marker, struct_pos);
         pos != std::string::npos && pos < struct_end; pos = gc.find(marker, pos + 1)) {
        ++raw_seen_fields;
    }
    CHECK(raw_seen_fields == 0,
          "6134: IncGcState must not declare scattered std::vector<uint8_t> seen_* fields");
    const auto registry_pos = gc.find("GcMarkRegistry marks;", struct_pos);
    CHECK(registry_pos != std::string::npos && registry_pos < struct_end,
          "6134: IncGcState stores mark arrays in unified GcMarkRegistry");
    CHECK(seen_names.size() == aura::compiler::kHeapKindCount,
          "6129/6134: manifest bitmap names match kHeapKindCount");
    CHECK(manifest.size() >= 13, "6129: manifest names every managed heap class");
    for (const char* required :
         {"pair", "jit_pair", "cell", "vector", "boxed_float", "string", "jit_string", "error",
          "env_frame", "closure", "hash_table", "opaque", "arena_promoted"}) {
        bool found = false;
        for (const char* name : manifest)
            found = found || std::string_view(name) == required;
        CHECK(found, std::string("6129: manifest covers ") + required);
    }
    const auto table = aura::test::aura_read_repo_file("src/core/runtime_config_table.inc");
    CHECK(table.find("AURA_GC_LIVENESS_VERIFY") != std::string::npos,
          "6129: AURA_GC_LIVENESS_VERIFY registered in runtime_config_table.inc");
}

void force_completed_cycle(Evaluator& ev) {
    const auto before = ev.inc_gc_cycles_total();
    for (int step = 0; step < 50000; ++step) {
        (void)ev.reclaim_tw_step_incremental(-1, 0);
        if (ev.inc_gc_cycles_total() > before)
            return;
    }
    CHECK(false, "6129: forced incremental cycle did not complete");
}

void exercise_stale_young_container(Evaluator& ev, std::vector<EvalValue>& roots) {
    // Reproduce #6123's shape deterministically: an old (sticky=1) container
    // is mutated during an open minor cycle to point at a freshly allocated
    // boxed float and JIT string; the next minor cycle must not lose them.
    const auto set_cdr_fn = ev.primitives().lookup("set-cdr!");
    CHECK(set_cdr_fn.has_value(), "6129: set-cdr! primitive available");
    if (!set_cdr_fn)
        return;
    force_completed_cycle(ev); // establish sticky_valid
    std::vector<EvalValue> spine{make_void()};
    const Evaluator::TwVecPin spine_pin(spine);
    for (int i = 0; i < 4000; ++i) {
        const auto id = ev.mint_pair(make_int(i), spine[0], false);
        spine[0] = make_pair(id);
    }
    const auto p_float = ev.mint_pair(make_int(1), make_int(2), false);
    const auto p_jit = ev.mint_pair(make_int(3), make_int(4), false);
    roots.push_back(make_pair(p_float));
    roots.push_back(make_pair(p_jit));
    force_completed_cycle(ev);
    for (int attempt = 0; attempt < 6; ++attempt) {
        const std::uint64_t before_cycles = ev.inc_gc_cycles_total();
        (void)ev.reclaim_tw_step_incremental(-1, 1);
        if (ev.inc_gc_active_probe()) {
            const auto hw0 = aura_float_pool_high_water();
            EvalValue fresh = make_void();
            for (int k = 0; k < 8192; ++k) {
                fresh = make_float(1.0e300 + (attempt * 8192 + k) * 0.1234567);
                if ((static_cast<std::uint64_t>(fresh.val) >> 8) >= hw0 && (fresh.val & 0xFF) == 35)
                    break;
            }
            CHECK((static_cast<std::uint64_t>(fresh.val) >> 8) >= hw0 && (fresh.val & 0xFF) == 35,
                  "6129: allocated a fresh boxed float past the cycle snapshot");
            const auto js0 = aura_jit_pool_size();
            EvalValue jit_val = make_void();
            for (int k = 0; k < 8192; ++k) {
                const std::string jit_text =
                    "lv-jit-fresh-" + std::to_string(attempt) + "-" + std::to_string(k);
                const auto jit_raw = aura_alloc_string_len(jit_text.data(), jit_text.size());
                const auto cand = EvalValue{jit_raw};
                if ((static_cast<std::uint64_t>(jit_raw) >> 8) >= js0) {
                    jit_val = cand;
                    break;
                }
            }
            CHECK((static_cast<std::uint64_t>(jit_val.val) >> 8) >= js0,
                  "6129: allocated a fresh JIT string past the cycle snapshot");
            CHECK(!is_error((*set_cdr_fn)({make_pair(p_float), fresh})),
                  "6129: old container accepts fresh boxed float");
            CHECK(!is_error((*set_cdr_fn)({make_pair(p_jit), jit_val})),
                  "6129: old container accepts fresh JIT string");
            for (int guard = 0; guard < 100000 && ev.inc_gc_cycles_total() == before_cycles;
                 ++guard) {
                (void)ev.reclaim_tw_step_incremental(-1, 1);
            }
            CHECK(ev.inc_gc_cycles_total() > before_cycles, "6129: mutated minor cycle completed");
            force_completed_cycle(ev); // next phase must keep/verify the young values
            return;
        }
        // The cycle finished inside one tiny slice; add live work and retry.
        for (int i = 0; i < 4000; ++i) {
            const auto id = ev.mint_pair(make_int(i), spine[0], false);
            spine[0] = make_pair(id);
        }
    }
    CHECK(false, "6129: could not keep a minor cycle open for stale-mark mutation");
}

void exercise_jit_handoff_grace(Evaluator& ev, std::vector<EvalValue>& roots) {
    // #6109 handoff shape: a fresh JIT string minted after the previous full
    // cycle is rooted into an already-marked pair only after the mark phase
    // completed (Sweeping). The 1-cycle mint-grace must keep it alive; without
    // the grace the full sweep frees it and the reference mark reports it.
    if (env_enabled("AURA_GC_STICKY", true))
        return;
    const auto set_cdr_fn = ev.primitives().lookup("set-cdr!");
    CHECK(set_cdr_fn.has_value(), "6109: set-cdr! primitive available");
    if (!set_cdr_fn)
        return;
    force_completed_cycle(ev); // advances the previous-mint watermark
    const auto p = ev.mint_pair(make_int(77), make_int(88), false);
    roots.push_back(make_pair(p));
    std::vector<EvalValue> spine{make_void()};
    const Evaluator::TwVecPin spine_pin(spine);
    for (int attempt = 0; attempt < 6; ++attempt) {
        for (int i = 0; i < 8000; ++i) {
            const auto id = ev.mint_pair(make_int(i), spine[0], false);
            spine[0] = make_pair(id);
        }
        const std::string txt = "lv-jit-handoff-" + std::to_string(attempt);
        const auto jit_raw = aura_alloc_string_len(txt.data(), txt.size());
        const auto jit_val = EvalValue{jit_raw};
        const auto before_cycles = ev.inc_gc_cycles_total();
        (void)ev.reclaim_tw_step_incremental(-1, 1);
        if (!ev.inc_gc_active_probe())
            continue; // cycle already finished; mint a fresh JIT string and retry
        bool stored = false;
        for (int guard = 0; guard < 200000 && ev.inc_gc_cycles_total() == before_cycles; ++guard) {
            if (ev.inc_gc_phase_probe() == 4u) { // Sweeping: mark/remark complete
                CHECK(!is_error((*set_cdr_fn)({make_pair(p), jit_val})),
                      "6109: handoff root stored during sweeping");
                stored = true;
                break;
            }
            (void)ev.reclaim_tw_step_incremental(-1, 1);
        }
        if (!stored)
            continue;
        for (int guard = 0; guard < 200000 && ev.inc_gc_cycles_total() == before_cycles; ++guard)
            (void)ev.reclaim_tw_step_incremental(-1, 1);
        CHECK(ev.inc_gc_cycles_total() > before_cycles, "6109: handoff full cycle completed");
        return;
    }
    CHECK(false, "6129: could not open a full sweep window for JIT handoff grace");
}

void exercise_request_arena(Evaluator& ev, std::vector<EvalValue>& roots) {
    if (!env_enabled("AURA_REQUEST_ARENA", true))
        return;
    auto* frame = ev.enter_request_arena();
    CHECK(frame != nullptr, "6129: request arena frame entered");
    if (frame == nullptr)
        return;
    const auto str_idx = ev.string_heap_mut().mint(std::string("arena-live-string-6129"));
    const auto pid = ev.mint_pair(make_string(str_idx), make_float(42.25), false);
    const auto vid = ev.mint_vector(std::vector<EvalValue>{make_int(7), make_float(2.5)}, false);
    const auto cid = ev.alloc_scratch_cell(make_pair(pid));
    roots.push_back(make_vector(vid));
    roots.push_back(make_cell(cid));
    force_completed_cycle(ev); // cycle sees the arena-owned slots while live
    const auto promoted = ev.exit_request_arena(frame, make_pair(pid));
    roots.push_back(promoted);
    CHECK(is_pair(promoted), "6129: promoted arena result survives exit");

    auto* dead_frame = ev.enter_request_arena();
    if (dead_frame != nullptr) {
        for (int i = 0; i < 24; ++i) {
            (void)ev.mint_pair(make_int(i), make_float(10.0 + i), false);
            (void)ev.alloc_scratch_cell(make_int(i));
            (void)ev.mint_vector(std::vector<EvalValue>{make_int(i)}, false);
        }
        (void)ev.exit_request_arena(dead_frame, make_void());
    }

    // Regression: an arena-owned vector/cell is kept by its owner tag, so its
    // children must be marked as roots even when the container itself is not in
    // the caller's explicit roots.
    auto* child_frame = ev.enter_request_arena();
    CHECK(child_frame != nullptr, "6129: arena child frame entered");
    if (child_frame != nullptr) {
        const std::string vec_tag = "arena-owned-vector-child-6129";
        const auto vec_sid = ev.string_heap_mut().mint(vec_tag);
        const auto vid = ev.mint_vector(std::vector<EvalValue>{make_string(vec_sid)}, false);
        CHECK(ev.arena_owner_for_vector(vid) != 0, "6129: vector is arena-owned");
        // Neither the arena-owned vector nor its string is in `roots`.
        force_completed_cycle(ev);
        CHECK(ev.string_heap()[vec_sid] == vec_tag,
              "6129: arena-owned vector keeps its string child alive");
        (void)ev.exit_request_arena(child_frame, make_void());
    }
}

void exercise_modules(Evaluator& ev) {
    const auto path =
        std::filesystem::temp_directory_path() /
        ("aura_lv_mod_" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".aura");
    {
        std::ofstream out(path, std::ios::trunc);
        out << "(define (lv-module-fn x) (cons (string-append \"mod\" (number->string x)) "
               "(exact->inexact x)))\n";
    }
    const auto loaded = ev.load_module_file(path.string());
    (void)loaded;
    force_completed_cycle(ev);
    (void)ev.gc_module(path.string());
    force_completed_cycle(ev);
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

void exercise_fibers(CompilerService& cs) {
    const int n = env_int("AURA_GC_LIVENESS_FIBERS", 1);
    std::string src = "(define (lv-job n) (let loop ((i 0) (acc (list))) (if (= i n) (length acc) "
                      "(begin (if (= (remainder i 24) 0) (fiber:sleep 1) #f) "
                      "(loop (+ i 1) (cons (cons (string-append \"f\" (number->string i)) "
                      "(exact->inexact i)) acc))))))"
                      "(define lv-fs (list";
    for (int i = 0; i < n; ++i)
        src += " (fiber:spawn (lambda () (lv-job 120)))";
    src += "))(let loop ((rs lv-fs) (sum 0)) (if (null? rs) sum "
           "(loop (cdr rs) (+ sum (fiber:join (car rs))))))";
    const auto r = cs.eval(src);
    CHECK(r.has_value() && is_int(*r), "6129: fiber workload evaluated");
}

void run_workload_checks() {
    CompilerService cs;
    auto& ev = cs.evaluator();
    std::vector<EvalValue> roots;
    const Evaluator::TwVecPin pin(roots);
    const bool verify_on = Evaluator::gc_liveness_verify_enabled();
    if (std::getenv("AURA_GC_LIVENESS_CONTROL") != nullptr) {
        // Deterministic direct-allocation control for AC1: same allocations
        // and forced cycles with verify on/off must schedule the same
        // minor/full split.
        for (int round = 0; round < 8; ++round) {
            for (int j = 0; j < 16; ++j) {
                const auto sidx = ev.string_heap_mut().mint(
                    std::string("ctrl-") + std::to_string(round) + "-" + std::to_string(j));
                const auto pid =
                    ev.mint_pair(make_string(sidx), make_float(1.0e300 + j * 0.13), false);
                const auto cid = ev.alloc_scratch_cell(make_pair(pid));
                roots.push_back(make_string(sidx));
                roots.push_back(make_pair(pid));
                roots.push_back(make_cell(cid));
            }
            force_completed_cycle(ev);
        }
        std::println("LIVENESS_VERIFY cycles={} minor={} full={} verified={} mismatches={}",
                     ev.inc_gc_cycles_total(), ev.gc_sticky_minor_cycles(),
                     ev.gc_sticky_full_cycles(), ev.gc_liveness_verified_cycles(),
                     ev.gc_liveness_mismatches());
        if (const char* result_path = std::getenv("AURA_GC_LIVENESS_RESULT_FILE"))
            std::ofstream(result_path, std::ios::trunc) << "minor=" << ev.gc_sticky_minor_cycles()
                                                        << " full=" << ev.gc_sticky_full_cycles();
        if (verify_on) {
            CHECK(ev.gc_liveness_verified_cycles() > 0, "6129: control cycles were verified");
            CHECK(ev.gc_liveness_mismatches() == 0, "6129: control mismatches == 0");
        } else {
            CHECK(ev.gc_liveness_verified_cycles() == 0,
                  "6129: liveness verify stays off by default");
        }
        return;
    }

    const auto mixed = cs.eval(kMixedWorkload);
    CHECK(mixed.has_value() && is_int(*mixed) && as_int(*mixed) == 0,
          "6129: mixed boxed-float/string/hash workload stays correct");
    if (mixed)
        roots.push_back(*mixed);

    const auto closure = cs.eval("(lambda (x) (cons x \"closure-live\"))");
    CHECK(closure.has_value(), "6129: closure workload evaluated");
    if (closure)
        roots.push_back(*closure);
    const auto hash_root = cs.eval("(hash \"a\" (list 1.5 2.5) \"b\" (vector 3.5 4.5))");
    CHECK(hash_root.has_value(), "6129: hash/float root evaluated");
    if (hash_root)
        roots.push_back(*hash_root);

    exercise_modules(ev);
    exercise_fibers(cs);
    exercise_stale_young_container(ev, roots);
    exercise_jit_handoff_grace(ev, roots);

    for (int round = 0; round < 24; ++round) {
        for (int j = 0; j < 8; ++j) {
            const auto sidx = ev.string_heap_mut().mint(
                std::string("lv-str-") + std::to_string(round) + "-" + std::to_string(j));
            const auto pid =
                ev.mint_pair(make_string(sidx), make_float(1.0e300 + j * 0.1234567), false);
            const auto vid = ev.mint_vector(
                std::vector<EvalValue>{make_int(j), make_float(0.1 + j * 0.13)}, false);
            const auto cid = ev.alloc_scratch_cell(make_pair(pid));
            roots.push_back(make_string(sidx));
            roots.push_back(make_pair(pid));
            roots.push_back(make_vector(vid));
            roots.push_back(make_cell(cid));
            const auto jit_raw = aura_alloc_string_len("jit-live-string", 15);
            if (is_string(EvalValue{jit_raw}))
                roots.push_back(EvalValue{jit_raw});
            // Dead garbage, collected on the following cycle.
            (void)ev.mint_pair(make_int(j), make_float(1.0e300 + 99.0 + j * 0.13), false);
        }
        if (roots.size() > 256)
            roots.erase(roots.begin(), roots.begin() + 96);
        force_completed_cycle(ev);
    }
    exercise_request_arena(ev, roots);
    force_completed_cycle(ev);
    force_completed_cycle(ev);

    const bool sticky_on = env_enabled("AURA_GC_STICKY", true);
    std::println("LIVENESS_VERIFY cycles={} minor={} full={} verified={} mismatches={}",
                 ev.inc_gc_cycles_total(), ev.gc_sticky_minor_cycles(), ev.gc_sticky_full_cycles(),
                 ev.gc_liveness_verified_cycles(), ev.gc_liveness_mismatches());
    if (const char* result_path = std::getenv("AURA_GC_LIVENESS_RESULT_FILE"))
        std::ofstream(result_path, std::ios::trunc)
            << "minor=" << ev.gc_sticky_minor_cycles() << " full=" << ev.gc_sticky_full_cycles();
    CHECK(ev.gc_liveness_mismatches() == 0, "6129: liveness verify found 0 mismatches");
    if (verify_on) {
        CHECK(ev.gc_liveness_verified_cycles() > 0,
              "6129: liveness verify ran at completed cycle boundaries");
        if (sticky_on)
            CHECK(ev.gc_sticky_minor_cycles() > 0,
                  "6129: sticky minor cycles still occur with liveness verify armed");
    } else {
        CHECK(ev.gc_liveness_verified_cycles() == 0, "6129: liveness verify stays off by default");
    }
}

int run_matrix_children(const char* self) {
    std::println("\n--- #6129 AC3: GC matrix under liveness verify ---");
    const char* exe = self;
    std::error_code ec;
    const auto resolved = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (!ec && !resolved.empty())
        exe = resolved.c_str();
    int failures = 0;
    int total = 0;
    for (int slice : {1, 0}) {
        for (int sticky : {0, 1}) {
            for (int arena : {0, 1}) {
                for (int fibers : {1, 4, 80}) {
                    ++total;
                    const std::string cmd =
                        std::format("env AURA_GC_LIVENESS_MATRIX_CHILD=1 AURA_GC_LIVENESS_VERIFY=1 "
                                    "AURA_GC_SLICE_US={} AURA_GC_STICKY={} AURA_REQUEST_ARENA={} "
                                    "AURA_GC_LIVENESS_FIBERS={} '{}' >/dev/null",
                                    slice, sticky, arena, fibers, exe);
                    const int rc = std::system(cmd.c_str());
                    if (rc != 0) {
                        std::println("  matrix FAIL slice={} sticky={} arena={} fibers={} rc={}",
                                     slice, sticky, arena, fibers, rc);
                        ++failures;
                    }
                }
            }
        }
    }
    CHECK(failures == 0, std::format("6129: all {} matrix combinations pass", total));

    // Verify-off control: sticky minor cycles must still occur with the
    // verifier disabled and match the verify-on schedule (AC1).
    const auto tmp = std::filesystem::temp_directory_path() /
                     ("aura_lv_counts_" +
                      std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto on_path = tmp.string() + "_on";
    const auto off_path = tmp.string() + "_off";
    const std::string on_cmd =
        std::format("env AURA_GC_LIVENESS_MATRIX_CHILD=1 AURA_GC_LIVENESS_CONTROL=1 "
                    "AURA_GC_LIVENESS_VERIFY=1 AURA_GC_SLICE_US=1 AURA_GC_STICKY=1 "
                    "AURA_REQUEST_ARENA=1 AURA_GC_LIVENESS_FIBERS=1 "
                    "AURA_GC_LIVENESS_RESULT_FILE='{}' '{}' >/dev/null",
                    on_path, exe);
    CHECK(std::system(on_cmd.c_str()) == 0, "6129: verify-on sticky control workload passes");
    const std::string off_cmd =
        std::format("env AURA_GC_LIVENESS_MATRIX_CHILD=1 AURA_GC_LIVENESS_CONTROL=1 "
                    "AURA_GC_LIVENESS_VERIFY=0 AURA_GC_SLICE_US=1 AURA_GC_STICKY=1 "
                    "AURA_REQUEST_ARENA=1 AURA_GC_LIVENESS_FIBERS=1 "
                    "AURA_GC_LIVENESS_RESULT_FILE='{}' '{}' >/dev/null",
                    off_path, exe);
    CHECK(std::system(off_cmd.c_str()) == 0, "6129: verify-off sticky control workload passes");
    auto read_counts = [](const std::string& path) {
        std::ifstream in(path);
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    };
    const std::string on_counts = read_counts(on_path);
    const std::string off_counts = read_counts(off_path);
    CHECK(!on_counts.empty(), "6129: verify-on wrote cycle counts");
    CHECK(on_counts == off_counts,
          "6129: sticky minor/full schedule is identical with verify on/off");
    CHECK(on_counts.find("minor=0") == std::string::npos,
          "6129: sticky minor cycles occur with liveness verify armed");
    std::error_code cleanup_ec;
    std::filesystem::remove(on_path, cleanup_ec);
    std::filesystem::remove(off_path, cleanup_ec);
    return failures;
}

} // namespace

int main(int argc, char** argv) {
    (void)argc;
    std::println("=== Issue #6129: full-liveness GC verification ===");
    run_manifest_checks();
    const bool child = std::getenv("AURA_GC_LIVENESS_MATRIX_CHILD") != nullptr;
    const bool configured = std::getenv("AURA_GC_LIVENESS_VERIFY") != nullptr ||
                            std::getenv("AURA_GC_SLICE_US") != nullptr ||
                            std::getenv("AURA_GC_STICKY") != nullptr ||
                            std::getenv("AURA_REQUEST_ARENA") != nullptr ||
                            std::getenv("AURA_GC_LIVENESS_FIBERS") != nullptr;
    if (child || configured)
        run_workload_checks();
    else
        (void)run_matrix_children(argv[0]);
    std::println("\n=== #6129 results: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
