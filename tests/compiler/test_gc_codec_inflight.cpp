// @category: unit
// @reason: Issue #5928 — the process-global codec_inflight_roots::active()
// made every collector stand down while any thread decoded a payload, so 50
// concurrent WS/JSON decodes starved the whole process's GC. The same gate
// ran after the budget-pressure sample was consumed, so a stood-down pass
// dropped the pressure signal (lost wake-up). The hash-slot protection table
// was a fixed 1 << 20 atomic array that silently reported out-of-range slots
// unprotected.
//
//   AC1: a Registered codec frame (every mint pushed under CreationGuard)
//        does not block the collector: an open incremental cycle advances
//        under a live decode frame.
//   AC2: a Deferred frame ((eval ...) / batched aura_ext) still blocks.
//   AC3: a consumed budget-pressure sample survives a stand-down return.
//   AC4: hash-slot protection covers slots beyond the old 1 << 20 bound and
//        is replaced wholesale by the next publish.
//   AC5: the #5294 / #4758 stand-down contract still holds for a Deferred
//        frame (reclaim returns false and keeps the request pending).
//   AC6: a content-intern resurrection hit during an open sweep must mark the
//        reused dead string slot seen before it can be published as a value.

#include "test_harness.hpp"

#include "compiler/codec_inflight_roots.hh"
#include "compiler/locked_string_heap.hh"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <string>
#include <print>
#include <thread>
#include <vector>

import std;
import aura.core.ast;
import aura.compiler.evaluator;
import aura.compiler.service;
import aura.compiler.value;

extern "C" bool aura_gc_pending_reclaim() noexcept;
extern "C" void aura_gc_clear_pending_reclaim() noexcept;

namespace {

using aura::compiler::CompilerService;
using aura::compiler::Evaluator;
using aura::compiler::codec_inflight_roots::FrameRooting;
using aura::compiler::codec_inflight_roots::ScopedFrame;
using aura::compiler::types::as_int;
using aura::compiler::types::as_string_idx;
using aura::compiler::types::EvalValue;
using aura::compiler::types::is_int;
using aura::compiler::types::is_pair;
using aura::compiler::types::is_string;
using aura::compiler::types::make_int;
using aura::compiler::types::make_pair;
using aura::compiler::types::make_string;
using aura::compiler::types::make_void;
using aura::test::g_failed;
using aura::test::g_passed;

// A spine large enough that one 200 us slice cannot finish the mark.
std::vector<EvalValue> make_live_spine(Evaluator& ev, int n) {
    std::vector<EvalValue> head{make_void()};
    for (int i = 0; i < n; ++i) {
        const auto id = ev.mint_pair(make_int(i), head[0], false);
        head[0] = make_pair(id);
    }
    return head;
}

void ac5928_registered_frame_does_not_starve() {
    std::println("\n--- #5928 AC1: a registered codec frame lets the collector run ---");
    (void)::setenv("AURA_GC_SLICE_US", "200", 1);
    CompilerService cs;
    auto& ev = cs.evaluator();
    std::vector<EvalValue> head = make_live_spine(ev, 200'000);
    const Evaluator::TwVecPin pin(head);
    aura_gc_clear_pending_reclaim();

    std::atomic<bool> ready{false};
    std::atomic<bool> stop{false};
    std::thread decoder([&] {
        ScopedFrame frame(FrameRooting::Registered);
        aura::compiler::codec_inflight_roots::push(frame.id(), make_int(7).val);
        aura::compiler::codec_inflight_roots::push_hash_slot(frame.id(), 42);
        ready.store(true, std::memory_order_release);
        while (!stop.load(std::memory_order_acquire))
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    });
    while (!ready.load(std::memory_order_acquire))
        std::this_thread::sleep_for(std::chrono::milliseconds(1));

    CHECK(aura::compiler::codec_inflight_roots::active(),
          "5928: the decode frame is visible process-wide");
    CHECK(!aura::compiler::codec_inflight_roots::collection_blocked(),
          "5928: a registered frame does not block the collector");

    // The due window opens a cycle: before the fix the non-incremental gate
    // saw active() and returned without a slice.
    const auto slices_before = ev.inc_gc_slices_total();
    for (int i = 0; i < 4; ++i) {
        std::vector<EvalValue> elems(32768, make_int(i));
        (void)ev.mint_vector(std::move(elems), false);
    }
    ev.maybe_reclaim_tw_unreachable();
    CHECK(ev.inc_gc_slices_total() > slices_before,
          "5928: a registered decode no longer starves the collector");

    // A full mark under the same live decode frame must also run.
    CHECK(ev.reclaim_tw_unreachable_now(), "5928: the full reclaim runs under a registered decode");

    stop.store(true, std::memory_order_release);
    decoder.join();
}

void ac5928_deferred_frame_still_blocks() {
    std::println("\n--- #5928 AC2/AC5: a deferred frame stands the collector down ---");
    CompilerService cs;
    auto& ev = cs.evaluator();
    std::vector<EvalValue> head = make_live_spine(ev, 200'000);
    const Evaluator::TwVecPin pin(head);
    aura_gc_clear_pending_reclaim();

    ScopedFrame deferred; // default: (eval ...) / batched aura_ext
    CHECK(aura::compiler::codec_inflight_roots::collection_blocked(),
          "5928: a deferred frame blocks the collector");
    const auto before = ev.inc_gc_slices_total();
    const bool ran = ev.reclaim_tw_unreachable_now();
    CHECK(!ran, "5928: the full reclaim stands down under a deferred frame");
    CHECK(ev.inc_gc_slices_total() == before, "5928: no slice runs under a deferred frame");
    CHECK(aura_gc_pending_reclaim(),
          "5928: the stand-down leaves the #5729 request for the next walker");
    aura_gc_clear_pending_reclaim();
}

void ac5928_consumed_pressure_survives_standdown() {
    std::println("\n--- #5928 AC3: a consumed pressure sample is re-armed ---");
    (void)::setenv("AURA_GC_SLICE_US", "200", 1);
    CompilerService cs;
    auto& ev = cs.evaluator();
    std::vector<EvalValue> head = make_live_spine(ev, 1'000'000);
    const Evaluator::TwVecPin pin(head);
    aura_gc_clear_pending_reclaim();

    ev.maybe_reclaim_tw_unreachable();
    CHECK(ev.inc_gc_active_probe(), "5928: cycle open before the pressure sample");

    ScopedFrame deferred;
    ev.arm_gc_budget_pressure_for_test();
    ev.maybe_reclaim_tw_unreachable();
    CHECK(ev.gc_budget_pressure_pending(),
          "5928: the pressure sample survives the deferred stand-down");
    aura_gc_clear_pending_reclaim();
}

void ac5928_growable_hash_protection() {
    std::println("\n--- #5928 AC4: hash-slot protection is not bounded by 1 << 20 ---");
    using namespace aura::compiler::codec_inflight_roots;
    constexpr std::uint64_t kHigh = (std::uint64_t{1} << 20U) + 12345U;
    {
        ScopedFrame frame(FrameRooting::Registered);
        push_hash_slot(frame.id(), kHigh);
        publish_frame(frame.id());
    }
    CHECK(is_hash_slot_protected(kHigh), "5928: a slot above the old table bound is protected");
    CHECK(!is_hash_slot_protected(kHigh + 1), "5928: an unnamed high slot is not protected");

    // The next publish replaces the whole set: the previous payload stops
    // being protected only now.
    {
        ScopedFrame frame(FrameRooting::Registered);
        push_hash_slot(frame.id(), 7);
        publish_frame(frame.id());
    }
    CHECK(is_hash_slot_protected(7), "5928: the new payload's slot is protected");
    CHECK(!is_hash_slot_protected(kHigh),
          "5928: the previous payload's high slot is released by the swap");
}

// A dead string slot that is resurrected by content interning (string-append)
// during an active incremental cycle must get the same new-cycle protection a
// freshly minted string gets from mint_serial. No root publication exists yet
// for a transient C++ result; without inc_gc_note_string_mint, the in-flight
// sweep clears the reused slot to "" and the live result is corrupted.
void ac_content_intern_resurrects_dead_slot_marks_seen() {
    std::println("\n--- content-intern resurrection marks the dead slot seen ---");
    (void)::setenv("AURA_GC_SLICE_US", "200", 1);
    CompilerService cs;
    auto& ev = cs.evaluator();
    std::vector<EvalValue> head = make_live_spine(ev, 1'000'000);
    const Evaluator::TwVecPin pin(head);
    // Start from a clean phase; the dead string below is allocated AFTER any
    // prior cycle so the next cycle snapshot observes it unreachable.
    ev.inc_gc_abort();
    const std::string want = "gc-intern-resurrect-dead-slot-abcdefghijklmnopqrstuvwxyz";
    (void)ev.push_string_heap(want); // intentionally not rooted

    for (int i = 0; i < 20000 && ev.inc_gc_phase_probe() != 4; ++i)
        (void)ev.reclaim_tw_step_incremental();
    CHECK(ev.inc_gc_phase_probe() == 4, "content intern: cycle reached Sweeping");

    auto pfn = ev.primitives().lookup("string-append");
    CHECK(pfn.has_value(), "content intern: string-append primitive is registered");
    if (pfn) {
        const std::string p1 = want.substr(0, want.size() / 2);
        const std::string p2 = want.substr(want.size() / 2);
        std::vector<EvalValue> args{
            make_string(static_cast<std::uint64_t>(ev.push_string_heap(p1))),
            make_string(static_cast<std::uint64_t>(ev.push_string_heap(p2)))};
        const EvalValue out = (*pfn)(args);
        CHECK(is_string(out), "content intern: string-append returned a string");
        const auto out_idx = as_string_idx(out);
        CHECK(ev.string_at(out_idx) == want, "content intern: hit content matches");
        // Keep `out` as a transient C++ local (not TwVecPin/top_env), models a
        // value between mint/intern and its caller's publication point.
        for (int i = 0; i < 20000 && ev.inc_gc_active_probe(); ++i)
            (void)ev.reclaim_tw_step_incremental();
        CHECK(!ev.inc_gc_active_probe(), "content intern: cycle completed");
        CHECK(ev.string_at(out_idx) == want,
              "content intern: resurrected string must survive the sweep");
    }
}

// ── Issue #6004: channel pure-string recv mint/publish root window ──
void ac6004_channel_pure_string_creation_guard() {
    std::println("\n--- #6004: channel recv pure-string mint is guarded through publish ---");
    const auto msg =
        aura::test::aura_read_repo_file("src/compiler/evaluator_primitives_messaging.cpp");
    CHECK(!msg.empty(), "6004: messaging source readable");
    const auto at = msg.find("codec.channel_recv_value_4763 = ");
    CHECK(at != std::string::npos, "6004: channel_recv_value_4763 present");
    if (at != std::string::npos) {
        const auto win = msg.substr(at, 1400);
        const auto guard = win.find("codec_inflight_roots::CreationGuard guard;");
        const auto mint = win.find("channel_message_to_value");
        const auto publish = win.find("codec_inflight_roots::publish_result");
        CHECK(guard != std::string::npos && mint != std::string::npos &&
                  publish != std::string::npos && guard < mint && mint < publish,
              "6004: CreationGuard covers mint -> publish_result for pure strings");
    }
}

// ── Issue #6005: aura_ext root scope covers the first mint and fiber flush ──
void ac6005_ext_root_scope_contract() {
    std::println("\n--- #6005: aura_ext ScopedFrame opened before first mint ---");
    const auto ffi = aura::test::aura_read_repo_file("src/compiler/ffi_primitives_impl.cpp");
    CHECK(!ffi.empty(), "6005: ffi source readable");
    const auto ctor = ffi.find("class ExtCallRootScope");
    CHECK(ctor != std::string::npos, "6005: ExtCallRootScope present");
    if (ctor != std::string::npos) {
        const auto win = aura::test::aura_source_block_after(ffi, ctor);
        const auto set = win.find("set_current_ext_roots(&roots_)");
        CHECK(set != std::string::npos, "6005: ExtCallRootScope publishes its roots slot");
        CHECK(win.find("ext_flush_roots(roots_)") != std::string::npos,
              "6005: destructor flushes pending roots before frame close");
    }
    // Perf-gate follow-up: the deferred ScopedFrame is opened lazily on
    // the first host mint (allocation-free ext calls skip the registry
    // lock), but must still open before make_string publishes the value.
    const auto ensure = ffi.find("void ext_ensure_roots_frame()");
    CHECK(ensure != std::string::npos && ffi.find("roots->frame.emplace(") != std::string::npos,
          "6005: deferred ScopedFrame helper opens on first host mint");
    const auto make_str = ffi.find("aura_ext_host_make_string(");
    if (make_str != std::string::npos) {
        const auto win = aura::test::aura_source_block_after(ffi, make_str);
        const auto ensure_pos = win.find("ext_ensure_roots_frame()");
        const auto mint_pos = win.find("ext_host_strings()->mint");
        CHECK(ensure_pos != std::string::npos && mint_pos != std::string::npos &&
                  ensure_pos < mint_pos,
              "6005: make_string opens the Deferred frame before minting");
    }
    CHECK(ffi.find("if (auto* roots = t_ext_roots") == std::string::npos,
          "6005: fiber-mode flush no longer reads t_ext_roots directly");
    CHECK(ffi.find("if (auto* roots = current_ext_roots(); roots != nullptr)") != std::string::npos,
          "6005: container mint flushes via current_ext_roots()");
}

// ── Issue #6006: bulk string mints register roots regardless of stamps ──
void ac6006_bulk_string_registration_contract() {
    std::println("\n--- #6006: bulk string mint registration contract ---");
    const auto ctor = aura::test::aura_read_repo_file("src/compiler/evaluator_ctor.cpp");
    const auto heap = aura::test::aura_read_repo_file("src/compiler/locked_string_heap.hh");
    CHECK(!ctor.empty() && !heap.empty(), "6006: sources readable");
    CHECK(ctor.find("note_inrange_string_mint(static_cast<std::size_t>(sid));") !=
              std::string::npos,
          "6006: ext make_string registers the minted string unconditionally");
    CHECK(ctor.find("note_inrange_string_mints(sids);") != std::string::npos &&
              ctor.find("if (stamps)") == std::string::npos,
          "6006: make_rows_typed registers every bulk id, not only stamped ones");
    CHECK(heap.find("stamp_mint_serial_locked") != std::string::npos,
          "6006: mint_views_bulk updates mint_serial for reuse and append");
}

// ── Issue #6007: CSV pair reuse during an active incremental sweep ──
void ac6007_csv_pair_reuse_active_sweep() {
    std::println("\n--- #6007: csv pair reuse marks the slot seen mid-sweep ---");
    (void)::setenv("AURA_GC_SLICE_US", "200", 1);
    CompilerService cs;
    auto& ev = cs.evaluator();
    std::vector<EvalValue> head = make_live_spine(ev, 1'000'000);
    const Evaluator::TwVecPin pin(head);
    ev.inc_gc_abort();
    aura_gc_clear_pending_reclaim();

    // Pair allocated in a request arena: arena-owned at the mark snapshot
    // (pair_free_at_mark=0, seen_pair=0), then released to the pair reuse
    // freelist during Sweeping.
    auto* frame = ev.enter_request_arena();
    const auto pid = ev.mint_pair(make_int(111), make_int(222), false);
    CHECK(pid < ev.pairs_size(), "6007: arena pair allocated");

    for (int i = 0; i < 20000 && ev.inc_gc_phase_probe() != 4; ++i)
        (void)ev.reclaim_tw_step_incremental();
    CHECK(ev.inc_gc_phase_probe() == 4, "6007: incremental cycle reached Sweeping");

    (void)ev.exit_request_arena(frame, make_void());
    const EvalValue csv = ev.mint_csv_table("a,b\nc,d");
    CHECK(is_pair(csv), "6007: csv-parse returned a table");

    for (int i = 0; i < 20000 && ev.inc_gc_active_probe(); ++i)
        (void)ev.reclaim_tw_step_incremental();
    CHECK(!ev.inc_gc_active_probe(), "6007: sweep completed");

    const aura::compiler::StringPoolView heap(ev.string_heap());
    const std::string rendered = aura::compiler::format_value(csv, heap, ev.pairs());
    CHECK(rendered == R"((("a" "b") ("c" "d")))",
          "6007: CSV rows survive the sweep without pair reset: " + rendered);
}

// ── Issue #6008: process-global hash registry locking across Evaluators ──
void ac6008_two_evaluators_concurrent_hash() {
    std::println("\n--- #6008: two Evaluators concurrent hash registry access ---");
    const auto hdr = aura::test::aura_read_repo_file("src/compiler/runtime_shared.h");
    const auto ssot = aura::test::aura_read_repo_file("src/compiler/runtime_ssot.cpp");
    const auto ixx = aura::test::aura_read_repo_file("src/compiler/evaluator.ixx");
    CHECK(hdr.find("AuraHashRegistryMutex") != std::string::npos &&
              hdr.find("aura_hash_registry_mutex") != std::string::npos,
          "6008: process-global hash registry mutex declared");
    CHECK(ssot.find("std::recursive_mutex& aura_hash_registry_mutex() noexcept") !=
              std::string::npos,
          "6008: single process-global hash registry mutex defined in SSOT");
    CHECK(ixx.find("mutable AuraHashRegistryMutex hash_tables_mtx_;") != std::string::npos &&
              ixx.find("return aura_hash_registry_mutex();") != std::string::npos,
          "6008: Evaluator hash mutex backs onto the process-global instance");

    CompilerService a;
    CompilerService b;
    std::atomic<int> bad{0};
    auto worker = [&bad](CompilerService& cs, int seed) {
        for (int i = 0; i < 400; ++i) {
            const int k = seed + i;
            const int x = seed + 2 * i;
            const auto r =
                cs.eval(std::format("(let ((h (hash \"k\" {}))) (hash-set! h \"x\" {}) "
                                    "(+ (* 1000 (hash-ref h \"k\" -1)) (hash-ref h \"x\" -1)))",
                                    k, x));
            const long long want = 1000LL * k + x;
            if (!r || !is_int(*r) || aura::compiler::types::as_int(*r) != want)
                bad.fetch_add(1, std::memory_order_relaxed);
        }
    };
    std::thread ta([&]() { worker(a, 100000); });
    std::thread tb([&]() { worker(b, 900000); });
    ta.join();
    tb.join();
    CHECK(bad.load() == 0, "6008: concurrent Evaluator hash operations stay isolated");
}

// ── Issues #6009-#6015 regression contracts ──
void ac6009_to_6015_contracts() {
    std::println("\n--- #6009-#6015: concurrency, reclaim, barrier and test contracts ---");
    const auto service = aura::test::aura_read_repo_file("src/compiler/service.ixx");
    CHECK(service.find("static thread_local JitToEvalCache6009 state;") != std::string::npos &&
              service.find("state.g_jit_idx_to_eval_idx.clear();") != std::string::npos &&
              service.find("inline std::unordered_map<std::uint64_t, std::size_t> "
                           "g_jit_idx_to_eval_idx;") == std::string::npos,
          "6009: JIT-to-eval string cache is per-thread, bounded and keyed by Evaluator");

    const auto ffi = aura::test::aura_read_repo_file("src/compiler/ffi_primitives_impl.cpp");
    const auto eval_flat = aura::test::aura_read_repo_file("src/compiler/evaluator_eval_flat.cpp");
    const auto ctor = aura::test::aura_read_repo_file("src/compiler/evaluator_ctor.cpp");
    const auto jit_rt = aura::test::aura_read_repo_file("src/compiler/aura_jit_runtime.cpp");
    CHECK(ffi.find("thread_local void* t_ext_host_head = nullptr;") != std::string::npos &&
              ffi.find("AuraExtHostFrame") != std::string::npos &&
              ffi.find("aura_ext_current_host_slot") != std::string::npos &&
              ffi.find("ext_host_resolve_binding()") != std::string::npos &&
              eval_flat.find("EvaluatorExtHostScope6010") != std::string::npos &&
              ctor.find("aura_ext_unregister_host(&string_heap_)") != std::string::npos &&
              jit_rt.find("aura_jit_get_ffi_fast_owner") != std::string::npos,
          "6010: ext host binding is per-fiber/per-Evaluator and unregistered on teardown");

    const auto fiber = aura::test::aura_read_repo_file("src/serve/fiber.cpp");
    const auto hard_fail = fiber.find("if (!check_and_enforce_resume_invariants()) {");
    CHECK(hard_fail != std::string::npos, "6011: Fiber::resume hard-fail branch is present");
    if (hard_fail != std::string::npos) {
        const auto window = fiber.substr(hard_fail, 600);
        const auto release_pos = window.find("aura_fiber_release_tenant_scope_after_yield();");
        const auto restore_pos = window.find("g_fiber_setter_(prev_fiber_void);");
        CHECK(release_pos != std::string::npos && restore_pos != std::string::npos &&
                  release_pos < restore_pos,
              "6011: resume hard-fail releases tenant/quota before restoring TLS");
    }

    const auto messaging =
        aura::test::aura_read_repo_file("src/compiler/evaluator_primitives_messaging.cpp");
    const auto spawn_pos = messaging.find("fid = aura::messaging::g_fiber_spawn(run_body);");
    const auto fail_check = spawn_pos == std::string::npos
                                ? std::string::npos
                                : messaging.find("if (fid <= 0)", spawn_pos);
    CHECK(spawn_pos != std::string::npos && fail_check != std::string::npos &&
              fail_check - spawn_pos < 200,
          "6012: scheduler g_fiber_spawn <= 0 enters spawn_failed without thread fallback");

    const auto gc = aura::test::aura_read_repo_file("src/compiler/evaluator_gc.cpp") +
                    aura::test::aura_read_repo_file("src/compiler/gc_marker.hh");
    const auto fiber_mut =
        aura::test::aura_read_repo_file("src/compiler/evaluator_fiber_mutation.cpp");
    CHECK(jit_rt.find("aura_jit_string_pool_release_unmarked_range") != std::string::npos &&
              jit_rt.find("aura_jit_string_gc_poll") != std::string::npos &&
              gc.find("file_reclaim_mark_jit_child") != std::string::npos &&
              gc.find("seen_jit_string") != std::string::npos &&
              fiber_mut.find("aura_jit_string_gc_poll()") != std::string::npos,
          "6013: JIT string pool is marked/swept and polled at JIT jump safepoints");

    const auto barrier_pos =
        eval_flat.find("auto write_binding_slot = [&](types::EvalValue& slot)");
    CHECK(barrier_pos != std::string::npos, "6014: env set! write_binding_slot helper present");
    if (barrier_pos != std::string::npos) {
        const auto window = eval_flat.substr(barrier_pos, 700);
        CHECK(window.find("gc_satb_write_slow(slot)") != std::string::npos &&
                  window.find("inc_gc_satb_push(*val)") != std::string::npos &&
                  window.find("slot = *val;") != std::string::npos,
              "6014: non-cell env writes SATB-shade old and shade new");
    }

    const auto byte_test =
        aura::test::aura_read_repo_file("tests/compiler/test_gc_byte_paced_slices.cpp");
    CHECK(byte_test.find("ScopedGcSliceBudget slice_budget(\"200\")") != std::string::npos &&
              byte_test.find("aura::config::reload();") != std::string::npos,
          "6015: byte-paced test reloads config after setenv and restores on scope exit");
}

// ── Issue #6018: idle scheduler GC slices, root chunking, prune throttle ──
void ac6018_scheduler_gc_contracts() {
    std::println("\n--- #6018: scheduler idle GC/root chunk/prune throttle ---");
    const auto worker = aura::test::aura_read_repo_file("src/serve/worker.cpp");
    const auto eval_flat = aura::test::aura_read_repo_file("src/compiler/evaluator_eval_flat.cpp");
    const auto gc = aura::test::aura_read_repo_file("src/compiler/evaluator_gc.cpp");
    CHECK(!worker.empty() && !eval_flat.empty() && !gc.empty(), "6018: sources readable");
    CHECK(worker.find("gc_idle_it") == std::string::npos &&
              worker.find("call_scheduler_gc_step(/*mode=*/1") == std::string::npos,
          "6018: idle scheduler workers no longer run fixed 4x1ms GC slices");
    CHECK(eval_flat.find("kIncRootScanChunk = 64") != std::string::npos,
          "6018: parked-fiber root scan chunk is bounded to 64 segments");
    CHECK(eval_flat.find("should_prune_closure_stamps_6018_eval_flat()") != std::string::npos &&
              gc.find("should_prune_closure_stamps_6018_gc()") != std::string::npos &&
              gc.find("now - prev < 1'000'000") != std::string::npos,
          "6018: closure-stamp backstop prune is throttled");
}

// ── Issue #6020: repeated require/export seal short-circuit ──
void ac6020_startup_seal_contracts() {
    std::println("\n--- #6020: module seal skip on already-sealed values ---");
    const auto security = aura::test::aura_read_repo_file("src/compiler/evaluator_security.cpp");
    const auto module =
        aura::test::aura_read_repo_file("src/compiler/evaluator_primitives_module.cpp");
    CHECK(!security.empty() && !module.empty(), "6020: sources readable");
    CHECK(module.find("seal_workspace_values(published)") == std::string::npos,
          "6020: export injection does not re-walk already-sealed module env");
    CHECK(security.find("if (work.empty())") != std::string::npos &&
              security.find("aura_hash_is_workspace_reachable(hidx) != 0") != std::string::npos,
          "6020: seal_workspace_values short-circuits already-sealed roots and hashes");
}

// ── Issue #6022: webhook literal route cache ──
void ac6022_webhook_route_cache_contract() {
    std::println("\n--- #6022: webhook route cache ---");
    const auto webhook = aura::test::aura_read_repo_file("lib/std/webhook.aura");
    CHECK(!webhook.empty(), "6022: webhook source readable");
    CHECK(webhook.find("\"route-cache\" (hash)") != std::string::npos &&
              webhook.find("(if cached") != std::string::npos &&
              webhook.find("(hash-ref route \"nparams\" 0)") != std::string::npos,
          "6022: wh-dispatch caches literal/no-param route selection");
}

// ── Issue #6001 follow-up: vector heap reads hold alloc_storage_lock_ ──
void ac6001_vector_heap_read_under_alloc_lock() {
    std::println("\n--- #6001 follow-up: vector heap reads hold alloc_storage_lock_ ---");
    CompilerService cs;
    auto& ev = cs.evaluator();
    auto vlen = ev.top_env().lookup_primitive("vector-length");
    auto vref = ev.top_env().lookup_primitive("vector-ref");
    CHECK(vlen.has_value() && vref.has_value(), "6001: vector primitives registered");
    auto vec_res = cs.eval("(vector 10 20 30)");
    CHECK(vec_res.has_value(), "6001: vector evaluation succeeds");
    if (!vlen || !vref || !vec_res)
        return;
    const EvalValue vec = *vec_res;
    auto check_blocks = [&](const auto& prim, std::span<const EvalValue> args,
                            const std::string& label) -> EvalValue {
        std::atomic<bool> started{false};
        std::atomic<bool> done{false};
        EvalValue out{};
        {
            std::unique_lock<std::recursive_mutex> hold(ev.alloc_storage_lock_);
            std::thread worker([&] {
                started.store(true, std::memory_order_release);
                out = prim(args);
                done.store(true, std::memory_order_release);
            });
            while (!started.load(std::memory_order_acquire))
                std::this_thread::yield();
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
            while (!done.load(std::memory_order_acquire) &&
                   std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            CHECK(!done.load(std::memory_order_acquire),
                  "6001: " + label + " blocks while alloc_storage_lock_ is held");
            hold.unlock();
            worker.join();
        }
        CHECK(done.load(std::memory_order_acquire), "6001: " + label + " completes after unlock");
        return out;
    };
    const EvalValue len_args[1] = {vec};
    const EvalValue len = check_blocks(*vlen, len_args, "vector-length");
    CHECK(is_int(len) && as_int(len) == 3, "6001: vector-length returns 3 after unlock");
    const EvalValue idx = make_int(1);
    const EvalValue ref_args[2] = {vec, idx};
    const EvalValue elem = check_blocks(*vref, ref_args, "vector-ref");
    CHECK(is_int(elem) && as_int(elem) == 20, "6001: vector-ref returns element 20");
}

// ── Issue #6023: O(1) linear guard when no linear state was ever written ──
void ac6023_linear_guard_fastpath_contract() {
    std::println("\n--- #6023: linear guard fast path ---");
    const auto gc = aura::test::aura_read_repo_file("src/compiler/evaluator_gc.cpp");
    CHECK(!gc.empty(), "6023: evaluator_gc source readable");
    CHECK(gc.find("!mark_all_linear && !linear_rt::state_ever_written()") != std::string::npos &&
              gc.find("if (linear_rt::state_ever_written())") != std::string::npos,
          "6023: linear boundary/audit skip scans when no linear state ever existed");
}

} // namespace

int run_test_gc_codec_inflight() {
    std::println("=== Issue #5928: codec in-flight frames and GC ===");
    ac5928_registered_frame_does_not_starve();
    ac5928_deferred_frame_still_blocks();
    ac5928_consumed_pressure_survives_standdown();
    ac5928_growable_hash_protection();
    ac_content_intern_resurrects_dead_slot_marks_seen();
    ac6004_channel_pure_string_creation_guard();
    ac6005_ext_root_scope_contract();
    ac6006_bulk_string_registration_contract();
    ac6007_csv_pair_reuse_active_sweep();
    ac6008_two_evaluators_concurrent_hash();
    ac6009_to_6015_contracts();
    ac6018_scheduler_gc_contracts();
    ac6020_startup_seal_contracts();
    ac6022_webhook_route_cache_contract();
    ac6023_linear_guard_fastpath_contract();
    ac6001_vector_heap_read_under_alloc_lock();
    std::println("\n=== Results: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_gc_codec_inflight();
}
#endif
