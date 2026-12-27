// @category: unit
// @reason: Issue #2483 — channel:send rendezvous (buffer_size=0) blocks
//          until a recv is posted; no buffer_size==0 wait short-circuit.
//
//   AC1: rendezvous send blocks until concurrent recv
//   AC2: buffered channel allows send without recv (size < buf)
//   AC3: source predicate / waiting_receivers / channels_mtx_ scope
//   AC4: gate wiring
//
// Issue #4700 — under --serve-async the channel primitives run inside a
// FIBER on a worker thread; the condvar wait froze the whole worker, so a
// peer fiber on the same worker could never run (deadlock).
//
//   AC5: fiber-parked channel handoff (no worker-thread deadlock)
//   AC6: source contract (cooperative channel park)
//   AC7: coverage manifest wiring
//
// Issue #4744 — channel:send of a NUMBER from a fiber body never arrived
// (the receiver blocked in channel:recv forever) because a non-string payload
// was rejected with a primitive error VALUE that a body drops.
//
//   AC8: fixnum / bool / void / float payloads are delivered (FIFO too)
//   AC9: an undeliverable payload (a closure, at any depth) is rejected with
//        the kind named, nothing queued — #4763 superseded "every Ref" for
//        list / vector / hash, which are now deep-copied
//   AC10: source contract + manifest
//
// Issue #4763 — a list / vector / hash sent on a channel is deep-copied: the
// sender serialises it and the receiver rebuilds it in its own heap, so a
// sender-side mutation after the send is invisible to the receiver.
//
//   AC11: structured payloads cross a fiber boundary as copies

#include "test_harness.hpp"

#include "serve/fiber.h"
#include "serve/scheduler.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <print>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>
#include <sys/epoll.h>

import std;
import aura.compiler.service;
import aura.compiler.evaluator;
import aura.compiler.value;

namespace {

using aura::compiler::CompilerService;
using aura::compiler::Evaluator;
using aura::compiler::PrimFn;
using aura::compiler::types::as_bool;
using aura::compiler::types::as_float;
using aura::compiler::types::as_int;
using aura::compiler::types::as_string_idx;
using aura::compiler::types::EvalValue;
using aura::compiler::types::is_bool;
using aura::compiler::types::is_closure;
using aura::compiler::types::is_error;
using aura::compiler::types::is_float;
using aura::compiler::types::is_hash;
using aura::compiler::types::is_int;
using aura::compiler::types::is_pair;
using aura::compiler::types::is_string;
using aura::compiler::types::is_vector;
using aura::compiler::types::is_void;
using aura::compiler::types::make_bool;
using aura::compiler::types::make_float;
using aura::compiler::types::make_int;
using aura::compiler::types::make_string;
using aura::compiler::types::make_void;
using aura::test::g_failed;
using aura::test::g_passed;

static std::optional<PrimFn> lookup_prim(Evaluator& ev, std::string_view name) {
    return ev.primitives().lookup(name);
}

// Invoke channel prims directly (bypass eval_mutex_) so send/recv can
// run on concurrent OS threads sharing one Evaluator.
static void ac1_rendezvous_blocks() {
    std::println("\n--- #2483 AC1: rendezvous send waits for recv ---");
    CompilerService cs;
    auto& ev = cs.evaluator();
    (void)cs.eval("1"); // warm registry

    auto create = lookup_prim(ev, "channel:create");
    auto send = lookup_prim(ev, "channel:send");
    auto recv = lookup_prim(ev, "channel:recv");
    CHECK(create && send && recv, "AC1: channel prims registered");
    if (!create || !send || !recv)
        return;

    auto id_v = (*create)({});
    CHECK(is_int(id_v), "AC1: create returns id");
    auto id = as_int(id_v);

    auto& sh = ev.string_heap_mut();
    auto sidx = sh.mint("hello-rendezvous");
    auto msg = make_string(static_cast<std::uint64_t>(sidx));

    std::atomic<bool> send_done{false};
    std::atomic<bool> send_ok{false};
    PrimFn send_fn = *send;
    std::thread sender([&] {
        auto r = send_fn({make_int(id), msg});
        send_ok.store(is_bool(r) && as_bool(r), std::memory_order_release);
        send_done.store(true, std::memory_order_release);
    });

    ::aura::test::pause_for(std::chrono::milliseconds(80));
    CHECK(!send_done.load(std::memory_order_acquire),
          "AC1: send still blocked before recv (rendezvous)");

    auto got = (*recv)({make_int(id)});
    CHECK(is_string(got), "AC1: recv returns string");
    if (is_string(got)) {
        auto gi = as_string_idx(got);
        CHECK(gi < sh.size() && sh[gi] == "hello-rendezvous", "AC1: payload matches");
    }

    for (int i = 0; i < 50 && !send_done.load(); ++i)
        ::aura::test::pause_for(::aura::test::kMediumPause20ms);
    CHECK(send_done.load(std::memory_order_acquire), "AC1: send completed after recv");
    CHECK(send_ok.load(std::memory_order_acquire), "AC1: send returned #t");
    if (sender.joinable())
        sender.join();
}

static void ac2_buffered() {
    std::println("\n--- #2483 AC2: buffered send without recv ---");
    CompilerService cs;
    auto& ev = cs.evaluator();
    (void)cs.eval("1");
    auto create = lookup_prim(ev, "channel:create");
    auto send = lookup_prim(ev, "channel:send");
    auto try_recv = lookup_prim(ev, "channel:try-recv");
    CHECK(create && send && try_recv, "AC2: prims");
    if (!create || !send || !try_recv)
        return;

    auto id_v = (*create)({make_int(2)});
    CHECK(is_int(id_v), "AC2: create buf=2");
    auto id = as_int(id_v);

    auto& sh = ev.string_heap_mut();
    auto s0 = sh.mint("a");
    auto s1 = sh.mint("b");

    auto r0 = (*send)({make_int(id), make_string(static_cast<std::uint64_t>(s0))});
    auto r1 = (*send)({make_int(id), make_string(static_cast<std::uint64_t>(s1))});
    CHECK(is_bool(r0) && as_bool(r0), "AC2: first send ok without recv");
    CHECK(is_bool(r1) && as_bool(r1), "AC2: second send ok (buffer=2)");

    // Drain both messages without blocking — proves buffer held capacity 2.
    auto g0 = (*try_recv)({make_int(id)});
    auto g1 = (*try_recv)({make_int(id)});
    auto g2 = (*try_recv)({make_int(id)});
    CHECK(is_string(g0) && is_string(g1), "AC2: try-recv both buffered msgs");
    // Third try-recv is #f: the buffer is empty, and #f is not a message (#5161).
    CHECK(is_bool(g2) && !as_bool(g2), "AC2: third try-recv is #f");
    if (is_string(g0) && is_string(g1)) {
        auto i0 = as_string_idx(g0), i1 = as_string_idx(g1);
        CHECK(i0 < sh.size() && sh[i0] == "a", "AC2: first payload a");
        CHECK(i1 < sh.size() && sh[i1] == "b", "AC2: second payload b");
    }
}

static void ac3_source() {
    std::println("\n--- #2483 AC3: source contracts ---");
    auto src = read_file("src/compiler/evaluator_primitives_messaging.cpp");
    CHECK(!src.empty(), "AC3: read messaging");
    CHECK(src.find("Issue #2483") != std::string::npos, "AC3: cites #2483");
    // Issue #4763: anchor on the REGISTRATION, not the bare name — the
    // file's leading prose now mentions "channel:send" (deep-copy
    // comment) hundreds of lines before the lambda, so anchoring on the
    // first occurrence would window over a comment and miss the send path.
    auto spos = src.find(R"(add("channel:send")");
    CHECK(spos != std::string::npos, "AC3: channel:send present");
    if (spos != std::string::npos) {
        // Issue #4700 widened the windows: the cooperative channel park
        // (fiber-level wait) added ~30 lines between the primitive
        // registrations, so the grep window has to span them.
        auto win = src.substr(spos, 4000);
        CHECK(win.find("waiting_receivers") != std::string::npos,
              "AC3: send uses waiting_receivers");
        CHECK(win.find("ch.buffer_size == 0 || ch.queue.size()") == std::string::npos,
              "AC3: no buggy wait Or short-circuit");
        CHECK(win.find("ch_ptr") != std::string::npos, "AC3: channels_mtx_ released before wait");
    }
    // Same registration anchor as send (see above).
    auto rpos = src.find(R"(add("channel:recv")");
    CHECK(rpos != std::string::npos, "AC3: channel:recv present");
    if (rpos != std::string::npos) {
        // Issue #4700: the fiber-cooperative receive path sits between the
        // registration and the host-thread wait — widen the window so the
        // "announces waiters" contract is still checked on the primitive.
        auto win = src.substr(rpos, 4000);
        CHECK(win.find("waiting_receivers") != std::string::npos, "AC3: recv announces waiters");
    }
    auto ixx = read_file("src/compiler/evaluator.ixx");
    CHECK(ixx.find("waiting_receivers") != std::string::npos, "AC3: Channel has waiting_receivers");
    CHECK(ixx.find("Issue #2483") != std::string::npos, "AC3: evaluator.ixx cites #2483");
}

static void ac4_gate() {
    std::println("\n--- #2483 AC4: gate wiring ---");
    auto build = read_file("build.py");
    auto cmake = read_file("CMakeLists.txt");
    CHECK(build.find("check_domain_misc") != std::string::npos, "AC4: check script in build.py");
    CHECK(build.find("cmd_channel_rendezvous_coverage") != std::string::npos, "AC4: coverage cmd");
    CHECK(cmake.find("test_channel_rendezvous") != std::string::npos, "AC4: cmake test");
    CHECK(!read_file("scripts/coverage/modules/channel_rendezvous.py").empty(),
          "AC4: check script exists");
}

// ── Issue #4700 AC5: fiber-parked channel handoff ────────────────
//
// Under --serve-async the channel primitives run inside a FIBER on a worker
// thread. Before #4700, channel:recv / channel:send blocked the whole
// worker on the channel condvar, so a peer fiber on the same worker could
// never run → deadlock.
//
// The test drives a rendezvous (buffer_size=0) channel on a 1-worker
// scheduler: whichever fiber runs first has to park at the FIBER level for
// the handoff, so a completed handoff proves the cooperative park. Without
// the fix the first fiber freezes the worker and the scheduler never
// finishes — the watchdog turns that into a FAIL instead of a hung binary.
static void ac5_fiber_park_no_deadlock() {
    std::println("\n--- #4700 AC5: fiber-parked channel handoff (no worker-thread deadlock) ---");
    // Heap-allocated on purpose: a deadlocked worker thread must not run
    // ~Scheduler (it would join the stuck worker). The watchdog below exits
    // the process on a deadlock, so the leak is only in the failing case.
    auto* sched = new aura::serve::Scheduler(1);
    CompilerService cs;
    auto& ev = cs.evaluator();
    (void)cs.eval("1"); // warm registry

    auto create = lookup_prim(ev, "channel:create");
    auto send = lookup_prim(ev, "channel:send");
    auto recv = lookup_prim(ev, "channel:recv");
    CHECK(create && send && recv, "AC5: channel prims registered");
    if (!create || !send || !recv)
        return;

    auto id_v = (*create)({}); // rendezvous: buffer_size = 0
    CHECK(is_int(id_v), "AC5: create returns id");
    auto id = as_int(id_v);

    auto& sh = ev.string_heap_mut();
    auto sidx = sh.mint("fiber-handoff");
    auto msg = make_string(static_cast<std::uint64_t>(sidx));

    std::atomic<bool> recv_done{false};
    std::atomic<bool> send_done{false};
    std::atomic<bool> recv_ok{false};
    std::atomic<bool> send_ok{false};
    PrimFn send_fn = *send;
    PrimFn recv_fn = *recv;

    sched->spawn([&] {
        auto r = recv_fn({make_int(id)});
        recv_ok.store(is_string(r), std::memory_order_release);
        recv_done.store(true, std::memory_order_release);
    });
    sched->spawn([&] {
        auto r = send_fn({make_int(id), msg});
        send_ok.store(is_bool(r) && as_bool(r), std::memory_order_release);
        send_done.store(true, std::memory_order_release);
    });

    std::atomic<bool> finished{false};
    std::thread runner([&] {
        sched->run();
        finished.store(true, std::memory_order_release);
    });
    runner.detach();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (!finished.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline)
        ::aura::test::pause_for(::aura::test::kMediumPause20ms);
    const bool scheduler_done = finished.load(std::memory_order_acquire);
    CHECK(scheduler_done, "AC5: scheduler finished (no worker-thread deadlock)");
    if (!scheduler_done) {
        std::println("AC5: FAIL — a channel fiber blocked its worker thread (#4700 deadlock)");
        std::fflush(stdout);
        std::fflush(stderr);
        std::_Exit(1);
    }
    CHECK(recv_done.load(std::memory_order_acquire), "AC5: receive fiber completed");
    CHECK(send_done.load(std::memory_order_acquire), "AC5: send fiber completed");
    CHECK(recv_ok.load(std::memory_order_acquire), "AC5: receive returned a string");
    CHECK(send_ok.load(std::memory_order_acquire), "AC5: send returned #t");
    delete sched;
}

// ── Issue #4700 AC6: source contract (cooperative channel park) ────
static void ac6_source_a() {
    std::println("\n--- #4700 AC6: source contract (cooperative channel park) ---");
    auto src = read_file("src/compiler/evaluator_primitives_messaging.cpp");
    CHECK(!src.empty(), "AC6: read messaging");
    CHECK(src.find("Issue #4700") != std::string::npos, "AC6: cites #4700");
    CHECK(src.find("channel_park_fiber") != std::string::npos, "AC6: cooperative park helper");
    CHECK(src.find("channel_wake_waiters") != std::string::npos, "AC6: parked waiters are woken");
    CHECK(src.find("aura::serve::YieldReason::BlockingIO") != std::string::npos,
          "AC6: park yields with BlockingIO (fiber-level, not thread-level)");
    CHECK(src.find("CliBodyLockJoinGuard body_lock_guard") != std::string::npos,
          "AC6: denseness body mutex released across the park");
    // The channel mutex must never be held across the park (a parked fiber
    // may resume on another worker thread).
    // a21bcbc53 added a wait-kind argument to the channel recv/send park
    // calls. The bare two-argument spelling now first matches the fiber-mutex
    // and condvar parks, which release `lock`, not the channel mutex `ul`.
    auto park = src.find("channel_park_fiber(fiber, park_ms, \"chan-recv\");");
    if (park == std::string::npos)
        park = src.find("channel_park_fiber(fiber, park_ms);");
    CHECK(park != std::string::npos, "AC6: park call site present");
    if (park != std::string::npos) {
        auto win = src.substr(park > 900 ? park - 900 : 0, 900);
        CHECK(win.find("ul.unlock();") != std::string::npos,
              "AC6: channel mutex released before the park");
    }
    // The host-thread path (no fiber) must stay: the timed condvar wait is
    // still the fallback for CLI / stdin use and for an un-parkable fiber
    // (#5921 keeps the 50 ms cancel cadence and the timeout).
    CHECK(src.find("ch.cv.wait_for(ul, wait_ms);") != std::string::npos,
          "AC6: host-thread condvar wait preserved for the non-fiber path");
}

// ── Issue #4700 AC7: coverage manifest wiring ────────────────────
static void ac7_coverage_manifest() {
    std::println("\n--- #4700 AC7: coverage manifest ---");
    auto manifest = read_file("scripts/coverage/manifests/compiler.json");
    CHECK(!manifest.empty(), "AC7: manifest exists");
    CHECK(manifest.find("\"issue\": 4700") != std::string::npos,
          "AC7: manifest declares issue 4700");
    CHECK(manifest.find("AC5") != std::string::npos, "AC7: manifest covers AC5");
    CHECK(manifest.find("AC6") != std::string::npos, "AC7: manifest covers AC6");
    CHECK(manifest.find("AC7") != std::string::npos, "AC7: manifest covers AC7");
}

// ── Issue #4744: immediate (number / bool / void / float) payloads ──
// A non-string payload used to be rejected with a primitive error VALUE, which
// a fiber body drops on the floor: the paired channel:recv then blocked
// forever (the filed repro: 8 fibers send the integer 1, the coordinator hangs
// with rc=124 while the same program sending "1" completes). An immediate
// value is now delivered as itself, and a Ref payload (pair / closure / ...)
// is rejected LOUDLY with the offending kind named.
static void ac8_immediate_payload() {
    std::println("\n--- #4744 AC8: immediate payloads are delivered ---");
    CompilerService cs;
    auto& ev = cs.evaluator();
    (void)cs.eval("1");
    auto create = lookup_prim(ev, "channel:create");
    auto send = lookup_prim(ev, "channel:send");
    auto recv = lookup_prim(ev, "channel:recv");
    CHECK(create && send && recv, "AC8: channel prims registered");
    if (!create || !send || !recv)
        return;
    auto id = as_int((*create)({make_int(64)}));

    auto s_int = (*send)({make_int(id), make_int(7)});
    CHECK(is_bool(s_int) && as_bool(s_int), "AC8: send of a fixnum returns #t");
    auto g_int = (*recv)({make_int(id)});
    CHECK(is_int(g_int) && as_int(g_int) == 7,
          "AC8: recv delivers the fixnum itself (was: error value + blocked recv)");

    auto s_bool = (*send)({make_int(id), make_bool(true)});
    CHECK(is_bool(s_bool) && as_bool(s_bool), "AC8: send of #t returns #t");
    auto g_bool = (*recv)({make_int(id)});
    CHECK(is_bool(g_bool) && as_bool(g_bool), "AC8: recv delivers #t");

    auto s_void = (*send)({make_int(id), make_void()});
    CHECK(is_bool(s_void) && as_bool(s_void), "AC8: send of void returns #t");
    auto g_void = (*recv)({make_int(id)});
    CHECK(is_void(g_void), "AC8: recv delivers void");

    auto s_float = (*send)({make_int(id), make_float(1.5)});
    CHECK(is_bool(s_float) && as_bool(s_float), "AC8: send of a float returns #t");
    auto g_float = (*recv)({make_int(id)});
    CHECK(is_float(g_float) && as_float(g_float) == 1.5, "AC8: recv delivers the float");

    // FIFO order is preserved across payload kinds.
    (void)(*send)({make_int(id), make_int(1)});
    (void)(*send)({make_int(id), make_float(2.5)});
    auto f1 = (*recv)({make_int(id)});
    auto f2 = (*recv)({make_int(id)});
    CHECK(is_int(f1) && as_int(f1) == 1 && is_float(f2) && as_float(f2) == 2.5,
          "AC8: mixed immediate payloads keep FIFO order");
}

// AC9: an undeliverable payload is named, and nothing is queued.
//
// Issue #4763 superseded the "every Ref payload is rejected" rule that AC9
// was written against: a list / vector / hash is now deep-copied on
// channel:send (AC11), so those kinds ARE deliverable. What still cannot
// cross a body boundary is a value whose identity is body-local — a closure.
// It must still be rejected LOUDLY with the offending kind named (the #4494
// lesson: a silent drop turns a type mismatch into a deadlock), and nothing
// may be queued by the rejected send.
static void ac9_undeliverable_payload() {
    std::println("\n--- #4744 AC9: undeliverable payload is named, not dropped ---");
    CompilerService cs;
    auto& ev = cs.evaluator();
    (void)cs.eval("1");
    auto create = lookup_prim(ev, "channel:create");
    auto send = lookup_prim(ev, "channel:send");
    auto try_recv = lookup_prim(ev, "channel:try-recv");
    CHECK(create && send && try_recv, "AC9: channel prims registered");
    if (!create || !send || !try_recv)
        return;
    auto id = as_int((*create)({make_int(4)}));
    auto closure = cs.eval("(lambda (x) x)");
    CHECK(closure && is_closure(*closure), "AC9: a closure payload value is available");
    if (!closure)
        return;
    auto rejected = (*send)({make_int(id), *closure});
    CHECK(is_error(rejected), "AC9: send of a closure returns an error value");
    // The message names the payload kind, so a caller can act on it.
    auto names_kind = [&ev](const char* needle) {
        auto& heap = ev.string_heap_mut();
        for (std::size_t i = 0; i < heap.size(); ++i) {
            if (heap[i].find(needle) != std::string::npos)
                return true;
        }
        return false;
    };
    CHECK(names_kind("unsupported payload type (closure)"),
          "AC9: the reject names the payload kind (closure)");
    // The same holds at depth: a closure nested inside a structured payload is
    // still body-local state, so the reject names the nesting instead of
    // byte-serialising it.
    auto nested = cs.eval("(list 1 (lambda (y) y))");
    CHECK(nested && is_pair(*nested), "AC9: a nested-closure payload value is available");
    if (nested) {
        auto nested_rejected = (*send)({make_int(id), *nested});
        CHECK(is_error(nested_rejected),
              "AC9: send of a list holding a closure returns an error value");
        CHECK(names_kind("unsupported payload type (closure nested in a list/vector/hash)"),
              "AC9: the nested reject names the payload kind and where it sat");
    }
    // Nothing was enqueued: the next payload a receiver sees is the one sent
    // AFTER the rejected send.
    (void)(*send)({make_int(id), make_int(11)});
    auto after = (*try_recv)({make_int(id)});
    CHECK(is_int(after) && as_int(after) == 11, "AC9: nothing was queued by the rejected send");
}

// AC10: source contract (payload envelope + immediate pass-through).
static void ac10_source() {
    std::println("\n--- #4744 AC10: source contract (payload envelope) ---");
    auto src = read_file("src/compiler/evaluator_primitives_messaging.cpp");
    CHECK(!src.empty(), "AC10: read messaging");
    CHECK(src.find("Issue #4744") != std::string::npos, "AC10: cites #4744");
    CHECK(src.find("channel_message_to_value") != std::string::npos,
          "AC10: an immediate payload is turned back into a value on recv");
    CHECK(src.find("unsupported payload type") != std::string::npos,
          "AC10: an undeliverable payload is named");
    auto hdr = read_file("src/compiler/evaluator.ixx");
    CHECK(hdr.find("struct ChannelMessage") != std::string::npos,
          "AC10: the channel queue carries a ChannelMessage envelope");
    auto manifest = read_file("scripts/coverage/manifests/compiler.json");
    CHECK(!manifest.empty(), "AC10: manifest exists");
    CHECK(manifest.find("\"issue\": 4744") != std::string::npos,
          "AC10: manifest declares issue 4744");
}

// ── Issue #4763: structured payloads are deep-copied ───────────────
// A list / vector / hash is serialised on channel:send and rebuilt in the
// receiving body, so a sender-side mutation AFTER the send cannot reach the
// receiver. Before #4763 a structured payload was a Ref naming the sender's
// heap, so it was rejected outright (the rule AC9 was written against).
static void ac11_deep_copy() {
    std::println("\n--- #4763 AC11: structured payloads are deep-copied ---");
    // Heap-allocated like AC5: a stuck worker must not run ~Scheduler.
    // One worker: a multi-worker Scheduler refuses to start without the
    // production security bootstrap, and latching that process-global state
    // from a test file would leak into the other batch members. The receive
    // is a fiber-level read of an already-queued message, so one worker is
    // enough to prove the copy crosses a fiber boundary.
    auto* sched = new aura::serve::Scheduler(1);
    CompilerService cs;
    auto& ev = cs.evaluator();
    (void)cs.eval("1"); // warm registry

    auto create = lookup_prim(ev, "channel:create");
    auto send = lookup_prim(ev, "channel:send");
    auto recv = lookup_prim(ev, "channel:recv");
    auto car = lookup_prim(ev, "car");
    auto cdr = lookup_prim(ev, "cdr");
    auto set_car = lookup_prim(ev, "set-car!");
    auto vec_ref = lookup_prim(ev, "vector-ref");
    auto vec_len = lookup_prim(ev, "vector-length");
    auto vec_set = lookup_prim(ev, "vector-set!");
    auto hash_make = lookup_prim(ev, "hash");
    auto hash_ref = lookup_prim(ev, "hash-ref");
    auto hash_set = lookup_prim(ev, "hash-set!");
    CHECK(create && send && recv && car && cdr && set_car && vec_ref && vec_len && vec_set &&
              hash_make && hash_ref && hash_set,
          "AC11: channel + structure prims registered");
    if (!create || !send || !recv || !car || !cdr || !set_car || !vec_ref || !vec_len || !vec_set ||
        !hash_make || !hash_ref || !hash_set)
        return;

    // Buffered, so the send never has to park: the deep copy is taken when
    // the message is enqueued, before the receiver ever runs.
    auto id_v = (*create)({make_int(8)});
    CHECK(is_int(id_v), "AC11: create returns id");
    if (!is_int(id_v))
        return;
    auto id = as_int(id_v);

    auto& sh = ev.string_heap_mut();
    const auto key_k = make_string(static_cast<std::uint64_t>(sh.mint("k")));
    const auto key_n = make_string(static_cast<std::uint64_t>(sh.mint("n")));

    // Sender side: a nested list, a nested vector, and a hash holding both.
    auto list_opt = cs.eval("(list 1 (list 2 3) 4)");
    auto vec_opt = cs.eval("(vector 1 (vector 2 3) 4)");
    CHECK(list_opt && is_pair(*list_opt), "AC11: a list payload value is available");
    CHECK(vec_opt && is_vector(*vec_opt), "AC11: a vector payload value is available");
    if (!list_opt || !vec_opt)
        return;
    const EvalValue list_v = *list_opt;
    const EvalValue vec_v = *vec_opt;
    EvalValue hash_v = (*hash_make)({});
    (void)(*hash_set)({hash_v, key_k, list_v});
    (void)(*hash_set)({hash_v, key_n, make_int(7)});
    CHECK(is_hash(hash_v), "AC11: a hash payload value is available");

    const auto sent_list = (*send)({make_int(id), list_v});
    const auto sent_vec = (*send)({make_int(id), vec_v});
    const auto sent_hash = (*send)({make_int(id), hash_v});
    CHECK(is_bool(sent_list) && as_bool(sent_list),
          "AC11: a list payload is delivered, not rejected");
    CHECK(is_bool(sent_vec) && as_bool(sent_vec),
          "AC11: a vector payload is delivered, not rejected");
    CHECK(is_bool(sent_hash) && as_bool(sent_hash),
          "AC11: a hash payload is delivered, not rejected");

    // Mutate the SENDER side in place, after the sends.
    const auto list_inner = (*car)({(*cdr)({list_v})});
    CHECK(is_pair(list_inner), "AC11: the list nests a pair");
    if (is_pair(list_inner))
        (void)(*set_car)({list_inner, make_int(99)});
    const auto vec_nested = (*vec_ref)({vec_v, make_int(1)});
    CHECK(is_vector(vec_nested), "AC11: the vector nests a vector");
    if (is_vector(vec_nested))
        (void)(*vec_set)({vec_nested, make_int(0), make_int(99)});
    (void)(*vec_set)({vec_v, make_int(2), make_int(99)});
    (void)(*hash_set)({hash_v, key_n, make_int(99)});
    // Guard against a vacuous row: the sender's own view MUST show the writes
    // (otherwise "the receiver is unaffected" would prove nothing).
    const auto live_inner_car = is_pair(list_inner) ? (*car)({list_inner}) : make_void();
    const auto live_vec_2 = (*vec_ref)({vec_v, make_int(2)});
    const auto live_hash_n = (*hash_ref)({hash_v, key_n});
    CHECK(is_int(live_inner_car) && as_int(live_inner_car) == 99,
          "AC11: the sender-side list really was mutated");
    CHECK(is_int(live_vec_2) && as_int(live_vec_2) == 99,
          "AC11: the sender-side vector really was mutated");
    CHECK(is_int(live_hash_n) && as_int(live_hash_n) == 99,
          "AC11: the sender-side hash really was mutated");

    // The receiver runs on its own fiber and reads the queued copies.
    struct Observed {
        bool list_shape = false;
        bool list_copy = false;
        bool vec_shape = false;
        bool vec_copy = false;
        bool hash_value = false;
        bool hash_copy = false;
        bool hash_list_value = false;
    };
    // Written only by the fiber; read after the scheduler thread joins, so a
    // plain struct is ordered by that join.
    Observed obs;
    PrimFn recv_fn = *recv;
    PrimFn car_fn = *car;
    PrimFn cdr_fn = *cdr;
    PrimFn vref_fn = *vec_ref;
    PrimFn vlen_fn = *vec_len;
    PrimFn href_fn = *hash_ref;
    const EvalValue fiber_key_k = key_k;
    const EvalValue fiber_key_n = key_n;
    sched->spawn([&] {
        const auto got_list = recv_fn({make_int(id)});
        const auto got_vec = recv_fn({make_int(id)});
        const auto got_hash = recv_fn({make_int(id)});
        if (is_pair(got_list)) {
            const auto e1 = car_fn({got_list});
            const auto rest = cdr_fn({got_list});
            const auto e2 = is_pair(rest) ? car_fn({rest}) : make_void();
            const auto rest2 = is_pair(rest) ? cdr_fn({rest}) : make_void();
            const auto e3 = is_pair(rest2) ? car_fn({rest2}) : make_void();
            obs.list_shape =
                is_int(e1) && as_int(e1) == 1 && is_pair(e2) && is_int(e3) && as_int(e3) == 4;
            if (is_pair(e2)) {
                const auto inner_car = car_fn({e2});
                const auto inner_tail = cdr_fn({e2});
                const auto inner_cadr = is_pair(inner_tail) ? car_fn({inner_tail}) : make_void();
                obs.list_copy = is_int(inner_car) && as_int(inner_car) == 2 && is_int(inner_cadr) &&
                                as_int(inner_cadr) == 3;
            }
        }
        if (is_vector(got_vec) && is_int(vlen_fn({got_vec})) && as_int(vlen_fn({got_vec})) == 3) {
            const auto v0 = vref_fn({got_vec, make_int(0)});
            const auto v1 = vref_fn({got_vec, make_int(1)});
            const auto v2 = vref_fn({got_vec, make_int(2)});
            obs.vec_shape = is_int(v0) && as_int(v0) == 1 && is_int(v2) && as_int(v2) == 4;
            if (is_vector(v1)) {
                const auto n0 = vref_fn({v1, make_int(0)});
                const auto n1 = vref_fn({v1, make_int(1)});
                obs.vec_copy = is_int(n0) && as_int(n0) == 2 && is_int(n1) && as_int(n1) == 3;
            }
        }
        if (is_hash(got_hash)) {
            const auto hn = href_fn({got_hash, fiber_key_n});
            const auto hk = href_fn({got_hash, fiber_key_k});
            obs.hash_value = is_int(hn) && as_int(hn) == 7;
            obs.hash_copy =
                obs.hash_value && is_pair(hk) && is_int(car_fn({hk})) && as_int(car_fn({hk})) == 1;
            const auto hk_tail = is_pair(hk) ? cdr_fn({hk}) : make_void();
            const auto hk_cadr = is_pair(hk_tail) ? car_fn({hk_tail}) : make_void();
            // The hash value is the nested list (1 (2 3) 4): its second
            // element is the inner list, whose car the sender set to 99.
            obs.hash_list_value =
                is_pair(hk_cadr) && is_int(car_fn({hk_cadr})) && as_int(car_fn({hk_cadr})) == 2;
        }
    });

    std::atomic<bool> finished{false};
    std::thread runner([&] {
        sched->run();
        finished.store(true, std::memory_order_release);
    });
    runner.detach();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (!finished.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline)
        ::aura::test::pause_for(::aura::test::kMediumPause20ms);
    const bool scheduler_done = finished.load(std::memory_order_acquire);
    CHECK(scheduler_done, "AC11: the receiving fiber finished");
    if (!scheduler_done) {
        std::println("AC11: FAIL — the receiving fiber never returned (#4763)");
        std::fflush(stdout);
        std::fflush(stderr);
        std::_Exit(1);
    }
    CHECK(obs.list_shape, "AC11: the received list has the sender's pre-send shape");
    CHECK(obs.list_copy, "AC11: a sender-side set-car! is invisible in the received list");
    CHECK(obs.vec_shape, "AC11: the received vector has the sender's pre-send shape");
    CHECK(obs.vec_copy, "AC11: a sender-side vector-set! is invisible in the received vector");
    CHECK(obs.hash_value, "AC11: the received hash has the sender's pre-send value");
    CHECK(obs.hash_copy, "AC11: a sender-side hash-set! is invisible in the received hash");
    CHECK(obs.hash_list_value, "AC11: the hash's list value survived the copy");
    delete sched;
}

// ── Timed park deadline expiry race (dist wait_fd timeout hang) ──
// Scheduler::take_expired_park_deadlines must not consume a live deadline
// while its fiber is still Running (armed before entering Waiting). If the
// worker is preempted past the deadline there, the old code popped the heap
// entry without requeueing the fiber, so the subsequent park waited forever
// (scheduler epoll idle, worker parked, waiting_count > 0, heap empty).
static void ac_park_deadline_survives_expiry_before_waiting() {
    std::println("\n--- timed park: expiry observed before the fiber enters Waiting ---");
    auto* sched = new aura::serve::Scheduler(1);
    sched->set_idle_auto_stop(false);
    std::atomic<bool> entry_survived{false};
    std::atomic<bool> fiber_done{false};
    sched->spawn([&] {
        auto* self = aura::serve::g_current_fiber;
        if (self == nullptr) {
            fiber_done.store(true, std::memory_order_release);
            return;
        }
        // Deliberately publish the deadline while still Running, then let it
        // elapse and run an expiry pass before the fiber sets Waiting/yields.
        self->set_park_deadline_ms(1);
        ::aura::test::pause_for(std::chrono::milliseconds(30));
        const auto now_ns =
            static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                           std::chrono::steady_clock::now().time_since_epoch())
                                           .count());
        (void)sched->take_expired_park_deadlines_for_test(now_ns);
        const bool survived = sched->park_deadline_heap_size_for_test() != 0;
        entry_survived.store(survived, std::memory_order_release);
        if (survived) {
            self->set_state(aura::serve::FiberState::Waiting);
            aura::serve::Fiber::yield(aura::serve::YieldReason::BlockingIO);
            self->clear_park_deadline();
            self->set_state(aura::serve::FiberState::Running);
        } else {
            // Old behavior: the entry was discarded. Clear and finish without
            // parking so the test fails cleanly instead of hanging.
            self->clear_park_deadline();
        }
        fiber_done.store(true, std::memory_order_release);
    });

    std::atomic<bool> runner_done{false};
    std::thread runner([&] {
        sched->run();
        runner_done.store(true, std::memory_order_release);
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!fiber_done.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < deadline)
        ::aura::test::pause_for(::aura::test::kPoll5ms);
    const bool completed = fiber_done.load(std::memory_order_acquire);
    sched->stop();
    runner.join();
    (void)runner_done;
    CHECK(completed, "timed park: fiber resumed from the expired deadline");
    CHECK(entry_survived.load(std::memory_order_acquire),
          "timed park: expiry pass keeps the deadline while the fiber is Running");
    delete sched;
}

// ── Issue #6180: scheduler timer / epoll wakeup regression ──
// (a) A live expired deadline whose fiber has not committed its park yet
// used to `break` the expiry scan and stall every later timer. The deferred
// pass must still expire the later parked fiber.
static void ac6180_timer_head_of_line_no_stall() {
    std::println("\n--- #6180: deferred expired deadline does not stall later timers ---");
    auto* sched = new aura::serve::Scheduler(2);
    sched->set_idle_auto_stop(false);
    std::atomic<bool> a_armed{false};
    std::atomic<bool> a_done{false};
    std::atomic<std::int64_t> b_ms{-1};
    sched->spawn_with_affinity(
        [&] {
            auto* self = aura::serve::g_current_fiber;
            if (!self)
                return;
            // Live expired deadline while still Running (head of the heap).
            self->set_park_deadline_ms(1);
            a_armed.store(true, std::memory_order_release);
            ::aura::test::pause_for(std::chrono::milliseconds(400));
            self->clear_park_deadline();
            a_done.store(true, std::memory_order_release);
        },
        0);
    std::thread runner([&] { sched->run(); });
    const auto wait_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!a_armed.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < wait_deadline)
        ::aura::test::pause_for(std::chrono::milliseconds(1));
    CHECK(a_armed.load(std::memory_order_acquire), "#6180: blocker fiber armed its deadline");
    const auto t0 = std::chrono::steady_clock::now();
    sched->spawn_with_affinity(
        [&] {
            auto* self = aura::serve::g_current_fiber;
            if (!self)
                return;
            self->set_state(aura::serve::FiberState::Waiting);
            self->set_park_deadline_ms(10);
            aura::serve::Fiber::yield(aura::serve::YieldReason::BlockingIO);
            self->clear_park_deadline();
            self->set_state(aura::serve::FiberState::Running);
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - t0)
                                .count();
            b_ms.store(ms, std::memory_order_release);
        },
        1);
    const auto b_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (b_ms.load(std::memory_order_acquire) < 0 &&
           std::chrono::steady_clock::now() < b_deadline)
        ::aura::test::pause_for(::aura::test::kPoll5ms);
    const auto b_result = b_ms.load(std::memory_order_acquire);
    sched->stop();
    runner.join();
    CHECK(b_result >= 0 && b_result < 200,
          "#6180: later timed park woke promptly despite earlier deferred deadline");
    CHECK(a_done.load(std::memory_order_acquire), "#6180: blocker fiber eventually finished");
    delete sched;
}

// (b) wait_fd ready-before-park, concurrent multi-worker wake, and
// timer-vs-IO race: every waiter must observe readiness, never strand.
static void ac6180_wait_fd_ready_and_stress() {
    std::println("\n--- #6180: wait_fd ready-before-park and concurrent wake ---");
    auto* sched = new aura::serve::Scheduler(4);
    sched->set_idle_auto_stop(false);
    std::thread runner([&] { sched->run(); });

    // Ready before wait_fd registers: the probe must see it immediately.
    {
        int p[2] = {-1, -1};
        CHECK(::pipe(p) == 0, "#6180: pipe created");
        const char x = 'x';
        CHECK(::write(p[1], &x, 1) == 1, "#6180: prewrite byte");
        std::atomic<int> done{0};
        std::atomic<std::int64_t> elapsed{-1};
        std::atomic<int> status{-1};
        std::atomic<std::uint32_t> rev{0};
        sched->spawn([&] {
            const auto t0 = std::chrono::steady_clock::now();
            std::uint32_t out = 0;
            const auto st = sched->wait_fd(p[0], EPOLLIN, 2000, nullptr, nullptr, &out);
            elapsed.store(std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - t0)
                              .count(),
                          std::memory_order_release);
            status.store(static_cast<int>(st), std::memory_order_release);
            rev.store(out, std::memory_order_release);
            done.store(1, std::memory_order_release);
        });
        const auto dl = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!done.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < dl)
            ::aura::test::pause_for(std::chrono::milliseconds(2));
        CHECK(done.load(std::memory_order_acquire), "#6180: ready-before-park waiter finished");
        CHECK(status.load(std::memory_order_acquire) ==
                  static_cast<int>(aura::serve::FdWaitStatus::Ready),
              "#6180: ready-before-park returns Ready");
        CHECK((rev.load(std::memory_order_acquire) & EPOLLIN) != 0,
              "#6180: ready-before-park reports EPOLLIN");
        CHECK(elapsed.load(std::memory_order_acquire) < 500,
              "#6180: ready-before-park returns promptly");
        ::close(p[0]);
        ::close(p[1]);
    }

    // Timeout still fires when the fd stays idle.
    {
        int p[2] = {-1, -1};
        CHECK(::pipe(p) == 0, "#6180: idle pipe created");
        std::atomic<int> done{0};
        std::atomic<int> status{-1};
        sched->spawn([&] {
            const auto st = sched->wait_fd(p[0], EPOLLIN, 20, nullptr, nullptr, nullptr);
            status.store(static_cast<int>(st), std::memory_order_release);
            done.store(1, std::memory_order_release);
        });
        const auto dl = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!done.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < dl)
            ::aura::test::pause_for(std::chrono::milliseconds(2));
        CHECK(status.load(std::memory_order_acquire) ==
                  static_cast<int>(aura::serve::FdWaitStatus::Timeout),
              "#6180: idle wait_fd times out");
        ::close(p[0]);
        ::close(p[1]);
    }

    // 64 waiters across 4 workers; half ready before registration, half
    // woken concurrently by a writer thread. Covers ready-before-park and
    // multi-worker wake ordering.
    constexpr int N = 64;
    std::vector<std::array<int, 2>> pipes(static_cast<std::size_t>(N));
    for (int i = 0; i < N; ++i)
        CHECK(::pipe(pipes[static_cast<std::size_t>(i)].data()) == 0, "#6180: stress pipe created");
    std::atomic<int> ready_count{0};
    for (int i = 0; i < N; ++i) {
        auto* pr = &pipes[static_cast<std::size_t>(i)];
        const bool pre = (i % 2) == 0;
        sched->spawn([pr, pre, &ready_count, sched] {
            const char x = 'x';
            if (pre) {
                const ssize_t w = ::write((*pr)[1], &x, 1);
                (void)w;
            }
            const auto st = sched->wait_fd((*pr)[0], EPOLLIN, 3000, nullptr, nullptr, nullptr);
            if (st == aura::serve::FdWaitStatus::Ready)
                ready_count.fetch_add(1, std::memory_order_relaxed);
        });
    }
    std::thread writer([&] {
        ::aura::test::pause_for(std::chrono::milliseconds(2));
        const char x = 'x';
        for (int i = 1; i < N; i += 2) {
            const ssize_t w = ::write(pipes[static_cast<std::size_t>(i)][1], &x, 1);
            (void)w;
        }
    });
    const auto dl = std::chrono::steady_clock::now() + std::chrono::seconds(6);
    while (ready_count.load(std::memory_order_acquire) < N && std::chrono::steady_clock::now() < dl)
        ::aura::test::pause_for(::aura::test::kPoll5ms);
    writer.join();
    CHECK(ready_count.load(std::memory_order_acquire) == N,
          "#6180: all 64 concurrent wait_fd waiters woke Ready");
    for (auto& p : pipes) {
        ::close(p[0]);
        ::close(p[1]);
    }
    sched->stop();
    runner.join();
    delete sched;
}

// (c) Stale-park watchdog recovers a lost timer deadline entry and a lost
// eventfd epoll registration (fallback self-check).
static void ac6180_stale_park_watchdog() {
    std::println("\n--- #6180: stale-park watchdog recovers lost timer / eventfd wakes ---");
    auto* sched = new aura::serve::Scheduler(2);
    sched->set_idle_auto_stop(false);
    std::thread runner([&] { sched->run(); });

    // Lost deadline heap entry: only the watchdog's deadline scan can wake.
    std::atomic<int> deadline_stage{0};
    sched->spawn([&] {
        auto* self = aura::serve::g_current_fiber;
        if (!self)
            return;
        self->set_state(aura::serve::FiberState::Waiting);
        self->set_park_deadline_ms(20);
        sched->forget_park_deadline_for_test(self);
        deadline_stage.store(1, std::memory_order_release);
        aura::serve::Fiber::yield(aura::serve::YieldReason::BlockingIO);
        self->clear_park_deadline();
        self->set_state(aura::serve::FiberState::Running);
        deadline_stage.store(2, std::memory_order_release);
    });
    const auto dl1 = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    while (deadline_stage.load(std::memory_order_acquire) != 2 &&
           std::chrono::steady_clock::now() < dl1)
        ::aura::test::pause_for(::aura::test::kPoll5ms);
    CHECK(deadline_stage.load(std::memory_order_acquire) == 2,
          "#6180: watchdog recovered a fiber whose deadline heap entry was lost");

    // Lost eventfd epoll registration: the watchdog probes the eventfd
    // directly after a pending wake was written.
    const auto recovered_before = sched->stale_park_recovered_total();
    std::atomic<int> ev_stage{0};
    std::atomic<int> evfd{-1};
    std::atomic<aura::serve::Fiber*> fibp{nullptr};
    sched->spawn([&] {
        auto* self = aura::serve::g_current_fiber;
        if (!self)
            return;
        fibp.store(self, std::memory_order_release);
        evfd.store(self->eventfd(), std::memory_order_release);
        ev_stage.store(1, std::memory_order_release);
        self->set_state(aura::serve::FiberState::Waiting);
        aura::serve::Fiber::yield(aura::serve::YieldReason::BlockingIO);
        self->set_state(aura::serve::FiberState::Running);
        ev_stage.store(2, std::memory_order_release);
    });
    bool disarmed = false;
    const auto dl2 = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!disarmed && std::chrono::steady_clock::now() < dl2) {
        auto* f = fibp.load(std::memory_order_acquire);
        if (f && ev_stage.load(std::memory_order_acquire) == 1 &&
            f->state() == aura::serve::FiberState::Waiting && !f->is_queued() &&
            f->parked_since_ns() != 0) {
            disarmed = sched->disarm_event_fiber_for_test(f);
        }
        if (!disarmed)
            ::aura::test::pause_for(std::chrono::milliseconds(1));
    }
    CHECK(disarmed, "#6180: parked fiber eventfd deregistered from epoll");
    const int fd = evfd.load(std::memory_order_acquire);
    if (fd >= 0) {
        const std::uint64_t one = 1;
        const ssize_t w = ::write(fd, &one, sizeof(one));
        (void)w;
    }
    const auto dl3 = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    while (ev_stage.load(std::memory_order_acquire) != 2 && std::chrono::steady_clock::now() < dl3)
        ::aura::test::pause_for(::aura::test::kPoll5ms);
    CHECK(ev_stage.load(std::memory_order_acquire) == 2,
          "#6180: watchdog recovered a fiber with a pending eventfd wake");
    CHECK(sched->stale_park_recovered_total() > recovered_before,
          "#6180: watchdog recovery counter advanced");
    CHECK(sched->stale_park_probe_total() > 0, "#6180: watchdog probes observed");

    sched->stop();
    runner.join();
    delete sched;
}


// Issue #6229: concurrent retire_done_fiber from worker/joiner threads while
// IO thread runs recover_stale_parks must defer destruction to IO tick (no UAF).
static void ac6229_concurrent_retire_and_stale_park_probe() {
    std::println("\n--- #6229: concurrent retire_done_fiber vs recover_stale_parks no-UAF ---");
    auto* sched = new aura::serve::Scheduler(2);
    sched->set_idle_auto_stop(false);
    std::thread runner([&] { sched->run(); });

    // Keep one fiber parked to ensure recover_stale_parks() ticks regularly.
    std::atomic<bool> stop_parker{false};
    sched->spawn([&] {
        auto* self = aura::serve::g_current_fiber;
        while (!stop_parker.load(std::memory_order_acquire) && self) {
            self->set_state(aura::serve::FiberState::Waiting);
            self->set_park_deadline_ms(30);
            aura::serve::Fiber::yield(aura::serve::YieldReason::BlockingIO);
            self->clear_park_deadline();
            self->set_state(aura::serve::FiberState::Running);
        }
    });

    constexpr int kFibers = 64;
    std::atomic<int> retired_ok{0};
    std::vector<aura::serve::Fiber*> done_fibers;
    done_fibers.reserve(kFibers);
    std::mutex done_mu;

    for (int i = 0; i < kFibers; ++i) {
        sched->spawn([&, i] {
            auto* self = aura::serve::g_current_fiber;
            if (!self)
                return;
            if ((i % 4) == 0) {
                self->set_state(aura::serve::FiberState::Waiting);
                self->set_park_deadline_ms(10);
                aura::serve::Fiber::yield(aura::serve::YieldReason::BlockingIO);
                self->clear_park_deadline();
                self->set_state(aura::serve::FiberState::Running);
            }
            const std::scoped_lock lk(done_mu);
            done_fibers.push_back(self);
        });
    }

    const auto dl = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < dl) {
        std::size_t n = 0;
        {
            const std::scoped_lock lk(done_mu);
            n = done_fibers.size();
        }
        if (n >= static_cast<std::size_t>(kFibers))
            break;
        ::aura::test::pause_for(::aura::test::kPoll5ms);
    }

    // Retire from non-IO threads concurrently with IO watchdog ticks.
    // Drop each raw Fiber* as soon as retire_done_fiber() takes ownership.
    std::vector<aura::serve::Fiber*> remaining;
    {
        const std::scoped_lock lk(done_mu);
        remaining = done_fibers;
    }
    for (int round = 0; round < 50 && !remaining.empty(); ++round) {
        std::vector<aura::serve::Fiber*> next;
        for (auto* f : remaining) {
            if (f && f->is_done() && sched->retire_done_fiber(f)) {
                retired_ok.fetch_add(1, std::memory_order_relaxed);
            } else if (f) {
                next.push_back(f);
            }
        }
        remaining.swap(next);
        if (!remaining.empty())
            ::aura::test::pause_for(::aura::test::kPoll5ms);
    }

    // Wait briefly for IO thread tick to drain pending_retire_fibers_.
    const auto drain_dl = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (sched->fibers_retired_total() == 0 && std::chrono::steady_clock::now() < drain_dl)
        ::aura::test::pause_for(::aura::test::kPoll5ms);

    CHECK(sched->fibers_retired_total() > 0,
          "#6229: deferred retire_done_fiber drained on IO thread tick");

    stop_parker.store(true, std::memory_order_release);
    ::aura::test::pause_for(std::chrono::milliseconds(60));
    sched->stop();
    runner.join();
    delete sched;
}

} // namespace

int run_test_channel_rendezvous() {
    std::println("=== Issue #2483: channel rendezvous semantics ===");
    ac1_rendezvous_blocks();
    ac2_buffered();
    ac3_source();
    ac4_gate();
    // Issue #4700 — fiber-cooperative channel waits.
    ac5_fiber_park_no_deadlock();
    ac6_source_a();
    ac7_coverage_manifest();
    // Issue #4744 — immediate payloads (number / bool / void / float).
    ac8_immediate_payload();
    ac9_undeliverable_payload();
    ac10_source();
    // Issue #4763 — structured payloads are deep-copied on send.
    ac11_deep_copy();
    // Timed park deadline race — expiry while the fiber is not yet Waiting.
    ac_park_deadline_survives_expiry_before_waiting();
    // Issue #6180: fiber/epoll/timer wakeup regression.
    ac6180_timer_head_of_line_no_stall();
    ac6180_wait_fd_ready_and_stress();
    ac6180_stale_park_watchdog();
    ac6229_concurrent_retire_and_stale_park_probe();
    std::println("\n=== #2483 results: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_channel_rendezvous();
}
#endif
