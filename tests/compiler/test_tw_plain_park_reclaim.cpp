// @category: unit
// @reason: Issue #5274 — a CLI thread-backend body parked in a channel wait
// must not freeze the file-heap sweeps for the lifetime of the wait.
//
// Why this is a C++ test: the body class under test is the fiber:spawn
// FALLBACK (no serve scheduler in this binary), which attaches NO tree-walker
// segment — its live frames sit in the worker thread's PLAIN segment. Before
// this repair both stand-down counts (aura_tw_plain_walkers_other and
// aura_fiber_bodies_running_other) saw that body for its whole lifetime, so a
// body blocked in channel:recv forever froze every destructive sweep: a
// long-lived --serve-async game grew to ~580-850 MB RSS and each outermost
// mutate paid a 0.4-1.5 s linear audit.
//
// The counters are read through their C linkage directly (the test binary
// links the evaluator TUs); the query:tw-plain-parks surface is the same
// number for a live game.
//
//   AC1: while the body is blocked, the park bracket engaged
//        (aura_tw_plain_park_total > 0), the segment is published markable
//        (aura_tw_plain_parked_now >= 1) and BOTH stand-down counts read 0 —
//        the certification, not a blind uncount.
//   AC2: a tree-walker sweep from the MAIN thread then runs while the body is
//        still parked (aura_tw_registry_reclaim_total grows). Pre-fix that
//        counter is frozen: the sweep stands down on the parked body. This is
//        the discriminating check.
//   AC3: the parked body is not corrupted: after those sweeps a message sent
//        on the channel is received intact and fiber:join returns it. A
//        collector that ran without certifying the segment frees the body's
//        env frames / pair cells and the join body reads Void or loops on
//        spliced cells (the #4747 face).
//   AC4: the bracket is transparent when nothing blocks — a pure loop mints
//        no park, so the common path pays nothing.

#include "test_harness.hpp"

#include <chrono>
#include <cstdint>
#include <print>
#include <string>
#include <thread>
#include <time.h>

import std;
import aura.core.ast;
import aura.compiler.evaluator;
import aura.compiler.service;
import aura.compiler.value;

// Issue #5274: certification + sweep counters (evaluator_eval_flat.cpp /
// runtime_ssot.cpp, C linkage like the rest of the walker/GC bridge).
extern "C" std::uint64_t aura_tw_plain_park_total() noexcept;
extern "C" int aura_tw_plain_parked_now() noexcept;
extern "C" std::uint64_t aura_tw_registry_reclaim_total() noexcept;
extern "C" int aura_tw_plain_walkers_other() noexcept;
extern "C" int aura_fiber_bodies_running_other() noexcept;
// Issue #5535: closure-registry entries examined during mark expansion,
// and channel-backlog bytes actually walked.
extern "C" std::uint64_t aura_gc_closure_mark_visits() noexcept;
extern "C" void aura_gc_closure_mark_visits_reset() noexcept;
extern "C" std::uint64_t aura_gc_channel_backlog_bytes() noexcept;
extern "C" void aura_gc_channel_backlog_bytes_reset() noexcept;
// Issue #5789: fiber-busy bit for the pacer cooldown (skips the freelist
// escape, which is the mainalloc shape).
extern "C" void aura_fiber_spawn_starting_begin() noexcept;
extern "C" void aura_fiber_spawn_starting_end() noexcept;

namespace {

// Collector CPU time of this thread in microseconds. Since #5754 the
// incremental slice deadline is measured with CLOCK_THREAD_CPUTIME_ID
// (gc_thread_cpu_us), so a slice is bounded in CPU time, not wall time: on a
// saturated runner the same 8 ms slice spans 20+ ms of wall clock while the
// thread waits for a core. Bound the safepoint in the clock the collector
// enforces.
std::int64_t thread_cpu_us() noexcept {
    timespec ts{};
    ::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return static_cast<std::int64_t>(ts.tv_sec) * 1'000'000LL +
           static_cast<std::int64_t>(ts.tv_nsec) / 1'000LL;
}

using aura::compiler::Closure;
using aura::compiler::CompilerService;
using aura::compiler::Env;
using aura::compiler::EnvId;
using aura::compiler::Evaluator;
using aura::compiler::NULL_ENV_ID;
using aura::compiler::types::as_bool;
using aura::compiler::types::as_closure_id;
using aura::compiler::types::as_int;
using aura::compiler::types::is_bool;
using aura::compiler::types::is_closure;
using aura::compiler::types::is_int;
using aura::compiler::types::make_closure;
using aura::compiler::types::make_int;
using aura::compiler::types::make_string;
using aura::test::g_failed;
using aura::test::g_passed;

constexpr std::int64_t kChurnConses = 400000;
constexpr auto kParkBudget = std::chrono::seconds(10);

static std::int64_t eval_int(CompilerService& cs, const std::string& src, const char* what) {
    auto r = cs.eval(src);
    if (!r || !is_int(*r)) {
        std::println(std::cerr, "  {} did not return an int: {}", what, src);
        ++g_failed;
        return -1;
    }
    return as_int(*r);
}

// The churn is a tree-walked let loop (no define / IR cache), so its
// allocations reach Evaluator::maybe_reclaim_tw_unreachable — the sweep whose
// stand-down decision is under test.
static void churn(CompilerService& cs, std::int64_t n) {
    const auto src = std::string("(let loop ((i 0) (acc (list))) (if (= i ") + std::to_string(n) +
                     ") (length acc) (loop (+ i 1) (cons i acc))))";
    auto r = cs.eval(src);
    CHECK(r && is_int(*r) && as_int(*r) == n, "churn returned the consed count");
}

void ac1_park_and_reclaim() {
    std::println("── AC1/AC2: a blocked body certifies its plain segment ──");
    CompilerService cs;

    CHECK(cs.eval("(define t5274-ch (channel:create 1))").has_value(), "AC1: channel created");
    CHECK(cs.eval("(define t5274-worker (lambda () (channel:recv t5274-ch)))").has_value(),
          "AC1: worker closure defined");
    const auto fid = eval_int(cs, "(fiber:spawn t5274-worker)", "fiber:spawn");
    CHECK(fid > 0, "AC1: body spawned on the thread backend");

    // The body reaches channel:recv (and its host wait) within microseconds;
    // poll for the published park rather than sleeping a fixed span.
    std::int64_t parked_now = 0;
    int walkers_other = -1;
    int bodies_other = -1;
    const auto deadline = std::chrono::steady_clock::now() + kParkBudget;
    while (std::chrono::steady_clock::now() < deadline) {
        parked_now = aura_tw_plain_parked_now();
        walkers_other = aura_tw_plain_walkers_other();
        bodies_other = aura_fiber_bodies_running_other();
        if (parked_now >= 1 && walkers_other == 0 && bodies_other == 0)
            break;
        ::aura::test::pause_for(std::chrono::milliseconds(2));
    }
    CHECK(aura_tw_plain_park_total() > 0, "AC1: the park bracket engaged");
    CHECK(parked_now >= 1, "AC1: the blocked body's plain segment is markable");
    CHECK(walkers_other == 0, "AC1: no uncertified plain walker remains");
    CHECK(bodies_other == 0, "AC1: no uncertified body remains");

    // AC2: the sweep runs while the body is still parked.
    const auto before = aura_tw_registry_reclaim_total();
    churn(cs, kChurnConses);
    const auto after = aura_tw_registry_reclaim_total();
    CHECK(after > before, "AC2: a sweep ran with the body parked (reclaim count grew)");
    CHECK(aura_tw_plain_parked_now() >= 1, "AC2: the body stayed parked across the sweep");

    // AC3: the parked body's frames survived those sweeps.
    CHECK(cs.eval("(channel:send t5274-ch 424242)").has_value(), "AC3: message sent");
    const auto joined = eval_int(cs, "(fiber:join " + std::to_string(fid) + ")", "fiber:join");
    CHECK(joined == 424242, "AC3: the parked body resumed and returned the message intact");
}

// Issue #5535: a depth-100 closure chain must expand in O(live closures),
// not once per layer across the whole registry (including dead closures).
static void ac_closure_chain_visits() {
    std::println("── #5535 AC1: depth-100 closure chain mark visits ──");
    aura::ast::StringPool pool;
    Evaluator ev;

    constexpr int kDead = 2000;
    constexpr int kDepth = 100;
    std::vector<std::uint64_t> dead;
    dead.reserve(static_cast<std::size_t>(kDead));
    for (int i = 0; i < kDead; ++i) {
        Closure c;
        c.pool = &pool;
        dead.push_back(static_cast<std::uint64_t>(ev.register_active_closure(std::move(c))));
    }

    Closure inner;
    inner.pool = &pool;
    inner.env_id = NULL_ENV_ID;
    std::uint64_t cid = static_cast<std::uint64_t>(ev.register_active_closure(std::move(inner)));
    for (int i = 1; i < kDepth; ++i) {
        Env frame;
        frame.set_pool(&pool);
        frame.bind_symid(pool.intern("n"), make_closure(cid));
        const EnvId eid = ev.alloc_env_frame_from_env(frame, NULL_ENV_ID);
        CHECK(eid != NULL_ENV_ID, "5535: capture frame allocated");
        Closure c;
        c.pool = &pool;
        c.env_id = eid;
        cid = static_cast<std::uint64_t>(ev.register_active_closure(std::move(c)));
    }

    const auto rooted = make_closure(cid);
    const aura::compiler::types::EvalValue held[] = {rooted};
    aura_gc_closure_mark_visits_reset();
    const bool swept = ev.reclaim_tw_unreachable({}, held);
    const auto visits = aura_gc_closure_mark_visits();
    std::println("5535 closure visits={} depth={} dead={}", visits, kDepth, kDead);
    CHECK(swept, "5535: the tree-walker reclaim ran");

    auto cur = ev.find_active_closure(cid);
    CHECK(cur.has_value(), "5535: the rooted closure survived the sweep");
    for (int i = 0; i < kDepth - 1; ++i) {
        CHECK(cur.has_value(), "5535: chain closure survived");
        if (!cur)
            break;
        CHECK(cur->env_id != NULL_ENV_ID, "5535: chain frame kept");
        if (cur->env_id == NULL_ENV_ID)
            break;
        const auto& fr = ev.env_frame_for_test(cur->env_id);
        CHECK(!fr.bindings_symid_.empty(), "5535: captured binding kept");
        if (fr.bindings_symid_.empty())
            break;
        const auto next = fr.bindings_symid_[0].second;
        CHECK(is_closure(next), "5535: captured value is the next closure");
        if (!is_closure(next))
            break;
        cur = ev.find_active_closure(as_closure_id(next));
    }
    int dead_left = 0;
    for (const auto id : dead) {
        if (ev.find_active_closure(id).has_value())
            ++dead_left;
    }
    std::println("5535 dead closures still registered={}", dead_left);
    CHECK(dead_left == 0, "5535: unreachable closures were swept");
    // One full registry scan is already ~dead+depth. The old per-layer walk
    // is about depth times that. O(live) stays under a small multiple of the
    // chain; both of those shapes miss this bound.
    CHECK(visits <= static_cast<std::uint64_t>(kDepth) * 8u + 64u,
          "5535 AC1: one mark's closure visits are O(live)");
}

// A channel id that lives only inside another channel's kind-2 backlog must
// survive a second collection. An unrooted channel with an empty queue must
// not.
static void ac_nested_channel_survives() {
    std::println("── #5535: a channel reachable only from a backlog survives ──");
    CompilerService cs;
    auto& ev = cs.evaluator();
    CHECK(cs.eval("(define a5535 (channel:create 2))").has_value(), "5535: channel a created");
    auto b = cs.eval("(channel:create 4)");
    CHECK(b && is_int(*b), "5535: channel b id");
    ev.top_env().bind("b5535", *b);
    auto sent = cs.eval("(channel:send a5535 (list b5535))");
    CHECK(sent && is_bool(*sent) && as_bool(*sent), "5535: nested channel queued as a datum");
    CHECK(ev.top_env().unbind_local("b5535"), "5535: b dropped from the env");
    // Overwrite the eval result slot so b is not rooted as the last value.
    CHECK(cs.eval("(define dummy5535 0)").has_value(), "5535: last result overwritten");
    CHECK(ev.reclaim_tw_unreachable({}, {}), "5535: first sweep sees the backlog");
    CHECK(ev.reclaim_tw_unreachable({}, {}), "5535: second sweep still sees the backlog");
    ev.top_env().bind("b5535", *b);
    auto again = cs.eval("(channel:send b5535 7)");
    CHECK(again && is_bool(*again) && as_bool(*again), "5535: nested channel still accepts a send");
    auto got = cs.eval("(channel:try-recv b5535)");
    CHECK(got && is_int(*got) && as_int(*got) == 7, "5535: nested channel delivered the payload");

    CompilerService cs2;
    auto& ev2 = cs2.evaluator();
    auto c = cs2.eval("(channel:create 2)");
    CHECK(c && is_int(*c), "5535: unrooted control channel");
    ev2.top_env().bind("c5535", *c);
    CHECK(ev2.top_env().unbind_local("c5535"), "5535: control dropped from the env");
    CHECK(cs2.eval("(define dummy5535 0)").has_value(), "5535: control last result overwritten");
    CHECK(ev2.reclaim_tw_unreachable({}, {}), "5535: control sweep");
    ev2.top_env().bind("c5535", *c);
    auto dead = cs2.eval("(channel:send c5535 1)");
    CHECK(dead && is_bool(*dead) && !as_bool(*dead), "5535: an unrooted empty channel is released");
}

static std::int64_t median_i64(std::vector<std::int64_t> v) {
    if (v.empty())
        return 0;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

// Kind-2 payload: a list wrapping one string. channel:send byte-scans that
// datum on every mark. The timed window is the mark AFTER a warmup sweep.
static void time_kind2_backlog(const char* tag, std::size_t nbytes, std::int64_t& us_out,
                               std::uint64_t& bytes_out, std::uint64_t& warm_bytes_out) {
    CompilerService cs;
    auto& ev = cs.evaluator();
    CHECK(cs.eval("(define ch5535 (channel:create 2))").has_value(), "5535: backlog channel");
    const auto idx = ev.string_heap_mut().mint(std::string(nbytes, 'A'));
    ev.top_env().bind("payload5535", make_string(idx));
    auto sent = cs.eval("(channel:send ch5535 (list payload5535))");
    CHECK(sent && is_bool(*sent) && as_bool(*sent), "5535: kind-2 backlog queued");

    aura_gc_channel_backlog_bytes_reset();
    CHECK(ev.reclaim_tw_unreachable({}, {}), "5535: warmup sweep");
    warm_bytes_out = aura_gc_channel_backlog_bytes();

    constexpr int kMarks = 5;
    std::vector<std::int64_t> samples;
    samples.reserve(kMarks);
    std::uint64_t bytes = 0;
    for (int i = 0; i < kMarks; ++i) {
        aura_gc_channel_backlog_bytes_reset();
        const auto t0 = std::chrono::steady_clock::now();
        const bool ran = ev.reclaim_tw_unreachable({}, {});
        const auto t1 = std::chrono::steady_clock::now();
        CHECK(ran, "5535: timed sweep ran");
        samples.push_back(std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count());
        bytes += aura_gc_channel_backlog_bytes();
    }
    us_out = median_i64(std::move(samples));
    bytes_out = bytes;
    std::println("5535 {} nbytes={} warm_bytes={} median_us={} scanned_bytes_x{}={}", tag, nbytes,
                 warm_bytes_out, us_out, kMarks, bytes_out);
}

static void ac_channel_backlog_mark() {
    std::println("── #5535 AC3: 10MB channel backlog mark ──");
    constexpr std::size_t kBig = 10u * 1024u * 1024u;
    constexpr std::size_t kSmall = 1024u;
    std::int64_t big_us = 0;
    std::int64_t small_us = 0;
    std::uint64_t big_bytes = 0;
    std::uint64_t small_bytes = 0;
    std::uint64_t big_warm = 0;
    std::uint64_t small_warm = 0;
    time_kind2_backlog("small", kSmall, small_us, small_bytes, small_warm);
    time_kind2_backlog("big", kBig, big_us, big_bytes, big_warm);
    // Subsequent marks must not walk the datum again. The first scan (warmup)
    // still does. A 10MB queue must not cost more than a 1KB queue plus the
    // fixed sweep, once that replay is in place.
    CHECK(big_bytes == 0, "5535 AC3: second mark does not rescan the 10MB datum");
    CHECK(small_bytes == 0, "5535 AC3: second mark does not rescan the 1KB datum");
    CHECK(big_us < small_us * 3 + 2000,
          "5535 AC3: 10MB second-mark time does not grow with the backlog");
}

// Issue #5789: a pacer cooldown used to store trigger = allocs+128 on every
// snooze. The hard-pressure cap is max(32768, trigger*4), so the cap followed
// the mutator and a busy fiber (freelist check skipped) did not collect until
// the time cooldown ended. One slow cycle then left a 2–3× RSS high-water.
// The cap is frozen from the pre-snooze trigger; stepping the window in
// 128-alloc increments must not walk the trigger past it.
void ac5789_cooldown_snooze_keeps_hard_cap() {
    std::println("── #5789: cooldown snooze keeps the hard-pressure cap ──");
    CompilerService cs;
    auto& ev = cs.evaluator();
    constexpr std::uint32_t kStart = 4096;
    // max(kReclaimTriggerCeiling, kStart * 4) == 32768.
    constexpr std::uint32_t kCap = 32768;
    struct SpawnStarting {
        SpawnStarting() noexcept { aura_fiber_spawn_starting_begin(); }
        ~SpawnStarting() noexcept { aura_fiber_spawn_starting_end(); }
        SpawnStarting(const SpawnStarting&) = delete;
        SpawnStarting& operator=(const SpawnStarting&) = delete;
    } busy;
    ev.arm_tw_pacer_cooldown_for_test(kStart, 60ull * 1000ull * 1000ull);
    std::uint32_t peak = ev.file_heap_allocs_trigger_for_test();
    for (int step = 0; step < 400; ++step) {
        for (int n = 0; n < 128; ++n)
            (void)ev.mint_pair(make_int(n), make_int(0), false);
        ev.maybe_reclaim_tw_unreachable();
        const auto trig = ev.file_heap_allocs_trigger_for_test();
        if (trig > peak)
            peak = trig;
    }
    std::println("5789 peak trigger {} (start {}, cap {})", peak, kStart, kCap);
    CHECK(peak > kStart, "5789: the cooldown snooze advanced the trigger");
    CHECK(peak <= kCap, "5789: the cooldown snooze stayed within the hard-pressure cap (peak " +
                            std::to_string(peak) + ")");
}

// Issue #5917: the empty-freelist escape used to finish the WHOLE open
// incremental cycle in this one safepoint (up to 256 slices x 1.5 ms =
// 384 ms), which is the "next pump after a big spec install" spike. One
// call now takes one bounded slice; the cycle stays open for the next
// safepoint, where the assist stride schedules the following slice.
void ac5917_empty_freelist_is_one_slice() {
    std::println("── #5917: empty freelist takes one slice, not a whole cycle ──");
    CompilerService cs;
    auto& ev = cs.evaluator();
    // A live spine large enough that one 1.5 ms slice cannot finish the mark.
    std::vector<aura::compiler::types::EvalValue> head{aura::compiler::types::make_void()};
    const Evaluator::TwVecPin pin(head);
    constexpr int kLive = 500'000;
    for (int i = 0; i < kLive; ++i) {
        const auto id = ev.mint_pair(aura::compiler::types::make_int(i), head[0], false);
        head[0] = aura::compiler::types::make_pair(id);
    }
    const auto pairs_before = ev.pairs_size();
    // Prime the cooldown path: the alloc window is due, the next mark is far
    // in the future, and minting above left the pair freelist empty, so the
    // pre-#5917 escape ran the cycle to completion right here.
    ev.arm_tw_pacer_cooldown_for_test(4096, 60ull * 1000ull * 1000ull);
    const auto t0 = std::chrono::steady_clock::now();
    const auto cpu0 = thread_cpu_us();
    ev.maybe_reclaim_tw_unreachable();
    const auto elapsed_us = thread_cpu_us() - cpu0;
    const auto wall_us =
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
            .count();
    const bool still_open = ev.inc_gc_active_probe();
    std::println("5917 pairs={} elapsed_us={} (thread CPU) wall_us={} cycle_open={}", pairs_before,
                 elapsed_us, wall_us, still_open ? 1 : 0);
    // Issue #5923: a small live set can finish inside one 8 ms slice; the
    // contract this test owns is the bounded slice, not a forced open cycle.
    CHECK(elapsed_us < 20000, "5917: one safepoint stays a bounded slice");
    // Finish the cycle so later members start idle; the spine is pinned for
    // the whole frame, so this is a normal cycle, not a free-all.
    for (int i = 0; i < 4096 && ev.inc_gc_active_probe(); ++i)
        (void)ev.reclaim_tw_step_incremental();
}

// AC4: nothing blocks, nothing is parked.
void ac4_no_park_without_wait() {
    std::println("── AC4: no park for a body that does not wait ──");
    CompilerService cs;
    const auto before = aura_tw_plain_park_total();
    const auto v = eval_int(cs, "(let loop ((i 0) (s 0)) (if (= i 1000) s (loop (+ i 1) (+ s i))))",
                            "pure loop");
    CHECK(v == 499500, "AC4: pure loop value exact");
    CHECK(aura_tw_plain_park_total() == before, "AC4: a non-blocking eval publishes no park");
}

} // namespace

int run_test_tw_plain_park_reclaim() {
    std::println("=== Issue #5274: a parked body no longer freezes the sweeps ===");
    ac_closure_chain_visits();
    ac_nested_channel_survives();
    ac_channel_backlog_mark();
    ac1_park_and_reclaim();
    ac5789_cooldown_snooze_keeps_hard_cap();
    ac5917_empty_freelist_is_one_slice();
    ac4_no_park_without_wait();
    std::println("\n=== Results: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_tw_plain_park_reclaim();
}
#endif
